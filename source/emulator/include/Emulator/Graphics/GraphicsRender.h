#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_

#include "Kyty/Core/Common.h"

#include "Emulator/Common.h"
#include "Emulator/Graphics/GpuSubmissionTracker.h"
#include "Emulator/Graphics/DeferredStateCommands.h"
#include "Emulator/Graphics/GraphicsGeState.h"
#include "Emulator/Kernel/EventQueue.h"

#include <vulkan/vulkan_core.h>

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace HW {
class Context;
class UserConfig;
class Shader;
} // namespace HW

class CommandBuffer;
class CommandProcessor;
struct GuestDeviceStoreReport;
class PipelineCache;
class TransientBufferPool;
struct TransientSnapshotLeases;
class DiagnosticDumpWriter;
struct ShaderNativeWaveInfo;
struct ShaderProgramSnapshot;
struct VulkanImage;
struct VideoOutVulkanImage;
struct DepthStencilVulkanImage;
struct DepthSliceArray;
struct TextureVulkanImage;
struct StorageTextureVulkanImage;
struct RenderTextureVulkanImage;
struct VulkanCommandPool;
struct VulkanBuffer;
struct VulkanPipeline;
struct VulkanFramebuffer;
struct RenderDepthInfo;
struct RenderColorInfo;
struct GraphicContext;
struct VulkanSampleLocationState;

template <typename OperationFunc, typename PublishFunc>
[[nodiscard]] VkResult VulkanCallAndPublishOnSuccess(OperationFunc&& operation, PublishFunc&& publish)
{
	const VkResult result = operation();
	if (result == VK_SUCCESS)
	{
		publish();
	}
	return result;
}

enum class VulkanSubmitKind: uint8_t
{
	CommandBuffer,
	SemaphoreCommandBuffer,
	TileDetile,
};

struct VulkanSubmitAttempt
{
	uint64_t attempt                 = 0;
	// Unknown unless the command buffer carries a host submission id.
	bool     has_host_submission     = false;
	uint64_t host_submission_sequence = 0;
	// Unknown unless the command processor stamped the guest submit and packet.
	bool     has_guest_context       = false;
	uint64_t guest_submit            = 0;
	VulkanSubmitKind kind            = VulkanSubmitKind::CommandBuffer;
	uint32_t queue                   = 0;
	uint32_t command_buffer_slot     = 0;
	// Presented VideoOut frames when the attempt was made.
	int32_t  presented_frame         = 0;
	uint32_t pm4_op                  = 0;
	uint32_t pm4_dw                  = 0;
	VkResult result                  = VK_NOT_READY;
	bool     signals_semaphore       = false;
	bool     completed               = false;
};

struct VulkanSubmitAttemptSnapshot
{
	std::array<VulkanSubmitAttempt, 8> entries {};
	uint32_t                           count = 0;
	uint64_t                           dropped = 0;
};

enum class RenderTargetLifetimeTraceArmResult: uint8_t
{
	Armed,
	NotReady,
	TraceDisabled,
	AgentArmDisabled,
	AlreadyPending,
	AlreadyOpen,
};

// Requests one bounded render-thread opening of the opt-in lifetime trace.
// Immutable trace configuration is initialized by the render thread. The
// agent thread only publishes an atomic request; it never touches trace
// targets, counters, files, capture state, or Vulkan objects.
[[nodiscard]] RenderTargetLifetimeTraceArmResult GraphicsRequestRenderTargetLifetimeTraceArm();

class VulkanSubmitAttemptTrail
{
public:
	[[nodiscard]] uint64_t Begin(VulkanSubmitAttempt attempt)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		VulkanSubmitAttempt* slot = nullptr;
		for (auto& entry: m_entries)
		{
			if (entry.attempt == 0u)
			{
				slot = &entry;
				break;
			}
		}
		if (slot == nullptr)
		{
			for (auto& entry: m_entries)
			{
				if (entry.completed && (slot == nullptr || entry.attempt < slot->attempt))
				{
					slot = &entry;
				}
			}
		}
		if (slot == nullptr)
		{
			m_dropped++;
			return 0u;
		}
		if (slot->attempt != 0u)
		{
			m_dropped++;
		}
		attempt.attempt   = m_next_attempt++;
		attempt.completed = false;
		*slot             = attempt;
		return attempt.attempt;
	}

	[[nodiscard]] bool Finish(uint64_t attempt, VkResult result)
	{
		if (attempt == 0u)
		{
			return false;
		}
		std::lock_guard<std::mutex> lock(m_mutex);
		for (auto& entry: m_entries)
		{
			if (entry.attempt == attempt)
			{
				entry.result    = result;
				entry.completed = true;
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] VulkanSubmitAttemptSnapshot Snapshot() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return SnapshotLocked();
	}

	[[nodiscard]] bool LatchDeviceLost(VkResult result, VulkanSubmitAttemptSnapshot* snapshot)
	{
		if (result != VK_ERROR_DEVICE_LOST || snapshot == nullptr)
		{
			return false;
		}
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_failure_latched)
		{
			return false;
		}
		m_failure_latched = true;
		*snapshot         = SnapshotLocked();
		return true;
	}

private:
	[[nodiscard]] VulkanSubmitAttemptSnapshot SnapshotLocked() const
	{
		VulkanSubmitAttemptSnapshot snapshot;
		snapshot.dropped = m_dropped;
		for (const auto& entry: m_entries)
		{
			if (entry.attempt != 0u)
			{
				snapshot.entries[snapshot.count++] = entry;
			}
		}
		for (uint32_t i = 1; i < snapshot.count; ++i)
		{
			auto     entry = snapshot.entries[i];
			uint32_t pos   = i;
			while (pos > 0u && snapshot.entries[pos - 1u].attempt > entry.attempt)
			{
				snapshot.entries[pos] = snapshot.entries[pos - 1u];
				--pos;
			}
			snapshot.entries[pos] = entry;
		}
		return snapshot;
	}

	mutable std::mutex                  m_mutex;
	std::array<VulkanSubmitAttempt, 8> m_entries {};
	uint64_t                            m_next_attempt   = 1;
	uint64_t                            m_dropped        = 0;
	bool                                m_failure_latched = false;
};

template <typename OperationFunc>
[[nodiscard]] VkResult VulkanTraceSubmitAttempt(VulkanSubmitAttemptTrail* trail, VulkanSubmitAttempt attempt,
	                                                OperationFunc&& operation, VulkanSubmitAttempt* observed = nullptr)
{
	if (trail == nullptr)
	{
		return operation();
	}
	const uint64_t attempt_id = trail->Begin(attempt);
	const VkResult result     = operation();
	attempt.attempt           = attempt_id;
	attempt.result            = result;
	attempt.completed         = true;
	if (observed != nullptr)
	{
		*observed = attempt;
	}
	if (attempt_id != 0u)
	{
		(void)trail->Finish(attempt_id, result);
	}
	return result;
}

