#include "Emulator/Graphics/GuestDeviceAddress.h"
#include "Emulator/Graphics/GraphicsRender.h"

#include "GraphicsRenderInternal.h"
#include "Emulator/Graphics/ShaderProgramAddress.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Vector.h"
#include "Kyty/Core/VirtualMemory.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "Emulator/Agent/AgentLifecycle.h"
#include "Emulator/Config.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/Gen5TextureArrayLayout.h"
#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/Gen5TextureVolumeLayout.h"
#include "Emulator/Graphics/GuestTextureLayout.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/GpuWriteHistory.h"
#include "Emulator/Graphics/Objects/DepthMeta.h"
#include "Emulator/Graphics/Objects/DepthStencilBuffer.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/GpuMemoryTransientBuffer.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/StorageBuffer.h"
#include "Emulator/Graphics/Objects/StorageTexture.h"
#include "Emulator/Graphics/Objects/Texture.h"
#include "Emulator/Graphics/Objects/VertexBuffer.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/Objects/VulkanImageBuilder.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/Tile.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/VulkanVertexInputLayout.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/GuestMemory.h"
#include "Emulator/Kernel/Memory.h"
#include "Emulator/Log.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <chrono>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <unordered_map>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {


using BindingStageClock = DebugStatsClock;

static uint64_t BindingStageElapsedNs(BindingStageClock::time_point start)
{
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(BindingStageClock::now() - start).count());
}

struct DrawMaterialTraceTexture
{
	int                           descriptor_index = 0;
	int                           slot             = 0;
	int                           start_register   = 0;
	ShaderTextureUsage            usage            = ShaderTextureUsage::Unknown;
	State::ImageSampleOperation   operation        = State::ImageSampleOperation::Regular;
	ShaderGen5SampledTextureShape shape            = ShaderGen5SampledTextureShape::TwoDimensional;
	ShaderTextureResource         guest;
	uint64_t                      guest_addr   = 0;
	uint32_t                      guest_width  = 0;
	uint32_t                      guest_height = 0;
	uint32_t                      guest_pitch  = 0;
	uint32_t                      guest_depth  = 0;
	int                           view         = VulkanImage::VIEW_DEFAULT;
	const char*                   provenance   = "unknown";
	VulkanImage*                  image        = nullptr;
	bool                          has_sampler  = false;
	int                           sampler_slot = -1;
	int                           sampler_index = -1;
	State::ImageSampleOperation   sampler_operation = State::ImageSampleOperation::Regular;
	ShaderSamplerResource         sampler;
	bool                          allow_unorm  = false;
};

struct DrawMaterialTraceSession
{
	static constexpr uint32_t TEXTURES_MAX = 16;
	const DrawMaterialTraceContext* context = nullptr;
	const DrawMaterialTraceContext* draw = nullptr;
	bool                            trace_rt_lifetime = false;
	uint32_t                        ordinal = 0;
	// Filled only while a trace is engaged: every descriptor bind builds a session.
	std::vector<DrawMaterialTraceTexture> textures;
};

static bool RenderTargetLifetimeTraceRequested()
{
	static const bool enabled = []
	{
		const char* value = std::getenv("KYTY_TRACE_RT_LIFETIME");
		return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

static DrawMaterialTraceSession BeginDrawMaterialTrace(const DrawMaterialTraceContext* draw)
{
	DrawMaterialTraceSession session {};
	if (draw == nullptr)
	{
		return session;
	}
	GraphicsInitializeRenderTargetLifetimeTraceOnRenderThread();
	session.context           = draw;
	session.trace_rt_lifetime = RenderTargetLifetimeTraceRequested();

	static const DrawPsTraceConfig config = []
	{
		DrawPsTraceConfig result {};
		const char*       value = std::getenv("KYTY_TRACE_DRAW_PS");
		const char*       limit = std::getenv("KYTY_TRACE_DRAW_PS_LIMIT");
		if (value == nullptr || value[0] == '\0')
		{
			value = std::getenv("KYTY_TRACE_CUBE_SAMPLE");
		}
		if (limit == nullptr || limit[0] == '\0')
		{
			limit = std::getenv("KYTY_TRACE_CUBE_SAMPLE_LIMIT");
		}
		if (limit == nullptr || limit[0] == '\0')
		{
			limit = std::getenv("KYTY_TRACE_DRAW_LIMIT");
		}
		(void)ParseDrawPsTraceConfig(value, limit, &result);
		return result;
	}();
	if (!config.enabled)
	{
		return session;
	}
	if (!DrawPsTraceChecksumMatch(config, draw->ps_checksum))
	{
		return session;
	}
	if (const char* min_present = std::getenv("KYTY_TRACE_DRAW_PS_MIN_PRESENT");
	    min_present != nullptr && min_present[0] != '\0')
	{
		char* end = nullptr;
		const auto parsed = std::strtoul(min_present, &end, 10);
		if (end != min_present && *end == '\0' &&
		    static_cast<uint32_t>(std::max(0, WindowGetPresentedFrameNum())) < static_cast<uint32_t>(parsed))
		{
			return session;
		}
	}

	// Census mode records the first draw of each unique checksum (max 32).
	// Exact-match mode still counts every matching draw up to the same cap.
	if (config.census)
	{
		struct CensusSlot
		{
			std::atomic<uint64_t> checksum {0};
			std::atomic<uint32_t> hits {0};
		};
		static CensusSlot slots[32];
		bool              claimed = false;
		uint32_t          ordinal = 0;
		for (uint32_t i = 0; i < config.limit; ++i)
		{
			uint64_t current = slots[i].checksum.load(std::memory_order_acquire);
			if (current == draw->ps_checksum)
			{
				slots[i].hits.fetch_add(1, std::memory_order_relaxed);
				return session;
			}
			if (current == 0u)
			{
				uint64_t expected = 0;
				if (slots[i].checksum.compare_exchange_strong(expected, draw->ps_checksum, std::memory_order_acq_rel))
				{
					slots[i].hits.store(1, std::memory_order_relaxed);
					claimed = true;
					ordinal = i;
					break;
				}
				if (expected == draw->ps_checksum)
				{
					slots[i].hits.fetch_add(1, std::memory_order_relaxed);
					return session;
				}
			}
		}
		if (!claimed)
		{
			return session;
		}
		session.draw    = draw;
		session.ordinal = ordinal;
		return session;
	}

	static std::atomic_uint32_t trace_count {0};
	const uint32_t ordinal = trace_count.fetch_add(1, std::memory_order_relaxed);
	if (ordinal >= config.limit)
	{
		return session;
	}
	session.draw    = draw;
	session.ordinal = ordinal;
	return session;
}

// The decoder's count is reported unchanged by the trace; only the traversal of
// the fixed arrays is bounded, so an excessive count cannot read past them.
static int FindDrawMaterialTraceSamplerIndex(const ShaderSamplerResources& samplers, int slot, int descriptor_index)
{
	const int count = std::min(samplers.samplers_num, ShaderSamplerResources::RES_MAX);
	for (int i = 0; i < count; ++i)
	{
		if (samplers.slots[i] == slot)
		{
			return i;
		}
	}
	if (descriptor_index >= 0 && descriptor_index < count)
	{
		return descriptor_index;
	}
	return -1;
}

static void TraceRenderTargetLifetimeSample(const DrawMaterialTraceContext* draw, int descriptor_index, uint64_t guest_addr,
	                                         uint32_t width, uint32_t height, VulkanImage* image, int view, int bound_index,
	                                         const char* provenance, bool rt_exact);

static void RecordDrawMaterialTraceTexture(DrawMaterialTraceSession* session, int descriptor_index,
	                                         const ShaderTextureDescriptor& descriptor, const ShaderTextureResource& guest,
	                                         uint64_t guest_addr, uint32_t width, uint32_t height, uint32_t pitch,
	                                         uint32_t depth, VulkanImage* image, int view, const char* provenance,
	                                         const ShaderTextureResources* textures, const ShaderSamplerResources* samplers)
{
	if (session == nullptr)
	{
		return;
	}
	if (session->draw == nullptr || session->textures.size() >= DrawMaterialTraceSession::TEXTURES_MAX)
	{
		return;
	}
	auto& record            = session->textures.emplace_back();
	record.descriptor_index = descriptor_index;
	record.slot             = descriptor.slot;
	record.start_register   = descriptor.start_register;
	record.usage            = descriptor.usage;
	record.operation        = descriptor.sample_operation;
	record.shape            = ShaderResolvedSampledTextureShape(descriptor);
	record.guest            = guest;
	record.guest_addr       = guest_addr;
	record.guest_width      = width;
	record.guest_height     = height;
	record.guest_pitch      = pitch;
	record.guest_depth      = depth;
	record.image            = image;
	record.view             = view;
	record.provenance       = provenance;
	if (samplers == nullptr)
	{
		return;
	}
	const int sampler_index = FindDrawMaterialTraceSamplerIndex(*samplers, descriptor.slot, descriptor_index);
	if (sampler_index < 0)
	{
		return;
	}
	record.has_sampler       = true;
	record.sampler_slot      = samplers->slots[sampler_index];
	record.sampler_index     = sampler_index;
	record.sampler_operation = samplers->operations[sampler_index];
	record.sampler           = samplers->samplers[sampler_index];
	record.allow_unorm       = textures != nullptr && BindSamplerAllowsUnnormalized(*textures, record.sampler_index);
}

static void EmitDrawMaterialTraceStorage(FILE* out, uint32_t ordinal, const char* stage, const ShaderStorageResources& storage);

static FILE* DrawMaterialTraceFile()
{
	static FILE* file = []() -> FILE*
	{
		const char* path = std::getenv("KYTY_TRACE_DRAW_PS_LOG");
		if (path != nullptr && path[0] != '\0')
		{
			if (FILE* opened = std::fopen(path, "w"); opened != nullptr)
			{
				return opened;
			}
		}
		return stderr;
	}();
	return file;
}

struct RenderTargetLifetimeTarget
{
	uint64_t guest_addr = 0;
	uint64_t host_id    = 0;
};

struct RenderTargetLifetimeDepthHistoryEntry
{
	bool     valid           = false;
	uint64_t sequence        = 0;
	int      present         = 0;
	uint64_t submit_id       = 0;
	bool     indexed         = false;
	uint32_t guest_count     = 0;
	uint64_t ps_checksum     = 0;
	uint64_t vs_checksum     = 0;
	uint64_t depth_addr      = 0;
	uint64_t depth_host_id   = 0;
	uint64_t z_read          = 0;
	uint64_t z_write         = 0;
	uint32_t rp_load         = 0;
	uint32_t rp_initial      = 0;
	uint32_t rp_final        = 0;
	uint32_t host_layout     = 0;
	bool     depth_test      = false;
	bool     depth_write     = false;
	uint32_t depth_compare   = 0;
	bool     depth_clear     = false;
	float    depth_clear_value = 0.0f;
	bool     suppress_write  = false;
	uint32_t clear_path      = 0;
	bool     htile           = false;
	uint64_t htile_addr      = 0;
	bool     host_compressed = false;
};

static constexpr uint32_t kRenderTargetLifetimeDepthHistoryCapacity = 256u;
static constexpr uint32_t kRenderTargetLifetimeDepthClearCapacity   = 64u;

struct RenderTargetLifetimeState
{
	std::mutex                 mutex;
	bool                       enabled = false;
	RenderTargetLifetimeDepthFilter depth_filter {};
	RenderTargetLifetimeColorAddressFilter color_filter {};
	RenderTargetLifetimeColorFormatFilter color_format_filter {};
	uint32_t                   after_capture_ordinal = 0;
	uint64_t                   baseline_capture_count = 0;
	std::atomic_bool           after_capture_open {false};
	std::atomic<RenderTargetLifetimeAgentArmState> agent_arm_state {RenderTargetLifetimeAgentArmState::Disabled};
	bool                       probe_color_target = false;
	uint32_t                   limit   = 64;
	uint32_t                   min_present = 0;
	uint32_t                   events  = 0;
	uint32_t                   depth_events = 0;
	uint32_t                   feedback_events = 0;
	uint32_t                   event_sequence = 0;
	uint32_t                   probe_depth_attempts = 0;
	uint32_t                   depth_history_next = 0;
	uint32_t                   depth_history_count = 0;
	uint64_t                   depth_clear_sequence = 0;
	RenderTargetLifetimeTarget targets[2] {};
	RenderTargetLifetimeTarget derived_targets[2] {};
	RenderTargetLifetimeTarget depth_targets[2] {};
	int                         depth_armed_present[2] {-1, -1};
	RenderTargetLifetimeDepthHistoryEntry depth_history[kRenderTargetLifetimeDepthHistoryCapacity] {};
	RenderTargetLifetimeDepthHistoryEntry depth_last_clear[kRenderTargetLifetimeDepthClearCapacity] {};
};

static std::atomic<RenderTargetLifetimeState*> g_render_target_lifetime_trace_state {nullptr};

static RenderTargetLifetimeState& RenderTargetLifetimeTraceState()
{
	static RenderTargetLifetimeState state;
	static std::once_flag             initialized;
	std::call_once(initialized, []
	{
		[&]() {
			state.enabled = RenderTargetLifetimeTraceRequested();
		if (!ParseRenderTargetLifetimeDepthFilter(std::getenv("KYTY_TRACE_RT_LIFETIME_DEPTH_ADDR"),
		                                          std::getenv("KYTY_TRACE_RT_LIFETIME_DEPTH_EXTENT"),
		                                          std::getenv("KYTY_TRACE_RT_LIFETIME_DEPTH_FORMAT"), &state.depth_filter))
		{
			state.enabled = false;
			return;
		}
		if (!ParseRenderTargetLifetimeColorAddressFilter(std::getenv("KYTY_TRACE_RT_LIFETIME_COLOR_ADDR"),
		                                                 &state.color_filter))
		{
			state.enabled = false;
			return;
		}
		if (!ParseRenderTargetLifetimeColorFormatFilter(std::getenv("KYTY_TRACE_RT_LIFETIME_COLOR_FORMAT"),
		                                                &state.color_format_filter))
		{
			state.enabled = false;
			return;
		}
		if (!ParseRenderTargetLifetimeAfterCapture(std::getenv("KYTY_TRACE_RT_LIFETIME_AFTER_CAPTURE"),
		                                           &state.after_capture_ordinal))
		{
			state.enabled = false;
			return;
		}
		state.baseline_capture_count = WindowGetSuccessfulManualCaptureCount();
		if (const char* agent_arm = std::getenv("KYTY_AGENT_TRACE_RT_LIFETIME_ARM");
		    agent_arm != nullptr && agent_arm[0] != '\0')
		{
			state.agent_arm_state.store(std::strcmp(agent_arm, "1") == 0 ? RenderTargetLifetimeAgentArmState::Idle
			                                                                  : RenderTargetLifetimeAgentArmState::Disabled,
			                            std::memory_order_relaxed);
		}
		if (const char* probe_target = std::getenv("KYTY_TRACE_RT_LIFETIME_MRT_PROBE");
		    probe_target != nullptr && probe_target[0] != '\0')
		{
			if (std::strcmp(probe_target, "1") != 0)
			{
				state.enabled = false;
				return;
			}
			state.probe_color_target = true;
		}
		if (!RenderTargetLifetimeTraceSelectorsCompatible(state.depth_filter, state.color_filter, state.color_format_filter,
		                                                  state.probe_color_target))
		{
			state.enabled = false;
			return;
		}
		if (const char* limit = std::getenv("KYTY_TRACE_RT_LIFETIME_LIMIT"); limit != nullptr && limit[0] != '\0')
		{
			char*      end    = nullptr;
			const auto parsed = std::strtoul(limit, &end, 10);
			if (end != limit && *end == '\0')
			{
				state.limit = static_cast<uint32_t>(std::clamp(parsed, 1ul, 128ul));
			}
		}
		if (const char* min_present = std::getenv("KYTY_TRACE_RT_LIFETIME_MIN_PRESENT");
		    min_present != nullptr && min_present[0] != '\0')
		{
			char*      end    = nullptr;
			const auto parsed = std::strtoul(min_present, &end, 10);
			if (end != min_present && *end == '\0')
			{
				state.min_present = static_cast<uint32_t>(std::min(parsed, static_cast<unsigned long>(UINT32_MAX)));
			}
		}
		}();
		g_render_target_lifetime_trace_state.store(&state, std::memory_order_release);
	});
	return state;
}

void GraphicsInitializeRenderTargetLifetimeTraceOnRenderThread()
{
	(void)RenderTargetLifetimeTraceState();
}

static bool RenderTargetLifetimeTraceGateOpen(RenderTargetLifetimeState& state)
{
	if (state.after_capture_ordinal != 0u && !state.after_capture_open.load(std::memory_order_acquire))
	{
		if (!RenderTargetLifetimeAfterCaptureEligible(state.after_capture_ordinal, state.baseline_capture_count,
		                                              WindowGetSuccessfulManualCaptureCount()))
		{
			return false;
		}
		state.after_capture_open.store(true, std::memory_order_release);
	}
	const uint32_t present = static_cast<uint32_t>(std::max(0, WindowGetPresentedFrameNum()));
	return RenderTargetLifetimeAgentArmGateOpen(&state.agent_arm_state, present >= state.min_present);
}

RenderTargetLifetimeTraceArmResult GraphicsRequestRenderTargetLifetimeTraceArm()
{
	auto* state = g_render_target_lifetime_trace_state.load(std::memory_order_acquire);
	if (state == nullptr)
	{
		return RenderTargetLifetimeTraceArmResult::NotReady;
	}
	if (!state->enabled)
	{
		return RenderTargetLifetimeTraceArmResult::TraceDisabled;
	}
	switch (RenderTargetLifetimeAgentArmRequest(&state->agent_arm_state))
	{
		case RenderTargetLifetimeAgentArmRequestResult::Armed: return RenderTargetLifetimeTraceArmResult::Armed;
		case RenderTargetLifetimeAgentArmRequestResult::Disabled:
			return RenderTargetLifetimeTraceArmResult::AgentArmDisabled;
		case RenderTargetLifetimeAgentArmRequestResult::AlreadyPending:
			return RenderTargetLifetimeTraceArmResult::AlreadyPending;
		case RenderTargetLifetimeAgentArmRequestResult::AlreadyOpen:
			return RenderTargetLifetimeTraceArmResult::AlreadyOpen;
		default: return RenderTargetLifetimeTraceArmResult::AgentArmDisabled;
	}
}

static void StoreRenderTargetLifetimeProbeDepthClearLocked(
    RenderTargetLifetimeState* state, RenderTargetLifetimeDepthHistoryEntry entry)
{
	if (state == nullptr || !entry.valid ||
	    (entry.rp_load != static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR) && !entry.depth_clear))
	{
		return;
	}
	entry.sequence = ++state->depth_clear_sequence;
	uint32_t clear_index = kRenderTargetLifetimeDepthClearCapacity;
	uint64_t oldest_sequence = UINT64_MAX;
	for (uint32_t i = 0; i < kRenderTargetLifetimeDepthClearCapacity; ++i)
	{
		const auto& clear = state->depth_last_clear[i];
		if (clear.valid && clear.depth_addr == entry.depth_addr && clear.depth_host_id == entry.depth_host_id)
		{
			clear_index = i;
			break;
		}
		if (!clear.valid)
		{
			clear_index = i;
			oldest_sequence = 0;
			continue;
		}
		if (clear_index == kRenderTargetLifetimeDepthClearCapacity && clear.sequence < oldest_sequence)
		{
			clear_index      = i;
			oldest_sequence = clear.sequence;
		}
	}
	if (clear_index < kRenderTargetLifetimeDepthClearCapacity)
	{
		state->depth_last_clear[clear_index] = entry;
	}
}

static int RenderTargetLifetimeFindLocked(const RenderTargetLifetimeState& state, uint64_t guest_addr, uint64_t host_id)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.targets[i].host_id != 0 && host_id != 0 && state.targets[i].host_id == host_id)
		{
			return i;
		}
	}
	for (int i = 0; i < 2; ++i)
	{
		if (state.targets[i].guest_addr != 0 && guest_addr != 0 && state.targets[i].guest_addr == guest_addr)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindExactLocked(const RenderTargetLifetimeState& state, uint64_t guest_addr, uint64_t host_id)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.targets[i].guest_addr != 0 && state.targets[i].host_id != 0 && guest_addr != 0 && host_id != 0 &&
		    state.targets[i].guest_addr == guest_addr && state.targets[i].host_id == host_id)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindGuestLocked(const RenderTargetLifetimeState& state, uint64_t guest_addr)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.targets[i].guest_addr != 0 && guest_addr != 0 && state.targets[i].guest_addr == guest_addr)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindHostLocked(const RenderTargetLifetimeState& state, uint64_t host_id)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.targets[i].host_id != 0 && host_id != 0 && state.targets[i].host_id == host_id)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindDerivedLocked(const RenderTargetLifetimeState& state, uint64_t guest_addr, uint64_t host_id)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.derived_targets[i].guest_addr != 0 && state.derived_targets[i].host_id != 0 && guest_addr != 0 && host_id != 0 &&
		    state.derived_targets[i].guest_addr == guest_addr && state.derived_targets[i].host_id == host_id)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindDepthLocked(const RenderTargetLifetimeState& state, uint64_t guest_addr, uint64_t host_id)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.depth_targets[i].guest_addr != 0 && state.depth_targets[i].host_id != 0 && guest_addr != 0 && host_id != 0 &&
		    state.depth_targets[i].guest_addr == guest_addr && state.depth_targets[i].host_id == host_id)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindDepthGuestLocked(const RenderTargetLifetimeState& state, uint64_t guest_addr)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.depth_targets[i].guest_addr != 0 && guest_addr != 0 && state.depth_targets[i].guest_addr == guest_addr)
		{
			return i;
		}
	}
	return -1;
}

static int RenderTargetLifetimeFindDepthHostLocked(const RenderTargetLifetimeState& state, uint64_t host_id)
{
	for (int i = 0; i < 2; ++i)
	{
		if (state.depth_targets[i].host_id != 0 && host_id != 0 && state.depth_targets[i].host_id == host_id)
		{
			return i;
		}
	}
	return -1;
}

static bool RenderTargetLifetimeBeginEventLocked(RenderTargetLifetimeState* state, uint32_t* event)
{
	if (state == nullptr || event == nullptr || !state->enabled)
	{
		return false;
	}
	const uint32_t sample_reserve = std::min(8u, std::max(1u, state->limit / 4u));
	if (state->events >= state->limit - sample_reserve)
	{
		return false;
	}
	state->events++;
	*event = state->event_sequence++;
	return true;
}

static bool RenderTargetLifetimeBeginSampleEventLocked(RenderTargetLifetimeState* state, bool derived, uint32_t* event)
{
	if (state == nullptr || event == nullptr || !state->enabled)
	{
		return false;
	}
	const bool has_derived = state->derived_targets[0].host_id != 0 || state->derived_targets[1].host_id != 0;
	const uint32_t limit   = state->limit - (!derived && has_derived ? 1u : 0u);
	if (state->events >= limit)
	{
		return false;
	}
	state->events++;
	*event = state->event_sequence++;
	return true;
}

static bool RenderTargetLifetimeBeginDepthEventLocked(RenderTargetLifetimeState* state, uint32_t* event)
{
	if (state == nullptr || event == nullptr || !state->enabled || state->depth_events >= state->limit)
	{
		return false;
	}
	state->depth_events++;
	*event = state->event_sequence++;
	return true;
}

static bool RenderTargetLifetimeBeginFeedbackEventLocked(RenderTargetLifetimeState* state, uint32_t* event)
{
	if (state == nullptr || event == nullptr || !state->enabled ||
	    state->feedback_events >= std::min(32u, state->limit))
	{
		return false;
	}
	state->feedback_events++;
	*event = state->event_sequence++;
	return true;
}

static void TraceRenderTargetLifetimeArm(const DrawMaterialTraceContext& draw, uint32_t ordinal)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state))
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	if (static_cast<uint32_t>(present) < state.min_present)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(state.mutex);
	if (state.probe_color_target)
	{
		return;
	}
	if (!state.depth_filter.enabled && draw.color != nullptr)
	{
		for (uint32_t slot = 0; slot < draw.color->targets_num && slot < RenderColorInfo::TARGETS_MAX; ++slot)
		{
			const auto&    target  = draw.color->attachment[slot];
			const uint64_t host_id = target.vulkan_buffer != nullptr ? target.vulkan_buffer->memory.unique_id : 0u;
			if (target.base_addr == 0 || host_id == 0 || target.vulkan_buffer == nullptr ||
			    !RenderTargetLifetimeColorSelectorMatches(
			        state.color_filter, state.color_format_filter, target.base_addr,
			        static_cast<uint32_t>(target.vulkan_buffer->format)))
			{
				continue;
			}
			int target_index = RenderTargetLifetimeFindLocked(state, target.base_addr, host_id);
			if (target_index < 0)
			{
				for (int i = 0; i < 2; ++i)
				{
					if (state.targets[i].guest_addr == 0 && state.targets[i].host_id == 0)
					{
						target_index = i;
						break;
					}
				}
			}
			if (target_index < 0)
			{
				continue;
			}
			const bool newly_armed = state.targets[target_index].guest_addr == 0 && state.targets[target_index].host_id == 0;
			const bool remapped = !newly_armed &&
			                      (state.targets[target_index].guest_addr != target.base_addr ||
			                       state.targets[target_index].host_id != host_id);
			if (remapped)
			{
				state.derived_targets[target_index] = {};
			}
			state.targets[target_index] = {target.base_addr, host_id};
			if (newly_armed)
			{
				uint32_t event = 0;
				if (RenderTargetLifetimeBeginEventLocked(&state, &event))
				{
					std::fprintf(DrawMaterialTraceFile(),
					             "KYTY_TRACE_RT_LIFETIME event=%u kind=ARM target=%d present=%d ordinal=%u"
					             " guest_addr=0x%012" PRIx64 " host_id=%" PRIu64 " extent=%ux%u format=%u\n",
					             event, target_index, std::max(0, WindowGetPresentedFrameNum()), ordinal, target.base_addr, host_id,
					             target.width, target.height,
					             target.vulkan_buffer != nullptr ? static_cast<uint32_t>(target.vulkan_buffer->format) : 0u);
				}
			}
		}
	}
	if (RenderTargetLifetimeColorSelectorEnabled(state.color_filter, state.color_format_filter))
	{
		return;
	}

	const auto* depth = draw.depth;
	if (depth == nullptr || depth->format == VK_FORMAT_UNDEFINED || depth->vulkan_buffer == nullptr ||
	    depth->depth_buffer_vaddr == 0)
	{
		return;
	}
	if (!RenderTargetLifetimeDepthFilterMatches(state.depth_filter, depth->depth_buffer_vaddr, depth->width, depth->height,
	                                           static_cast<uint32_t>(depth->format)))
	{
		return;
	}
	const uint64_t host_id       = depth->vulkan_buffer->memory.unique_id;
	int            target_index  = RenderTargetLifetimeFindDepthLocked(state, depth->depth_buffer_vaddr, host_id);
	bool           remapped      = false;
	uint64_t       old_guest_addr = 0;
	uint64_t       old_host_id    = 0;
	if (target_index < 0)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (state.depth_targets[i].guest_addr == 0 && state.depth_targets[i].host_id == 0)
			{
				target_index = i;
				break;
			}
		}
		if (target_index < 0)
		{
			target_index = RenderTargetLifetimeFindDepthGuestLocked(state, depth->depth_buffer_vaddr);
			if (target_index < 0)
			{
				target_index = RenderTargetLifetimeFindDepthHostLocked(state, host_id);
			}
		}
	}
	if (target_index < 0)
	{
		return;
	}
	old_guest_addr = state.depth_targets[target_index].guest_addr;
	old_host_id    = state.depth_targets[target_index].host_id;
	RenderTargetLifetimeDepthAddressTraceState trace_state {
	    old_guest_addr,
	    old_host_id,
	    state.depth_armed_present[target_index],
	};
	const auto transition = RenderTargetLifetimeDepthAddressTraceArm(
	    state.depth_filter, depth->depth_buffer_vaddr, depth->width, depth->height, static_cast<uint32_t>(depth->format), host_id,
	    std::max(0, WindowGetPresentedFrameNum()), &trace_state);
	if (!transition.accepted)
	{
		return;
	}
	const bool newly_armed = transition.newly_armed;
	remapped                = transition.remapped;
	if (newly_armed || remapped)
	{
		state.depth_targets[target_index]       = {trace_state.guest_addr, trace_state.host_id};
		state.depth_armed_present[target_index] = trace_state.armed_present;
	}
	if (newly_armed || remapped)
	{
		uint32_t event = 0;
		if (RenderTargetLifetimeBeginDepthEventLocked(&state, &event))
		{
			DepthMetaTraceSnapshot meta {};
			const bool meta_available = depth->htile && depth->htile_buffer_vaddr != 0u &&
			                            DepthMetaQueryTraceState(depth->htile_buffer_vaddr, &meta);
			GpuWriteHistorySnapshot writers {};
			const bool writers_available = depth->htile && depth->htile_buffer_vaddr != 0u &&
			                               GpuWriteHistoryQuery(depth->htile_buffer_vaddr, depth->htile_buffer_size, &writers) &&
			                               writers.enabled;
			GpuWriteHistoryEvent last_writer {};
			if (writers_available && writers.entry_count != 0u)
			{
				last_writer = writers.entries[writers.entry_count - 1u];
			}
			GpuMemoryRangeProvenance provenance {};
			const bool provenance_available = depth->htile && depth->htile_buffer_vaddr != 0u &&
			                                  GpuMemoryQueryRangeProvenance(depth->htile_buffer_vaddr,
			                                                                depth->htile_buffer_size, &provenance);
			std::fprintf(DrawMaterialTraceFile(),
			             "KYTY_TRACE_RT_LIFETIME event=%u kind=%s depth_target=%d present=%d ordinal=%u"
			             " old_guest_addr=0x%012" PRIx64 " old_host_id=%" PRIu64
			             " guest_addr=0x%012" PRIx64 " guest_size=%" PRIu64 " host_id=%" PRIu64
			             " extent=%ux%u format=%u htile=%u htile_addr=0x%012" PRIx64 " htile_size=%" PRIu64
			             " meta_available=%u meta_pending=%u pending_seq=%" PRIu64 " pending_source=%u pending_pattern=%u"
			             " pending_word=0x%08x meta_consumed=%u consumed_seq=%" PRIu64 " consumed_source=%u"
			             " consumed_pattern=%u consumed_word=0x%08x writer_enabled=%u writer_covers=%u writer_matches=%u"
			             " writer_truncated=%u writer_last_seq=%" PRIu64 " writer_last_kind=%u writer_last_addr=0x%012" PRIx64
			             " writer_last_size=%" PRIu64 " writer_last_submit=%" PRIu64 "\n",
			             event, remapped ? "DEPTH_REMAP" : "DEPTH_ARM", target_index,
			             state.depth_armed_present[target_index], ordinal, old_guest_addr, old_host_id, depth->depth_buffer_vaddr,
			             depth->depth_buffer_size, host_id, depth->width, depth->height,
			             static_cast<uint32_t>(depth->format), depth->htile ? 1u : 0u, depth->htile_buffer_vaddr,
			             depth->htile_buffer_size, meta_available ? 1u : 0u, meta.pending ? 1u : 0u,
			             meta.pending_event.sequence, static_cast<uint32_t>(meta.pending_event.source),
			             static_cast<uint32_t>(meta.pending_event.pattern.kind), meta.pending_event.pattern.first_word,
			             meta.has_last_consumed ? 1u : 0u, meta.last_consumed.sequence,
			             static_cast<uint32_t>(meta.last_consumed.source),
			             static_cast<uint32_t>(meta.last_consumed.pattern.kind), meta.last_consumed.pattern.first_word,
			             writers_available ? 1u : 0u, writers.covers_query ? 1u : 0u, writers.matching_count,
			             writers.entries_truncated ? 1u : 0u, last_writer.sequence, last_writer.kind, last_writer.guest_addr,
			             last_writer.size, last_writer.submit_id);
			if (provenance_available)
			{
				for (uint32_t i = 0; i < provenance.entry_count; ++i)
				{
					const auto& entry = provenance.entries[i];
					std::fprintf(DrawMaterialTraceFile(),
					             "KYTY_TRACE_RT_LIFETIME kind=DEPTH_META_OBJECT event=%u entry=%u total=%u truncated=%u"
					             " type=%u relation=%u heap=%d object=%d logical=%" PRIu64 " backing=%" PRIu64
					             " origin=%u content=%" PRIu64 " submit=%" PRIu64 " read_only=%u in_use=%u"
					             " writeback=%u dependencies_complete=%u check_hash=%u dirty=%u\n",
					             event, i, provenance.total_count, provenance.truncated ? 1u : 0u,
					             static_cast<uint32_t>(entry.type), static_cast<uint32_t>(entry.relation), entry.heap_id,
					             entry.object_id, entry.logical_generation, entry.backing_generation,
					             static_cast<uint32_t>(entry.content_origin), entry.content_sequence, entry.submit_id,
					             entry.read_only ? 1u : 0u, entry.in_use ? 1u : 0u, entry.write_back_capable ? 1u : 0u,
					             entry.dependencies_complete ? 1u : 0u, entry.check_hash ? 1u : 0u,
					             entry.dirty_registered ? 1u : 0u);
				}
			}
		}
	}
}

void TraceRenderTargetLifetimeSelectProbeColor(const RenderColorInfo& color, uint32_t slot, uint32_t ordinal)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || !state.probe_color_target ||
	    slot >= color.targets_num || slot >= RenderColorInfo::TARGETS_MAX)
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	if (static_cast<uint32_t>(present) < state.min_present)
	{
		return;
	}
	const auto& target  = color.attachment[slot];
	const uint64_t host_id = target.vulkan_buffer != nullptr ? target.vulkan_buffer->memory.unique_id : 0u;
	if (target.base_addr == 0u || host_id == 0u)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(state.mutex);
	const bool remapped = state.targets[0].guest_addr != 0u &&
	                      (state.targets[0].guest_addr != target.base_addr || state.targets[0].host_id != host_id);
	const bool newly_armed = state.targets[0].guest_addr == 0u && state.targets[0].host_id == 0u;
	if (!newly_armed && !remapped)
	{
		return;
	}
	state.targets[0]         = {target.base_addr, host_id};
	state.targets[1]         = {};
	state.derived_targets[0] = {};
	state.derived_targets[1] = {};
	uint32_t event = 0;
	if (RenderTargetLifetimeBeginEventLocked(&state, &event))
	{
		std::fprintf(DrawMaterialTraceFile(),
		             "KYTY_TRACE_RT_LIFETIME event=%u kind=%s target=0 present=%d ordinal=%u"
		             " guest_addr=0x%012" PRIx64 " host_id=%" PRIu64 " extent=%ux%u format=%u\n",
		             event, remapped ? "PROBE_REMAP" : "PROBE_ARM", present, ordinal, target.base_addr, host_id,
		             target.width, target.height,
		             target.vulkan_buffer != nullptr ? static_cast<uint32_t>(target.vulkan_buffer->format) : 0u);
	}
}

static void RecordRenderTargetLifetimeProbeDepthHistoryLocked(RenderTargetLifetimeState* state, uint64_t submit_id,
	                                                            const DrawMaterialTraceContext& draw)
{
	if (state == nullptr || !state->probe_color_target || draw.depth == nullptr || draw.framebuffer == nullptr ||
	    draw.depth->vulkan_buffer == nullptr)
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	const bool possible_writer = draw.framebuffer->depth_load_op == VK_ATTACHMENT_LOAD_OP_CLEAR ||
	                             draw.depth->depth_clear_enable ||
	                             (draw.depth->depth_write_enable && !draw.depth->suppress_depth_write);
	if (!possible_writer)
	{
		return;
	}
	const auto bases = draw.hardware != nullptr ? State::ResolveDepthStencilBasePairs(draw.hardware->GetDepthRenderTarget())
	                                           : HW::DepthRenderTarget {};
	RenderTargetLifetimeDepthHistoryEntry entry {};
	entry.valid            = true;
	entry.present          = present;
	entry.submit_id        = submit_id;
	entry.indexed          = draw.indexed;
	entry.guest_count      = draw.guest_count;
	entry.ps_checksum      = draw.ps_checksum;
	entry.vs_checksum      = draw.vs_checksum;
	entry.depth_addr       = draw.depth->depth_buffer_vaddr;
	entry.depth_host_id    = draw.depth->vulkan_buffer->memory.unique_id;
	entry.z_read           = draw.hardware != nullptr ? bases.z_read_base_addr : draw.depth->depth_buffer_vaddr;
	entry.z_write          = draw.hardware != nullptr ? bases.z_write_base_addr : draw.depth->depth_buffer_vaddr;
	entry.rp_load          = static_cast<uint32_t>(draw.framebuffer->depth_load_op);
	entry.rp_initial       = static_cast<uint32_t>(draw.framebuffer->depth_initial_layout);
	entry.rp_final         = static_cast<uint32_t>(draw.framebuffer->depth_stencil_layout);
	entry.host_layout      = static_cast<uint32_t>(draw.depth->vulkan_buffer->layout);
	entry.depth_test       = draw.depth->depth_test_enable;
	entry.depth_write      = draw.depth->depth_write_enable;
	entry.depth_compare    = static_cast<uint32_t>(draw.depth->depth_compare_op);
	entry.depth_clear      = draw.depth->depth_clear_enable;
	entry.depth_clear_value = draw.depth->depth_clear_value;
	entry.suppress_write   = draw.depth->suppress_depth_write;
	entry.clear_path       = 0u;
	entry.htile            = draw.depth->htile;
	entry.htile_addr       = draw.depth->htile_buffer_vaddr;
	entry.host_compressed  = draw.depth->vulkan_buffer->compressed;
	StoreRenderTargetLifetimeProbeDepthClearLocked(state, entry);
	if (static_cast<uint32_t>(present) < state->min_present)
	{
		return;
	}
	state->depth_history[state->depth_history_next] = entry;
	state->depth_history_next = (state->depth_history_next + 1u) % kRenderTargetLifetimeDepthHistoryCapacity;
	state->depth_history_count =
	    std::min(state->depth_history_count + 1u, kRenderTargetLifetimeDepthHistoryCapacity);
}

void TraceRenderTargetLifetimeDepthClearPass(uint64_t submit_id, const RenderDepthInfo& depth,
	                                           const VulkanFramebuffer& framebuffer)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || !state.probe_color_target ||
	    depth.vulkan_buffer == nullptr ||
	    (framebuffer.depth_load_op != VK_ATTACHMENT_LOAD_OP_CLEAR && !depth.depth_clear_enable))
	{
		return;
	}
	RenderTargetLifetimeDepthHistoryEntry entry {};
	entry.valid             = true;
	entry.present           = std::max(0, WindowGetPresentedFrameNum());
	entry.submit_id         = submit_id;
	entry.depth_addr        = depth.depth_buffer_vaddr;
	entry.depth_host_id     = depth.vulkan_buffer->memory.unique_id;
	entry.z_read            = depth.depth_buffer_vaddr;
	entry.z_write           = depth.depth_buffer_vaddr;
	entry.rp_load           = static_cast<uint32_t>(framebuffer.depth_load_op);
	entry.rp_initial        = static_cast<uint32_t>(framebuffer.depth_initial_layout);
	entry.rp_final          = static_cast<uint32_t>(framebuffer.depth_stencil_layout);
	entry.host_layout       = static_cast<uint32_t>(depth.vulkan_buffer->layout);
	entry.depth_test        = depth.depth_test_enable;
	entry.depth_write       = depth.depth_write_enable;
	entry.depth_compare     = static_cast<uint32_t>(depth.depth_compare_op);
	entry.depth_clear       = depth.depth_clear_enable;
	entry.depth_clear_value = depth.depth_clear_value;
	entry.suppress_write    = depth.suppress_depth_write;
	entry.clear_path        = 1u;
	entry.htile             = depth.htile;
	entry.htile_addr        = depth.htile_buffer_vaddr;
	entry.host_compressed   = depth.vulkan_buffer->compressed;
	std::lock_guard<std::mutex> lock(state.mutex);
	StoreRenderTargetLifetimeProbeDepthClearLocked(&state, entry);
}

void TraceRenderTargetLifetimeProbeDepthAttempt(
    uint64_t submit_id, uint64_t ps_checksum, uint64_t vs_checksum, bool indexed, uint32_t guest_count,
    uint32_t match_ordinal, uint32_t mrt_target, uint32_t export_ordinal, const RenderDepthInfo& depth,
    const VulkanFramebuffer& framebuffer, const HW::Context& hardware, const VulkanSampleLocationState& sample_locations)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || !state.probe_color_target)
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	if (static_cast<uint32_t>(present) < state.min_present)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(state.mutex);
	static constexpr uint32_t kMaxProbeDepthAttempts = 8u;
	if (state.probe_depth_attempts >= kMaxProbeDepthAttempts)
	{
		return;
	}
	const uint32_t attempt = state.probe_depth_attempts++;
	const auto bases = State::ResolveDepthStencilBasePairs(hardware.GetDepthRenderTarget());
	const uint64_t depth_host_id = depth.vulkan_buffer != nullptr ? depth.vulkan_buffer->memory.unique_id : 0u;
	const uint32_t host_width     = depth.vulkan_buffer != nullptr ? depth.vulkan_buffer->extent.width : 0u;
	const uint32_t host_height    = depth.vulkan_buffer != nullptr ? depth.vulkan_buffer->extent.height : 0u;
	const uint32_t host_layout =
	    depth.vulkan_buffer != nullptr ? static_cast<uint32_t>(depth.vulkan_buffer->layout) : 0u;
	const uint32_t host_compressed = depth.vulkan_buffer != nullptr && depth.vulkan_buffer->compressed ? 1u : 0u;
	std::fprintf(
	    DrawMaterialTraceFile(),
	    "KYTY_TRACE_RT_LIFETIME kind=PROBE_DEPTH_ATTEMPT attempt=%u present=%d submit=%" PRIu64
	    " m=%u mrt=%u ord=%u indexed=%u guest_count=%u ps=0x%016" PRIx64 " vs=0x%016" PRIx64
	    " z_addr=0x%012" PRIx64 " z_read=0x%012" PRIx64 " z_write=0x%012" PRIx64 " z_size=%" PRIu64
	    " st_addr=0x%012" PRIx64 " st_read=0x%012" PRIx64 " st_write=0x%012" PRIx64 " st_size=%" PRIu64
	    " depth_host_id=%" PRIu64 " format=%u guest_extent=%ux%u host_extent=%ux%u samples=%u host_layout=%u"
	    " rp_load=%u rp_initial=%u rp_final=%u test=%u write=%u compare=%u bounds=%u:%.9g:%.9g"
	    " clear=%u:%.9g suppress_write=%u stencil=%u clear_stencil=%u:%u"
	    " htile=%u htile_addr=0x%012" PRIx64 " htile_size=%" PRIu64 " htile_swizzle=0x%" PRIx64
	    " depth_swizzle=0x%" PRIx64 " stencil_swizzle=0x%" PRIx64 " compression=%u:%u:%u"
	    " sample_locations=%u:%u:%u:%u\n",
	    attempt, present, submit_id, match_ordinal, mrt_target, export_ordinal, indexed ? 1u : 0u, guest_count,
	    ps_checksum, vs_checksum, depth.depth_buffer_vaddr, bases.z_read_base_addr, bases.z_write_base_addr,
	    depth.depth_buffer_size, depth.stencil_buffer_vaddr, bases.stencil_read_base_addr, bases.stencil_write_base_addr,
	    depth.stencil_buffer_size, depth_host_id, static_cast<uint32_t>(depth.format), depth.width, depth.height,
	    host_width, host_height, static_cast<uint32_t>(depth.samples), host_layout,
	    static_cast<uint32_t>(framebuffer.depth_load_op), static_cast<uint32_t>(framebuffer.depth_initial_layout),
	    static_cast<uint32_t>(framebuffer.depth_stencil_layout), depth.depth_test_enable ? 1u : 0u,
	    depth.depth_write_enable ? 1u : 0u, static_cast<uint32_t>(depth.depth_compare_op),
	    depth.depth_bounds_test_enable ? 1u : 0u, static_cast<double>(depth.depth_min_bounds),
	    static_cast<double>(depth.depth_max_bounds), depth.depth_clear_enable ? 1u : 0u,
	    static_cast<double>(depth.depth_clear_value), depth.suppress_depth_write ? 1u : 0u,
	    depth.stencil_test_enable ? 1u : 0u, depth.stencil_clear_enable ? 1u : 0u,
	    static_cast<uint32_t>(depth.stencil_clear_value), depth.htile ? 1u : 0u, depth.htile_buffer_vaddr,
	    depth.htile_buffer_size, depth.htile_tile_swizzle, depth.depth_tile_swizzle, depth.stencil_tile_swizzle,
	    host_compressed, depth.update_compression_state ? 1u : 0u, depth.compressed_after_draw ? 1u : 0u,
	    sample_locations.enabled,
	    sample_locations.grid_size.width, sample_locations.grid_size.height, sample_locations.location_count);
	for (const auto& clear: state.depth_last_clear)
	{
		if (!clear.valid || clear.depth_addr != depth.depth_buffer_vaddr || clear.depth_host_id != depth_host_id)
		{
			continue;
		}
		std::fprintf(
		    DrawMaterialTraceFile(),
		    "KYTY_TRACE_RT_LIFETIME kind=PROBE_DEPTH_LAST_CLEAR attempt=%u present=%d submit=%" PRIu64
		    " before_min=%u path=%u indexed=%u guest_count=%u ps=0x%016" PRIx64 " vs=0x%016" PRIx64
		    " z_read=0x%012" PRIx64 " z_write=0x%012" PRIx64 " load=%u initial=%u final=%u host_layout=%u"
		    " clear=%u:%.9g write=%u compare=%u suppress=%u htile=%u:0x%012" PRIx64 " compressed=%u\n",
		    attempt, clear.present, clear.submit_id,
		    static_cast<uint32_t>(clear.present) < state.min_present ? 1u : 0u, clear.clear_path,
		    clear.indexed ? 1u : 0u,
		    clear.guest_count, clear.ps_checksum, clear.vs_checksum, clear.z_read, clear.z_write, clear.rp_load,
		    clear.rp_initial, clear.rp_final, clear.host_layout, clear.depth_clear ? 1u : 0u,
		    static_cast<double>(clear.depth_clear_value), clear.depth_write ? 1u : 0u, clear.depth_compare,
		    clear.suppress_write ? 1u : 0u, clear.htile ? 1u : 0u, clear.htile_addr,
		    clear.host_compressed ? 1u : 0u);
		break;
	}
	uint32_t emitted       = 0u;
	bool     clear_emitted = false;
	for (uint32_t age = 0u; age < state.depth_history_count; ++age)
	{
		const uint32_t index = (state.depth_history_next + kRenderTargetLifetimeDepthHistoryCapacity - 1u - age) %
		                       kRenderTargetLifetimeDepthHistoryCapacity;
		const auto& history = state.depth_history[index];
		if (!history.valid || history.depth_addr != depth.depth_buffer_vaddr || history.depth_host_id != depth_host_id)
		{
			continue;
		}
		if (emitted < 8u)
		{
			std::fprintf(
			    DrawMaterialTraceFile(),
			    "KYTY_TRACE_RT_LIFETIME kind=PROBE_DEPTH_HISTORY attempt=%u age=%u present=%d submit=%" PRIu64
			    " indexed=%u guest_count=%u ps=0x%016" PRIx64 " vs=0x%016" PRIx64
			    " z_read=0x%012" PRIx64 " z_write=0x%012" PRIx64 " load=%u initial=%u final=%u host_layout=%u"
			    " test=%u write=%u compare=%u clear=%u:%.9g suppress=%u htile=%u:0x%012" PRIx64
			    " compressed=%u\n",
			    attempt, age, history.present, history.submit_id, history.indexed ? 1u : 0u, history.guest_count,
			    history.ps_checksum, history.vs_checksum, history.z_read, history.z_write, history.rp_load,
			    history.rp_initial, history.rp_final, history.host_layout, history.depth_test ? 1u : 0u,
			    history.depth_write ? 1u : 0u, history.depth_compare, history.depth_clear ? 1u : 0u,
			    static_cast<double>(history.depth_clear_value), history.suppress_write ? 1u : 0u,
			    history.htile ? 1u : 0u, history.htile_addr, history.host_compressed ? 1u : 0u);
			emitted++;
		}
		if (!clear_emitted && (history.rp_load == static_cast<uint32_t>(VK_ATTACHMENT_LOAD_OP_CLEAR) || history.depth_clear))
		{
			std::fprintf(DrawMaterialTraceFile(),
			             "KYTY_TRACE_RT_LIFETIME kind=PROBE_DEPTH_CLEAR_HISTORY attempt=%u age=%u present=%d submit=%" PRIu64
			             " guest_count=%u ps=0x%016" PRIx64 " load=%u clear=%u:%.9g write=%u compare=%u\n",
			             attempt, age, history.present, history.submit_id, history.guest_count, history.ps_checksum,
			             history.rp_load, history.depth_clear ? 1u : 0u,
			             static_cast<double>(history.depth_clear_value), history.depth_write ? 1u : 0u,
			             history.depth_compare);
			clear_emitted = true;
		}
		if (emitted >= 8u && clear_emitted)
		{
			break;
		}
	}
}

void TraceRenderTargetLifetimeDraw(uint64_t submit_id, const DrawMaterialTraceContext& draw)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || draw.framebuffer == nullptr)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(state.mutex);
	RecordRenderTargetLifetimeProbeDepthHistoryLocked(&state, submit_id, draw);
	if (!state.depth_filter.enabled && draw.color != nullptr)
	{
		for (uint32_t slot = 0; slot < draw.color->targets_num && slot < RenderColorInfo::TARGETS_MAX; ++slot)
		{
			if (!RenderColorSlotActive(*draw.color, slot))
			{
				continue;
			}
			const auto&    target  = draw.color->attachment[slot];
			const uint64_t host_id = target.vulkan_buffer != nullptr ? target.vulkan_buffer->memory.unique_id : 0u;
			const int      target_index = RenderTargetLifetimeFindLocked(state, target.base_addr, host_id);
			uint32_t       event = 0;
			if (target_index < 0 || !RenderTargetLifetimeBeginEventLocked(&state, &event))
			{
				continue;
			}
			uint32_t color_mask    = draw.color_mask;
			uint32_t blend_enable = draw.blend_enable;
			if (draw.hardware != nullptr)
			{
				color_mask = State::ResolveColorWriteAgainstDepth(
				    State::ResolveColorWriteMask(draw.hardware->GetRenderTargetMask(),
				                                 draw.hardware->GetShaderRegisters().m_cbShaderMask, slot),
				    draw.hardware->GetDepthControl().color_writes_on_depth_pass_disable,
				    draw.hardware->GetDepthControl().color_writes_on_depth_fail_enable);
				blend_enable = draw.hardware->GetBlendControl(slot).enable ? 1u : 0u;
			}
			std::fprintf(DrawMaterialTraceFile(),
			             "KYTY_TRACE_RT_LIFETIME event=%u kind=WRITE target=%d present=%d submit=%" PRIu64
			             " indexed=%u guest_count=%u ps=0x%016" PRIx64 " guest_addr=0x%012" PRIx64 " host_id=%" PRIu64
			             " load_op=%u initial_layout=%u host_layout=%u mask=0x%x blend=%u depth=%u:%u\n",
			             event, target_index, std::max(0, WindowGetPresentedFrameNum()), submit_id, draw.indexed ? 1u : 0u,
			             draw.guest_count, draw.ps_checksum, target.base_addr, host_id,
			             static_cast<uint32_t>(draw.framebuffer->color_load_op[slot]),
			             static_cast<uint32_t>(draw.framebuffer->color_initial_layout[slot]),
			             target.vulkan_buffer != nullptr ? static_cast<uint32_t>(target.vulkan_buffer->layout) : 0u,
			             color_mask, blend_enable, draw.depth != nullptr && draw.depth->depth_test_enable ? 1u : 0u,
			             draw.depth != nullptr && draw.depth->depth_write_enable ? 1u : 0u);
		}
	}
	if (RenderTargetLifetimeColorSelectorEnabled(state.color_filter, state.color_format_filter) || state.probe_color_target)
	{
		return;
	}

	const auto* depth = draw.depth;
	if (depth == nullptr || depth->format == VK_FORMAT_UNDEFINED || depth->vulkan_buffer == nullptr ||
	    depth->depth_buffer_vaddr == 0)
	{
		return;
	}
	if (!RenderTargetLifetimeDepthFilterMatches(state.depth_filter, depth->depth_buffer_vaddr, depth->width, depth->height,
	                                           static_cast<uint32_t>(depth->format)))
	{
		return;
	}
	const uint64_t host_id      = depth->vulkan_buffer->memory.unique_id;
	int            target_index = RenderTargetLifetimeFindDepthLocked(state, depth->depth_buffer_vaddr, host_id);
	if (target_index < 0)
	{
		const int guest_match = RenderTargetLifetimeFindDepthGuestLocked(state, depth->depth_buffer_vaddr);
		const int host_match  = RenderTargetLifetimeFindDepthHostLocked(state, host_id);
		target_index          = guest_match >= 0 ? guest_match : host_match;
		if (target_index >= 0)
		{
			uint32_t event = 0;
			if (RenderTargetLifetimeBeginDepthEventLocked(&state, &event))
			{
				std::fprintf(DrawMaterialTraceFile(),
				             "KYTY_TRACE_RT_LIFETIME event=%u kind=DEPTH_IDENTITY_MISMATCH depth_target=%d present=%d"
				             " submit=%" PRIu64 " tracked_addr=0x%012" PRIx64 " tracked_host_id=%" PRIu64
				             " current_addr=0x%012" PRIx64 " current_host_id=%" PRIu64 "\n",
				             event, target_index, std::max(0, WindowGetPresentedFrameNum()), submit_id,
				             state.depth_targets[target_index].guest_addr, state.depth_targets[target_index].host_id,
				             depth->depth_buffer_vaddr, host_id);
			}
		}
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	const RenderTargetLifetimeDepthAddressTraceState trace_state {
	    state.depth_targets[target_index].guest_addr,
	    state.depth_targets[target_index].host_id,
	    state.depth_armed_present[target_index],
	};
	if (!RenderTargetLifetimeDepthAddressTraceUseEligible(state.depth_filter, depth->depth_buffer_vaddr, depth->width,
	                                                      depth->height, static_cast<uint32_t>(depth->format), host_id, present,
	                                                      trace_state))
	{
		return;
	}
	uint32_t event = 0;
	if (!RenderTargetLifetimeBeginDepthEventLocked(&state, &event))
	{
		return;
	}
	uint64_t read_base          = depth->depth_buffer_vaddr;
	uint64_t write_base         = depth->depth_buffer_vaddr;
	uint64_t stencil_read_base  = depth->stencil_buffer_vaddr;
	uint64_t stencil_write_base = depth->stencil_buffer_vaddr;
	if (draw.hardware != nullptr)
	{
		const auto bases = State::ResolveDepthStencilBasePairs(draw.hardware->GetDepthRenderTarget());
		read_base          = bases.z_read_base_addr;
		write_base         = bases.z_write_base_addr;
		stencil_read_base  = bases.stencil_read_base_addr;
		stencil_write_base = bases.stencil_write_base_addr;
	}
	std::fprintf(DrawMaterialTraceFile(),
	             "KYTY_TRACE_RT_LIFETIME event=%u kind=DEPTH_USE depth_target=%d present=%d submit=%" PRIu64
	             " indexed=%u ps=0x%016" PRIx64 " vs=0x%016" PRIx64 " guest_count=%u"
	             " read_addr=0x%012" PRIx64 " write_addr=0x%012" PRIx64
	             " stencil_read=0x%012" PRIx64 " stencil_write=0x%012" PRIx64
	             " host_id=%" PRIu64 " load_op=%u initial_layout=%u final_layout=%u host_layout=%u"
	             " test=%u write=%u compare=%u depth_clear=%u stencil_clear=%u clear_value=%.9g suppress_write=%u"
	             " htile=%u htile_addr=0x%012" PRIx64 " htile_size=%" PRIu64 "\n",
	             event, target_index, present, submit_id, draw.indexed ? 1u : 0u,
	             draw.ps_checksum, draw.vs_checksum, draw.guest_count, read_base, write_base, stencil_read_base,
	             stencil_write_base, host_id, static_cast<uint32_t>(draw.framebuffer->depth_load_op),
	             static_cast<uint32_t>(draw.framebuffer->depth_initial_layout),
	             static_cast<uint32_t>(draw.framebuffer->depth_stencil_layout), static_cast<uint32_t>(depth->vulkan_buffer->layout),
	             depth->depth_test_enable ? 1u : 0u, depth->depth_write_enable ? 1u : 0u,
	             static_cast<uint32_t>(depth->depth_compare_op), depth->depth_clear_enable ? 1u : 0u,
	             depth->stencil_clear_enable ? 1u : 0u,
	             static_cast<double>(depth->depth_clear_value), depth->suppress_depth_write ? 1u : 0u, depth->htile ? 1u : 0u,
	             depth->htile_buffer_vaddr, depth->htile_buffer_size);
}

void TraceRenderTargetLifetimePassBegin(uint64_t submit_id, const RenderColorInfo& color,
	                                    const VulkanFramebuffer& framebuffer)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || state.depth_filter.enabled ||
	    !RenderColorHasActiveTarget(color))
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	if (static_cast<uint32_t>(present) < state.min_present)
	{
		return;
	}

	std::lock_guard<std::mutex> lock(state.mutex);
	for (uint32_t slot = 0; slot < color.targets_num && slot < RenderColorInfo::TARGETS_MAX; ++slot)
	{
		if (!RenderColorSlotActive(color, slot))
		{
			continue;
		}
		const auto& target = color.attachment[slot];
		if (target.base_addr == 0 || target.vulkan_buffer == nullptr)
		{
			continue;
		}
		const uint64_t host_id = target.vulkan_buffer->memory.unique_id;
		const int exact_target = RenderTargetLifetimeFindExactLocked(state, target.base_addr, host_id);
		const int guest_target = RenderTargetLifetimeFindGuestLocked(state, target.base_addr);
		const int host_target  = RenderTargetLifetimeFindHostLocked(state, host_id);
		const int target_index = exact_target >= 0 ? exact_target : (guest_target >= 0 ? guest_target : host_target);
		if (target_index < 0)
		{
			continue;
		}
		uint32_t event = 0;
		if (!RenderTargetLifetimeBeginEventLocked(&state, &event))
		{
			continue;
		}
		std::fprintf(DrawMaterialTraceFile(),
		             "KYTY_TRACE_RT_LIFETIME event=%u kind=%s target=%d present=%d submit=%" PRIu64
		             " slot=%u tracked_addr=0x%012" PRIx64 " tracked_host_id=%" PRIu64
		             " guest_addr=0x%012" PRIx64 " host_id=%" PRIu64
		             " old_layout=%u initial_layout=%u load_op=%u cmask_fast_clear=%u"
		             " clear_word0=0x%08x clear_word1=0x%08x extent=%ux%u format=%u\n",
		             event, exact_target >= 0 ? "PASS_BEGIN" : "PASS_BEGIN_IDENTITY_MISMATCH", target_index, present,
		             submit_id, slot, state.targets[target_index].guest_addr, state.targets[target_index].host_id,
		             target.base_addr, host_id, static_cast<uint32_t>(target.vulkan_buffer->layout),
		             static_cast<uint32_t>(framebuffer.color_initial_layout[slot]),
		             static_cast<uint32_t>(framebuffer.color_load_op[slot]), target.cmask_fast_clear_enable ? 1u : 0u,
		             target.clear_word0, target.clear_word1, target.width, target.height,
		             static_cast<uint32_t>(target.vulkan_buffer->format));
	}
}

static void TraceRenderTargetLifetimeSample(const DrawMaterialTraceContext* draw, int descriptor_index, uint64_t guest_addr,
	                                         uint32_t width, uint32_t height, VulkanImage* image, int view, int bound_index,
	                                         const char* provenance, bool rt_exact)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || draw == nullptr || image == nullptr)
	{
		return;
	}
	if (state.depth_filter.enabled)
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	if (static_cast<uint32_t>(present) < state.min_present)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(state.mutex);
	int target_index = RenderTargetLifetimeFindLocked(state, guest_addr, image->memory.unique_id);
	const int derived_index = RenderTargetLifetimeFindDerivedLocked(state, guest_addr, image->memory.unique_id);
	bool primary_exact = target_index >= 0 && state.targets[target_index].guest_addr == guest_addr &&
	                     state.targets[target_index].host_id == image->memory.unique_id;
	uint64_t destination_addr = 0;
	uint64_t destination_id   = 0;
	uint32_t destination_width  = 0;
	uint32_t destination_height = 0;
	uint32_t destination_format = 0;
	if (draw->color != nullptr)
	{
		if (const auto* destination = RenderColorFirstConfiguredAttachment(*draw->color); destination != nullptr)
		{
			destination_addr = destination->base_addr;
			if (destination->vulkan_buffer != nullptr)
			{
				destination_id     = destination->vulkan_buffer->memory.unique_id;
				destination_width  = destination->vulkan_buffer->extent.width;
				destination_height = destination->vulkan_buffer->extent.height;
				destination_format = static_cast<uint32_t>(destination->vulkan_buffer->format);
			}
		}
	}
	const bool smaller_destination = destination_addr != 0 && destination_addr != guest_addr && destination_id != 0 &&
	                                 destination_id != image->memory.unique_id && destination_width != 0 &&
	                                 destination_height != 0 &&
	                                 (destination_width < image->extent.width || destination_height < image->extent.height);
	if (!primary_exact && derived_index < 0 && smaller_destination && rt_exact && !state.probe_color_target &&
	    RenderTargetLifetimeColorSelectorMatches(state.color_filter, state.color_format_filter, guest_addr,
	                                             static_cast<uint32_t>(image->format)))
	{
		int promoted_index = -1;
		for (int i = 0; i < 2; ++i)
		{
			if (state.targets[i].guest_addr == 0 && state.targets[i].host_id == 0)
			{
				promoted_index = i;
				break;
			}
		}
		if (promoted_index < 0)
		{
			for (int i = 0; i < 2; ++i)
			{
				if (state.derived_targets[i].guest_addr == 0 && state.derived_targets[i].host_id == 0)
				{
					promoted_index = i;
					break;
				}
			}
		}
		if (promoted_index >= 0)
		{
			target_index                           = promoted_index;
			state.targets[target_index]            = {guest_addr, image->memory.unique_id};
			state.derived_targets[target_index]    = {};
			primary_exact                          = true;
		}
	}
	const bool derived_match = derived_index >= 0;
	if (!primary_exact && !derived_match)
	{
		return;
	}
	bool derived_arm = false;
	if (primary_exact && smaller_destination)
	{
		state.derived_targets[target_index] = {destination_addr, destination_id};
		derived_arm                        = true;
	}
	uint32_t event = 0;
	if (!RenderTargetLifetimeBeginSampleEventLocked(&state, derived_match, &event))
	{
		return;
	}
	std::fprintf(DrawMaterialTraceFile(),
	             "KYTY_TRACE_RT_LIFETIME event=%u kind=%s target=%d present=%d ps=0x%016" PRIx64
	             " input_num=%u interp=%08x,%08x,%08x,%08x descriptor=%d guest_addr=0x%012" PRIx64
	             " bound_index=%d host_id=%" PRIu64 " descriptor_extent=%ux%u host_extent=%ux%u host_format=%u view=%d"
	             " provenance=%s host_layout=%u dst_addr=0x%012" PRIx64 " dst_host_id=%" PRIu64
	             " dst_extent=%ux%u dst_format=%u derived_arm=%u primary_target=%d derived_target=%d\n",
	             event,
	             derived_match ? (primary_exact ? "SAMPLE_PRIMARY_DERIVED" : "SAMPLE_DERIVED") : "SAMPLE",
	             primary_exact ? target_index : derived_index, present, draw->ps_checksum,
	             draw->ps_input_num,
	             draw->interpolators[0], draw->interpolators[1], draw->interpolators[2], draw->interpolators[3], descriptor_index,
	             guest_addr, bound_index, image->memory.unique_id, width, height, image->extent.width, image->extent.height,
	             static_cast<uint32_t>(image->format), view, provenance != nullptr ? provenance : "unknown",
	             static_cast<uint32_t>(image->layout), destination_addr, destination_id, destination_width, destination_height,
	             destination_format, derived_arm ? 1u : 0u, primary_exact ? target_index : -1, derived_index);
}

static void TraceRenderTargetLifetimeSampleAttachmentAliases(const DrawMaterialTraceContext* draw, const char* sampled_kind,
	                                                          VulkanImage* const* sampled_images,
	                                                          const int* sampled_views, int sampled_count)
{
	if (!RenderTargetLifetimeTraceRequested() || draw == nullptr || draw->color == nullptr || sampled_images == nullptr ||
	    sampled_kind == nullptr || sampled_count <= 0)
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state) || state.depth_filter.enabled)
	{
		return;
	}
	const int present = std::max(0, WindowGetPresentedFrameNum());
	if (static_cast<uint32_t>(present) < state.min_present)
	{
		return;
	}

	std::lock_guard<std::mutex> lock(state.mutex);
	const VulkanImage* seen_images[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
	int                seen_views[DescriptorCache::TEXTURES_SAMPLED_MAX]  = {};
	int                seen_count = 0;
	for (int sampled_index = 0; sampled_index < sampled_count; ++sampled_index)
	{
		const auto* sampled = sampled_images[sampled_index];
		if (sampled == nullptr)
		{
			continue;
		}
		const int sampled_view = sampled_views != nullptr ? sampled_views[sampled_index] : VulkanImage::VIEW_DEFAULT;
		bool duplicate = false;
		for (int seen_index = 0; seen_index < seen_count; ++seen_index)
		{
			if (seen_images[seen_index] == sampled && seen_views[seen_index] == sampled_view)
			{
				duplicate = true;
				break;
			}
		}
		if (duplicate)
		{
			continue;
		}
		if (seen_count < DescriptorCache::TEXTURES_SAMPLED_MAX)
		{
			seen_images[seen_count] = sampled;
			seen_views[seen_count]  = sampled_view;
			seen_count++;
		}
		for (uint32_t slot = 0; slot < draw->color->targets_num && slot < RenderColorInfo::TARGETS_MAX; ++slot)
		{
			if (!RenderColorSlotActive(*draw->color, slot))
			{
				continue;
			}
			const auto& attachment = draw->color->attachment[slot];
			const auto* target     = attachment.vulkan_buffer;
			if (target == nullptr || (sampled != target && sampled->image != target->image))
			{
				continue;
			}
			if (!RenderTargetLifetimeColorAddressFilterMatches(state.color_filter, attachment.base_addr))
			{
				continue;
			}
			if (state.probe_color_target &&
			    RenderTargetLifetimeFindExactLocked(state, attachment.base_addr, target->memory.unique_id) < 0)
			{
				continue;
			}
			uint32_t event = 0;
			if (!RenderTargetLifetimeBeginFeedbackEventLocked(&state, &event))
			{
				return;
			}
			const auto load_op = draw->framebuffer != nullptr && slot < VulkanFramebuffer::TARGETS_MAX
			                         ? draw->framebuffer->color_load_op[slot]
			                         : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			const auto initial_layout = draw->framebuffer != nullptr && slot < VulkanFramebuffer::TARGETS_MAX
			                                ? draw->framebuffer->color_initial_layout[slot]
			                                : VK_IMAGE_LAYOUT_UNDEFINED;
			std::fprintf(DrawMaterialTraceFile(),
			             "KYTY_TRACE_RT_LIFETIME event=%u kind=SAMPLE_ATTACHMENT_ALIAS present=%d submit_ps=0x%016" PRIx64
			             " indexed=%u guest_count=%u sampled_kind=%s sampled_index=%d sampled_view=%d"
			             " sampled_host_id=%" PRIu64 " sampled_layout=%u attachment_slot=%u"
			             " attachment_addr=0x%012" PRIx64 " attachment_host_id=%" PRIu64
			             " attachment_layout=%u load_op=%u initial_layout=%u same_object=%u same_image=%u\n",
			             event, present, draw->ps_checksum, draw->indexed ? 1u : 0u, draw->guest_count, sampled_kind,
			             sampled_index, sampled_view,
			             sampled->memory.unique_id, static_cast<uint32_t>(sampled->layout), slot, attachment.base_addr,
			             target->memory.unique_id, static_cast<uint32_t>(target->layout), static_cast<uint32_t>(load_op),
			             static_cast<uint32_t>(initial_layout), sampled == target ? 1u : 0u,
			             sampled->image == target->image ? 1u : 0u);
		}
	}
}

void TraceRenderTargetLifetimeResolve(uint64_t submit_id, const RenderColorInfo& source, const RenderColorInfo& destination)
{
	if (!RenderTargetLifetimeTraceRequested())
	{
		return;
	}
	auto& state = RenderTargetLifetimeTraceState();
	if (!state.enabled || !RenderTargetLifetimeTraceGateOpen(state))
	{
		return;
	}
	if (state.depth_filter.enabled)
	{
		return;
	}
	const auto* src = RenderColorFirstConfiguredAttachment(source);
	const auto* dst = RenderColorFirstConfiguredAttachment(destination);
	if (src == nullptr || dst == nullptr || src->vulkan_buffer == nullptr || dst->vulkan_buffer == nullptr)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(state.mutex);
	const int src_target = RenderTargetLifetimeFindLocked(state, src->base_addr, src->vulkan_buffer->memory.unique_id);
	const int dst_target = RenderTargetLifetimeFindLocked(state, dst->base_addr, dst->vulkan_buffer->memory.unique_id);
	uint32_t event = 0;
	if ((src_target < 0 && dst_target < 0) || !RenderTargetLifetimeBeginEventLocked(&state, &event))
	{
		return;
	}
	std::fprintf(DrawMaterialTraceFile(),
	             "KYTY_TRACE_RT_LIFETIME event=%u kind=RESOLVE present=%d submit=%" PRIu64
	             " src_target=%d src_addr=0x%012" PRIx64 " src_host_id=%" PRIu64
	             " dst_target=%d dst_addr=0x%012" PRIx64 " dst_host_id=%" PRIu64 "\n",
	             event, std::max(0, WindowGetPresentedFrameNum()), submit_id, src_target, src->base_addr,
	             src->vulkan_buffer->memory.unique_id, dst_target, dst->base_addr, dst->vulkan_buffer->memory.unique_id);
}

static float DrawMaterialTraceHalfToFloat(uint16_t value)
{
	const uint32_t sign     = (value >> 15u) & 1u;
	const uint32_t exponent = (value >> 10u) & 0x1fu;
	const uint32_t mantissa = value & 0x3ffu;
	uint32_t       bits     = 0;
	if (exponent == 0u)
	{
		if (mantissa == 0u)
		{
			bits = sign << 31u;
		} else
		{
			uint32_t normalized = mantissa;
			int      power      = -14;
			while ((normalized & 0x400u) == 0u)
			{
				normalized <<= 1u;
				--power;
			}
			bits = (sign << 31u) | (static_cast<uint32_t>(power + 127) << 23u) | ((normalized & 0x3ffu) << 13u);
		}
	} else if (exponent == 0x1fu)
	{
		bits = (sign << 31u) | (0xffu << 23u) | (mantissa << 13u);
	} else
	{
		bits = (sign << 31u) | ((exponent - 15u + 127u) << 23u) | (mantissa << 13u);
	}
	float decoded = 0.0f;
	std::memcpy(&decoded, &bits, sizeof(decoded));
	return decoded;
}

bool DecodeDrawMaterialTraceVertexAttribute(uint64_t address, uint32_t format, float* values, uint32_t* components,
                                            uint32_t* bytes)
{
	if (address == 0u || values == nullptr || components == nullptr || bytes == nullptr)
	{
		return false;
	}
	*values     = {};
	*components = 0;
	*bytes      = 0;
	if (format == 74u || format == 64u)
	{
		*components = (format == 74u ? 3u : 2u);
		*bytes      = DrawMaterialTraceVertexAttributeByteSize(format);
		if (!Core::VirtualMemory::IsRangeReadable(address, *bytes))
		{
			return false;
		}
		std::memcpy(values, reinterpret_cast<const void*>(address), *bytes);
		return true;
	}
	if (format == 29u || format == 71u)
	{
		*components = (format == 29u ? 2u : 4u);
		*bytes      = *components * sizeof(uint16_t);
		if (!Core::VirtualMemory::IsRangeReadable(address, *bytes))
		{
			return false;
		}
		uint16_t packed[4] = {};
		std::memcpy(packed, reinterpret_cast<const void*>(address), *bytes);
		for (uint32_t i = 0; i < *components; ++i)
		{
			values[i] = DrawMaterialTraceHalfToFloat(packed[i]);
		}
		return true;
	}
	return false;
}

// One-row 16-bit float textures are lookup curves the title fills at run time.
// Report what guest memory holds at bind, so an empty curve can be told apart
// from a stale host copy.
static void EmitDrawMaterialTraceCurve(FILE* out, uint32_t ordinal, const DrawMaterialTraceTexture& texture)
{
	constexpr uint32_t kHalfFormat = 13u;
	if (static_cast<uint32_t>(texture.guest.Format()) != kHalfFormat || texture.guest_height != 1u || texture.guest_width > 256u ||
	    static_cast<uint32_t>(texture.guest.TileMode()) != 5u || texture.image == nullptr ||
	    !Core::VirtualMemory::IsRangeReadable(texture.guest_addr, texture.image->guest_size))
	{
		return;
	}
	std::vector<uint16_t> row(texture.guest_pitch);
	TileConvertStandard4KBToLinear(row.data(), reinterpret_cast<const void*>(texture.guest_addr), texture.guest_width, 1u,
	                               texture.guest_pitch, sizeof(uint16_t));
	const auto nonzero = std::count_if(row.begin(), row.begin() + texture.guest_width, [](uint16_t v) { return v != 0u; });
	const uint32_t last = texture.guest_width - 1u;
	std::fprintf(out, "KYTY_TRACE_CURVE ordinal=%u slot=%d width=%u nonzero=%u first=%g mid=%g last=%g\n", ordinal, texture.slot,
	             texture.guest_width, static_cast<uint32_t>(nonzero), DrawMaterialTraceHalfToFloat(row[0]),
	             DrawMaterialTraceHalfToFloat(row[last / 2u]), DrawMaterialTraceHalfToFloat(row[last]));
}

static void EmitDrawMaterialTrace(uint64_t submit_id, const DrawMaterialTraceSession& session, const ShaderBindResources* bind)
{
	if (session.draw == nullptr)
	{
		return;
	}
	FILE*       out    = DrawMaterialTraceFile();
	const auto& draw   = *session.draw;
	const auto* color  = draw.color;
	const auto* depth  = draw.depth;
	State::ScissorRect scissor {};
	if (draw.hardware != nullptr)
	{
		scissor = State::ResolveScissor(draw.hardware->GetScreenViewport(), draw.hardware->GetScanModeControl(), 0);
	}
	std::fprintf(out,
	    "KYTY_TRACE_DRAW_PS_BEGIN ordinal=%u submit=%" PRIu64 " checksum=0x%016" PRIx64 " ps=0x%012" PRIx64
	    " vs=0x%016" PRIx64 " vs_addr=0x%012" PRIx64 " vs_exports=%d fetch_embedded=%u gs_prolog=%u"
	    " vertex_float=%u vertex_dx10=%u vertex_ieee=%u"
	    " indexed=%u primitive=%u guest_count=%u index_type=%u index_addr=0x%012" PRIx64 " index_size=%" PRIu64
	    " vertex_offset=%d instances=%u first_instance=%u required_records=%u declared_records=%u target_mask=0x%08x vertex_buffers=%d"
	    " color_targets=%u depth_format=%u depth_extent=%ux%u depth_addr=0x%012" PRIx64
	    " depth_test=%u depth_write=%u depth_compare=%u depth_clear=%u suppress_write=%u stencil_test=%u"
	    " blend=%u:%u:%u:%u bypass=%u color_mask=0x%x zfail_color=%u zpass_nocolor=%u cull=%u:%u:%u"
	    " vp=%.1f,%.1f,%.1fx%.1f vpz=%.5g,%.5g dx_clip=%u scissor=%d,%d,%d,%d textures=%u\n",
	    session.ordinal, submit_id, draw.ps_checksum, draw.ps_addr, draw.vs_checksum, draw.vs_addr, draw.vs_export_count,
	    draw.vertex_input != nullptr && draw.vertex_input->fetch_embedded ? 1u : 0u,
	    draw.vertex_input != nullptr && draw.vertex_input->gs_prolog ? 1u : 0u,
	    static_cast<uint32_t>(draw.vertex_float_mode), draw.vertex_dx10_clamp ? 1u : 0u,
	    draw.vertex_ieee_mode ? 1u : 0u,
	    draw.indexed ? 1u : 0u, draw.primitive_type,
	    draw.guest_count, draw.index_type, draw.index_addr, draw.index_size, draw.vertex_offset, draw.instance_count,
	    draw.first_instance, draw.required_vertex_records, draw.declared_vertex_records, draw.target_mask,
	    draw.vertex_input != nullptr ? draw.vertex_input->buffers_num : 0, color != nullptr ? color->targets_num : 0u,
	    depth != nullptr ? static_cast<uint32_t>(depth->format) : static_cast<uint32_t>(VK_FORMAT_UNDEFINED),
	    depth != nullptr ? depth->width : 0u, depth != nullptr ? depth->height : 0u,
	    depth != nullptr ? depth->depth_buffer_vaddr : 0u,
	    depth != nullptr && depth->depth_test_enable ? 1u : 0u, depth != nullptr && depth->depth_write_enable ? 1u : 0u,
	    depth != nullptr ? static_cast<uint32_t>(depth->depth_compare_op) : 0u,
	    depth != nullptr && depth->depth_clear_enable ? 1u : 0u, depth != nullptr && depth->suppress_depth_write ? 1u : 0u,
	    depth != nullptr && depth->stencil_test_enable ? 1u : 0u, draw.blend_enable, draw.blend_src, draw.blend_op, draw.blend_dst,
	    draw.blend_bypass, draw.color_mask, draw.color_on_depth_fail, draw.color_off_depth_pass, draw.cull_front, draw.cull_back,
	    draw.face, draw.vp_x, draw.vp_y, draw.vp_width, draw.vp_height, draw.vp_zmin, draw.vp_zmax, draw.dx_clip,
	    scissor.left, scissor.top, scissor.right, scissor.bottom, static_cast<uint32_t>(session.textures.size()));
	const auto* host = g_render_ctx != nullptr ? g_render_ctx->GetGraphicCtx() : nullptr;
	std::fprintf(out,
	             "KYTY_TRACE_PS_WAVE ordinal=%u ps_in_control=0x%08x guest_wave32=%u required_subgroup=%u"
	             " host_subgroup=%u host_min=%u host_max=%u subgroup_control_extension=%u\n",
	             session.ordinal, draw.ps_in_control, (draw.ps_in_control >> 15u) & 1u, draw.ps_required_subgroup,
	             host != nullptr ? host->subgroup_size : 0u, host != nullptr ? host->subgroup_min_size : 0u,
	             host != nullptr ? host->subgroup_max_size : 0u,
	             host != nullptr && host->subgroup_size_control_supported ? 1u : 0u);
	std::fprintf(out,
	             "KYTY_TRACE_PS_INTERP ordinal=%u input_num=%u vs_exports=%d "
	             "s0=0x%08x s1=0x%08x s2=0x%08x s3=0x%08x s4=0x%08x s5=0x%08x s6=0x%08x s7=0x%08x\n",
	             session.ordinal, draw.ps_input_num, draw.vs_export_count, draw.interpolators[0], draw.interpolators[1],
	             draw.interpolators[2], draw.interpolators[3], draw.interpolators[4], draw.interpolators[5], draw.interpolators[6],
	             draw.interpolators[7]);

	if (color != nullptr)
	{
		for (uint32_t i = 0; i < color->targets_num && i < RenderColorInfo::TARGETS_MAX; ++i)
		{
			const auto& target = color->attachment[i];
			std::fprintf(out,
			    "KYTY_TRACE_DRAW_PS_COLOR ordinal=%u target=%u type=%u addr=0x%012" PRIx64 " size=%" PRIu64
			    " extent=%ux%u pitch=%u guest_format=%u host_id=%" PRIu64 " host_format=%u host_layout=%u\n",
			    session.ordinal, i, static_cast<uint32_t>(target.type), target.base_addr, target.size, target.width, target.height,
			    target.pitch, static_cast<uint32_t>(target.render_texture_format),
			    target.vulkan_buffer != nullptr ? target.vulkan_buffer->memory.unique_id : 0u,
			    target.vulkan_buffer != nullptr ? static_cast<uint32_t>(target.vulkan_buffer->format) : 0u,
			    target.vulkan_buffer != nullptr ? static_cast<uint32_t>(target.vulkan_buffer->layout) : 0u);
			if (draw.hardware != nullptr && draw.framebuffer != nullptr)
			{
				const auto& rt = draw.hardware->GetRenderTarget(i);
				std::fprintf(out,
				    "KYTY_TRACE_DRAW_PS_DCC ordinal=%u target=%u color_addr=0x%012" PRIx64
				    " dcc_enable=%u dcc_addr=0x%012" PRIx64
				    " overwrite_disable=%u key_clear=%u max_uncompressed=%u min_compressed=%u max_compressed=%u"
				    " color_transform=%u independent64=%u constant_encode_write=%u independent128=%u"
				    " cmask_fast_clear=%u clear0=0x%08x clear1=0x%08x host_id=%" PRIu64
				    " host_layout=%u load_op=%u initial_layout=%u\n",
				    session.ordinal, i, rt.base.addr, rt.info.dcc_compression_enable ? 1u : 0u, rt.dcc_addr.addr,
				    rt.dcc.overwrite_combiner_disable ? 1u : 0u, rt.dcc.dcc_clear_key_enable ? 1u : 0u,
				    rt.dcc.max_uncompressed_block_size, rt.dcc.min_compressed_block_size,
				    rt.dcc.max_compressed_block_size, rt.dcc.color_transform,
				    rt.dcc.independent_64b_blocks ? 1u : 0u, rt.dcc.data_write_on_dcc_clear_to_reg ? 1u : 0u,
				    rt.dcc.independent_128b_blocks ? 1u : 0u, rt.info.cmask_fast_clear_enable ? 1u : 0u,
				    rt.clear_word0.word0, rt.clear_word1.word1,
				    target.vulkan_buffer != nullptr ? target.vulkan_buffer->memory.unique_id : 0u,
				    target.vulkan_buffer != nullptr ? static_cast<uint32_t>(target.vulkan_buffer->layout) : 0u,
				    static_cast<uint32_t>(draw.framebuffer->color_load_op[i]),
				    static_cast<uint32_t>(draw.framebuffer->color_initial_layout[i]));
			}
		}
	}
	if (depth != nullptr && depth->vulkan_buffer != nullptr && color != nullptr)
	{
		for (uint32_t i = 0; i < color->targets_num && i < RenderColorInfo::TARGETS_MAX; ++i)
		{
			const auto* image = color->attachment[i].vulkan_buffer;
			if (image != nullptr && image->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && image->extent.width == 1920u &&
			    image->extent.height == 1080u)
			{
				g_dump_depth_image = depth->vulkan_buffer;
				break;
			}
		}
	}
	uint32_t indexed_vertex_samples[12] = {};
	uint32_t indexed_vertex_samples_num = 0;
	if (draw.indexed && draw.index_addr != 0u && draw.guest_count != 0u && (draw.index_type == 0u || draw.index_type == 1u))
	{
		const uint32_t element_size = draw.index_type == 0u ? 2u : 4u;
		const uint32_t positions[] = {0u, 1u, 2u, 3u, 4u, 5u, draw.guest_count / 4u, draw.guest_count / 2u,
		                              (draw.guest_count / 4u) * 3u, draw.guest_count > 2u ? draw.guest_count - 3u : 0u,
		                              draw.guest_count > 1u ? draw.guest_count - 2u : 0u, draw.guest_count - 1u};
		std::fprintf(out, "KYTY_TRACE_DRAW_PS_INDEX_PEEK ordinal=%u", session.ordinal);
		for (uint32_t position: positions)
		{
			if (position >= draw.guest_count)
			{
				continue;
			}
			const uint64_t offset = static_cast<uint64_t>(position) * element_size;
			if (offset > draw.index_size || element_size > draw.index_size - offset || draw.index_addr > UINT64_MAX - offset ||
			    !Core::VirtualMemory::IsRangeReadable(draw.index_addr + offset, element_size))
			{
				continue;
			}
			uint32_t value = 0;
			if (element_size == 2u)
			{
				uint16_t value16 = 0;
				std::memcpy(&value16, reinterpret_cast<const void*>(draw.index_addr + offset), sizeof(value16));
				value = value16;
			} else
			{
				std::memcpy(&value, reinterpret_cast<const void*>(draw.index_addr + offset), sizeof(value));
			}
			std::fprintf(out, " p%u=%u", position, value);
			indexed_vertex_samples[indexed_vertex_samples_num++] = value;
		}
		std::fputc('\n', out);
	}
	if (draw.vertex_input != nullptr)
	{
		VulkanVertexInputLayout vil {};
		const bool              vil_ok = VulkanBuildVertexInputLayout(*draw.vertex_input, &vil);
		for (int i = 0; i < draw.vertex_input->buffers_num && i < 8; ++i)
		{
			const auto& vertex = draw.vertex_input->buffers[i];
			const uint32_t records = draw.required_vertex_records == 0u
			                             ? vertex.num_records
			                             : std::min(vertex.num_records, draw.required_vertex_records);
			const uint64_t provenance_size = ShaderBufferByteSize(vertex.stride, records);
			GpuMemoryRangeProvenance provenance {};
			const bool provenance_ok =
			    GpuMemoryQueryRangeProvenance(vertex.addr, provenance_size, &provenance);
			std::fprintf(out,
			    "KYTY_TRACE_DRAW_PS_VERTEX ordinal=%u buffer=%d addr=0x%012" PRIx64
			    " stride=%u declared_records=%u attributes=%d vil_ok=%u vil_attrs=%u\n",
			    session.ordinal, i, vertex.addr, vertex.stride, vertex.num_records, vertex.attr_num, vil_ok ? 1u : 0u,
			    vil.attribute_count);
			std::fprintf(out,
			             "KYTY_TRACE_DRAW_VB_PROVENANCE ordinal=%u buffer=%d addr=0x%012" PRIx64
			             " size=%" PRIu64 " ok=%u total=%u entries=%u truncated=%u\n",
			             session.ordinal, i, vertex.addr, provenance_size, provenance_ok ? 1u : 0u,
			             provenance.total_count, provenance.entry_count, provenance.truncated ? 1u : 0u);
			for (uint32_t pi = 0; pi < provenance.entry_count; ++pi)
			{
				const auto& entry = provenance.entries[pi];
				std::fprintf(out,
				             "KYTY_TRACE_DRAW_VB_OWNER ordinal=%u buffer=%d entry=%u heap=%d object=%d"
				             " logical=%" PRIu64 " backing=%" PRIu64 " type=%u relation=%u ro=%u in_use=%u"
				             " writeback=%u deps_complete=%u check_hash=%u dirty=%u origin=%u content_seq=%" PRIu64
				             " submit=%" PRIu64 " cpu_time=%" PRIu64 " gpu_time=%" PRIu64 "\n",
				             session.ordinal, i, pi, entry.heap_id, entry.object_id, entry.logical_generation,
				             entry.backing_generation, static_cast<uint32_t>(entry.type),
				             static_cast<uint32_t>(entry.relation), entry.read_only ? 1u : 0u, entry.in_use ? 1u : 0u,
				             entry.write_back_capable ? 1u : 0u, entry.dependencies_complete ? 1u : 0u,
				             entry.check_hash ? 1u : 0u, entry.dirty_registered ? 1u : 0u,
				             static_cast<uint32_t>(entry.content_origin), entry.content_sequence, entry.submit_id,
				             entry.cpu_update_time, entry.gpu_update_time);
			}
			GpuWriteHistorySnapshot history {};
			if (GpuWriteHistoryQuery(vertex.addr, provenance_size, &history) && history.enabled)
			{
				std::fprintf(out,
				             "KYTY_TRACE_DRAW_VB_HISTORY ordinal=%u buffer=%d watch=0x%012" PRIx64 ":%" PRIu64
				             " all=%u retained=%" PRIu64 " dropped=%" PRIu64 " covers=%u matches=%u entries=%u truncated=%u"
				             " dma=%" PRIu64 ":%" PRIu64 " write=%" PRIu64 " storage=%" PRIu64
				             " const=%" PRIu64 " event=%" PRIu64 " rt=%" PRIu64 " other=%" PRIu64 "\n",
				             session.ordinal, i, history.watched_addr, history.watched_size, history.capture_all ? 1u : 0u,
				             history.retained, history.dropped,
				             history.covers_query ? 1u : 0u, history.matching_count, history.entry_count,
				             history.entries_truncated ? 1u : 0u,
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::DmaData)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::DmaDataCustom)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::WriteData)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::StorageWriteBack)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::ConstRamDump)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::EventWrite)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::RenderTargetWriteBack)],
				             history.total_by_kind[static_cast<uint32_t>(GpuWriteHistoryKind::OtherWriteBack)]);
				for (uint32_t hi = 0; hi < history.entry_count; ++hi)
				{
					const auto& event = history.entries[hi];
					std::fprintf(out,
					             "KYTY_TRACE_DRAW_VB_WRITER ordinal=%u buffer=%d entry=%u seq=%" PRIu64
					             " kind=%u addr=0x%012" PRIx64 " size=%" PRIu64 " submit=%" PRIu64
					             " type=%u content=%" PRIu64 "\n",
					             session.ordinal, i, hi, event.sequence, event.kind, event.guest_addr, event.size,
					             event.submit_id, event.object_type, event.content_sequence);
				}
			}
			// Counts are printed as decoded; the fixed attribute and resource arrays bound the traversal.
			const int attr_count     = std::min(vertex.attr_num, ShaderVertexInputBuffer::ATTR_MAX);
			const int resource_count = std::min(draw.vertex_input->resources_num, ShaderVertexInputInfo::RES_MAX);
			for (int ai = 0; ai < attr_count; ++ai)
			{
				const int idx = vertex.attr_indices[ai];
				const bool resource_valid = idx >= 0 && idx < resource_count;
				const int semantic = resource_valid ? draw.vertex_input->resources_dst[idx].semantic : -1;
				const uint32_t fmt = resource_valid ? static_cast<uint32_t>(draw.vertex_input->resources[idx].Format()) : 0u;
				const int regs = resource_valid ? draw.vertex_input->resources_dst[idx].registers_num : 0;
				const uint32_t dstsel = resource_valid ? draw.vertex_input->resources[idx].DstSelXYZW() : 0u;
				const uint32_t swizzle = (resource_valid && draw.vertex_input->resources[idx].SwizzleEnabled()) ? 1u : 0u;
				const uint32_t add_tid = (resource_valid && draw.vertex_input->resources[idx].AddTid()) ? 1u : 0u;
				std::fprintf(out,
				    "KYTY_TRACE_DRAW_PS_VERTEX_ATTR ordinal=%u buffer=%d attr=%d resource=%d semantic=%d offset=%u fmt=%u regs=%d"
				    " dstsel=0x%x swizzle=%u add_tid=%u\n",
				    session.ordinal, i, ai, idx, semantic, vertex.attr_offsets[ai], fmt, regs, dstsel, swizzle, add_tid);
			}
			auto emit_attribute_sample = [&](uint32_t sample)
			{
				if (sample >= vertex.num_records)
				{
					return;
				}
				const uint64_t record_offset = static_cast<uint64_t>(sample) * vertex.stride;
				for (int ai = 0; ai < attr_count && ai < 4; ++ai)
				{
					const int idx = vertex.attr_indices[ai];
					if (idx < 0 || idx >= resource_count)
					{
						continue;
					}
					const uint32_t format = static_cast<uint32_t>(draw.vertex_input->resources[idx].Format());
					const uint32_t attribute_bytes = DrawMaterialTraceVertexAttributeByteSize(format);
					float          values[4] = {};
					uint32_t       components = 0;
					uint32_t       bytes      = 0;
					const uint32_t attr_offset = vertex.attr_offsets[ai];
					if (attribute_bytes == 0u || attr_offset > vertex.stride || attribute_bytes > vertex.stride - attr_offset ||
					    record_offset > UINT64_MAX - attr_offset || vertex.addr > UINT64_MAX - record_offset - attr_offset ||
					    !DecodeDrawMaterialTraceVertexAttribute(vertex.addr + record_offset + attr_offset, format, values,
					                                            &components, &bytes))
					{
						continue;
					}
					std::fprintf(out,
					             "KYTY_TRACE_DRAW_PS_VERTEX_ATTR_PEEK ordinal=%u buffer=%d n=%u attr=%d semantic=%d fmt=%u"
					             " components=%u x=%.6g y=%.6g z=%.6g w=%.6g\n",
						             session.ordinal, i, sample, ai, draw.vertex_input->resources_dst[idx].semantic, format, components,
						             static_cast<double>(values[0]), static_cast<double>(values[1]), static_cast<double>(values[2]),
						             static_cast<double>(values[3]));
				}
			};
			static constexpr uint32_t kAttributeSamples[] = {0u, 1u, 2u, 17u, 100u};
			for (uint32_t sample: kAttributeSamples)
			{
				emit_attribute_sample(sample);
			}
			for (uint32_t sample_index = 0; sample_index < indexed_vertex_samples_num; ++sample_index)
			{
				const uint32_t sample = indexed_vertex_samples[sample_index];
				bool duplicate = false;
				for (uint32_t previous = 0; previous < sample_index; ++previous)
				{
					duplicate = duplicate || indexed_vertex_samples[previous] == sample;
				}
				if (!duplicate)
				{
					emit_attribute_sample(sample);
				}
			}
			if (vertex.addr != 0 && vertex.stride >= 12u &&
			    Core::VirtualMemory::IsRangeReadable(vertex.addr, std::min<uint32_t>(vertex.stride, 28u)))
			{
				float peek[7] = {};
				const uint32_t bytes = std::min<uint32_t>(vertex.stride, static_cast<uint32_t>(sizeof(peek)));
				std::memcpy(peek, reinterpret_cast<const void*>(vertex.addr), bytes);
				std::fprintf(out,
				    "KYTY_TRACE_DRAW_PS_VERTEX_PEEK ordinal=%u buffer=%d f0=%.6g f1=%.6g f2=%.6g f3=%.6g f4=%.6g f5=%.6g f6=%.6g\n",
				    session.ordinal, i, static_cast<double>(peek[0]), static_cast<double>(peek[1]), static_cast<double>(peek[2]),
				    static_cast<double>(peek[3]), static_cast<double>(peek[4]), static_cast<double>(peek[5]),
				    static_cast<double>(peek[6]));
				static constexpr uint32_t kExtra[] = {1u, 2u, 17u, 100u};
				for (uint32_t extra: kExtra)
				{
					const uint64_t off = static_cast<uint64_t>(extra) * vertex.stride;
					if (extra >= vertex.num_records ||
					    !Core::VirtualMemory::IsRangeReadable(vertex.addr + off, 12u))
					{
						continue;
					}
					float xyz[3] = {};
					std::memcpy(xyz, reinterpret_cast<const void*>(vertex.addr + off), sizeof(xyz));
					std::fprintf(out,
					    "KYTY_TRACE_DRAW_PS_VERTEX_PEEK_N ordinal=%u buffer=%d n=%u x=%.6g y=%.6g z=%.6g\n",
					    session.ordinal, i, extra, static_cast<double>(xyz[0]), static_cast<double>(xyz[1]),
					    static_cast<double>(xyz[2]));
				}
			}
		}
	}
	for (uint32_t i = 0; i < session.textures.size(); ++i)
	{
		const auto& texture = session.textures[i];
		const auto* image   = texture.image;
		std::fprintf(out,
		    "KYTY_TRACE_DRAW_PS_TEXTURE ordinal=%u descriptor=%d slot=%d sgpr=%d usage=%u operation=%u shape=%u"
		    " addr=0x%012" PRIx64 " format=%u tile=%u type=%u extent=%ux%u pitch=%u depth=%u dst_sel=0x%03x"
		    " base_level=%u last_level=%u max_mip=%u materialize=%s host_id=%" PRIu64 " host_type=%u host_format=%u"
		    " host_layout=%u view=%d host_extent=%ux%u guest_size=%" PRIu64 " array_pitch=%u bound=%u"
		    " sampler=%u sampler_slot=%d sampler_op=%u compare=%u force_unorm=%u allow_unorm=%u"
		    " min_lod=%u max_lod=%u mip=%u xy_min=%u xy_mag=%u clamp=%u,%u cube_wrap_off=%u\n",
		    session.ordinal, texture.descriptor_index, texture.slot, texture.start_register,
		    static_cast<uint32_t>(texture.usage), static_cast<uint32_t>(texture.operation), static_cast<uint32_t>(texture.shape),
		    texture.guest_addr, static_cast<uint32_t>(texture.guest.Format()), static_cast<uint32_t>(texture.guest.TileMode()),
		    static_cast<uint32_t>(texture.guest.Type()), texture.guest_width, texture.guest_height, texture.guest_pitch,
		    texture.guest_depth, texture.guest.DstSelXYZW(), static_cast<uint32_t>(texture.guest.BaseLevel()),
		    static_cast<uint32_t>(texture.guest.LastLevel()),
		    static_cast<uint32_t>(texture.guest.MaxMip()), texture.provenance,
		    image != nullptr ? image->memory.unique_id : 0u, image != nullptr ? static_cast<uint32_t>(image->type) : 0u,
		    image != nullptr ? static_cast<uint32_t>(image->format) : 0u,
		    image != nullptr ? static_cast<uint32_t>(image->layout) : 0u, texture.view,
		    image != nullptr ? image->GetHostExtent().width : 0u, image != nullptr ? image->GetHostExtent().height : 0u,
		    image != nullptr ? image->guest_size : 0u, static_cast<uint32_t>(texture.guest.ArrayPitch()),
		    image != nullptr ? 1u : 0u, texture.has_sampler ? 1u : 0u, texture.sampler_slot,
		    static_cast<uint32_t>(texture.sampler_operation),
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.DepthCompareFunc()) : 0u,
		    texture.has_sampler && texture.sampler.ForceUnormCoords() ? 1u : 0u, texture.allow_unorm ? 1u : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.MinLod()) : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.MaxLod()) : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.MipFilter()) : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.XyMinFilter()) : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.XyMagFilter()) : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.ClampX()) : 0u,
		    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.ClampY()) : 0u,
		    texture.has_sampler && texture.sampler.DisableCubeWrap() ? 1u : 0u);
		if (texture.has_sampler)
		{
			std::fprintf(out,
			    "KYTY_TRACE_DRAW_PS_SAMPLE_PATH ordinal=%u slot=%d shape=%u tex_op=%u sampler_op=%u compare=%u"
			    " force_unorm=%u allow_unorm=%u min_lod=%u max_lod=%u mip=%u format=%u view=%d\n",
			    session.ordinal, texture.slot, static_cast<uint32_t>(texture.shape),
			    static_cast<uint32_t>(texture.operation), static_cast<uint32_t>(texture.sampler_operation),
			    static_cast<uint32_t>(texture.sampler.DepthCompareFunc()),
			    texture.sampler.ForceUnormCoords() ? 1u : 0u, texture.allow_unorm ? 1u : 0u,
			    static_cast<uint32_t>(texture.sampler.MinLod()), static_cast<uint32_t>(texture.sampler.MaxLod()),
			    static_cast<uint32_t>(texture.sampler.MipFilter()), static_cast<uint32_t>(texture.guest.Format()),
			    texture.view);
		}
		EmitDrawMaterialTraceCurve(out, session.ordinal, texture);
		if (static_cast<uint32_t>(texture.guest.Format()) == 56u && texture.guest_width <= 16u && texture.guest_height <= 16u &&
		    texture.guest_addr != 0u)
		{
			static uint32_t lut_peeks = 0;
			if (lut_peeks < 4u)
			{
				++lut_peeks;
				const uint32_t levels     = static_cast<uint32_t>(texture.guest.LastLevel()) + 1u;
				const uint64_t guest_size = texture.image != nullptr ? texture.image->guest_size : 0u;
				uint8_t        mip0[32]   = {};
				uint8_t        last[4]    = {};
				uint32_t       mip0_n     = 0;
				uint32_t       mip0_nz    = 0;
				uint32_t       last_nz    = 0;
				bool           ok         = false;
				Gen5TextureMipLayout mip_layout {};
				if (static_cast<uint32_t>(texture.guest.TileMode()) == 5u &&
				    Gen5GetStandard4KBTextureMipLayout(56u, texture.guest_width, texture.guest_height, texture.guest_pitch, levels,
				                                       &mip_layout) &&
				    mip_layout.linear_size > 0u && mip_layout.linear_size <= 4096u && guest_size >= mip_layout.tiled.size &&
				    Core::VirtualMemory::IsRangeReadable(texture.guest_addr, guest_size))
				{
					std::vector<uint8_t> linear(static_cast<size_t>(mip_layout.linear_size));
					if (Gen5DetileStandard4KBTextureMipChain(linear.data(), linear.size(),
					                                         reinterpret_cast<const void*>(texture.guest_addr), guest_size, mip_layout))
					{
						const auto& lod0 = mip_layout.level[0];
						const auto& lodn = mip_layout.level[levels - 1u];
						ok               = lod0.linear_size > 0u &&
						     static_cast<uint64_t>(lod0.linear_offset) + lod0.linear_size <= linear.size();
						if (ok)
						{
							mip0_n = std::min(32u, lod0.linear_size);
							std::memcpy(mip0, linear.data() + lod0.linear_offset, mip0_n);
							for (uint32_t b = 0; b < mip0_n; ++b)
							{
								mip0_nz += (mip0[b] != 0u ? 1u : 0u);
							}
						}
						if (lodn.linear_size >= 4u &&
						    static_cast<uint64_t>(lodn.linear_offset) + 4u <= linear.size())
						{
							std::memcpy(last, linear.data() + lodn.linear_offset, 4u);
							last_nz = (last[0] | last[1] | last[2] | last[3]) != 0u ? 1u : 0u;
						}
					}
				}
				std::fprintf(out,
				             "KYTY_TRACE_LUT8 ordinal=%u slot=%d addr=0x%012" PRIx64
				             " extent=%ux%u levels=%u ok=%u mip0_n=%u mip0_nz=%u last_nz=%u"
				             " p0=%02x%02x%02x%02x p1=%02x%02x%02x%02x last=%02x%02x%02x%02x\n",
				             session.ordinal, texture.slot, texture.guest_addr, texture.guest_width, texture.guest_height, levels,
				             ok ? 1u : 0u, mip0_n, mip0_nz, last_nz, mip0[0], mip0[1], mip0[2], mip0[3], mip0[4], mip0[5], mip0[6],
				             mip0[7], last[0], last[1], last[2], last[3]);
			}
		}
		if (texture.guest.Type() == 11u)
		{
			const auto cube  = ResolveCubeSampleBind(texture.guest.Type(), texture.view);
			const auto depth = ResolveCubeDrawDepthCoverage(
			    draw.depth != nullptr && draw.depth->depth_test_enable, draw.depth != nullptr && draw.depth->depth_write_enable,
			    draw.depth != nullptr && draw.depth->depth_clear_enable,
			    draw.depth != nullptr ? static_cast<uint32_t>(draw.depth->depth_compare_op) : 0u);
			const uint32_t host_layers = texture.image != nullptr ? texture.image->array_layers : 0u;
			std::fprintf(out,
			    "KYTY_TRACE_CUBE_SAMPLE ordinal=%u slot=%d view=%d host_layers=%u guest_depth=%u"
			    " base_lod=%u last_lod=%u max_mip=%u min_lod=%u max_lod=%u mip=%u lod_bias=%u clamp=%u,%u"
			    " array_view=%u st_unbias=%u face_as_layer=%u"
			    " depth_test=%u depth_write=%u depth_clear=%u depth_compare=%u far_sky_empty=%u"
			    " verts=%u depth_extent=%ux%u fmt=%u host_fmt=%u vp=%.1f,%.1f,%.1fx%.1f\n",
			    session.ordinal, texture.slot, texture.view, host_layers, texture.guest_depth,
			    static_cast<uint32_t>(texture.guest.BaseLevel()), static_cast<uint32_t>(texture.guest.LastLevel()),
			    static_cast<uint32_t>(texture.guest.MaxMip()),
			    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.MinLod()) : 0u,
			    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.MaxLod()) : 0u,
			    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.MipFilter()) : 0u,
			    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.LodBias()) : 0u,
			    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.ClampX()) : 0u,
			    texture.has_sampler ? static_cast<uint32_t>(texture.sampler.ClampY()) : 0u, cube.uses_array_view ? 1u : 0u,
			    cube.st_window_unbias ? 1u : 0u, cube.face_as_layer ? 1u : 0u, depth.test_enable ? 1u : 0u,
			    depth.write_enable ? 1u : 0u, depth.clear_enable ? 1u : 0u, depth.compare_op, depth.far_sky_can_pass_empty ? 1u : 0u,
			    draw.guest_count, draw.depth != nullptr ? draw.depth->width : 0u, draw.depth != nullptr ? draw.depth->height : 0u,
			    static_cast<uint32_t>(texture.guest.Format()),
			    texture.image != nullptr ? static_cast<uint32_t>(texture.image->format) : 0u,
			    draw.vp_x, draw.vp_y, draw.vp_width, draw.vp_height);
			const uint32_t cube_fmt = static_cast<uint32_t>(texture.guest.Format());
			if ((cube_fmt == 181u || cube_fmt == 179u) && texture.guest_addr != 0u && texture.guest_depth >= 6u)
			{
				Gen5TextureArrayLayout layout {};
				const uint32_t         levels = static_cast<uint32_t>(texture.guest.LastLevel()) + 1u;
				Gen5DetiledCubeFaceStats face2 {};
				bool                     face2_ok = false;
				if (Gen5GetTextureArrayLayout(cube_fmt, texture.guest_width, texture.guest_height, texture.guest_pitch, levels,
				                              static_cast<uint32_t>(texture.guest.TileMode()), texture.guest_depth, &layout) &&
				    layout.linear_slice_size > 0u && layout.linear_slice_size <= (32ull << 20u))
				{
					std::vector<uint8_t> slice(static_cast<size_t>(layout.linear_slice_size));
					if (Gen5DetileTextureArrayLayer(slice.data(), slice.size(), reinterpret_cast<const void*>(texture.guest_addr),
					                                texture.image != nullptr ? texture.image->guest_size : layout.tiled_size, layout, 2u))
					{
						face2_ok = Gen5ClassifyDetiledCubeFace(slice.data(), slice.size(), layout, 0u, cube_fmt, 16u, &face2);
					}
				}
				std::fprintf(out,
				             "KYTY_TRACE_CUBE_LOD0_FACE2 ordinal=%u addr=0x%012" PRIx64
				             " ok=%u blocks=%u nonzero=%u defined=%u reserved=%u mode=%u hdr=%02x%02x%02x%02x\n",
				             session.ordinal, texture.guest_addr, face2_ok ? 1u : 0u, face2.sampled_blocks, face2.nonzero_bytes,
				             face2.defined_modes, face2.reserved_modes, face2.first_mode, face2.first_block[0], face2.first_block[1],
				             face2.first_block[2], face2.first_block[3]);
			}
		}
		if (static_cast<uint32_t>(texture.guest.Format()) == 7u && texture.guest_width == 2048u && texture.guest_height == 1024u &&
		    texture.image != nullptr && texture.image->format == VK_FORMAT_D16_UNORM)
		{
			static uint32_t d16_peeks = 0;
			if (d16_peeks < 1u && g_render_ctx != nullptr && g_render_ctx->GetGraphicCtx() != nullptr)
			{
				++d16_peeks;
				const uint32_t        w     = texture.image->extent.width;
				const uint32_t        h     = texture.image->extent.height;
				const uint64_t        bytes = static_cast<uint64_t>(w) * h * 2u;
				std::vector<uint16_t> depth(static_cast<size_t>(w) * h);
				UtilFillDepthBuffer(g_render_ctx->GetGraphicCtx(), depth.data(), bytes, w, texture.image,
				                    static_cast<uint64_t>(texture.image->layout));
				uint32_t zero_n = 0;
				uint32_t one_n  = 0;
				uint16_t min_u  = 0xffffu;
				uint16_t max_u  = 0;
				for (uint16_t z: depth)
				{
					min_u = std::min(min_u, z);
					max_u = std::max(max_u, z);
					zero_n += (z == 0u ? 1u : 0u);
					one_n += (z == 0xffffu ? 1u : 0u);
				}
				std::fprintf(out, "KYTY_TRACE_D16_SHADOW ordinal=%u id=%" PRIu64 " layout=%u pixels=%u zero=%u one=%u min=%u max=%u\n",
				             session.ordinal, texture.image->memory.unique_id, static_cast<uint32_t>(texture.image->layout), w * h, zero_n,
				             one_n, static_cast<uint32_t>(min_u), static_cast<uint32_t>(max_u));
			}
		}
		if (static_cast<uint32_t>(texture.guest.Format()) == 169u && texture.guest.Type() == 9u && texture.guest_width == 1024u &&
		    texture.guest_height == 1024u && texture.guest_addr != 0u)
		{
			static uint32_t bc1_lod0_peeks = 0;
			if (bc1_lod0_peeks < 1u)
			{
				++bc1_lod0_peeks;
				Gen5TextureMipLayout mip_layout {};
				const uint32_t       levels     = static_cast<uint32_t>(texture.guest.LastLevel()) + 1u;
				const uint64_t       guest_size = texture.image != nullptr ? texture.image->guest_size : 0u;
				uint32_t             blocks     = 0;
				uint32_t             nonzero    = 0;
				uint8_t              hdr[4]     = {};
				uint8_t              last[8]    = {};
				uint32_t             last_nz    = 0;
				uint32_t             last_level = 0;
				uint32_t             last_tail  = 0;
				uint32_t             last_x     = 0;
				uint32_t             last_y     = 0;
				bool                 ok         = false;
				if (Gen5GetStandard4KBTextureMipLayout(169u, texture.guest_width, texture.guest_height, texture.guest_pitch, levels,
				                                       &mip_layout) &&
				    mip_layout.linear_size > 0u && mip_layout.linear_size <= (2ull << 20u) && guest_size >= mip_layout.tiled.size &&
				    Core::VirtualMemory::IsRangeReadable(texture.guest_addr, guest_size))
				{
					std::vector<uint8_t> linear(static_cast<size_t>(mip_layout.linear_size));
					if (Gen5DetileStandard4KBTextureMipChain(linear.data(), linear.size(),
					                                         reinterpret_cast<const void*>(texture.guest_addr), guest_size, mip_layout))
					{
						const auto& lod0 = mip_layout.level[0];
						if (lod0.linear_size >= 8u && static_cast<uint64_t>(lod0.linear_offset) + 128u <= linear.size())
						{
							ok              = true;
							const auto* blk = linear.data() + lod0.linear_offset;
							std::memcpy(hdr, blk, 4u);
							const uint32_t to_sample = std::min(16u, lod0.linear_size / 8u);
							for (uint32_t i = 0; i < to_sample; ++i)
							{
								++blocks;
								for (uint32_t b = 0; b < 8u; ++b)
								{
									nonzero += (blk[i * 8u + b] != 0u ? 1u : 0u);
								}
							}
						}
						last_level = levels - 1u;
						const auto& lodn = mip_layout.level[last_level];
						last_tail        = lodn.in_mip_tail ? 1u : 0u;
						last_x           = lodn.tail_x;
						last_y           = lodn.tail_y;
						if (lodn.linear_size >= 8u &&
						    static_cast<uint64_t>(lodn.linear_offset) + 8u <= linear.size())
						{
							std::memcpy(last, linear.data() + lodn.linear_offset, 8u);
							for (uint32_t b = 0; b < 8u; ++b)
							{
								last_nz += (last[b] != 0u ? 1u : 0u);
							}
						}
					}
				}
				std::fprintf(out,
				             "KYTY_TRACE_BC1_LOD0 ordinal=%u slot=%d addr=0x%012" PRIx64
				             " guest_size=%" PRIu64 " ok=%u blocks=%u nonzero=%u hdr=%02x%02x%02x%02x"
				             " last_level=%u last_tail=%u last_xy=%u,%u last_nz=%u last=%02x%02x%02x%02x%02x%02x%02x%02x\n",
				             session.ordinal, texture.slot, texture.guest_addr, guest_size, ok ? 1u : 0u, blocks, nonzero, hdr[0], hdr[1],
				             hdr[2], hdr[3], last_level, last_tail, last_x, last_y, last_nz, last[0], last[1], last[2], last[3], last[4],
				             last[5], last[6], last[7]);
			}
		}
	}
	if (draw.vertex_input != nullptr)
	{
		EmitDrawMaterialTraceStorage(out, session.ordinal, "VS", draw.vertex_input->bind.storage_buffers);
		const auto& vs   = *draw.vertex_input;
		const auto& st   = vs.bind.storage_buffers;
		const auto& zero = vs.bind.zero_sbuffer_resources;
		const int   base = vs.gs_prolog ? 8 : 0;
		static constexpr int kVsScalars[] = {8, 12, 16};
		for (int scalar: kVsScalars)
		{
			const int api = scalar - base;
			int       found = -1;
			for (int i = 0; i < st.buffers_num && i < 16; ++i)
			{
				if (st.start_register[i] == api)
				{
					found = i;
					break;
				}
			}
			int zeroed = 0;
			for (int i = 0; i < zero.buffers_num && i < 16; ++i)
			{
				if (zero.start_register[i] == scalar || zero.start_register[i] == api)
				{
					zeroed = 1;
					break;
				}
			}
			if (found < 0)
			{
				std::fprintf(out,
				    "KYTY_TRACE_DRAW_VS_SLOT ordinal=%u scalar=%d api=%d bound=0 zeroed=%u fetch_attrib=%d fetch_buffer=%d "
				    "gs_prolog=%u storage_n=%d\n",
				    session.ordinal, scalar, api, zeroed, vs.fetch_attrib_reg, vs.fetch_buffer_reg, vs.gs_prolog ? 1u : 0u,
				    st.buffers_num);
				continue;
			}
			const auto&    resource = st.buffers[found];
			const uint64_t addr     = resource.Base48();
			const uint32_t stride   = resource.Stride();
			const uint32_t records  = resource.NumRecords();
			const uint64_t bytes    = ShaderBufferByteSize(stride, records);
			const uint64_t materialized = (addr != 0 && bytes != 0) ? GpuMemoryGetAllocatedRangePrefix(addr, bytes) : 0;
			const bool     oob      = ShaderGen5SBufferDescriptorAlwaysOutOfBounds(resource);
			uint32_t       words[9] = {};
			uint32_t       readable = 0;
			const uint64_t peek_bytes = std::min<uint64_t>(bytes, sizeof(words));
			if (addr != 0 && peek_bytes > 0 && Core::VirtualMemory::IsRangeReadable(addr, peek_bytes))
			{
				std::memcpy(words, reinterpret_cast<const void*>(addr), static_cast<size_t>(peek_bytes));
				readable = static_cast<uint32_t>(peek_bytes / sizeof(uint32_t));
			}
			float floats[9] = {};
			std::memcpy(floats, words, sizeof(floats));
			std::fprintf(out,
			    "KYTY_TRACE_DRAW_VS_SLOT ordinal=%u scalar=%d api=%d bound=1 zeroed=%u index=%d slot=%d access=%u usage=%u "
			    "raw_smem=%u oob=%u addr=0x%012" PRIx64 " stride=%u records=%u bytes=%" PRIu64 " materialized=%" PRIu64
			    " fmt=%u dstsel=0x%x add_tid=%u swizzle=%u dw3_type=%u "
			    "v0=0x%08x v1=0x%08x v2=0x%08x v3=0x%08x readable=%u "
			    "f0=%.6g f1=%.6g f2=%.6g f3=%.6g f4=%.6g f5=%.6g f6=%.6g f7=%.6g f8=%.6g\n",
			    session.ordinal, scalar, api, zeroed, found, st.slots[found], static_cast<uint32_t>(st.accesses[found]),
			    static_cast<uint32_t>(st.usages[found]), st.raw_smem_use[found] ? 1u : 0u, oob ? 1u : 0u, addr, stride, records,
			    bytes, materialized, static_cast<uint32_t>(resource.Format()), resource.DstSelXYZW(),
			    resource.AddTid() ? 1u : 0u, resource.SwizzleEnabled() ? 1u : 0u, (resource.fields[3] >> 28u) & 0xfu,
			    resource.fields[0], resource.fields[1], resource.fields[2], resource.fields[3], readable,
			    static_cast<double>(floats[0]), static_cast<double>(floats[1]), static_cast<double>(floats[2]),
			    static_cast<double>(floats[3]), static_cast<double>(floats[4]), static_cast<double>(floats[5]),
			    static_cast<double>(floats[6]), static_cast<double>(floats[7]), static_cast<double>(floats[8]));
			// Skybox VS loads the second 4x4 from s[16:19] at byte 272.
			if (bytes >= 336u && addr != 0 && Core::VirtualMemory::IsRangeReadable(addr + 272u, 64u))
			{
				float off[16] = {};
				std::memcpy(off, reinterpret_cast<const void*>(addr + 272u), sizeof(off));
				std::fprintf(out,
				    "KYTY_TRACE_DRAW_VS_SLOT_OFF272 ordinal=%u scalar=%d addr=0x%012" PRIx64
				    " m0=%.6g m1=%.6g m2=%.6g m3=%.6g m4=%.6g m5=%.6g m6=%.6g m7=%.6g "
				    "m8=%.6g m9=%.6g m10=%.6g m11=%.6g m12=%.6g m13=%.6g m14=%.6g m15=%.6g\n",
				    session.ordinal, scalar, addr, static_cast<double>(off[0]), static_cast<double>(off[1]),
				    static_cast<double>(off[2]), static_cast<double>(off[3]), static_cast<double>(off[4]),
				    static_cast<double>(off[5]), static_cast<double>(off[6]), static_cast<double>(off[7]),
				    static_cast<double>(off[8]), static_cast<double>(off[9]), static_cast<double>(off[10]),
				    static_cast<double>(off[11]), static_cast<double>(off[12]), static_cast<double>(off[13]),
				    static_cast<double>(off[14]), static_cast<double>(off[15]));
			}
		}
	}
	if (bind != nullptr)
	{
		EmitDrawMaterialTraceStorage(out, session.ordinal, "PS", bind->storage_buffers);
	}
	std::fprintf(out, "KYTY_TRACE_DRAW_PS_END ordinal=%u\n", session.ordinal);
	std::fflush(out);
}

static void EmitDrawMaterialTraceStorage(FILE* out, uint32_t ordinal, const char* stage, const ShaderStorageResources& storage)
{
	const int count = std::min(storage.buffers_num, 8);
	for (int i = 0; i < count; ++i)
	{
		const auto&    resource = storage.buffers[i];
		const uint64_t addr     = resource.Base48();
		const uint32_t stride   = resource.Stride();
		const uint32_t records  = resource.NumRecords();
		const uint64_t bytes    = ShaderBufferByteSize(stride, records);
		const bool     oob      = ShaderGen5SBufferDescriptorAlwaysOutOfBounds(resource);
		uint32_t       words[28] = {};
		uint32_t       readable  = 0;
		const uint64_t peek_n    = std::min<uint64_t>(bytes, sizeof(words));
		if (addr != 0 && peek_n > 0 && Core::VirtualMemory::CopyFromGuest(words, addr, peek_n))
		{
			readable = static_cast<uint32_t>(peek_n / sizeof(uint32_t));
		}
		float floats[28] = {};
		std::memcpy(floats, words, sizeof(floats));
		std::fprintf(out,
		    "KYTY_TRACE_DRAW_%s_STORAGE ordinal=%u index=%d sgpr=%d slot=%d access=%u usage=%u raw_smem=%u oob=%u"
		    " addr=0x%012" PRIx64 " stride=%u records=%u bytes=%" PRIu64
		    " fmt=%u dstsel=0x%x add_tid=%u swizzle=%u index_stride=%u oob_select=%u dw3_type=%u"
		    " v0=0x%08x v1=0x%08x v2=0x%08x v3=0x%08x readable=%u"
		    " f0=%.6g f1=%.6g f2=%.6g f3=%.6g f4=%.6g f5=%.6g f6=%.6g f7=%.6g"
		    " f8=%.6g f9=%.6g f10=%.6g f11=%.6g f12=%.6g f13=%.6g f14=%.6g f15=%.6g\n",
		    stage, ordinal, i, storage.start_register[i], storage.slots[i], static_cast<uint32_t>(storage.accesses[i]),
		    static_cast<uint32_t>(storage.usages[i]), storage.raw_smem_use[i] ? 1u : 0u, oob ? 1u : 0u, addr, stride, records, bytes,
		    static_cast<uint32_t>(resource.Format()), resource.DstSelXYZW(), resource.AddTid() ? 1u : 0u,
		    resource.SwizzleEnabled() ? 1u : 0u, static_cast<uint32_t>(resource.IndexStride()),
		    static_cast<uint32_t>(resource.OutOfBounds()), (resource.fields[3] >> 30u) & 0x3u, resource.fields[0], resource.fields[1],
		    resource.fields[2], resource.fields[3], readable, static_cast<double>(floats[0]), static_cast<double>(floats[1]),
		    static_cast<double>(floats[2]), static_cast<double>(floats[3]), static_cast<double>(floats[4]),
		    static_cast<double>(floats[5]), static_cast<double>(floats[6]), static_cast<double>(floats[7]),
		    static_cast<double>(floats[8]), static_cast<double>(floats[9]), static_cast<double>(floats[10]),
		    static_cast<double>(floats[11]), static_cast<double>(floats[12]), static_cast<double>(floats[13]),
		    static_cast<double>(floats[14]), static_cast<double>(floats[15]));
		std::fprintf(out,
		    "KYTY_TRACE_DRAW_%s_STORAGE_TAIL ordinal=%u index=%d readable=%u"
		    " f16=%.6g f17=%.6g f18=%.6g f19=%.6g f20=%.6g f21=%.6g f22=%.6g f23=%.6g"
		    " f24=%.6g f25=%.6g f26=%.6g f27=%.6g\n",
		    stage, ordinal, i, readable, static_cast<double>(floats[16]), static_cast<double>(floats[17]),
		    static_cast<double>(floats[18]), static_cast<double>(floats[19]), static_cast<double>(floats[20]),
		    static_cast<double>(floats[21]), static_cast<double>(floats[22]), static_cast<double>(floats[23]),
		    static_cast<double>(floats[24]), static_cast<double>(floats[25]), static_cast<double>(floats[26]),
		    static_cast<double>(floats[27]));
		// Bounded, opt-in CPU reference for small VS constant blocks. Preserve
		// exact words so scalar-load results can be compared without rounding.
		if (stage[0] == 'V' && storage.start_register[i] >= 0 && addr != 0u && bytes <= 1024u &&
		    ShaderStorageUsageIsReadOnly(storage.usages[i]))
		{
			for (uint64_t offset = 0; offset + sizeof(uint32_t) <= bytes; offset += 64u)
			{
				uint32_t block[16] {};
				const uint32_t count = static_cast<uint32_t>(std::min<uint64_t>(sizeof(block), bytes - offset) / sizeof(uint32_t));
				const bool ok = Core::VirtualMemory::CopyFromGuest(block, addr + offset, count * sizeof(uint32_t));
				std::fprintf(out, "KYTY_TRACE_DRAW_VS_STORAGE_WORDS ordinal=%u index=%d off=%" PRIu64 " w=%u ok=%u v=",
				             ordinal, i, offset, count, ok ? 1u : 0u);
				if (ok)
				{
					for (uint32_t word = 0; word < count; ++word)
					{
						std::fprintf(out, "%s%08x", word == 0u ? "" : ":", block[word]);
					}
				}
				std::fputc('\n', out);
			}
		}
		if (bytes == 512u && addr != 0u)
		{
			float nrm[12] = {};
			// The exact VS consumes the whole tail through byte 511. Keep this
			// opt-in material trace complete so the final coefficient group is
			// not mistaken for an absent varying producer.
			float sh[28] = {};
			(void)Core::VirtualMemory::CopyFromGuest(nrm, addr + 64u, sizeof(nrm));
			(void)Core::VirtualMemory::CopyFromGuest(sh, addr + 400u, sizeof(sh));
			std::fprintf(out,
			             "KYTY_TRACE_%s_OBJCB ordinal=%u index=%d sgpr=%d "
			             "n64=%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g sh400=",
			             stage, ordinal, i, storage.start_register[i], static_cast<double>(nrm[0]), static_cast<double>(nrm[1]),
			             static_cast<double>(nrm[2]), static_cast<double>(nrm[3]), static_cast<double>(nrm[4]),
			             static_cast<double>(nrm[5]), static_cast<double>(nrm[6]), static_cast<double>(nrm[7]),
			             static_cast<double>(nrm[8]), static_cast<double>(nrm[9]), static_cast<double>(nrm[10]),
			             static_cast<double>(nrm[11]));
			for (uint32_t coefficient = 0; coefficient < 28u; ++coefficient)
			{
				std::fprintf(out, "%s%.6g", coefficient == 0u ? "" : ",", static_cast<double>(sh[coefficient]));
			}
			std::fputc('\n', out);
		}
		if (stage[0] == 'P' && bytes == 512u && addr != 0u && Core::VirtualMemory::IsRangeReadable(addr + 180u, 8u))
		{
			float scale[2] = {};
			std::memcpy(scale, reinterpret_cast<const void*>(addr + 180u), sizeof(scale));
			std::fprintf(out, "KYTY_TRACE_PS_SCALE180 ordinal=%u index=%d sgpr=%d s58=%.6g s59=%.6g\n", ordinal, i,
			             storage.start_register[i], static_cast<double>(scale[0]), static_cast<double>(scale[1]));
		}
		if (stage[0] == 'P' && bytes >= 80u && bytes <= 176u && addr != 0u &&
		    Core::VirtualMemory::IsRangeReadable(addr, std::min<uint64_t>(bytes, 80u)))
		{
			float extra[4] = {};
			if (bytes >= 80u && Core::VirtualMemory::IsRangeReadable(addr + 64u, sizeof(extra)))
			{
				std::memcpy(extra, reinterpret_cast<const void*>(addr + 64u), sizeof(extra));
			}
			std::fprintf(out,
			             "KYTY_TRACE_PS_LIGHT ordinal=%u index=%d sgpr=%d bytes=%" PRIu64
			             " count32=%.6g bias64=%.6g f16=%.6g f17=%.6g f18=%.6g f19=%.6g\n",
			             ordinal, i, storage.start_register[i], bytes, static_cast<double>(floats[8]),
			             static_cast<double>(extra[0]), static_cast<double>(extra[0]), static_cast<double>(extra[1]),
			             static_cast<double>(extra[2]), static_cast<double>(extra[3]));
		}
		if (stage[0] == 'P' && bytes >= 1024u && bytes <= (64u << 10u) && addr != 0u)
		{
			static uint32_t table_peeks = 0;
			if (table_peeks < 2u && Core::VirtualMemory::IsRangeReadable(addr, bytes))
			{
				++table_peeks;
				const auto*      words_all = reinterpret_cast<const uint32_t*>(addr);
				const uint32_t   word_n    = static_cast<uint32_t>(bytes / 4u);
				uint32_t         nonzero   = 0;
				uint32_t         first_off = 0;
				uint32_t         first_w   = 0;
				for (uint32_t w = 0; w < word_n; ++w)
				{
					if (words_all[w] != 0u)
					{
						++nonzero;
						if (first_w == 0u)
						{
							first_off = w * 4u;
							first_w   = words_all[w];
						}
					}
				}
				std::fprintf(out,
				             "KYTY_TRACE_PS_TABLE ordinal=%u index=%d addr=0x%012" PRIx64
				             " bytes=%" PRIu64 " words=%u nonzero=%u first_off=%u first=0x%08x\n",
				             ordinal, i, addr, bytes, word_n, nonzero, first_off, first_w);
			}
		}
	}
}

// vertex/storage/texture/sampler preparation and descriptor bind

VulkanBuffer* TryUploadTransientReadOnlyBuffer(CommandBuffer* buffer, uint64_t addr, uint64_t size, bool read_only,
                                               VkBufferUsageFlags usage, uint64_t read_begin, bool zero_tail)
{
	if (buffer == nullptr || !read_only || size == 0u || size > kGpuMemoryMaxTransientReadOnlyBytes || read_begin >= size)
	{
		return nullptr;
	}

	uint64_t validation_ns = 0u;
	uint64_t upload_ns     = 0u;
	uint64_t compare_ns    = 0u;
	bool     reused        = false;
	auto*    result =
	    buffer->CaptureTransientSnapshotBuffer(addr, size, read_begin, usage, zero_tail, &validation_ns, &upload_ns, &compare_ns,
	                                           &reused);
	DebugStatsRecordTransientBufferProbe(validation_ns, 0, upload_ns, result != nullptr, reused, compare_ns);
	return result;
}

// The vertex object at object_addr was seeded from guest bytes; storage results of this
// queue the guest does not hold yet are copied over the bytes the draw reads, [vaddr,
// vaddr + size). A shared vertex pool can hold hundreds of them; other draws copy their own.
// Returns the storage result to fetch instead, when one result holds every byte the draw reads from
// `fetch_base` on and its write is already ordered before this point of the recording; the draw then
// reads it in place without leaving the render pass.
static const GpuMemoryStorageSeedSource* CopyPendingStorageIntoVertices(CommandBuffer* buffer, VkCommandBuffer vk_buffer,
                                                                       VulkanBuffer* vertices, uint64_t object_addr,
                                                                       uint64_t fetch_base, uint64_t vaddr, uint64_t size,
                                                                       std::vector<GpuMemoryStorageSeedSource>* sources_out)
{
	SubmissionId reader;
	EXIT_IF(!buffer->GetSubmissionId(&reader));
	auto& sources = *sources_out;
	sources.clear();
	GpuMemoryCollectStorageForGuestSeed(vaddr, size, reader, &sources);
	if (sources.empty())
	{
		return nullptr;
	}
	if (sources.size() == 1)
	{
		const auto&    source     = sources[0];
		const uint64_t block_base = source.vaddr - source.offset;
		if (source.vaddr == vaddr && source.size == size && fetch_base >= block_base &&
		    (source.buffer->usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) != 0u &&
		    buffer->OrderEarlierDeviceWrite(source.device_write_time, vk_buffer))
		{
			return &source;
		}
	}

	auto*           cmd = buffer->RecordOutsideRenderPass();
	VkMemoryBarrier before {};
	before.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	before.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	before.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	VkMemoryBarrier after {};
	after.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	after.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);
	for (size_t i = 0; i < sources.size(); i++)
	{
		// Overlapping results land oldest first, so the newest write wins.
		if (i != 0)
		{
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0,
			                     nullptr);
		}
		const auto&  source = sources[i];
		VkBufferCopy region {source.buffer->guest_offset + source.offset, source.vaddr - object_addr, source.size};
		vkCmdCopyBuffer(cmd, source.buffer->buffer, vertices->buffer, 1, &region);
	}
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1, &after, 0, nullptr, 0, nullptr);
	return nullptr;
}

// A non-in-place storage buffer was seeded from guest bytes; copy any overlapping
// writable storage results of this queue that are newer than `target` into it in
// write-time order so the consumer sees the latest GPU writes without a host write-back.
static void CopyPendingStorageIntoStorageBuffer(CommandBuffer* buffer, const VulkanBuffer* target, uint64_t object_addr,
                                                const std::vector<GpuMemoryStorageSeedSource>& sources)
{
	if (buffer == nullptr || target == nullptr || target->buffer == nullptr || target->guest_in_place || sources.empty())
	{
		return;
	}
	uint64_t self_write_time = 0u;
	for (const auto& source: sources)
	{
		if (source.buffer == target)
		{
			self_write_time = std::max(self_write_time, source.device_write_time);
		}
	}
	bool any = false;
	for (const auto& source: sources)
	{
		if (source.buffer != nullptr && source.buffer != target && source.buffer->buffer != nullptr &&
		    (self_write_time == 0u || source.device_write_time > self_write_time))
		{
			any = true;
			break;
		}
	}
	if (!any)
	{
		return;
	}

	auto*           cmd = buffer->RecordOutsideRenderPass();
	VkMemoryBarrier before {};
	before.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	before.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	before.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	VkMemoryBarrier after {};
	after.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	const VkPipelineStageFlags consumer_stages =
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | (buffer->SupportsGraphics() ? VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT : 0u);
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0, nullptr);
	bool copied_any = false;
	for (const auto& source: sources)
	{
		if (source.buffer == nullptr || source.buffer == target || source.buffer->buffer == nullptr ||
		    (self_write_time != 0u && source.device_write_time <= self_write_time))
		{
			continue;
		}
		if (copied_any)
		{
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &before, 0, nullptr, 0,
			                     nullptr);
		}
		VkBufferCopy region {source.buffer->guest_offset + source.offset, target->guest_offset + (source.vaddr - object_addr),
		                     source.size};
		vkCmdCopyBuffer(cmd, source.buffer->buffer, target->buffer, 1, &region);
		copied_any = true;
	}
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, consumer_stages, 0, 1, &after, 0, nullptr, 0, nullptr);
}

static VkBuffer ZeroVertexBuffer(GraphicContext* ctx)
{
	// Large enough for the widest attribute format; a stride of zero keeps every fetch at its start.
	static constexpr uint64_t kBytes = 32u;
	static auto* const zero = [ctx]
	{
		auto* created            = new VulkanBuffer;
		created->usage           = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
		created->memory.property = static_cast<uint32_t>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		created->buffer          = nullptr;
		VulkanCreateBuffer(ctx, kBytes, created);
		EXIT_IF(created->buffer == nullptr);
		void* data = nullptr;
		VulkanMapMemory(ctx, &created->memory, &data);
		std::memset(data, 0, kBytes);
		VulkanUnmapMemory(ctx, &created->memory);
		return created;
	}();
	return zero->buffer;
}

VertexStreamRead ResolveVertexStreamRead(const ShaderVertexInputInfo& input, int stream, const VertexStreamDrawRange& range)
{
	const auto& buffer_info = input.buffers[stream];
	const bool  instance    = buffer_info.instance;
	// An instance range past 32 bits is unknown; the stream then keeps every declared record.
	const uint64_t instance_end     = static_cast<uint64_t>(range.first_instance) + range.instance_count;
	const uint32_t instance_records = instance_end > UINT32_MAX ? 0u : static_cast<uint32_t>(instance_end);
	const uint32_t stream_offset    = ShaderVertexStreamRecordOffset(input);
	// A base beyond the declared records cannot shift the stream; the fetch
	// then reads from the buffer base as before. The vertex offset never
	// shifts a stream indexed by the instance id.
	const uint32_t shift     = !instance && stream_offset < buffer_info.num_records ? stream_offset : 0u;
	const uint32_t available = buffer_info.num_records - shift;
	const uint32_t required  = instance ? instance_records : range.required_records;
	const uint32_t first     = instance ? 0u : range.first_record;
	const uint32_t records   = required == 0 ? available : std::min(available, required);

	VertexStreamRead read;
	read.address = buffer_info.addr + static_cast<uint64_t>(shift) * buffer_info.stride;
	read.size    = ShaderBufferByteSize(buffer_info.stride, records);
	// Records below the draw's first vertex are never fetched.
	read.read_begin = buffer_info.stride != 0u && first < records ? static_cast<uint64_t>(buffer_info.stride) * first : 0u;
	// Fetches past the captured records only exist when the draw range is unknown or
	// clamped, or when an attribute reaches beyond its record. The instance range
	// comes from the draw itself, so it is always exact.
	read.tail_fetched = (!instance && !range.records_exact) || required == 0 || required > available ||
	                    VulkanVertexInputBindingFetchEnd(input, stream) > buffer_info.stride;
	return read;
}

void BindVertexBuffers(uint64_t submit_id, CommandBuffer* buffer, VkCommandBuffer vk_buffer, const ShaderVertexInputInfo& input,
	                   uint32_t first_record, uint32_t required_records, bool records_exact, uint32_t first_instance,
	                   uint32_t instance_count)
{
	EXIT_IF(buffer == nullptr || vk_buffer == nullptr || g_render_ctx == nullptr);

	const VertexStreamDrawRange range {first_record, required_records, records_exact, first_instance, instance_count};
	std::vector<GpuMemoryStorageSeedSource> seed_sources;
	for (int i = 0; i < input.buffers_num; i++)
	{
		const auto& buffer_info = input.buffers[i];
		const auto [address, size, read_begin, tail_fetched] = ResolveVertexStreamRead(input, i, range);
		// Guest memory that holds the stream's current bytes is fetched from its imported
		// pages. A fetch past the records reads zero, which only a copy provides.
		VkBuffer     guest_pages  = nullptr;
		VkDeviceSize guest_offset = 0;
		auto*        ctx          = g_render_ctx->GetGraphicCtx();
		if (!tail_fetched && read_begin < size &&
		    GuestDeviceAddressResolveDrawInput(ctx, address, size, &guest_pages, &guest_offset) &&
		    GpuMemoryRangeHoldsGuestBytes(address + read_begin, size - read_begin))
		{
			buffer->DeferredState(vk_buffer)->BindVertexBuffers(static_cast<uint32_t>(i), 1, &guest_pages, &guest_offset);
			continue;
		}

		auto* vertices = TryUploadTransientReadOnlyBuffer(buffer, address, size, true, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, read_begin,
		                                                  tail_fetched);
		VkDeviceSize offset   = 0;
		uint64_t     storage_addr = 0;
		uint64_t     storage_size = 0;
		if (vertices == nullptr && GpuMemoryFindStorageContaining(address, size, &storage_addr, &storage_size))
		{
			// The stream lies in memory a storage object holds: fetch it from that
			// object, as the guest GPU reads the same memory. A vertex object over it
			// would reclaim the storage object, and the next dispatch the vertex one.
			// The guest's own cache flushes order shader writes before the fetch.
			vertices = static_cast<VulkanBuffer*>(GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, storage_addr,
			                                                            storage_size, StorageBufferGpuObject(1, storage_size, true)));
			offset   = address - storage_addr;
		}
		if (vertices == nullptr)
		{
			// Draws sharing a vertex pool fetch it from a different record each; one object over the
			// declared stream, bound at the draw's record, serves them all instead of one per window.
			const uint64_t declared     = ShaderBufferByteSize(buffer_info.stride, buffer_info.num_records);
			const bool     whole_stream = declared != 0u && declared <= kGpuMemoryMaxTransientReadOnlyBytes;
			const uint64_t stream_addr  = whole_stream ? buffer_info.addr : address;
			const uint64_t stream_size  = whole_stream ? declared : size;
			// A pool drawn from an advancing V# base declares each draw's stream inside the previous one,
			// or across it: bind into the object that holds the stream, or else the draw's exact fetch
			// window, instead of replacing that object on every draw.
			uint64_t object_addr = 0;
			uint64_t object_size = 0;
			if (!GpuMemoryFindVertexContaining(stream_addr, stream_size, &object_addr, &object_size) &&
			    (!whole_stream || tail_fetched || !GpuMemoryFindVertexContaining(address, size, &object_addr, &object_size)))
			{
				object_addr = stream_addr;
				object_size = stream_size;
			}
			vertices = static_cast<VulkanBuffer*>(GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, object_addr,
			                                                            object_size, VertexBufferGpuObject()));
			offset   = address - object_addr;
			if (vertices != nullptr)
			{
				// With the fetch range unknown the draw can read anywhere in its stream.
				const uint64_t copy_addr = tail_fetched ? stream_addr : address + read_begin;
				const uint64_t copy_size = tail_fetched ? stream_size : size - read_begin;
				if (copy_size != 0u)
				{
					// A fetch past the stream reads zero only from the seeded copy.
					const auto* in_place = CopyPendingStorageIntoVertices(buffer, tail_fetched ? VK_NULL_HANDLE : vk_buffer, vertices,
					                                                      object_addr, address, copy_addr, copy_size, &seed_sources);
					if (in_place != nullptr)
					{
						const uint64_t block_base = in_place->vaddr - in_place->offset;
						VkDeviceSize   in_place_offset = in_place->buffer->guest_offset + (address - block_base);
						buffer->DeferredState(vk_buffer)->BindVertexBuffers(static_cast<uint32_t>(i), 1, &in_place->buffer->buffer, &in_place_offset);
						continue;
					}
				}
			}
		}
		if (vertices == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: vertices == nullptr condition ignored (continuing)\n"); }

		offset += vertices->guest_offset;
		buffer->DeferredState(vk_buffer)->BindVertexBuffers(static_cast<uint32_t>(i), 1, &vertices->buffer, &offset);
	}
	if (VulkanVertexInputHasEmptyResource(input))
	{
		const VkBuffer     zero   = ZeroVertexBuffer(g_render_ctx->GetGraphicCtx());
		const VkDeviceSize offset = 0;
		buffer->DeferredState(vk_buffer)->BindVertexBuffers(static_cast<uint32_t>(input.buffers_num), 1, &zero, &offset);
	}
}

static Emulator::Agent::Lifecycle::StorageBindingProvenance DescribeStorageBinding(const ShaderStorageResources& storage_buffers,
                                                                                      int index)
{
	Emulator::Agent::Lifecycle::StorageBindingProvenance binding {};
	switch (storage_buffers.accesses[index])
	{
		case ShaderStorageAccess::Unknown: binding.access = Emulator::Agent::Lifecycle::StorageAccessClass::Unknown; break;
		case ShaderStorageAccess::Raw: binding.access = Emulator::Agent::Lifecycle::StorageAccessClass::Raw; break;
		case ShaderStorageAccess::Typed: binding.access = Emulator::Agent::Lifecycle::StorageAccessClass::Typed; break;
		case ShaderStorageAccess::Mixed: binding.access = Emulator::Agent::Lifecycle::StorageAccessClass::Mixed; break;
		case ShaderStorageAccess::UnusedMetadata: binding.access = Emulator::Agent::Lifecycle::StorageAccessClass::Unknown; break;
	}
	switch (storage_buffers.sources[index])
	{
		case ShaderStorageBindingSource::DirectResource:
			binding.source = Emulator::Agent::Lifecycle::StorageBindingSource::Direct;
			break;
		case ShaderStorageBindingSource::MetadataSharp:
			binding.source = Emulator::Agent::Lifecycle::StorageBindingSource::Metadata;
			break;
		case ShaderStorageBindingSource::DynamicScalarLoad:
			binding.source = Emulator::Agent::Lifecycle::StorageBindingSource::Dynamic;
			break;
	}
	switch (storage_buffers.unknown_reasons[index])
	{
		case ShaderStorageUnknownReason::None: binding.unknown_reason = Emulator::Agent::Lifecycle::StorageUnknownReason::None; break;
		case ShaderStorageUnknownReason::CodeUnavailable:
			binding.unknown_reason = Emulator::Agent::Lifecycle::StorageUnknownReason::CodeUnavailable;
			break;
		case ShaderStorageUnknownReason::NoMatchingInstruction:
			binding.unknown_reason = Emulator::Agent::Lifecycle::StorageUnknownReason::NoMatchingInstruction;
			break;
		case ShaderStorageUnknownReason::RegisterBaseMismatch:
			binding.unknown_reason = Emulator::Agent::Lifecycle::StorageUnknownReason::RegisterBaseMismatch;
			break;
		case ShaderStorageUnknownReason::MetadataOnlyBinding:
			binding.unknown_reason = Emulator::Agent::Lifecycle::StorageUnknownReason::MetadataOnlyBinding;
			break;
	}
	binding.code_available = storage_buffers.code_available[index];
	binding.exact_match    = storage_buffers.exact_matches[index];
	binding.indirect_use   = storage_buffers.indirect_descriptor_use[index];
	binding.raw_vmem_oob_guarded = storage_buffers.raw_vmem_oob_guarded[index];
	binding.raw_smem_use         = storage_buffers.raw_smem_use[index];
	binding.raw_tbuffer_use      = storage_buffers.raw_tbuffer_use[index];
	return binding;
}

static Emulator::Agent::Lifecycle::StorageRangeBacking DescribeStorageRangeBacking(
	Emulator::GuestMemory::MappedRangeKind kind)
{
	switch (kind)
	{
		case Emulator::GuestMemory::MappedRangeKind::None: return Emulator::Agent::Lifecycle::StorageRangeBacking::None;
		case Emulator::GuestMemory::MappedRangeKind::Physical: return Emulator::Agent::Lifecycle::StorageRangeBacking::Physical;
		case Emulator::GuestMemory::MappedRangeKind::Flexible: return Emulator::Agent::Lifecycle::StorageRangeBacking::Flexible;
	}
	return Emulator::Agent::Lifecycle::StorageRangeBacking::None;
}

static uint32_t StorageDescriptorFingerprint(const ShaderBufferResource& resource)
{
	uint32_t fingerprint = 2166136261u;
	for (uint32_t field: resource.fields)
	{
		fingerprint ^= field;
		fingerprint *= 16777619u;
	}
	return fingerprint;
}

static Emulator::Agent::Lifecycle::StorageEudSnapshotContext DescribeDynamicEudSnapshot(
	uint64_t submit_id, VkShaderStageFlags stage, const ShaderBindResources& bind, int index,
	const ShaderBufferResource& captured)
{
	const auto& storage = bind.storage_buffers;
	Emulator::Agent::Lifecycle::StorageEudSnapshotContext context {};
	if (storage.sources[index] != ShaderStorageBindingSource::DynamicScalarLoad || !storage.dynamic_sload[index])
	{
		return context;
	}

	context.submit_id            = submit_id;
	context.stage                = stage;
	context.resource_index       = index;
	context.sgpr                 = storage.start_register[index];
	context.slot                 = storage.slots[index];
	context.eud_user_sgpr_num    = bind.extended.eud_user_sgpr_num;
	context.eud_size_dw          = bind.extended.eud_size_dw;
	context.eud_offset_base      = bind.extended.eud_offset_base;
	context.captured_fingerprint = StorageDescriptorFingerprint(captured);

	const uint64_t eud_base = bind.extended.data.Base();
	context.eud_table_base = eud_base;
	const uint64_t eud_bytes = static_cast<uint64_t>(std::max<int>(context.eud_size_dw, context.slot + 4)) * sizeof(uint32_t);
	GpuMemoryRangeProvenance eud_provenance {};
	if (eud_base != 0 && eud_bytes != 0 && GpuMemoryQueryRangeProvenance(eud_base, eud_bytes, &eud_provenance))
	{
		context.eud_object_count = eud_provenance.total_count;
		if (eud_provenance.entry_count != 0)
		{
			const auto& entry = eud_provenance.entries[0];
			context.eud_object_type          = static_cast<uint32_t>(entry.type);
			context.eud_object_submit_id     = entry.submit_id;
			context.eud_object_in_use        = entry.in_use;
			context.eud_object_write_back    = entry.write_back_capable;
			context.eud_dependencies_complete = entry.dependencies_complete;
		}
	}
	const bool slot_valid = context.slot >= 0 && context.slot <= SHADER_GEN5_EUD_MAX_DWORDS - 4;
	context.pointer_valid = bind.extended.used && eud_base != 0 && slot_valid;
	if (context.pointer_valid)
	{
		const uint64_t descriptor_address = eud_base + static_cast<uint64_t>(context.slot) * sizeof(uint32_t);
		context.eud_descriptor_address = descriptor_address;
		ShaderBufferResource live {};
		context.readable = descriptor_address >= eud_base &&
		                   Core::VirtualMemory::CopyFromGuest(live.fields, descriptor_address, sizeof(live.fields));
		if (context.readable)
		{
			context.live_fingerprint = StorageDescriptorFingerprint(live);
			context.changed          = std::memcmp(live.fields, captured.fields, sizeof(live.fields)) != 0;
			context.live_base        = live.Base48();
			context.live_declared_size = ShaderBufferByteSize(live.Stride(), live.NumRecords());
			context.live_materialized_size =
			    GpuMemoryGetAllocatedRangePrefix(context.live_base, context.live_declared_size);
		}
	}
	return context;
}

static Emulator::Agent::Lifecycle::StorageEudSnapshotContext ReportStorageRange(
	uint64_t submit_id, VkShaderStageFlags stage, const ShaderBindResources& bind, int index,
	const ShaderBufferResource& resource, uint64_t base, uint64_t declared_size, uint64_t materialized_size)
{
	const auto& storage_buffers = bind.storage_buffers;
	Emulator::GuestMemory::MappedRange mapped_range {};
	const bool has_mapped_range = declared_size != 0 && Emulator::GuestMemory::GetPort().QueryMappedRange(base, declared_size, &mapped_range);

	Emulator::Agent::Lifecycle::StorageRangeContext context {};
	context.binding           = DescribeStorageBinding(storage_buffers, index);
	context.backing           = has_mapped_range ? DescribeStorageRangeBacking(mapped_range.kind) :
	                                              Emulator::Agent::Lifecycle::StorageRangeBacking::None;
	context.backing_size      = has_mapped_range ? mapped_range.size : 0;
	context.resource_index    = index;
	context.sgpr              = storage_buffers.start_register[index];
	context.slot              = storage_buffers.slots[index];
	context.usage             = static_cast<uint32_t>(storage_buffers.usages[index]);
	context.stride            = resource.Stride();
	context.base              = base;
	context.declared_size     = declared_size;
	context.materialized_size = materialized_size;
	context.descriptor_words[0] = resource.fields[0];
	context.descriptor_words[1] = resource.fields[1];
	context.descriptor_words[2] = resource.fields[2];
	context.descriptor_words[3] = resource.fields[3];
	Emulator::Agent::Lifecycle::StorageEudSnapshotContext eud {};
	if (declared_size == 0 || materialized_size == 0)
	{
		eud = DescribeDynamicEudSnapshot(submit_id, stage, bind, index, resource);
		if (eud.pointer_valid || bind.storage_buffers.sources[index] == ShaderStorageBindingSource::DynamicScalarLoad)
		{
			Emulator::Agent::Lifecycle::EmitStorageEudSnapshot(eud);
		}
		Emulator::Agent::Lifecycle::EmitStorageRangeFatal(context);
	} else
	{
		Emulator::Agent::Lifecycle::EmitStorageRange(context);
	}
	return eud;
}

struct StorageBufferMaterializationTrace
{
	const char*   path                   = "unresolved";
	uint64_t      requested_size         = 0;
	uint64_t      allocated_prefix       = 0;
	uint64_t      transient_bytes_arg    = 0;
	uint64_t      gpu_create_size_arg    = 0;
	bool          read_only              = false;
	bool          smem_copy_attempted    = false;
	bool          smem_copy_succeeded    = false;
	bool          transient_attempted    = false;
	bool          gpu_create_attempted   = false;
	VulkanBuffer* transient_buffer       = nullptr;
	VulkanBuffer* gpu_created_buffer     = nullptr;
};

static void ExitStorageBufferMaterializationFailure(uint64_t submit_id, uint64_t shader_checksum, VkShaderStageFlags stage,
	                                                int index, const ShaderBufferResource& resource, uint32_t usage,
	                                                uint64_t addr, uint64_t declared_size,
	                                                const StorageBufferMaterializationTrace& trace, VulkanBuffer* final_buffer)
{
	const uint64_t fresh_allocated_prefix = GpuMemoryGetAllocatedRangePrefix(addr, trace.requested_size);
	const auto     requested_validation  = GpuMemoryValidateAllocatedRange(addr, trace.requested_size);
	const auto     materialized_validation = GpuMemoryValidateAllocatedRange(addr, trace.allocated_prefix);
	const bool     range_valid = trace.requested_size > 0u && addr <= UINT64_MAX - (trace.requested_size - 1u);

	Kernel::Memory::KernelMappedRange base_mapping {};
	Kernel::Memory::KernelMappedRange full_mapping {};
	const bool base_mapped = Kernel::Memory::KernelQueryMappedRange(addr, 1u, &base_mapping);
	const bool full_mapped = range_valid && Kernel::Memory::KernelQueryMappedRange(addr, trace.requested_size, &full_mapping);

	GpuMemoryOverlapSnapshot overlaps {};
	const bool overlap_query_ok = range_valid && GpuMemoryQueryOverlaps(&addr, &trace.requested_size, 1, &overlaps);
	char       overlap_entries[512] {};
	size_t     overlap_used = 0;
	bool       overlap_text_truncated = false;
	if (overlap_query_ok)
	{
		const uint32_t count = std::min(overlaps.entry_count, GpuMemoryOverlapSnapshot::ENTRIES_MAX);
		for (uint32_t entry = 0; entry < count; ++entry)
		{
			const auto& item = overlaps.entries[entry];
			const int written = std::snprintf(overlap_entries + overlap_used, sizeof(overlap_entries) - overlap_used,
			                                  "%s%u/%u/%u", entry == 0u ? "" : ",",
			                                  static_cast<uint32_t>(item.type), static_cast<uint32_t>(item.relation), item.count);
			if (written < 0 || static_cast<size_t>(written) >= sizeof(overlap_entries) - overlap_used)
			{
				overlap_text_truncated = true;
				break;
			}
			overlap_used += static_cast<size_t>(written);
		}
		overlap_text_truncated = overlap_text_truncated || overlaps.truncated || overlaps.entry_count > count;
	}

	GpuMemoryRangeProvenance provenance {};
	const bool have_provenance = overlap_query_ok && overlaps.total_count != 0u &&
	                             GpuMemoryQueryRangeProvenance(addr, trace.requested_size, &provenance);
	char   provenance_entries[2048] {};
	size_t provenance_used = 0;
	bool   provenance_text_truncated = false;
	if (have_provenance)
	{
		const uint32_t count = std::min(provenance.entry_count, GpuMemoryRangeProvenance::ENTRIES_MAX);
		for (uint32_t entry = 0; entry < count; ++entry)
		{
			const auto& item = provenance.entries[entry];
			const int written = std::snprintf(
			    provenance_entries + provenance_used, sizeof(provenance_entries) - provenance_used,
			    "%s%u/%u/%d/%d/%" PRIu64 "/%u/%" PRIu64 "/%" PRIu64 "/%d/%d/%d", entry == 0u ? "" : ",",
			    static_cast<uint32_t>(item.type), static_cast<uint32_t>(item.relation), item.heap_id, item.object_id,
			    item.logical_generation, static_cast<uint32_t>(item.content_origin), item.submit_id, item.gpu_update_time,
			    item.in_use ? 1 : 0, item.write_back_capable ? 1 : 0, item.dependencies_complete ? 1 : 0);
			if (written < 0 || static_cast<size_t>(written) >= sizeof(provenance_entries) - provenance_used)
			{
				provenance_text_truncated = true;
				break;
			}
			provenance_used += static_cast<size_t>(written);
		}
		provenance_text_truncated = provenance_text_truncated || provenance.truncated || provenance.entry_count > count;
	}

	EXIT("storage buffer materialization failed: shader=%016" PRIx64 " stage=0x%x index=%d submit=%" PRIu64
	     " path=%s addr=0x%012" PRIx64 " usage=%u stride=%u records=%u declared=%" PRIu64 " requested=%" PRIu64
	     " allocated_prefix=%" PRIu64 " fresh_prefix=%" PRIu64 " requested_validation=%u materialized_validation=%u"
	     " range_valid=%d read_only=%d words=%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32
	     " base_mapped=%d base_kind=%u base_prot=%d full_mapped=%d full_kind=%u full_prot=%d"
	     " smem_copy_attempted=%d smem_copy_succeeded=%d transient_attempted=%d transient_bytes_arg=%" PRIu64
	     " transient_wrapper_nonnull=%d transient_vk_buffer_nonnull=%d"
	     " gpu_create_attempted=%d gpu_create_size_arg=%" PRIu64 " gpu_create_wrapper_nonnull=%d gpu_create_vk_buffer_nonnull=%d"
	     " final_wrapper_nonnull=%d final_vk_buffer_nonnull=%d"
	     " overlaps_ok=%d overlaps=%u/%u/truncated:%d/text_truncated:%d/[type/relation/count:%s]"
	     " provenance_ok=%d provenance=%u/%u/truncated:%d/text_truncated:%d/"
	     "[type/relation/heap/object/generation/origin/submit/gpu_update/in_use/writeback/dependencies:%s]\n",
	     shader_checksum, static_cast<unsigned>(stage), index, submit_id, trace.path, addr, usage,
	     static_cast<uint32_t>(resource.Stride()), resource.NumRecords(), declared_size, trace.requested_size,
	     trace.allocated_prefix, fresh_allocated_prefix, static_cast<uint32_t>(requested_validation),
	     static_cast<uint32_t>(materialized_validation), range_valid ? 1 : 0, trace.read_only ? 1 : 0,
	     resource.fields[0], resource.fields[1], resource.fields[2], resource.fields[3], base_mapped ? 1 : 0,
	     static_cast<uint32_t>(base_mapped ? base_mapping.kind : Kernel::Memory::KernelMappedRangeKind::None),
	     base_mapped ? base_mapping.protection : 0, full_mapped ? 1 : 0,
	     static_cast<uint32_t>(full_mapped ? full_mapping.kind : Kernel::Memory::KernelMappedRangeKind::None),
	     full_mapped ? full_mapping.protection : 0, trace.smem_copy_attempted ? 1 : 0, trace.smem_copy_succeeded ? 1 : 0,
	     trace.transient_attempted ? 1 : 0, trace.transient_bytes_arg,
	     trace.transient_buffer != nullptr ? 1 : 0,
	     trace.transient_buffer != nullptr && trace.transient_buffer->buffer != nullptr ? 1 : 0,
	     trace.gpu_create_attempted ? 1 : 0, trace.gpu_create_size_arg,
	     trace.gpu_created_buffer != nullptr ? 1 : 0,
	     trace.gpu_created_buffer != nullptr && trace.gpu_created_buffer->buffer != nullptr ? 1 : 0,
	     final_buffer != nullptr ? 1 : 0,
	     final_buffer != nullptr && final_buffer->buffer != nullptr ? 1 : 0, overlap_query_ok ? 1 : 0,
	     overlap_query_ok ? overlaps.total_count : 0u, overlap_query_ok ? overlaps.entry_count : 0u,
	     overlap_query_ok && overlaps.truncated ? 1 : 0, overlap_text_truncated ? 1 : 0, overlap_entries,
	     have_provenance ? 1 : 0, have_provenance ? provenance.total_count : 0u, have_provenance ? provenance.entry_count : 0u,
	     have_provenance && provenance.truncated ? 1 : 0, provenance_text_truncated ? 1 : 0, provenance_entries);
}

// The device address of [addr, addr + size) when a draw can read the guest
// pages in place: inside one imported run, dword aligned, and no live object
// over it holds a result the guest memory does not show yet.
static bool StorageGuestPagesAddress(uint64_t addr, uint64_t size, uint64_t* device_address)
{
	VkBuffer pages  = nullptr;
	uint64_t offset = 0;
	return GuestDeviceAddressResolveDrawInput(g_render_ctx->GetGraphicCtx(), addr, size, &pages, &offset, device_address) &&
	       (*device_address & 3u) == 0 && GpuMemoryRangeHoldsGuestBytes(addr, size);
}

static uint64_t MaxStorageBufferRange()
{
	static const uint64_t range = []
	{
		VkPhysicalDeviceProperties properties {};
		vkGetPhysicalDeviceProperties(g_render_ctx->GetGraphicCtx()->physical_device, &properties);
		return static_cast<uint64_t>(properties.limits.maxStorageBufferRange);
	}();
	return range;
}

// Read-only storage slots bound to imported guest pages. Each view keeps one
// unique id per buffer, offset and size, so the descriptor sets built with it can
// be found again; the views go when an import does, or when they outgrow the bound.
class GuestPagesViews
{
public:
	// Called before a draw takes views, never while one holds them.
	void BeginDraw()
	{
		const uint64_t removals = GuestDeviceAddressChunkRemovals();
		if (removals != m_removals || m_views.size() >= kMaxViews)
		{
			Clear();
			m_removals = removals;
		}
	}

	VulkanBuffer* Get(VkBuffer pages, uint64_t offset, uint64_t size, uint32_t sub_offset)
	{
		auto& view = m_views[{pages, offset, size}];
		if (view == nullptr)
		{
			view                        = std::make_unique<VulkanBuffer>();
			view->buffer                = pages;
			view->usage                 = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
			view->descriptor_range      = size;
			view->guest_offset          = offset;
			view->descriptor_sub_offset = sub_offset;
			VulkanAssignMemoryUniqueId(&view->memory);
		}
		return view.get();
	}

private:
	static constexpr size_t kMaxViews = 64u * 1024u;

	struct Key
	{
		VkBuffer pages  = nullptr;
		uint64_t offset = 0;
		uint64_t size   = 0;

		bool operator==(const Key& other) const { return pages == other.pages && offset == other.offset && size == other.size; }
	};
	struct KeyHash
	{
		size_t operator()(const Key& key) const
		{
			return std::hash<uint64_t> {}((reinterpret_cast<uintptr_t>(key.pages) * 0x9E3779B97F4A7C15ull) ^ (key.offset * 31u) ^ key.size);
		}
	};

	void Clear()
	{
		for (auto& [key, view]: m_views)
		{
			g_render_ctx->GetDescriptorCache()->FreeDescriptor(view.get());
		}
		m_views.clear();
	}

	std::unordered_map<Key, std::unique_ptr<VulkanBuffer>, KeyHash> m_views;
	uint64_t                                                         m_removals = UINT64_MAX;
};

static GuestPagesViews& StorageGuestPagesViews()
{
	thread_local GuestPagesViews views;
	return views;
}

// A view of [addr, addr + size) when a draw can read the guest pages in place
// through a storage slot: the conditions of a by-address read, and a buffer
// offset the device can bind.
static bool StorageGuestPagesView(uint64_t addr, uint64_t size, bool allow_sub_offset, VulkanBuffer** view)
{
	auto*    ctx    = g_render_ctx->GetGraphicCtx();
	VkBuffer pages  = nullptr;
	uint64_t offset = 0;
	if (size > MaxStorageBufferRange() || !GuestDeviceAddressResolveDrawInput(ctx, addr, size, &pages, &offset) ||
	    !GpuMemoryRangeHoldsGuestBytes(addr, size))
	{
		return false;
	}
	const uint64_t align = std::max<uint64_t>(ctx->min_storage_buffer_offset_alignment, 1u);
	const uint64_t sub   = offset % align;
	if ((offset & 3u) != 0u || (!allow_sub_offset && sub != 0u) || sub > 0x00000fffu || size + sub > MaxStorageBufferRange())
	{
		return false;
	}
	*view = StorageGuestPagesViews().Get(pages, offset, size, static_cast<uint32_t>(sub));
	return true;
}

// A V# row read by device address (ShaderStorageResources::by_address): words
// 0-1 take the address, word 2 the bytes behind it; the stride and word 3 stay.
// The shader sign-extends bit 47, so canonical high-half addresses fit too.
static void WriteStorageAddressRow(uint64_t device_address, uint64_t backed_bytes, ShaderBufferResource* r)
{
	const uint64_t high = device_address >> 47u;
	if ((high != 0u && high != 0x1ffffu) || (device_address & 3u) != 0)
	{
		EXIT("storage buffer device address 0x%016" PRIx64 " is not a dword-aligned canonical 48-bit address\n", device_address);
	}
	r->UpdateAddress48(device_address & ((1ull << 48u) - 1u));
	r->fields[2] = static_cast<uint32_t>(std::min<uint64_t>(backed_bytes, UINT32_MAX));
}

// `snapshot_slots`: slots whose bytes a later proof reads from an immutable snapshot.
static void PrepareStorageBuffers(uint64_t submit_id, CommandBuffer* buffer, VkShaderStageFlags stage,
	                              const ShaderBindResources& bind, VulkanBuffer** buffers, uint32_t** sgprs,
	                              uint64_t shader_checksum, uint64_t snapshot_slots)
{
	KYTY_PROFILER_FUNCTION();
	const auto& storage_buffers = bind.storage_buffers;

	EXIT_IF(buffers == nullptr);
	EXIT_IF(sgprs == nullptr);
	EXIT_IF(*sgprs == nullptr);
	EXIT_IF(buffer == nullptr);

	bool gen5 = Config::IsNextGen();
	StorageGuestPagesViews().BeginDraw();

	constexpr size_t kMaxStorageBuffers = sizeof(storage_buffers.buffers) / sizeof(storage_buffers.buffers[0]);
	uint64_t         slot_addr[kMaxStorageBuffers]     = {};
	uint64_t         slot_size[kMaxStorageBuffers]     = {};
	bool             slot_writable[kMaxStorageBuffers] = {};
	for (int i = 0; i < storage_buffers.buffers_num; i++)
	{
		const auto& desc = storage_buffers.buffers[i];
		slot_addr[i]     = gen5 ? desc.Base48() : desc.Base44();
		slot_size[i]     = ShaderBufferByteSize(desc.Stride(), desc.NumRecords());
		slot_writable[i] = !ShaderStorageUsageIsReadOnly(storage_buffers.usages[i]) && slot_addr[i] != 0u && slot_size[i] != 0u;
	}

	for (int i = 0; i < storage_buffers.buffers_num; i++)
	{
		EXIT_IF(storage_buffers.accesses[i] == ShaderStorageAccess::UnusedMetadata);
		auto r = storage_buffers.buffers[i];

		// Gen5 MUBUF/MTBUF lowering consumes the descriptor's ADD_TID, swizzle
		// and index-stride bits in the shared SPIR-V byte-address equation. Keep
		// the descriptor intact here for both raw and typed resource users.

		if (gen5)
		{
			// OutOfBounds modes (0..3) are descriptor policy; Vulkan SSBO
			// robust access covers the common case. Do not hard-fail.
			// BUFFER_STORE_FORMAT encodes 32-bit elements only, so a written typed V# keeps the 32-bit rule.
			const bool format_loads = storage_buffers.accesses[i] == ShaderStorageAccess::Typed && storage_buffers.format_loads_only[i] &&
			                          ShaderGen5FormatLoadDescriptorSupported(r);
			const bool raw_zero_stride_by_address =
			    storage_buffers.by_address[i] && storage_buffers.accesses[i] == ShaderStorageAccess::Raw && r.Stride() == 0u;
			if (!format_loads && !raw_zero_stride_by_address && !ShaderGen5StorageDescriptorSupported(r, storage_buffers.accesses[i]))
			{
				Emulator::Agent::Lifecycle::StorageFrontierContext context {};
				context.binding         = DescribeStorageBinding(storage_buffers, i);
				context.unbased_match   = storage_buffers.unbased_matches[i];
				context.decoded_unknown = storage_buffers.decoded_unknown[i];
				context.resource_index  = i;
				context.sgpr            = storage_buffers.start_register[i];
				context.slot            = storage_buffers.slots[i];
				context.usage           = static_cast<uint32_t>(storage_buffers.usages[i]);
				context.stride          = r.Stride();
				context.format          = r.Format();
				context.dst_sel         = r.DstSelXYZW();
				context.add_tid         = r.AddTid();
				context.swizzle         = r.SwizzleEnabled();
				Emulator::Agent::Lifecycle::EmitStorageFrontierFatal(context);
				/* [gen5-nonfatal] EXIT("unsupported Gen5 storage buffer format: index=%d start=%d usage=%u stride=%u dstsel=0x%03" PRIx32
				 */
				KYTY_LOG_DEBUG("WARNING: unsupported Gen5 storage buffer format: index=%d start=%d usage=%u stride=%u dstsel=0x%03" PRIx32
				       " (continuing)\n",
				       i, storage_buffers.start_register[i], static_cast<uint32_t>(storage_buffers.usages[i]),
				       static_cast<uint32_t>(r.Stride()), r.DstSelXYZW());
			}
		} else
		{
			const bool address_only_descriptor =
			    storage_buffers.accesses[i] == ShaderStorageAccess::Raw ||
			    (storage_buffers.accesses[i] == ShaderStorageAccess::Unknown && !storage_buffers.code_available[i]);
			if (address_only_descriptor)
			{
				if (!ShaderRawStorageDescriptorSupported(r)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ShaderRawStorageDescriptorSupported(r) condition ignored (continuing)\n"); }
			} else
			{
				if (!((r.Stride() == 4 && r.DstSelXYZW() == DstSel(4, 0, 0, 0) && r.Dfmt() == 4 && r.Nfmt() == 4) ||
				                       (r.Stride() == 4 && r.DstSelXYZW() == DstSel(4, 0, 0, 1) && r.Dfmt() == 4 && r.Nfmt() == 7) ||
				                       (r.Stride() == 8 && r.DstSelXYZW() == DstSel(4, 5, 0, 0) && r.Dfmt() == 11 && r.Nfmt() == 4) ||
				                       (r.Stride() == 16 && r.DstSelXYZW() == DstSel(4, 5, 6, 7) && r.Dfmt() == 14 && r.Nfmt() == 7))) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !((r.Stride() == 4 && r.DstSelXYZW() == DstSel(4, 0, 0, 0) && r.Dfmt() == 4 && r condition ignored (continuing)\n"); }
			}
			if (!(r.MemoryType() == 0x00 || r.MemoryType() == 0x10 || r.MemoryType() == 0x6d)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !(r.MemoryType() == 0x00 || r.MemoryType() == 0x10 || r.MemoryType() == 0x6d) condition ignored (continuing)\n"); }
		}

		auto           addr        = (gen5 ? r.Base48() : r.Base44());
		auto           stride      = r.Stride();
		auto           num_records = r.NumRecords();
		const uint64_t declared_size = ShaderBufferByteSize(stride, num_records);
		const bool read_only = ShaderStorageUsageIsReadOnly(storage_buffers.usages[i]);
		const bool raw_vmem_empty_oob = storage_buffers.raw_vmem_oob_guarded[i] && ShaderGen5RawDescriptorAlwaysOutOfBounds(r);
		const bool raw_smem_empty_oob = storage_buffers.raw_smem_use[i] && ShaderGen5SBufferDescriptorAlwaysOutOfBounds(r);
		const bool raw_empty_oob = gen5 && storage_buffers.accesses[i] == ShaderStorageAccess::Raw &&
		                           !storage_buffers.decoded_unknown[i] && !storage_buffers.raw_tbuffer_use[i] &&
		                           (storage_buffers.raw_vmem_oob_guarded[i] || storage_buffers.raw_smem_use[i]) &&
		                           (!storage_buffers.raw_vmem_oob_guarded[i] || raw_vmem_empty_oob) &&
		                           (!storage_buffers.raw_smem_use[i] || raw_smem_empty_oob);

		StorageBufferMaterializationTrace trace {};
		trace.requested_size = declared_size;
		trace.read_only = read_only;
		VulkanBuffer* buf = nullptr;
		const bool    by_address     = storage_buffers.by_address[i];
		uint64_t      device_address = 0;
		uint64_t      backed_bytes   = 0;
		bool          reads_copy     = false;
		uint64_t      copy_bytes     = 0;
		if (raw_empty_oob || storage_buffers.unread_stream[i])
		{
			trace.path = raw_empty_oob ? "raw_empty_oob_carrier" : "unread_stream_carrier";
			// Every known raw consumer is proven out of range: MUBUF is guarded in
			// SPIR-V and S_BUFFER_LOAD is lowered to zero. An unread vertex stream has
			// no consumer at all: each of its fetches became a vertex attribute.
			// Vulkan still requires a valid SSBO array element, so bind a minimal
			// carrier with no guest-memory ownership or observable data path.
			trace.transient_attempted = true;
			trace.transient_bytes_arg = sizeof(uint32_t);
			buf = buffer->UploadTransientZeroCarrier(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
			trace.transient_buffer = buf;
		} else
		{
			if (declared_size == 0)
			{
				(void)ReportStorageRange(submit_id, stage, bind, i, r, addr, declared_size, 0);
				if (true) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: true condition ignored (continuing)\n"); }
			}

			if (read_only && !(storage_buffers.usages[i] == ShaderStorageUsage::ReadOnly ||
			                                    storage_buffers.usages[i] == ShaderStorageUsage::Constant)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: read_only && !(storage_buffers.usages[i] == ShaderStorageUsage::ReadOnly || condition ignored (continuing)\n"); }
			const bool exact_static_smem = gen5 && storage_buffers.accesses[i] == ShaderStorageAccess::Raw &&
			                               storage_buffers.exact_matches[i] && !storage_buffers.decoded_unknown[i] &&
			                               !storage_buffers.indirect_descriptor_use[i] && storage_buffers.raw_smem_use[i] &&
			                               !storage_buffers.raw_vmem_oob_guarded[i] && !storage_buffers.raw_tbuffer_use[i] &&
			                               !storage_buffers.raw_smem_dynamic_offset[i] && storage_buffers.raw_smem_required_bytes[i] != 0;
			trace.requested_size =
			    exact_static_smem ? std::min(declared_size, storage_buffers.raw_smem_required_bytes[i]) : declared_size;
			// The guest maps GPU memory in small contiguous pieces, so a buffer may
			// continue into the next registration.
			trace.allocated_prefix = GpuMemoryGetMappedRangePrefix(addr, trace.requested_size);
			const uint64_t requested_size = trace.requested_size;
			const uint64_t materialized_size = trace.allocated_prefix;

			// Executable images and other CPU mappings may sit outside the GPU heap.
			// A statically addressed scalar load can safely use a per-submit copy of
			// only the dwords proven reachable by the shader. Query the proven span,
			// not the whole V# declaration: a 208-byte load must not require a
			// 600 MiB mapping to exist.
			alignas(16) uint8_t smem_span[0x1000];
			bool                copied_smem_span = false;
			if (materialized_size == 0 && exact_static_smem && read_only && requested_size > 0 && requested_size <= 0x1000u)
			{
				trace.smem_copy_attempted = true;
				copied_smem_span = Core::VirtualMemory::CopyFromGuest(smem_span, addr, requested_size);
				if (!copied_smem_span)
				{
					Kernel::Memory::KernelMappedRange mapped {};
					Core::VirtualMemory::Mode         mode     = Core::VirtualMemory::Mode::NoAccess;
					Kernel::Memory::KernelGpuMappingAccessMode gpu_mode = Kernel::Memory::KernelGpuMappingAccessMode::NoAccess;
					if (Kernel::Memory::KernelQueryMappedRange(addr, requested_size, &mapped) &&
					    Kernel::Memory::KernelDecodeMprotectProt(mapped.protection, &mode, &gpu_mode) &&
					    (static_cast<uint32_t>(mode) & static_cast<uint32_t>(Core::VirtualMemory::Mode::Read)) != 0u)
					{
						std::memcpy(smem_span, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)),
						            static_cast<size_t>(requested_size));
						copied_smem_span = true;
					}
				}
				trace.smem_copy_succeeded = copied_smem_span;
			}
			if (copied_smem_span)
			{
				trace.path = "copied_static_smem";
				trace.transient_attempted = true;
				trace.transient_bytes_arg = requested_size;
				buf = buffer->UploadTransientBuffer(smem_span, requested_size,
				                                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
				                                        (by_address ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u));
				reads_copy  = true;
				copy_bytes  = requested_size;
				trace.transient_buffer = buf;
			} else if (Kernel::Memory::KernelMappedRange guest_mapping {};
			           materialized_size == 0 && !Kernel::Memory::KernelQueryMappedRange(addr, 1, &guest_mapping))
			{
				trace.path = "unmapped_base_carrier";
				// The console cannot read through a descriptor whose base no guest
				// mapping contains either, so a title that runs there never
				// dereferences it in this draw (a slot holding other data behind a
				// disabled path). Bind the empty carrier, so any read stays in bounds.
				KYTY_LOG_LIMIT(Log::Level::Warn, 16,
				               "WARNING: storage descriptor base is not mapped, binding an empty buffer: shader=%016" PRIx64
				               " index=%d addr=0x%016" PRIx64 " words=%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32 "\n",
				               shader_checksum, i, addr, r.fields[0], r.fields[1], r.fields[2], r.fields[3]);
				static constexpr uint32_t kUnmappedDescriptorCarrier = 0;
				trace.transient_attempted = true;
				trace.transient_bytes_arg = sizeof(kUnmappedDescriptorCarrier);
				buf = buffer->UploadTransientBuffer(&kUnmappedDescriptorCarrier, sizeof(kUnmappedDescriptorCarrier),
				                                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
				trace.transient_buffer = buf;
			} else if (materialized_size == 0)
			{
				trace.path = "unmaterialized_range";
				const auto eud = ReportStorageRange(submit_id, stage, bind, i, r, addr, declared_size, materialized_size);
				uint32_t   eud_near[8] = {};
				const bool eud_near_readable =
				eud.pointer_valid && eud.eud_descriptor_address >= eud.eud_table_base + 4u * sizeof(uint32_t) &&
				    Core::VirtualMemory::CopyFromGuest(eud_near, eud.eud_descriptor_address - 4u * sizeof(uint32_t),
				                                       sizeof(eud_near));
				if (materialized_size == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: materialized_size == 0 condition ignored (continuing)\n"); }
				EXIT("storage buffer range is not materialized: shader=%016" PRIx64 " stage=0x%x index=%d addr=0x%016" PRIx64 " size=0x%016" PRIx64
				     " access=%u source=%u reason=%u code=%d exact=%d indirect=%d raw_vmem_oob=%d raw_smem=%d"
				     " raw_tbuffer=%d sgpr=%d slot=%d usage=%u stride=%u words=%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32
				     ":%08" PRIx32 " eud_pv=%d eud_rd=%d eud_ch=%d eud_cf=%08" PRIx32 " eud_lf=%08" PRIx32
				     " eud_tb=%012" PRIx64 " eud_da=%012" PRIx64 " eud_lb=%012" PRIx64 " eud_ld=%" PRIu64
				     " eud_lm=%" PRIu64 " eud_us=%d eud_es=%u eud_eb=%d eud_oc=%u eud_ot=%u eud_os=%" PRIu64
				     " eud_oi=%d eud_ow=%d eud_od=%d eud_nr=%d eud_near=%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32
				     ":%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32 ":%08" PRIx32 "\n",
				     shader_checksum, static_cast<unsigned>(stage), i, addr, requested_size,
				     static_cast<uint32_t>(storage_buffers.accesses[i]),
				     static_cast<uint32_t>(storage_buffers.sources[i]), static_cast<uint32_t>(storage_buffers.unknown_reasons[i]),
				     storage_buffers.code_available[i] ? 1 : 0, storage_buffers.exact_matches[i] ? 1 : 0,
				     storage_buffers.indirect_descriptor_use[i] ? 1 : 0, storage_buffers.raw_vmem_oob_guarded[i] ? 1 : 0,
				     storage_buffers.raw_smem_use[i] ? 1 : 0, storage_buffers.raw_tbuffer_use[i] ? 1 : 0,
				     storage_buffers.start_register[i], storage_buffers.slots[i], static_cast<uint32_t>(storage_buffers.usages[i]),
				     stride, r.fields[0], r.fields[1], r.fields[2], r.fields[3], eud.pointer_valid ? 1 : 0,
				     eud.readable ? 1 : 0, eud.changed ? 1 : 0, eud.captured_fingerprint, eud.live_fingerprint,
				     eud.eud_table_base, eud.eud_descriptor_address, eud.live_base, eud.live_declared_size,
				     eud.live_materialized_size, eud.eud_user_sgpr_num,
				     static_cast<unsigned>(eud.eud_size_dw), eud.eud_offset_base, eud.eud_object_count,
				     eud.eud_object_type, eud.eud_object_submit_id, eud.eud_object_in_use ? 1 : 0,
				     eud.eud_object_write_back ? 1 : 0, eud.eud_dependencies_complete ? 1 : 0,
				     eud_near_readable ? 1 : 0, eud_near[0], eud_near[1], eud_near[2], eud_near[3], eud_near[4],
				     eud_near[5], eud_near[6], eud_near[7]);
			} else if (by_address && materialized_size == requested_size &&
			           StorageGuestPagesAddress(addr, materialized_size, &device_address))
			{
				trace.path   = "device_address_in_place";
				backed_bytes = materialized_size;
				buf          = buffer->UploadTransientZeroCarrier(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
			} else if (!by_address && read_only && materialized_size == requested_size &&
			           (snapshot_slots & (uint64_t {1} << static_cast<uint32_t>(i))) == 0u &&
			           StorageGuestPagesView(addr, materialized_size, storage_buffers.start_register[i] >= 0, &buf))
			{
				trace.path = "guest_pages_in_place";
			} else
			{
				if (materialized_size != requested_size)
				{
					(void)ReportStorageRange(submit_id, stage, bind, i, r, addr, declared_size, materialized_size);
				}
				if (materialized_size == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: materialized_size == 0 condition ignored (continuing)\n"); }

				trace.path = "persistent_range";
				reads_copy = true;
				copy_bytes = materialized_size;
				trace.transient_attempted = true;
				trace.transient_bytes_arg = materialized_size;
				const VkBufferUsageFlags usage =
				    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | (by_address ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u);
				trace.transient_buffer = TryUploadTransientReadOnlyBuffer(buffer, addr, materialized_size, read_only, usage);
				buf = trace.transient_buffer;
				if (buf == nullptr)
				{
					std::vector<GpuMemoryStorageSeedSource> pending_sources;
					SubmissionId                            reader;
					if (buffer->GetSubmissionId(&reader))
					{
						GpuMemoryCollectStorageForGuestSeed(addr, materialized_size, reader, &pending_sources);
					}
					bool overlaps_writable = false;
					for (const auto& src: pending_sources)
					{
						if (src.buffer != nullptr && src.buffer->guest_in_place)
						{
							overlaps_writable = true;
							break;
						}
					}
					if (!overlaps_writable && addr != 0u && materialized_size != 0u)
					{
						for (int j = 0; j < storage_buffers.buffers_num; j++)
						{
							if (j == i || !slot_writable[j])
							{
								continue;
							}
							if (addr < slot_addr[j] + slot_size[j] && slot_addr[j] < addr + materialized_size)
							{
								overlaps_writable = true;
								break;
							}
						}
					}
					const bool             allow_sub_offset = !by_address && storage_buffers.start_register[i] >= 0;
					StorageBufferGpuObject buf_info(stride, num_records, read_only, allow_sub_offset,
					                                allow_sub_offset && overlaps_writable);
					trace.gpu_create_attempted = true;
					trace.gpu_create_size_arg  = materialized_size;
					trace.gpu_created_buffer   = static_cast<StorageVulkanBuffer*>(
					    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, addr, materialized_size,
					                         buf_info));
					buf = trace.gpu_created_buffer;
					CopyPendingStorageIntoStorageBuffer(buffer, buf, addr, pending_sources);
				}
			}
		}

		// Descriptor writes require a real VkBuffer. Only proven empty/OOB
		// descriptors receive a zero carrier; all materialization failures stay strict.
		if (buf == nullptr || buf->buffer == nullptr)
		{
			ExitStorageBufferMaterializationFailure(submit_id, shader_checksum, stage, i, r,
				                                       static_cast<uint32_t>(storage_buffers.usages[i]), addr, declared_size,
				                                       trace, buf);
		}

		if (by_address)
		{
			if (reads_copy)
			{
				// The copy or object the slot path would bind, read at its own address.
				EXIT_IF((buf->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) == 0u);
				VkBufferDeviceAddressInfo info {};
				info.sType     = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
				info.buffer    = buf->buffer;
				device_address = vkGetBufferDeviceAddress(g_render_ctx->GetGraphicCtx()->device, &info) + buf->guest_offset;
				backed_bytes   = std::min<uint64_t>(copy_bytes, buf->descriptor_range);
				buf            = buffer->UploadTransientZeroCarrier(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
			}
			WriteStorageAddressRow(device_address, backed_bytes, &r);
		}

		buffers[i] = buf;

		if (!by_address && storage_buffers.start_register[i] >= 0)
		{
			const uint32_t sub = buf->descriptor_sub_offset;
			if (gen5)
			{
				r.UpdateAddress48(i);
				if (sub != 0u)
				{
					EXIT_IF(sub > 0x0000ffffu);
					r.fields[1] = (r.fields[1] & 0xffff0000u) | (sub & 0x0000ffffu);
				}
			} else
			{
				r.UpdateAddress44(i);
				if (sub != 0u)
				{
					EXIT_IF(sub > 0x00000fffu);
					r.fields[1] = (r.fields[1] & 0xfffff000u) | (sub & 0x00000fffu);
				}
			}
		}

		(*sgprs)[0] = r.fields[0];
		(*sgprs)[1] = r.fields[1];
		(*sgprs)[2] = r.fields[2];
		(*sgprs)[3] = r.fields[3];

		(*sgprs) += 4;
	}
}

static bool ShouldUseGen5Srgb(const ShaderSamplerResources& samplers, const ShaderTextureDescriptor& texture, uint16_t fmt)
{
	bool resolved = false;
	bool use_srgb = VulkanGen5SampleUsesSrgb(fmt, false, false);
	for (int index = 0; index < samplers.samplers_num && index < 16; ++index)
	{
		if ((texture.sampler_indices_mask & static_cast<uint16_t>(1u << index)) == 0u)
		{
			continue;
		}
		const auto& sampler  = samplers.samplers[index];
		const bool  candidate = VulkanGen5SampleUsesSrgb(fmt, sampler.ForceDegamma(), sampler.SkipDegamma());
		if (resolved && candidate != use_srgb)
		{
			EXIT("sampled image uses conflicting sampler gamma interpretations: format=%u sampler_mask=0x%04x\n",
			     static_cast<unsigned>(fmt), static_cast<unsigned>(texture.sampler_indices_mask));
		}
		use_srgb = candidate;
		resolved = true;
	}
	return use_srgb;
}

static ShaderSampledImageViewKind ResolveBoundSampledImageView(const VulkanImage* image, bool depth, bool arrayed,
	                                                            bool three_dimensional)
{
	if (image == nullptr)
	{
		return ShaderSampledImageViewKind::Missing;
	}
	if (!depth)
	{
		return three_dimensional ? ShaderSampledImageViewKind::Color3D
		                         : (arrayed ? ShaderSampledImageViewKind::Color2DArray : ShaderSampledImageViewKind::Color2D);
	}
	const int depth_view = arrayed ? VulkanImage::VIEW_DEPTH_TEXTURE_ARRAY : VulkanImage::VIEW_DEPTH_TEXTURE;
	if (image->image_view[depth_view] == VK_NULL_HANDLE)
	{
		return ShaderSampledImageViewKind::Missing;
	}
	return arrayed ? ShaderSampledImageViewKind::Depth2DArray : ShaderSampledImageViewKind::Depth2D;
}

// A storage view of a single-sample depth plane: one layer at level 0 whose format holds the depth texel bits
// unchanged (R32F over 32-bit float depth, R16 UNORM over 16-bit depth), at the plane's guest extent or at a
// T# MIN_LOD clamps the sampled LOD in image levels (u4.8), the encoding a view
// minLod carries to the same descriptor field; streaming raises it above mips
// that are not resident yet. Zero when the clamp cannot exceed the view's base.
static uint32_t SampledViewMinLod(uint32_t min_lod, const VulkanImageViewDescriptor& view, uint32_t image_levels)
{
	const uint32_t level_count =
	    view.level_count == VK_REMAINING_MIP_LEVELS ? image_levels - view.base_mip_level : view.level_count;
	if (min_lod <= view.base_mip_level * 256u || level_count == 0u)
	{
		return 0u;
	}
	// The view minLod may not exceed its last accessible level.
	return std::min(min_lod, (view.base_mip_level + level_count - 1u) * 256u);
}

// A view of the bound image clamped to the T# MIN_LOD; `view` when no clamp applies.
static int BindSampledMinLodView(VulkanImage* image, int view, VulkanImageViewDescriptor descriptor, uint32_t min_lod)
{
	descriptor.min_lod = SampledViewMinLod(min_lod, descriptor, image->mip_levels);
	if (descriptor.min_lod == 0u)
	{
		return view;
	}
	const int clamped = VulkanGetOrCreateCachedImageView(g_render_ctx->GetGraphicCtx()->device, image, descriptor);
	if (clamped < 0)
	{
		EXIT("failed to create MIN_LOD sampled view: min_lod=0x%03x mips=%u cached_views=%zu\n", min_lod,
		     image->mip_levels, image->cached_view_descriptors.size());
	}
	return clamped;
}

// smaller extent with the plane's width as pitch. Same pitch, texel size and swizzle give every texel of the
// smaller view the address it has in the plane (captured: a 240x135 R16 view, pitch 256, over a 256x256 D16
// target of the same size).
static bool DepthPlaneStorageViewMatches(const VulkanImage* depth, uint32_t fmt, uint32_t width, uint32_t height, uint32_t pitch,
                                         uint32_t levels, uint32_t base_level, uint32_t layers, uint32_t base_array,
                                         bool three_dimensional)
{
	const VkFormat plane_format = DepthStencilBufferStoragePlaneFormat(depth->format);
	const auto     plane_extent = depth->GetGuestExtent();
	const bool     plane_origin = pitch == plane_extent.width && width <= plane_extent.width && height <= plane_extent.height;
	if (plane_format == VK_FORMAT_UNDEFINED || depth->samples != VK_SAMPLE_COUNT_1_BIT || depth->IsResolutionScaled() ||
	    !(depth->MatchesGuestExtent(width, height) || plane_origin))
	{
		return false;
	}
	return !three_dimensional && levels == 1u && base_level == 0u && layers == 1u && base_array == 0u &&
	       VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0u, 0u, static_cast<uint16_t>(fmt)) == plane_format;
}

// Counts storage-image write stamps. A bind that found no newer storage prefix for an array
// gets the same answer while this has not moved.
static std::atomic<uint64_t> g_storage_write_generation {0};

// A dispatch can write the leading layers of a sampled array through a
// storage image with fewer layers. Storage images are not written back, so the
// guest upload of the array holds stale bytes for those layers; copy them from
// the newest such image written after the upload. Each guest slice holds its
void MarkStorageTextureWritten(VulkanImage* image)
{
	image->storage_write_stamp = VulkanImageNextStamp();
	g_storage_write_generation.fetch_add(1, std::memory_order_relaxed);
}

// whole mip chain, so the prefix layers carry every level.
static bool CopyNewerStoragePrefixLayers(CommandBuffer* buffer, VulkanImage* tex, uint64_t addr, uint32_t fmt, uint32_t width,
                                         uint32_t height, uint32_t pitch, uint32_t levels, uint32_t tile, uint32_t layers)
{
	Gen5TextureArrayLayout layout {};
	if (tex == nullptr || layers < 2u || tex->array_layers != layers || tex->mip_levels < levels ||
	    !Gen5GetTextureArrayLayout(fmt, width, height, pitch, levels, tile, layers, &layout) || layout.tiled_slice.size == 0u)
	{
		return false;
	}
	StorageTextureVulkanImage* source = nullptr;
	for (auto* candidate: FindOverlappingStorageTextures(buffer, addr, layout.tiled_size))
	{
		if (candidate->guest_vaddr != addr || candidate->format != tex->format || !candidate->MatchesGuestExtent(width, height) ||
		    candidate->mip_levels < levels || candidate->guest_size == 0u || candidate->guest_size >= layout.tiled_size ||
		    candidate->guest_size % layout.tiled_slice.size != 0u || candidate->storage_write_stamp <= tex->content_stamp)
		{
			continue;
		}
		if (source == nullptr || candidate->storage_write_stamp > source->storage_write_stamp)
		{
			source = candidate;
		}
	}
	if (source == nullptr)
	{
		return false;
	}
	const auto prefix_layers = static_cast<uint32_t>(source->guest_size / layout.tiled_slice.size);
	if (prefix_layers > source->array_layers)
	{
		return false;
	}
	Vector<ImageImageCopy> regions(levels);
	for (uint32_t level = 0; level < levels; ++level)
	{
		auto& region       = regions[level];
		region             = {};
		region.src_image   = source;
		region.src_level   = level;
		region.dst_level   = level;
		region.width       = std::max(width >> level, 1u);
		region.height      = std::max(height >> level, 1u);
		region.layer_count = prefix_layers;
	}
	UtilImageToImage(buffer, regions, tex, static_cast<uint64_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
	tex->content_stamp = VulkanImageNextStamp();
	return true;
}

// A dispatch writes the render target that covers the exact range of a storage
// image, while a sample in another format of the same texels reads the mutable
// storage image. Neither is written back, so copy the render target's newer
// content into the storage image first. `targets` cover the storage image's
// exact range. Colour draws stamp no image, so only storage writes and the
// render target's own content establish that it is newer.
static bool CopyNewerRenderTargetIntoStorage(CommandBuffer* buffer, const Vector<RenderTextureVulkanImage*>& targets,
                                             StorageTextureVulkanImage* storage)
{
	const auto   written = [](const VulkanImage* image) { return std::max(image->storage_write_stamp, image->content_stamp); };
	const auto   extent  = storage->GetGuestExtent();
	VulkanImage* source  = nullptr;
	for (auto* target: targets)
	{
		if (target->format != storage->format || target->samples != VK_SAMPLE_COUNT_1_BIT || target->IsResolutionScaled() ||
		    !target->MatchesGuestExtent(extent.width, extent.height) || target->mip_levels < storage->mip_levels ||
		    target->array_layers < storage->array_layers || written(target) <= written(storage))
		{
			continue;
		}
		if (source == nullptr || written(target) > written(source))
		{
			source = target;
		}
	}
	if (source == nullptr)
	{
		return false;
	}
	Vector<ImageImageCopy> regions(storage->mip_levels);
	for (uint32_t level = 0; level < storage->mip_levels; ++level)
	{
		auto& region       = regions[level];
		region             = {};
		region.src_image   = source;
		region.src_level   = level;
		region.dst_level   = level;
		region.width       = std::max(extent.width >> level, 1u);
		region.height      = std::max(extent.height >> level, 1u);
		region.layer_count = storage->array_layers;
	}
	UtilImageToImage(buffer, regions, storage, static_cast<uint64_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
	storage->content_stamp = VulkanImageNextStamp();
	return true;
}

// Sampled descriptors whose GPU-owned lookups (stencil plane, depth, render
// and storage targets) found nothing to bind. That outcome changes only when an
// object enters or leaves GPU memory, so while the object-graph generation is
// unchanged the next bind of the same descriptor goes straight to the guest
// texture. Each command-processor thread keeps its own table.
class SampledLookupMissMemo
{
public:
	struct Key
	{
		uint32_t words[8]     = {};
		uint32_t size         = 0;
		uint32_t view_swizzle = 0;
		uint32_t flags        = 0;

		bool operator==(const Key& other) const
		{
			return std::memcmp(words, other.words, sizeof(words)) == 0 && size == other.size && view_swizzle == other.view_swizzle &&
			       flags == other.flags;
		}
	};

	[[nodiscard]] bool Contains(const Key& key, uint64_t generation) const
	{
		const auto& entry = m_entries[Slot(key)];
		return entry.generation == generation && entry.key == key;
	}

	void Store(const Key& key, uint64_t generation) { m_entries[Slot(key)] = {key, generation}; }

private:
	static constexpr size_t Capacity = 4096;

	struct Entry
	{
		Key      key;
		uint64_t generation = 0;
	};

	[[nodiscard]] static size_t Slot(const Key& key)
	{
		uint64_t hash = 1469598103934665603ull;
		for (uint32_t word: key.words)
		{
			hash = (hash ^ word) * 1099511628211ull;
		}
		hash = (hash ^ key.size) * 1099511628211ull;
		hash = (hash ^ key.view_swizzle) * 1099511628211ull;
		hash = (hash ^ key.flags) * 1099511628211ull;
		return static_cast<size_t>(hash ^ (hash >> 32u)) & (Capacity - 1u);
	}

	std::array<Entry, Capacity> m_entries {};
};

// Unmapped PRT pages are not host-readable; walk contiguous Physical or Flexible mappings.
static bool RangeIsMappedReadable(uint64_t vaddr, uint64_t size, uint32_t* out_kind = nullptr)
{
	if (vaddr == 0u || size == 0u || vaddr > UINT64_MAX - (size - 1u))
	{
		if (out_kind != nullptr) { *out_kind = 98u; }
		return false;
	}
	uint64_t       cur = vaddr;
	const uint64_t end = vaddr + size;
	while (cur < end)
	{
		Kernel::Memory::KernelMappedRange mapped {};
		if (!Kernel::Memory::KernelQueryMappedRange(cur, 1u, &mapped) ||
		    (mapped.kind != Kernel::Memory::KernelMappedRangeKind::Physical &&
		     mapped.kind != Kernel::Memory::KernelMappedRangeKind::Flexible))
		{
			if (out_kind != nullptr) { *out_kind = 99u; }
			return false;
		}
		const uint64_t seg_end = mapped.base + mapped.size;
		if (seg_end <= cur)
		{
			if (out_kind != nullptr) { *out_kind = 97u; }
			return false;
		}
		if (out_kind != nullptr) { *out_kind = static_cast<uint32_t>(mapped.kind); }
		cur = seg_end < end ? seg_end : end;
	}
	return true;
}

// On RDNA2, a sampled depth surface with COMPRESSION_EN whose HTILE is uniformly
// cleared (0x00000000 -> 0.0, 0xfffffff0 -> 1.0) returns that clear value for every
// texel without reading the unexpanded depth buffer.
static bool InspectGuestDepthHtileClear(uint64_t htile_addr, uint32_t fmt, uint32_t width, uint32_t height,
                                        float* out_clear_depth, DepthMetaPatternSnapshot* out_pattern = nullptr,
                                        uint32_t* out_hmap = nullptr)
{
	const uint32_t bytes    = State::Gen5DepthSampleBytesPerElement(fmt);
	TileSizeAlign  htile    = {};
	TileSizeAlign  depth    = {};
	TileSizeAlign  stencil  = {};
	const uint32_t z_format = fmt == 22u ? 3u : 1u;
	if (htile_addr == 0u || bytes == 0u || out_clear_depth == nullptr ||
	    !TileGetDepthSize(width, height, 0, z_format, 0, true, true, true, &stencil, &htile, &depth) || htile.size == 0u ||
	    !RangeIsMappedReadable(htile_addr, htile.size, out_hmap))
	{
		return false;
	}
	DepthMetaPatternSnapshot pattern {};
	if (!DepthMetaInspectPattern(reinterpret_cast<const void*>(htile_addr), htile.size, &pattern))
	{
		return false;
	}
	if (out_pattern != nullptr)
	{
		*out_pattern = pattern;
	}
	if (pattern.kind == DepthMetaPatternKind::UniformZero)
	{
		*out_clear_depth = 0.0f;
		return true;
	}
	if (pattern.kind == DepthMetaPatternKind::RecognizedClear)
	{
		*out_clear_depth = 1.0f;
		return true;
	}
	return false;
}

static void ClearSampledDepthImage(CommandBuffer* buffer, VulkanImage* image, float clear_depth)
{
	if (buffer == nullptr || image == nullptr || image->image == nullptr)
	{
		return;
	}
	auto                          vk_buffer = buffer->RecordOutsideRenderPass();
	const VkImageSubresourceRange range {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, image->mip_levels, 0u, image->array_layers};
	VkImageMemoryBarrier          to_dst {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	to_dst.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	to_dst.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
	to_dst.oldLayout           = static_cast<VkImageLayout>(image->layout);
	to_dst.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_dst.image               = image->image;
	to_dst.subresourceRange    = range;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
	                     &to_dst);

	const VkClearDepthStencilValue clear {clear_depth, 0u};
	vkCmdClearDepthStencilImage(vk_buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1u, &range);

	VkImageMemoryBarrier to_read {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	to_read.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
	to_read.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT;
	to_read.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	to_read.newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	to_read.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_read.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_read.image               = image->image;
	to_read.subresourceRange    = range;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
	                     &to_read);

	image->layout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	image->content_stamp = VulkanImageNextStamp();
}

// What PrepareTextures did besides filling its outputs: the images it read, in order, and whether it
// recorded commands, stamped an image or compared image stamps on the way (any of which makes the
// result depend on more than its inputs and the registry state).
struct TextureStageEffects
{
	VulkanImage* reads[ShaderTextureResources::RES_MAX] {};
	int          reads_num = 0;
	bool         side_work = false;
	bool         checks_storage_prefix = false;

	// A depth slice array is assembled from the depth images over its layers. Repeating the
	// call records nothing while its last read still holds, so a reuse repeats it instead of
	// counting it as side work.
	struct DepthSliceArrayRead
	{
		DepthStencilVulkanImage* first             = nullptr;
		uint64_t                 addr              = 0;
		uint64_t                 slice_size        = 0;
		uint32_t                 width             = 0;
		uint32_t                 height            = 0;
		uint32_t                 layers            = 0;
		uint32_t                 fmt               = 0;
		uint32_t                 pitch             = 0;
		bool                     plain_guest_depth = false;
		VulkanImage*             array             = nullptr;
	};
	static constexpr int SLICE_ARRAYS_MAX = 4;
	DepthSliceArrayRead  slice_arrays[SLICE_ARRAYS_MAX] {};
	int                  slice_arrays_num = 0;

	void RecordSliceArray(const DepthSliceArrayRead& read)
	{
		if (slice_arrays_num == SLICE_ARRAYS_MAX)
		{
			side_work = true;
			return;
		}
		slice_arrays[slice_arrays_num++] = read;
	}

	// Merging the CPU writes into a storage image records nothing while its guest bytes are
	// unchanged since the last merge, so a reuse repeats the merge.
	static constexpr int     CPU_WRITE_MERGES_MAX = 4;
	StorageTextureVulkanImage* cpu_write_merges[CPU_WRITE_MERGES_MAX] {};
	int                        cpu_write_merges_num = 0;

	void RecordCpuWriteMerge(StorageTextureVulkanImage* image)
	{
		if (cpu_write_merges_num == CPU_WRITE_MERGES_MAX)
		{
			side_work = true;
			return;
		}
		cpu_write_merges[cpu_write_merges_num++] = image;
	}

	void RecordRead(VulkanImage* image)
	{
		if (reads_num < ShaderTextureResources::RES_MAX)
		{
			reads[reads_num] = image;
		}
		// An overflow leaves reads_num past the bound, which makes the call ineligible for reuse.
		reads_num++;
	}
};

static void PrepareTextures(uint64_t submit_id, CommandBuffer* buffer, const ShaderTextureResources& textures,
                            const ShaderSamplerResources& samplers, VulkanImage** images_sampled, VulkanImage** images_storage,
                            int* images_sampled_view, VulkanImage** images_sampled_depth, int* images_sampled_depth_view,
                            VulkanImage** images_sampled_array, int* images_sampled_array_view,
                            VulkanImage** images_sampled_3d, int* images_sampled_3d_view, VulkanImage** images_sampled_uint,
                            int* images_sampled_uint_view, VulkanImage** images_sampled_array_uint,
                            int* images_sampled_array_uint_view, VulkanImage** images_sampled_3d_uint,
                            int* images_sampled_3d_uint_view, int* images_storage_view, uint64_t storage_seed_skip_mask,
                            uint32_t** sgprs, DrawMaterialTraceSession* material_trace, const VulkanImage* stencil_attached_depth,
                            bool scaled_sampling_refused, const RenderColorInfo* pass_color, bool compute_stage,
                            TextureStageEffects* effects)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(effects == nullptr);

	EXIT_IF(images_sampled == nullptr);
	EXIT_IF(images_sampled_depth == nullptr);
	EXIT_IF(images_sampled_depth_view == nullptr);
	EXIT_IF(images_sampled_array == nullptr);
	EXIT_IF(images_sampled_3d == nullptr);
	EXIT_IF(images_sampled_uint == nullptr);
	EXIT_IF(images_sampled_array_uint == nullptr);
	EXIT_IF(images_sampled_3d_uint == nullptr);
	EXIT_IF(images_storage == nullptr);
	EXIT_IF(images_sampled_view == nullptr);
	EXIT_IF(images_sampled_array_view == nullptr);
	EXIT_IF(images_sampled_3d_view == nullptr);
	EXIT_IF(images_sampled_uint_view == nullptr);
	EXIT_IF(images_sampled_array_uint_view == nullptr);
	EXIT_IF(images_sampled_3d_uint_view == nullptr);
	EXIT_IF(images_storage_view == nullptr);
	EXIT_IF(sgprs == nullptr);
	EXIT_IF(*sgprs == nullptr);

	int          index_sampled                  = 0;
	int          index_sampled_depth            = 0;
	int          index_sampled_array            = 0;
	int          index_sampled_3d               = 0;
	int          index_sampled_uint             = 0;
	int          index_sampled_array_uint       = 0;
	int          index_sampled_3d_uint          = 0;
	int          index_storage                  = 0;
	VulkanImage* sampled_2d_padding_image       = nullptr;
	VulkanImage* sampled_2d_depth_padding_image = nullptr;
	VulkanImage* sampled_2d_array_padding_image = nullptr;
	VulkanImage* sampled_3d_padding_image       = nullptr;
	int          sampled_2d_padding_view        = VulkanImage::VIEW_DEFAULT;
	int          sampled_2d_depth_padding_view  = VulkanImage::VIEW_DEPTH_TEXTURE;
	int          sampled_2d_array_padding_view  = VulkanImage::VIEW_ARRAY;
	int          sampled_3d_padding_view        = VulkanImage::VIEW_3D;
	VulkanImage* sampled_2d_uint_padding_image       = nullptr;
	VulkanImage* sampled_2d_array_uint_padding_image = nullptr;
	VulkanImage* sampled_3d_uint_padding_image       = nullptr;
	int          sampled_2d_uint_padding_view        = VulkanImage::VIEW_DEFAULT;
	int          sampled_2d_array_uint_padding_view  = VulkanImage::VIEW_ARRAY;
	int          sampled_3d_uint_padding_view        = VulkanImage::VIEW_3D;

	bool gen5 = Config::IsNextGen();
	thread_local const auto lookup_memo = std::make_unique<SampledLookupMissMemo>();
	const int sampled_total = textures.textures2d_sampled_num + textures.textures2d_array_sampled_num + textures.textures3d_sampled_num;
	const int sampled_uint_total = textures.textures2d_sampled_uint_num + textures.textures2d_array_sampled_uint_num +
	                               textures.textures3d_sampled_uint_num;
	const bool split_numeric_types = gen5 && sampled_uint_total > 0 && sampled_uint_total < sampled_total;

	for (int i = 0; i < textures.textures_num; i++)
	{
		auto       r                 = textures.desc[i].texture;
		const auto sampled_shape = ShaderResolvedSampledTextureShape(textures.desc[i]);
		const bool arrayed_2d = gen5 && sampled_shape == ShaderGen5SampledTextureShape::TwoDimensionalArray;
		const bool three_dimensional = gen5 && sampled_shape == ShaderGen5SampledTextureShape::ThreeDimensional;
		const uint8_t host_resource_type = gen5 ? ShaderGen5HostSampledTextureType(r.Type(), sampled_shape) : r.Type();

		if (gen5)
		{
			const auto tile_mode = static_cast<uint32_t>(r.TileMode());
			if (tile_mode != 0u && tile_mode != 1u && tile_mode != 5u && tile_mode != 9u && tile_mode != 24u && tile_mode != 27u)
			{
				EXIT("unsupported Gen5 sampled texture tile mode: tile=%u format=%u width=%u height=%u base=0x%012" PRIx64
				     " type=%u\n",
				     tile_mode, static_cast<uint32_t>(r.Format()), r.Width5() + 1u, r.Height5() + 1u, r.Base40(),
				     static_cast<uint32_t>(r.Type()));
			}
			const auto image_usage = textures.desc[i].textures2d_without_sampler ? GuestImageUsage::Storage : GuestImageUsage::Sampled;
			if (!VulkanSupportsGen5ImageFormat(image_usage, r.Format()))
			{
				EXIT("unsupported Gen5 %s texture format: format=%u tile=%u width=%u height=%u base=0x%012" PRIx64
				     " type=%u\n",
				     image_usage == GuestImageUsage::Storage ? "storage" : "sampled",
				     static_cast<uint32_t>(r.Format()), tile_mode, r.Width5() + 1u, r.Height5() + 1u, r.Base40(),
				     static_cast<uint32_t>(r.Type()));
			}
			if (r.PerfMod5() != 7 && r.PerfMod5() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.PerfMod5() != 7 && r.PerfMod5() != 0 condition ignored (continuing)\n"); }
			if (r.BCSwizzle() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.BCSwizzle() != 0 condition ignored (continuing)\n"); }
			// BaseArray5 and ArrayPitch are layer-addressing fields. Their bit
			// positions are not array state for Color3D descriptors.
			if (!three_dimensional && !arrayed_2d && r.BaseArray5() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !three_dimensional && !arrayed_2d && r.BaseArray5() != 0 condition ignored (continuing)\n"); }
			if (!three_dimensional && !arrayed_2d && r.ArrayPitch() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !three_dimensional && !arrayed_2d && r.ArrayPitch() != 0 condition ignored (continuing)\n"); }
			// MAX_MIP describes the backing allocation; BASE_LEVEL/LAST_LEVEL are
			// only the view range. The upload below creates the full allocation so
			// the physical offsets of its mip chain (including its tail) remain
			// correct for every view.
			if (r.MaxMip() != 0 && (r.BaseLevel() > r.LastLevel() || r.LastLevel() > r.MaxMip())) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MaxMip() != 0 && (r.BaseLevel() > r.LastLevel() || r.LastLevel() > r.MaxMip()) condition ignored (continuing)\n"); }
			if (r.MinLodWarn5() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MinLodWarn5() != 0 condition ignored (continuing)\n"); }
			if (r.MipStatsCntId() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MipStatsCntId() != 0 condition ignored (continuing)\n"); }
			if (r.MipStatsCntEn() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MipStatsCntEn() != false condition ignored (continuing)\n"); }
			if (r.CornerSample() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.CornerSample() != false condition ignored (continuing)\n"); }
			if (r.PrtDefColor() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.PrtDefColor() != false condition ignored (continuing)\n"); }
			if (r.MsaaDepth() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MsaaDepth() != false condition ignored (continuing)\n"); }
			if (r.MaxUncompBlkSize() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MaxUncompBlkSize() != 0 condition ignored (continuing)\n"); }
			if (r.MaxCompBlkSize() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MaxCompBlkSize() != 0 condition ignored (continuing)\n"); }
			if (r.MetaPipeAligned() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MetaPipeAligned() != false condition ignored (continuing)\n"); }
			if (r.WriteCompress() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.WriteCompress() != false condition ignored (continuing)\n"); }
			if (r.MetaCompress() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MetaCompress() != false condition ignored (continuing)\n"); }
			if (r.DccAlphaPos() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.DccAlphaPos() != false condition ignored (continuing)\n"); }
			if (r.DccColorTransf() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.DccColorTransf() != false condition ignored (continuing)\n"); }
			if (static const bool metadata_log = std::getenv("KYTY_SAMPLE_BIND_METADATA_LOG") != nullptr; metadata_log)
			{
				static std::atomic_uint metadata_log_count {0};
				const unsigned ordinal = metadata_log_count.fetch_add(1, std::memory_order_relaxed);
				if (ordinal < 32u)
				{
					KYTY_LOG_DEBUG(
					             "KYTY_SAMPLE_BIND_METADATA format=%u tile=%u extent=%ux%u base=0x%012" PRIx64
					             " meta=0x%012" PRIx64 " pipe=%u write=%u compress=%u alpha=%u color=%u\n",
					             static_cast<unsigned>(r.Format()), static_cast<unsigned>(r.TileMode()),
					             static_cast<unsigned>(r.Width5() + 1u), static_cast<unsigned>(r.Height5() + 1u), r.Base40(),
					             r.MetaAddr(), r.MetaPipeAligned() ? 1u : 0u, r.WriteCompress() ? 1u : 0u,
					             r.MetaCompress() ? 1u : 0u, r.DccAlphaPos() ? 1u : 0u, r.DccColorTransf() ? 1u : 0u);
				}
				else if (ordinal == 32u)
				{
					KYTY_LOG_DEBUG( "KYTY_SAMPLE_BIND_METADATA further entries suppressed\n");
				}
			}
			if (ShaderGen5SampledTextureMetadataRequiresDcc(r)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ShaderGen5SampledTextureMetadataRequiresDcc(r) condition ignored (continuing)\n"); }
		} else
		{
			if (r.Dfmt() != 1 && r.Dfmt() != 10 && r.Dfmt() != 37 && r.Dfmt() != 4 && r.Dfmt() != 35 && r.Dfmt() != 3 &&
			                     r.Dfmt() != 36) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.Dfmt() != 1 && r.Dfmt() != 10 && r.Dfmt() != 37 && r.Dfmt() != 4 && r.Dfmt() ! condition ignored (continuing)\n"); }
			if (r.Nfmt() != 9 && r.Nfmt() != 0 && r.Nfmt() != 7) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.Nfmt() != 9 && r.Nfmt() != 0 && r.Nfmt() != 7 condition ignored (continuing)\n"); }
			if (r.PerfMod() != 7 && r.PerfMod() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.PerfMod() != 7 && r.PerfMod() != 0 condition ignored (continuing)\n"); }
			if (r.Interlaced() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.Interlaced() != false condition ignored (continuing)\n"); }
			if (!(r.TileMode() == 8 || r.TileMode() == 13 || r.TileMode() == 14 || r.TileMode() == 2 ||
			                       r.TileMode() == 10 || r.TileMode() == 31)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !(r.TileMode() == 8 || r.TileMode() == 13 || r.TileMode() == 14 || r.TileMode()  condition ignored (continuing)\n"); }
			if (r.BaseArray() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.BaseArray() != 0 condition ignored (continuing)\n"); }
			if (r.LastArray() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.LastArray() != 0 condition ignored (continuing)\n"); }
			if (r.MinLodWarn() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MinLodWarn() != 0 condition ignored (continuing)\n"); }
			if (r.CounterBankId() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.CounterBankId() != 0 condition ignored (continuing)\n"); }
			if (r.LodHdwCntEn() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.LodHdwCntEn() != false condition ignored (continuing)\n"); }
			if (r.MemoryType() != 0x10 && r.MemoryType() != 0x6d) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.MemoryType() != 0x10 && r.MemoryType() != 0x6d condition ignored (continuing)\n"); }
		}
		if ((gen5 ? r.Base40() : r.Base38()) == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (gen5 ? r.Base40() : r.Base38()) == 0 condition ignored (continuing)\n"); }
		if (r.Type() != 8 && r.Type() != 9 && !arrayed_2d && !three_dimensional)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sampled texture type %u is bound as 2D: format=%u tile=%u %ux%u\n",
			               static_cast<unsigned>(r.Type()), static_cast<unsigned>(gen5 ? r.Format() : r.Dfmt()),
			               static_cast<unsigned>(r.TileMode()), static_cast<unsigned>((gen5 ? r.Width5() : r.Width4()) + 1u),
			               static_cast<unsigned>((gen5 ? r.Height5() : r.Height4()) + 1u));
		}
		if (arrayed_2d && (r.ArrayPitch() != 0 || r.BaseArray5() > r.Depth())) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: arrayed_2d && (r.ArrayPitch() != 0 || r.BaseArray5() > r.Depth()) condition ignored (continuing)\n"); }
		// Gen5 2D resources encode pitch in word4[13:0]; Depth() overlaps those bits.
		if (!gen5)
		{
			if (r.Depth() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.Depth() != 0 condition ignored (continuing)\n"); }
		}

		bool read_only = (gen5 ? false : (r.MemoryType() == 0x10));

		if (read_only && !(textures.desc[i].usage == ShaderTextureUsage::ReadOnly)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: read_only && !(textures.desc[i].usage == ShaderTextureUsage::ReadOnly) condition ignored (continuing)\n"); }

		TileSizeAlign  size {};
		auto           addr       = (gen5 ? r.Base40() : r.Base38());
		bool           neo        = Config::IsNeo();
		auto           width      = (gen5 ? r.Width5() : r.Width4()) + 1;
		auto           height     = (gen5 ? r.Height5() : r.Height4()) + 1;
		// A 1D array is one texel row per slice; its layout and Vulkan image use height 1. Only the
		// linear uncompressed layout derives from width, format and slice count; tiled and
		// block-compressed 1D arrays have no evidenced layout.
		if (gen5 && r.Type() == 12u)
		{
			height = 1;
			if (r.TileMode() != 0u || ShaderGen5TextureIsBlockCompressed(r.Format()))
			{
				EXIT("unsupported Gen5 1D-array texture layout: tile=%u format=%u width=%u slices=%u base=0x%012" PRIx64 "\n",
				     static_cast<uint32_t>(r.TileMode()), static_cast<uint32_t>(r.Format()), static_cast<uint32_t>(width),
				     static_cast<uint32_t>(r.Depth()) + 1u, r.Base40());
			}
		}
		const uint32_t depth      = ((three_dimensional || arrayed_2d) ? static_cast<uint32_t>(r.Depth()) + 1u : 1u);
		const uint32_t base_array = (arrayed_2d ? static_cast<uint32_t>(r.BaseArray5()) : 0u);
		auto           tile       = r.TileMode();
		// Gen5 linear rows are 256-byte aligned (e.g. RGBA8 pitch = align(width, 64)).
		// Using width alone mis-unpacks non-pow2 logos into horizontal bands.
		// Mode 27 (kRenderTarget): element pitch aligns to the 64 KiB block width
		// for the sample BPE so size/alias matches the CB path.
		// Mode 9 (kStandard64KB) pitches to the 128-element block width for 4 BPE.
		uint32_t pitch = 0;
		if (!gen5)
		{
			pitch = r.Pitch() + 1;
		} else if (tile == 27)
		{
			const uint32_t bpp = ShaderGen5TextureBytesPerElement(r.Format());
			pitch              = TileAlign64KBPitch(width, bpp);
			if (pitch == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: pitch == 0u condition ignored (continuing)\n"); }
		} else if (tile == 9 && ShaderGen5TextureIsBlockCompressed(r.Format()))
		{
			// The shared layout aligns compressed block rows, not texel rows.
			pitch = width;
		} else if (tile == 9 || tile == 24)
		{
			pitch = TileAlign64KBPitch(width, ShaderGen5TextureBytesPerElement(r.Format()));
			if (pitch == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: pitch == 0u condition ignored (continuing)\n"); }
		} else if (!three_dimensional && (tile == 5u || tile == 1u))
		{
			// Standard4KB and Standard256B resources use a canonical tiled pitch.
			// The word4 row pitch applies to linear resources only: a 156-wide
			// BC3 Standard256B image declares pitch 192 yet stores 10 block
			// columns, and array word4 holds the last slice, not a row pitch.
			pitch = width;
		} else
		{
			// Prefer descriptor pitch (256-bit RSRC word4) over width alone.
			pitch = ShaderGen5ResolveLinearPitch(width, r.Format(), r.Type(), r.fields[4]);
		}
		auto       base_level    = (gen5 && r.MaxMip() == 0u ? 0u : r.BaseLevel());
		// Last level of the view (the T# allocation can be longer than the range it exposes).
		const uint32_t view_last_level = (gen5 && r.MaxMip() == 0u ? 0u : r.LastLevel());
		// Layers the view reads from layer 0 (an array view ends at the descriptor's last slice).
		const uint32_t view_layers = (arrayed_2d ? depth : 1u);
		auto       levels        = (gen5 ? static_cast<uint32_t>(r.MaxMip()) + 1u : r.LastLevel() + 1u);
		auto       dfmt          = (gen5 ? 0 : r.Dfmt());
		auto       nfmt          = (gen5 ? 0 : r.Nfmt());
		auto       fmt           = (gen5 ? r.Format() : 0);
		uint32_t   swizzle       = r.DstSelXYZW();
		uint32_t   view_swizzle  = swizzle;
		const bool use_srgb = gen5 && ShouldUseGen5Srgb(samplers, textures.desc[i], static_cast<uint16_t>(fmt));

		const bool check_depth_texture = (!gen5 && tile == 2u) || (gen5 && tile == 24u);

		if (gen5 && check_depth_texture)
		{
			if (fmt != 22u || (r.Type() != 9u && r.Type() != 13u) || r.Depth() != 0u || r.BaseArray5() != 0u ||
			                     r.BaseLevel() != 0u || r.LastLevel() != 0u || r.MaxMip() != 0u || r.BCSwizzle() != 0u || r.MsaaDepth()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: fmt != 22u || (r.Type() != 9u && r.Type() != 13u) || r.Depth() != 0u || r.BaseAr condition ignored (continuing)\n"); }
			if (swizzle != DstSel(4, 4, 4, 4) && swizzle != DstSel(4, 0, 0, 0) &&
			                     swizzle != DstSel(4, 0, 0, 1)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: swizzle != DstSel(4, 4, 4, 4) && swizzle != DstSel(4, 0, 0, 0) && condition ignored (continuing)\n"); }
		}

		if (gen5 && !three_dimensional && !arrayed_2d && (tile == 5u || tile == 1u) && levels > 1u)
		{
			Gen5TextureMipLayout mip_layout {};
			const auto get_layout = tile == 5u ? Gen5GetStandard4KBTextureMipLayout : Gen5GetStandard256BTextureMipLayout;
			if (!get_layout(fmt, width, height, pitch, levels, &mip_layout))
			{
				EXIT("Unsupported Gen5 tile %u mip texture layout: format=%u width=%u height=%u pitch=%u levels=%u\n", tile, fmt, width,
				     height, pitch, levels);
			}
			size = mip_layout.tiled;
		} else if (three_dimensional)
		{
			Gen5TextureVolumeLayout volume_layout {};
			if (!Gen5GetVolumeTextureLayout(fmt, width, height, depth, pitch, levels, tile, &volume_layout))
			{
				EXIT("unsupported Gen5 volume layout: format=%u %ux%ux%u pitch=%u levels=%u tile=%u type=%u base_array=%u usage=%u "
				     "shape_from_instruction=%u start_register=%d addr=0x%012" PRIx64 " descriptor=%08x %08x %08x %08x %08x %08x %08x %08x\n",
				     fmt, width, height, depth, pitch, levels, tile, static_cast<uint32_t>(r.Type()),
				     static_cast<uint32_t>(r.BaseArray5()), static_cast<uint32_t>(textures.desc[i].usage),
				     textures.desc[i].sampled_shape_from_instruction ? 1u : 0u, textures.desc[i].start_register,
				     static_cast<uint64_t>(addr), r.fields[0], r.fields[1], r.fields[2], r.fields[3], r.fields[4], r.fields[5],
				     r.fields[6], r.fields[7]);
			}
			size = volume_layout.tiled;
		} else if (arrayed_2d && !check_depth_texture)
		{
			Gen5TextureArrayLayout array_layout {};
			if (!Gen5GetTextureArrayLayout(fmt, width, height, pitch, levels, tile, depth, &array_layout))
			{
				EXIT("Unsupported Gen5 2D-array layout: format=%u width=%u height=%u pitch=%u levels=%u tile=%u layers=%u base_array=%u "
				     "type=%u array_pitch=%u usage=%u shape_from_instruction=%u descriptor=%08x %08x %08x %08x %08x %08x %08x %08x\n",
				     fmt, width, height, pitch, levels, tile, depth, base_array, static_cast<uint32_t>(r.Type()),
				     static_cast<uint32_t>(r.ArrayPitch()), static_cast<uint32_t>(textures.desc[i].usage),
				     textures.desc[i].sampled_shape_from_instruction ? 1u : 0u, r.fields[0], r.fields[1], r.fields[2], r.fields[3],
				     r.fields[4], r.fields[5], r.fields[6], r.fields[7]);
			}
			size.size  = static_cast<uint32_t>(array_layout.tiled_size);
			size.align = array_layout.tiled_slice.align;
		} else if (gen5)
		{
			TileGetTextureSize2(fmt, width, height, pitch, levels, tile, &size, nullptr, nullptr);
		} else
		{
			TileGetTextureSize(dfmt, nfmt, width, height, pitch, levels, tile, neo, &size, nullptr, nullptr);
		}

		if (gen5 && tile == 0u && levels == 1u && !three_dimensional && !arrayed_2d)
		{
			const uint32_t bytes_per_element = ShaderGen5TextureBytesPerElement(fmt);
			const uint64_t visible_row_bytes = static_cast<uint64_t>(width) * bytes_per_element;
			if (visible_row_bytes <= UINT32_MAX)
			{
				const uint64_t footprint = GuestTextureLayoutGetLinearFootprint(addr, static_cast<uint32_t>(visible_row_bytes), height);
				if (footprint != 0u && footprint <= UINT32_MAX)
				{
					size.size = static_cast<uint32_t>(footprint);
					// A registered tight single-channel linear surface is a native R8
					// image. Broadcast its red plane through the view so shaders see
					// the same value in every component, matching the hardware T#
					// result for narrow sampled resources. The AvPlayer descriptor can
					// carry any legal narrow DST_SEL; the registered layout is the
					// provenance that distinguishes this path from ordinary textures.
					if (fmt == 1u && bytes_per_element == 1u)
					{
						view_swizzle = DstSel(4, 4, 4, 4);
					}
				}
			}
		}

		if (size.size == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: size.size == 0 condition ignored (continuing)\n"); }
		if ((addr & (static_cast<uint64_t>(size.align) - 1u)) != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (addr & (static_cast<uint64_t>(size.align) - 1u)) != 0 condition ignored (continuing)\n"); }

		// Opt-in catalog (KYTY_SAMPLE_BIND_CATALOG=/abs/path): a bounded set of
		// unique sample binds for residual investigation. No guest-visible side
		// effects when unset.
		const auto catalog_sample = [gen5, fmt, tile, width, height, pitch, addr, swizzle, view_swizzle, use_srgb, &r](const char* path)
		{
			static constexpr size_t k_catalog_entry_limit = 128u;
			static const char* catalog_path = std::getenv("KYTY_SAMPLE_BIND_CATALOG");
			if (catalog_path == nullptr || catalog_path[0] == '\0' || !gen5)
			{
				return;
			}
			static std::mutex            catalog_mu;
			static std::set<std::string> catalog_seen;
			char                         line[384];
			std::snprintf(line, sizeof(line),
			              "fmt=%u tile=%u %ux%u pitch=%u swizzle=0x%03x view_swizzle=0x%03x srgb=%u word4=0x%08x type=%u depth=%u base_array=%u base_level=%u last_level=%u max_mip=%u path=%s addr=0x%012" PRIx64 "\n",
			              fmt, tile, width, height, pitch, swizzle, view_swizzle, use_srgb ? 1u : 0u, r.fields[4],
			              static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Depth()) + 1u,
			              static_cast<uint32_t>(r.BaseArray5()), static_cast<uint32_t>(r.BaseLevel()),
			              static_cast<uint32_t>(r.LastLevel()), static_cast<uint32_t>(r.MaxMip()), path,
			              static_cast<uint64_t>(addr));
			std::lock_guard<std::mutex> lock(catalog_mu);
			if (catalog_seen.find(line) != catalog_seen.end())
			{
				return;
			}
			if (catalog_seen.size() >= k_catalog_entry_limit)
			{
				return;
			}
			catalog_seen.insert(line);
			if (FILE* f = std::fopen(catalog_path, "a"))
			{
				std::fputs(line, f);
				std::fclose(f);
			}
		};

		VulkanImage* tex            = nullptr;
		bool         render_texture = false;
		bool         depth_texture  = false;
		bool         stencil_texture = false;
		const char*  materialize    = "unresolved";
		char         depth_refusal[192] = "";
		// A live storage image read through another format of its texel size.
		VkFormat     reinterpret_format = VK_FORMAT_UNDEFINED;

		SampledLookupMissMemo::Key lookup_key;
		std::memcpy(lookup_key.words, r.fields, sizeof(lookup_key.words));
		lookup_key.size         = size.size;
		lookup_key.view_swizzle = view_swizzle;
		lookup_key.flags        = (use_srgb ? 1u : 0u) | (textures.desc[i].textures2d_without_sampler ? 2u : 0u) |
		                          (compute_stage ? 4u : 0u) | (scaled_sampling_refused ? 8u : 0u) |
		                          (static_cast<uint32_t>(sampled_shape) << 4u) |
		                          (static_cast<uint32_t>(textures.desc[i].sample_operation) << 12u) |
		                          (static_cast<uint32_t>(textures.desc[i].usage) << 20u);
		const uint64_t lookup_generation = GpuMemoryObjectGraphGeneration();
		const bool     lookups_missed    = lookup_memo->Contains(lookup_key, lookup_generation);

		// An 8-bit unsigned read of a live depth target's stencil plane reads the
		// stencil the device wrote; guest memory holds only the plane's last upload.
		// A dispatch's storage view of it binds a colour copy, as a depth plane's does.
		const bool stencil_storage_view = compute_stage && textures.desc[i].textures2d_without_sampler && levels == 1u && base_level == 0u &&
		                                  view_layers == 1u && base_array == 0u;
		if (!lookups_missed && gen5 && check_depth_texture && fmt == 5u && (!arrayed_2d || stencil_storage_view) && !three_dimensional)
		{
			tex = FindStencilPlane(buffer, addr, size.size, width, height);
			if (tex != nullptr)
			{
				depth_texture   = true;
				stencil_texture = true;
				materialize     = "stencil-plane";
				if (stencil_storage_view && tex->samples == VK_SAMPLE_COUNT_1_BIT && !tex->IsResolutionScaled())
				{
					auto* depth_image = static_cast<DepthStencilVulkanImage*>(tex);
					auto* plane       = DepthStencilBufferGetStencilStoragePlane(g_render_ctx->GetGraphicCtx(), depth_image);
					effects->side_work = true;
					if (!UtilCopyStencilBits(buffer, depth_image, plane, static_cast<uint64_t>(VK_IMAGE_LAYOUT_GENERAL)))
					{
						EXIT("stencil storage plane seed failed: extent=%ux%u format=%u layout=%u\n", depth_image->extent.width,
						     depth_image->extent.height, static_cast<uint32_t>(depth_image->format),
						     static_cast<uint32_t>(depth_image->layout));
					}
					effects->side_work = true;
					buffer->DeferStencilPlaneStoreBack(depth_image);
					tex         = plane;
					materialize = "stencil-storage-plane";
				}
			}
		}
		if (!lookups_missed && check_depth_texture && !stencil_texture)
		{
			auto dtex     = FindDepthStencil(buffer, addr, size.size, true);
			const bool depth_exact = !dtex.IsEmpty();
			if (dtex.IsEmpty() && gen5)
			{
				dtex = FindDepthStencil(buffer, addr, size.size, false);
			}
			depth_texture = !dtex.IsEmpty();
			if (depth_texture)
			{
				materialize = depth_exact ? "depth-exact" : "depth-inexact";
				if (swizzle != DstSel(4, 4, 4, 4) && swizzle != DstSel(4, 0, 0, 0) &&
				                     swizzle != DstSel(4, 0, 0, 1)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: swizzle != DstSel(4, 4, 4, 4) && swizzle != DstSel(4, 0, 0, 0) && condition ignored (continuing)\n"); }
				if (dtex.At(0)->compressed) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dtex.At(0)->compressed condition ignored (continuing)\n"); }
				size_t alias_index = 0;
				if (dtex.Size() > 1)
				{
					uint64_t   sizes[16]       = {};
					const auto n               = static_cast<size_t>(dtex.Size() < 16 ? dtex.Size() : 16);
					bool       use_guest_bytes = true;
					for (size_t i = 0; i < n; i++)
					{
						if (dtex.At(static_cast<int>(i))->guest_size == 0)
						{
							use_guest_bytes = false;
							break;
						}
					}
					if (use_guest_bytes)
					{
						for (size_t i = 0; i < n; i++)
						{
							sizes[i] = dtex.At(static_cast<int>(i))->guest_size;
						}
						alias_index = PreferGpuMemoryAliasIndex(sizes, n, size.size);
					} else
					{
						for (size_t i = 0; i < n; i++)
						{
							const auto e = dtex.At(static_cast<int>(i))->GetGuestExtent();
							sizes[i]     = static_cast<uint64_t>(e.width) * static_cast<uint64_t>(e.height);
						}
						const uint64_t sample_area = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
						alias_index                = PreferGpuMemoryAliasIndex(sizes, n, sample_area);
					}
				}
				tex = dtex.At(static_cast<int>(alias_index));
				// Each rendered slice of a depth array is its own image (DescribeRenderDepthInfo).
				if (gen5 && arrayed_2d && view_layers > 1u && !textures.desc[i].textures2d_without_sampler)
				{
					// The array belongs to the depth image whose plane starts at the view: its own first slice, or an
					// image of another extent whose memory the guest reads as these layers.
					auto* owner = static_cast<DepthStencilVulkanImage*>(tex);
					if (base_array != 0u || (!depth_exact && owner->depth_vaddr != addr))
					{
						String overlapping;
						for (const auto* candidate: dtex)
						{
							overlapping += String::FromPrintf(" 0x%012" PRIx64 "+0x%" PRIx64 "/%ux%ux%u/%d/layout=%d", candidate->depth_vaddr,
							                                  candidate->guest_size, candidate->extent.width, candidate->extent.height,
							                                  candidate->array_layers, static_cast<int>(candidate->format),
							                                  static_cast<int>(candidate->layout));
						}
						EXIT("sampled depth array is not resolved: exact=%u base_array=%u layers=%u addr=0x%012" PRIx64 " size=0x%" PRIx64
						     " extent=%ux%u fmt=%u tile=%u pitch=%u levels=%u overlapping:%s\n",
						     depth_exact ? 1u : 0u, base_array, view_layers, static_cast<uint64_t>(addr), size.size, width, height, fmt, tile,
						     pitch, levels, overlapping.C_Str());
					}
					// The guest-memory depth sample contract: metadata (HTILE) or MSAA would change what the layer bytes mean.
					const bool plain_guest_depth = tile == 24u && levels == 1u && !r.MsaaDepth() && r.MetaAddr() == 0u;
					const auto array_extent = depth_exact ? owner->extent : VkExtent2D {width, height};
					tex = GraphicsRenderDepthSliceArray(buffer, owner, addr, size.size, array_extent.width, array_extent.height, view_layers,
					                                    fmt, pitch, plain_guest_depth);
					effects->RecordSliceArray({owner, addr, size.size, array_extent.width, array_extent.height, view_layers,
					                           static_cast<uint32_t>(fmt), pitch, plain_guest_depth, tex});
					materialize = "depth-slice-array";
				}
				// Vulkan has no storage depth image: a dispatch addresses the depth plane through the image's colour
				// copy, seeded here and stored back once the dispatch is recorded, so the stencil plane is untouched.
				if (depth_exact && compute_stage && textures.desc[i].textures2d_without_sampler &&
				    DepthPlaneStorageViewMatches(tex, fmt, width, height, pitch, levels, base_level, view_layers, base_array,
				                                 three_dimensional))
				{
					auto* depth_image = static_cast<DepthStencilVulkanImage*>(tex);
					auto* plane       = DepthStencilBufferGetStoragePlane(g_render_ctx->GetGraphicCtx(), depth_image);
					effects->side_work = true;
					if (!UtilCopyTexelBits(buffer, depth_image, plane, static_cast<uint64_t>(VK_IMAGE_LAYOUT_GENERAL)))
					{
						EXIT("depth storage plane seed failed: extent=%ux%u format=%u layout=%u\n", depth_image->extent.width,
						     depth_image->extent.height, static_cast<uint32_t>(depth_image->format),
						     static_cast<uint32_t>(depth_image->layout));
					}
					effects->side_work = true;
					buffer->DeferDepthPlaneStoreBack(depth_image);
					tex         = plane;
					materialize = "depth-storage-plane";
				}
			}
		}
		// A depth-tiled view with no depth buffer behind it can still read a
		// live color or storage image (a dispatch writing the depth-swizzled
		// surface); only guest memory would miss that content.
		if (!depth_texture)
		{
			// Which storage image of a range was written last changes while the object graph stays: a miss that
			// asked for it is not a property of the graph.
			bool write_order_asked = false;
			auto rtex      = lookups_missed ? decltype(FindRenderTexture(buffer, addr, size.size, true)) {}
			                                : FindRenderTexture(buffer, addr, size.size, true);
			render_texture = !rtex.IsEmpty();
			const bool rt_exact = render_texture;
			// Exact miss: sample range can sit inside a live RT (Contains) or cover a
			// smaller RT (IsContainedWithin). Falling through to guest-memory tile-27
			// upload then reads empty GPU-owned backing and paints opaque-black props.
			if (!lookups_missed && !render_texture && gen5)
			{
				rtex           = FindRenderTexture(buffer, addr, size.size, false);
				render_texture = !rtex.IsEmpty();
			}
			// Gen4 Display_2dThin (tile 10) UI often samples a CB whose guest size is
			// width*height*4 while the sample descriptor sizes the Display Thin pad
			// (pitch×align128(height)×4). Exact miss then created an empty RT; allow
			// non-exact alias before guest detile upload.
			if (!lookups_missed && !render_texture && !gen5 && tile == 10)
			{
				rtex           = FindRenderTexture(buffer, addr, size.size, false);
				render_texture = !rtex.IsEmpty();
			}
			if (render_texture)
			{
				// Multiple non-exact RT aliases are expected under Gen5 nested /
				// same-base parents. Prefer the tightest cover using guest allocation
				// bytes when every match recorded guest_size at create; otherwise
				// fall back to sample/RT pixel area (same units). sample_size=0
				// always picked the smallest RT — including tiny IsContainedWithin
				// children under a large sample — which bound a partial image and
				// left opaque-black prop/character boxes.
				//
				// Format family: ufmt 56 → 8bpc, ufmt 71 → float16. Binding a
				// float lighting RT as an RGBA8 sample produces residual world
				// false-color (cyan props / hot slabs). When every overlapping
				// RT is the wrong family for a known ufmt, reject the alias and
				// fall through to guest-memory / storage upload instead.
				//
				// Extent: among format-compatible RTs, prefer exact sample
				// width×height. Binding a full-screen parent without a crop view
				// leaves horizontal bands and selects the wrong atlas tiles.
				const size_t cand_n       = static_cast<size_t>(rtex.Size() < 16 ? rtex.Size() : 16);
				VkFormat     cand_fmt[16] = {};
				uint32_t     cand_w[16]   = {};
				uint32_t     cand_h[16]   = {};
				uint32_t     cand_mips[16] = {};
				uint32_t     cand_layers[16] = {};
				bool         cand_mutable[16] = {};
				for (size_t i = 0; i < cand_n; i++)
				{
					cand_fmt[i]             = rtex.At(static_cast<int>(i))->format;
					cand_mutable[i]         = rtex.At(static_cast<int>(i))->mutable_format;
					const auto guest_extent = rtex.At(static_cast<int>(i))->GetGuestExtent();
					cand_w[i]               = guest_extent.width;
					cand_h[i]               = guest_extent.height;
					cand_mips[i]            = rtex.At(static_cast<int>(i))->mip_levels;
					cand_layers[i]          = rtex.At(static_cast<int>(i))->array_layers;
				}
				int    filtered[16] = {};
				size_t filtered_n   = 0;
				bool   reject_alias = false;
				EXIT_IF(!Gen5PickSampleSurfaceAliases(fmt, use_srgb, width, height, view_last_level + 1u, view_layers, cand_n, cand_fmt, cand_w,
				                                      cand_h, cand_mips, cand_layers, filtered, &filtered_n, &reject_alias));
				// Guest memory is untyped: a target rendered UNORM may be sampled sRGB
				// (or the reverse); read the live target through a sampled view in that gamma.
				const bool gamma_view_allowed = reject_alias && !textures.desc[i].textures2d_without_sampler;
				const int  gamma_alias        = gamma_view_allowed ? Gen5PickGammaTwinSurfaceAlias(fmt, use_srgb, width, height, view_last_level + 1u, view_layers,
				                                                                           cand_n, cand_fmt, cand_mutable, cand_w, cand_h,
				                                                                           cand_mips, cand_layers, &reinterpret_format)
				                                                   : -1;
				if (gamma_alias >= 0)
				{
					reject_alias = false;
					filtered[0]  = gamma_alias;
					filtered_n   = 1;
				}
				if (reject_alias)
				{
					render_texture = false;
					materialize    = "rt-rejected";
				} else
				{
					const bool   use_filter  = filtered_n > 0;
					const size_t n           = use_filter ? filtered_n : static_cast<size_t>(rtex.Size() < 16 ? rtex.Size() : 16);
					size_t       alias_index = 0;
					if (n > 1)
					{
						uint64_t sizes[16]       = {};
						bool     use_guest_bytes = true;
						for (size_t i = 0; i < n; i++)
						{
							const int ri = use_filter ? filtered[i] : static_cast<int>(i);
							if (rtex.At(ri)->guest_size == 0)
							{
								use_guest_bytes = false;
								break;
							}
						}
						if (use_guest_bytes)
						{
							for (size_t i = 0; i < n; i++)
							{
								const int ri = use_filter ? filtered[i] : static_cast<int>(i);
								sizes[i]     = rtex.At(ri)->guest_size;
							}
							alias_index = PreferGpuMemoryAliasIndex(sizes, n, size.size);
						} else
						{
							for (size_t i = 0; i < n; i++)
							{
								const int  ri = use_filter ? filtered[i] : static_cast<int>(i);
								const auto e  = rtex.At(ri)->GetGuestExtent();
								sizes[i]      = static_cast<uint64_t>(e.width) * static_cast<uint64_t>(e.height);
							}
							const uint64_t sample_area = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
							alias_index                = PreferGpuMemoryAliasIndex(sizes, n, sample_area);
						}
					}
					if (use_filter)
					{
						alias_index = static_cast<size_t>(filtered[alias_index]);
					}
					tex         = rtex.At(static_cast<int>(alias_index));
					materialize = rt_exact ? "rt-exact" : "rt-inexact";
					// Views of one mip chain must not split between images. The storage surface of this exact range holds the
					// chain: a write view of the chain belongs to it even when a color alias of one level was drawn more
					// recently, and any other view reads the color alias only while that holds the newer writes.
					const auto* chain = rt_exact ? nullptr : FindLatestStorageTexture(buffer, addr, size.size);
					write_order_asked = chain != nullptr;
					const bool chain_write = chain != nullptr && textures.desc[i].usage != ShaderTextureUsage::ReadOnly && chain->mip_levels > tex->mip_levels;
					effects->side_work |= chain != nullptr;
					if (chain_write || (chain != nullptr && chain->storage_write_stamp > std::max(tex->storage_write_stamp, tex->content_stamp)))
					{
						tex                = nullptr;
						render_texture     = false;
						reinterpret_format = VK_FORMAT_UNDEFINED;
						materialize        = "rt-yields-to-chain";
					}
					// Storage views and refused sampling address guest texels.
					if (tex != nullptr && tex->IsResolutionScaled() && (textures.desc[i].textures2d_without_sampler || scaled_sampling_refused))
					{
						effects->side_work = true;
						tex = DemoteScaledRenderTexture(submit_id, buffer, rtex.At(static_cast<int>(alias_index)), addr, size.size,
						                                pass_color);
						materialize = "rt-demoted";
					}
				}
			}
			// Live StorageTexture (compute/UAV) can own GPU pixels without ever
			// being a color RT. Prefer that image over tile-27 CPU upload of empty
			// guest memory (opaque-black wall/prop quads). Same format+extent
			// ranking as the RT path so float UAV parents do not paint cyan sprites.
			bool storage_texture = false;
				if (!lookups_missed && !render_texture && gen5)
				{
					Vector<StorageTextureVulkanImage*> stex;
					auto* latest_stex = FindLatestStorageTexture(buffer, addr, size.size);
					const bool st_exact = latest_stex != nullptr;
					write_order_asked   = write_order_asked || st_exact;
					if (st_exact)
					{
						stex.Add(latest_stex);
					}
					// A storage write needs the exact backing range because its array
					// view can expose layers absent from a smaller overlapping image.
					// Sampled descriptors may still reuse a containing GPU-owned image.
					if (!st_exact && !textures.desc[i].textures2d_without_sampler)
					{
						stex = FindOverlappingStorageTextures(buffer, addr, size.size);
				}
				if (!stex.IsEmpty())
				{
					const size_t cand_n       = static_cast<size_t>(stex.Size() < 16 ? stex.Size() : 16);
					VkFormat     cand_fmt[16] = {};
					uint32_t     cand_w[16]   = {};
					uint32_t     cand_h[16]   = {};
					uint32_t     cand_mips[16] = {};
				uint32_t     cand_layers[16] = {};
					for (size_t i = 0; i < cand_n; i++)
					{
						cand_fmt[i]             = stex.At(static_cast<int>(i))->format;
						const auto guest_extent = stex.At(static_cast<int>(i))->GetGuestExtent();
						cand_w[i]               = guest_extent.width;
						cand_h[i]               = guest_extent.height;
						cand_mips[i]            = stex.At(static_cast<int>(i))->mip_levels;
						cand_layers[i]          = stex.At(static_cast<int>(i))->array_layers;
					}
					int    filtered[16] = {};
					size_t filtered_n   = 0;
					bool   reject_st    = false;
					EXIT_IF(!Gen5PickSampleSurfaceAliases(fmt, use_srgb, width, height, view_last_level + 1u, view_layers, cand_n, cand_fmt, cand_w,
					                                      cand_h, cand_mips, cand_layers, filtered, &filtered_n, &reject_st));
					if (reject_st)
					{
						materialize = "st-rejected";
					}
					if (!reject_st)
					{
						storage_texture          = true;
						materialize              = st_exact ? "st-exact" : "st-inexact";
						const bool   use_filter  = filtered_n > 0;
						const size_t n           = use_filter ? filtered_n : cand_n;
						size_t       alias_index = 0;
						if (n > 1)
						{
							uint64_t sizes[16]       = {};
							bool     use_guest_bytes = true;
							for (size_t i = 0; i < n; i++)
							{
								const int ri = use_filter ? filtered[i] : static_cast<int>(i);
								if (stex.At(ri)->guest_size == 0)
								{
									use_guest_bytes = false;
									break;
								}
							}
							if (use_guest_bytes)
							{
								for (size_t i = 0; i < n; i++)
								{
									const int ri = use_filter ? filtered[i] : static_cast<int>(i);
									sizes[i]     = stex.At(ri)->guest_size;
								}
								alias_index = PreferGpuMemoryAliasIndex(sizes, n, size.size);
							} else
							{
								for (size_t i = 0; i < n; i++)
								{
									const int  ri = use_filter ? filtered[i] : static_cast<int>(i);
									const auto e  = stex.At(ri)->GetGuestExtent();
									sizes[i]      = static_cast<uint64_t>(e.width) * static_cast<uint64_t>(e.height);
								}
								const uint64_t sample_area = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
								alias_index                = PreferGpuMemoryAliasIndex(sizes, n, sample_area);
							}
						}
						if (use_filter)
						{
							alias_index = static_cast<size_t>(filtered[alias_index]);
						}
						tex = stex.At(static_cast<int>(alias_index));
						StorageTextureMergeCpuWrites(buffer, stex.At(static_cast<int>(alias_index)));
						effects->RecordCpuWriteMerge(stex.At(static_cast<int>(alias_index)));
					}
					// Guest memory is untyped: an image a dispatch wrote as R8_UINT
					// holds the bytes a later R8_UNORM sample of the same range reads.
					// Storage images are not written back, so the guest copy is stale;
					// read the live image through a view in the sample's format.
					const VkFormat sample_format =
					    VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0u, 0u, static_cast<uint16_t>(fmt), use_srgb);
					for (size_t ci = 0; reject_st && !textures.desc[i].textures2d_without_sampler && ci < cand_n; ci++)
					{
						auto* candidate = stex.At(static_cast<int>(ci));
						if (candidate->mutable_format && VulkanColorFormatsShareTexels(candidate->format, sample_format) &&
						    cand_w[ci] == static_cast<uint32_t>(width) && cand_h[ci] == static_cast<uint32_t>(height) &&
						    cand_mips[ci] >= view_last_level + 1u && cand_layers[ci] >= view_layers)
						{
							tex                = candidate;
							storage_texture    = true;
							reinterpret_format = sample_format;
							materialize        = "st-reinterpret";
							effects->side_work = true;
							StorageTextureMergeCpuWrites(buffer, candidate);
							if (rt_exact && candidate->guest_vaddr == addr && candidate->guest_size == size.size &&
							    CopyNewerRenderTargetIntoStorage(buffer, rtex, candidate))
							{
								materialize = "st-reinterpret-rt-copy";
							}
							break;
						}
					}
				}
			}
			if (gen5)
			{
				const auto backing = State::ResolveGen5SampleBacking(fmt, tile, render_texture || storage_texture);
				if (backing == State::Gen5SampleBacking::Unsupported)
				{
					/* [gen5-nonfatal] EXIT("Gen5 sampled texture has no exact render-target backing and no guest-memory upload: " */
					KYTY_LOG_DEBUG("WARNING: Gen5 sampled texture has no exact render-target backing and no guest-memory upload:  (continuing)\n");
				}
			}
			if (!lookups_missed && !render_texture && tex == nullptr && !write_order_asked)
			{
				lookup_memo->Store(lookup_key, lookup_generation);
			}
			if (!render_texture && !depth_texture && tex == nullptr && !textures.desc[i].textures2d_without_sampler)
			{
				// VideoOut surfaces are also valid sampled images. Reuse the registered
				// image instead of creating a TextureObject over the same guest range;
				// the latter adds an alias parent that detiles the display buffer during
				// every GPU write-back.
				const auto video_image = VideoOut::VideoOutGetImageForSubmission(addr, buffer);
				if (video_image.image != nullptr && video_image.buffer_size == size.size && video_image.buffer_pitch == pitch &&
				    video_image.image->MatchesGuestExtent(width, height))
				{
					// The display buffer holds the bytes the guest reads; another
					// encoding of the same texel (sRGB or not) reads the live image
					// through a view in the sample's format.
					const VkFormat sample_format =
					    VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0u, 0u, static_cast<uint16_t>(fmt), use_srgb);
					if (!gen5 || VulkanGen5SampleFormatMatchesEffective(static_cast<uint16_t>(fmt), use_srgb, video_image.image->format))
					{
						tex         = video_image.image;
						materialize = "videoout";
					} else if (video_image.image->mutable_format && VulkanColorFormatsShareTexels(video_image.image->format, sample_format))
					{
						tex                = video_image.image;
						reinterpret_format = sample_format;
						materialize        = "videoout-reinterpret";
					}
				}
			}
		}

		if (!render_texture && !depth_texture && tex == nullptr)
		{
			const bool depth_request = gen5 && check_depth_texture && State::Gen5DepthSampleBytesPerElement(fmt) != 0u &&
			                           textures.desc[i].sample_operation == State::ImageSampleOperation::DepthReference;
			bool                      materialize_depth   = false;
			bool                      htile_uniform_clear = false;
			float                     htile_clear_depth   = 0.0f;
			GpuMemoryDepthD16Source  depth_source      = GpuMemoryDepthD16Source::Unsupported;
			uint64_t                 depth_span_size   = size.size;
			if (depth_request)
			{
				Kernel::Memory::KernelMappedRange mapped {};
				GpuMemoryOverlapSnapshot overlaps {};
				// Layered depth arrays stack whole 64 KiB-blocked slices
				// contiguously: verify the full span mapping, not just the
				// first layer. Single-layer surfaces keep the descriptor size.
				const uint64_t depth_layers     = depth == 0u ? 1u : static_cast<uint64_t>(depth);
				const uint64_t depth_layer_size = State::Gen5DepthSampleLayerBytes(fmt, static_cast<uint32_t>(pitch),
				                                                                   static_cast<uint32_t>(height));
				uint64_t       query_addr       = addr;
				uint64_t       query_size       = size.size;
				bool           span_ok          = true;
				if (depth_layers > 1u)
				{
					span_ok = depth_layer_size != 0u && depth_layers <= UINT64_MAX / depth_layer_size;
					if (span_ok)
					{
						query_size = depth_layers * depth_layer_size;
					}
				}
				// The overlap query may adjust the range: snapshot the span for
				// object creation before it runs.
				depth_span_size = query_size;
				// Layers may be separate mappings, and pages of a partially resident
				// array may be unmapped inside a PRT aperture, where they read as zero.
				(void)Kernel::Memory::KernelQueryMappedRange(addr, query_size, &mapped);
				const bool physical_ok = span_ok && Kernel::Memory::KernelRangeResidentOrPrt(addr, query_size);
				const bool overlaps_ok = GpuMemoryQueryOverlaps(&query_addr, &query_size, 1u, &overlaps);
				bool has_texture_parent  = false;
				bool has_render_texture  = false;
				bool has_storage_texture = false;
				bool has_partial_storage = false;
				// A storage image that only crosses the range starts elsewhere, so it cannot be this surface.
				uint32_t crossing_storage_textures = 0u;
				if (overlaps_ok)
				{
					for (uint32_t entry = 0u; entry < overlaps.entry_count; entry++)
					{
						has_texture_parent |= overlaps.entries[entry].type == GpuMemoryObjectType::Texture;
						has_render_texture |= overlaps.entries[entry].type == GpuMemoryObjectType::RenderTexture;
						has_storage_texture |= overlaps.entries[entry].type == GpuMemoryObjectType::StorageTexture;
						if (overlaps.entries[entry].type == GpuMemoryObjectType::StorageTexture &&
						    overlaps.entries[entry].relation == GpuMemoryOverlapType::Crosses)
						{
							crossing_storage_textures += overlaps.entries[entry].count;
						}
						has_partial_storage |= overlaps.entries[entry].type == GpuMemoryObjectType::StorageBuffer &&
						                       (overlaps.entries[entry].relation == GpuMemoryOverlapType::IsContainedWithin ||
						                        overlaps.entries[entry].relation == GpuMemoryOverlapType::Crosses);
					}
				}
				// Only a render target that can hold this sample owns the range; one of
				// another extent is stale after the guest reused the memory.
				uint32_t stale_render_textures = 0u;
				if (has_render_texture)
				{
					const auto covers = FindRenderTexture(buffer, addr, depth_span_size, false);
					bool       stale  = !covers.IsEmpty();
					for (const auto* cover: covers)
					{
						const auto extent = cover->GetGuestExtent();
						stale = stale && !Gen5SurfaceExtentMayHoldSample(extent.width, extent.height, width, height, 1u, false);
					}
					stale_render_textures = stale ? covers.Size() : 0u;
				}
				// Storage images likewise: one of another extent holds an earlier use of the range. They are
				// counted over the range the overlap query settled on; the lookup leaves out crossing ones.
				uint32_t stale_storage_textures = crossing_storage_textures;
				if (has_storage_texture)
				{
					const auto views = FindOverlappingStorageTextures(buffer, query_addr, query_size);
					bool       stale = !views.IsEmpty();
					for (const auto* view: views)
					{
						const auto extent = view->GetGuestExtent();
						stale = stale && !Gen5SurfaceExtentMayHoldSample(extent.width, extent.height, width, height, 1u, false);
					}
					stale_storage_textures += stale ? views.Size() : 0u;
				}
				const bool               needs_provenance = has_texture_parent || has_partial_storage;
				GpuMemoryRangeProvenance provenance {};
				const bool provenance_ok = !needs_provenance || GpuMemoryQueryRangeProvenance(addr, depth_span_size, &provenance);
				depth_source = overlaps_ok && provenance_ok
				                   ? GpuMemoryClassifyDepthD16Source(overlaps, needs_provenance ? &provenance : nullptr, stale_render_textures,
				                                                     stale_storage_textures)
				                   : GpuMemoryDepthD16Source::Unsupported;
				DepthMetaPatternSnapshot htile_pattern {};
				uint32_t                 htile_map  = 0u;
				const uint64_t           htile_addr = static_cast<uint64_t>(r.MetaAddr()) << 8u;
				const bool               htile_meta = r.MetaCompress() && r.MetaAddr() != 0u;
				htile_uniform_clear =
				    htile_meta && r.Depth() == 0u &&
				    InspectGuestDepthHtileClear(htile_addr, fmt, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
				                                &htile_clear_depth, &htile_pattern, &htile_map);
				const bool has_metadata = htile_meta && !htile_uniform_clear;
				// A uniform HTILE fast-clear defines every texel directly without reading
				// guest depth bytes or overlapping cached views; otherwise use guest/storage.
				const bool source_ok = htile_uniform_clear || depth_source == GpuMemoryDepthD16Source::Guest ||
				                       (depth_source == GpuMemoryDepthD16Source::StorageBuffer && fmt == 7u && depth == 1u);
				const bool shape_ok =
				    State::CanMaterializeGen5DepthSample(
				        fmt, tile, static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Depth()),
				        static_cast<uint32_t>(r.BaseArray5()), static_cast<uint32_t>(r.BaseLevel()),
				        static_cast<uint32_t>(r.LastLevel()), static_cast<uint32_t>(r.MaxMip()),
				        static_cast<uint32_t>(r.BCSwizzle()), swizzle, r.MsaaDepth(), has_metadata,
				        addr, width, height, pitch, size.size, textures.desc[i].sample_operation);
				materialize_depth = physical_ok && source_ok && shape_ok;
				// The overlapping objects decide whether guest bytes can be trusted; keep them for the refusal below,
				// which is the only reader of the text.
				int written = materialize_depth
				                  ? 0
				                  : std::snprintf(depth_refusal, sizeof(depth_refusal),
				                                  " physical=%d mapped_kind=%u source=%u shape=%d rtype=%u swz=0x%x bc=%u bl=%u ll=%u mm=%u "
				                                  "msaa=%d meta=%d mc=%d haddr=0x%012" PRIx64 " hmap=%u hkind=%u hword=0x%08x overlaps=%u:",
				                                  physical_ok ? 1 : 0, static_cast<uint32_t>(mapped.kind), static_cast<uint32_t>(depth_source),
				                                  shape_ok ? 1 : 0, static_cast<uint32_t>(r.Type()), swizzle,
				                                  static_cast<uint32_t>(r.BCSwizzle()), static_cast<uint32_t>(r.BaseLevel()),
				                                  static_cast<uint32_t>(r.LastLevel()), static_cast<uint32_t>(r.MaxMip()),
				                                  r.MsaaDepth() ? 1 : 0, has_metadata ? 1 : 0, r.MetaCompress() ? 1 : 0, htile_addr,
				                                  htile_map, static_cast<uint32_t>(htile_pattern.kind), htile_pattern.first_word,
				                                  overlaps_ok ? overlaps.total_count : 0u);
				for (uint32_t entry = 0; overlaps_ok && entry < overlaps.entry_count && written > 0 &&
				                         static_cast<size_t>(written) < sizeof(depth_refusal);
				     entry++)
				{
					written += std::snprintf(depth_refusal + written, sizeof(depth_refusal) - static_cast<size_t>(written), " %u/%u/%u",
					                         static_cast<uint32_t>(overlaps.entries[entry].type),
					                         static_cast<uint32_t>(overlaps.entries[entry].relation), overlaps.entries[entry].count);
				}
			}
			if (materialize_depth)
			{
				StorageVulkanBuffer* depth_storage        = nullptr;
				uint64_t             depth_storage_offset = 0u;
				if (depth_source == GpuMemoryDepthD16Source::StorageBuffer)
				{
					auto candidates =
					    GpuMemoryFindObjectsForSubmission(buffer, addr, size.size, GpuMemoryObjectType::StorageBuffer, false, false);
					if (candidates.Size() == 1u)
					{
						depth_storage = static_cast<StorageVulkanBuffer*>(candidates.At(0).obj);
						if (depth_storage == nullptr || addr < depth_storage->guest_addr ||
						    addr - depth_storage->guest_addr > depth_storage->guest_size ||
						    size.size > depth_storage->guest_size - (addr - depth_storage->guest_addr))
						{
							depth_storage = nullptr;
						} else
						{
							depth_storage_offset = addr - depth_storage->guest_addr;
						}
					}
					materialize_depth = depth_storage != nullptr;
				}
				if (!materialize_depth)
				{
					// Preserve the strict incompatible-view rejection below.
				} else
				{
					TextureObject vulkan_texture_info(dfmt, nfmt, fmt, width, height, pitch, base_level, levels, tile, neo,
					                                  view_swizzle, use_srgb,
					                                  depth_source == GpuMemoryDepthD16Source::StorageBuffer || htile_uniform_clear,
					                                  host_resource_type, depth, base_array, true);
					tex = static_cast<TextureVulkanImage*>(GpuMemoryCreateObject(
					    submit_id, g_render_ctx->GetGraphicCtx(), buffer, addr, depth_span_size, vulkan_texture_info));
					depth_texture = tex != nullptr;
					materialize   = depth_source == GpuMemoryDepthD16Source::StorageBuffer
					                    ? "depth-storage"
					                    : (htile_uniform_clear ? "depth-htile-clear" : "depth-guest");
					if (depth_texture && htile_uniform_clear && depth_storage == nullptr)
					{
						effects->side_work = true;
						ClearSampledDepthImage(buffer, tex, htile_clear_depth);
					}
					if (depth_texture && depth_storage != nullptr)
					{
						effects->side_work = true;
						const auto detile_status = TileGpuDetileDepthD16Inline(
						    g_render_ctx->GetGraphicCtx(), buffer, depth_storage, depth_storage_offset, depth_storage->guest_size, tex,
						    width, height, pitch);
						if (detile_status != TileGpuDetileStatus::Success)
						{
							EXIT("D16 storage-backed detile failed: status=%u offset=%" PRIu64 " source=%" PRIu64
							     " extent=%ux%u pitch=%u\n",
							     static_cast<uint32_t>(detile_status), depth_storage_offset, depth_storage->guest_size, width,
							     height, pitch);
						}
					}
				}
			} else if (depth_request)
			{
				// Preserve the strict depth-reference rejection below. A depth sample
				// must never fall through to the ordinary sampled-color path.
				materialize = "depth-unsupported";
			} else if (textures.desc[i].textures2d_without_sampler)
			{
				if (textures.desc[i].usage != ShaderTextureUsage::ReadWrite) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: textures.desc[i].usage != ShaderTextureUsage::ReadWrite condition ignored (continuing)\n"); }

				StorageTextureObject vulkan_texture_info(dfmt, nfmt, fmt, width, height, pitch, base_level, levels, tile, neo, swizzle,
				                                         r.Type(), depth, base_array,
				                                         (storage_seed_skip_mask & (uint64_t {1} << static_cast<uint32_t>(i))) != 0);
				tex = static_cast<StorageTextureVulkanImage*>(
				    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, addr, size.size, vulkan_texture_info));
				materialize = "storage-create";
			} else
			{
				if (textures.desc[i].usage != ShaderTextureUsage::ReadOnly) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: textures.desc[i].usage != ShaderTextureUsage::ReadOnly condition ignored (continuing)\n"); }

				// Tile 10 used to create a GPU-owned RenderTexture with no CPU upload.
				// Display-thin atlases are guest surfaces; that path never detiled
				// them and sampled garbage or smeared glyphs.
				// Fall through to TextureObject, which detiles Display Thin BGRA8.
				EXIT_IF(Gen5SampleMayWriteBackStorageBeforeGuestUpload());
				// Tiled samples under a live RT/ST that was not bound as alias
				// must not detile GPU-owned guest (catalog: 642x362 tile27 guest).
				bool live_cover = false;
				if (gen5 && (tile == 27u || tile == 9u))
				{
					// Only a surface that can hold this sample's content owns the
					// range; one of an unrelated extent is stale after the guest
					// reused the memory, and the guest bytes are the content.
					const bool block_compressed = ShaderGen5TextureIsBlockCompressed(fmt);
					const auto holds_sample     = [&](const VulkanImage* cover)
					{
						const auto extent = cover->GetGuestExtent();
						return Gen5SurfaceExtentMayHoldSample(extent.width, extent.height, width, height, levels, block_compressed);
					};
					for (const auto* cover: FindRenderTexture(buffer, addr, size.size, false))
					{
						live_cover = live_cover || holds_sample(cover);
					}
					for (const auto* cover: FindOverlappingStorageTextures(buffer, addr, size.size))
					{
						live_cover = live_cover || holds_sample(cover);
					}
				}
				const bool skip_guest = !Gen5SampleMayGuestUploadTiled(tile, fmt, live_cover);
				TextureObject vulkan_texture_info(dfmt, nfmt, fmt, width, height, pitch, base_level, levels, tile, neo, view_swizzle,
				                                  use_srgb, skip_guest, host_resource_type, depth, base_array);
				tex = static_cast<TextureVulkanImage*>(
				    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, addr, size.size, vulkan_texture_info));
				materialize = skip_guest ? "guest-skip-live-cover" : "guest-upload";
				// A block-compressed texture a dispatch uploads through a uint
				// storage view of its blocks lives in that storage image: storage
				// images are not written back, so neither the guest bytes nor an
				// earlier copy carry a later upload. Copy again when the storage
				// image was written after this texture's content was established;
				// an older storage image must not replace a newer guest upload.
				if (gen5 && tex != nullptr && levels == 1u && !arrayed_2d && !three_dimensional && Gen5BlockCompressedBlockBytes(fmt) != 0u)
				{
					auto*      source       = FindLatestStorageTexture(buffer, addr, size.size);
					const auto source_shape = source != nullptr ? source->GetGuestExtent() : VkExtent2D {};
					uint32_t   copy_width   = 0;
					uint32_t   copy_height  = 0;
					effects->side_work |= source != nullptr;
					if (source != nullptr && source->storage_write_stamp > tex->content_stamp &&
					    Gen5BlockCompressedStorageCopyExtent(fmt, width, height, source->format, source_shape.width, source_shape.height,
					                                         &copy_width, &copy_height))
					{
						Vector<ImageImageCopy> regions(1);
						regions[0]           = {};
						regions[0].src_image = source;
						regions[0].width     = copy_width;
						regions[0].height    = copy_height;
						effects->side_work = true;
						UtilImageToImage(buffer, regions, tex, static_cast<uint64_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
						tex->content_stamp = VulkanImageNextStamp();
						materialize        = "st-block-copy";
					}
				}
				effects->checks_storage_prefix |= gen5 && arrayed_2d && base_array == 0u;
				if (gen5 && arrayed_2d && base_array == 0u &&
				    CopyNewerStoragePrefixLayers(buffer, tex, addr, fmt, width, height, pitch, levels, tile, depth))
				{
					materialize = "st-prefix-copy";
					effects->side_work = true;
				}
			}
		}

		if (gen5 && tex != nullptr && r.MetaCompress())
		{
			ColorDccImage image {};
			image.address           = addr;
			image.size              = size.size;
			image.dcc_addr          = r.MetaAddr() << 8u;
			image.width             = static_cast<uint32_t>(width);
			image.height            = static_cast<uint32_t>(height);
			image.bytes_per_element = ShaderGen5TextureBytesPerElement(fmt);
			image.alpha_on_msb      = r.DccAlphaPos();
			image.single_surface    = levels == 1u && !arrayed_2d && !three_dimensional;
			effects->side_work = true;
			ConsumeImageColorDccClear(buffer, image);
		}
		if (tex == nullptr)
		{
			if (std::strcmp(materialize, "unresolved") == 0)
			{
				materialize = "continue-without-backing";
			}
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: tex == nullptr condition ignored (continuing)\n");
		} else
		{
			buffer->ReadImage(tex);
			effects->RecordRead(tex);
		}
		if (!textures.desc[i].textures2d_without_sampler &&
		    textures.desc[i].sample_operation != State::ImageSampleOperation::Regular)
		{
			const auto resolved_view = ResolveBoundSampledImageView(tex, depth_texture, arrayed_2d, three_dimensional);
			const auto numeric_type = VulkanGen5ImageNumericType(fmt);
			const auto decision = ResolveDepthReferenceImageView(
			    textures.desc[i].sample_operation, sampled_shape, numeric_type == GuestImageNumericType::FloatingPoint, resolved_view);
			if (!decision.compatible)
			{
				// The refusal names the parent's shape and the tracked content state of every overlapping
				// object, the evidence needed to choose a view, a copy or a write-back for this transition.
				char parent_state[640] = "";
				int  state_written     = 0;
				const auto parents = FindRenderTexture(buffer, addr, size.size, false);
				for (int pi = 0; pi < static_cast<int>(parents.Size()) && pi < 2 && state_written >= 0 &&
				                 static_cast<size_t>(state_written) < sizeof(parent_state);
				     pi++)
				{
					const auto* parent = parents.At(pi);
					state_written += std::snprintf(parent_state + state_written, sizeof(parent_state) - static_cast<size_t>(state_written),
					                               " rt%d=vkfmt%u:%ux%u:samples%u:layers%u:mips%u:stamp%" PRIu64, pi,
					                               static_cast<uint32_t>(parent->format), parent->GetGuestExtent().width,
					                               parent->GetGuestExtent().height, static_cast<uint32_t>(parent->samples),
					                               parent->array_layers, parent->mip_levels, parent->content_stamp);
				}
				GpuMemoryRangeProvenance provenance {};
				if (GpuMemoryQueryRangeProvenance(addr, size.size, &provenance))
				{
					for (uint32_t pe = 0; pe < provenance.entry_count && state_written >= 0 &&
					                      static_cast<size_t>(state_written) < sizeof(parent_state);
					     pe++)
					{
						const auto& e = provenance.entries[pe];
						state_written += std::snprintf(
						    parent_state + state_written, sizeof(parent_state) - static_cast<size_t>(state_written),
						    " obj%u=%u/%u:origin%u:seq%" PRIu64 ":submit%" PRIu64 ":cpu%" PRIu64 ":gpu%" PRIu64
						    ":in_use%d:deps_done%d:wb%d:storage_view%d",
						    pe, static_cast<uint32_t>(e.type), static_cast<uint32_t>(e.relation), static_cast<uint32_t>(e.content_origin),
						    e.content_sequence, e.submit_id, e.cpu_update_time, e.gpu_update_time, e.in_use ? 1 : 0,
						    e.dependencies_complete ? 1 : 0, e.write_back_capable ? 1 : 0, e.storage_depth_view ? 1 : 0);
					}
				}
				EXIT("unsupported depth-reference image binding: operation=%u shape=%u numeric=%u view=%u format=%u tile=%u "
				     "materialize=%s addr=0x%012" PRIx64 " size=0x%" PRIx64 " %ux%u pitch=%u levels=%u depth=%u base_array=%u%s%s\n",
				     static_cast<uint32_t>(textures.desc[i].sample_operation), static_cast<uint32_t>(sampled_shape),
				     static_cast<uint32_t>(numeric_type), static_cast<uint32_t>(resolved_view), fmt, tile, materialize,
				     static_cast<uint64_t>(addr), static_cast<uint64_t>(size.size), static_cast<uint32_t>(width),
				     static_cast<uint32_t>(height), static_cast<uint32_t>(pitch), static_cast<uint32_t>(levels),
				     static_cast<uint32_t>(r.Depth()), static_cast<uint32_t>(r.BaseArray5()), depth_refusal, parent_state);
			}
		}
		if (static const char* dump_texture_bind = std::getenv("KYTY_DUMP_TEXTURE_BIND"); dump_texture_bind != nullptr)
		{
			uint32_t selected_width  = 0;
			uint32_t selected_height = 0;
			if (std::sscanf(dump_texture_bind, "%ux%u", &selected_width, &selected_height) == 2 &&
			    selected_width == static_cast<uint32_t>(width) && selected_height == static_cast<uint32_t>(height))
			{
				static std::atomic_uint texture_bind_logs {0};
				const unsigned         ordinal = texture_bind_logs.fetch_add(1, std::memory_order_relaxed);
				if (ordinal < 256u)
				{
					KYTY_LOG_DEBUG(
					             "KYTY_DUMP_TEXTURE_BIND ordinal=%u index=%d guest_addr=0x%012" PRIx64
					             " guest_format=%u tile=%u size=%ux%u usage=%u host_id=%" PRIu64
					             " host_type=%u vk_format=%u vk_usage=0x%08x layout=%u\n",
					             ordinal, i, static_cast<uint64_t>(addr), fmt, tile, width, height,
					             static_cast<unsigned>(textures.desc[i].usage), tex->memory.unique_id,
					             static_cast<uint32_t>(tex->type), static_cast<uint32_t>(tex->format),
					             static_cast<uint32_t>(tex->usage), static_cast<uint32_t>(tex->layout));
				}
			}
		}
		if (fmt == 75u && width == 29u && height == 30u && tex->format == VK_FORMAT_R32G32B32A32_UINT)
		{
			if (textures.desc[i].textures2d_without_sampler)
			{
				g_dump_bc3_compute_destination = tex;
			} else
			{
				g_dump_bc3_compute_source = tex;
			}
		}
		if (fmt == 173u && width == 116u && height == 120u && tex->format == VK_FORMAT_BC3_UNORM_BLOCK)
		{
			g_dump_bc3_image = tex;
		}
		static const char* bound_dump_spec   = std::getenv("KYTY_DUMP_BOUND_SAMPLE");
		uint32_t           bound_dump_width  = 0;
		uint32_t           bound_dump_height = 0;
		// KYTY_DUMP_BOUND_SAMPLE_FROM=<present>: skip the dump until that presented frame, so a resource reused every
		// frame is read back in its steady state rather than at its first (still empty) bind.
		// KYTY_DUMP_BOUND_SAMPLE_TO=<present>: dump every frame in [FROM, TO] (the frame number joins the file name).
		static const char* bound_dump_from = std::getenv("KYTY_DUMP_BOUND_SAMPLE_FROM");
		static const char* bound_dump_to   = std::getenv("KYTY_DUMP_BOUND_SAMPLE_TO");
		const bool         bound_dump_due =
		    (bound_dump_from == nullptr || WindowGetPresentedFrameNum() >= std::atoi(bound_dump_from)) &&
		    (bound_dump_to == nullptr || WindowGetPresentedFrameNum() <= std::atoi(bound_dump_to));
		if (bound_dump_due && bound_dump_spec != nullptr && std::sscanf(bound_dump_spec, "%ux%u", &bound_dump_width, &bound_dump_height) == 2 &&
		    bound_dump_width == static_cast<uint32_t>(width) && bound_dump_height == static_cast<uint32_t>(height))
		{
			char dump_tag[96];
			std::snprintf(dump_tag, sizeof(dump_tag), "bound-p%d-addr%012" PRIx64 "-guestfmt%u-hostfmt%u-type%u", WindowGetPresentedFrameNum(),
			              static_cast<uint64_t>(addr), fmt, static_cast<uint32_t>(tex->format), static_cast<uint32_t>(tex->type));
			UtilDumpVulkanImageRgba8Png(g_render_ctx->GetGraphicCtx(), tex, "/tmp/kyty-dump-bound-sample", dump_tag);
		}
		if (render_texture)
		{
			catalog_sample("rt");
		} else if (depth_texture)
		{
			catalog_sample("depth");
		} else if (tex != nullptr && tex->type == VulkanImageType::StorageTexture)
		{
			catalog_sample("st");
		} else if (tex != nullptr && tex->type == VulkanImageType::VideoOut)
		{
			catalog_sample("video");
		} else
		{
			catalog_sample("guest");
		}
		const char* trace_provenance = materialize;

		if (textures.desc[i].textures2d_without_sampler)
		{
			images_storage[index_storage] = tex;
			if (tex != nullptr && textures.desc[i].usage != ShaderTextureUsage::ReadOnly)
			{
				effects->side_work = true;
				MarkStorageTextureWritten(tex);
			}
			const bool atomic_64bit_view = textures.desc[i].atomic_64bit && tex != nullptr && tex->format == VK_FORMAT_R32G32_UINT &&
			                               g_render_ctx->GetGraphicCtx()->shader_image_int64_atomics_supported;
			const bool storage_array = arrayed_2d && tex != nullptr && tex->type == VulkanImageType::StorageTexture;
			if (atomic_64bit_view)
			{
				VulkanImageViewDescriptor atomic_desc {};
				atomic_desc.image            = tex->image;
				atomic_desc.view_type        = three_dimensional ? VK_IMAGE_VIEW_TYPE_3D
				                                                 : (arrayed_2d ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
				atomic_desc.format           = VK_FORMAT_R64_UINT;
				atomic_desc.aspect_mask      = VK_IMAGE_ASPECT_COLOR_BIT;
				atomic_desc.base_mip_level   = base_level;
				atomic_desc.level_count      = 1u;
				atomic_desc.base_array_layer = arrayed_2d ? base_array : 0u;
				atomic_desc.layer_count      = arrayed_2d ? std::max<uint32_t>(1u, static_cast<uint32_t>(depth)) : 1u;
				atomic_desc.usage            = VK_IMAGE_USAGE_STORAGE_BIT;
				images_storage_view[index_storage] =
				    VulkanGetOrCreateCachedImageView(g_render_ctx->GetGraphicCtx()->device, tex, atomic_desc);
			} else if (storage_array)
			{
				images_storage_view[index_storage] = StorageTextureResolveArrayStorageView(
				    g_render_ctx->GetGraphicCtx()->device, static_cast<StorageTextureVulkanImage*>(tex), depth, base_array, base_level);
			}
			if ((atomic_64bit_view || storage_array)
			        ? images_storage_view[index_storage] < 0
			        : !VulkanResolveStorageImageView(tex, three_dimensional, arrayed_2d, &images_storage_view[index_storage],
			                                         base_level))
			{
				EXIT("storage image has no compatible Vulkan view: backing{kind=%u provenance=%s vk_format=%u %ux%u samples=%u "
				     "scaled=%d mips=%u layers=%u usage=0x%08x} compute=%d "
				     "descriptor{format=%u %ux%u levels=%u base_level=%u last_level=%u type=%u tile=%u 3d=%d array=%d "
				     "dwords=%08x %08x %08x %08x %08x %08x %08x %08x}\n",
				     static_cast<uint32_t>(tex->type), materialize, static_cast<uint32_t>(tex->format), tex->extent.width,
				     tex->extent.height, static_cast<uint32_t>(tex->samples), tex->IsResolutionScaled() ? 1 : 0, tex->mip_levels,
				     tex->array_layers, static_cast<uint32_t>(tex->usage), compute_stage ? 1 : 0, static_cast<uint32_t>(fmt),
				     static_cast<uint32_t>(width),
				     static_cast<uint32_t>(height), levels, base_level, view_last_level, static_cast<uint32_t>(host_resource_type),
				     static_cast<uint32_t>(tile), three_dimensional ? 1 : 0, arrayed_2d ? 1 : 0, r.fields[0], r.fields[1], r.fields[2],
				     r.fields[3], r.fields[4], r.fields[5], r.fields[6], r.fields[7]);
			}
			RecordDrawMaterialTraceTexture(material_trace, i, textures.desc[i], r, addr, width, height, pitch, depth, tex,
			                               images_storage_view[index_storage], trace_provenance, &textures, &samplers);
			if (gen5)
			{
				r.UpdateAddress40(index_storage);
			} else
			{
				r.UpdateAddress38(index_storage);
			}
			index_storage++;
		} else
		{
			VulkanImage** sampled_images = images_sampled;
			int*          sampled_views  = images_sampled_view;
			int*          sampled_index  = &index_sampled;
			uint32_t      descriptor_tag = 0u;
			const auto numeric_type = VulkanGen5ImageNumericType(fmt);
			if (numeric_type == GuestImageNumericType::Unsupported || numeric_type == GuestImageNumericType::SignedInteger) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: numeric_type == GuestImageNumericType::Unsupported || numeric_type == GuestImageNumericType::SignedInteger condition ignored (continuing)\n"); }
			if (numeric_type == GuestImageNumericType::UnsignedInteger)
			{
				descriptor_tag |= ShaderTextureResources::UNSIGNED_INTEGER_INDEX_TAG;
				if (split_numeric_types)
				{
					sampled_images = images_sampled_uint;
					sampled_views  = images_sampled_uint_view;
					sampled_index  = &index_sampled_uint;
				}
			}
			if (three_dimensional)
			{
				const bool uint_binding = numeric_type == GuestImageNumericType::UnsignedInteger && split_numeric_types;
				sampled_images          = uint_binding ? images_sampled_3d_uint : images_sampled_3d;
				sampled_views           = uint_binding ? images_sampled_3d_uint_view : images_sampled_3d_view;
				sampled_index           = uint_binding ? &index_sampled_3d_uint : &index_sampled_3d;
				descriptor_tag |= ShaderTextureResources::THREE_DIMENSIONAL_INDEX_TAG;
			} else if (arrayed_2d)
			{
				const bool uint_binding = numeric_type == GuestImageNumericType::UnsignedInteger && split_numeric_types;
				sampled_images          = uint_binding ? images_sampled_array_uint : images_sampled_array;
				sampled_views           = uint_binding ? images_sampled_array_uint_view : images_sampled_array_view;
				sampled_index           = uint_binding ? &index_sampled_array_uint : &index_sampled_array;
				descriptor_tag |= ShaderTextureResources::TWO_DIMENSIONAL_ARRAY_INDEX_TAG;
			} else if (textures.desc[i].sample_operation == State::ImageSampleOperation::DepthReference)
			{
				sampled_images = images_sampled_depth;
				sampled_views  = images_sampled_depth_view;
				sampled_index  = &index_sampled_depth;
			}
			sampled_images[*sampled_index] = tex;
			sampled_views[*sampled_index] =
			    (three_dimensional
			         ? VulkanImage::VIEW_3D
			         : (depth_texture ? (arrayed_2d ? VulkanImage::VIEW_DEPTH_TEXTURE_ARRAY : VulkanImage::VIEW_DEPTH_TEXTURE)
			                          : (arrayed_2d ? VulkanImage::VIEW_ARRAY : VulkanImage::VIEW_DEFAULT)));
			if (stencil_texture)
			{
				if (tex == stencil_attached_depth)
				{
					EXIT("stencil plane 0x%012" PRIx64 " sampled while the draw writes it\n", static_cast<uint64_t>(addr));
				}
				sampled_views[*sampled_index] = VulkanImage::VIEW_STENCIL_TEXTURE;
			} else if (depth_texture && tex == stencil_attached_depth)
			{
				sampled_views[*sampled_index] |= VulkanImage::VIEW_STENCIL_ATTACHED_DEPTH;
			}
			const bool min_lod_views = r.MinLod() != 0u && g_render_ctx->GetGraphicCtx()->image_view_min_lod_supported;
			if (r.MinLod() != 0u && !min_lod_views)
			{
				KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: T# MIN_LOD 0x%03x unclamped: VK_EXT_image_view_min_lod unavailable\n",
				               static_cast<unsigned>(r.MinLod()));
			}
			if (min_lod_views && tex->type == VulkanImageType::Texture && !depth_texture && !stencil_texture)
			{
				const int   view    = sampled_views[*sampled_index];
				const auto* texture = static_cast<const TextureVulkanImage*>(tex);
				EXIT_IF(view < 0 || view > VulkanImage::VIEW_DEPTH_TEXTURE_ARRAY ||
				        texture->standard_view_descriptors[view].image != tex->image);
				sampled_views[*sampled_index] = BindSampledMinLodView(tex, view, texture->standard_view_descriptors[view], r.MinLod());
			} else if (min_lod_views && depth_texture)
			{
				// Descriptor layouts classify depth reads by their standard view id.
				KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: T# MIN_LOD 0x%03x unclamped on a sampled depth view\n",
				               static_cast<unsigned>(r.MinLod()));
			}
			if (!depth_texture && (tex->type == VulkanImageType::RenderTexture || tex->type == VulkanImageType::StorageTexture ||
			                       tex->type == VulkanImageType::VideoOut))
			{
				// The alias owns the pixels, not this descriptor's read mapping.
				// Keep attachment/storage views intact and cache the complete sampled
				// view identity so two simultaneous aliases can use different DST_SEL.
				const uint32_t last_level = view_last_level;
				// The surface, or the reinterpreting view of it, may store the
				// sample's bytes with red and blue exchanged.
				const uint32_t alias_swizzle =
				    gen5 ? VulkanGen5SampleSurfaceSelectors(static_cast<uint16_t>(fmt), use_srgb,
				                                            reinterpret_format != VK_FORMAT_UNDEFINED ? reinterpret_format : tex->format,
				                                            view_swizzle)
				         : view_swizzle;
				VulkanImageViewDescriptor sampled_descriptor {};
				if (last_level < base_level ||
				    !VulkanPlanSampledImageView(*tex, three_dimensional ? VK_IMAGE_VIEW_TYPE_3D :
				                                  (arrayed_2d ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D),
				                                VK_IMAGE_ASPECT_COLOR_BIT, base_level, last_level - base_level + 1u,
				                                base_array, arrayed_2d ? depth - base_array : 1u, alias_swizzle, &sampled_descriptor))
				{
					EXIT("unsupported sampled alias view: format=%u swizzle=0x%03x mip=%u..%u layers=%u..%u type=%u "
					     "backing{kind=%u vk_format=%u mips=%u layers=%u usage=0x%08x image_type=%u guest=%ux%u} sample{%ux%u levels=%u}\n",
					     fmt, view_swizzle, base_level, last_level, base_array, depth, host_resource_type,
					     static_cast<uint32_t>(tex->type), static_cast<uint32_t>(tex->format), tex->mip_levels, tex->array_layers,
					     static_cast<uint32_t>(tex->usage), static_cast<uint32_t>(tex->image_type), tex->GetGuestExtent().width,
					     tex->GetGuestExtent().height, static_cast<uint32_t>(width), static_cast<uint32_t>(height), levels);
				}
				if (reinterpret_format != VK_FORMAT_UNDEFINED)
				{
					sampled_descriptor.format = reinterpret_format;
					sampled_descriptor.usage  = VK_IMAGE_USAGE_SAMPLED_BIT;
				}
				if (min_lod_views)
				{
					sampled_descriptor.min_lod = SampledViewMinLod(r.MinLod(), sampled_descriptor, tex->mip_levels);
				}
				const int sampled_view = VulkanGetOrCreateCachedImageView(g_render_ctx->GetGraphicCtx()->device, tex,
				                                                         sampled_descriptor);
				if (sampled_view < 0)
				{
					EXIT("failed to create sampled alias view: format=%u swizzle=0x%03x cached_views=%zu\n", fmt,
					     view_swizzle, tex->cached_view_descriptors.size());
				}
				sampled_views[*sampled_index] = sampled_view;
			}
			if (material_trace != nullptr && material_trace->trace_rt_lifetime)
			{
				TraceRenderTargetLifetimeSample(material_trace->context, i, addr, width, height, tex,
				                                sampled_views[*sampled_index], *sampled_index, trace_provenance,
				                                std::strcmp(trace_provenance, "rt-exact") == 0);
			}
			RecordDrawMaterialTraceTexture(material_trace, i, textures.desc[i], r, addr, width, height, pitch, depth, tex,
			                               sampled_views[*sampled_index], trace_provenance, &textures, &samplers);
			static const bool dump_video_bind = std::getenv("KYTY_DUMP_VIDEO_BIND") != nullptr;
			if (dump_video_bind && gen5 && (fmt == 1u || fmt == 14u))
			{
				const uint64_t bind_addr = static_cast<uint64_t>(addr);
				const bool     video_va  = bind_addr >= 0x6c000000ull && bind_addr <= 0x6e000000ull;
				if (video_va)
				{
					static std::atomic_uint bind_dump_count[2] {{0}, {0}};
					const unsigned         fmt_index = fmt == 14u ? 1u : 0u;
					const auto             dump_index = bind_dump_count[fmt_index].fetch_add(1, std::memory_order_relaxed);
					if (dump_index < 1024u)
					{
						const uint32_t descriptor_index = static_cast<uint32_t>(*sampled_index) | descriptor_tag;
						KYTY_LOG_DEBUG( "KYTY_DUMP_VIDEO_BIND index=%u fmt=%u addr=0x%012" PRIx64 " sampled_index=%d descriptor=0x%08x image=%p id=%" PRIu64 " format=%d view=%d swizzle=0x%03x extent=%ux%u type=%d\n",
						             dump_index, fmt, bind_addr, *sampled_index, descriptor_index, static_cast<void*>(tex), tex->memory.unique_id,
						             static_cast<int>(tex->format), sampled_views[*sampled_index], view_swizzle, width, height, static_cast<int>(tex->type));
					}
				}
			}
			if (*sampled_index == 0)
			{
				if (three_dimensional)
				{
					if (numeric_type == GuestImageNumericType::UnsignedInteger && split_numeric_types)
					{
						sampled_3d_uint_padding_image = tex;
						sampled_3d_uint_padding_view  = sampled_views[*sampled_index];
					} else
					{
						sampled_3d_padding_image = tex;
						sampled_3d_padding_view  = sampled_views[*sampled_index];
					}
				} else if (arrayed_2d)
				{
					if (numeric_type == GuestImageNumericType::UnsignedInteger && split_numeric_types)
					{
						sampled_2d_array_uint_padding_image = tex;
						sampled_2d_array_uint_padding_view  = sampled_views[*sampled_index];
					} else
					{
						sampled_2d_array_padding_image = tex;
						sampled_2d_array_padding_view  = sampled_views[*sampled_index];
					}
				} else if (textures.desc[i].sample_operation == State::ImageSampleOperation::DepthReference)
				{
					sampled_2d_depth_padding_image = tex;
					sampled_2d_depth_padding_view  = sampled_views[*sampled_index];
				} else
				{
					if (numeric_type == GuestImageNumericType::UnsignedInteger && split_numeric_types)
					{
						sampled_2d_uint_padding_image = tex;
						sampled_2d_uint_padding_view  = sampled_views[*sampled_index];
					} else
					{
						sampled_2d_padding_image = tex;
						sampled_2d_padding_view  = sampled_views[*sampled_index];
					}
				}
			}
			if (gen5)
			{
				const uint32_t descriptor_index = static_cast<uint32_t>(*sampled_index) | descriptor_tag;
				r.UpdateAddress40(descriptor_index);
			} else
			{
				r.UpdateAddress38(*sampled_index);
			}
			(*sampled_index)++;
		}

		if (gen5 && !textures.desc[i].textures2d_without_sampler)
		{
			const uint32_t descriptor_shape = r.fields[0] & ~ShaderTextureResources::DESCRIPTOR_INDEX_MASK;
			if ((r.fields[1] & 0xffu) != 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (r.fields[1] & 0xffu) != 0u condition ignored (continuing)\n"); }
			if (descriptor_shape != 0u &&
			                     descriptor_shape != ShaderTextureResources::UNSIGNED_INTEGER_INDEX_TAG &&
			                     descriptor_shape != ShaderTextureResources::TWO_DIMENSIONAL_ARRAY_INDEX_TAG &&
			                     descriptor_shape != ShaderTextureResources::THREE_DIMENSIONAL_INDEX_TAG &&
			                     descriptor_shape != (ShaderTextureResources::UNSIGNED_INTEGER_INDEX_TAG |
			                                          ShaderTextureResources::TWO_DIMENSIONAL_ARRAY_INDEX_TAG) &&
			                     descriptor_shape != (ShaderTextureResources::UNSIGNED_INTEGER_INDEX_TAG |
			                                          ShaderTextureResources::THREE_DIMENSIONAL_INDEX_TAG)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: descriptor_shape != 0u && condition ignored (continuing)\n"); }
		} else
		{
			if (((gen5 ? r.Base40() : r.Base38()) >> 32u) != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ((gen5 ? r.Base40() : r.Base38()) >> 32u) != 0 condition ignored (continuing)\n"); }
		}
		if (bound_dump_spec != nullptr && std::sscanf(bound_dump_spec, "%ux%u", &bound_dump_width, &bound_dump_height) == 2 &&
		    bound_dump_width == static_cast<uint32_t>(width) && bound_dump_height == static_cast<uint32_t>(height))
		{
			KYTY_LOG_DEBUG(
			             "KYTY_DUMP_BOUND_SAMPLE addr=0x%012" PRIx64 " id=%" PRIu64 " type=%u format=%u layout=%u "
			             "index=%d descriptor=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
			             static_cast<uint64_t>(addr), tex->memory.unique_id, static_cast<unsigned>(tex->type),
			             static_cast<unsigned>(tex->format), static_cast<unsigned>(tex->layout),
			             (three_dimensional ? index_sampled_3d : (arrayed_2d ? index_sampled_array : index_sampled)) - 1, r.fields[0], r.fields[1], r.fields[2], r.fields[3],
			             r.fields[4], r.fields[5], r.fields[6], r.fields[7]);
		}
		(*sgprs)[0] = r.fields[0];
		(*sgprs)[1] = r.fields[1];
		(*sgprs)[2] = r.fields[2];
		(*sgprs)[3] = r.fields[3];
		(*sgprs)[4] = r.fields[4];
		(*sgprs)[5] = r.fields[5];
		(*sgprs)[6] = r.fields[6];
		(*sgprs)[7] = r.fields[7];

		(*sgprs) += 8;
	}

	const auto pad_descriptors = [](VulkanImage** images, int* views, int populated, int required, VulkanImage* padding_image,
	                                int padding_view)
	{
		EXIT_IF(populated < 0 || populated > required);
		if (populated == 0)
		{
			return;
		}
		EXIT_IF(padding_image == nullptr);
		for (int i = populated; i < required; ++i)
		{
			images[i] = padding_image;
			views[i]  = padding_view;
		}
	};
	pad_descriptors(images_sampled, images_sampled_view, index_sampled, textures.textures2d_sampled_num, sampled_2d_padding_image,
	                sampled_2d_padding_view);
	pad_descriptors(images_sampled_depth, images_sampled_depth_view, index_sampled_depth, textures.textures2d_sampled_depth_num,
	                sampled_2d_depth_padding_image, sampled_2d_depth_padding_view);
	pad_descriptors(images_sampled_array, images_sampled_array_view, index_sampled_array, textures.textures2d_array_sampled_num,
	                sampled_2d_array_padding_image, sampled_2d_array_padding_view);
	pad_descriptors(images_sampled_3d, images_sampled_3d_view, index_sampled_3d, textures.textures3d_sampled_num,
	                sampled_3d_padding_image, sampled_3d_padding_view);
	pad_descriptors(images_sampled_uint, images_sampled_uint_view, index_sampled_uint, textures.textures2d_sampled_num,
	                sampled_2d_uint_padding_image, sampled_2d_uint_padding_view);
	pad_descriptors(images_sampled_array_uint, images_sampled_array_uint_view, index_sampled_array_uint,
	                textures.textures2d_array_sampled_num, sampled_2d_array_uint_padding_image, sampled_2d_array_uint_padding_view);
	pad_descriptors(images_sampled_3d_uint, images_sampled_3d_uint_view, index_sampled_3d_uint, textures.textures3d_sampled_num,
	                sampled_3d_uint_padding_image, sampled_3d_uint_padding_view);
}

// A Vulkan border color is an integer or a floating-point value and must match the numeric type of
// the image whose texels it replaces. Samples read floating-point views and integer images are read
// by loads, so the border is an integer only when every image the shader pairs with this sampler is.
static bool SamplerBorderIsInteger(const ShaderTextureResources& textures, int sampler_index)
{
	bool paired   = false;
	bool floating = false;
	for (int i = 0; i < textures.textures_num; ++i)
	{
		const auto& descriptor = textures.desc[i];
		if (descriptor.usage != ShaderTextureUsage::ReadOnly ||
		    (descriptor.sampler_indices_mask & (1u << static_cast<uint32_t>(sampler_index))) == 0u)
		{
			continue;
		}
		const auto numeric = VulkanGen5ImageNumericType(descriptor.texture.Format());
		paired             = true;
		floating = floating || (numeric != GuestImageNumericType::UnsignedInteger && numeric != GuestImageNumericType::SignedInteger);
	}
	return paired && !floating;
}

static void PrepareSamplers(const ShaderSamplerResources& samplers, const ShaderTextureResources& textures,
                            uint64_t* sampler_ids, uint32_t** sgprs)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(sampler_ids == nullptr);
	EXIT_IF(sgprs == nullptr);
	EXIT_IF(*sgprs == nullptr);

	bool gen5 = Config::IsNextGen();

	for (int i = 0; i < samplers.samplers_num; i++)
	{
		auto       r                 = samplers.samplers[i];
		const bool allow_unnormalized = BindSamplerAllowsUnnormalized(textures, i);

		// EXIT_NOT_IMPLEMENTED(r.ClampX() != 0);
		// EXIT_NOT_IMPLEMENTED(r.ClampY() != 0);
		// EXIT_NOT_IMPLEMENTED(r.ClampZ() != 0);
		// EXIT_NOT_IMPLEMENTED(r.MaxAnisoRatio() != 0);
		// Pure normalized 2D SAMPLE_C uses a comparison sampler and SPIR-V Dref.
		// Mixed, arrayed, and unnormalized pairs remain regular/manual.
		// ForceUnormCoords is materialized in SamplerCache with Vulkan's
		// unnormalized-coordinate restrictions.
		// Vulkan exposes no anisotropic threshold; preserve filter mapping and MaxAnisoRatio.
		if (!gen5 && r.McCoordTrunc() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !gen5 && r.McCoordTrunc() != false condition ignored (continuing)\n"); }
		// ForceDegamma / SkipDegamma resolve to one effective host-sRGB choice
		// before TextureObject construction, so its cache identity selects the
		// matching immutable Vulkan image format.
		// Both flags are legal guest sampler state; do not EXIT on them.
		if (gen5 && r.PointPreclamp() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: gen5 && r.PointPreclamp() != false condition ignored (continuing)\n"); }
		if (gen5 && r.AnisoOverride() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: gen5 && r.AnisoOverride() != false condition ignored (continuing)\n"); }
		if (gen5 && r.BlendZeroPrt() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: gen5 && r.BlendZeroPrt() != false condition ignored (continuing)\n"); }
		if (r.AnisoBias() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.AnisoBias() != 0 condition ignored (continuing)\n"); }
		if (r.TruncCoord() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.TruncCoord() != false condition ignored (continuing)\n"); }
		if (r.DisableCubeWrap() != false) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.DisableCubeWrap() != false condition ignored (continuing)\n"); }
		if (r.FilterMode() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.FilterMode() != 0 condition ignored (continuing)\n"); }
		// EXIT_NOT_IMPLEMENTED(r.MinLod() != 0);
		// EXIT_NOT_IMPLEMENTED(r.MaxLod() != 4095);
		// PERF_MIP and PERF_Z are guest texture-unit performance hints. Vulkan
		// exposes no corresponding sampler state; sampling semantics are carried
		// by the filter, LOD and address fields handled below.
		// EXIT_NOT_IMPLEMENTED(r.LodBias() != 0);
		if (r.LodBiasSec() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.LodBiasSec() != 0 condition ignored (continuing)\n"); }
		// EXIT_NOT_IMPLEMENTED(r.XyMagFilter() != 1);
		// EXIT_NOT_IMPLEMENTED(r.XyMinFilter() != 1);
		// Vulkan has no separate Z texture filter in VkSampler; 2D sampled images
		// are controlled by XY min/mag and mip filtering below.
		// EXIT_NOT_IMPLEMENTED(r.MipFilter() != 0 && r.MipFilter() != 2);
		if (r.BorderColorPtr() != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.BorderColorPtr() != 0 condition ignored (continuing)\n"); }
		// Types 0 through 2 are fixed transparent-black, opaque-black, and
		// opaque-white values. SamplerCache translates those values directly to
		// Vulkan. Type 3 requires a guest border-color table, which is a distinct
		// resource contract and cannot be represented by a fixed VkBorderColor.
		if (r.BorderColorType() == 3) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.BorderColorType() == 3 condition ignored (continuing)\n"); }

		const bool comparison_eligible = ShaderSamplerDepthComparisonEligible(textures, samplers, i);
		const auto sampler_operation = State::ResolveSamplerBindingOperation(samplers.operations[i], comparison_eligible);
		sampler_ids[i] = g_render_ctx->GetSamplerCache()->GetSamplerId(r, sampler_operation, allow_unnormalized,
		                                                               BindSamplerUsesRCoordinate(textures, i),
		                                                               SamplerBorderIsInteger(textures, i));

		r.UpdateIndex(i);

		(*sgprs)[0] = r.fields[0];
		(*sgprs)[1] = r.fields[1];
		(*sgprs)[2] = r.fields[2];
		(*sgprs)[3] = r.fields[3];

		(*sgprs) += 4;
	}
}

static void PrepareGdsPointers(const ShaderGdsResources& gds_pointers, uint32_t** sgprs)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(sgprs == nullptr);
	EXIT_IF(*sgprs == nullptr);

	for (int i = 0; i < gds_pointers.pointers_num; i++)
	{
		auto r = gds_pointers.pointers[i];

		if (r.Size() != 4) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r.Size() != 4 condition ignored (continuing)\n"); }

		(*sgprs)[i] = r.field;
	}

	if (gds_pointers.pointers_num > 0)
	{
		(*sgprs) += static_cast<ptrdiff_t>(4 * ((gds_pointers.pointers_num - 1) / 4 + 1));
	}
}

static void PrepareDirectSgprs(const ShaderDirectSgprsResources& direct_sgprs, uint32_t** sgprs)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(sgprs == nullptr);
	EXIT_IF(*sgprs == nullptr);

	for (int i = 0; i < direct_sgprs.sgprs_num; i++)
	{
		auto r = direct_sgprs.sgprs[i];

		(*sgprs)[i] = r.field;
	}

	if (direct_sgprs.sgprs_num > 0)
	{
		(*sgprs) += static_cast<ptrdiff_t>(4 * ((direct_sgprs.sgprs_num - 1) / 4 + 1));
	}
}

// The storage slots ValidateUploadedStorageSeedCoverage reads its bounds from.
static uint64_t SeedCoverageBoundsSlots(const ShaderBindResources& bind, uint64_t mask, const ShaderStorageImageTileCoverage* coverage)
{
	uint64_t slots = 0;
	for (int i = 0; coverage != nullptr && i < bind.textures2D.textures_num && i < ShaderTextureResources::RES_MAX; ++i)
	{
		const int index = coverage[i].bounds_storage_buffer_index;
		if ((mask & (uint64_t {1} << static_cast<uint32_t>(i))) != 0u && coverage[i].origin_byte_offset >= 0 && index >= 0 &&
		    index < DescriptorCache::BUFFERS_MAX)
		{
			slots |= uint64_t {1} << static_cast<uint32_t>(index);
		}
	}
	return slots;
}

static uint64_t ValidateUploadedStorageSeedCoverage(CommandBuffer* buffer, const ShaderBindResources& bind,
                                                    VulkanBuffer* const* uploaded_buffers, uint64_t mask,
                                                    const ShaderStorageImageTileCoverage* coverage)
{
	if (coverage == nullptr)
	{
		return mask;
	}
	if (bind.textures2D.textures_num < 0 || bind.textures2D.textures_num > ShaderTextureResources::RES_MAX ||
	    bind.storage_buffers.buffers_num < 0 || bind.storage_buffers.buffers_num > DescriptorCache::BUFFERS_MAX)
	{
		return 0u;
	}
	for (int i = 0; i < bind.textures2D.textures_num; ++i)
	{
		const uint64_t bit = uint64_t {1} << static_cast<uint32_t>(i);
		if ((mask & bit) == 0u || coverage[i].origin_byte_offset < 0)
		{
			continue;
		}
		const int index = coverage[i].bounds_storage_buffer_index;
		if (index < 0 || index >= bind.storage_buffers.buffers_num || index >= DescriptorCache::BUFFERS_MAX)
		{
			mask &= ~bit;
			continue;
		}
		uint32_t origin_and_bounds[4] {};
		const auto& texture = bind.textures2D.desc[i].texture;
		// The proof must describe the immutable bytes actually bound for this
		// dispatch, even if guest memory changed after the eligibility snapshot.
		if (!buffer->ReadTransientSnapshotBuffer(uploaded_buffers[index], bind.storage_buffers.buffers[index].Base48(),
		                                          static_cast<uint32_t>(coverage[i].origin_byte_offset),
		                                          sizeof(origin_and_bounds), origin_and_bounds) ||
		    origin_and_bounds[0] != 0u || origin_and_bounds[1] != 0u ||
		    origin_and_bounds[2] != static_cast<uint32_t>(texture.Width5()) + 1u ||
		    origin_and_bounds[3] != static_cast<uint32_t>(texture.Height5()) + 1u)
		{
			mask &= ~bit;
		}
	}
	return mask;
}

static bool AnyResolutionScaledImage(VulkanImage* const* images, int count)
{
	for (int i = 0; i < count; i++)
	{
		if (images[i] != nullptr && images[i]->IsResolutionScaled())
		{
			return true;
		}
	}
	return false;
}

// Under the RenderTargets scope a scaled image may only be sampled with
// normalized coordinates by a stage that never addresses host texels; storage
// views and unnormalized samplers would read or write host texels as guest ones.
static bool ScaledSamplingRefused(ScaledImageReadAccess access, const ShaderSamplerResources& samplers)
{
	if (access != ScaledImageReadAccess::NormalizedSampling)
	{
		return true;
	}
	for (int i = 0; i < samplers.samplers_num; i++)
	{
		if (samplers.samplers[i].ForceUnormCoords())
		{
			return true;
		}
	}
	return false;
}

// Render targets are demoted where they are bound; any scaled image left here
// has no demotion path.
static void RequireScaledImageReads(ScaledImageReadAccess access, const ShaderSamplerResources& samplers, DescriptorCache::Stage stage,
                                    std::initializer_list<VulkanImage* const*> sampled, VulkanImage* const* storage)
{
	if (AnyResolutionScaledImage(storage, DescriptorCache::TEXTURES_STORAGE_MAX))
	{
		EXIT("storage access to a resolution-scaled image: stage=%u\n", static_cast<unsigned>(stage));
	}
	bool sampled_scaled = false;
	for (auto* images: sampled)
	{
		sampled_scaled = sampled_scaled || AnyResolutionScaledImage(images, DescriptorCache::TEXTURES_SAMPLED_MAX);
	}
	if (sampled_scaled && ScaledSamplingRefused(access, samplers))
	{
		EXIT("shader stage %u reads guest texels of a resolution-scaled image\n", static_cast<unsigned>(stage));
	}
}

// Texture-stage reuse. A bind whose texture and sampler words, seed-skip mask, attached
// depth, pass colour and sampling refusal equal an earlier bind's in the same command buffer and
// submission gets that bind's images, views and SGPR words, when the earlier bind recorded no side
// work, every object it resolved was a cached reuse, and since then no object entered or left a
// heap, no guest byte range changed and the materialization cache dropped nothing.
// The reuse repeats the cached-object uses and the image reads of the earlier bind, and the depth
// slice array reads and storage CPU-write merges it made, which record nothing while they still hold.
// A bind that looked for a newer storage prefix of an array is reused only while no storage image
// was written since.
class TextureStageReuse
{
public:
	static constexpr int IMAGE_ARRAYS = 8;

	struct Bind
	{
		const ShaderTextureResources* textures               = nullptr;
		const ShaderSamplerResources* samplers               = nullptr;
		uint64_t                      seed_skip_mask         = 0;
		const VulkanImage*            stencil_attached_depth = nullptr;
		const RenderColorInfo*        pass_color             = nullptr;
		bool                          scaled_sampling_refused = false;
		DescriptorCache::Stage        stage                  = DescriptorCache::Stage::Vertex;
		VulkanImage**                 images[IMAGE_ARRAYS]   = {};
		int*                          views[IMAGE_ARRAYS]    = {};
	};

	[[nodiscard]] bool Replay(uint64_t submit_id, CommandBuffer* buffer, const Bind& bind, uint32_t** sgprs);
	void Store(uint64_t submit_id, CommandBuffer* buffer, const Bind& bind, const uint32_t* sgprs_begin, const uint32_t* sgprs_end,
	           const TextureStageEffects& effects, const GpuMemoryCachedUseCapture& capture);

private:
	static constexpr int ENTRIES       = 64;
	static constexpr int BINDINGS_MAX  = ShaderTextureResources::RES_MAX;
	static constexpr int SGPRS_MAX     = ShaderTextureResources::RES_MAX * 8;

	struct Binding
	{
		int          array = 0;
		int          slot  = 0;
		VulkanImage* image = nullptr;
		int          view  = 0;
	};

	struct Entry
	{
		bool                      valid = false;
		uint64_t                  fingerprint = 0;
		ShaderTextureResources    textures;
		ShaderSamplerResources    samplers;
		uint64_t                  seed_skip_mask = 0;
		const VulkanImage*        stencil_attached_depth = nullptr;
		RenderColorInfo           pass_color {};
		bool                      has_pass_color = false;
		bool                      scaled_sampling_refused = false;
		DescriptorCache::Stage    stage = DescriptorCache::Stage::Vertex;
		bool                      checks_storage_prefix = false;
		uint64_t                  storage_write_generation = 0;
		TextureStageEffects::DepthSliceArrayRead slice_arrays[TextureStageEffects::SLICE_ARRAYS_MAX] {};
		int                       slice_arrays_num = 0;
		StorageTextureVulkanImage* cpu_write_merges[TextureStageEffects::CPU_WRITE_MERGES_MAX] {};
		int                       cpu_write_merges_num = 0;
		const CommandBuffer*      buffer = nullptr;
		uint64_t                  submit_id = 0;
		SubmissionId              submission {};
		Binding                   bindings[BINDINGS_MAX];
		int                       bindings_num = 0;
		uint32_t                  sgprs[SGPRS_MAX] {};
		int                       sgprs_num = 0;
		VulkanImage*              reads[ShaderTextureResources::RES_MAX] {};
		int                       reads_num = 0;
		GpuMemoryCachedUseCapture capture;
	};

	static uint64_t Fingerprint(const CommandBuffer* buffer, const Bind& bind);
	static bool     SameInputs(const Entry& e, const Bind& bind);

	std::unique_ptr<Entry[]> m_entries;
};

uint64_t TextureStageReuse::Fingerprint(const CommandBuffer* buffer, const Bind& bind)
{
	const auto& t = *bind.textures;
	const int   n = std::clamp(t.textures_num, 0, 2);
	uint64_t    h = (static_cast<uint64_t>(t.textures_num) << 32u) ^ (static_cast<uint64_t>(bind.samplers->samplers_num) << 8u) ^
	             static_cast<uint64_t>(bind.stage) ^ reinterpret_cast<uintptr_t>(buffer);
	const auto* bytes = reinterpret_cast<const uint8_t*>(t.desc);
	for (size_t i = 0; i + 8 <= sizeof(t.desc[0]) * static_cast<size_t>(n); i += 8)
	{
		uint64_t w = 0;
		std::memcpy(&w, bytes + i, 8);
		h = (h ^ w) * 0x9E3779B97F4A7C15ull;
		h ^= h >> 29u;
	}
	return h;
}

bool TextureStageReuse::SameInputs(const Entry& e, const Bind& bind)
{
	static_assert(std::is_trivially_copyable_v<ShaderTextureResources> && std::is_trivially_copyable_v<ShaderSamplerResources> &&
	              std::is_trivially_copyable_v<RenderColorInfo>);
	return e.stage == bind.stage && e.seed_skip_mask == bind.seed_skip_mask && e.stencil_attached_depth == bind.stencil_attached_depth &&
	       e.scaled_sampling_refused == bind.scaled_sampling_refused && e.has_pass_color == (bind.pass_color != nullptr) &&
	       (bind.pass_color == nullptr || std::memcmp(&e.pass_color, bind.pass_color, sizeof(e.pass_color)) == 0) &&
	       std::memcmp(&e.textures, bind.textures, sizeof(e.textures)) == 0 &&
	       std::memcmp(&e.samplers, bind.samplers, sizeof(e.samplers)) == 0;
}

bool TextureStageReuse::Replay(uint64_t submit_id, CommandBuffer* buffer, const Bind& bind, uint32_t** sgprs)
{
	if (m_entries == nullptr)
	{
		return false;
	}
	const uint64_t fingerprint = Fingerprint(buffer, bind);
	auto&          e           = m_entries[fingerprint % ENTRIES];
	SubmissionId   submission {};
	if (!e.valid || e.fingerprint != fingerprint || e.buffer != buffer || e.submit_id != submit_id ||
	    !buffer->GetSubmissionId(&submission) || !(submission == e.submission) || !SameInputs(e, bind) ||
	    (e.checks_storage_prefix && e.storage_write_generation != g_storage_write_generation.load(std::memory_order_relaxed)))
	{
		return false;
	}
	// The recorded depth images are only valid while the object graph is unchanged.
	if ((e.slice_arrays_num > 0 || e.cpu_write_merges_num > 0) && e.capture.graph_generation != GpuMemoryObjectGraphGeneration())
	{
		e.valid = false;
		return false;
	}
	for (int i = 0; i < e.cpu_write_merges_num; i++)
	{
		StorageTextureMergeCpuWrites(buffer, e.cpu_write_merges[i]);
	}
	for (int i = 0; i < e.slice_arrays_num; i++)
	{
		const auto& r = e.slice_arrays[i];
		if (GraphicsRenderDepthSliceArray(buffer, r.first, r.addr, r.slice_size, r.width, r.height, r.layers, r.fmt, r.pitch,
		                                  r.plain_guest_depth) != r.array)
		{
			e.valid = false;
			return false;
		}
	}
	if (!GpuMemoryRepeatCachedUses(submit_id, buffer, e.capture))
	{
		e.valid = false;
		return false;
	}
	for (int i = 0; i < e.bindings_num; i++)
	{
		const auto& b              = e.bindings[i];
		bind.images[b.array][b.slot] = b.image;
		bind.views[b.array][b.slot]  = b.view;
	}
	std::memcpy(*sgprs, e.sgprs, sizeof(uint32_t) * static_cast<size_t>(e.sgprs_num));
	*sgprs += e.sgprs_num;
	for (int i = 0; i < e.reads_num; i++)
	{
		buffer->ReadImage(e.reads[i]);
	}
	return true;
}

void TextureStageReuse::Store(uint64_t submit_id, CommandBuffer* buffer, const Bind& bind, const uint32_t* sgprs_begin,
                              const uint32_t* sgprs_end, const TextureStageEffects& effects, const GpuMemoryCachedUseCapture& capture)
{
	const auto sgprs_num = sgprs_end - sgprs_begin;
	SubmissionId submission {};
	if (effects.side_work || effects.reads_num > ShaderTextureResources::RES_MAX || !capture.AllCached() || sgprs_num < 0 ||
	    sgprs_num > SGPRS_MAX || !buffer->GetSubmissionId(&submission))
	{
		return;
	}
	if (m_entries == nullptr)
	{
		m_entries = std::make_unique<Entry[]>(ENTRIES);
	}
	const uint64_t fingerprint = Fingerprint(buffer, bind);
	auto&          e           = m_entries[fingerprint % ENTRIES];
	e.valid                    = false;
	e.bindings_num             = 0;
	for (int a = 0; a < IMAGE_ARRAYS; a++)
	{
		for (int slot = 0; slot < ShaderTextureResources::RES_MAX; slot++)
		{
			if (bind.images[a][slot] == nullptr)
			{
				continue;
			}
			if (e.bindings_num == BINDINGS_MAX)
			{
				return;
			}
			e.bindings[e.bindings_num++] = {a, slot, bind.images[a][slot], bind.views[a][slot]};
		}
	}
	e.fingerprint             = fingerprint;
	std::memcpy(&e.textures, bind.textures, sizeof(e.textures));
	std::memcpy(&e.samplers, bind.samplers, sizeof(e.samplers));
	e.seed_skip_mask          = bind.seed_skip_mask;
	e.stencil_attached_depth  = bind.stencil_attached_depth;
	e.has_pass_color          = bind.pass_color != nullptr;
	if (e.has_pass_color)
	{
		std::memcpy(&e.pass_color, bind.pass_color, sizeof(e.pass_color));
	}
	e.scaled_sampling_refused = bind.scaled_sampling_refused;
	e.stage                   = bind.stage;
	e.checks_storage_prefix   = effects.checks_storage_prefix;
	e.storage_write_generation = g_storage_write_generation.load(std::memory_order_relaxed);
	std::copy(effects.slice_arrays, effects.slice_arrays + effects.slice_arrays_num, e.slice_arrays);
	e.slice_arrays_num = effects.slice_arrays_num;
	std::copy(effects.cpu_write_merges, effects.cpu_write_merges + effects.cpu_write_merges_num, e.cpu_write_merges);
	e.cpu_write_merges_num = effects.cpu_write_merges_num;
	e.buffer                  = buffer;
	e.submit_id               = submit_id;
	e.submission              = submission;
	std::memcpy(e.sgprs, sgprs_begin, sizeof(uint32_t) * static_cast<size_t>(sgprs_num));
	e.sgprs_num = static_cast<int>(sgprs_num);
	std::copy(effects.reads, effects.reads + effects.reads_num, e.reads);
	e.reads_num = effects.reads_num;
	e.capture   = capture;
	e.valid     = true;
}


// Opt-in texture diagnostics inside PrepareTextures log or dump per call, so they disable reuse.
static bool TextureStageDiagnosticsRequested()
{
	static const bool requested = std::getenv("KYTY_SAMPLE_BIND_METADATA_LOG") != nullptr ||
	                              std::getenv("KYTY_SAMPLE_BIND_CATALOG") != nullptr || std::getenv("KYTY_DUMP_TEXTURE_BIND") != nullptr ||
	                              std::getenv("KYTY_DUMP_BOUND_SAMPLE") != nullptr || std::getenv("KYTY_DUMP_VIDEO_BIND") != nullptr;
	return requested;
}

void BindDescriptors(uint64_t submit_id, CommandBuffer* buffer, VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout,
                     const ShaderBindResources& bind, VkShaderStageFlags vk_stage, DescriptorCache::Stage stage,
                     uint64_t storage_seed_skip_mask, const DrawMaterialTraceContext* material_trace, uint64_t shader_checksum,
                     const VulkanImage* stencil_attached_depth, const ShaderStorageImageTileCoverage* storage_seed_coverage,
                     const GuestDeviceAddressTable* device_address_table, ScaledImageReadAccess scaled_image_reads,
                     const RenderColorInfo* pass_color)
{
	KYTY_PROFILER_FUNCTION();
	InvalidateComputeColorFills(bind);
	DrawMaterialTraceSession trace_session = BeginDrawMaterialTrace(material_trace);
	if (trace_session.trace_rt_lifetime && material_trace != nullptr)
	{
		TraceRenderTargetLifetimeArm(*material_trace, trace_session.ordinal);
	}

	VulkanImage* bindless_storage_images[DescriptorCache::TEXTURES_STORAGE_MAX] = {};
	int          bindless_storage_images_num                                    = 0;

	if (bind.push_constant_size > 0)
	{
		const bool record_draw_timing = pipeline_bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
		EXIT_IF(!bind.vsharp_uniform_buffer && bind.push_constant_size > DescriptorCache::PUSH_CONSTANTS_MAX * 4);
		EXIT_IF(bind.push_constant_size > DescriptorCache::METADATA_DWORDS_MAX * 4 || (bind.push_constant_size % 16u) != 0u);
		if (bind.storage_buffers.buffers_num > DescriptorCache::BUFFERS_MAX) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bind.storage_buffers.buffers_num > DescriptorCache::BUFFERS_MAX condition ignored (continuing)\n"); }
		if (
		    (bind.textures2D.textures2d_storage_num > DescriptorCache::TEXTURES_STORAGE_MAX) ||
		    (bind.textures2D.textures2d_sampled_num + bind.textures2D.textures2d_sampled_depth_num +
		     bind.textures2D.textures2d_array_sampled_num + bind.textures2D.textures3d_sampled_num >
		     DescriptorCache::TEXTURES_SAMPLED_MAX)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (bind.textures2D.textures2d_storage_num > DescriptorCache::TEXTURES_STORAGE_MAX) condition ignored (continuing)\n"); }
		if (bind.textures2D.textures2d_storage_num + bind.textures2D.textures2d_sampled_num +
		                         bind.textures2D.textures2d_sampled_depth_num + bind.textures2D.textures2d_array_sampled_num +
		                         bind.textures2D.textures3d_sampled_num !=
		                     bind.textures2D.textures_num) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bind.textures2D.textures2d_storage_num + bind.textures2D.textures2d_sampled_num  condition ignored (continuing)\n"); }
		if (bind.samplers.samplers_num > DescriptorCache::SAMPLERS_MAX) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bind.samplers.samplers_num > DescriptorCache::SAMPLERS_MAX condition ignored (continuing)\n"); }

		bool need_descriptor = false;
		VulkanBuffer* storage_buffers[DescriptorCache::BUFFERS_MAX] = {};
		VulkanImage*  textures2d_sampled[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures2d_sampled_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures2d_sampled_depth[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures2d_sampled_depth_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures2d_array_sampled[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures2d_array_sampled_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures3d_sampled[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures3d_sampled_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures2d_sampled_uint[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures2d_sampled_uint_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures2d_array_sampled_uint[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures2d_array_sampled_uint_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures3d_sampled_uint[DescriptorCache::TEXTURES_SAMPLED_MAX] = {};
		int           textures3d_sampled_uint_view[DescriptorCache::TEXTURES_SAMPLED_MAX];
		VulkanImage*  textures2d_storage[DescriptorCache::TEXTURES_STORAGE_MAX] = {};
		int           textures2d_storage_view[DescriptorCache::TEXTURES_STORAGE_MAX];
		uint64_t      samplers[DescriptorCache::SAMPLERS_MAX];
		// Only the first push_constant_size bytes are written and read; zero just those.
		uint32_t      sgprs[DescriptorCache::METADATA_DWORDS_MAX];
		std::memset(sgprs, 0, bind.push_constant_size);

		uint32_t* sgprs_ptr = sgprs;

		VulkanBuffer* gds_buffer    = nullptr;
		VulkanBuffer* vsharp_buffer = nullptr;

		if (bind.storage_buffers.buffers_num > 0)
		{
			const auto stage_start = BindingStageClock::now();
			PrepareStorageBuffers(submit_id, buffer, vk_stage, bind, storage_buffers, &sgprs_ptr, shader_checksum,
			                      SeedCoverageBoundsSlots(bind, storage_seed_skip_mask, storage_seed_coverage));
			if (record_draw_timing) { DebugStatsRecordDrawDescriptorStorage(BindingStageElapsedNs(stage_start)); }
			need_descriptor = true;
		}
		if (bind.textures2D.textures_num > 0)
		{
			const auto stage_start = BindingStageClock::now();
			storage_seed_skip_mask = ValidateUploadedStorageSeedCoverage(buffer, bind, storage_buffers,
			                                                             storage_seed_skip_mask, storage_seed_coverage);
			const bool              scaled_sampling_refused = ScaledSamplingRefused(scaled_image_reads, bind.samplers);
			TextureStageReuse::Bind reuse_bind {&bind.textures2D, &bind.samplers, storage_seed_skip_mask, stencil_attached_depth,
			                                    pass_color, scaled_sampling_refused, stage,
			                                    {textures2d_sampled, textures2d_sampled_depth, textures2d_array_sampled, textures3d_sampled,
			                                     textures2d_sampled_uint, textures2d_array_sampled_uint, textures3d_sampled_uint,
			                                     textures2d_storage},
			                                    {textures2d_sampled_view, textures2d_sampled_depth_view, textures2d_array_sampled_view,
			                                     textures3d_sampled_view, textures2d_sampled_uint_view, textures2d_array_sampled_uint_view,
			                                     textures3d_sampled_uint_view, textures2d_storage_view}};
			thread_local TextureStageReuse texture_stage_reuse;
			// An engaged material or render-target trace records per call inside PrepareTextures.
			const bool reusable = stage != DescriptorCache::Stage::Compute && trace_session.draw == nullptr &&
			                      !trace_session.trace_rt_lifetime && !TextureStageDiagnosticsRequested();
			if (!reusable || !texture_stage_reuse.Replay(submit_id, buffer, reuse_bind, &sgprs_ptr))
			{
				TextureStageEffects       effects;
				GpuMemoryCachedUseCapture capture;
				uint32_t* const           sgprs_begin  = sgprs_ptr;
				if (reusable)
				{
					GpuMemoryBeginCachedUseCapture(&capture);
				}
				PrepareTextures(submit_id, buffer, bind.textures2D, bind.samplers, textures2d_sampled, textures2d_storage,
				                textures2d_sampled_view, textures2d_sampled_depth, textures2d_sampled_depth_view,
				                textures2d_array_sampled, textures2d_array_sampled_view, textures3d_sampled,
				                textures3d_sampled_view, textures2d_sampled_uint, textures2d_sampled_uint_view,
				                textures2d_array_sampled_uint, textures2d_array_sampled_uint_view, textures3d_sampled_uint,
				                textures3d_sampled_uint_view, textures2d_storage_view, storage_seed_skip_mask, &sgprs_ptr,
				                &trace_session, stencil_attached_depth, scaled_sampling_refused, pass_color,
				                stage == DescriptorCache::Stage::Compute, &effects);
				if (reusable)
				{
					GpuMemoryEndCachedUseCapture();
					texture_stage_reuse.Store(submit_id, buffer, reuse_bind, sgprs_begin, sgprs_ptr, effects, capture);
				}
			}
			if (Config::GetRenderResolutionScope() == Config::RenderResolutionScope::RenderTargets)
			{
				RequireScaledImageReads(scaled_image_reads, bind.samplers, stage,
				                        {textures2d_sampled, textures2d_sampled_depth, textures2d_array_sampled, textures3d_sampled,
				                         textures2d_sampled_uint, textures2d_array_sampled_uint, textures3d_sampled_uint},
				                        textures2d_storage);
			}
			if (record_draw_timing) { DebugStatsRecordDrawDescriptorTexture(BindingStageElapsedNs(stage_start)); }
			need_descriptor = true;
		}
		if (bind.samplers.samplers_num > 0)
		{
			const auto stage_start = BindingStageClock::now();
			PrepareSamplers(bind.samplers, bind.textures2D, samplers, &sgprs_ptr);
			if (record_draw_timing) { DebugStatsRecordDrawDescriptorSampler(BindingStageElapsedNs(stage_start)); }
			need_descriptor = true;
		}
		const auto finalize_start = BindingStageClock::now();
		if (bind.gds_pointers.pointers_num > 0)
		{
			PrepareGdsPointers(bind.gds_pointers, &sgprs_ptr);
		}
		if (ShaderGdsBufferBound(bind.gds_pointers))
		{
			gds_buffer      = g_render_ctx->GetGdsBuffer()->GetBuffer(g_render_ctx->GetGraphicCtx(), buffer);
			need_descriptor = true;
		}
		if (bind.direct_sgprs.sgprs_num > 0)
		{
			PrepareDirectSgprs(bind.direct_sgprs, &sgprs_ptr);
		}
		// Loads from the program's inline tables translate through the window
		// resolved here against the same table the device block publishes.
		uint64_t program_window_device = 0;
		uint32_t program_window_bytes  = 0;
		if (bind.device_address_used)
		{
			EXIT_IF(device_address_table == nullptr || device_address_table->address == 0);
			EXIT_IF(static_cast<uint32_t>(sgprs_ptr - sgprs) != bind.device_address_offset_dw);
			if (bind.program_base_used)
			{
				GuestDeviceAddressWindow(*device_address_table, bind.program_base, &program_window_device, &program_window_bytes);
			}
			sgprs_ptr[0] = static_cast<uint32_t>(device_address_table->address);
			sgprs_ptr[1] = static_cast<uint32_t>(device_address_table->address >> 32u);
			sgprs_ptr[2] = device_address_table->entry_count;
			sgprs_ptr[3] = program_window_bytes;
			sgprs_ptr += 4;
			if (bind.device_store_used)
			{
				EXIT_IF(device_address_table->store_report == 0);
				sgprs_ptr[0] = static_cast<uint32_t>(device_address_table->store_report);
				sgprs_ptr[1] = static_cast<uint32_t>(device_address_table->store_report >> 32u);
				sgprs_ptr[2] = 0;
				sgprs_ptr[3] = 0;
				sgprs_ptr += 4;
			}
		}
		if (bind.thread_limits_used)
		{
			EXIT_IF(static_cast<uint32_t>(sgprs_ptr - sgprs) != bind.thread_limits_offset_dw);
			sgprs_ptr[0] = bind.thread_limits[0];
			sgprs_ptr[1] = bind.thread_limits[1];
			sgprs_ptr[2] = bind.thread_limits[2];
			sgprs_ptr[3] = 0;
			sgprs_ptr += 4;
		}
		if (bind.geometry_used)
		{
			EXIT_IF(static_cast<uint32_t>(sgprs_ptr - sgprs) != bind.geometry_offset_dw);
			std::memcpy(sgprs_ptr, bind.geometry_block, sizeof(bind.geometry_block));
			sgprs_ptr += 8;
		}
		if (bind.program_base_used)
		{
			EXIT_IF(static_cast<uint32_t>(sgprs_ptr - sgprs) != bind.program_base_offset_dw);
			EXIT_IF(!ShaderWriteProgramBaseMetadata(bind, program_window_device, sgprs, DescriptorCache::METADATA_DWORDS_MAX));
			sgprs_ptr += 4;
		}

		EXIT_IF(bind.push_constant_size != (sgprs_ptr - sgprs) * 4);
		if (bind.vsharp_uniform_buffer)
		{
			// Spill path for push constants > PORTABLE_PUSH_CONSTANT_BYTES. Must
			// produce a real VkBuffer; DescriptorCache EXIT_IFs on null vsharp.
			vsharp_buffer = buffer->UploadTransientBuffer(sgprs, bind.push_constant_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
			if (vsharp_buffer == nullptr)
			{
				// Transient pool exhausted even after larger-entry reuse. Prefer a
				// second attempt with STORAGE|UNIFORM so a free multi-usage slab can
				// serve (still host-visible). If that also fails, hard-fail with size
				// so the next session can raise MaxEntries rather than null-deref.
				vsharp_buffer = buffer->UploadTransientBuffer(sgprs, bind.push_constant_size,
				                                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
			}
			if (vsharp_buffer == nullptr)
			{
				EXIT("vsharp uniform spill failed: push_constant_size=%u (transient pool exhausted)\n", bind.push_constant_size);
			}
			need_descriptor = true;
		}

		if (bind.textures2D.textures_num > 0)
		{
			for (int i = 0; i < bind.textures2D.textures2d_storage_num; i++)
			{
				const auto* storage_image = textures2d_storage[i];
				EXIT_IF(storage_image == nullptr);
				if ((storage_image->usage & VK_IMAGE_USAGE_STORAGE_BIT) == 0)
				{
					EXIT("storage image binding requires VK_IMAGE_USAGE_STORAGE_BIT: index=%d image_id=%" PRIu64
					     " type=%u format=%u usage=0x%08x layout=%u\n",
					     i, storage_image->memory.unique_id, static_cast<uint32_t>(storage_image->type),
					     static_cast<uint32_t>(storage_image->format), static_cast<uint32_t>(storage_image->usage),
					     static_cast<uint32_t>(storage_image->layout));
				}
			}

			const auto validate_sampled_storage_aliases = [](VulkanImage* const* sampled_images, int sampled_count,
			                                                 VulkanImage* const* storage_images, int storage_count,
			                                                 const char* sampled_kind)
			{
				for (int storage_index = 0; storage_index < storage_count; storage_index++)
				{
					const auto* storage_image = storage_images[storage_index];
					for (int sampled_index = 0; sampled_index < sampled_count; sampled_index++)
					{
						const auto* sampled_image = sampled_images[sampled_index];
						if (sampled_image == nullptr)
						{
							continue;
						}
						if (sampled_image == storage_image || sampled_image->image == storage_image->image)
						{
							// Color aliases are handled: both descriptors declare
							// GENERAL (see IsStorageAliasedSampledImage) and the
							// storage barrier leaves the image there. Only the
							// depth-stencil alias class stays a hard error.
							if (sampled_image->type == VulkanImageType::DepthStencil)
							{
								EXIT("depth image cannot be sampled and bound as storage in the same descriptor bind: "
								     "storage_index=%d sampled_kind=%s sampled_index=%d image_id=%" PRIu64 "\n",
								     storage_index, sampled_kind, sampled_index, storage_image->memory.unique_id);
							}
							continue;
						}
					}
				}
			};
			validate_sampled_storage_aliases(textures2d_sampled, DescriptorCache::TEXTURES_SAMPLED_MAX, textures2d_storage,
			                                    bind.textures2D.textures2d_storage_num, "2d");
			validate_sampled_storage_aliases(textures2d_sampled_depth, DescriptorCache::TEXTURES_SAMPLED_MAX, textures2d_storage,
			                                    bind.textures2D.textures2d_storage_num, "2d_depth");
			validate_sampled_storage_aliases(textures2d_array_sampled, DescriptorCache::TEXTURES_SAMPLED_MAX, textures2d_storage,
			                                    bind.textures2D.textures2d_storage_num, "2d_array");
			validate_sampled_storage_aliases(textures3d_sampled, DescriptorCache::TEXTURES_SAMPLED_MAX, textures2d_storage,
			                                    bind.textures2D.textures2d_storage_num, "3d");
			validate_sampled_storage_aliases(textures2d_sampled_uint, DescriptorCache::TEXTURES_SAMPLED_MAX,
			                                    textures2d_storage, bind.textures2D.textures2d_storage_num, "2d_uint");
			validate_sampled_storage_aliases(textures2d_array_sampled_uint, DescriptorCache::TEXTURES_SAMPLED_MAX,
			                                    textures2d_storage, bind.textures2D.textures2d_storage_num, "2d_array_uint");
			validate_sampled_storage_aliases(textures3d_sampled_uint, DescriptorCache::TEXTURES_SAMPLED_MAX,
			                                    textures2d_storage, bind.textures2D.textures2d_storage_num, "3d_uint");

			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "2d", textures2d_sampled,
			                                                  textures2d_sampled_view,
			                                                  bind.textures2D.textures2d_sampled_num);
			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "2d_depth", textures2d_sampled_depth,
			                                                  textures2d_sampled_depth_view,
			                                                  bind.textures2D.textures2d_sampled_depth_num);
			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "2d_array", textures2d_array_sampled,
			                                                  textures2d_array_sampled_view,
			                                                  bind.textures2D.textures2d_array_sampled_num);
			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "3d", textures3d_sampled,
			                                                  textures3d_sampled_view,
			                                                  bind.textures2D.textures3d_sampled_num);
			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "2d_uint", textures2d_sampled_uint,
			                                                  textures2d_sampled_uint_view,
			                                                  bind.textures2D.textures2d_sampled_uint_num);
			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "2d_array_uint",
			                                                  textures2d_array_sampled_uint,
			                                                  textures2d_array_sampled_uint_view,
			                                                  bind.textures2D.textures2d_array_sampled_uint_num);
			TraceRenderTargetLifetimeSampleAttachmentAliases(trace_session.context, "3d_uint", textures3d_sampled_uint,
			                                                  textures3d_sampled_uint_view,
			                                                  bind.textures2D.textures3d_sampled_uint_num);

			const auto transition_sampled_images = [buffer](VulkanImage** images, int count)
			{
				for (int i = 0; i < count; i++)
				{
					if (images[i] == nullptr)
					{
						continue;
					}
					if (images[i]->type == VulkanImageType::DepthStencil)
					{
						GraphicsRenderDepthStencilBarrier(buffer, images[i]);
					} else if (images[i]->type == VulkanImageType::RenderTexture || images[i]->type == VulkanImageType::VideoOut ||
					           images[i]->type == VulkanImageType::StorageTexture)
					{
						// Storage images written by compute also need SHADER_READ before sampling.
						GraphicsRenderRenderTextureBarrier(buffer, images[i]);
					}
				}
			};
			transition_sampled_images(textures2d_sampled, bind.textures2D.textures2d_sampled_num);
			transition_sampled_images(textures2d_sampled_depth, bind.textures2D.textures2d_sampled_depth_num);
			transition_sampled_images(textures2d_array_sampled, bind.textures2D.textures2d_array_sampled_num);
			transition_sampled_images(textures3d_sampled, bind.textures2D.textures3d_sampled_num);
			transition_sampled_images(textures2d_sampled_uint, bind.textures2D.textures2d_sampled_uint_num);
			transition_sampled_images(textures2d_array_sampled_uint, bind.textures2D.textures2d_array_sampled_uint_num);
			transition_sampled_images(textures3d_sampled_uint, bind.textures2D.textures3d_sampled_uint_num);
			for (int i = 0; i < bind.textures2D.textures2d_storage_num; i++)
			{
				auto* storage_image = textures2d_storage[i];
				const auto old_layout = storage_image->layout;
				GraphicsRenderStorageImageBarrier(buffer, storage_image);
				static const bool dump_storage_image = std::getenv("KYTY_DUMP_STORAGE_IMAGE") != nullptr;
				if (dump_storage_image)
				{
					static std::atomic_uint storage_image_logs {0};
					const unsigned         ordinal = storage_image_logs.fetch_add(1, std::memory_order_relaxed);
					if (ordinal < 256u)
					{
						KYTY_LOG_DEBUG(
						             "KYTY_DUMP_STORAGE_IMAGE ordinal=%u stage=%d index=%d host_id=%" PRIu64
						             " host_type=%u vk_format=%u vk_usage=0x%08x old_layout=%u new_layout=%u\n",
						             ordinal, static_cast<int>(stage), i, storage_image->memory.unique_id,
						             static_cast<uint32_t>(storage_image->type), static_cast<uint32_t>(storage_image->format),
						             static_cast<uint32_t>(storage_image->usage), static_cast<uint32_t>(old_layout),
						             static_cast<uint32_t>(storage_image->layout));
					}
				}
			}
		}

		// After the barriers above: a geometry pass is placed here (see CommandBuffer::BeginGeometryPass).
		auto* commands = buffer->DeferredState(buffer->StateTarget());
		if (need_descriptor)
		{
			auto* descriptor_set = g_render_ctx->GetDescriptorCache()->GetDescriptor(
			    buffer, stage, storage_buffers, textures2d_sampled, textures2d_sampled_view, textures2d_sampled_depth,
			    textures2d_sampled_depth_view, textures2d_array_sampled,
			    textures2d_array_sampled_view, textures3d_sampled, textures3d_sampled_view, textures2d_sampled_uint,
			    textures2d_sampled_uint_view, textures2d_array_sampled_uint, textures2d_array_sampled_uint_view,
			    textures3d_sampled_uint, textures3d_sampled_uint_view, textures2d_storage,
			    textures2d_storage_view, samplers, &gds_buffer, vsharp_buffer, bind);

			EXIT_IF(descriptor_set == nullptr);

			commands->BindDescriptorSet(pipeline_bind_point, layout, bind.descriptor_set_slot, descriptor_set->set);
		}
		if (!bind.vsharp_uniform_buffer)
		{
			commands->PushConstants(layout, vk_stage, bind.push_constant_offset, bind.push_constant_size, sgprs);
		}
		if (bind.bindless_heap.used && bind.textures2D.textures2d_storage_num > 0)
		{
			bindless_storage_images_num = std::min(bind.textures2D.textures2d_storage_num, DescriptorCache::TEXTURES_STORAGE_MAX);
			std::copy(textures2d_storage, textures2d_storage + bindless_storage_images_num, bindless_storage_images);
		}
		if (record_draw_timing) { DebugStatsRecordDrawDescriptorFinalize(BindingStageElapsedNs(finalize_start)); }
	}
	if (bind.bindless_heap.used)
	{
		g_render_ctx->GetBindlessHeapCache()->PrepareAndBind(submit_id, buffer, pipeline_bind_point, layout, bind, stencil_attached_depth,
		                                                     pass_color, bindless_storage_images, bindless_storage_images_num);
	}
	EmitDrawMaterialTrace(submit_id, trace_session, &bind);
}

static PFN_vkCmdSetColorWriteEnableEXT ColorWriteEnableFunc(GraphicContext* ctx)
{
	EXIT_IF(ctx == nullptr);
	EXIT_IF(ctx->instance == nullptr);

	static auto func =
	    reinterpret_cast<PFN_vkCmdSetColorWriteEnableEXT>(vkGetInstanceProcAddr(ctx->instance, "vkCmdSetColorWriteEnableEXT"));
	return func;
}

void SetDynamicParams(CommandBuffer* buffer, VkCommandBuffer vk_buffer, VulkanPipeline* pipeline)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(buffer == nullptr);
	auto* commands = buffer->DeferredState(vk_buffer);

	EXIT_IF(pipeline == nullptr);
	EXIT_IF(pipeline->static_params == nullptr);
	EXIT_IF(pipeline->dynamic_params == nullptr);

	if (pipeline->dynamic_params->vk_dynamic_state_line_width)
	{
		commands->SetLineWidth(pipeline->dynamic_params->line_width);
	}

	if (pipeline->static_params->stencil_test_enable)
	{
		if (pipeline->dynamic_params->vk_dynamic_state_stencil_compare_mask)
		{
			commands->SetStencilCompareMask(VK_STENCIL_FACE_FRONT_BIT, pipeline->dynamic_params->stencil_front.compareMask);
			commands->SetStencilCompareMask(VK_STENCIL_FACE_BACK_BIT, pipeline->dynamic_params->stencil_back.compareMask);
		}
		if (pipeline->dynamic_params->vk_dynamic_state_stencil_write_mask)
		{
			commands->SetStencilWriteMask(VK_STENCIL_FACE_FRONT_BIT, pipeline->dynamic_params->stencil_front.writeMask);
			commands->SetStencilWriteMask(VK_STENCIL_FACE_BACK_BIT, pipeline->dynamic_params->stencil_back.writeMask);
		}
		if (pipeline->dynamic_params->vk_dynamic_state_stencil_reference)
		{
			commands->SetStencilReference(VK_STENCIL_FACE_FRONT_BIT, pipeline->dynamic_params->stencil_front.reference);
			commands->SetStencilReference(VK_STENCIL_FACE_BACK_BIT, pipeline->dynamic_params->stencil_back.reference);
		}
	}

	if (pipeline->dynamic_params->vk_dynamic_state_color_write_enable_ext && g_render_ctx->GetGraphicCtx()->color_write_enable_supported)
	{
		const VkBool32 enable = (pipeline->dynamic_params->color_write_enable ? VK_TRUE : VK_FALSE);
		auto*          func   = ColorWriteEnableFunc(g_render_ctx->GetGraphicCtx());
		if (func != nullptr)
		{
			commands->SetColorWriteEnable(func, enable);
		} else
		{
			KYTY_LOG_DEBUG("WARNING: vkCmdSetColorWriteEnableEXT not present, skipping\n");
		}
	}

	if (pipeline->dynamic_params->vk_dynamic_state_viewport)
	{
		const bool unrestricted = g_render_ctx->GetGraphicCtx()->depth_range_unrestricted_supported;
		const auto depth_range =
		    State::ResolveViewportDepth(pipeline->dynamic_params->viewport_scale[2], pipeline->dynamic_params->viewport_offset[2],
		                                pipeline->static_params->dx_clip_space, unrestricted,
		                                pipeline->dynamic_params->viewport_depth_clamp[0],
		                                pipeline->dynamic_params->viewport_depth_clamp[1]);
		const auto xy = State::ResolveViewportXy(pipeline->dynamic_params->viewport_scale[0], pipeline->dynamic_params->viewport_offset[0],
		                                         pipeline->dynamic_params->viewport_scale[1], pipeline->dynamic_params->viewport_offset[1]);
		VkViewport viewport {};
		viewport.x        = xy.x;
		viewport.y        = xy.y;
		viewport.width    = xy.width;
		viewport.height   = xy.height;
		viewport.minDepth = depth_range.min_depth;
		viewport.maxDepth = depth_range.max_depth;
		commands->SetViewport(viewport);
	}

	if (pipeline->dynamic_params->vk_dynamic_state_scissor)
	{
		// Scissor must stay inside the framebuffer. Guest scissor often covers the
		// full color target even when the FB was shrunk by a mismatched depth size.
		int32_t left   = pipeline->dynamic_params->scissor_ltrb[0];
		int32_t top    = pipeline->dynamic_params->scissor_ltrb[1];
		int32_t right  = pipeline->dynamic_params->scissor_ltrb[2];
		int32_t bottom = pipeline->dynamic_params->scissor_ltrb[3];
		if (right < left)
		{
			std::swap(left, right);
		}
		if (bottom < top)
		{
			std::swap(top, bottom);
		}
		const int32_t fb_w = static_cast<int32_t>(pipeline->framebuffer_extent.width);
		const int32_t fb_h = static_cast<int32_t>(pipeline->framebuffer_extent.height);
		if (fb_w > 0 && fb_h > 0)
		{
			left   = std::max(0, std::min(left, fb_w));
			top    = std::max(0, std::min(top, fb_h));
			right  = std::max(left, std::min(right, fb_w));
			bottom = std::max(top, std::min(bottom, fb_h));
		}
		VkRect2D scissor {};
		scissor.offset = {left, top};
		scissor.extent = {static_cast<uint32_t>(right - left), static_cast<uint32_t>(bottom - top)};
		commands->SetScissor(scissor);
	}

	if (pipeline->dynamic_params->vk_dynamic_state_blend_constants)
	{
		const float blend_constants[4] = {pipeline->dynamic_params->blend_color_red, pipeline->dynamic_params->blend_color_green,
		                                  pipeline->dynamic_params->blend_color_blue, pipeline->dynamic_params->blend_color_alpha};
		commands->SetBlendConstants(blend_constants);
	}

	if (pipeline->static_params->depth_bias_enable && pipeline->dynamic_params->vk_dynamic_state_depth_bias)
	{
		commands->SetDepthBias(pipeline->dynamic_params->depth_bias_constant_factor, pipeline->dynamic_params->depth_bias_clamp,
		                  pipeline->dynamic_params->depth_bias_slope_factor);
	}
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