enum class VulkanRecentDrawKind: uint8_t
{
	DrawIndexed,
	Draw,
	Dispatch,
};

// One recorded draw or dispatch command. Recording is not GPU execution: the
// submit and fence fields are filled only by the matching host submission's
// observed submit call/return and fence completion; otherwise they stay unknown.
struct VulkanRecentDraw
{
	uint64_t             record                   = 0;
	VulkanRecentDrawKind kind                     = VulkanRecentDrawKind::DrawIndexed;
	uint32_t             queue                    = 0;
	uint32_t             command_buffer_slot      = 0;
	bool                 has_host_submission      = false;
	uint64_t             host_submission_sequence = 0;
	uint64_t             guest_submit             = 0;
	bool                 has_pm4                  = false;
	uint32_t             pm4_op                   = 0;
	uint32_t             pm4_dw                   = 0;
	// Guest shader register checksums: vs/ps for draws, cs for dispatches.
	uint64_t             vs_checksum              = 0;
	uint64_t             ps_checksum              = 0;
	uint64_t             cs_checksum              = 0;
	uint32_t             primitive_type           = 0;
	uint32_t             count                    = 0;
	uint32_t             instances                = 0;
	// Base vertex for indexed draws; first vertex for non-indexed draws.
	int32_t              vertex_offset            = 0;
	uint32_t             first_instance           = 0;
	uint32_t             host_commands            = 0;
	uint32_t             groups[3]                = {};
	bool                 submit_called            = false;
	bool                 submit_returned          = false;
	VkResult             submit_result            = VK_NOT_READY;
	bool                 fence_completed          = false;
};

class VulkanRecentDrawTrail
{
public:
	static constexpr uint32_t CAPACITY_MAX = 256;

	explicit VulkanRecentDrawTrail(uint32_t capacity): m_capacity(capacity > CAPACITY_MAX ? 0u : capacity) {}

	[[nodiscard]] uint32_t Capacity() const { return m_capacity; }

	// Keeps the newest records; the oldest is overwritten and counted as dropped.
	[[nodiscard]] uint64_t Record(VulkanRecentDraw draw)
	{
		if (m_capacity == 0u)
		{
			return 0u;
		}
		std::lock_guard<std::mutex> lock(m_mutex);
		draw.record          = m_next_record++;
		draw.submit_called   = false;
		draw.submit_returned = false;
		draw.submit_result   = VK_NOT_READY;
		draw.fence_completed = false;
		if (m_count == m_capacity)
		{
			m_dropped++;
		} else
		{
			m_count++;
		}
		m_entries[m_next_index] = draw;
		m_next_index            = (m_next_index + 1u) % m_capacity;
		return draw.record;
	}

	void MarkSubmitCalled(uint32_t queue, uint64_t host_sequence)
	{
		Update(queue, host_sequence, [](VulkanRecentDraw& draw) { draw.submit_called = true; });
	}

	void MarkSubmitReturned(uint32_t queue, uint64_t host_sequence, VkResult result)
	{
		Update(queue, host_sequence,
		       [result](VulkanRecentDraw& draw)
		       {
			       draw.submit_returned = true;
			       draw.submit_result   = result;
		       });
	}

	// Call only after the command buffer's fence was observed signaled.
	void MarkFenceCompleted(uint32_t queue, uint64_t host_sequence)
	{
		Update(queue, host_sequence, [](VulkanRecentDraw& draw) { draw.fence_completed = true; });
	}

	// Copies retained records oldest first. Returns the number of records written.
	uint32_t Snapshot(VulkanRecentDraw* out, uint32_t out_capacity, uint64_t* dropped) const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const uint32_t count = m_count < out_capacity ? m_count : out_capacity;
		const uint32_t first = (m_next_index + m_capacity - m_count) % (m_capacity == 0u ? 1u : m_capacity);
		const uint32_t skip  = m_count - count;
		for (uint32_t i = 0; i < count; ++i)
		{
			out[i] = m_entries[(first + skip + i) % m_capacity];
		}
		if (dropped != nullptr)
		{
			*dropped = m_dropped + skip;
		}
		return count;
	}

private:
	template <typename UpdateFunc>
	void Update(uint32_t queue, uint64_t host_sequence, UpdateFunc&& update)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		for (uint32_t i = 0; i < m_count; ++i)
		{
			auto& draw = m_entries[i];
			if (draw.has_host_submission && draw.queue == queue && draw.host_submission_sequence == host_sequence)
			{
				update(draw);
			}
		}
	}

	mutable std::mutex                             m_mutex;
	std::array<VulkanRecentDraw, CAPACITY_MAX>     m_entries {};
	uint32_t                                       m_capacity    = 0;
	uint32_t                                       m_count       = 0;
	uint32_t                                       m_next_index  = 0;
	uint64_t                                       m_next_record = 1;
	uint64_t                                       m_dropped     = 0;
};

// Fault context for the recent-draw report: the failing caller's command buffer.
struct VulkanRecentDrawFault
{
	const char* stage               = nullptr;
	VkResult    result              = VK_SUCCESS;
	bool        has_context         = false;
	uint32_t    queue               = 0;
	uint32_t    command_buffer_slot = 0;
	bool        has_host_submission = false;
	uint64_t    host_sequence       = 0;
};

enum class GraphicsSkippedDrawReason: uint8_t
{
	InvalidVertexShader,
	UnsupportedGeState,
};

struct GraphicsSkippedDrawCounts
{
	uint64_t invalid_vertex_shader = 0;
	uint64_t unsupported_ge_state  = 0;
};

// A skipped guest draw is published as a native event on its first occurrence and whenever the per-reason
// count reaches a power of ten, so the scale of an omission is visible under Silent logging without a
// per-draw event (at most 20 events per reason). `count` is the number of skips including this one.
[[nodiscard]] constexpr bool GraphicsSkippedDrawEventDue(uint64_t count)
{
	if (count == 0u)
	{
		return false;
	}
	while (count % 10u == 0u)
	{
		count /= 10u;
	}
	return count == 1u;
}

// Same-draw output interface. Effective state is observed emulator state, not
// proof of a raw register assignment; only the explicit raw records carry that
// provenance. Pixel program identities are not dereferenced by this snapshot.
struct GraphicsNativeWaveOutputState
{
	GraphicsGeRawRegister vs_out_config_raw;
	GraphicsGeRawRegister position_format_raw;
	GraphicsGeRawRegister output_control_raw;
	GraphicsGeRawRegister output_primitive_raw;
	uint32_t vs_out_config = 0;
	uint32_t position_format = 0;
	uint32_t output_control = 0;
	uint32_t output_primitive = 0;
	uint64_t pixel_program = 0;
	uint64_t pixel_checksum = 0;
	bool pixel_embedded = false;
	uint32_t pixel_embedded_id = 0;
	uint32_t pixel_input_enable = 0;
	uint32_t pixel_input_address = 0;
	uint32_t pixel_input_control = 0;
	uint32_t barycentric_control = 0;
	uint32_t interpolator_written_mask = 0;
	std::array<uint32_t, 32> interpolators {};
	// HW::ModeControl/ClipControl members in declaration order, as decoded
	// values. The JSON serializer gives each member its name, never an ASIC word.
	std::array<uint32_t, 11> raster_mode {};
	std::array<uint32_t, 12> clip_control {};
};

// Explicitly separate the legacy pseudo-stage base from the merged GS back
// program. A zero legacy base does not establish an absent hardware program.
struct GraphicsSkippedGeState
{
	GraphicsGeRawRegister stages_raw;
	GraphicsGeRawRegister ge_control_raw;
	GraphicsGeRawRegister ge_user_vgpr_raw;
	GraphicsGeRawRegister gs_resource1_raw;
	GraphicsGeRawRegister gs_resource2_raw;
	GraphicsGeRawRegister gs_resource3_raw;
	uint32_t stages = 0;
	uint32_t input_primitive = 0;
	uint64_t es_program = 0;
	uint64_t gs_back_program = 0;
	uint64_t legacy_gs_program = 0;
	uint64_t gs_checksum = 0;
	uint64_t gs_user_data_address = 0;
	uint32_t es_resource1 = 0;
	uint32_t gs_resource3 = 0;
	uint32_t gs_vgprs = 0;
	uint32_t gs_sgprs = 0;
	uint32_t float_mode = 0;
	uint32_t lds_size = 0;
	uint32_t es_vgpr_components = 0;
	uint32_t gs_vgpr_components = 0;
	uint32_t user_sgpr_count = 0;
	std::array<uint32_t, 32> user_sgprs {};
	uint32_t max_vertex_out = 0;
	uint32_t output_primitive = 0;
	uint32_t ngg_subgroup_control = 0;
	uint32_t max_output_per_subgroup = 0;
	uint32_t gs_instance_count = 0;
	uint32_t gs_onchip_control = 0;
	uint32_t esgs_ring_item_size = 0;
	uint32_t index_format = 0;
	uint32_t primitive_group_size = 0;
	uint32_t vertex_group_size = 0;
	std::optional<GraphicsNativeWaveOutputState> output_state;
};

[[nodiscard]] GraphicsSkippedGeState GraphicsDescribeSkippedGeState(const HW::Context& ctx, const HW::UserConfig& ucfg,
                                                                   const HW::Shader& shader);
[[nodiscard]] std::string GraphicsSkippedGeStateJson(const GraphicsSkippedGeState& state);

// Actual guest draw arguments, before topology conversion. An unset field is
// unknown, including index fields on auto draws; an observed zero stays zero.
// index_type retains the caller's raw index_type_and_size word. Addresses are
// identities only and are never dereferenced by the draw-metadata reporter.
struct GraphicsNativeWaveDrawInfo
{
	std::optional<uint32_t> count;
	std::optional<bool>     indexed;
	std::optional<uint32_t> index_type;
	std::optional<uint32_t> first_instance;
	std::optional<uint32_t> instance_count;
	std::optional<uint64_t> index_address;
	std::optional<int32_t>  vertex_offset_add;
	std::optional<uint64_t> draw_modifier;
	std::optional<uint32_t> primitive_type;
	std::optional<uint32_t> index_offset;
};

inline constexpr size_t NATIVE_WAVE_REPORT_BYTES_MAX = 8u * 1024u;

// The default capture uses ShaderSnapshotMappedProgram's metadata/readable-range
// leases. A replaceable copy boundary lets CPU fixtures verify ordering and the
// disabled path without global resets or a guest. Both copies finish before I/O.
// Capture callbacks must release leases before returning owned bytes bounded by max_bytes.
using GraphicsNativeWaveProgramCapture = ShaderProgramSnapshot (*)(uint64_t address, uint32_t max_bytes, void* context);

class GraphicsNativeWaveInputReporter final
{
public:
	explicit GraphicsNativeWaveInputReporter(DiagnosticDumpWriter& writer, GraphicsNativeWaveProgramCapture capture = nullptr,
	                                        void* capture_context = nullptr)
	    : m_writer(writer), m_capture(capture), m_capture_context(capture_context)
	{
	}

	// One attempted wave-sensitive vertex record per instance, including failed
	// writes. Disabled and lane-local/unclassified inputs do not consume the latch.
	// Returns disabled, not_wave_sensitive, already_reported, path_too_long,
	// size_limit, open_failed, write_failed or written (file persistence only).
	[[nodiscard]] const char* Report(const char* prefix, const char* program_directory, const GraphicsSkippedGeState& state,
	                                 const ShaderNativeWaveInfo& wave, uint32_t requested_subgroup_size,
	                                 const GraphicsNativeWaveDrawInfo& draw = {});

private:
	DiagnosticDumpWriter&            m_writer;
	GraphicsNativeWaveProgramCapture m_capture;
	void*                            m_capture_context;
	std::atomic_bool                 m_claimed {false};
};

// Call only after ShaderGetInputInfoVS, before pipeline admission. Opt-in
// KYTY_NATIVE_WAVE_REPORT=<prefix> creates <prefix>-native-wave-input.json once
// per process. KYTY_NATIVE_WAVE_SHADER_DUMP optionally names an existing private
// directory for exclusive native-wave-es.bin/native-wave-gs-back.bin copies,
// at most 256 KiB each. Refusal PC/reason are verbatim analyzer fields: PC zero
// can be unset and a null reason is not replaced with a pipeline diagnosis.
[[nodiscard]] const char* GraphicsReportNativeWaveInput(const GraphicsSkippedGeState& state, const ShaderNativeWaveInfo& wave,
                                                       uint32_t requested_subgroup_size,
                                                       const GraphicsNativeWaveDrawInfo& draw = {});

// Both trails are copied before any report serialization or filesystem access.
// They use separate short critical sections; this is not an atomic GPU snapshot.
struct VulkanFaultSnapshot
{
	VulkanSubmitAttemptSnapshot                              submits;
	std::array<VulkanRecentDraw, VulkanRecentDrawTrail::CAPACITY_MAX> draws {};
	uint32_t                                                draw_capacity = 0;
	uint32_t                                                draw_count    = 0;
	uint64_t                                                draw_dropped  = 0;
	GraphicsSkippedDrawCounts                               skipped;
};

[[nodiscard]] bool VulkanLatchFaultSnapshot(VulkanSubmitAttemptTrail* submits, VulkanRecentDrawTrail* draws, VkResult result,
                                           VulkanFaultSnapshot* snapshot);

// Counts every guest draw the renderer does not emit and publishes the first of
// each reason as a native Warn event, independent of PrintfDirection. detail is
// bounded by the event message size and may be null.
void GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason reason, const char* detail, const GraphicsSkippedGeState* ge_state = nullptr);
[[nodiscard]] GraphicsSkippedDrawCounts GraphicsGetSkippedDrawCounts();

// Bounded JSON for a recent-draw snapshot. Returns an empty string when the
// result would exceed RECENT_DRAW_REPORT_BYTES_MAX.
inline constexpr size_t RECENT_DRAW_REPORT_BYTES_MAX = 128u * 1024u;
[[nodiscard]] std::string VulkanRecentDrawReportJson(const VulkanRecentDrawFault& fault, uint32_t capacity,
                                                     const VulkanRecentDraw* draws, uint32_t count, uint64_t dropped,
                                                     const GraphicsSkippedDrawCounts& skipped = {});
// Writes the report with exclusive creation. Returns a status token:
// written, size_limit, open_failed or write_failed.
[[nodiscard]] const char* VulkanWriteRecentDrawReport(const char* path, const std::string& report);

// Opt-in: KYTY_RECENT_DRAW_REPORT=<path> with KYTY_SUBMIT_FAULT_TRACE=1;
// KYTY_RECENT_DRAW_CAPACITY selects 1..256 records (default 64). Null when disabled.
[[nodiscard]] VulkanRecentDrawTrail* VulkanRecentDrawTraceTrail();
// Records a command just emitted into buffer, joining its recording identity.
void VulkanRecentDrawRecord(const CommandBuffer* buffer, VulkanRecentDraw draw);
struct VulkanRecentDrawPacket
{
	bool     valid  = false;
	uint32_t pm4_op = 0;
	uint32_t pm4_dw = 0;
};
// Publishes the calling command-processor thread's current PM4 packet (the dword
// offset is relative to the active run, as in the submit-fault context) and
// returns the previous value so nested runs can restore it.
VulkanRecentDrawPacket VulkanRecentDrawSetPacket(VulkanRecentDrawPacket packet);

[[nodiscard]] bool                      VulkanSubmitFaultTraceEnabled();
[[nodiscard]] VulkanSubmitAttemptTrail* VulkanSubmitFaultTraceTrail();
// A command-buffer context identifies the failing caller, not a submit return
// or fence completion. Its kind/result/semaphore/completed fields are unused.
void VulkanSubmitFaultReport(const char* stage, VkResult result, const VulkanSubmitAttempt* immediate = nullptr,
                             const VulkanSubmitAttempt* command_buffer_context = nullptr);
// Logs the driver's description of the first device loss when VK_EXT_device_fault is enabled.
void VulkanReportDeviceFault(VkResult result);

class CommandBuffer
{
public:
	explicit CommandBuffer(int queue): m_queue(queue) { Allocate(); }
	virtual ~CommandBuffer() { Free(); }

	void              SetParent(CommandProcessor* parent) { m_parent = parent; }
	CommandProcessor* GetParent() { return m_parent; }

	KYTY_CLASS_NO_COPY(CommandBuffer);

	[[nodiscard]] bool IsInvalid() const;

	void Allocate();
	void Free();
	void Begin();
	void End();
	void Execute();
	void ExecuteWithSemaphore(VkSemaphore signal_semaphore);
	// Consecutive draws on one framebuffer share a render pass instance: a draw
	// continues the instance an earlier draw left open when beginning a new one
	// would neither clear, discard nor transition an attachment.
	void BeginRenderPass(VulkanFramebuffer* framebuffer, RenderColorInfo* color, RenderDepthInfo* depth,
	                     const VulkanSampleLocationState* sample_locations = nullptr);
	// Ends the open render pass instance and makes its attachment writes visible
	// to later shader and attachment reads.
	void CloseRenderPass();
	// Transfers, barriers, dispatches, events and query resets are illegal inside
	// a render pass instance; this handle ends an open one first. Bindings, push
	// constants, dynamic state and query scopes are legal in both scopes
	enum BarrierProducer : uint8_t
	{
		BarrierProducerNone     = 0u,
		BarrierProducerGraphics = 1u << 0u,
		BarrierProducerCompute  = 1u << 1u,
		BarrierProducerTransfer = 1u << 2u,
		BarrierProducerAll      = BarrierProducerGraphics | BarrierProducerCompute | BarrierProducerTransfer,
	};

	// (RecordState), draws only inside one (RecordInsideRenderPass).
	[[nodiscard]] VkCommandBuffer RecordOutsideRenderPass();
	// Same handle when the caller only emits synchronization or queries (never writes memory/images).
	[[nodiscard]] VkCommandBuffer RecordOutsideRenderPassSync();
	void                          MarkBarrierProducers(uint8_t producers) const;
	[[nodiscard]] VkCommandBuffer RecordState();
	[[nodiscard]] VkCommandBuffer RecordInsideRenderPass() const;
	// A draw's state binds and dynamic state for `target`, a handle RecordState or StateTarget
	// returned, and its indexed draws inside the open render pass, are encoded here. A continued
	// render pass hands them to the pool's replay worker; every handle accessor and every command
	// this class records itself first waits for that worker and replays the rest, so the recorded
	// order is the order of the calls.
	[[nodiscard]] VkCommandBuffer        StateTarget();
	[[nodiscard]] DeferredStateCommands* DeferredState(VkCommandBuffer target);
	[[nodiscard]] DeferredStateCommands* DeferredDraw();
	void                                 FlushDeferredState() const;
	// Hands the encoded commands to the pool's replay worker without waiting.
	void HandOffDeferredState();
	// Binds a draw's graphics pipeline unless this recording bound it last on `vk_buffer`. Only pipelines
	// the pipeline cache leases to this recording come here, so a remembered handle stays unique until reset.
	void BindDrawPipeline(VkCommandBuffer vk_buffer, VkPipeline pipeline);
	// Every other graphics pipeline bind replaces the remembered one.
	void ForgetDrawPipeline()
	{
		m_draw_pipeline_buffer = VK_NULL_HANDLE;
		m_draw_pipeline        = VK_NULL_HANDLE;
	}
	// Geometry passes run ahead of the draws recorded after them, which on some
	// devices costs a pipeline drain per pass. A pass that only reads guest memory
	// therefore joins a geometry segment: a compute-only command buffer submitted
	// between the commands recorded before it opened and those after, whose passes
	// overlap. Passes join while no command was recorded outside a render pass and
	// no Break happened since the segment opened; any other pass opens a new one.
	// Between Begin and End the pass binds its descriptors; the first RecordState
	// places it, End returns its segment or nullptr when it is recorded inline.
	void BeginGeometryPass(VulkanBuffer* output, uint64_t offset, uint64_t size);
	[[nodiscard]] VkCommandBuffer EndGeometryPass();
	// Later geometry passes run after every command recorded so far: guest packets
	// that may order memory and draws that write it call this.
	void BreakGeometrySegment() { m_geometry_hazards++; }
	// A pending pass that reads an image a render pass wrote since the segment
	// opened must run after that render pass, which follows the segment.
	void ReadImage(const VulkanImage* image);
	// Orders every earlier command of the queue before every later one, for all
	// stages and memory accesses. Guest cache flushes often come several in a row;
	// Orders GPU writes by `producers` since the last covering barrier; no-op when clean.
	void MemoryBarrier(uint8_t producers);
	void FullMemoryBarrier();
	// Makes a device write stamped at `device_write_time` visible to the commands recorded next into
	// `target`, recording at most one full memory barrier per recording. False when the write may
	// belong to this recording or `target` is not its current main buffer.
	[[nodiscard]] bool OrderEarlierDeviceWrite(uint64_t device_write_time, VkCommandBuffer target);
	void WaitForFence();
	void WaitForFenceWithoutLabelCallbacks();
	void WaitForFenceAndReset();
	void WaitForFenceAndResetWithoutLabelCallbacks();
	[[nodiscard]] bool TryCompleteFenceAndResetWithoutLabelCallbacks();

	[[nodiscard]] uint32_t GetIndex() const { return m_index; }
	// Pool and fence ownership only; commands go through the Record* handles.
	VulkanCommandPool*     GetPool() { return m_pool; }
	[[nodiscard]] bool     IsExecute() const { return m_execute; }
	void                   SetSubmissionId(SubmissionId submission)
	{
		m_submission     = submission;
		m_has_submission = true;
	}
	// This buffer carries asynchronous image fills: it signals the queue timeline and waits for no other fill.
	void               MarkImageFillBatch() { m_image_fill_batch = true; }
	[[nodiscard]] int GetQueueIndex() const { return m_queue; }
	// False on a compute-only queue family: no graphics commands or stages.
	[[nodiscard]] bool SupportsGraphics() const;
	// Queue timeline the GPU signals with value when this execution completes;
	// false for an execution without a submission identity.
	[[nodiscard]] bool GetTimeline(VkDevice* device, VkSemaphore* semaphore, uint64_t* value) const;
	[[nodiscard]] bool GetSubmissionId(SubmissionId* submission) const
	{
		if (!m_has_submission || submission == nullptr)
		{
			return false;
		}
		*submission = m_submission;
		return true;
	}
	void SetSubmitFaultContext(uint64_t guest_submit, uint32_t pm4_op, uint32_t pm4_dw)
	{
		m_has_guest_context = true;
		m_guest_submit      = guest_submit;
		m_pm4_op       = pm4_op;
		m_pm4_dw       = pm4_dw;
	}
	// Fills the recording identity (queue, slot, host submission) of a recent-draw record.
	void DescribeRecentDrawRecording(VulkanRecentDraw* draw) const
	{
		draw->queue                    = static_cast<uint32_t>(m_queue);
		draw->command_buffer_slot      = m_index;
		draw->has_host_submission      = m_has_submission;
		draw->host_submission_sequence = m_has_submission ? m_submission.sequence : 0u;
	}
	VulkanBuffer* UploadTransientBuffer(const void* data, uint64_t size, uint32_t usage);
	// One zero dword shared by every empty descriptor of this recording.
	VulkanBuffer* UploadTransientZeroCarrier(uint32_t usage);
	// Captures guest bytes [vaddr + read_begin, vaddr + size) at the same offsets of a buffer of size bytes.
	// zero_tail keeps the bytes past size zero for consumers that can read beyond it. The buffer is shared with the
	// other recordings of this command pool that capture the same unchanged bytes and stays immutable until this one
	// is reset.
	VulkanBuffer* CaptureTransientSnapshotBuffer(uint64_t vaddr, uint64_t size, uint64_t read_begin, uint32_t usage, bool zero_tail,
	                                             uint64_t* validation_ns, uint64_t* upload_ns, uint64_t* compare_ns, bool* reused);
	// Reads at most 16 bytes from the immutable guest snapshot this recording already bound.
	// This never rereads guest memory; the buffer must come from the current recording.
	[[nodiscard]] bool ReadTransientSnapshotBuffer(const VulkanBuffer* storage_buffer, uint64_t expected_vaddr, uint64_t offset,
	                                               uint64_t size, void* dst) const;
	// Smallest and largest of the first `count` indexes of `element_size` bytes in an index snapshot
	// of `expected_vaddr` this recording bound: the bytes the GPU reads. Computed once per snapshot contents.
	[[nodiscard]] bool TransientSnapshotIndexRange(const VulkanBuffer* snapshot, uint64_t expected_vaddr, uint32_t element_size,
	                                               uint32_t count, uint32_t* minimum, uint32_t* maximum);
	// Reusable scratch for commands recorded in this buffer. Callers must order
	// write/read/write hazards explicitly; lifetime extends through its fence.
	VulkanBuffer* AllocateTransientScratchBuffer(uint64_t size, uint32_t usage);
	// Device-local staging for an image-to-image copy through a buffer, kept apart from the scratch above so
	// compute scratch cannot exhaust its budget. The same ordering and lifetime rules apply.
	VulkanBuffer* AllocateTransientCopyBuffer(uint64_t size);
	// Device-local intermediate written and read only by GPU commands of this recording (for example a
	// geometry pass output), with its own budget. The same ordering and lifetime rules apply. The passes of a
	// recording take consecutive ranges at *offset. A range above kGeometryOutputMaxBytes is refused.
	VulkanBuffer* GeometryOutput(uint64_t size, uint64_t* offset);
	static constexpr uint64_t kGeometryOutputMaxBytes = 1024u * 1024u * 1024u;
	// Storage-buffer set for one fragment-transport draw state. The pool is reset
	// when the recording starts, so its sets live exactly as long as the commands
	// that bind them.
	VkDescriptorSet AllocateTransportDescriptorSet(VkDescriptorSetLayout layout);
	// Device-local fragment-transport storage shared by every command buffer of this pool, created on the first
	// request. They all submit to one queue, so the tile barriers order each use after the previous one, also
	// across recordings. Returns nullptr when `size` exceeds the storage created first.
	VulkanBuffer* TransportStorage(uint64_t size, uint32_t usage);
	// Host-visible copy of data that only this recording reads, destroyed when the buffer next begins. For uploads
	// too large for the transient pools' budget.
	VulkanBuffer* UploadRecordingBuffer(const void* data, uint64_t size, uint32_t usage);
	// A dispatch binds a storage view of a depth plane through the depth image's colour copy of it
	// (DepthStencilVulkanImage::storage_plane); the copy returns to the depth plane once the dispatch is recorded.
	void DeferDepthPlaneStoreBack(DepthStencilVulkanImage* depth);
	void DeferStencilPlaneStoreBack(DepthStencilVulkanImage* depth);
	void StoreBackDepthPlanes();
	// A layered depth pass renders into the slice array of its first slice; the array's layers return to the slice
	// images when the pass ends.
	void DeferLayeredDepthStore(DepthSliceArray* array, std::vector<DepthStencilVulkanImage*> slices);
	// A submission of another queue this recording waits for on the device before it executes, through that
	// queue's timeline value; later submissions of a queue complete after earlier ones.
	void AwaitSubmissionOnDevice(SubmissionId submission, VkSemaphore timeline, uint64_t value);
	// Flushes recorded image fills and makes this submission wait for them on the device.
	void AwaitImageFills();
	// Called before each graphics draw is recorded. Where the device needs it, a bottom-of-pipe timestamp
	// separates a draw whose pixel shader kills pixels while depth writes are on from the draw before and after it.
	void SeparateDepthKillDraw(bool kills_with_depth_write);
	struct TimestampQuery
	{
		VkQueryPool pool  = VK_NULL_HANDLE;
		uint32_t    query = 0;
	};
	// Records a bottom-of-pipe timestamp at this point of the stream into a query its caller owns and keeps unreset
	// until the submission completed and the value was read.
	void WriteTimestamp(const TimestampQuery& query);
	[[nodiscard]] bool AwaitsSubmissionOnDevice(SubmissionId submission) const;
	[[nodiscard]] const std::vector<SubmissionId>& DeviceAwaitedSubmissions() const { return m_device_awaited; }

private:
	friend class PipelineCache;

	// A timestamp nobody reads, in a query the recording owns and resets when it begins again.
	void WriteSeparatingTimestamp();

	struct OpenRenderPass
	{
		VkRenderPass  render_pass = nullptr;
		VkFramebuffer framebuffer = nullptr;
		bool          continuable = false;
	};

	struct GeometrySegment
	{
		VkCommandBuffer passes = nullptr;
		// Main chunk before the segment; it zeroes the segment's output when the segment closes.
		VkCommandBuffer predecessor = nullptr;
		VulkanBuffer*   output      = nullptr;
		uint64_t        begin       = 0;
		uint64_t        end         = 0;
		uint64_t        hazards     = 0;
	};
	struct GeometryPass
	{
		bool            pending = false;
		VulkanBuffer*   output  = nullptr;
		uint64_t        offset  = 0;
		uint64_t        end     = 0;
		VkCommandBuffer segment = nullptr;
		uint64_t        hazards = 0;
	};
	struct LayeredDepthStore
	{
		DepthSliceArray*                      array = nullptr;
		std::vector<DepthStencilVulkanImage*> slices;
	};

	[[nodiscard]] bool AttachPipelineLease(VulkanPipeline* pipeline, bool* added);
	[[nodiscard]] VkCommandBuffer PlaceGeometryPass();
	void                          NoteSegmentAttachment(const VulkanImage* image);
	void                          OpenGeometrySegment(VulkanBuffer* output, uint64_t offset);
	void                          CloseGeometrySegment();
	[[nodiscard]] VkCommandBuffer BeginChunk();
	// Resets the slot's command buffer and the chunks the last recording used.
	[[nodiscard]] VkResult ResetCommandBuffers();
	void               MarkCommandBufferResetting();
	void               ReleasePipelineLeases();
	void               DestroyRecordingUploads();

	VulkanCommandPool* m_pool    = nullptr;
	uint32_t           m_index   = static_cast<uint32_t>(-1);
	int                m_queue   = -1;
	bool               m_execute = false;
	CommandProcessor*  m_parent  = nullptr;
	SubmissionId       m_submission;
	bool               m_has_submission = false;
	uint64_t           m_timeline_value = 0;
	bool               m_image_fill_batch = false;
	TransientBufferPool* m_transient_buffers = nullptr;
	TransientBufferPool* m_transient_scratch_buffers = nullptr;
	TransientBufferPool* m_transient_copy_buffers    = nullptr;
	TransientSnapshotLeases*   m_snapshot_leases           = nullptr;
	std::vector<VulkanBuffer*> m_recording_uploads;
	VkDescriptorPool           m_transport_descriptor_pool = VK_NULL_HANDLE;
	// Timestamp queries written by WriteTimestamp; reset from the host when the recording begins.
	std::vector<VkQueryPool> m_timestamp_pools;
	uint32_t                 m_timestamps                = 0;
	bool                     m_previous_draw_kills_depth = false;

	mutable std::mutex           m_pipeline_lease_mutex;
	std::vector<VulkanPipeline*> m_pipeline_leases;
	mutable bool                 m_recording = false;
	bool                         m_resetting = false;
	std::optional<OpenRenderPass> m_open_render_pass;
	// GPU producer classes that wrote since the last memory barrier covering each bit.
	mutable uint8_t m_dirty_barrier_producers = 0;
	// Encoded draw-tail commands and the command buffer they replay into.
	mutable DeferredStateCommands m_deferred;
	VkCommandBuffer               m_deferred_target = VK_NULL_HANDLE;
	// Writes stamped before the recording began were recorded in earlier submissions; once a full
	// memory barrier is recorded, every later command of the recording sees them.
	uint64_t m_recording_begin_time  = 0;
	bool     m_full_barrier_recorded = false;
	// The graphics pipeline BindDrawPipeline bound last, and the command buffer it went to.
	VkCommandBuffer m_draw_pipeline_buffer = VK_NULL_HANDLE;
	VkPipeline      m_draw_pipeline        = VK_NULL_HANDLE;
	// Command buffers of the recording in submission order: the slot's buffer, then a segment and the main chunk
	// after it for each geometry segment. m_main receives every command but the segments' passes.
	std::vector<VkCommandBuffer> m_chunks;
	VkCommandBuffer              m_main = nullptr;
	GeometrySegment              m_geometry_segment;
	GeometryPass                 m_geometry_pass;
	uint64_t                     m_geometry_hazards = 0;
	VulkanBuffer*                m_geometry_output  = nullptr;
	uint64_t                     m_geometry_offset  = 0;
	// Images the render passes begun since the open segment opened write.
	std::vector<const VulkanImage*> m_segment_attachments;
	std::vector<LayeredDepthStore>        m_layered_depth_stores;
	std::vector<DepthStencilVulkanImage*> m_depth_plane_store_backs;
	std::vector<DepthStencilVulkanImage*> m_stencil_plane_store_backs;
	std::vector<SubmissionId>             m_device_awaited;
	std::vector<VkSemaphore>              m_device_wait_semaphores;
	std::vector<uint64_t>                 m_device_wait_values;

	bool               m_has_guest_context = false;
	uint64_t           m_guest_submit = 0;
	uint32_t           m_pm4_op       = 0;
	uint32_t           m_pm4_dw       = 0;

	void WaitForFence(bool drain_label_callbacks, bool reset_command_buffer);
	[[nodiscard]] VulkanSubmitAttempt MakeSubmitAttempt(VulkanSubmitKind kind, bool signals_semaphore) const;
	void ReportSubmitFault(const char* stage, VkResult result) const;
	void MarkRecentDrawsSubmitCalled() const;
	void MarkRecentDrawsSubmitReturned(VkResult result) const;
	void MarkRecentDrawsFenceCompleted() const;
};

void GraphicsRenderInit();
void GraphicsRenderCreateContext();

// The vertex and pixel shader input information of one direct draw, prepared ahead of its recording
// from registers equal to the draw's. The recording takes ownership of the contents.
struct PreparedDrawInputs;
// Fills `inputs` and returns true when the recording of an indexed draw with these registers reaches
// its shader input analysis outside a geometry pass. Reads the registers and guest memory only.
[[nodiscard]] bool GraphicsRenderPrepareIndexedDrawInputs(const HW::Context& ctx, const HW::UserConfig& ucfg, HW::Shader* sh_ctx,
                                                          uint32_t index_count, uint32_t instance_count, PreparedDrawInputs* inputs);
// The same for an auto draw, including one that runs as a geometry pass.
[[nodiscard]] bool GraphicsRenderPrepareAutoDrawInputs(const HW::Context& ctx, const HW::UserConfig& ucfg, HW::Shader* sh_ctx,
                                                       uint32_t index_count, uint32_t instance_count, PreparedDrawInputs* inputs);
// `prepared` is null or holds inputs prepared from registers equal to this draw's.
void GraphicsRenderDrawIndex(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg, HW::Shader* sh_ctx,
                             uint32_t index_type_and_size, uint32_t index_count, const void* index_addr, uint64_t draw_modifier,
                             uint32_t type, uint32_t instance_count, int32_t vertex_offset_add, uint32_t first_instance,
                             SubmissionId* pending_submission, PreparedDrawInputs* prepared = nullptr);
// A DRAW_INDEX_INDIRECT whose record at `args_address` the device reads in queue order, from the storage
// buffer an earlier command of this queue writes. The host knows only the `index_window` indexes from
// `index_base`. False when the draw needs the record on the host instead; nothing was recorded then.
// A recorded draw latches NUM_INSTANCES for `latch_queue`, as described by
// GraphicsRenderRecordDrawIndexedIndirectArgs, and GraphicsRenderReadDrawIndexedIndirectInstances
// returns it once the recording completes.
[[nodiscard]] bool     GraphicsRenderDrawIndexIndirect(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg,
                                                       HW::Shader* sh_ctx, uint32_t index_type_and_size, uint32_t index_window,
                                                       const void* index_base, uint64_t args_address, uint32_t latch_queue,
                                                       uint32_t previous_instances, SubmissionId* pending_submission);
[[nodiscard]] uint32_t GraphicsRenderReadDrawIndexedIndirectInstances(uint32_t latch_queue);
// `prepared` is null or holds inputs prepared from registers equal to this draw's.
void GraphicsRenderDrawIndexAuto(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg, HW::Shader* sh_ctx,
	                             uint32_t index_count, uint64_t draw_modifier, uint32_t instance_count, int32_t vertex_offset_add,
	                             uint32_t first_instance, SubmissionId* pending_submission, PreparedDrawInputs* prepared = nullptr);
void GraphicsRenderWriteAtEndOfPipe64(uint64_t submit_id, CommandBuffer* buffer, uint64_t* dst_gpu_addr, uint64_t value);
void GraphicsRenderWriteAtEndOfPipeClockCounter(uint64_t submit_id, CommandBuffer* buffer, uint64_t* dst_gpu_addr);
void GraphicsRenderWriteAtEndOfPipe32(uint64_t submit_id, CommandBuffer* buffer, uint32_t* dst_gpu_addr, uint32_t value);
void GraphicsRenderWriteAtEndOfPipeGds32(uint64_t submit_id, CommandBuffer* buffer, uint32_t* dst_gpu_addr, uint32_t dw_offset,
                                         uint32_t dw_num);
void GraphicsRenderWriteAtEndOfPipeWithInterruptWriteBackFlip32(uint64_t submit_id, CommandBuffer* buffer, uint32_t* dst_gpu_addr,
                                                                uint32_t value, int handle, int index, int flip_mode, int64_t flip_arg);
void GraphicsRenderWriteAtEndOfPipeWithFlip32(uint64_t submit_id, CommandBuffer* buffer, uint32_t* dst_gpu_addr, uint32_t value, int handle,
                                              int index, int flip_mode, int64_t flip_arg);
void GraphicsRenderWriteAtEndOfPipeOnlyFlip(uint64_t submit_id, CommandBuffer* buffer, int handle, int index, int flip_mode,
                                            int64_t flip_arg);
void GraphicsRenderWriteAtEndOfPipeWithWriteBack64(uint64_t submit_id, CommandBuffer* buffer, uint64_t* dst_gpu_addr, uint64_t value);
// The interrupt variants deliver interrupt_context_id (the ReleaseMem
// interrupt context id) as the graphics event data at completion.
void GraphicsRenderWriteAtEndOfPipeWithInterruptWriteBack64(uint64_t submit_id, CommandBuffer* buffer, uint64_t* dst_gpu_addr,
                                                            uint64_t value, uint32_t interrupt_context_id);
void GraphicsRenderWriteAtEndOfPipeWithInterrupt64(uint64_t submit_id, CommandBuffer* buffer, uint64_t* dst_gpu_addr, uint64_t value,
                                                   uint32_t interrupt_context_id);
void GraphicsRenderWriteAtEndOfPipeWithInterrupt32(uint64_t submit_id, CommandBuffer* buffer, uint32_t* dst_gpu_addr, uint32_t value,
                                                   uint32_t interrupt_context_id);
// Records completion of a driver graphics submission. The notification is
// delivered only after the containing command buffer fence has completed.
void GraphicsRenderQueueQueuedGraphicsInterrupt(CommandBuffer* buffer);
// Records a completion-only write-back action in the current command buffer.
// The caller submits after releasing its CommandProcessor mutex so publication
// cannot precede GPU -> CPU materialization.
void GraphicsRenderPrepareWriteBack(CommandBuffer* buffer);
enum class ComputeDispatchResult
{
	Completed,
	ProcessorWriteBackRequired,
	SubmissionCompletionRequired,
	ReaderCompletionRequired,
	// The indirect arguments cannot be read on the device: read them on the host and dispatch directly.
	IndirectArgumentsOnHost,
	// Recorded a dispatch that stores through guest addresses: complete it and
	// consume its store report before recording anything that may read those pages.
	CompletedWithGuestStores,
};
// Preparation and recording share one resource analysis. A required write-back
// or submission wait records no dispatch; retry with fresh inputs.
// A nonzero indirect_args_address takes the group counts from that guest record on
// the device and ignores the thread_group arguments. CompletedWithGuestStores
// hands the dispatch's report over in store_report.
[[nodiscard]] ComputeDispatchResult GraphicsRenderDispatchDirect(
    uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::Shader* sh_ctx, uint32_t thread_group_x,
    uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode, uint64_t indirect_args_address,
    bool processor_writeback_complete, SubmissionId* pending_submission, GuestDeviceStoreReport* store_report);
void GraphicsRenderMemoryBarrier(CommandBuffer* buffer, uint8_t producers = CommandBuffer::BarrierProducerAll);
void GraphicsRenderRenderTextureBarrier(CommandBuffer* buffer, uint64_t vaddr, uint64_t size);
void GraphicsRenderDepthStencilBarrier(CommandBuffer* buffer, uint64_t vaddr, uint64_t size);
void GraphicsRenderMemoryFree(uint64_t vaddr, uint64_t size);
void GraphicsRenderDeleteIndexBuffers();
void GraphicsRenderMemoryFlush(uint64_t vaddr, uint64_t size);

// Scratch: dump remembered KYTY_DUMP_RT color targets (paired with VideoOut frame dumps).
void GraphicsDumpRememberedRts(GraphicContext* ctx, const char* path_prefix);
// Opt-in TRACE: one-shot B10G11R11 + depth pixel stats after a present capture.
void GraphicsPeekRememberedSceneTargets(GraphicContext* ctx);

void DeleteFramebuffer(VideoOutVulkanImage* image);
void DeleteFramebuffer(DepthStencilVulkanImage* image);
void DeleteFramebuffer(RenderTextureVulkanImage* image);
void DeleteDescriptor(VulkanBuffer* buffer);
void DeleteDescriptor(TextureVulkanImage* image);
void DeleteDescriptor(StorageTextureVulkanImage* image);
void DeleteDescriptor(RenderTextureVulkanImage* image);

int GraphicsRenderAddEqEvent(Kernel::EventQueue::KernelEqueue eq, int id, void* udata);
int GraphicsRenderDeleteEqEvent(Kernel::EventQueue::KernelEqueue eq, int id);

// GDS transfers are recorded into a command-processor recording at its stream position, so they
// are ordered behind earlier work on that queue and ahead of later work. Anything but Recorded
// recorded nothing. Empty in-window spans record nothing and report Recorded.
enum class GraphicsGdsTransferResult : uint8_t
{
	Recorded,
	// A GDS span is outside the guest window, or a same-buffer copy overlaps.
	InvalidRange,
	// The guest source is unaligned or not a registered GPU mapping.
	InvalidSource,
	// The guest destination is not a registered GPU mapping.
	InvalidDestination,
	// Publication staging is exhausted: complete earlier submissions, then retry.
	StagingBudgetExhausted,
	// The recording owns the source in another form: submit and wait, then retry.
	ProcessorWriteBackRequired,
	// Another queue's incomplete submission owns the source: wait for it, then retry.
	SubmissionCompletionRequired,
	// A texture-type writer owns the source; no byte conversion is established.
	UnsupportedSource,
};

[[nodiscard]] GraphicsGdsTransferResult GraphicsRenderClearGds(CommandBuffer* buffer, uint64_t dw_offset, uint64_t dw_count,
                                                               uint32_t clear_value);
// The source is read where it is current: the guest bytes, or the device buffer whose writes on
// the recording queue are not yet written back.
[[nodiscard]] GraphicsGdsTransferResult GraphicsRenderWriteGdsFromMemory(CommandBuffer* buffer, uint64_t dw_offset, uint64_t src_vaddr,
                                                                         uint64_t dw_count, SubmissionId* dependency);
[[nodiscard]] GraphicsGdsTransferResult GraphicsRenderCopyGds(CommandBuffer* buffer, uint64_t src_dw_offset, uint64_t dst_dw_offset,
                                                              uint64_t dw_count);
// Publishes a GDS span to guest memory when the recording's submission is published.
[[nodiscard]] GraphicsGdsTransferResult GraphicsRenderReadGds(CommandBuffer* buffer, uint32_t* dst, uint64_t dw_offset, uint64_t dw_count);

// The command processor reads packet operands such as indirect arguments at record time; the guest
// bytes are current only when no GPU writer, earlier in the recording or on another queue, still
// owns newer content. Anything but Read copied nothing.
enum class GraphicsGuestReadResult : uint8_t
{
	Read,
	// The recording owns the range: submit and wait, then retry.
	ProcessorWriteBackRequired,
	// Another queue's incomplete submission owns the range: wait for it, then retry.
	SubmissionCompletionRequired,
	// A texture-type writer owns the range, or the guest bytes are unreadable.
	Unsupported,
};
[[nodiscard]] GraphicsGuestReadResult GraphicsRenderReadCurrentGuestBytes(CommandBuffer* buffer, uint64_t vaddr, void* dst, uint64_t size,
                                                                         SubmissionId* dependency);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_ */
