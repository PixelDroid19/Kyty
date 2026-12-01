#include "Emulator/Graphics/GraphicsRender.h"

#include "GraphicsRenderInternal.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/DepthStencilCopy.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GuestDeviceAddress.h"
#include "Emulator/Graphics/GraphicsOperationTrace.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/DepthMeta.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/RenderResolutionPolicy.h"
#include "Emulator/Graphics/RenderResolutionTransform.h"
#include "Emulator/Graphics/SampleLocations.h"
#include "Emulator/Graphics/FragmentTransportRuntime.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderComputeWaveRuntime.h"
#include "Emulator/Graphics/ShaderComputeWaveVulkan.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Graphics/ShaderTranslationCache.h"
#include "Emulator/Graphics/SpirvBinaryCacheStore.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/VulkanVertexInputLayout.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Log.h"
#include "Emulator/Profiler.h"


#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <utility>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

using DrawStageClock = DebugStatsClock;

uint64_t DrawStageSpanNs(DrawStageClock::time_point start, DrawStageClock::time_point end)
{
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
}

uint64_t DrawStageElapsedNs(DrawStageClock::time_point start)
{
	return DrawStageSpanNs(start, DrawStageClock::now());
}



struct VertexRecordRequirement
{
	// Records [first, records) are the only ones the draw can fetch.
	uint32_t first   = 0;
	uint32_t records = 0;
	bool     valid   = true;
};

VertexRecordRequirement ResolveLinearVertexRecords(int32_t first_vertex, uint32_t vertex_count)
{
	if (vertex_count == 0)
	{
		return {};
	}
	if (first_vertex < 0)
	{
		return {.valid = false};
	}
	const uint64_t records = static_cast<uint64_t>(first_vertex) + vertex_count;
	return records <= UINT32_MAX
	           ? VertexRecordRequirement {.first = static_cast<uint32_t>(first_vertex), .records = static_cast<uint32_t>(records)}
	           : VertexRecordRequirement {.valid = false};
}

// Smallest and largest index value; one loop per index width so it vectorizes.
template <typename Index>
[[gnu::always_inline]] static inline std::pair<uint32_t, uint32_t> IndexValueRange(const uint8_t* bytes, uint32_t index_count)
{
	Index minimum = std::numeric_limits<Index>::max();
	Index maximum = 0;
	for (uint32_t index = 0; index < index_count; ++index)
	{
		Index value = 0;
		std::memcpy(&value, bytes + static_cast<uint64_t>(index) * sizeof(Index), sizeof(Index));
		minimum = std::min(minimum, value);
		maximum = std::max(maximum, value);
	}
	return {minimum, maximum};
}

#if defined(__x86_64__) && defined(__GNUC__)
// The base x86-64 target has no unsigned 16- and 32-bit vector min/max, so the scan above runs several
// times slower than with AVX2, where the same loop needs one instruction for each.
template <typename Index>
[[gnu::target("avx2")]] static std::pair<uint32_t, uint32_t> IndexValueRangeAvx2(const uint8_t* bytes, uint32_t index_count)
{
	return IndexValueRange<Index>(bytes, index_count);
}
#endif

// Records [first, records) that indexes in [minimum, maximum] fetch after `vertex_offset`.
VertexRecordRequirement VertexRecordsOfIndexRange(uint32_t minimum, uint32_t maximum, int32_t vertex_offset)
{
	const int64_t first = static_cast<int64_t>(minimum) + vertex_offset;
	const int64_t last  = static_cast<int64_t>(maximum) + vertex_offset;
	if (first < 0 || last < 0 || last >= UINT32_MAX)
	{
		return {.valid = false};
	}
	return {.first = static_cast<uint32_t>(first), .records = static_cast<uint32_t>(last) + 1u};
}

// The longest index range one draw scans for its vertex range.
constexpr uint64_t kMaxIndexScanBytes = 16u * 1024u * 1024u;

VertexRecordRequirement ResolveIndexedVertexRecords(const void* index_addr, uint32_t index_count, VkIndexType index_type,
	                                                  int32_t vertex_offset)
{
	if (index_addr == nullptr || index_count == 0)
	{
		return {};
	}

	const uint32_t element_size = index_type == VK_INDEX_TYPE_UINT16 ? 2u : (index_type == VK_INDEX_TYPE_UINT32 ? 4u : 0u);
	if (element_size == 0 || index_count > UINT64_MAX / element_size)
	{
		return {.valid = false};
	}
	const uint64_t byte_count = static_cast<uint64_t>(index_count) * element_size;
	const uint64_t address = reinterpret_cast<uint64_t>(index_addr);
	if (byte_count > kMaxIndexScanBytes ||
	    GpuMemoryGetAllocatedRangePrefix(address, byte_count) != byte_count)
	{
		return {};
	}

	const auto range = GraphicsRenderIndexValueRange(index_addr, index_count, element_size);
	return VertexRecordsOfIndexRange(range.first, range.second, vertex_offset);
}

// Indexes whose guest memory holds their current bytes are read from its imported pages,
// like the vertex streams. The range is one the draw can scan for its vertex range.
bool ResolveGuestIndexPages(uint64_t index_addr, uint64_t index_size, VkIndexType index_type,
                            VkBuffer* pages, VkDeviceSize* offset)
{
	const uint64_t element_size = index_type == VK_INDEX_TYPE_UINT16 ? 2u : 4u;
	VkBuffer       found        = nullptr;
	VkDeviceSize   found_offset = 0;
	if (index_size == 0 || index_size > kMaxIndexScanBytes ||
	    !GuestDeviceAddressResolveDrawInput(g_render_ctx->GetGraphicCtx(), index_addr, index_size, &found,
	                                        &found_offset) ||
	    found_offset % element_size != 0 || !GpuMemoryRangeHoldsGuestBytes(index_addr, index_size))
	{
		return false;
	}
	*pages  = found;
	*offset = found_offset;
	return true;
}

// The same range over an index snapshot the recording bound. Those are the
// indexes the GPU reads, and a snapshot whose bytes did not change keeps its range.
VertexRecordRequirement ResolveSnapshotIndexedVertexRecords(CommandBuffer* buffer, const VulkanBuffer* snapshot, uint64_t index_addr,
                                                            uint32_t index_count, VkIndexType index_type, int32_t vertex_offset)
{
	EXIT_IF(index_type != VK_INDEX_TYPE_UINT16 && index_type != VK_INDEX_TYPE_UINT32);
	const uint32_t element_size = index_type == VK_INDEX_TYPE_UINT16 ? 2u : 4u;
	uint32_t       minimum      = 0;
	uint32_t       maximum      = 0;
	EXIT_IF(!buffer->TransientSnapshotIndexRange(snapshot, index_addr, element_size, index_count, &minimum, &maximum));
	return VertexRecordsOfIndexRange(minimum, maximum, vertex_offset);
}

uint32_t ResolveVertexClipProbeDescriptorSet(const ShaderVertexInputInfo& vs_input_info,
	                                           const ShaderPixelInputInfo& ps_input_info)
{
	uint32_t descriptor_set = 0;
	if (ShaderBindRequiresDescriptorSet(vs_input_info.bind))
	{
		EXIT_IF(vs_input_info.bind.descriptor_set_slot != descriptor_set);
		descriptor_set++;
	}
	if (ShaderBindRequiresDescriptorSet(ps_input_info.bind))
	{
		EXIT_IF(ps_input_info.bind.descriptor_set_slot != descriptor_set);
		descriptor_set++;
	}
	EXIT_IF(descriptor_set > 2u);
	return descriptor_set;
}

// The probe selectors are launch-time diagnostic variables. Without one, every
// resolver returns its disabled config, so draws skip their getenv scans.
bool DrawProbeSelectorSet()
{
	static const bool set = []
	{
		for (const char* name: {"KYTY_VS_CLIP_PROBE", "KYTY_FS_TAP", "KYTY_PS_INPUT0_PROBE", "KYTY_PS_SAMPLE_PROBE", "KYTY_PS_MRT_PROBE"})
		{
			const char* value = std::getenv(name);
			if (value != nullptr && value[0] != '\0')
			{
				return true;
			}
		}
		return false;
	}();
	return set;
}

void ValidatePixelProbeSelection(const HW::PixelShaderInfo& pixel_shader_info, const HW::ShaderRegisters& shader_regs,
	                              ShaderVertexInputInfo* vs_input_info, ShaderPixelInputInfo* ps_input_info)
{
	EXIT_IF(vs_input_info == nullptr || ps_input_info == nullptr);
	const auto kind = ps_input_info->input0_probe.kind;
	if (!ps_input_info->input0_probe.enabled ||
	    (kind != ShaderPixelProbeKind::SampleResult && kind != ShaderPixelProbeKind::FinalMrtResult))
	{
		return;
	}
	const uint64_t present = static_cast<uint64_t>(std::max(0, WindowGetPresentedFrameNum()));
	if (!VertexClipProbeStagesCanReserveAtPresent(vs_input_info->clip_probe, ps_input_info->input0_probe, present))
	{
		return;
	}

	// Validate once at the candidate one-shot draw, before the host descriptor is
	// added to either stage. A bad ordinal leaves the ordinary PS untouched.
	const auto code = ShaderParsePS(&pixel_shader_info, &shader_regs);
	const bool valid_instruction = kind == ShaderPixelProbeKind::SampleResult
	                                   ? ShaderPixelSampleProbeMatchesInstruction(code, ps_input_info->input0_probe)
	                                   : ShaderPixelMrtProbeMatchesInstruction(code, *ps_input_info,
	                                                                          ps_input_info->input0_probe);
	if (!VertexClipProbeValidatePairedPixelInstruction(
	        valid_instruction, &vs_input_info->clip_probe, &ps_input_info->input0_probe))
	{
		vs_input_info->clip_probe_descriptor_set   = kVertexClipProbeInvalidDescriptorSet;
		ps_input_info->input0_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
	}
}

VertexClipProbeRenderer* ReserveVertexClipProbe(CommandBuffer* buffer, ShaderVertexInputInfo* vs_input_info,
	                                             ShaderPixelInputInfo* ps_input_info, uint64_t checksum, uint64_t pixel_checksum,
	                                             bool indexed, uint32_t guest_count, const RenderDepthInfo& depth_info,
	                                             const RenderColorInfo& color_info, const VulkanFramebuffer& framebuffer)
{
	EXIT_IF(buffer == nullptr || vs_input_info == nullptr || ps_input_info == nullptr || g_render_ctx == nullptr);
	const uint64_t present = static_cast<uint64_t>(std::max(0, WindowGetPresentedFrameNum()));
	const bool vertex_probe_selected = vs_input_info->clip_probe.enabled;
	const bool pixel_probe_selected  = ps_input_info->input0_probe.enabled;
	if (!VertexClipProbeStagesCanReserveAtPresent(vs_input_info->clip_probe, ps_input_info->input0_probe, present))
	{
		// Both stages share one process-wide lifecycle and raw buffer. Do not let
		// an earlier stage consume the one-shot before its selected peer reaches
		// its own threshold; the effective combined threshold is the maximum.
		vs_input_info->clip_probe                 = {};
		vs_input_info->clip_probe_descriptor_set  = kVertexClipProbeInvalidDescriptorSet;
		ps_input_info->input0_probe                = {};
		ps_input_info->input0_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
		return nullptr;
	}
	if (!vertex_probe_selected)
	{
		vs_input_info->clip_probe                = {};
		vs_input_info->clip_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
	}
	if (!pixel_probe_selected)
	{
		ps_input_info->input0_probe                = {};
		ps_input_info->input0_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
	}
	const bool vertex_probe_enabled = vs_input_info->clip_probe.enabled;
	const bool pixel_probe_enabled  = ps_input_info->input0_probe.enabled;
	EXIT_IF(pixel_probe_enabled && !ps_input_info->stage_enabled);
	if (!vertex_probe_enabled && !pixel_probe_enabled)
	{
		return nullptr;
	}

	const uint32_t descriptor_set = ResolveVertexClipProbeDescriptorSet(*vs_input_info, *ps_input_info);
	const uint64_t vertex_diagnostic_identity = VertexClipProbeDiagnosticIdentity(descriptor_set);
	const uint64_t pixel_diagnostic_identity =
	    ps_input_info->input0_probe.kind == ShaderPixelProbeKind::SampleResult
	        ? PixelSampleProbeDiagnosticIdentity(descriptor_set, ps_input_info->input0_probe.sample_ordinal,
	                                             ps_input_info->input0_probe.sparse_subgroup)
	        : ps_input_info->input0_probe.kind == ShaderPixelProbeKind::FinalMrtResult
	              ? PixelMrtProbeDiagnosticIdentity(descriptor_set, ps_input_info->input0_probe.mrt_target,
	                                                ps_input_info->input0_probe.export_ordinal)
	              : VertexClipProbeDiagnosticIdentity(descriptor_set);
	EXIT_IF(vertex_diagnostic_identity == 0 || pixel_diagnostic_identity == 0 ||
	        (vertex_probe_enabled && !vs_input_info->clip_probe.draw_scoped) ||
	        (pixel_probe_enabled && (!ps_input_info->input0_probe.draw_scoped ||
	                                 ps_input_info->input0_probe.kind == ShaderPixelProbeKind::None)));
	if (vertex_probe_enabled)
	{
		vs_input_info->clip_probe_descriptor_set      = descriptor_set;
		vs_input_info->clip_probe.diagnostic_identity = vertex_diagnostic_identity;
	}
	if (pixel_probe_enabled)
	{
		ps_input_info->input0_probe_descriptor_set      = descriptor_set;
		ps_input_info->input0_probe.diagnostic_identity = pixel_diagnostic_identity;
	}

	auto* probe_renderer = g_render_ctx->GetVertexClipProbeRenderer();
	EXIT_IF(probe_renderer == nullptr);
	const uint32_t pixel_probe_ordinal = ps_input_info->input0_probe.kind == ShaderPixelProbeKind::FinalMrtResult
	                                         ? ps_input_info->input0_probe.export_ordinal
	                                         : ps_input_info->input0_probe.sample_ordinal;
	const uint32_t attachment_target = ps_input_info->input0_probe.mrt_target;
	const VkAttachmentLoadOp attachment_load_op = attachment_target < VulkanFramebuffer::TARGETS_MAX
	                                                  ? framebuffer.color_load_op[attachment_target]
	                                                  : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	const VkImageLayout attachment_initial_layout = attachment_target < VulkanFramebuffer::TARGETS_MAX
	                                                    ? framebuffer.color_initial_layout[attachment_target]
	                                                    : VK_IMAGE_LAYOUT_UNDEFINED;
	if (!probe_renderer->Reserve(g_render_ctx->GetGraphicCtx(), buffer, checksum, indexed, guest_count, descriptor_set,
	                            pixel_checksum, vertex_probe_enabled, pixel_probe_enabled, true,
	                            depth_info.depth_test_enable, depth_info.stencil_test_enable,
	                            depth_info.depth_bounds_test_enable, ps_input_info->input0_probe.kind,
	                            pixel_probe_ordinal, ps_input_info->input0_probe.match_ordinal,
	                            ps_input_info->input0_probe.mrt_target, ps_input_info->input0_probe.sparse_subgroup,
	                            ps_input_info->input0_probe.attachment_readback,
	                            ps_input_info->input0_probe.attachment_min_invocations, &color_info, attachment_load_op,
	                            attachment_initial_layout))
	{
		// A completed or already-reserved process-wide diagnostic must remain an
		// ordinary draw before any shader/pipeline identity is observed.
		vs_input_info->clip_probe                = {};
		vs_input_info->clip_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
		ps_input_info->input0_probe                = {};
		ps_input_info->input0_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
		return nullptr;
	}
	if (pixel_probe_enabled && ps_input_info->input0_probe.kind == ShaderPixelProbeKind::FinalMrtResult)
	{
		TraceRenderTargetLifetimeSelectProbeColor(color_info, attachment_target, pixel_probe_ordinal);
	}
	return probe_renderer;
}

bool DispatchTextureExtentMatches(const ShaderComputeInputInfo& input, const char* specification)
{
	if (specification == nullptr || specification[0] == '\0')
	{
		return true;
	}

	uint32_t width  = 0;
	uint32_t height = 0;
	if (std::sscanf(specification, "%ux%u", &width, &height) != 2 || width == 0u || height == 0u)
	{
		return false;
	}

	for (int index = 0; index < input.bind.textures2D.textures_num; ++index)
	{
		const auto& texture = input.bind.textures2D.desc[index].texture;
		if (texture.Width5() + 1u == width && texture.Height5() + 1u == height)
		{
			return true;
		}
	}
	return false;
}

// Returns the read-only descriptor that samples the bound depth attachment, or nullptr.
static const ShaderTextureDescriptor* FindSampledDepthAttachment(CommandBuffer* buffer, const RenderDepthInfo& depth,
                                                                 const ShaderBindResources& bind)
{
	if (buffer == nullptr || depth.vulkan_buffer == nullptr)
	{
		return nullptr;
	}
	const bool gen5 = Config::IsNextGen();
	for (int i = 0; i < bind.textures2D.textures_num; ++i)
	{
		const auto& descriptor = bind.textures2D.desc[i];
		if (descriptor.usage != ShaderTextureUsage::ReadOnly)
		{
			continue;
		}
		const auto& resource = descriptor.texture;
		if ((gen5 && resource.TileMode() != 24u) || (!gen5 && resource.TileMode() != 2u))
		{
			continue;
		}
		const uint64_t address = gen5 ? resource.Base40() : resource.Base38();
		if (address == 0u)
		{
			continue;
		}
		const auto aliases = FindDepthStencil(buffer, address, 1u, false);
		for (auto* alias: aliases)
		{
			if (alias == depth.vulkan_buffer)
			{
				return &descriptor;
			}
		}
	}
	return nullptr;
}

DepthStencilAttachmentAccess ResolveDrawDepthStencilAccess(CommandBuffer* buffer, const RenderDepthInfo& depth,
	                                                        const ShaderBindResources& vertex_bind,
	                                                        const ShaderBindResources& pixel_bind, const HW::Shader& sh_ctx)
{
	const auto* sampled       = FindSampledDepthAttachment(buffer, depth, vertex_bind);
	const bool  pixel_sampled = sampled == nullptr;
	if (pixel_sampled)
	{
		sampled = FindSampledDepthAttachment(buffer, depth, pixel_bind);
	}
	const bool store_op_none = g_render_ctx->GetGraphicCtx()->load_store_op_none_supported;
	const auto access        = ResolveDepthStencilAttachmentAccess(depth, sampled != nullptr, store_op_none);
	if (access == DepthStencilAttachmentAccess::Unsupported)
	{
		const auto& t = sampled->texture;
		EXIT("same-draw depth sampling conflicts with attachment writes: depth{addr=0x%012" PRIx64 " size=0x%" PRIx64
		     " %ux%u vk_format=%u slices=%u..%u clear=%d/%d write=%d suppress=%d test=%d stencil_test=%d} store_op_none=%d "
		     "sampled{stage=%s slot=%d op=%u addr=0x%012" PRIx64 " fmt=%u %ux%u type=%u tile=%u levels=%u..%u array=%u depth=%u} "
		     "vs=0x%016" PRIx64 " ps=0x%016" PRIx64 "\n",
		     depth.depth_buffer_vaddr, depth.depth_buffer_size, depth.width, depth.height, static_cast<uint32_t>(depth.format),
		     depth.slice_start, depth.slice_max, depth.depth_clear_enable ? 1 : 0, depth.stencil_clear_enable ? 1 : 0,
		     depth.depth_write_enable ? 1 : 0, depth.suppress_depth_write ? 1 : 0, depth.depth_test_enable ? 1 : 0,
		     depth.stencil_test_enable ? 1 : 0, store_op_none ? 1 : 0, pixel_sampled ? "ps" : "vs", sampled->slot,
		     static_cast<uint32_t>(sampled->sample_operation), t.Base40(), static_cast<uint32_t>(t.Format()),
		     t.Width5() + 1u, t.Height5() + 1u, static_cast<uint32_t>(t.Type()), static_cast<uint32_t>(t.TileMode()),
		     static_cast<uint32_t>(t.BaseLevel()), static_cast<uint32_t>(t.LastLevel()), static_cast<uint32_t>(t.BaseArray5()),
		     static_cast<uint32_t>(t.Depth()), sh_ctx.GetVs().gs_regs.chksum, sh_ctx.GetPs().ps_regs.chksum);
	}
	if (access != DepthStencilAttachmentAccess::Writable)
	{
		InitializeReadOnlyDepthFirstUse(buffer, depth);
	}
	return access;
}

} // namespace

std::pair<uint32_t, uint32_t> GraphicsRenderIndexValueRange(const void* indexes, uint32_t count, uint32_t element_size)
{
	EXIT_IF(indexes == nullptr || (element_size != 2u && element_size != 4u));
	const auto* bytes = static_cast<const uint8_t*>(indexes);
#if defined(__x86_64__) && defined(__GNUC__)
	static const bool avx2 = __builtin_cpu_supports("avx2");
	if (avx2)
	{
		return element_size == 2u ? IndexValueRangeAvx2<uint16_t>(bytes, count) : IndexValueRangeAvx2<uint32_t>(bytes, count);
	}
#endif
	return element_size == 2u ? IndexValueRange<uint16_t>(bytes, count) : IndexValueRange<uint32_t>(bytes, count);
}

// DrawIndex, DrawIndexAuto, DispatchDirect, depth-stencil copy

void GraphicsRenderDepthStencilCopy(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg,
                                           HW::Shader* sh_ctx, uint32_t index_count, uint32_t index_type_and_size,
	                                       const void* index_addr, uint32_t instance_count, int32_t vertex_offset_add,
	                                       uint32_t first_instance, SubmissionId* pending_submission);
// Selects the dual-source (SRC1) lowering for one draw. Guest state is resolved first. The format
// query runs only for a candidate on a device where dual-source blending is enabled.
static bool ResolveDrawDualSourceBlend(const HW::Context* ctx, const HW::PixelShaderInfo& ps, const RenderColorInfo& color,
                                const ShaderPixelInputInfo& ps_input_info)
{
	const auto* gctx = g_render_ctx->GetGraphicCtx();
	if (gctx == nullptr)
	{
		return false;
	}
	State::DualSourceBlendInputs in;
	in.blend0                           = ctx->GetBlendControl(0);
	in.blend_bypass0                    = ctx->GetRenderTarget(0).info.blend_bypass;
	in.slot0_active                     = RenderColorSlotActive(color, 0) && color.attachment[0].attachment_format != VK_FORMAT_UNDEFINED;
	in.targets_num                      = color.targets_num;
	in.program_admitted                 = Config::IsNextGen() && ps_input_info.stage_enabled && !ps.ps_embedded;
	in.null_exports_only                = ps_input_info.has_only_null_exports;
	in.exports                          = &ps_input_info.color_exports;
	in.output_mode                      = ps_input_info.target_output_mode;
	in.output_order                     = ps_input_info.target_output_order;
	in.host_dual_source_enabled         = gctx->blend_capabilities.enabled.dual_source_blend == VK_TRUE;
	in.host_max_dual_source_attachments = gctx->blend_capabilities.max_dual_source_attachments;
	// Optimistic first pass: every host input except the format is checked without a driver query.
	in.target0_blendable = true;
	if (State::ResolveDualSourceBlend(in) != State::DualSourceBlendDecision::Eligible)
	{
		return false;
	}
	VkFormatProperties format_properties {};
	vkGetPhysicalDeviceFormatProperties(gctx->physical_device, color.attachment[0].attachment_format, &format_properties);
	in.target0_blendable = (format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0u;
	return State::ResolveDualSourceBlend(in) == State::DualSourceBlendDecision::Eligible;
}

static bool vertex_shader_is_disabled(HW::Shader* sh_ctx)
{
	if (const auto& vs = sh_ctx->GetVs();
	    !vs.vs_embedded && ((vs.vs_regs.data_addr != 0 && ShaderIsDisabled(vs.vs_regs.data_addr)) ||
	                        (vs.vs_regs.data_addr == 0 && vs.gs_regs.data_addr == 0 && vs.es_regs.data_addr != 0 &&
	                         vs.gs_regs.chksum != 0 && ShaderIsDisabled2(vs.es_regs.data_addr, vs.gs_regs.chksum))))
	{
		return true;
	}
	return false;
}

static const char* shader_disable_reason(HW::Shader* sh_ctx)
{
	if (vertex_shader_is_disabled(sh_ctx))
	{
		return "vs";
	}

	if (const auto& ps = sh_ctx->GetPs();
	    !ps.ps_embedded && ((ps.ps_regs.chksum == 0 && ShaderIsDisabled(ps.ps_regs.data_addr)) ||
	                        (ps.ps_regs.chksum != 0 && ShaderIsDisabled2(ps.ps_regs.data_addr, ps.ps_regs.chksum))))
	{
		return "ps";
	}

	return nullptr;
}

static bool StorageSeedOffsetBoundsMatch(const ShaderStorageImageTileCoverage& coverage,
                                         const ShaderBufferResource& resource, uint64_t width, uint64_t height)
{
	const uint64_t address = resource.Base48();
	const uint64_t declared_size = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
	if (coverage.origin_byte_offset == -1 && coverage.bounds_byte_offset == 0u)
	{
		uint32_t bounds[2] {};
		return address != 0u && declared_size >= sizeof(bounds) &&
		       GpuMemoryCaptureSnapshotReadOnlyBuffer(address, sizeof(bounds), bounds) &&
		       bounds[0] == width && bounds[1] == height;
	}
	if (coverage.origin_byte_offset < 0 || coverage.bounds_byte_offset < 8u ||
	    (coverage.bounds_byte_offset & 3u) != 0u)
	{
		return false;
	}
	const uint64_t origin_offset = static_cast<uint32_t>(coverage.origin_byte_offset);
	uint32_t origin_and_bounds[4] {};
	if (origin_offset != static_cast<uint64_t>(coverage.bounds_byte_offset) - 8u ||
	    address == 0u || (address & 3u) != 0u || origin_offset > declared_size ||
	    sizeof(origin_and_bounds) > declared_size - origin_offset || address > UINT64_MAX - origin_offset)
	{
		return false;
	}
	return GpuMemoryCaptureSnapshotReadOnlyBuffer(address + origin_offset, sizeof(origin_and_bounds), origin_and_bounds) &&
	       origin_and_bounds[0] == 0u && origin_and_bounds[1] == 0u &&
	       origin_and_bounds[2] == width && origin_and_bounds[3] == height;
}

static bool StorageSeedInputsAreDisjoint(const ShaderBindResources& bind, const ShaderTextureResource& texture,
                                         uint32_t width, uint32_t height)
{
	// This proof covers a single linear image. Its inputs must retain their
	// original bytes rather than alias an image whose initialization is omitted.
	if (texture.Type() != 9u || texture.TileMode() != 0u || texture.MaxMip() != 0u ||
	    texture.BCSwizzle() != 0u || texture.MetaCompress() || texture.WriteCompress() ||
	    ShaderGen5TextureIsBlockCompressed(texture.Format()))
	{
		return false;
	}
	const uint32_t bytes_per_element = ShaderGen5TextureBytesPerElement(texture.Format());
	if (bytes_per_element == 0u)
	{
		return false;
	}
	const uint32_t pitch = ShaderGen5ResolveLinearPitch(width, texture.Format(), texture.Type(), texture.fields[4]);
	const uint64_t image_address = texture.Base40();
	const uint64_t image_size = static_cast<uint64_t>(pitch) * height * bytes_per_element;
	if (pitch < width || image_address == 0u || image_size == 0u ||
	    image_address > UINT64_MAX - image_size)
	{
		return false;
	}
	for (int i = 0; i < bind.storage_buffers.buffers_num; ++i)
	{
		const auto& resource = bind.storage_buffers.buffers[i];
		const uint64_t address = resource.Base48();
		const uint64_t size = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
		if (!ShaderStorageUsageIsReadOnly(bind.storage_buffers.usages[i]) || address == 0u || size == 0u ||
		    address > UINT64_MAX - size || (address < image_address + image_size && image_address < address + size))
		{
			return false;
		}
	}
	return true;
}

uint64_t ShaderComputeStorageSeedSkipMask(const ShaderComputeInputInfo& input_info, bool next_gen, uint32_t groups_x,
                                          uint32_t groups_y, uint32_t groups_z)
{
	if (!next_gen || input_info.storage_image_write_only_mask == 0u ||
	    input_info.bind.textures2D.textures_num < 0 ||
	    input_info.bind.textures2D.textures_num > ShaderTextureResources::RES_MAX ||
	    input_info.bind.storage_buffers.buffers_num < 0 ||
	    input_info.bind.storage_buffers.buffers_num > ShaderStorageResources::BUFFERS_MAX)
	{
		return 0u;
	}

	const uint64_t global_z = static_cast<uint64_t>(groups_z) * input_info.threads_num[2];
	uint64_t       result   = 0u;
	for (int i = 0; i < input_info.bind.textures2D.textures_num; ++i)
	{
		const auto& descriptor = input_info.bind.textures2D.desc[i];
		if ((input_info.storage_image_write_only_mask & (uint64_t {1} << static_cast<uint32_t>(i))) == 0u ||
		    !descriptor.textures2d_without_sampler)
		{
			continue;
		}

		const auto shape = ShaderResolvedSampledTextureShape(descriptor);
		const auto& coverage = input_info.storage_image_tile_coverage[i];
		if (coverage.width == 0u || coverage.height == 0u)
		{
			continue;
		}
		const uint64_t global_x = static_cast<uint64_t>(groups_x) * coverage.width;
		const uint64_t global_y = static_cast<uint64_t>(groups_y) * coverage.height;
		const uint64_t width  = static_cast<uint64_t>(descriptor.texture.Width5()) + 1u;
		const uint64_t height = static_cast<uint64_t>(descriptor.texture.Height5()) + 1u;
		const uint64_t depth  = shape == ShaderGen5SampledTextureShape::TwoDimensional ? 1u :
		                       static_cast<uint64_t>(descriptor.texture.Depth()) + 1u;
		if (coverage.origin_byte_offset >= 0 &&
		    ((input_info.dispatch_mode & 1u) == 0u || (input_info.dispatch_mode & 2u) != 0u || input_info.thread_limits_used ||
		     shape != ShaderGen5SampledTextureShape::TwoDimensional ||
		     !StorageSeedInputsAreDisjoint(input_info.bind, descriptor.texture, static_cast<uint32_t>(width),
		                                   static_cast<uint32_t>(height))))
		{
			continue;
		}
		if (coverage.bounds_storage_buffer_index < 0 &&
		    (coverage.origin_byte_offset != -1 || coverage.bounds_byte_offset != 0u))
		{
			continue;
		}
		if (coverage.bounds_storage_buffer_index >= 0)
		{
			const auto& buffers = input_info.bind.storage_buffers;
			const int bounds_index = coverage.bounds_storage_buffer_index;
			if (bounds_index >= buffers.buffers_num)
			{
				continue;
			}
			if (!StorageSeedOffsetBoundsMatch(coverage, buffers.buffers[bounds_index], width, height))
			{
				continue;
			}
		}
		if (global_x <= UINT32_MAX && global_y <= UINT32_MAX && global_x >= width && global_y >= height && global_z >= depth)
		{
			result |= uint64_t {1} << static_cast<uint32_t>(i);
		}
	}
	if (result != 0u)
	{
		static const bool dump = std::getenv("KYTY_DUMP_STORAGE_SEED_SKIP") != nullptr;
		static std::atomic_uint32_t logged {0};
		if (dump && logged.fetch_add(1, std::memory_order_relaxed) < 32u)
		{
			KYTY_LOG_DEBUG("KYTY_STORAGE_SEED_SKIP mask=0x%016" PRIx64 "\n", result);
		}
	}
	return result;
}

static void MaybeDumpAutoDrawSkip(const char* reason, uint32_t index_count, uint64_t draw_modifier)
{
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env == nullptr || !DumpDrawFrameSelected())
	{
		return;
	}
	static uint32_t logs = 0;
	if (logs >= 32u)
	{
		return;
	}
	++logs;
	KYTY_LOG_DEBUG( "KYTY_DUMP_DRAW_SKIP_AUTO reason=%s count=%u modifier=0x%016" PRIx64 "\n", reason, index_count,
	             draw_modifier);
}

static void MaybeDumpIndexDrawSkip(const char* reason, uint32_t index_count, uint64_t draw_modifier, uint32_t type)
{
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env == nullptr || !DumpDrawFrameSelected())
	{
		return;
	}
	static uint32_t logs = 0;
	if (logs >= 32u)
	{
		return;
	}
	++logs;
	KYTY_LOG_DEBUG( "KYTY_DUMP_DRAW_SKIP_INDEX reason=%s count=%u modifier=0x%016" PRIx64 " type=%u\n", reason, index_count,
	             draw_modifier, type);
}

static bool PixelShaderSnapshotSelected(uint64_t shader_id)
{
	static const char* selector = std::getenv("KYTY_DUMP_PS_ID");
	static uint64_t    selected = 0;
	static bool        parsed   = false;
	if (!parsed)
	{
		parsed = true;
		if (selector != nullptr && selector[0] != '\0')
		{
			char* end = nullptr;
			selected  = std::strtoull(selector, &end, 16);
			if (end == selector || *end != '\0')
			{
				selected = 0;
			}
		}
	}
	return selected != 0 && shader_id == selected && DumpDrawFrameSelected();
}

static uint64_t PixelShaderSnapshotHash(const ShaderPixelInputInfo& input)
{
	uint64_t hash = 1469598103934665603ull;
	const auto append = [&hash](const void* data, size_t size) {
		const auto* bytes = static_cast<const uint8_t*>(data);
		for (size_t i = 0; i < size; ++i)
		{
			hash ^= bytes[i];
			hash *= 1099511628211ull;
		}
	};

	const auto& buffers = input.bind.storage_buffers;
	append(&buffers.buffers_num, sizeof(buffers.buffers_num));
	for (int i = 0; i < buffers.buffers_num; ++i)
	{
		const auto& resource = buffers.buffers[i];
		append(resource.fields, sizeof(resource.fields));
		append(&buffers.slots[i], sizeof(buffers.slots[i]));
		append(&buffers.start_register[i], sizeof(buffers.start_register[i]));
		const uint64_t address   = Config::IsNextGen() ? resource.Base48() : resource.Base44();
		const uint64_t declared  = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
		const uint64_t requested = std::min<uint64_t>(declared, 64u);
		const uint64_t readable  = address != 0 && requested != 0 ? GpuMemoryGetAllocatedRangePrefix(address, requested) : 0;
		if (readable != 0)
		{
			append(reinterpret_cast<const void*>(static_cast<uintptr_t>(address)), static_cast<size_t>(readable));
		}
	}

	const auto& textures = input.bind.textures2D;
	append(&textures.textures_num, sizeof(textures.textures_num));
	for (int i = 0; i < textures.textures_num; ++i)
	{
		append(textures.desc[i].texture.fields, sizeof(textures.desc[i].texture.fields));
	}
	const auto& samplers = input.bind.samplers;
	append(&samplers.samplers_num, sizeof(samplers.samplers_num));
	for (int i = 0; i < samplers.samplers_num; ++i)
	{
		append(samplers.samplers[i].fields, sizeof(samplers.samplers[i].fields));
	}
	return hash;
}

static void MaybeDumpPixelShaderTextureBytes(uint64_t shader_id, int index, const ShaderTextureResource& resource)
{
	if (static const char* env = std::getenv("KYTY_DUMP_PS_BYTES"); env == nullptr || !Config::IsNextGen() || resource.TileMode() != 5u)
	{
		return;
	}

	const uint32_t width  = static_cast<uint32_t>(resource.Width5()) + 1u;
	const uint32_t height = static_cast<uint32_t>(resource.Height5()) + 1u;
	const uint32_t levels = static_cast<uint32_t>(resource.MaxMip()) + 1u;
	Gen5TextureMipLayout layout {};
	if (!Gen5GetStandard4KBTextureMipLayout(resource.Format(), width, height, width, levels, &layout))
	{
		return;
	}
	const uint32_t base_level = resource.BaseLevel();
	if (base_level >= layout.levels)
	{
		return;
	}
	const auto&    level       = layout.level[base_level];
	const uint64_t address     = resource.Base40();
	const uint64_t source_addr = address + level.tiled_offset;
	const uint64_t readable    = GpuMemoryGetAllocatedRangePrefix(source_addr, level.tiled_size);
	if (readable != level.tiled_size)
	{
		return;
	}

	static std::set<uint64_t> dumped;
	const uint64_t key = shader_id ^ (static_cast<uint64_t>(index) << 56u) ^ source_addr;
	if (dumped.size() >= 16u || !dumped.insert(key).second)
	{
		return;
	}

	char file_path[192];
	std::snprintf(file_path, sizeof(file_path), "/tmp/kyty-ps-bytes-%d-%ux%u-%012" PRIx64 ".bin", index, width, height,
	              source_addr);
	if (FILE* file = std::fopen(file_path, "wb"); file != nullptr)
	{
		const size_t written = std::fwrite(reinterpret_cast<const void*>(static_cast<uintptr_t>(source_addr)), 1,
		                                   static_cast<size_t>(level.tiled_size), file);
		std::fclose(file);
		KYTY_LOG_INFO(
		             "KYTY_DUMP_PS_BYTES index=%d path=%s allocation=0x%012" PRIx64 " level=%u offset=%u bytes=%u complete=%u\n",
		             index, file_path, address, base_level, level.tiled_offset, level.tiled_size,
		             written == level.tiled_size ? 1u : 0u);
	}
}

static void MaybeDumpPixelShaderSnapshot(const char* path, const HW::Shader& sh, const ShaderPixelInputInfo& input,
	                                      uint32_t count, uint32_t primitive_type)
{
	const auto& ps = sh.GetPs();
	if (!PixelShaderSnapshotSelected(ps.ps_regs.chksum))
	{
		return;
	}

	static std::set<uint64_t> seen;
	static uint32_t           logs  = 0;
	uint32_t                  limit = 128u;
	if (static const char* env_limit = std::getenv("KYTY_DUMP_PS_LIMIT"); env_limit != nullptr && env_limit[0] != '\0')
	{
		const auto parsed = std::strtoul(env_limit, nullptr, 10);
		if (parsed > 0u && parsed <= 4096u)
		{
			limit = static_cast<uint32_t>(parsed);
		}
	}
	const uint64_t snapshot_hash = PixelShaderSnapshotHash(input);
	if (logs >= limit || !seen.insert(snapshot_hash).second)
	{
		return;
	}
	++logs;

	KYTY_LOG_DEBUG(
	             "KYTY_DUMP_PS_SNAPSHOT path=%s ordinal=%u hash=0x%016" PRIx64 " count=%u prim=%u addr=0x%012" PRIx64
	             " id=0x%016" PRIx64 " buffers=%d textures=%d\n",
	             path, logs, snapshot_hash, count, primitive_type, ps.ps_regs.data_addr, ps.ps_regs.chksum,
	             input.bind.storage_buffers.buffers_num, input.bind.textures2D.textures_num);

	const auto& buffers = input.bind.storage_buffers;
	for (int i = 0; i < buffers.buffers_num; ++i)
	{
		const auto& resource  = buffers.buffers[i];
		const uint64_t address = Config::IsNextGen() ? resource.Base48() : resource.Base44();
		const uint64_t declared = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
		const uint64_t requested = std::min<uint64_t>(declared, 64u);
		const uint64_t readable = address != 0 && requested != 0 ? GpuMemoryGetAllocatedRangePrefix(address, requested) : 0;
		KYTY_LOG_DEBUG(
		             "KYTY_DUMP_PS_BUFFER index=%d slot=%d reg=%d usage=%u access=%u source=%u desc=%08x,%08x,%08x,%08x"
		             " addr=0x%012" PRIx64 " stride=%u records=%u bytes=%" PRIu64 " readable=%" PRIu64 " words=",
		             i, buffers.slots[i], buffers.start_register[i], static_cast<unsigned>(buffers.usages[i]),
		             static_cast<unsigned>(buffers.accesses[i]), static_cast<unsigned>(buffers.sources[i]), resource.fields[0],
		             resource.fields[1], resource.fields[2], resource.fields[3], address, resource.Stride(), resource.NumRecords(),
		             declared, readable);
		const auto* words = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(address));
		for (uint64_t word = 0; word < readable / sizeof(uint32_t); ++word)
		{
			KYTY_LOG_DEBUG( "%s%08x", word == 0 ? "" : ",", words[word]);
		}
		KYTY_LOG_DEBUG( "\n");
	}

	const auto& textures = input.bind.textures2D;
	for (int i = 0; i < textures.textures_num; ++i)
	{
		const auto& descriptor = textures.desc[i];
		const auto& resource   = descriptor.texture;
		KYTY_LOG_DEBUG(
		             "KYTY_DUMP_PS_TEXTURE index=%d slot=%d reg=%d usage=%u desc=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x"
		             " addr=0x%012" PRIx64 " size=%ux%u format=%u type=%u tile=%u\n",
		             i, descriptor.slot, descriptor.start_register, static_cast<unsigned>(descriptor.usage), resource.fields[0],
		             resource.fields[1], resource.fields[2], resource.fields[3], resource.fields[4], resource.fields[5],
		             resource.fields[6], resource.fields[7], resource.Base40(), static_cast<uint32_t>(resource.Width5()) + 1u,
		             static_cast<uint32_t>(resource.Height5()) + 1u, resource.Format(), resource.Type(), resource.TileMode());
		MaybeDumpPixelShaderTextureBytes(ps.ps_regs.chksum, i, resource);
	}

	const auto& samplers = input.bind.samplers;
	for (int i = 0; i < samplers.samplers_num; ++i)
	{
		const auto& resource = samplers.samplers[i];
		KYTY_LOG_DEBUG(
		             "KYTY_DUMP_PS_SAMPLER index=%d slot=%d reg=%d desc=%08x,%08x,%08x,%08x force_degamma=%u skip_degamma=%u"
		             " min=%u max=%u lod_bias=%u mag=%u min_filter=%u mip=%u\n",
		             i, samplers.slots[i], samplers.start_register[i], resource.fields[0], resource.fields[1], resource.fields[2],
		             resource.fields[3], resource.ForceDegamma() ? 1u : 0u, resource.SkipDegamma() ? 1u : 0u, resource.MinLod(),
		             resource.MaxLod(), resource.LodBias(), resource.XyMagFilter(), resource.XyMinFilter(), resource.MipFilter());
	}
}

static void MaybeDumpVideoDrawReady(const char* path, const HW::Shader& sh, const ShaderPixelInputInfo& ps_input,
                                    const RenderColorInfo& color, uint32_t count, uint32_t primitive_type)
{
	if (static const char* env = std::getenv("KYTY_DUMP_VIDEO_DRAW"); env == nullptr || !Config::IsNextGen())
	{
		return;
	}

	const auto& textures = ps_input.bind.textures2D;
	bool       has_luma   = false;
	bool       has_chroma = false;
	for (int index = 0; index < textures.textures_num; ++index)
	{
		const auto& resource = textures.desc[index].texture;
		const uint32_t width  = static_cast<uint32_t>(resource.Width5()) + 1u;
		const uint32_t height = static_cast<uint32_t>(resource.Height5()) + 1u;
		if (resource.TileMode() != 0u)
		{
			continue;
		}
		if (resource.Format() == 1u && width == 1920u && height == 1080u)
		{
			has_luma = true;
		}
		if (resource.Format() == 14u && width == 960u && height == 540u)
		{
			has_chroma = true;
		}
	}
	if (!has_luma || !has_chroma)
	{
		return;
	}

	static std::atomic<uint32_t> logs {0};
	const uint32_t ordinal = logs.fetch_add(1, std::memory_order_relaxed);
	if (ordinal >= 128u)
	{
		return;
	}
	const auto& ps = sh.GetPs();
	const auto& vs = sh.GetVs();
	const auto* target = RenderColorFirstConfiguredAttachment(color);
	KYTY_LOG_DEBUG(
	             "KYTY_DUMP_VIDEO_DRAW path=%s ordinal=%u frame=%d count=%u prim=%u target=0x%012" PRIx64
	             " vs_id=0x%016" PRIx64 " ps_id=0x%016" PRIx64 " ps_addr=0x%012" PRIx64 " textures=%d\n",
	             path, ordinal, WindowGetPresentedFrameNum(), count, primitive_type, target != nullptr ? target->base_addr : 0u,
	             vs.gs_regs.chksum, ps.ps_regs.chksum, ps.ps_regs.data_addr, textures.textures_num);
}

static void MaybeDumpIndexDrawReady(const RenderColorInfo& color, const RenderDepthInfo& depth, const HW::Context& hw,
                                    const HW::Shader& sh,
                                    const ShaderVertexInputInfo& vs_input, const ShaderPixelInputInfo& ps_input, uint32_t index_count,
                                    uint32_t index_type_and_size, uint64_t draw_modifier, uint32_t packet_type,
                                    uint32_t primitive_type)
{
	MaybeDumpPixelShaderSnapshot("index", sh, ps_input, index_count, primitive_type);
	MaybeDumpVideoDrawReady("index", sh, ps_input, color, index_count, primitive_type);
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW2"); env != nullptr)
	{
		static uint32_t draw2_logs = 0;
		if (draw2_logs < 5000)
		{
			draw2_logs++;
			if (FILE* f = fopen("/tmp/kyty_draws2.log", "a"))
			{
				const auto& vp = hw.GetScreenViewport().viewports[0];
				const auto  sc = State::ResolveScissor(hw.GetScreenViewport(), hw.GetScanModeControl(), 0);
				fprintf(f,
				        "DRAW2: cb=0x%012llx db=0x%012llx idx=%u ps=%08x vs=%08x vp=%.1f,%.1f,%.1fx%.1f "
				        "sc=%d,%d-%d,%d targets=%u\n",
				        (unsigned long long)color.attachment[0].base_addr, (unsigned long long)depth.depth_buffer_vaddr,
				        index_count, (unsigned)(sh.GetPs().ps_regs.chksum & 0xffffffffu),
				        (unsigned)(sh.GetVs().gs_regs.chksum & 0xffffffffu), vp.xscale, vp.xoffset, vp.yscale, vp.yoffset,
				        sc.left, sc.top, sc.right, sc.bottom, color.targets_num);
				fclose(f);
			}
		}
	}
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env == nullptr || !DumpDrawFrameSelected())
	{
		return;
	}
	static uint32_t logs = 0;
	uint32_t limit = 48u;
	if (static const char* env_limit = std::getenv("KYTY_DUMP_DRAW_LIMIT"); env_limit != nullptr && env_limit[0] != '\0')
	{
		const auto parsed = std::strtoul(env_limit, nullptr, 10);
		if (parsed > 0u && parsed <= 100000u)
		{
			limit = static_cast<uint32_t>(parsed);
		}
	}
	if (logs >= limit)
	{
		return;
	}
	++logs;

	uint32_t active_slots = 0;
	uint64_t first_addr   = 0;
	uint32_t first_width  = 0;
	uint32_t first_height = 0;
	uint32_t first_format = 0;
	uint32_t first_samples = 0;
	for (uint32_t slot = 0; slot < color.targets_num; ++slot)
	{
		const auto& attachment = color.attachment[slot];
		if (attachment.vulkan_buffer == nullptr)
		{
			continue;
		}
		active_slots |= 1u << slot;
		if (first_addr == 0)
		{
			first_addr    = attachment.base_addr;
			first_width   = attachment.vulkan_buffer->extent.width;
			first_height  = attachment.vulkan_buffer->extent.height;
			first_format  = static_cast<uint32_t>(attachment.vulkan_buffer->format);
			first_samples = static_cast<uint32_t>(attachment.vulkan_buffer->samples);
		}
	}

	const auto& vp = hw.GetScreenViewport().viewports[0];
	const auto  xy = State::ResolveViewportXy(vp.xscale, vp.xoffset, vp.yscale, vp.yoffset);
	const auto  sc = State::ResolveScissor(hw.GetScreenViewport(), hw.GetScanModeControl(), 0);
	const auto& rt0 = hw.GetRenderTarget(0).info;
	const auto& cc  = hw.GetColorControl();
	const auto& bc  = hw.GetBlendControl(0);
	const auto& vs  = sh.GetVs();
	const auto& ps  = sh.GetPs();
	char        tex_buf[512] {};
	FormatTextureList(ps_input.bind.textures2D, tex_buf, sizeof(tex_buf));
	KYTY_LOG_DEBUG(
	             "KYTY_DUMP_DRAW_READY_INDEX count=%u modifier=0x%016" PRIx64 " packet_type=%u prim=%u index_type=%u targets=%u active=0x%02" PRIx32
	             " rt=0x%012" PRIx64 ":%ux%u:s%u:f%u depth=%u:%ux%u target_mask=0x%08" PRIx32
	             " shader_mask=0x%08" PRIx32 " color_mode=%u rop3=0x%02x blend=%u:%u:%u:%u:%u:%u:%u"
	             " vs_addr=0x%012" PRIx64 " vs_id=0x%016" PRIx64 " ps_addr=0x%012" PRIx64 " ps_id=0x%016" PRIx64
	             " cbfmt=0x%x cbtype=0x%x cborder=0x%x vs_bufs=%d ps_tex=%d tex=[%s] ps_buf=%d"
	             " vp=%.1f,%.1f,%.1fx%.1f sc=%d,%d-%d,%d\n",
	             index_count, draw_modifier, packet_type, primitive_type, index_type_and_size, color.targets_num, active_slots, first_addr, first_width,
	             first_height, first_samples, first_format, static_cast<uint32_t>(depth.format), depth.width, depth.height,
	             hw.GetRenderTargetMask(), hw.GetShaderRegisters().m_cbShaderMask, cc.mode, cc.op, bc.enable ? 1u : 0u, bc.color_srcblend, bc.color_comb_fcn,
	             bc.color_destblend, bc.alpha_srcblend, bc.alpha_comb_fcn, bc.alpha_destblend, vs.vs_regs.data_addr, vs.gs_regs.chksum,
	             ps.ps_regs.data_addr, ps.ps_regs.chksum, rt0.format, rt0.channel_type, rt0.channel_order,
	             vs_input.buffers_num, ps_input.bind.textures2D.textures_num, tex_buf,
	             ps_input.bind.storage_buffers.buffers_num, xy.x, xy.y, xy.width, xy.height, sc.left, sc.top, sc.right, sc.bottom);
}

static void MaybeDumpAutoDrawReady(const RenderColorInfo& color, const RenderDepthInfo& depth, const HW::Context& hw,
                                   const HW::Shader& sh, const ShaderVertexInputInfo& vs_input,
                                   const ShaderPixelInputInfo& ps_input, uint32_t index_count, uint32_t primitive_type)
{
	MaybeDumpPixelShaderSnapshot("auto", sh, ps_input, index_count, primitive_type);
	MaybeDumpVideoDrawReady("auto", sh, ps_input, color, index_count, primitive_type);
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env == nullptr || !DumpDrawFrameSelected())
	{
		return;
	}
	static uint32_t logs = 0;
	if (logs >= 64u)
	{
		return;
	}
	++logs;

	auto* color_image = RenderColorFirstActiveImage(color);
	const auto& vs    = sh.GetVs();
	const auto& ps    = sh.GetPs();
	KYTY_LOG_DEBUG(
	             "KYTY_DUMP_DRAW_READY_AUTO count=%u prim=%u rt=0x%012" PRIx64 ":%ux%u:f%u depth=%u:%ux%u "
	             "stages=0x%08" PRIx32 " es=0x%012" PRIx64 " vs_id=0x%016" PRIx64 " ps=0x%012" PRIx64
	             " ps_id=0x%016" PRIx64 " vs_bufs=%d ps_tex=%d ps_buf=%d\n",
	             index_count, primitive_type, color_image != nullptr ? color.attachment[0].base_addr : 0u,
	             color_image != nullptr ? color_image->extent.width : 0u, color_image != nullptr ? color_image->extent.height : 0u,
	             color_image != nullptr ? static_cast<uint32_t>(color_image->format) : 0u, static_cast<uint32_t>(depth.format),
	             depth.vulkan_buffer != nullptr ? depth.vulkan_buffer->extent.width : 0u,
	             depth.vulkan_buffer != nullptr ? depth.vulkan_buffer->extent.height : 0u, hw.GetShaderStages(), vs.es_regs.data_addr,
	             vs.gs_regs.chksum, ps.ps_regs.data_addr, ps.ps_regs.chksum, vs_input.buffers_num,
	             ps_input.bind.textures2D.textures_num, ps_input.bind.storage_buffers.buffers_num);
}

bool GraphicsResolvePrimitiveDrawPlan(uint32_t primitive_type, uint32_t guest_count, int vertex_buffers_num, bool indexed,
                                             PrimitiveDrawPlan* plan)
{
	if (plan == nullptr)
	{
		return false;
	}

	PrimitiveDrawPlan resolved {};
	resolved.draw_count = guest_count;

	switch (primitive_type)
	{
		case 1: resolved.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
		case 2: resolved.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
		case 3: resolved.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
		case 4: resolved.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
		case 5: resolved.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
		case 6: resolved.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
		case 7:
		case 17:
			resolved.requires_rect = !indexed;
			// A procedural rect draws its fourth corner as vertex id 3.
			if (!indexed && guest_count == 3 && vertex_buffers_num == 0)
			{
				resolved.topology   = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
				resolved.draw_count = 4;
				break;
			}
			// Every other rect list is three vertices per rect; the rect stage
			// derives each fourth corner from the shaded vertices.
			resolved.topology     = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
			resolved.expand_rects = true;
			break;
		case 19:
			resolved.topology    = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
			resolved.chunked     = true;
			resolved.chunk_count = 4;
			if ((guest_count & 0x3u) != 0)
			{
				return false;
			}
			break;
		default: return false;
	}

	*plan = resolved;
	return true;
}

static bool PrimitiveDumpMatches(uint32_t primitive_type)
{
	static const char* selector = std::getenv("KYTY_DUMP_PRIMITIVE");
	if (selector == nullptr || selector[0] == '\0')
	{
		return false;
	}

	if (std::strcmp(selector, "rect") == 0)
	{
		return primitive_type == 7u || primitive_type == 17u;
	}

	char* end = nullptr;
	const auto parsed = std::strtoul(selector, &end, 0);
	return end != selector && *end == '\0' && parsed == primitive_type;
}

void MaybeDumpPrimitiveDrawPlan(const char* path, uint32_t primitive_type, uint32_t guest_count, int vertex_buffers_num,
                                       bool indexed, const PrimitiveDrawPlan& plan)
{
	if (!PrimitiveDumpMatches(primitive_type))
	{
		return;
	}

	static uint32_t logs = 0;
	uint32_t        limit = 128u;
	if (static const char* env_limit = std::getenv("KYTY_DUMP_PRIMITIVE_LIMIT"); env_limit != nullptr && env_limit[0] != '\0')
	{
		const auto parsed = std::strtoul(env_limit, nullptr, 10);
		if (parsed > 0u && parsed <= 100000u)
		{
			limit = static_cast<uint32_t>(parsed);
		}
	}
	if (logs >= limit)
	{
		return;
	}
	++logs;

	KYTY_LOG_DEBUG(
	             "KYTY_DUMP_PRIMITIVE path=%s prim=%u indexed=%u guest_count=%u draw_count=%u chunked=%u chunk_count=%u vertex_buffers=%d "
	             "topology=%u rect=%u\n",
	             path, primitive_type, indexed ? 1u : 0u, guest_count, plan.draw_count, plan.chunked ? 1u : 0u, plan.chunk_count,
	             vertex_buffers_num, static_cast<uint32_t>(plan.topology), plan.requires_rect ? 1u : 0u);
}


static bool DrawHasValidVertexShader(const HW::Shader& sh_ctx)
{
	const auto& vs = sh_ctx.GetVs();
	if (vs.vs_embedded)
	{
		return true;
	}
	// Gen5 NGG: ES address + GS checksum identify a usable vertex program.
	if (Config::IsNextGen())
	{
		return vs.es_regs.data_addr != 0 && vs.gs_regs.chksum != 0;
	}
	return vs.vs_regs.data_addr != 0;
}

GraphicsSkippedGeState GraphicsDescribeSkippedGeState(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& shader)
{
	const auto& vs = shader.GetVs();
	const auto& regs = ctx.GetShaderRegisters();
	GraphicsSkippedGeState state;
	state.stages_raw = ctx.GetShaderStagesRaw();
	state.ge_control_raw = ucfg.GetGeControlRaw();
	state.ge_user_vgpr_raw = ucfg.GetGeUserVgprEnRaw();
	state.gs_resource1_raw = shader.GetGsShaderResource1Raw();
	state.gs_resource2_raw = shader.GetGsShaderResource2Raw();
	state.gs_resource3_raw = shader.GetGsRsrc3Raw();
	state.stages = ctx.GetShaderStages();
	state.input_primitive = ucfg.GetPrimType();
	state.es_program = vs.es_regs.data_addr;
	state.gs_back_program = vs.gs_back_addr;
	state.legacy_gs_program = vs.gs_regs.data_addr;
	state.gs_checksum = vs.gs_regs.chksum;
	state.gs_user_data_address = vs.gs_user_data_addr;
	state.es_resource1 = vs.es_regs.rsrc1;
	state.gs_resource3 = vs.gs_regs.rsrc3;
	state.gs_vgprs = vs.gs_regs.rsrc1.vgprs;
	state.gs_sgprs = vs.gs_regs.rsrc1.sgprs;
	state.float_mode = vs.gs_regs.rsrc1.float_mode;
	state.lds_size = vs.gs_regs.rsrc2.lds_size;
	state.es_vgpr_components = vs.gs_regs.rsrc2.es_vgpr_component_count;
	state.gs_vgpr_components = vs.gs_regs.rsrc1.gs_vgpr_component_count;
	state.user_sgpr_count = vs.gs_user_sgpr.count;
	static_assert(HW::UserSgprInfo::SGPRS_MAX == 32);
	for (size_t i = 0; i < state.user_sgprs.size(); ++i)
	{
		state.user_sgprs[i] = vs.gs_user_sgpr.value[i];
	}
	state.max_vertex_out = regs.m_vgtGsMaxVertOut;
	state.output_primitive = regs.m_vgtGsOutPrimType;
	state.ngg_subgroup_control = regs.m_geNggSubgrpCntl;
	state.max_output_per_subgroup = regs.m_geMaxOutputPerSubgroup;
	state.gs_instance_count = regs.m_vgtGsInstanceCnt;
	state.gs_onchip_control = regs.m_vgtGsOnchipCntl;
	state.esgs_ring_item_size = regs.m_vgtEsgsRingItemsize;
	state.index_format = regs.m_spiShaderIdxFormat;
	state.primitive_group_size = ucfg.GetGeControl().primitive_group_size;
	state.vertex_group_size = ucfg.GetGeControl().vertex_group_size;
	auto& output = state.output_state.emplace();
	output.vs_out_config_raw = regs.vs_out_config_raw;
	output.position_format_raw = regs.shader_pos_format_raw;
	output.output_control_raw = regs.cl_vs_out_control_raw;
	output.output_primitive_raw = regs.gs_out_primitive_raw;
	output.vs_out_config = regs.m_spiVsOutConfig;
	output.position_format = regs.m_spiShaderPosFormat;
	output.output_control = regs.m_paClVsOutCntl;
	output.output_primitive = regs.m_vgtGsOutPrimType;
	output.pixel_program = shader.GetPs().ps_regs.data_addr;
	output.pixel_checksum = shader.GetPs().ps_regs.chksum;
	output.pixel_embedded = shader.GetPs().ps_embedded;
	output.pixel_embedded_id = shader.GetPs().ps_embedded_id;
	output.pixel_input_enable = regs.ps_input_ena;
	output.pixel_input_address = regs.ps_input_addr;
	output.pixel_input_control = regs.ps_in_control;
	output.barycentric_control = regs.baryc_cntl;
	output.interpolator_written_mask = regs.ps_interpolator_written_mask;
	for (size_t i = 0; i < output.interpolators.size(); ++i)
	{
		output.interpolators[i] = regs.ps_interpolator_settings[i];
	}
	const auto& mode = ctx.GetModeControl();
	output.raster_mode = {mode.cull_front, mode.cull_back, mode.face, mode.poly_mode, mode.polymode_front_ptype,
	                      mode.polymode_back_ptype, mode.poly_offset_front_enable, mode.poly_offset_back_enable,
	                      mode.vtx_window_offset_enable, mode.provoking_vtx_last, mode.persp_corr_dis};
	const auto& clip = ctx.GetClipControl();
	output.clip_control = {clip.user_clip_planes, clip.user_clip_plane_mode, clip.dx_clip_space, clip.vertex_kill_any,
	                       clip.min_z_clip_disable, clip.max_z_clip_disable, clip.user_clip_plane_negate_y, clip.clip_disable,
	                       clip.user_clip_plane_cull_only, clip.cull_on_clipping_error_disable, clip.linear_attribute_clip_enable,
	                       clip.force_viewport_index_from_vs_enable};
	return state;
}

static void MaybeReportNativeWaveInput(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& shader,
                                      const ShaderVertexInputInfo& input, const GraphicsNativeWaveDrawInfo& draw)
{
	static const char* prefix = std::getenv("KYTY_NATIVE_WAVE_REPORT");
	if (prefix == nullptr || prefix[0] == '\0')
	{
		return;
	}
	auto launch = draw;
	launch.primitive_type = ucfg.GetPrimType();
	launch.index_offset = ucfg.GetIndexOffset();
	(void)GraphicsReportNativeWaveInput(GraphicsDescribeSkippedGeState(ctx, ucfg, shader), input.native_wave,
	                                   input.required_subgroup_size, launch);
}

static bool ShouldSkipUnsupportedGeShader(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx)
{
	if (!Config::IsNextGen())
	{
		return false;
	}
	const auto& vertex_info = sh_ctx.GetVs();
	const auto& sh_regs     = ctx.GetShaderRegisters();
	const auto& ge_cntl     = ucfg.GetGeControl();
	const auto  stages      = ctx.GetShaderStages();

	const auto is_known_gs_out_prim_type = [](uint32_t value) {
		switch (value)
		{
			case 0x0u: // points
			case 0x1u: // lines
			case 0x2u: // triangles
			case 0x3u: // 2d rectangle
			case 0x4u: // rect list
				return true;
			default: return false;
		}
	};

	// Supported NGG vertex path: passthrough stages mask with ES program, GS
	// checksum, zero max-vert-out (hardware NGG passthrough), and a known
	// GS output primitive type. Wider GE/NGG configurations remain unmodeled.
	// The verified passthrough shape, in Wave64 or Wave32 (GS_W32_EN, bit 22).
	constexpr uint32_t kGsWave32   = 1u << 22u;
	const auto&        stages_raw  = ctx.GetShaderStagesRaw();
	const bool         passthrough = stages_raw.known && (stages_raw.value & ~kGsWave32) == 0x02002000u;
	const bool ngg_vertex_path = passthrough && vertex_info.es_regs.data_addr != 0 &&
	                             vertex_info.gs_regs.chksum != 0 && sh_regs.m_vgtGsMaxVertOut == 0x00000000u &&
	                             is_known_gs_out_prim_type(sh_regs.m_vgtGsOutPrimType);

	const bool unsupported_stage_mask = (stages != 0 && !passthrough);
	const bool unsupported_gs_stage =
	    (vertex_info.es_regs.data_addr != 0 && vertex_info.gs_regs.data_addr != 0 && !ngg_vertex_path);
	const bool ge_group_size = ge_cntl.primitive_group_size > 0x0040 || ge_cntl.vertex_group_size > 0x0040;
	const bool ge_shader_regs =
	    (sh_regs.m_geNggSubgrpCntl != 0x00000000 && sh_regs.m_geNggSubgrpCntl != 0x00000001) ||
	    sh_regs.m_vgtGsMaxVertOut != 0x00000000u || !is_known_gs_out_prim_type(sh_regs.m_vgtGsOutPrimType) ||
	    sh_regs.m_geMaxOutputPerSubgroup > 0x00000040u;

	if (unsupported_stage_mask || unsupported_gs_stage || ge_group_size || ge_shader_regs)
	{
		char detail[160] {};
		std::snprintf(detail, sizeof(detail),
		              "stages=0x%08" PRIx32 " prim=0x%x es=%d gs_back=%d gs_legacy=%d max_vert=0x%x out_prim=0x%x ge_ngg=0x%x"
		              " max_out=0x%08" PRIx32 " prim_group=0x%04" PRIx32 " vert_group=0x%04" PRIx32,
		              stages, ucfg.GetPrimType(), vertex_info.es_regs.data_addr != 0 ? 1 : 0, vertex_info.gs_back_addr != 0 ? 1 : 0,
		              vertex_info.gs_regs.data_addr != 0 ? 1 : 0,
		              sh_regs.m_vgtGsMaxVertOut, sh_regs.m_vgtGsOutPrimType, sh_regs.m_geNggSubgrpCntl,
		              sh_regs.m_geMaxOutputPerSubgroup, static_cast<uint32_t>(ge_cntl.primitive_group_size),
		              static_cast<uint32_t>(ge_cntl.vertex_group_size));
		const auto captured = GraphicsDescribeSkippedGeState(ctx, ucfg, sh_ctx);
		GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::UnsupportedGeState, detail, &captured);
		static uint32_t logs = 0;
		if (logs < 16u)
		{
			++logs;
			KYTY_LOG_INFO(
			             "KYTY_GRAPHICS: skip unsupported GE draw stages=0x%08" PRIx32 " prim=0x%x es=0x%012" PRIx64
			             " gs_back=0x%012" PRIx64 " gs_legacy=0x%012" PRIx64 " max_vert=0x%08" PRIx32 " out_prim=0x%08" PRIx32
			             " ge_ngg=0x%08" PRIx32 " max_out=0x%08" PRIx32 "\n",
			             stages, ucfg.GetPrimType(), vertex_info.es_regs.data_addr, vertex_info.gs_back_addr, vertex_info.gs_regs.data_addr,
			             sh_regs.m_vgtGsMaxVertOut, sh_regs.m_vgtGsOutPrimType, sh_regs.m_geNggSubgrpCntl, sh_regs.m_geMaxOutputPerSubgroup);
		}
		return true;
	}
	return false;
}

// Every skipped guest draw is counted and its first occurrence per reason is
// published natively, so an omission is never silent under Silent logging.
// An admitted geometry pass replaces the GE stage-shape admission.
static bool SkipGuestDrawForUnsupportedVertexState(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx,
                                                   bool geometry_pass)
{
	if (!DrawHasValidVertexShader(sh_ctx))
	{
		GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::InvalidVertexShader, nullptr);
		return true;
	}
	return !geometry_pass && ShouldSkipUnsupportedGeShader(ctx, ucfg, sh_ctx);
}

// Opt-in recent-draw identity for commands already emitted into buffer. The
// shader identities are the same guest register checksums used by the census.
static void RecordRecentGuestDraw(uint64_t submit_id, const CommandBuffer* buffer, const HW::Shader& sh_ctx, VulkanRecentDrawKind kind,
                                  uint32_t primitive_type, uint32_t count, uint32_t instances, int32_t vertex_offset,
                                  uint32_t first_instance, uint32_t host_commands)
{
	if (VulkanRecentDrawTraceTrail() == nullptr)
	{
		return;
	}
	VulkanRecentDraw draw;
	draw.kind           = kind;
	draw.guest_submit   = submit_id;
	draw.vs_checksum    = sh_ctx.GetVs().gs_regs.chksum;
	draw.ps_checksum    = sh_ctx.GetPs().ps_regs.chksum;
	draw.primitive_type = primitive_type;
	draw.count          = count;
	draw.instances      = instances;
	draw.vertex_offset  = vertex_offset;
	draw.first_instance = first_instance;
	draw.host_commands  = host_commands;
	VulkanRecentDrawRecord(buffer, draw);
}

// Operation trace descriptions. A plane that is not attached yields no flags, so nothing is guessed.
static OperationTraceDepthTarget OperationTraceDepthOf(const RenderDepthInfo& depth)
{
	if (depth.depth_buffer_vaddr == 0 && depth.depth_buffer_size == 0)
	{
		return {};
	}
	OperationTraceDepthTarget target {};
	target.address         = depth.depth_buffer_vaddr;
	target.size            = depth.depth_buffer_size;
	target.reads           = depth.depth_test_enable;
	target.writes          = depth.depth_write_enable && !depth.suppress_depth_write;
	target.htile_present   = depth.htile;
	target.stencil_present = depth.stencil_buffer_size != 0;
	target.clear_present   = depth.depth_clear_enable;
	return target;
}

static uint32_t OperationTraceColorOutputs(const RenderColorInfo& color)
{
	uint32_t outputs = 0;
	for (uint32_t i = 0; i < color.targets_num && i < RenderColorInfo::TARGETS_MAX; ++i)
	{
		if (color.attachment[i].type != RenderColorType::NoColorOutput)
		{
			++outputs;
		}
	}
	return outputs;
}

enum class GuestDeviceAddressReadPreparation
{
	Ready,
	PendingWriteBack,
	PendingReader,
};

static GuestDeviceAddressReadPreparation PrepareGuestDeviceAddressForRead(
	CommandBuffer* buffer, const ShaderBindResources& first, const ShaderBindResources* second,
	GuestDeviceAddressTable* table, SubmissionId* pending_submission)
{
	EXIT_IF(buffer == nullptr || table == nullptr || pending_submission == nullptr);
	*table = {};
	*pending_submission = {};
	if (!first.device_address_used && (second == nullptr || !second->device_address_used))
	{
		return GuestDeviceAddressReadPreparation::Ready;
	}

	if (PublishPendingStorageToGuestAddress(buffer, pending_submission))
	{
		return GuestDeviceAddressReadPreparation::PendingWriteBack;
	}

	const GpuQueueId consumer(static_cast<uint32_t>(buffer->GetQueueIndex()));
	// Keep write-back before table preparation, but outside the GDA registry
	// lock. The draw and both descriptor stages share this one publication.
	if (GuestDeviceAddressWriteBack(g_render_ctx->GetGraphicCtx(), consumer, pending_submission))
	{
		return GuestDeviceAddressReadPreparation::PendingWriteBack;
	}
	const bool device_store_used = first.device_store_used || (second != nullptr && second->device_store_used);
	if (device_store_used)
	{
		GuestDeviceAddressDropAllOverlays();
	}
	SubmissionId reader;
	EXIT_IF(!buffer->GetSubmissionId(&reader));
	SubmissionId dependency;
	switch (GuestDeviceAddressPrepareForRead(g_render_ctx->GetGraphicCtx(), reader, table, &dependency))
	{
		case GuestDeviceAddressPrepareResult::Ready: return GuestDeviceAddressReadPreparation::Ready;
		case GuestDeviceAddressPrepareResult::PendingReader:
			*pending_submission = dependency;
			return GuestDeviceAddressReadPreparation::PendingReader;
		case GuestDeviceAddressPrepareResult::Failed:
			EXIT("guest memory device addressing is unavailable for a shader that dereferences guest pointers\n");
	}
	return GuestDeviceAddressReadPreparation::PendingWriteBack;
}

// A vertex stream over writable storage binds an object seeded from guest bytes
// (BindVertexBuffers), which copies in the storage results of the draw's queue the
// guest bytes do not hold yet. A result of another queue is a dependency. Only the
// bytes a known draw range fetches matter; a shared pool holds results of other draws.
static bool PrepareVertexStreamsForRead(CommandBuffer* buffer, const ShaderVertexInputInfo& input, const VertexStreamDrawRange* draw_range,
                                        SubmissionId* pending_submission)
{
	const GpuQueueId consumer(static_cast<uint32_t>(buffer->GetQueueIndex()));
	for (int i = 0; i < input.buffers_num; i++)
	{
		const auto& stream = input.buffers[i];
		uint64_t    addr   = stream.addr;
		uint64_t    size   = ShaderBufferByteSize(stream.stride, stream.num_records);
		if (draw_range != nullptr)
		{
			const auto read = ResolveVertexStreamRead(input, i, *draw_range);
			if (!read.tail_fetched)
			{
				addr = read.address + read.read_begin;
				size = read.size - read.read_begin;
			}
		}
		if (size != 0u && GpuMemoryWriteBackStorageForGuestSeed(g_render_ctx->GetGraphicCtx(), addr, size, consumer, pending_submission))
		{
			return false;
		}
	}
	return true;
}

// The display cohort owns display buffers and depth-only display passes; the
// render-target cohort owns scaled offscreen color targets and their depth.
static const RenderResolutionPlan& SelectMaterializationResolution(const RenderColorInfo&      color,
                                                                   const RenderResolutionPlan& depth_only,
                                                                   const RenderResolutionPlan& display,
                                                                   const RenderResolutionPlan& target)
{
	if (!RenderColorHasActiveTarget(color))
	{
		return depth_only;
	}
	return target.classification == ResolutionClassification::Scaled ? target : display;
}

namespace {

// The geometry a transport pass replays. Indexed draws bind the guest index
// snapshot; non-indexed draws start at the guest's first vertex instead.
struct FragmentTransportGeometry
{
	VulkanBuffer* indices             = nullptr;
	VkIndexType   index_type          = VK_INDEX_TYPE_UINT32;
	int32_t       base_vertex         = 0;
	uint32_t      first_vertex        = 0;
	bool          indices_snapshotted = false;
};

// Capture the covered lanes exactly as rasterized, shade them as guest waves in
// compute, then resolve through the draw's fixed-function state. Indexed and
// non-indexed draws differ only in how each band replays its geometry.
// A pixel program with only null exports writes no color whatever the CB masks
// say (its pipeline masks every attachment), so its targets keep their content.
static void InvalidateDrawnColorTargets(const RenderColorInfo& color, const ShaderPixelInputInfo& ps_input_info)
{
	if (!ps_input_info.has_only_null_exports)
	{
		InvalidateMemoryObject(color);
	}
}

// A transported draw begins its framebuffer's pass once per capture and once per resolve, so a pass
// that clears on begin would clear over the bands already resolved. An empty pass applies the clear
// once; the transport passes then load the cleared targets.
static VulkanFramebuffer* FragmentTransportLoadingFramebuffer(CommandBuffer* buffer, VulkanFramebuffer* framebuffer,
                                                              RenderColorInfo* color_info, RenderDepthInfo* depth_info,
                                                              DepthStencilAttachmentAccess depth_access, VkExtent2D attachmentless_extent,
                                                              const VulkanSampleLocationState& sample_locations)
{
	if (framebuffer->compatibility.begins_without_clear)
	{
		return framebuffer;
	}
	buffer->BeginRenderPass(framebuffer, color_info, depth_info, &sample_locations);
	buffer->RecordOutsideRenderPass();
	auto* loading = g_render_ctx->GetFramebufferCache()->CreateFramebuffer(color_info, depth_info, depth_access, attachmentless_extent);
	if (!loading->compatibility.begins_without_clear)
	{
		// The depth clear-enable state clears on every begin.
		EXIT("fragment transport cannot begin a depth-clearing pass yet: extent=%ux%u\n", loading->extent.width, loading->extent.height);
	}
	return loading;
}

void GraphicsRenderFragmentTransportDraw(uint64_t submit_id, CommandBuffer* buffer, HW::Shader* sh_ctx, VulkanFramebuffer* framebuffer,
                                         RenderColorInfo* color_info, RenderDepthInfo* depth_info,
                                         const VulkanSampleLocationState& sample_locations, const ShaderVertexInputInfo& vs_input_info,
                                         const ShaderPixelInputInfo& ps_input_info, uint32_t vertex_first, uint32_t vertex_records,
                                         const GuestDeviceAddressTable& device_address_table, const VulkanImage* stencil_attached_depth,
                                         VulkanPipeline* pipeline, const PrimitiveDrawPlan& primitive_plan, uint32_t instance_count,
                                         uint32_t first_instance, const FragmentTransportGeometry& geometry)
{
	EXIT_IF(pipeline == nullptr || pipeline->transport == nullptr || color_info == nullptr || depth_info == nullptr);
	if (primitive_plan.chunked)
	{
		EXIT("fragment transport does not split chunked draws yet\n");
	}
	uint32_t primitive_count = 0;
	switch (primitive_plan.topology)
	{
		case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST: primitive_count = primitive_plan.draw_count / 3u; break;
		case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
			primitive_count = primitive_plan.draw_count > 2u ? primitive_plan.draw_count - 2u : 0u;
			break;
		default: EXIT("fragment transport needs a triangle topology: topology=%u\n", static_cast<unsigned>(primitive_plan.topology));
	}
	if (primitive_count == 0u)
	{
		return;
	}
	const bool strip = primitive_plan.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	FragmentTransportResources transport;
	if (!FragmentTransportPrepareResources(buffer, framebuffer->extent, primitive_count, strip, pipeline->transport->lane_words,
	                                       &transport))
	{
		EXIT("fragment transport could not reserve host storage: extent=%ux%u primitives=%u lane_words=%u\n", framebuffer->extent.width,
		     framebuffer->extent.height, primitive_count, pipeline->transport->lane_words);
	}

	auto* capture = pipeline->transport->capture;
	auto* resolve = pipeline->transport->resolve;
	const auto& scissor = pipeline->dynamic_params->scissor_ltrb;
	const auto  kernel_parameters = FragmentTransport::GetKernelParameters(transport.layout);
	const auto  bind_vertex = [&](VkPipelineLayout layout)
	{
		BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, vs_input_info.bind, VK_SHADER_STAGE_VERTEX_BIT,
		                DescriptorCache::Stage::Vertex, 0, nullptr, sh_ctx->GetVs().gs_regs.chksum, stencil_attached_depth, nullptr,
		                &device_address_table, ScaledImageReadAccess::Refused, color_info);
	};
	const auto bind_index_buffer = [&](VkCommandBuffer cmd)
	{
		if (geometry.indices != nullptr)
		{
			vkCmdBindIndexBuffer(cmd, geometry.indices->buffer, 0, geometry.index_type);
		}
	};
	// A chunk replays primitives [first, first + count) of one instance; strip
	// chunks start on an even primitive, so their winding matches the strip.
	const auto draw_geometry = [&](VkCommandBuffer cmd, uint32_t instance, uint32_t first, uint32_t count)
	{
		const uint32_t first_element = strip ? first : first * 3u;
		const uint32_t elements      = strip ? count + 2u : count * 3u;
		if (geometry.indices != nullptr)
		{
			vkCmdDrawIndexed(cmd, elements, 1u, first_element, geometry.base_vertex, instance);
		} else
		{
			vkCmdDraw(cmd, elements, 1u, geometry.first_vertex + first_element, instance);
		}
	};

	// The primitive ID restarts with every instance, so each instance is its own
	// replay; instances stay in guest order, which keeps blending order.
	for (uint32_t instance = first_instance; instance < first_instance + std::max(instance_count, 1u); ++instance)
	{
		for (uint32_t chunk_first = 0; chunk_first < primitive_count; chunk_first += transport.chunk_primitives)
		{
			const uint32_t chunk_count = std::min(transport.chunk_primitives, primitive_count - chunk_first);
			for (uint32_t band_top = static_cast<uint32_t>(scissor[1]); band_top < static_cast<uint32_t>(scissor[3]);
			     band_top += transport.band_height)
			{
				const uint32_t band_bottom = std::min<uint32_t>(static_cast<uint32_t>(scissor[3]), band_top + transport.band_height);
				const VkRect2D band {{scissor[0], static_cast<int32_t>(band_top)},
				                     {static_cast<uint32_t>(scissor[2] - scissor[0]), band_bottom - band_top}};
				FragmentTransportBeginTile(buffer, transport);

				auto* vk = buffer->RecordState();
				buffer->ForgetDrawPipeline();
				vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, capture->pipeline);
				SetDynamicParams(buffer, vk, capture);
				buffer->FlushDeferredState();
				vkCmdSetScissor(vk, 0, 1, &band);
				vkCmdPushConstants(vk, capture->pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, ps_input_info.bind.push_constant_offset,
				                   sizeof(kernel_parameters), &kernel_parameters);
				vkCmdBindDescriptorSets(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, capture->pipeline_layout, 2, 1, &transport.set, 0, nullptr);
				bind_index_buffer(vk);
				BindVertexBuffers(submit_id, buffer, vk, vs_input_info, vertex_first, vertex_records, geometry.indices_snapshotted,
				                  first_instance, instance_count);
				buffer->FlushDeferredState();
				bind_vertex(capture->pipeline_layout);
				buffer->BeginRenderPass(framebuffer, color_info, depth_info, &sample_locations);
				draw_geometry(buffer->RecordInsideRenderPass(), instance, chunk_first, chunk_count);

				FragmentTransportDispatchScanPack(buffer, transport);
				BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->transport->shade_layout, ps_input_info.bind,
				                VK_SHADER_STAGE_COMPUTE_BIT, DescriptorCache::Stage::Compute, 0, nullptr, sh_ctx->GetPs().ps_regs.chksum,
				                stencil_attached_depth, nullptr, &device_address_table, ResolvePixelScaledImageReadAccess(ps_input_info),
				                color_info);
				FragmentTransportRecordShade(buffer, transport, *pipeline->transport, ps_input_info.bind, ps_input_info);

				vk = buffer->RecordOutsideRenderPass();
				buffer->ForgetDrawPipeline();
				vkCmdBindPipeline(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, resolve->pipeline);
				SetDynamicParams(buffer, vk, resolve);
				buffer->FlushDeferredState();
				vkCmdSetScissor(vk, 0, 1, &band);
				vkCmdPushConstants(vk, resolve->pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, ps_input_info.bind.push_constant_offset,
				                   sizeof(kernel_parameters), &kernel_parameters);
				vkCmdBindDescriptorSets(vk, VK_PIPELINE_BIND_POINT_GRAPHICS, resolve->pipeline_layout, 2, 1, &transport.set, 0, nullptr);
				bind_index_buffer(vk);
				BindVertexBuffers(submit_id, buffer, vk, vs_input_info, vertex_first, vertex_records, geometry.indices_snapshotted,
				                  first_instance, instance_count);
				buffer->FlushDeferredState();
				bind_vertex(resolve->pipeline_layout);
				buffer->BeginRenderPass(framebuffer, color_info, depth_info, &sample_locations);
				draw_geometry(buffer->RecordInsideRenderPass(), instance, chunk_first, chunk_count);
				FragmentTransportEndTile(buffer);
				DebugStatsRecordDraw();
			}
		}
	}

	MaybeDumpColorTargets(g_render_ctx->GetGraphicCtx(), *color_info);
	InvalidateDrawnColorTargets(*color_info, ps_input_info);
	InvalidateMemoryObject(*depth_info);
}

} // namespace

// An indexed draw can run the merged ES+GS program as a compute geometry pass
// (ResolveGeometryDraw) and draw its output through a pull vertex stage. The
// plan and its helpers are defined below the draw entry points.
struct GeometryDrawPlan
{
	ShaderGeometryComputeInfo info;
	uint32_t                  primitives          = 0; // input primitives per instance
	uint32_t                  groups_per_instance = 0;
	uint32_t                  groups              = 0;
};
// One dispatch of a pass takes at most this many groups.
static constexpr uint32_t  kGeometryMaxGroups = 65535u;
static bool                ResolveGeometryDraw(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx,
                                               uint32_t index_count, uint32_t instance_count, GeometryDrawPlan* plan);
static bool                ResolveGeometryIndirectDraw(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx,
                                                       GeometryDrawPlan* plan);
static ShaderVertexInputInfo MakeGeometryFrontInput(const ShaderVertexInputInfo& front);
static ShaderVertexInputInfo MakeGeometryPullInput(const ShaderVertexInputInfo& front, const GeometryDrawPlan& plan);
static void                  RecordGeometryPass(uint64_t submit_id, CommandBuffer* buffer, const HW::Context& ctx,
                                                const HW::Shader& sh_ctx, ShaderVertexInputInfo* front, const GeometryDrawPlan& plan,
                                                int32_t first_vertex, uint32_t first_instance,
                                                const GuestDeviceAddressTable* device_address_table, ShaderVertexInputInfo* pull,
                                                uint64_t index_address, const SubmissionId* mutation_conflict);

// Without attachments only the scissors bound the rasterized area; an empty
// scissor leaves no pixel for the shader. The pass starts at the origin, so
// its extent reaches the scissor's far edges.
static VkExtent2D AttachmentlessDrawExtent(const HW::Context& ctx)
{
	const auto scissor = State::ResolveScissor(ctx.GetScreenViewport(), ctx.GetScanModeControl(), 0);
	if (scissor.right <= scissor.left || scissor.bottom <= scissor.top || scissor.right <= 0 || scissor.bottom <= 0)
	{
		return {};
	}
	return {static_cast<uint32_t>(scissor.right), static_cast<uint32_t>(scissor.bottom)};
}

namespace {

// A DRAW_INDEX_INDIRECT record the device reads. The draw then covers the whole index
// window, binds every declared vertex record, and takes its counts, base vertex and first
// instance from the converted record.
struct IndexedIndirectSource
{
	uint64_t args_address       = 0;
	uint32_t latch_queue        = 0;
	uint32_t previous_instances = 0;
	bool     recorded           = false;
};

// The clear of a device-read geometry pass binds the whole pass output.
bool GeometryIndirectSupported()
{
	static const bool supported = []
	{
		VkPhysicalDeviceProperties properties {};
		vkGetPhysicalDeviceProperties(g_render_ctx->GetGraphicCtx()->physical_device, &properties);
		return properties.limits.maxStorageBufferRange >= CommandBuffer::kGeometryOutputMaxBytes;
	}();
	return supported;
}

// Draws whose commands depend on the record's values only through the indirect arguments: no
// chunked or rect primitive, fixed-function color, depth or stencil operation that the host path
// skips for an empty record, or geometry pass the device cannot size.
bool IndexedIndirectStateEligible(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx,
                                  uint32_t index_type_and_size)
{
	constexpr uint32_t kColorEliminateFastClear = 2u;
	constexpr uint32_t kColorResolve            = 3u;
	constexpr uint32_t kColorDecompress         = 6u;
	const uint32_t     color_mode               = ctx.GetColorControl().mode;
	const uint32_t     prim_type                = ucfg.GetPrimType();
	GeometryDrawPlan   geometry_probe;
	// The smallest draw takes the geometry pass whenever any draw of this state can.
	return g_render_ctx->GetGraphicCtx()->draw_indirect_first_instance_supported && index_type_and_size <= 1u && prim_type >= 1u &&
	       prim_type <= 6u && color_mode != kColorEliminateFastClear && color_mode != kColorResolve && color_mode != kColorDecompress &&
	       !ctx.GetRenderControl().depth_copy && !ctx.GetRenderControl().stencil_copy &&
	       (GeometryIndirectSupported() || !ResolveGeometryDraw(ctx, ucfg, sh_ctx, 3u, 1u, &geometry_probe));
}

// A clear the pass applies whatever the record holds; the guest clears nothing for an empty draw.
bool IndexedIndirectTargetsEligible(const RenderColorInfo& color, const RenderDepthInfo& depth)
{
	if (depth.depth_clear_enable || depth.stencil_clear_enable)
	{
		return false;
	}
	for (uint32_t slot = 0; slot < RenderColorInfo::TARGETS_MAX; ++slot)
	{
		if (RenderColorSlotActive(color, slot) && color.attachment[slot].cmask_fast_clear_enable)
		{
			return false;
		}
	}
	return true;
}

} // namespace

static VulkanBuffer* RecordGeometryIndirectPass(uint64_t submit_id, CommandBuffer* buffer, const HW::Context& ctx,
                                                const HW::Shader& sh_ctx, ShaderVertexInputInfo* front, const GeometryDrawPlan& plan,
                                                const GpuMemoryGdsSource& source, const IndexedIndirectSource& indirect,
                                                uint32_t index_window, int32_t vertex_offset, uint64_t index_base,
                                                const GuestDeviceAddressTable* device_address_table, ShaderVertexInputInfo* pull,
                                                const SubmissionId* mutation_conflict);

static void RecordIndexedDraw(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg, HW::Shader* sh_ctx,
                              uint32_t index_type_and_size, uint32_t index_count, const void* index_addr, uint64_t draw_modifier,
                              uint32_t type, uint32_t instance_count, int32_t vertex_offset_add, uint32_t first_instance,
                              SubmissionId* pending_submission, IndexedIndirectSource* indirect, PreparedDrawInputs* prepared)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(pending_submission == nullptr);
	*pending_submission = {};
	EXIT_IF(ctx == nullptr);
	EXIT_IF(ucfg == nullptr);
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(buffer == nullptr);
	EXIT_IF(buffer->IsInvalid());

	// A draw of no indexes fetches nothing and produces no primitives.
	if (index_count == 0)
	{
		return;
	}

	// Diagnostic A/B: KYTY_AB_SKIP_ALL_DRAWS=1 skips graphics draws (DEVICE_LOST triage).
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_ALL_DRAWS"); ab != nullptr && ab[0] != '\0')
	{
		return;
	}
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_INDEXED_DRAWS"); ab != nullptr && ab[0] != '\0')
	{
		return;
	}

	const auto render_lock_start = DrawStageClock::now();
	Core::LockGuard lock(g_render_ctx->GetMutex());
	const auto state_setup_start = DrawStageClock::now();
	DebugStatsRecordDrawRenderLockWait(DrawStageSpanNs(render_lock_start, state_setup_start));
	GpuMemoryGdsSource indirect_source {};
	if (indirect != nullptr)
	{
		if (!IndexedIndirectStateEligible(*ctx, *ucfg, *sh_ctx, index_type_and_size))
		{
			return;
		}
		indirect_source = GpuMemoryAcquireGdsSource(g_render_ctx->GetGraphicCtx(), buffer, indirect->args_address, 5u * sizeof(uint32_t));
		if (indirect_source.status != GpuMemoryGdsSourceStatus::DeviceBuffer)
		{
			return;
		}
	}
	GeometryDrawPlan geometry_plan;
	const bool       geometry_pass = indirect == nullptr
	                                     ? ResolveGeometryDraw(*ctx, *ucfg, *sh_ctx, index_count, instance_count, &geometry_plan)
	                                     : ResolveGeometryIndirectDraw(*ctx, *ucfg, *sh_ctx, &geometry_plan);
	if (SkipGuestDrawForUnsupportedVertexState(*ctx, *ucfg, *sh_ctx, geometry_pass))
	{
		MaybeDumpIndexDrawSkip("invalid-vs-or-ge", index_count, draw_modifier, type);
		return;
	}
	// Too few indexes for one input primitive: the draw produces nothing.
	if (geometry_pass && geometry_plan.groups == 0u)
	{
		return;
	}
	// Diagnostic A/B: skip draws whose depth target is a 1x1 D/S surface while color is larger.
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_TINY_DEPTH"); ab != nullptr && ab[0] != '\0')
	{
		RenderDepthInfo probe {};
		DescribeRenderDepthInfo(*ctx, &probe);
		if (probe.format != VK_FORMAT_UNDEFINED && probe.width <= 1u && probe.height <= 1u)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_TINY_DEPTH skip depth=%ux%u fmt=%u\n", probe.width, probe.height,
			             static_cast<uint32_t>(probe.format));
			return;
		}
	}
	// Diagnostic A/B: skip embedded-VS draws (vs data_addr == 0).
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_EMBEDDED_VS"); ab != nullptr && ab[0] != '\0')
	{
		const auto& vs = sh_ctx->GetVs();
		if (vs.vs_embedded || vs.vs_regs.data_addr == 0)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_EMBEDDED_VS skip vs_embedded=%d vs_addr=0x%012" PRIx64 "\n", vs.vs_embedded ? 1 : 0,
			             vs.vs_regs.data_addr);
			return;
		}
	}
	// Diagnostic A/B: skip draws whose PS data_addr matches KYTY_AB_SKIP_PS_ADDR (hex).
	if (static const char* ab_ps = std::getenv("KYTY_AB_SKIP_PS_ADDR"); ab_ps != nullptr && ab_ps[0] != '\0')
	{
		char*      end     = nullptr;
		const auto skip_ps = std::strtoull(ab_ps, &end, 0);
		if (end != ab_ps && skip_ps == sh_ctx->GetPs().ps_regs.data_addr)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_PS_ADDR skip ps=0x%012" PRIx64 "\n", sh_ctx->GetPs().ps_regs.data_addr);
			return;
		}
	}
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env != nullptr)
	{
		static uint32_t logs = 0;
		if (logs < 48u)
		{
			++logs;
			const auto& sh_regs = ctx->GetShaderRegisters();
			KYTY_LOG_DEBUG(
			             "KYTY_DUMP_DRAW_ENTER_INDEX count=%u modifier=0x%016" PRIx64
			             " type=%u color_mode=%u color_op=0x%x stages=0x%08" PRIx32
			             " es=0x%012" PRIx64 " max_vert=0x%08" PRIx32 " out_prim=0x%08" PRIx32 "\n",
			             index_count, draw_modifier, type, static_cast<uint32_t>(ctx->GetColorControl().mode), ctx->GetColorControl().op,
			             ctx->GetShaderStages(), sh_ctx->GetVs().es_regs.data_addr, sh_regs.m_vgtGsMaxVertOut,
			             sh_regs.m_vgtGsOutPrimType);
		}
	}

	if (GraphicsRenderColorDecompress(buffer, *ctx))
	{
		return;
	}
	if (GraphicsRenderColorEliminateFastClear(submit_id, buffer, *ctx))
	{
		MaybeDumpIndexDrawSkip("fast-clear-eliminate", index_count, draw_modifier, type);
		return;
	}
	if (GraphicsRenderColorResolve(submit_id, buffer, *ctx))
	{
		MaybeDumpIndexDrawSkip("color-resolve", index_count, draw_modifier, type);
		return;
	}
	const bool depth_stencil_copy = ctx->GetRenderControl().depth_copy || ctx->GetRenderControl().stencil_copy;
	if (depth_stencil_copy)
	{
		MaybeDumpIndexDrawSkip("depth-stencil-copy", index_count, draw_modifier, type);
		uc_print("GraphicsRenderDrawIndex():UserConfig:", *ucfg);
		uc_check(*ucfg);

		hw_print(*ctx);
		hw_check(*ctx, true);

		KYTY_LOG_DEBUG("GraphicsRenderDrawIndex():Parameters:\n");
		KYTY_LOG_DEBUG("\t index_type_and_size = 0x%08" PRIx32 "\n", index_type_and_size);
		KYTY_LOG_DEBUG("\t index_count         = 0x%08" PRIx32 "\n", index_count);
		KYTY_LOG_DEBUG("\t index_addr          = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(index_addr));
		KYTY_LOG_DEBUG("\t draw_modifier       = 0x%016" PRIx64 "\n", draw_modifier);
		KYTY_LOG_DEBUG("\t type                = 0x%08" PRIx32 "\n", type);

		if (!AutoDrawModifierSupported(draw_modifier)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !AutoDrawModifierSupported(draw_modifier) condition ignored (continuing)\n"); }
		GraphicsRenderDepthStencilCopy(submit_id, buffer, ctx, ucfg, sh_ctx, index_count, index_type_and_size, index_addr,
		                                      instance_count, vertex_offset_add, first_instance, pending_submission);
		return;
	}

	if (const char* reason = shader_disable_reason(sh_ctx); reason != nullptr)
	{
		MaybeDumpIndexDrawSkip(reason, index_count, draw_modifier, type);
		return;
	}

	sh_print("GraphicsRenderDrawIndex():Shader:", *sh_ctx);
	sh_check(*sh_ctx);

	uc_print("GraphicsRenderDrawIndex():UserConfig:", *ucfg);
	uc_check(*ucfg);

	hw_print(*ctx);
	hw_check(*ctx);

	if (ctx->GetShaderStages() != 0 && ctx->GetShaderStages() != 0x02002000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ctx->GetShaderStages() != 0 && ctx->GetShaderStages() != 0x02002000 condition ignored (continuing)\n"); }

	KYTY_LOG_DEBUG("GraphicsRenderDrawIndex():Parameters:\n");
	KYTY_LOG_DEBUG("\t index_type_and_size = 0x%08" PRIx32 "\n", index_type_and_size);
	KYTY_LOG_DEBUG("\t index_count         = 0x%08" PRIx32 "\n", index_count);
	KYTY_LOG_DEBUG("\t index_addr          = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(index_addr));
	KYTY_LOG_DEBUG("\t draw_modifier       = 0x%016" PRIx64 "\n", draw_modifier);
	KYTY_LOG_DEBUG("\t type                = 0x%08" PRIx32 "\n", type);
	KYTY_LOG_DEBUG("\t instance_count      = 0x%08" PRIx32 "\n", instance_count);
	KYTY_LOG_DEBUG("\t vertex_offset_add   = 0x%08" PRIx32 "\n", static_cast<uint32_t>(vertex_offset_add));
	KYTY_LOG_DEBUG("\t first_instance      = 0x%08" PRIx32 "\n", first_instance);

	VkIndexType index_type = VK_INDEX_TYPE_UINT16;
	uint64_t    index_size = 0;

	switch (index_type_and_size)
	{
		case 0:
			index_type = VK_INDEX_TYPE_UINT16;
			index_size = 2 * static_cast<uint64_t>(index_count);
			break;
		case 1:
			index_type = VK_INDEX_TYPE_UINT32;
			index_size = 4 * static_cast<uint64_t>(index_count);
			break;
		default: if (index_type_and_size != 0 && index_type_and_size != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: index_type_and_size != 0 && index_type_and_size != 1 condition ignored (continuing)\n"); }
	}
	geometry_plan.info.indexed      = true;
	geometry_plan.info.index_format = index_type == VK_INDEX_TYPE_UINT16 ? 1u : 0u;

	if (!AutoDrawModifierSupported(draw_modifier)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !AutoDrawModifierSupported(draw_modifier) condition ignored (continuing)\n"); }
	if (type != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: type != 1 condition ignored (continuing)\n"); }

	RenderDepthInfo depth_info;
	RenderColorInfo color_info;
	DescribeRenderDepthInfo(*ctx, &depth_info);
	DescribeRenderColorInfo(buffer, *ctx, &color_info);
	if (indirect != nullptr && !IndexedIndirectTargetsEligible(color_info, depth_info))
	{
		return;
	}
	const bool ps_required = State::PixelShaderStageRequired(ctx->GetRenderTargetMask(), ctx->GetShaderRegisters(), ctx->GetAlphaToMaskEnable());
	// Without color or depth, the draw has an effect only through a pixel
	// shader the DB executes for its memory writes (EXEC_ON_NOOP).
	const bool       no_attachment         = !RenderColorHasActiveTarget(color_info) && depth_info.format == VK_FORMAT_UNDEFINED;
	const VkExtent2D attachmentless_extent = no_attachment && ps_required ? AttachmentlessDrawExtent(*ctx) : VkExtent2D {};
	if (no_attachment && attachmentless_extent.width == 0)
	{
		MaybeDumpIndexDrawSkip("no-output", index_count, draw_modifier, type);
		return;
	}
	VulkanSampleLocationState sample_locations {};
	aa_check_for_attachment_samples(*ctx, resolve_render_attachment_sample_count(color_info, depth_info), &sample_locations);
	// A geometry pass derives its inputs and a probe selects the draw by its guest count, so neither
	// takes inputs prepared ahead.
	if (geometry_pass || indirect != nullptr || DrawProbeSelectorSet())
	{
		prepared = nullptr;
	}
	// The inputs analysed here live on the heap: GCC zeroes the whole storage of a default std::optional,
	// several kilobytes on every draw, even when the draw takes prepared inputs.
	std::unique_ptr<ShaderVertexInputInfo> analysed_vs;
	if (prepared == nullptr)
	{
		analysed_vs = std::make_unique<ShaderVertexInputInfo>();
	}
	ShaderVertexInputInfo& vs_input_info = prepared != nullptr ? prepared->vs : *analysed_vs;
	if (prepared == nullptr)
	{
		ShaderGetInputInfoVS(&sh_ctx->GetVs(), &ctx->GetShaderRegisters(), &vs_input_info, &ctx->GetShaderStagesRaw());
	}
	MaybeReportNativeWaveInput(*ctx, *ucfg, *sh_ctx, vs_input_info,
	                          {index_count, true, index_type_and_size, first_instance, instance_count,
	                           reinterpret_cast<uint64_t>(index_addr), vertex_offset_add, draw_modifier});
	// Probes select draws by their guest count, which only the device knows for an indirect record.
	if (indirect == nullptr && DrawProbeSelectorSet() && ShaderVertexClipProbeEligible(Config::IsNextGen(), sh_ctx->GetVs().vs_embedded))
	{
		vs_input_info.clip_probe = ShaderResolveVertexClipProbeConfig(sh_ctx->GetVs().gs_regs.chksum, true, index_count);
	}
	if (!vs_input_info.input_resources_valid)
	{
		MaybeDumpIndexDrawSkip("invalid-vs-resources", index_count, draw_modifier, type);
		return;
	}
	// A geometry pass runs the guest program; the host vertex stage draws its output.
	// Built only for a geometry pass, on the heap: an input info zeroes several kilobytes and allocates, and
	// GCC zeroes the whole storage of a default std::optional.
	std::unique_ptr<ShaderVertexInputInfo> geometry_front;
	if (geometry_pass)
	{
		geometry_front = std::make_unique<ShaderVertexInputInfo>(MakeGeometryFrontInput(vs_input_info));
		vs_input_info  = MakeGeometryPullInput(vs_input_info, geometry_plan);
	}

	PrimitiveDrawPlan primitive_plan {};
	if (geometry_pass)
	{
		primitive_plan.topology   = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		primitive_plan.draw_count = geometry_plan.groups * geometry_plan.info.GroupLanes() * 3u;
	} else if (!GraphicsResolvePrimitiveDrawPlan(ucfg->GetPrimType(), index_count, vs_input_info.buffers_num, true, &primitive_plan))
	{
		static std::atomic_uint32_t unsupported_indexed_draws {0};
		if (unsupported_indexed_draws.fetch_add(1, std::memory_order_relaxed) < 16u)
		{
			KYTY_LOG_DEBUG( "WARNING: skipping unsupported indexed primitive: type=%u count=%u vertex_buffers=%d\n",
			             ucfg->GetPrimType(), index_count, vs_input_info.buffers_num);
		}
		MaybeDumpIndexDrawSkip("unsupported-primitive", index_count, draw_modifier, type);
		return;
	}
	MaybeDumpPrimitiveDrawPlan("indexed", ucfg->GetPrimType(), index_count, vs_input_info.buffers_num, true, primitive_plan);

	std::unique_ptr<ShaderPixelInputInfo> analysed_ps;
	if (prepared == nullptr)
	{
		analysed_ps = std::make_unique<ShaderPixelInputInfo>();
	}
	ShaderPixelInputInfo& ps_input_info = prepared != nullptr ? prepared->ps : *analysed_ps;
	if (prepared == nullptr)
	{
		ShaderGetInputInfoPS(&sh_ctx->GetPs(), &ctx->GetShaderRegisters(), &vs_input_info, ctx->GetRenderTargetMask(), &ps_input_info,
		                     !ps_required);
	}
	if (indirect == nullptr && DrawProbeSelectorSet())
	{
		ps_input_info.fragment_tap = ShaderResolveFragmentTapConfig(sh_ctx->GetPs().ps_regs.chksum, true, index_count);
	}
	if (indirect == nullptr && DrawProbeSelectorSet() && ShaderPixelInput0ProbeEligible(Config::IsNextGen(), sh_ctx->GetPs().ps_embedded))
	{
		ps_input_info.input0_probe =
		    ShaderResolvePixelProbeConfig(sh_ctx->GetPs().ps_regs.chksum, true, index_count, ps_input_info.stage_enabled);
	}
	ValidatePixelProbeSelection(sh_ctx->GetPs(), ctx->GetShaderRegisters(), &vs_input_info, &ps_input_info);
	GuestDeviceAddressTable device_address_table {};
	int32_t vertex_offset = 0;
	if (!ShaderResolveVertexOffset(ucfg->GetIndexOffset(), geometry_pass ? *geometry_front : vs_input_info, &vertex_offset,
	                               vertex_offset_add))
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: indexed vertex offset is outside int32 range; draw skipped\n");
		return;
	}
	// Outside a geometry pass the vertex range comes from the indexes the GPU reads: the
	// guest's own pages when they hold the current bytes, else a snapshot. Both exclude
	// writable storage over the indexes, so the seed below leaves them alone.
	const uint64_t          index_addr_u64     = reinterpret_cast<uint64_t>(index_addr);
	VkBuffer                guest_indices      = nullptr;
	VkDeviceSize            guest_index_offset = 0;
	VulkanBuffer*           index_snapshot     = nullptr;
	uint64_t                index_upload_ns    = 0;
	VertexRecordRequirement vertex_requirement {};
	if (!geometry_pass)
	{
		const auto index_upload_start = DrawStageClock::now();
		if (!ResolveGuestIndexPages(index_addr_u64, index_size, index_type, &guest_indices,
		                            &guest_index_offset))
		{
			index_snapshot = TryUploadTransientReadOnlyBuffer(buffer, index_addr_u64, index_size, true,
			                                                  VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
		}
		index_upload_ns = DrawStageElapsedNs(index_upload_start);
		// The base vertex of an indirect record is unknown here, so its window bounds no record.
		if (guest_indices != nullptr && indirect == nullptr)
		{
			const uint32_t element_size = index_type == VK_INDEX_TYPE_UINT16 ? 2u : 4u;
			const auto     range        = GraphicsRenderIndexValueRange(index_addr, index_count, element_size);
			vertex_requirement          = VertexRecordsOfIndexRange(range.first, range.second, vertex_offset);
		}
		if (index_snapshot != nullptr && indirect == nullptr)
		{
			vertex_requirement = ResolveSnapshotIndexedVertexRecords(buffer, index_snapshot, index_addr_u64, index_count, index_type, vertex_offset);
		}
	}
	const VertexStreamDrawRange draw_range {vertex_requirement.first, vertex_requirement.records, true, first_instance, instance_count};
	const bool                  indices_exact    = index_snapshot != nullptr || guest_indices != nullptr;
	const bool                  draw_range_known = indirect == nullptr && indices_exact &&
	                                               vertex_requirement.valid;
	if (!PrepareVertexStreamsForRead(buffer, vs_input_info, draw_range_known ? &draw_range : nullptr, pending_submission) ||
	    PrepareGuestDeviceAddressForRead(buffer, geometry_pass ? geometry_front->bind : vs_input_info.bind, &ps_input_info.bind,
	                                     &device_address_table, pending_submission) != GuestDeviceAddressReadPreparation::Ready)
	{
		return;
	}
	GpuMemoryMutationConflictScope mutation_conflict(pending_submission);
	const auto depth_only_resolution = PrepareDepthOnlyDisplayResolutionCohort(buffer, color_info, depth_info);
	RequireSupportedRenderResolutionPlan(depth_only_resolution);
	const auto resolution = PrepareDisplayResolutionCohort(buffer, &color_info, depth_info, &ps_input_info);
	RequireSupportedRenderResolutionPlan(resolution);
	const auto target_resolution = PrepareRenderTargetResolutionCohort(buffer, &color_info, depth_info, &ps_input_info);
	RequireSupportedRenderResolutionPlan(target_resolution);
	const auto materialization_start = DrawStageClock::now();
	DebugStatsRecordDrawStateSetup(DrawStageSpanNs(state_setup_start, materialization_start));
	const auto& materialization_resolution = SelectMaterializationResolution(color_info, depth_only_resolution, resolution,
	                                                                         target_resolution);
	MaterializeRenderDepthInfo(
	    submit_id, buffer, &depth_info,
	    materialization_resolution.classification == ResolutionClassification::Scaled ? materialization_resolution.host_extent.width : 0,
	    materialization_resolution.classification == ResolutionClassification::Scaled ? materialization_resolution.host_extent.height : 0,
	    &sample_locations);
	MaterializeRenderColorInfo(submit_id, buffer, &color_info);
	CommitMaterializedRenderResolutionPlan(materialization_resolution, color_info, depth_info);
	// Guest depth size 0 can materialize as 1x1 while color is full-screen; drop it
	// before framebuffer/pipeline creation so Xe does not hang on illegal FB extent.
	SanitizeRenderDepthAgainstColor(&color_info, &depth_info);
	CollapseRenderColorLayersWithoutLayerExport(&color_info, ctx->GetShaderRegisters().m_paClVsOutCntl);
	ps_input_info.dual_source_blend = ResolveDrawDualSourceBlend(ctx, sh_ctx->GetPs(), color_info, ps_input_info);
	const auto pipeline_setup_start = DrawStageClock::now();
	DebugStatsRecordDrawMaterialization(DrawStageSpanNs(materialization_start, pipeline_setup_start));
	const auto depth_access = ResolveDrawDepthStencilAccess(buffer, depth_info, vs_input_info.bind, ps_input_info.bind, *sh_ctx);
	auto* framebuffer = g_render_ctx->GetFramebufferCache()->CreateFramebuffer(&color_info, &depth_info, depth_access, attachmentless_extent);
	const VulkanImage* stencil_attached_depth =
	    depth_access == DepthStencilAttachmentAccess::DepthReadOnly ? depth_info.vulkan_buffer : nullptr;

	if (framebuffer == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer == nullptr condition ignored (continuing)\n"); }
	if (framebuffer->render_pass == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer->render_pass == nullptr condition ignored (continuing)\n"); }

	// The geometry pass reads the guest index buffer itself, through the
	// device-address table, so GPU-written indexes are seen in queue order; the
	// pull stage then draws the output records without an index buffer.
	if (geometry_pass && indirect == nullptr)
	{
		RecordGeometryPass(submit_id, buffer, *ctx, *sh_ctx, &*geometry_front, geometry_plan, vertex_offset, first_instance,
		                   &device_address_table, &vs_input_info, reinterpret_cast<uint64_t>(index_addr), pending_submission);
		if (pending_submission->sequence != 0)
		{
			return;
		}
		vertex_offset  = 0;
		instance_count = 1;
		first_instance = 0;
	}
	// After the pass, which may move the recording to a new command buffer.
	auto* vk_buffer = buffer->StateTarget();
	if (geometry_pass)
	{
		vertex_requirement = ResolveLinearVertexRecords(0u, primitive_plan.draw_count);
	} else if (!indices_exact && indirect == nullptr)
	{
		vertex_requirement = ResolveIndexedVertexRecords(index_addr, index_count, index_type, vertex_offset);
	}
	if (!vertex_requirement.valid)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: indexed vertex range is invalid; draw skipped\n");
		return;
	}
	const uint32_t vertex_records = vertex_requirement.records;

	MaybeDumpIndexDrawReady(color_info, depth_info, *ctx, *sh_ctx, vs_input_info, ps_input_info, index_count, index_type_and_size,
	                        draw_modifier, type, ucfg->GetPrimType());
	MaybeDumpUiDraw(color_info, vs_input_info, ps_input_info, *ctx, *ucfg, index_count, index_type_and_size, true,
	                static_cast<uint32_t>(draw_modifier));

	auto* vertex_clip_probe = ReserveVertexClipProbe(buffer, &vs_input_info, &ps_input_info, sh_ctx->GetVs().gs_regs.chksum,
	                                                sh_ctx->GetPs().ps_regs.chksum, true, index_count, depth_info, color_info,
	                                                *framebuffer);
	if (vertex_clip_probe != nullptr && ps_input_info.input0_probe.kind == ShaderPixelProbeKind::FinalMrtResult)
	{
		TraceRenderTargetLifetimeProbeDepthAttempt(
		    submit_id, sh_ctx->GetPs().ps_regs.chksum, sh_ctx->GetVs().gs_regs.chksum, true, index_count,
		    ps_input_info.input0_probe.match_ordinal, ps_input_info.input0_probe.mrt_target,
		    ps_input_info.input0_probe.export_ordinal, depth_info, *framebuffer, *ctx, sample_locations);
	}
	const bool prepared_ids = prepared != nullptr && ps_input_info.host_to_guest_scale == prepared->ids_host_to_guest_scale &&
	                          ps_input_info.dual_source_blend == prepared->ids_dual_source_blend;
	auto*      pipeline     = g_render_ctx->GetPipelineCache()->CreatePipeline(
	    buffer, framebuffer, &color_info, &depth_info, &vs_input_info, ctx, sh_ctx, &ps_input_info, primitive_plan.topology, primitive_plan.expand_rects,
	    sample_locations, prepared_ids ? &prepared->vs_id : nullptr, prepared_ids ? &prepared->ps_id : nullptr, &device_address_table);
	DebugStatsRecordDrawPipelineSetup(DrawStageElapsedNs(pipeline_setup_start));
	// Later geometry passes may read what this draw writes.
	if (pipeline->writes_guest_memory)
	{
		buffer->BreakGeometrySegment();
	}

	if (pipeline->transport != nullptr && indirect != nullptr)
	{
		return;
	}
	if (pipeline->transport != nullptr)
	{
		FragmentTransportGeometry geometry {};
		// The transport draw binds its indexes as a buffer object.
		geometry.indices = geometry_pass || guest_indices != nullptr
		                       ? TryUploadTransientReadOnlyBuffer(buffer, index_addr_u64, index_size, true, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)
		                       : index_snapshot;
		geometry.indices_snapshotted = geometry.indices != nullptr;
		if (geometry.indices == nullptr)
		{
			geometry.indices = static_cast<VulkanBuffer*>(
			    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, index_addr_u64, index_size, IndexBufferGpuObject()));
		}
		if (geometry.indices == nullptr)
		{
			EXIT("fragment transport index buffer is unavailable\n");
		}
		geometry.index_type  = index_type;
		geometry.base_vertex = vertex_offset;
		framebuffer = FragmentTransportLoadingFramebuffer(buffer, framebuffer, &color_info, &depth_info, depth_access, attachmentless_extent,
		                                                  sample_locations);
		GraphicsRenderFragmentTransportDraw(submit_id, buffer, sh_ctx, framebuffer, &color_info, &depth_info, sample_locations, vs_input_info,
		                                    ps_input_info, vertex_requirement.first, vertex_records, device_address_table,
		                                    stencil_attached_depth, pipeline, primitive_plan, instance_count, first_instance, geometry);
		return;
	}


	// EXIT_NOT_IMPLEMENTED(vs_input_info.buffers_num > 1);

	// The conversion closes the pass and binds its own compute state, so it precedes the draw's state.
	VulkanBuffer* indirect_args = nullptr;
	if (indirect != nullptr && geometry_pass)
	{
		indirect_args = RecordGeometryIndirectPass(submit_id, buffer, *ctx, *sh_ctx, &*geometry_front, geometry_plan, indirect_source,
		                                           *indirect, index_count, vertex_offset, reinterpret_cast<uint64_t>(index_addr),
		                                           &device_address_table, &vs_input_info, pending_submission);
		if (indirect_args == nullptr)
		{
			return;
		}
		// After the pass, which may move the recording to a new command buffer.
		vk_buffer = buffer->StateTarget();
	} else if (indirect != nullptr)
	{
		indirect_args = GraphicsRenderRecordDrawIndexedIndirectArgs(buffer, indirect_source.buffer, indirect_source.offset, index_count,
		                                                            vertex_offset, indirect->latch_queue, indirect->previous_instances);
		if (indirect_args == nullptr)
		{
			return;
		}
	}

	const auto resource_binding_start = DrawStageClock::now();
	buffer->SeparateDepthKillDraw(ps_input_info.ps_pixel_kill_enable && depth_info.depth_write_enable && !depth_info.suppress_depth_write);
	buffer->BindDrawPipeline(vk_buffer, pipeline->pipeline);

	SetDynamicParams(buffer, vk_buffer, pipeline);

	// The vertex range was resolved from the guest indexes; only their snapshot or the
	// guest pages that hold them have the same values when the GPU reads them. A geometry
	// pass already consumed the indexes on the GPU; the pull stage draws without them.
	bool indices_snapshotted = true;
	if (!geometry_pass)
	{
		const auto index_buffer_binding_start = DrawStageClock::now();
		VkBuffer   bound                      = guest_indices;
		indices_snapshotted                   = indices_exact;
		if (bound == nullptr)
		{
			VulkanBuffer* indices = index_snapshot;
			if (indices == nullptr)
			{
				indices = static_cast<VulkanBuffer*>(GpuMemoryCreateObject(
				    submit_id, g_render_ctx->GetGraphicCtx(), buffer, index_addr_u64, index_size,
				    IndexBufferGpuObject()));
			}
			if (indices == nullptr)
			{
				KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: indices == nullptr condition ignored (continuing)\n");
			}
			bound = indices->buffer;
		}

		buffer->DeferredState(vk_buffer)->BindIndexBuffer(bound, guest_index_offset, index_type);
		DebugStatsRecordDrawIndexBufferBinding(DrawStageElapsedNs(index_buffer_binding_start) + index_upload_ns);
	}

	const auto     vertex_buffer_binding_start = DrawStageClock::now();
	BindVertexBuffers(submit_id, buffer, vk_buffer, vs_input_info, vertex_requirement.first, vertex_records,
	                  indirect == nullptr && indices_snapshotted, first_instance, instance_count);
	DebugStatsRecordDrawVertexBufferBinding(DrawStageElapsedNs(vertex_buffer_binding_start));

	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline_layout, vs_input_info.bind,
	                VK_SHADER_STAGE_VERTEX_BIT, DescriptorCache::Stage::Vertex, 0, nullptr, sh_ctx->GetVs().gs_regs.chksum,
	                stencil_attached_depth, nullptr, &device_address_table, ScaledImageReadAccess::Refused, &color_info);

	uint32_t declared_vertex_records = 0;
	for (int buffer_index = 0; buffer_index < vs_input_info.buffers_num; ++buffer_index)
	{
		const auto& stream = vs_input_info.buffers[buffer_index];
		declared_vertex_records = stream.instance ? declared_vertex_records : std::max(declared_vertex_records, stream.num_records);
	}
	const auto guest_vp_xy = State::ResolveViewportXy(ctx->GetScreenViewport().viewports[0].xscale,
	                                                  ctx->GetScreenViewport().viewports[0].xoffset,
	                                                  ctx->GetScreenViewport().viewports[0].yscale,
	                                                  ctx->GetScreenViewport().viewports[0].yoffset);
	const auto guest_vp_z = State::ResolveViewportDepth(
	    ctx->GetScreenViewport().viewports[0].zscale, ctx->GetScreenViewport().viewports[0].zoffset,
	    ctx->GetClipControl().dx_clip_space, g_render_ctx->GetGraphicCtx()->depth_range_unrestricted_supported,
	    ctx->GetScreenViewport().viewports[0].zmin, ctx->GetScreenViewport().viewports[0].zmax);
	const DrawMaterialTraceContext material_trace {.ps_checksum = sh_ctx->GetPs().ps_regs.chksum,
	                                               .ps_addr = sh_ctx->GetPs().ps_regs.data_addr,
	                                               .ps_in_control = ctx->GetShaderRegisters().ps_in_control,
	                                               .ps_required_subgroup = ps_input_info.required_subgroup_size,
	                                               .vs_checksum = sh_ctx->GetVs().gs_regs.chksum,
	                                               .vs_addr = sh_ctx->GetVs().vs_regs.data_addr != 0
	                                                              ? sh_ctx->GetVs().vs_regs.data_addr
	                                                              : sh_ctx->GetVs().es_regs.data_addr,
	                                               .vs_export_count = vs_input_info.export_count,
	                                               .vertex_float_mode = vs_input_info.gs_prolog
	                                                                        ? sh_ctx->GetVs().gs_regs.rsrc1.float_mode
	                                                                        : sh_ctx->GetVs().vs_regs.rsrc1.float_mode,
	                                               .vertex_dx10_clamp = vs_input_info.gs_prolog
	                                                                         ? sh_ctx->GetVs().gs_regs.rsrc1.dx10_clamp
	                                                                         : sh_ctx->GetVs().vs_regs.rsrc1.dx10_clamp,
	                                               .vertex_ieee_mode = vs_input_info.gs_prolog
	                                                                      ? sh_ctx->GetVs().gs_regs.rsrc1.ieee_mode
	                                                                      : sh_ctx->GetVs().vs_regs.rsrc1.ieee_mode,
	                                               .indexed = true,
	                                               .primitive_type = ucfg->GetPrimType(),
	                                               .guest_count = index_count,
	                                               .index_type = index_type_and_size,
	                                               .index_addr = reinterpret_cast<uint64_t>(index_addr),
	                                               .index_size = index_size,
	                                               .vertex_offset = vertex_offset,
	                                               .instance_count = instance_count,
	                                               .first_instance = first_instance,
	                                               .required_vertex_records = vertex_records,
	                                               .vertex_input = &vs_input_info,
	                                               .color = &color_info,
	                                               .depth = &depth_info,
	                                               .hardware = ctx,
	                                               .framebuffer = framebuffer,
	                                               .declared_vertex_records = declared_vertex_records,
	                                               .target_mask = ctx->GetRenderTargetMask(),
	                                               .blend_enable = ctx->GetBlendControl(0).enable ? 1u : 0u,
	                                               .blend_src = ctx->GetBlendControl(0).color_srcblend,
	                                               .blend_op = ctx->GetBlendControl(0).color_comb_fcn,
	                                               .blend_dst = ctx->GetBlendControl(0).color_destblend,
	                                               .blend_bypass = ctx->GetRenderTarget(0).info.blend_bypass ? 1u : 0u,
	                                               .color_mask = State::ResolveColorWriteAgainstDepth(
	                                                   State::ResolveColorWriteMask(ctx->GetRenderTargetMask(),
	                                                                                ctx->GetShaderRegisters().m_cbShaderMask, 0),
	                                                   ctx->GetDepthControl().color_writes_on_depth_pass_disable,
	                                                   ctx->GetDepthControl().color_writes_on_depth_fail_enable),
	                                               .color_on_depth_fail =
	                                                   ctx->GetDepthControl().color_writes_on_depth_fail_enable ? 1u : 0u,
	                                               .color_off_depth_pass =
	                                                   ctx->GetDepthControl().color_writes_on_depth_pass_disable ? 1u : 0u,
	                                               .cull_front = ctx->GetModeControl().cull_front ? 1u : 0u,
	                                               .cull_back = ctx->GetModeControl().cull_back ? 1u : 0u,
	                                               .face = ctx->GetModeControl().face ? 1u : 0u,
	                                               .vp_x = guest_vp_xy.x,
	                                               .vp_y = guest_vp_xy.y,
	                                               .vp_width = guest_vp_xy.width,
	                                               .vp_height = guest_vp_xy.height,
	                                               .vp_zmin = guest_vp_z.min_depth,
	                                               .vp_zmax = guest_vp_z.max_depth,
	                                               .dx_clip = ctx->GetClipControl().dx_clip_space ? 1u : 0u,
	                                               .ps_input_num = ps_input_info.input_num,
	                                               .interpolators = {ps_input_info.interpolator_settings[0],
	                                                                 ps_input_info.interpolator_settings[1],
	                                                                 ps_input_info.interpolator_settings[2],
	                                                                 ps_input_info.interpolator_settings[3],
	                                                                 ps_input_info.interpolator_settings[4],
	                                                                 ps_input_info.interpolator_settings[5],
	                                                                 ps_input_info.interpolator_settings[6],
	                                                                 ps_input_info.interpolator_settings[7]}};
	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline_layout, ps_input_info.bind,
	                VK_SHADER_STAGE_FRAGMENT_BIT, DescriptorCache::Stage::Pixel, 0, &material_trace, sh_ctx->GetPs().ps_regs.chksum,
	                stencil_attached_depth, nullptr, &device_address_table, ResolvePixelScaledImageReadAccess(ps_input_info),
	                &color_info);
	if (mutation_conflict.Close())
	{
		return;
	}
	TraceRenderTargetLifetimeDraw(submit_id, material_trace);

	DebugStatsRecordDrawResourceBinding(DrawStageElapsedNs(resource_binding_start));
	GraphicsOperationTraceIndexedDraw(reinterpret_cast<uint64_t>(index_addr), index_size, index_type_and_size <= 1u, vs_input_info,
	                                  ps_input_info, OperationTraceColorOutputs(color_info), OperationTraceDepthOf(depth_info));

	const auto command_emission_start = DrawStageClock::now();
	if (vertex_clip_probe != nullptr)
	{
		vertex_clip_probe->Arm(buffer, pipeline->pipeline_layout);
		vertex_clip_probe->CaptureAttachmentBeforePass(buffer);
	}
	buffer->BeginRenderPass(framebuffer, &color_info, &depth_info, &sample_locations);
	if (vertex_clip_probe != nullptr)
	{
		vertex_clip_probe->BeginDepthPassQuery(buffer);
	}
	uint32_t host_draws = 0;
	if (indirect_args != nullptr && geometry_pass)
	{
		vkCmdDrawIndirect(buffer->RecordInsideRenderPass(), indirect_args->buffer, kGeometryIndirectDrawOffset, 1, sizeof(VkDrawIndirectCommand));
		DebugStatsRecordDraw();
		host_draws++;
		indirect->recorded = true;
	} else if (indirect_args != nullptr)
	{
		vkCmdDrawIndexedIndirect(buffer->RecordInsideRenderPass(), indirect_args->buffer, 0, 1, sizeof(VkDrawIndexedIndirectCommand));
		DebugStatsRecordDraw();
		host_draws++;
		indirect->recorded = true;
	} else if (geometry_pass)
	{
		// The pull stage reads the pass output records; no index buffer applies.
		vkCmdDraw(buffer->RecordInsideRenderPass(), primitive_plan.draw_count, instance_count, 0u, first_instance);
		DebugStatsRecordDraw();
		host_draws++;
	} else if (primitive_plan.chunked)
	{
		for (uint32_t i = 0; i < index_count; i += primitive_plan.chunk_count)
		{
			buffer->DeferredDraw()->DrawIndexed(primitive_plan.chunk_count, instance_count, i, vertex_offset, first_instance);
			DebugStatsRecordDraw();
			host_draws++;
		}
	} else
	{
		buffer->DeferredDraw()->DrawIndexed(primitive_plan.draw_count, instance_count, 0, vertex_offset, first_instance);
		DebugStatsRecordDraw();
		host_draws++;
	}
	RecordRecentGuestDraw(submit_id, buffer, *sh_ctx, VulkanRecentDrawKind::DrawIndexed, ucfg->GetPrimType(), index_count,
	                      instance_count, vertex_offset, first_instance, host_draws);
	if (vertex_clip_probe != nullptr)
	{
		vertex_clip_probe->EndDepthPassQuery(buffer);
	}

	// The pass stays open for a following draw on the same framebuffer. The
	// vertex-clip probe reads its results with transfers outside it.
	if (vertex_clip_probe != nullptr)
	{
		buffer->CloseRenderPass();
		vertex_clip_probe->Finish(buffer);
	}

	MaybeDumpColorTargets(g_render_ctx->GetGraphicCtx(), color_info);

	InvalidateDrawnColorTargets(color_info, ps_input_info);
	InvalidateMemoryObject(depth_info);
	DebugStatsRecordDrawCommandEmission(DrawStageElapsedNs(command_emission_start));
}

void GraphicsRenderDrawIndex(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg, HW::Shader* sh_ctx,
                             uint32_t index_type_and_size, uint32_t index_count, const void* index_addr, uint64_t draw_modifier,
                             uint32_t type, uint32_t instance_count, int32_t vertex_offset_add, uint32_t first_instance,
                             SubmissionId* pending_submission, PreparedDrawInputs* prepared)
{
	RecordIndexedDraw(submit_id, buffer, ctx, ucfg, sh_ctx, index_type_and_size, index_count, index_addr, draw_modifier, type,
	                  instance_count, vertex_offset_add, first_instance, pending_submission, nullptr, prepared);
}

bool GraphicsRenderDrawIndexIndirect(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg, HW::Shader* sh_ctx,
                                     uint32_t index_type_and_size, uint32_t index_window, const void* index_base, uint64_t args_address,
                                     uint32_t latch_queue, uint32_t previous_instances, SubmissionId* pending_submission)
{
	IndexedIndirectSource indirect {.args_address = args_address, .latch_queue = latch_queue, .previous_instances = previous_instances};
	// Instance count zero binds every declared record of per-instance streams.
	RecordIndexedDraw(submit_id, buffer, ctx, ucfg, sh_ctx, index_type_and_size, index_window, index_base, 0, 1, 0, 0, 0,
	                  pending_submission, &indirect, nullptr);
	return indirect.recorded;
}

// Whether the recording of a direct draw reaches its shader input analysis for these registers. It
// rejects every draw the recording leaves before that analysis, so inputs are never prepared for a draw
// whose shaders the recording does not analyse. A draw without a depth target is rejected because its
// no-output exit depends on the host color targets.
static bool DrawInputsPreparable(const HW::Context& ctx, const HW::UserConfig& ucfg, HW::Shader* sh_ctx, bool geometry_pass)
{
	if (!DrawHasValidVertexShader(*sh_ctx) || (!geometry_pass && ShouldSkipUnsupportedGeShader(ctx, ucfg, *sh_ctx)))
	{
		return false;
	}
	// Color decompression (6), fast-clear elimination (2) and resolve (3) replace the draw.
	const auto color_mode = static_cast<uint32_t>(ctx.GetColorControl().mode);
	if (color_mode == 6u || color_mode == 2u || color_mode == 3u || ctx.GetRenderControl().depth_copy ||
	    ctx.GetRenderControl().stencil_copy || shader_disable_reason(sh_ctx) != nullptr)
	{
		return false;
	}
	RenderDepthInfo depth_info;
	DescribeRenderDepthInfo(ctx, &depth_info);
	return depth_info.format != VK_FORMAT_UNDEFINED;
}

// RecordIndexedDraw analyses the inputs of a geometry pass itself.
static bool IndexedDrawInputsPreparable(const HW::Context& ctx, const HW::UserConfig& ucfg, HW::Shader* sh_ctx, uint32_t index_count,
                                        uint32_t instance_count)
{
	if (index_count == 0)
	{
		return false;
	}
	GeometryDrawPlan geometry_plan;
	if (ResolveGeometryDraw(ctx, ucfg, *sh_ctx, index_count, instance_count, &geometry_plan))
	{
		return false;
	}
	return DrawInputsPreparable(ctx, ucfg, sh_ctx, false);
}

bool GraphicsRenderPrepareIndexedDrawInputs(const HW::Context& ctx, const HW::UserConfig& ucfg, HW::Shader* sh_ctx,
                                            uint32_t index_count, uint32_t instance_count, PreparedDrawInputs* inputs)
{
	EXIT_IF(sh_ctx == nullptr || inputs == nullptr);
	if (!IndexedDrawInputsPreparable(ctx, ucfg, sh_ctx, index_count, instance_count))
	{
		return false;
	}
	ShaderGetInputInfoVS(&sh_ctx->GetVs(), &ctx.GetShaderRegisters(), &inputs->vs, &ctx.GetShaderStagesRaw());
	PrimitiveDrawPlan primitive_plan {};
	if (!inputs->vs.input_resources_valid ||
	    !GraphicsResolvePrimitiveDrawPlan(ucfg.GetPrimType(), index_count, inputs->vs.buffers_num, true, &primitive_plan))
	{
		return false;
	}
	const bool ps_required =
	    State::PixelShaderStageRequired(ctx.GetRenderTargetMask(), ctx.GetShaderRegisters(), ctx.GetAlphaToMaskEnable());
	ShaderGetInputInfoPS(&sh_ctx->GetPs(), &ctx.GetShaderRegisters(), &inputs->vs, ctx.GetRenderTargetMask(), &inputs->ps, !ps_required);
	// The ids serialize every input; built here, they leave the recording thread.
	inputs->vs_id                   = ShaderGetIdVS(&sh_ctx->GetVs(), &inputs->vs);
	inputs->ps_id                   = ShaderGetIdPS(&sh_ctx->GetPs(), &inputs->ps);
	inputs->ids_host_to_guest_scale = inputs->ps.host_to_guest_scale;
	inputs->ids_dual_source_blend   = inputs->ps.dual_source_blend;
	return true;
}

bool GraphicsRenderPrepareAutoDrawInputs(const HW::Context& ctx, const HW::UserConfig& ucfg, HW::Shader* sh_ctx, uint32_t index_count,
                                         uint32_t instance_count, PreparedDrawInputs* inputs)
{
	EXIT_IF(sh_ctx == nullptr || inputs == nullptr);
	GeometryDrawPlan geometry_plan;
	const bool       geometry_pass = ResolveGeometryDraw(ctx, ucfg, *sh_ctx, index_count, instance_count, &geometry_plan);
	if (!DrawInputsPreparable(ctx, ucfg, sh_ctx, geometry_pass))
	{
		return false;
	}
	ShaderGetInputInfoVS(&sh_ctx->GetVs(), &ctx.GetShaderRegisters(), &inputs->vs, &ctx.GetShaderStagesRaw());
	if (!inputs->vs.input_resources_valid)
	{
		return false;
	}
	PrimitiveDrawPlan primitive_plan {};
	if (geometry_pass)
	{
		inputs->geometry_front = std::make_unique<ShaderVertexInputInfo>(MakeGeometryFrontInput(inputs->vs));
		inputs->vs             = MakeGeometryPullInput(inputs->vs, geometry_plan);
	} else if (!GraphicsResolvePrimitiveDrawPlan(ucfg.GetPrimType(), index_count, inputs->vs.buffers_num, false, &primitive_plan))
	{
		return false;
	}
	const bool ps_required =
	    State::PixelShaderStageRequired(ctx.GetRenderTargetMask(), ctx.GetShaderRegisters(), ctx.GetAlphaToMaskEnable());
	ShaderGetInputInfoPS(&sh_ctx->GetPs(), &ctx.GetShaderRegisters(), &inputs->vs, ctx.GetRenderTargetMask(), &inputs->ps, !ps_required);
	// A geometry pass writes its output address into the vertex inputs while it records, so its vertex id is
	// built then; the pixel id reads only the pixel inputs, which the pass leaves alone.
	if (!geometry_pass)
	{
		inputs->vs_id = ShaderGetIdVS(&sh_ctx->GetVs(), &inputs->vs);
	}
	inputs->ps_id                   = ShaderGetIdPS(&sh_ctx->GetPs(), &inputs->ps);
	inputs->ids_host_to_guest_scale = inputs->ps.host_to_guest_scale;
	inputs->ids_dual_source_blend   = inputs->ps.dual_source_blend;
	return true;
}

static bool GraphicsRenderDepthStencilCopyClearSource(uint64_t submit_id, CommandBuffer* buffer, RenderDepthInfo* source,
                                                       const VulkanSampleLocationState& sample_locations)
{
	EXIT_IF(buffer == nullptr || source == nullptr);

	if (!source->depth_clear_enable && !source->stencil_clear_enable)
	{
		return false;
	}

	RenderColorInfo no_color;
	auto* source_framebuffer = g_render_ctx->GetFramebufferCache()->CreateFramebuffer(&no_color, source);
	if (source_framebuffer == nullptr || source_framebuffer->render_pass == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source_framebuffer == nullptr || source_framebuffer->render_pass == nullptr condition ignored (continuing)\n"); }
	TraceRenderTargetLifetimeDepthClearPass(submit_id, *source, *source_framebuffer);
	buffer->BeginRenderPass(source_framebuffer, &no_color, source, &sample_locations);
	buffer->CloseRenderPass();
	return true;
}

static bool GraphicsRenderDepthStencilCopyStencilTestWrites(const RenderDepthInfo& depth)
{
	if (!depth.stencil_test_enable)
	{
		return false;
	}

	const auto face_writes = [](const PipelineStencilStaticState& face, const PipelineStencilDynamicState& dynamic)
	{
		return dynamic.writeMask != 0 &&
		       (face.failOp != VK_STENCIL_OP_KEEP || face.passOp != VK_STENCIL_OP_KEEP || face.depthFailOp != VK_STENCIL_OP_KEEP);
	};
	return face_writes(depth.stencil_static_front, depth.stencil_dynamic_front) ||
	       face_writes(depth.stencil_static_back, depth.stencil_dynamic_back);
}

static bool GraphicsRenderDepthStencilCopyStencilTestAffectsCoverage(const RenderDepthInfo& depth)
{
	if (!depth.stencil_test_enable)
	{
		return false;
	}
	return depth.stencil_static_front.compareOp != VK_COMPARE_OP_ALWAYS ||
	       depth.stencil_static_back.compareOp != VK_COMPARE_OP_ALWAYS;
}

void GraphicsRenderDepthStencilCopySetStencilTest(DepthStencilCopyStencilTest* target, const RenderDepthInfo& source,
	                                                      bool writable)
{
	EXIT_IF(target == nullptr);
	target->enabled = source.stencil_test_enable;
	if (!target->enabled)
	{
		return;
	}

	const auto copy_face = [writable](DepthStencilCopyStencilFace* destination, const PipelineStencilStaticState& static_state,
	                                  const PipelineStencilDynamicState& dynamic_state)
	{
		destination->fail_op       = (writable ? static_state.failOp : VK_STENCIL_OP_KEEP);
		destination->pass_op       = (writable ? static_state.passOp : VK_STENCIL_OP_KEEP);
		destination->depth_fail_op = (writable ? static_state.depthFailOp : VK_STENCIL_OP_KEEP);
		destination->compare_op    = static_state.compareOp;
		destination->compare_mask  = dynamic_state.compareMask;
		destination->write_mask    = (writable ? dynamic_state.writeMask : 0);
		destination->reference     = dynamic_state.reference;
	};
	copy_face(&target->front, source.stencil_static_front, source.stencil_dynamic_front);
	copy_face(&target->back, source.stencil_static_back, source.stencil_dynamic_back);
}

void GraphicsRenderDepthStencilCopySetDrawArea(const HW::Context& context, bool guest_triangle_strip,
	                                                    const VkExtent2D& guest_extent, const VkExtent2D& host_extent,
	                                                    DepthStencilCopyRequest* request)
{
	EXIT_IF(request == nullptr);

	if (!guest_triangle_strip)
	{
		request->viewport.x        = 0.0f;
		request->viewport.y        = 0.0f;
		request->viewport.width    = static_cast<float>(host_extent.width);
		request->viewport.height   = static_cast<float>(host_extent.height);
		request->viewport.minDepth = 0.0f;
		request->viewport.maxDepth = 1.0f;
		request->scissor.offset    = {0, 0};
		request->scissor.extent    = host_extent;
		return;
	}

	const auto& screen_viewport = context.GetScreenViewport();
	const auto  guest_xy = State::ResolveViewportXy(screen_viewport.viewports[0].xscale, screen_viewport.viewports[0].xoffset,
	                                                 screen_viewport.viewports[0].yscale, screen_viewport.viewports[0].yoffset);
	const auto guest_depth = State::ResolveViewportDepth(
	    screen_viewport.viewports[0].zscale, screen_viewport.viewports[0].zoffset, context.GetClipControl().dx_clip_space,
	    g_render_ctx->GetGraphicCtx()->depth_range_unrestricted_supported, screen_viewport.viewports[0].zmin,
	    screen_viewport.viewports[0].zmax);
	const auto guest_scissor = State::ResolveScissor(screen_viewport, context.GetScanModeControl(), 0);

	RenderResolutionTransform transform {};
	const ResolutionExtent         guest_resolution {guest_extent.width, guest_extent.height};
	const ResolutionExtent         host_resolution {host_extent.width, host_extent.height};
	if (CreateRenderResolutionTransform(guest_resolution, host_resolution, &transform) !=
	                     RenderResolutionTransformStatus::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: CreateRenderResolutionTransform(guest_resolution, host_resolution, &transform) ! condition ignored (continuing)\n"); }

	const ResolutionViewport guest_viewport {guest_xy.x, guest_xy.y, guest_xy.width, guest_xy.height, guest_depth.min_depth,
	                                         guest_depth.max_depth};
	ResolutionViewport host_viewport {};
	if (MapRenderResolutionViewport(transform, guest_viewport, &host_viewport) != RenderResolutionTransformStatus::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: MapRenderResolutionViewport(transform, guest_viewport, &host_viewport) != RenderResolutionTransformStatus::Success condition ignored (continuing)\n"); }

	const ResolutionScissorRect guest_scissor_rect {guest_scissor.left, guest_scissor.top, guest_scissor.right, guest_scissor.bottom};
	ResolutionScissorRect host_scissor {};
	if (MapRenderResolutionScissor(transform, guest_scissor_rect, &host_scissor) != RenderResolutionTransformStatus::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: MapRenderResolutionScissor(transform, guest_scissor_rect, &host_scissor) != RenderResolutionTransformStatus::Success condition ignored (continuing)\n"); }
	if (host_scissor.left < 0 || host_scissor.top < 0 || host_scissor.right < host_scissor.left ||
	                     host_scissor.bottom < host_scissor.top || static_cast<uint64_t>(host_scissor.right) > host_extent.width ||
	                     static_cast<uint64_t>(host_scissor.bottom) > host_extent.height) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: host_scissor.left < 0 || host_scissor.top < 0 || host_scissor.right < host_sciss condition ignored (continuing)\n"); }

	request->viewport.x        = static_cast<float>(host_viewport.x);
	request->viewport.y        = static_cast<float>(host_viewport.y);
	request->viewport.width    = static_cast<float>(host_viewport.width);
	request->viewport.height   = static_cast<float>(host_viewport.height);
	request->viewport.minDepth = static_cast<float>(host_viewport.min_depth);
	request->viewport.maxDepth = static_cast<float>(host_viewport.max_depth);
	request->scissor.offset    = {static_cast<int32_t>(host_scissor.left), static_cast<int32_t>(host_scissor.top)};
	request->scissor.extent    = {static_cast<uint32_t>(host_scissor.right - host_scissor.left),
	                              static_cast<uint32_t>(host_scissor.bottom - host_scissor.top)};
}

void GraphicsRenderDepthStencilCopyIssueDraw(uint64_t submit_id, CommandBuffer* buffer, VulkanFramebuffer* framebuffer,
	                                                   RenderColorInfo* color, RenderDepthInfo* depth,
	                                                   const DepthStencilCopyRequest& request, bool guest_geometry, bool static_rect_list,
	                                                   const ShaderVertexInputInfo* guest_vertex_input, uint32_t index_count,
	                                                   VulkanBuffer* index_buffer, VkIndexType index_type, int32_t vertex_offset,
	                                                   uint32_t vertex_records, uint32_t instance_count, uint32_t first_instance,
	                                                   const GuestDeviceAddressTable* device_address_table)
{
	EXIT_IF(buffer == nullptr || framebuffer == nullptr || color == nullptr || depth == nullptr);
	EXIT_IF(guest_geometry && guest_vertex_input == nullptr);
	EXIT_IF(index_buffer != nullptr && !guest_geometry);

	auto* vk_buffer = buffer->RecordState();
	auto* depth_stencil_copy_renderer = g_render_ctx->GetDepthStencilCopyRenderer();
	const auto draw = depth_stencil_copy_renderer->PrepareDraw(g_render_ctx->GetGraphicCtx(), request);
	buffer->ForgetDrawPipeline();
	depth_stencil_copy_renderer->BindPreparedDraw(vk_buffer, draw);
	if (guest_geometry)
	{
		BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline_layout, guest_vertex_input->bind,
		                VK_SHADER_STAGE_VERTEX_BIT, DescriptorCache::Stage::Vertex, 0, nullptr, 0, nullptr, nullptr,
		                device_address_table);
		// The copy does not track whether its indexes were snapshotted.
		BindVertexBuffers(submit_id, buffer, vk_buffer, *guest_vertex_input, 0, vertex_records, false, first_instance,
		                  instance_count);
		buffer->FlushDeferredState();
		if (index_buffer != nullptr)
		{
			vkCmdBindIndexBuffer(vk_buffer, index_buffer->buffer, 0, index_type);
		}
	}
	// Guest descriptor preparation can materialize sampled resources with
	// transfer/compute commands. Finish it before entering render-pass scope.
	TraceRenderTargetLifetimeDepthClearPass(submit_id, *depth, *framebuffer);
	buffer->BeginRenderPass(framebuffer, color, depth, &request.sample_locations);
	// The draws below record into the held handle directly.
	buffer->FlushDeferredState();
	if (guest_geometry)
	{
		if (index_buffer != nullptr)
		{
			vkCmdDrawIndexed(vk_buffer, index_count, instance_count, 0, vertex_offset, first_instance);
		} else
		{
			const uint32_t first_vertex = static_cast<uint32_t>(vertex_offset);
			vkCmdDraw(vk_buffer, index_count, instance_count, first_vertex, first_instance);
		}
	} else
	{
		const uint32_t vertex_count = static_rect_list ? 4u : 3u;
		vkCmdDraw(vk_buffer, vertex_count, 1, 0, 0);
	}
	DebugStatsRecordDraw();
	buffer->CloseRenderPass();
}

void GraphicsRenderDepthStencilCopyWriteDepthStencil(
	uint64_t submit_id, CommandBuffer* buffer, const HW::Context& context, RenderDepthInfo* source_info,
	const VulkanSampleLocationState& sample_locations, bool apply_clear,
	bool effective_depth_write, bool guest_geometry, bool static_rect_list, const DepthStencilCopyVertexStage* vertex_stage,
	const ShaderVertexInputInfo* guest_vertex_input, uint32_t index_count, VulkanBuffer* index_buffer, VkIndexType index_type,
	int32_t vertex_offset, uint32_t vertex_records, uint32_t instance_count, uint32_t first_instance,
	const GuestDeviceAddressTable* device_address_table)
{
	EXIT_IF(buffer == nullptr || source_info == nullptr);
	EXIT_IF(guest_geometry && guest_vertex_input == nullptr);

	auto* source = source_info->vulkan_buffer;
	if (source == nullptr || source->samples != sample_locations.sample_count) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source == nullptr || source->samples != sample_locations.sample_count condition ignored (continuing)\n"); }

	RenderDepthInfo draw_depth = *source_info;
	if (apply_clear)
	{
		GraphicsRenderDepthStencilCopyClearSource(submit_id, buffer, &draw_depth, sample_locations);
	}
	draw_depth.depth_clear_enable   = false;
	draw_depth.stencil_clear_enable = false;

	RenderColorInfo no_color;
	auto* framebuffer = g_render_ctx->GetFramebufferCache()->CreateFramebuffer(&no_color, &draw_depth);
	if (framebuffer == nullptr || framebuffer->render_pass == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer == nullptr || framebuffer->render_pass == nullptr condition ignored (continuing)\n"); }

	DepthStencilCopyRequest request {};
	request.mode                    = DepthStencilCopyMode::DepthStencilOnly;
	request.render_pass             = framebuffer->render_pass;
	request.render_pass_id          = framebuffer->render_pass_id;
	request.extent                  = source->extent;
	request.sample_locations        = sample_locations;
	request.depth_test.enabled      = draw_depth.depth_test_enable;
	request.depth_test.write_enable = effective_depth_write;
	request.depth_test.compare_op   = draw_depth.depth_compare_op;
	GraphicsRenderDepthStencilCopySetStencilTest(&request.stencil_test, draw_depth, true);
	request.vertex_stage = vertex_stage;
	const auto source_guest = source->GetGuestExtent();
	GraphicsRenderDepthStencilCopySetDrawArea(context, guest_geometry, source_guest, source->extent, &request);
	GraphicsRenderDepthStencilCopyIssueDraw(submit_id, buffer, framebuffer, &no_color, &draw_depth, request, guest_geometry, static_rect_list,
	                                        guest_vertex_input, index_count, index_buffer, index_type, vertex_offset, vertex_records,
	                                        instance_count, first_instance, device_address_table);

	InvalidateMemoryObject(draw_depth);
}

void GraphicsRenderDepthStencilCopy(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg,
                                           HW::Shader* sh_ctx, uint32_t index_count, uint32_t index_type_and_size,
	                                       const void* index_addr, uint32_t instance_count, int32_t vertex_offset_add,
	                                       uint32_t first_instance, SubmissionId* pending_submission)
{
	EXIT_IF(buffer == nullptr || ctx == nullptr || ucfg == nullptr || sh_ctx == nullptr);
	EXIT_IF(pending_submission == nullptr);

	const auto& render_control = ctx->GetRenderControl();
	RenderDepthInfo depth_info;
	DescribeRenderDepthInfo(*ctx, &depth_info);
	if (depth_info.format == VK_FORMAT_UNDEFINED)
	{
		return;
	}
	const bool effective_depth_write = depth_info.depth_write_enable && !depth_info.suppress_depth_write;
	const uint8_t color_write_mask =
	    State::ResolveColorWriteMask(ctx->GetRenderTargetMask(), ctx->GetShaderRegisters().m_cbShaderMask, 0);
	const bool color_expansion_enabled = (color_write_mask != 0);

	// Rect-list copies synthesize full-target geometry. Guest draws retain the
	// vertex stage so the expansion covers exactly the guest pixels.
	if (!render_control.depth_copy || !render_control.stencil_copy) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !render_control.depth_copy || !render_control.stencil_copy condition ignored (continuing)\n"); }
	VulkanSampleLocationState sample_locations {};
	aa_check_for_attachment_samples(*ctx, depth_info.samples, &sample_locations);
	const bool stencil_test_required = depth_info.stencil_test_enable;
	const bool depth_stencil_write = effective_depth_write || GraphicsRenderDepthStencilCopyStencilTestWrites(depth_info);
	const bool indexed_draw        = (index_addr != nullptr);
	PrimitiveDrawPlan copy_primitive_plan {};
	const bool supported_copy_primitive =
	    GraphicsResolvePrimitiveDrawPlan(ucfg->GetPrimType(), index_count, 0, indexed_draw, &copy_primitive_plan);
	if (supported_copy_primitive)
	{
		MaybeDumpPrimitiveDrawPlan("depth-stencil-copy", ucfg->GetPrimType(), index_count, 0, indexed_draw, copy_primitive_plan);
	}
	const bool static_rect_list = supported_copy_primitive && copy_primitive_plan.requires_rect && copy_primitive_plan.draw_count == 4;
	const bool guest_triangle_strip = (!indexed_draw && ucfg->GetPrimType() == 6 && index_count == 3);
	const bool guest_triangle_list  = (indexed_draw && ucfg->GetPrimType() == 4 && index_count >= 3 && (index_count % 3) == 0);
	const bool guest_geometry       = guest_triangle_strip || guest_triangle_list;
	if (!color_expansion_enabled && !depth_stencil_write)
	{
		// DB validation disables the color expansion when its effective component
		// mask is empty. A clear is the only remaining observable effect.
		MaterializeRenderDepthInfo(submit_id, buffer, &depth_info, 0, 0, &sample_locations);

		RenderDepthInfo source_setup = depth_info;
		if (GraphicsRenderDepthStencilCopyClearSource(submit_id, buffer, &source_setup, sample_locations))
		{
			InvalidateMemoryObject(source_setup);
		}
		return;
	}
	if (!static_rect_list && !guest_geometry)
	{
		KYTY_LOG_DEBUG( "KYTY_GRAPHICS: unsupported depth-stencil-copy primitive=%u count=%u\n", ucfg->GetPrimType(),
		             index_count);
		if (!static_rect_list && !guest_geometry) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !static_rect_list && !guest_geometry condition ignored (continuing)\n"); }
	}
	ShaderVertexInputInfo        guest_vertex_input {};
	ShaderId                     guest_vertex_id {};
	ShaderTranslationCacheResult guest_vertex_translation {};
	DepthStencilCopyVertexStage  guest_vertex_stage {};
	const DepthStencilCopyVertexStage* request_vertex_stage = nullptr;
	VulkanBuffer*                indices               = nullptr;
	VkIndexType                  index_type            = VK_INDEX_TYPE_UINT16;
	int32_t                      vertex_offset         = 0;
	uint32_t                     vertex_records        = 0;
	GuestDeviceAddressTable      device_address_table {};
	if (indexed_draw)
	{
		switch (index_type_and_size)
		{
			case 0:
				index_type = VK_INDEX_TYPE_UINT16;
				break;
			case 1:
				index_type = VK_INDEX_TYPE_UINT32;
				break;
			default:
				if (index_type_and_size != 0 && index_type_and_size != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: index_type_and_size != 0 && index_type_and_size != 1 condition ignored (continuing)\n"); }
		}
	}
	if (guest_geometry)
	{
		if (vertex_shader_is_disabled(sh_ctx))
		{
			return;
		}

		const auto& vertex_shader_info = sh_ctx->GetVs();
		const auto& shader_registers   = ctx->GetShaderRegisters();
		ShaderGetInputInfoVS(&vertex_shader_info, &shader_registers, &guest_vertex_input, &ctx->GetShaderStagesRaw());
		MaybeReportNativeWaveInput(*ctx, *ucfg, *sh_ctx, guest_vertex_input,
		                          {index_count, indexed_draw, index_type_and_size, first_instance, instance_count,
		                           reinterpret_cast<uint64_t>(index_addr), vertex_offset_add, std::nullopt});
		if (!guest_vertex_input.input_resources_valid)
		{
			return;
		}
		if (!PrepareVertexStreamsForRead(buffer, guest_vertex_input, nullptr, pending_submission) ||
		    PrepareGuestDeviceAddressForRead(buffer, guest_vertex_input.bind, nullptr, &device_address_table,
		                                     pending_submission) != GuestDeviceAddressReadPreparation::Ready)
		{
			return;
		}
		ShaderRequireVertexProgram(&vertex_shader_info, &guest_vertex_input);
		guest_vertex_id = ShaderGetIdVS(&vertex_shader_info, &guest_vertex_input);

		auto* translation_cache = g_render_ctx->GetShaderTranslationCache();
		EXIT_IF(translation_cache == nullptr);
		guest_vertex_translation = translation_cache->GetOrCompile(
		    ShaderModuleKey::Create(guest_vertex_id, ShaderModuleStage::Vertex, Config::GetShaderOptimizationType(),
		                            Config::IsNextGen(), Config::SpirvDebugPrintfEnabled()),
		    [&]
		    {
			    auto vertex_code = ShaderParseVS(&vertex_shader_info, &shader_registers, &guest_vertex_input);
			    return ShaderRecompileVS(vertex_code, &guest_vertex_input);
		    });
		DebugStatsRecordShaderTranslationCache(guest_vertex_translation.hit, guest_vertex_translation.evicted);
		if (guest_vertex_translation.binary.IsEmpty()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: guest_vertex_translation.binary.IsEmpty() condition ignored (continuing)\n"); }

		if (ShaderBindRequiresDescriptorSet(guest_vertex_input.bind))
		{
			if (guest_vertex_input.bind.descriptor_set_slot != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: guest_vertex_input.bind.descriptor_set_slot != 0 condition ignored (continuing)\n"); }
			guest_vertex_stage.descriptor_set_layout =
			    g_render_ctx->GetDescriptorCache()->GetDescriptorSetLayout(DescriptorCache::Stage::Vertex, guest_vertex_input.bind);
			EXIT_IF(guest_vertex_stage.descriptor_set_layout == VK_NULL_HANDLE);
		}

		const auto& mode = ctx->GetModeControl();
		guest_vertex_stage.input            = &guest_vertex_input;
		guest_vertex_stage.bind             = &guest_vertex_input.bind;
		guest_vertex_stage.shader_id        = &guest_vertex_id;
		guest_vertex_stage.shader_words     = guest_vertex_translation.binary.GetDataConst();
		guest_vertex_stage.shader_word_count = guest_vertex_translation.binary.Size();
		guest_vertex_stage.topology         = guest_triangle_list ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
		                                                          : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		guest_vertex_stage.cull_front       = mode.cull_front;
		guest_vertex_stage.cull_back        = mode.cull_back;
		guest_vertex_stage.face             = mode.face;
		guest_vertex_stage.dx_clip_space    = ctx->GetClipControl().dx_clip_space;
		request_vertex_stage                 = &guest_vertex_stage;
		if (!ShaderResolveVertexOffset(ucfg->GetIndexOffset(), guest_vertex_input, &vertex_offset,
		                               vertex_offset_add))
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth/stencil copy vertex offset is outside int32 range; draw skipped\n");
			return;
		}
		const auto vertex_requirement = indexed_draw
		                                    ? ResolveIndexedVertexRecords(index_addr, index_count, index_type, vertex_offset)
		                                    : ResolveLinearVertexRecords(vertex_offset, index_count);
		if (!vertex_requirement.valid)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth/stencil copy vertex range is invalid; draw skipped\n");
			return;
		}
		vertex_records = vertex_requirement.records;
	}
	if (indexed_draw)
	{
		const uint64_t index_size = static_cast<uint64_t>(index_type == VK_INDEX_TYPE_UINT16 ? 2u : 4u) * index_count;
		const uint64_t index_addr_u64 = reinterpret_cast<uint64_t>(index_addr);
		indices = TryUploadTransientReadOnlyBuffer(buffer, index_addr_u64, index_size, true, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
		if (indices == nullptr)
		{
			indices = static_cast<VulkanBuffer*>(
			    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, index_addr_u64, index_size, IndexBufferGpuObject()));
		}
		if (indices == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: indices == nullptr condition ignored (continuing)\n"); }
	}

	if (!color_expansion_enabled)
	{
		MaterializeRenderDepthInfo(submit_id, buffer, &depth_info, 0, 0, &sample_locations);
		GraphicsRenderDepthStencilCopyWriteDepthStencil(
		    submit_id, buffer, *ctx, &depth_info, sample_locations, true, effective_depth_write, guest_geometry, static_rect_list,
		    request_vertex_stage,
		    (guest_geometry ? &guest_vertex_input : nullptr), index_count, indices, index_type, vertex_offset, vertex_records,
		    instance_count, first_instance, (guest_geometry ? &device_address_table : nullptr));
		return;
	}

	RenderColorInfo color_info;
	HW::Context     color_context = *ctx;
	color_context.SetRenderTargetMask(color_write_mask);
	DescribeRenderColorInfo(buffer, color_context, &color_info);
	ShaderPixelInputInfo copy_shader_usage {};
	const auto resolution = PrepareDisplayResolutionCohort(buffer, &color_info, depth_info, &copy_shader_usage);
	RequireSupportedRenderResolutionPlan(resolution);

	if (depth_info.format != VK_FORMAT_D32_SFLOAT_S8_UINT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth_info.format != VK_FORMAT_D32_SFLOAT_S8_UINT condition ignored (continuing)\n"); }
	if (color_info.targets_num != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: color_info.targets_num != 1 condition ignored (continuing)\n"); }
	if (depth_info.samples != color_info.attachment[0].samples || sample_locations.sample_count != depth_info.samples) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth_info.samples != color_info.attachment[0].samples || sample_locations.sample_count != depth_info.samples condition ignored (continuing)\n"); }

	MaterializeRenderDepthInfo(submit_id, buffer, &depth_info,
	                           resolution.classification == ResolutionClassification::Scaled ? resolution.host_extent.width : 0,
	                           resolution.classification == ResolutionClassification::Scaled ? resolution.host_extent.height : 0,
	                           &sample_locations);
	MaterializeRenderColorInfo(submit_id, buffer, &color_info);
	CommitMaterializedRenderResolutionPlan(resolution, color_info, depth_info);

	auto* source = depth_info.vulkan_buffer;
	auto* target = color_info.attachment[0].vulkan_buffer;
	if (source == nullptr || target == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source == nullptr || target == nullptr condition ignored (continuing)\n"); }
	if (source->format != VK_FORMAT_D32_SFLOAT_S8_UINT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source->format != VK_FORMAT_D32_SFLOAT_S8_UINT condition ignored (continuing)\n"); }
	const bool supported_target_format = target->format == VK_FORMAT_R8G8B8A8_UNORM || target->format == VK_FORMAT_B8G8R8A8_UNORM ||
	                                     target->format == VK_FORMAT_R8G8B8A8_SRGB || target->format == VK_FORMAT_B8G8R8A8_SRGB;
	if (!supported_target_format)
	{
		KYTY_LOG_DEBUG( "KYTY_GRAPHICS: unsupported depth-stencil-copy target format=%d render-format=%u width=%u height=%u\n",
		             static_cast<int>(target->format), static_cast<unsigned>(color_info.attachment[0].render_texture_format), target->extent.width,
		             target->extent.height);
		if (!supported_target_format) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !supported_target_format condition ignored (continuing)\n"); }
	}
	if (source->samples != target->samples || source->samples != sample_locations.sample_count) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source->samples != target->samples || source->samples != sample_locations.sample_count condition ignored (continuing)\n"); }
	if ((source->IsResolutionScaled() || target->IsResolutionScaled()) &&
	    (source->extent.width != target->extent.width || source->extent.height != target->extent.height))
	{
		EXIT("depth-stencil copy across render resolutions: source=%ux%u target=%ux%u\n", source->extent.width, source->extent.height,
		     target->extent.width, target->extent.height);
	}
	const auto source_guest = source->GetGuestExtent();
	const auto target_guest = target->GetGuestExtent();
	if (source_guest.width != target_guest.width || source_guest.height != target_guest.height) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source_guest.width != target_guest.width || source_guest.height != target_guest.height condition ignored (continuing)\n"); }
	if (source->memory.unique_id == target->memory.unique_id) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source->memory.unique_id == target->memory.unique_id condition ignored (continuing)\n"); }

	RenderDepthInfo source_setup = depth_info;
	// A deferred depth/stencil clear initializes the complete sampled source
	// plane independently of the geometry used for the color expansion.
	const bool source_modified = GraphicsRenderDepthStencilCopyClearSource(submit_id, buffer, &source_setup, sample_locations);

	GraphicsRenderDepthStencilBarrier(buffer, source);
	if (source->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source->layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL condition ignored (continuing)\n"); }

	RenderDepthInfo no_depth;
	RenderDepthInfo copy_depth = source_setup;
	copy_depth.stencil_test_enable = stencil_test_required;
	RenderDepthInfo* depth_attachment = &no_depth;
	const bool copy_stencil_runtime_affects_coverage = GraphicsRenderDepthStencilCopyStencilTestAffectsCoverage(copy_depth);
	if (!copy_stencil_runtime_affects_coverage)
	{
		copy_depth.stencil_test_enable = false;
	}
	const bool copy_requires_depth_stencil_attachment = copy_depth.depth_test_enable || copy_stencil_runtime_affects_coverage;
	if (copy_requires_depth_stencil_attachment)
	{
		// Vulkan can sample an attached depth plane only while that attachment is
		// read-only. A preceding clear has already materialized the source, so the
		// copy phase preserves the guest comparison without another depth write.
		if (source->extent.width != target->extent.width || source->extent.height != target->extent.height) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source->extent.width != target->extent.width || source->extent.height != target->extent.height condition ignored (continuing)\n"); }
		copy_depth.depth_clear_enable   = false;
		copy_depth.stencil_clear_enable = false;
		copy_depth.depth_write_enable   = false;
		copy_depth.suppress_depth_write = true;
		depth_attachment                = &copy_depth;
	}
	auto* framebuffer = g_render_ctx->GetFramebufferCache()->CreateFramebuffer(
	    &color_info, depth_attachment, (depth_attachment == &copy_depth ? DepthStencilAttachmentAccess::ReadOnly
	                                                                       : DepthStencilAttachmentAccess::Writable));
	if (framebuffer == nullptr || framebuffer->render_pass == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer == nullptr || framebuffer->render_pass == nullptr condition ignored (continuing)\n"); }

	DepthStencilCopyRequest request {};
	request.mode             = DepthStencilCopyMode::ExpandToColor;
	request.source           = source;
	request.render_pass      = framebuffer->render_pass;
	request.render_pass_id   = framebuffer->render_pass_id;
	request.extent           = target->extent;
	request.sample_locations = sample_locations;
	request.copy_sample      = render_control.copy_sample;
	request.copy_centroid    = render_control.copy_centroid;
	request.color_write_mask = color_write_mask;
	request.depth_test.enabled    = copy_depth.depth_test_enable;
	request.depth_test.write_enable = false;
	request.depth_test.compare_op = copy_depth.depth_compare_op;
	GraphicsRenderDepthStencilCopySetStencilTest(&request.stencil_test, copy_depth, false);
	request.vertex_stage = request_vertex_stage;
	GraphicsRenderDepthStencilCopySetDrawArea(*ctx, guest_geometry, target_guest, target->extent, &request);
	GraphicsRenderDepthStencilCopyIssueDraw(submit_id, buffer, framebuffer, &color_info, depth_attachment, request,
	                                        guest_geometry, static_rect_list, (guest_geometry ? &guest_vertex_input : nullptr), index_count, indices,
	                                        index_type, vertex_offset, vertex_records, instance_count, first_instance,
	                                        (guest_geometry ? &device_address_table : nullptr));

	MaybeDumpColorTargets(g_render_ctx->GetGraphicCtx(), color_info);
	InvalidateMemoryObject(color_info);
	if (depth_stencil_write)
	{
		// The expansion samples the source in a read-only layout. Commit matching
		// depth/stencil side effects only after that sampled pass has completed.
		GraphicsRenderDepthStencilCopyWriteDepthStencil(
		    submit_id, buffer, *ctx, &source_setup, sample_locations, false, effective_depth_write, guest_geometry,
		    static_rect_list,
		    request_vertex_stage,
		    (guest_geometry ? &guest_vertex_input : nullptr), index_count, indices, index_type, vertex_offset, vertex_records,
		    instance_count, first_instance, (guest_geometry ? &device_address_table : nullptr));
	} else if (source_modified)
	{
		InvalidateMemoryObject(source_setup);
	}
}

bool AutoDrawModifierSupported(uint64_t draw_modifier)
{
	constexpr uint64_t modifier_bits =
	    (1ull << 0u) | (1ull << 1u) | (1ull << 2u) | (1ull << 3u) | (1ull << 4u) | (1ull << 5u) | (1ull << 30u) | (1ull << 31u) |
	    (1ull << 32u);
	return (draw_modifier & ~modifier_bits) == 0;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
// A merged ES+GS (NGG) auto draw run as a geometry compute pass: one guest
// subgroup of up to four Wave64s per group of input primitives of one instance,
// one ES thread per corner, triangle output of one export per subgroup thread.
static bool ResolveGeometryDraw(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx, uint32_t index_count,
                                uint32_t instance_count, GeometryDrawPlan* plan)
{
	constexpr uint32_t kPointListPrimType     = 1u;
	constexpr uint32_t kTriangleListPrimType  = 4u;
	constexpr uint32_t kTriangleStripPrimType = 6u;
	constexpr uint32_t kTriangleOutPrimType   = 2u;
	constexpr uint32_t kLanes                 = ShaderGeometryComputeInfo::kLanes;

	const auto& raw    = ctx.GetShaderStagesRaw();
	const auto  stages = GraphicsDecodeGeStages(raw, GraphicsGeGeneration::Gfx103);
	const auto& vs     = sh_ctx.GetVs();
	const auto& regs   = ctx.GetShaderRegisters();
	if (!Config::IsNextGen() || !raw.known || stages.raw_unknown_bits != 0u || stages.kind != GraphicsGeStageKind::MergedEsGs ||
	    stages.gs_wave_lanes != kLanes || vs.es_regs.data_addr == 0u || vs.gs_back_addr == 0u)
	{
		return false;
	}
	const uint32_t prim_type    = ucfg.GetPrimType();
	const uint32_t max_vert_out = regs.m_vgtGsMaxVertOut;
	if ((prim_type != kPointListPrimType && prim_type != kTriangleListPrimType && prim_type != kTriangleStripPrimType) ||
	    regs.m_vgtGsOutPrimType != kTriangleOutPrimType || max_vert_out == 0u || vs.gs_regs.rsrc2.lds_size == 0u)
	{
		return false;
	}
	const bool strip = prim_type == kTriangleStripPrimType;
	plan->info.topology = prim_type == kPointListPrimType ? ShaderGeometryInputTopology::PointList
	                      : strip                         ? ShaderGeometryInputTopology::TriangleStrip
	                                                      : ShaderGeometryInputTopology::TriangleList;
	const uint32_t corners = plan->info.Corners();
	// The program sizes its LDS and counters for the subgroup the registers
	// declare; a pass group never exceeds it, and stays one wave when it fits.
	const uint32_t guest_primitives =
	    std::min({regs.GetGsPrimsPerSubgrp(), regs.GetEsVertsPerSubgrp() / corners, regs.m_geMaxOutputPerSubgroup / max_vert_out});
	const uint32_t one_wave   = std::min(kLanes / corners, kLanes / max_vert_out);
	const uint32_t primitives = one_wave != 0u ? std::min(one_wave, guest_primitives) : guest_primitives;
	const uint32_t threads    = primitives * std::max(corners, max_vert_out);
	plan->info.waves          = (threads + kLanes - 1u) / kLanes;
	if (primitives == 0u || plan->info.waves > ShaderGeometryComputeInfo::kMaxWaves)
	{
		return false;
	}
	plan->info.primitives_per_group = primitives;
	plan->info.parameter_count      = regs.GetExportCount();
	plan->info.lds_dwords           = vs.gs_regs.rsrc2.GetLdsSizeDwords();
	plan->info.part_lanes = ShaderSplitWavePartLanes(ShaderComputeWaveVulkanBuildCapabilities(g_render_ctx->GetGraphicCtx()->compute_wave_vulkan_state),
	                                                 (vs.gs_regs.rsrc1.vgprs + 1u) * 4u);
	plan->primitives                = prim_type == kPointListPrimType ? index_count
	                                  : strip                         ? (index_count >= 3u ? index_count - 2u : 0u)
	                                                                  : index_count / 3u;
	plan->groups_per_instance = (plan->primitives + plan->info.primitives_per_group - 1u) / plan->info.primitives_per_group;
	const uint64_t groups     = static_cast<uint64_t>(plan->groups_per_instance) * instance_count;
	// RecordGeometryPass takes the whole output in one GeometryOutput range.
	if (groups > kGeometryMaxGroups || groups * plan->info.GroupDwords() * 4u > CommandBuffer::kGeometryOutputMaxBytes)
	{
		return false;
	}
	plan->groups = static_cast<uint32_t>(groups);
	return true;
}

// The compute-pass input: the fused front with its output block and guest
// device addressing bound.
static ShaderVertexInputInfo MakeGeometryFrontInput(const ShaderVertexInputInfo& front)
{
	auto input = front;
	// Compute has no vertex input stage: the ES reads its streams through the
	// V#s it loads from the tables, over guest device addresses.
	input.fetch_external           = false;
	input.fetch_embedded           = false;
	input.fetch_inline             = false;
	input.resources_num            = 0;
	input.buffers_num              = 0;
	input.fetch_attrib_data_num    = 0;
	input.bind.device_address_used = true;
	input.bind.geometry_used       = true;
	ShaderCalcBindingIndices(&input.bind);
	return input;
}

// The host vertex stage that draws the pass output in place of the guest program.
static ShaderVertexInputInfo MakeGeometryPullInput(const ShaderVertexInputInfo& front, const GeometryDrawPlan& plan)
{
	ShaderVertexInputInfo input;
	input.program                  = front.program;
	input.export_count             = static_cast<int>(plan.info.parameter_count);
	input.geometry_pull            = true;
	input.geometry_pull_layer      = front.position1_usage == ShaderVertexPosition1Usage::RenderTargetLayer;
	input.geometry_pull_parameters = plan.info.parameter_count;
	input.geometry_pull_waves      = plan.info.waves;
	input.bind.geometry_used       = true;
	ShaderCalcBindingIndices(&input.bind);
	return input;
}

// Records the pass into a geometry segment when it writes no guest memory
// (see CommandBuffer::BeginGeometryPass), else the zeroed output, the pass and
// the barrier to its vertex-stage readers outside the render pass; sets the
// output address in `pull`.
static void RecordGeometryPass(uint64_t submit_id, CommandBuffer* buffer, const HW::Context& ctx, const HW::Shader& sh_ctx,
                               ShaderVertexInputInfo* front, const GeometryDrawPlan& plan, int32_t first_vertex,
                               uint32_t first_instance, const GuestDeviceAddressTable* device_address_table,
                               ShaderVertexInputInfo* pull, uint64_t index_address, const SubmissionId* mutation_conflict)
{
	const uint64_t bytes  = static_cast<uint64_t>(plan.groups) * plan.info.GroupDwords() * 4u;
	uint64_t       offset = 0;
	auto*          output = buffer->GeometryOutput(bytes, &offset);
	if (output == nullptr)
	{
		EXIT("geometry pass output of %" PRIu64 " bytes exceeds the geometry output limit\n", bytes);
	}
	VkBufferDeviceAddressInfo address_info {};
	address_info.sType     = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
	address_info.buffer    = output->buffer;
	const uint64_t address = vkGetBufferDeviceAddress(g_render_ctx->GetGraphicCtx()->device, &address_info) + offset;
	const uint32_t lo      = static_cast<uint32_t>(address);
	const uint32_t hi      = static_cast<uint32_t>(address >> 32u);
	// Row 1 carries the base vertex, the first instance and, for an indexed
	// draw, the guest address of its index buffer.
	const uint32_t block[8] = {lo,
	                           hi,
	                           plan.primitives,
	                           plan.groups_per_instance,
	                           static_cast<uint32_t>(first_vertex),
	                           first_instance,
	                           static_cast<uint32_t>(index_address),
	                           static_cast<uint32_t>(index_address >> 32u)};
	std::memcpy(front->bind.geometry_block, block, sizeof(block));
	std::memcpy(pull->bind.geometry_block, block, sizeof(block));

	const auto& vs       = sh_ctx.GetVs();
	auto*       pipeline = g_render_ctx->GetPipelineCache()->CreateGeometryPipeline(buffer, front, plan.info, &vs,
	                                                                                 &ctx.GetShaderRegisters());
	const bool  batched  = !pipeline->writes_guest_memory;
	if (batched)
	{
		buffer->BeginGeometryPass(output, offset, bytes);
	}
	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline_layout, front->bind, VK_SHADER_STAGE_COMPUTE_BIT,
	                DescriptorCache::Stage::Compute, 0, nullptr, vs.gs_regs.chksum, nullptr, nullptr, device_address_table);
	buffer->FlushDeferredState();
	auto* segment = batched ? buffer->EndGeometryPass() : nullptr;
	if (mutation_conflict->sequence != 0)
	{
		return;
	}
	if (segment != nullptr)
	{
		vkCmdBindPipeline(segment, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
		vkCmdDispatch(segment, plan.groups, 1u, 1u);
		return;
	}

	// Binding may have recorded host commands, which the descriptor sets follow.
	auto* vk_buffer = buffer->RecordOutsideRenderPass();
	// The output may be reused within this recording: earlier pulls finish first.
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 0,
	                     nullptr);
	VulkanCmdFillBuffer(vk_buffer, output->buffer, offset, bytes, 0u);
	VkMemoryBarrier barrier {};
	barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0,
	                     nullptr);
	vkCmdBindPipeline(vk_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
	vkCmdDispatch(vk_buffer, plan.groups, 1u, 1u);
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0,
	                     nullptr);
}

// The pass of a DRAW_INDEX_INDIRECT record the device reads: the shape of the state's smallest
// draw, the block in device memory, and as many groups as the host takes for one pass.
static bool ResolveGeometryIndirectDraw(const HW::Context& ctx, const HW::UserConfig& ucfg, const HW::Shader& sh_ctx, GeometryDrawPlan* plan)
{
	if (!ResolveGeometryDraw(ctx, ucfg, sh_ctx, 3u, 1u, plan))
	{
		return false;
	}
	const uint64_t group_bytes = static_cast<uint64_t>(plan->info.GroupDwords()) * 4u;
	plan->info.device_block    = true;
	plan->primitives           = 0;
	plan->groups_per_instance  = 0;
	plan->groups = static_cast<uint32_t>(std::min<uint64_t>(kGeometryMaxGroups, CommandBuffer::kGeometryOutputMaxBytes / group_bytes));
	return true;
}

static uint64_t GeometryBufferAddress(const VulkanBuffer& buffer)
{
	VkBufferDeviceAddressInfo address_info {};
	address_info.sType  = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
	address_info.buffer = buffer.buffer;
	return vkGetBufferDeviceAddress(g_render_ctx->GetGraphicCtx()->device, &address_info);
}

// Records the pass of a DRAW_INDEX_INDIRECT record the device reads: the record's conversion into
// the pass header, the zeroed groups, and the pass over the header's group count, outside the
// render pass and never batched, since the host knows neither the count nor the range written.
// Sets the output address in `pull` and returns the header, whose draw the pull takes; nullptr
// when the pass is unavailable or `mutation_conflict` is set.
static VulkanBuffer* RecordGeometryIndirectPass(uint64_t submit_id, CommandBuffer* buffer, const HW::Context& ctx,
                                                const HW::Shader& sh_ctx, ShaderVertexInputInfo* front, const GeometryDrawPlan& plan,
                                                const GpuMemoryGdsSource& source, const IndexedIndirectSource& indirect,
                                                uint32_t index_window, int32_t vertex_offset, uint64_t index_base,
                                                const GuestDeviceAddressTable* device_address_table, ShaderVertexInputInfo* pull,
                                                const SubmissionId* mutation_conflict)
{
	const uint64_t bytes  = static_cast<uint64_t>(plan.groups) * plan.info.GroupDwords() * 4u;
	uint64_t       offset = 0;
	auto*          output = buffer->GeometryOutput(bytes, &offset);
	// ResolveGeometryIndirectDraw keeps the groups within the limit.
	EXIT_IF(output == nullptr);
	const uint64_t output_address = GeometryBufferAddress(*output) + offset;

	GeometryIndirectShape shape;
	shape.index_window         = index_window;
	shape.vertex_offset        = vertex_offset;
	shape.latch_queue          = indirect.latch_queue;
	shape.previous_instances   = indirect.previous_instances;
	shape.index_base           = index_base;
	shape.index_shift          = plan.info.index_format == 1u ? 1u : 2u;
	shape.topology             = plan.info.topology == ShaderGeometryInputTopology::PointList       ? 0u
	                             : plan.info.topology == ShaderGeometryInputTopology::TriangleStrip ? 2u
	                                                                                                : 1u;
	shape.primitives_per_group = plan.info.primitives_per_group;
	shape.group_lanes          = plan.info.GroupLanes();
	shape.max_groups           = plan.groups;
	shape.output_address       = output_address;
	auto* header               = GraphicsRenderRecordGeometryIndirectArgs(buffer, source.buffer, source.offset, shape);
	if (header == nullptr || !GraphicsRenderRecordGeometryOutputClear(buffer, header, output, offset, plan.info.GroupDwords()))
	{
		return nullptr;
	}

	// The pass reads its block from the header; the pull reads only the output address.
	const uint64_t header_address = GeometryBufferAddress(*header);
	const uint32_t front_block[8] = {static_cast<uint32_t>(header_address), static_cast<uint32_t>(header_address >> 32u)};
	const uint32_t pull_block[8]  = {static_cast<uint32_t>(output_address), static_cast<uint32_t>(output_address >> 32u)};
	std::memcpy(front->bind.geometry_block, front_block, sizeof(front_block));
	std::memcpy(pull->bind.geometry_block, pull_block, sizeof(pull_block));

	const auto& vs       = sh_ctx.GetVs();
	auto*       pipeline = g_render_ctx->GetPipelineCache()->CreateGeometryPipeline(buffer, front, plan.info, &vs,
	                                                                                 &ctx.GetShaderRegisters());
	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline_layout, front->bind, VK_SHADER_STAGE_COMPUTE_BIT,
	                DescriptorCache::Stage::Compute, 0, nullptr, vs.gs_regs.chksum, nullptr, nullptr, device_address_table);
	if (mutation_conflict->sequence != 0)
	{
		return nullptr;
	}
	// Binding may have recorded host commands, which the descriptor sets follow.
	auto* vk_buffer = buffer->RecordOutsideRenderPass();
	vkCmdBindPipeline(vk_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
	vkCmdDispatchIndirect(vk_buffer, header->buffer, kGeometryIndirectDispatchOffset);
	VkMemoryBarrier barrier {};
	barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0,
	                     nullptr);
	return header;
}

// A draw that tests stencil and writes neither depth nor color (see stencil_only_write_resync).
static bool IsStencilOnlyDraw(const VulkanPipeline& pipeline)
{
	const auto& sp = *pipeline.static_params;
	if (!sp.stencil_test_enable || sp.depth_write_enable || !pipeline.dynamic_params->vk_dynamic_state_stencil_write_mask ||
	    pipeline.writes_guest_memory)
	{
		return false;
	}
	return std::all_of(sp.color_mask, sp.color_mask + std::min(sp.color_targets_num, 8u), [](uint32_t m) { return (m & 0xFu) == 0u; });
}

// Repeats a stencil-only draw with its stencil writes masked off. The repeat writes nothing, but it turns the
// driver's "depth or stencil writes enabled" state off and on again, so the driver emits its stall before the next
// depth-writing draw.
static void RecordStencilOnlyWriteResync(CommandBuffer* buffer, const VulkanPipeline& pipeline, uint32_t vertex_count,
                                         uint32_t instance_count, uint32_t first_vertex, uint32_t first_instance)
{
	const auto& stencil = *pipeline.dynamic_params;
	auto*       commands = buffer->DeferredState(buffer->RecordInsideRenderPass());
	commands->SetStencilWriteMask(VK_STENCIL_FACE_FRONT_AND_BACK, 0u);
	vkCmdDraw(buffer->RecordInsideRenderPass(), vertex_count, instance_count, first_vertex, first_instance);
	commands = buffer->DeferredState(buffer->RecordInsideRenderPass());
	commands->SetStencilWriteMask(VK_STENCIL_FACE_FRONT_BIT, stencil.stencil_front.writeMask);
	commands->SetStencilWriteMask(VK_STENCIL_FACE_BACK_BIT, stencil.stencil_back.writeMask);
}

void GraphicsRenderDrawIndexAuto(uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::UserConfig* ucfg, HW::Shader* sh_ctx,
	                             uint32_t index_count, uint64_t draw_modifier, uint32_t instance_count, int32_t vertex_offset_add,
	                             uint32_t first_instance, SubmissionId* pending_submission, PreparedDrawInputs* prepared)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(pending_submission == nullptr);
	*pending_submission = {};
	EXIT_IF(ctx == nullptr || ucfg == nullptr);
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(buffer == nullptr || buffer->IsInvalid());

	// Diagnostic A/B: KYTY_AB_SKIP_ALL_DRAWS=1 skips graphics draws (DEVICE_LOST triage).
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_ALL_DRAWS"); ab != nullptr && ab[0] != '\0')
	{
		return;
	}
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_AUTO_DRAWS"); ab != nullptr && ab[0] != '\0')
	{
		return;
	}

	const auto render_lock_start = DrawStageClock::now();
	Core::LockGuard lock(g_render_ctx->GetMutex());
	const auto state_setup_start = DrawStageClock::now();
	DebugStatsRecordDrawRenderLockWait(DrawStageSpanNs(render_lock_start, state_setup_start));
	GeometryDrawPlan geometry_plan;
	const bool       geometry_pass = ResolveGeometryDraw(*ctx, *ucfg, *sh_ctx, index_count, instance_count, &geometry_plan);
	if (SkipGuestDrawForUnsupportedVertexState(*ctx, *ucfg, *sh_ctx, geometry_pass))
	{
		return;
	}
	// Too few vertices for one input primitive: the draw produces nothing.
	if (geometry_pass && geometry_plan.groups == 0u)
	{
		return;
	}
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_TINY_DEPTH"); ab != nullptr && ab[0] != '\0')
	{
		RenderDepthInfo probe {};
		DescribeRenderDepthInfo(*ctx, &probe);
		if (probe.format != VK_FORMAT_UNDEFINED && probe.width <= 1u && probe.height <= 1u)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_TINY_DEPTH skip depth=%ux%u fmt=%u\n", probe.width, probe.height,
			             static_cast<uint32_t>(probe.format));
			return;
		}
	}
	if (static const char* ab = std::getenv("KYTY_AB_SKIP_EMBEDDED_VS"); ab != nullptr && ab[0] != '\0')
	{
		const auto& vs = sh_ctx->GetVs();
		if (vs.vs_embedded || vs.vs_regs.data_addr == 0)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_EMBEDDED_VS skip vs_embedded=%d vs_addr=0x%012" PRIx64 "\n", vs.vs_embedded ? 1 : 0,
			             vs.vs_regs.data_addr);
			return;
		}
	}
	if (static const char* ab_ps = std::getenv("KYTY_AB_SKIP_PS_ADDR"); ab_ps != nullptr && ab_ps[0] != '\0')
	{
		char*      end     = nullptr;
		const auto skip_ps = std::strtoull(ab_ps, &end, 0);
		if (end != ab_ps && skip_ps == sh_ctx->GetPs().ps_regs.data_addr)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_PS_ADDR skip ps=0x%012" PRIx64 "\n", sh_ctx->GetPs().ps_regs.data_addr);
			return;
		}
	}
	if (GraphicsRenderColorDecompress(buffer, *ctx))
	{
		return;
	}
	if (GraphicsRenderColorEliminateFastClear(submit_id, buffer, *ctx))
	{
		MaybeDumpAutoDrawSkip("fast-clear-eliminate", index_count, draw_modifier);
		return;
	}
	if (GraphicsRenderColorResolve(submit_id, buffer, *ctx))
	{
		MaybeDumpAutoDrawSkip("color-resolve", index_count, draw_modifier);
		return;
	}
	const bool       depth_stencil_copy = ctx->GetRenderControl().depth_copy || ctx->GetRenderControl().stencil_copy;

	if (depth_stencil_copy)
	{
		uc_print("GraphicsRenderDrawIndexAuto():UserConfig:", *ucfg);
		uc_check(*ucfg);

		hw_print(*ctx);
		hw_check(*ctx, true);

		KYTY_LOG_DEBUG("GraphicsRenderDrawIndex():Parameters:\n");
		KYTY_LOG_DEBUG("\t index_count         = 0x%08" PRIx32 "\n", index_count);
		KYTY_LOG_DEBUG("\t draw_modifier       = 0x%016" PRIx64 "\n", draw_modifier);

		if (!AutoDrawModifierSupported(draw_modifier)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !AutoDrawModifierSupported(draw_modifier) condition ignored (continuing)\n"); }
		if (ctx->GetShaderStages() != 0 && ctx->GetShaderStages() != 0x02002000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ctx->GetShaderStages() != 0 && ctx->GetShaderStages() != 0x02002000 condition ignored (continuing)\n"); }

		GraphicsRenderDepthStencilCopy(submit_id, buffer, ctx, ucfg, sh_ctx, index_count, UINT32_MAX, nullptr, instance_count,
		                               vertex_offset_add, first_instance, pending_submission);
		return;
	}

	if (const char* reason = shader_disable_reason(sh_ctx); reason != nullptr)
	{
		MaybeDumpAutoDrawSkip(reason, index_count, draw_modifier);
		return;
	}

	sh_print("GraphicsRenderDrawIndexAuto():Shader:", *sh_ctx);
	sh_check(*sh_ctx);

	uc_print("GraphicsRenderDrawIndexAuto():UserConfig:", *ucfg);
	uc_check(*ucfg);

	hw_print(*ctx);
	hw_check(*ctx);

	KYTY_LOG_DEBUG("GraphicsRenderDrawIndex():Parameters:\n");
	KYTY_LOG_DEBUG("\t index_count         = 0x%08" PRIx32 "\n", index_count);
	KYTY_LOG_DEBUG("\t draw_modifier       = 0x%016" PRIx64 "\n", draw_modifier);

	if (!AutoDrawModifierSupported(draw_modifier)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !AutoDrawModifierSupported(draw_modifier) condition ignored (continuing)\n"); }
	if (ctx->GetShaderStages() != 0 && ctx->GetShaderStages() != 0x02002000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ctx->GetShaderStages() != 0 && ctx->GetShaderStages() != 0x02002000 condition ignored (continuing)\n"); }

	RenderDepthInfo depth_info;
	RenderColorInfo color_info;
	DescribeRenderDepthInfo(*ctx, &depth_info);
	DescribeRenderColorInfo(buffer, *ctx, &color_info);
	const bool ps_required = State::PixelShaderStageRequired(ctx->GetRenderTargetMask(), ctx->GetShaderRegisters(), ctx->GetAlphaToMaskEnable());
	// Without color or depth, the draw has an effect only through a pixel
	// shader the DB executes for its memory writes (EXEC_ON_NOOP).
	const bool       no_attachment         = !RenderColorHasActiveTarget(color_info) && depth_info.format == VK_FORMAT_UNDEFINED;
	const VkExtent2D attachmentless_extent = no_attachment && ps_required ? AttachmentlessDrawExtent(*ctx) : VkExtent2D {};
	if (no_attachment && attachmentless_extent.width == 0)
	{
		return;
	}
	VulkanSampleLocationState sample_locations {};
	aa_check_for_attachment_samples(*ctx, resolve_render_attachment_sample_count(color_info, depth_info), &sample_locations);
	const auto& vertex_shader_info = sh_ctx->GetVs();
	const auto& pixel_shader_info  = sh_ctx->GetPs();
	const auto& shader_regs        = ctx->GetShaderRegisters();
	if (const auto* target = RenderColorFirstConfiguredAttachment(color_info); target != nullptr)
	{
		if (static const char* ab = std::getenv("KYTY_AB_SKIP_AUTO_RT_ADDR"); ab != nullptr && ab[0] != '\0')
		{
			char*      end       = nullptr;
			const auto skip_addr = std::strtoull(ab, &end, 0);
			if (end != ab && skip_addr == target->base_addr)
			{
				return;
			}
		}
		if (static const char* ab = std::getenv("KYTY_AB_ONLY_AUTO_RT_ADDR"); ab != nullptr && ab[0] != '\0')
		{
			char*      end       = nullptr;
			const auto only_addr = std::strtoull(ab, &end, 0);
			if (end != ab && only_addr != target->base_addr)
			{
				return;
			}
		}
	}

	// A probe selects the draw by its guest count, so it takes no inputs prepared ahead.
	if (DrawProbeSelectorSet())
	{
		prepared = nullptr;
	}
	// A geometry pass runs the guest program; the host vertex stage draws its output.
	// The inputs analysed here live on the heap: an input info zeroes several kilobytes and allocates, and
	// GCC zeroes the whole storage of a default std::optional.
	std::unique_ptr<ShaderVertexInputInfo> analysed_vs;
	std::unique_ptr<ShaderVertexInputInfo> geometry_front;
	if (prepared == nullptr)
	{
		analysed_vs = std::make_unique<ShaderVertexInputInfo>();
	}
	ShaderVertexInputInfo& vs_input_info = prepared != nullptr ? prepared->vs : *analysed_vs;
	if (prepared != nullptr)
	{
		// Prepared from equal registers, so the preparation made the same geometry decision.
		EXIT_IF(geometry_pass != (prepared->geometry_front != nullptr));
		geometry_front = std::move(prepared->geometry_front);
	} else
	{
		ShaderGetInputInfoVS(&vertex_shader_info, &shader_regs, &vs_input_info, &ctx->GetShaderStagesRaw());
	}
	// The pass input keeps the wave fields of the program's analysis.
	MaybeReportNativeWaveInput(*ctx, *ucfg, *sh_ctx, geometry_front != nullptr ? *geometry_front : vs_input_info,
	                          {index_count, false, std::nullopt, 0u, instance_count, std::nullopt, std::nullopt, draw_modifier});
	if (DrawProbeSelectorSet() && ShaderVertexClipProbeEligible(Config::IsNextGen(), vertex_shader_info.vs_embedded))
	{
		vs_input_info.clip_probe = ShaderResolveVertexClipProbeConfig(vertex_shader_info.gs_regs.chksum, false, index_count);
	}
	// Prepared inputs come only from a valid analysis.
	if (prepared == nullptr && !vs_input_info.input_resources_valid)
	{
		MaybeDumpAutoDrawSkip("invalid-vs-resources", index_count, draw_modifier);
		return;
	}
	if (geometry_pass && prepared == nullptr)
	{
		geometry_front = std::make_unique<ShaderVertexInputInfo>(MakeGeometryFrontInput(vs_input_info));
		vs_input_info  = MakeGeometryPullInput(vs_input_info, geometry_plan);
	}

	PrimitiveDrawPlan primitive_plan {};
	if (geometry_pass)
	{
		primitive_plan.topology   = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		primitive_plan.draw_count = geometry_plan.groups * geometry_plan.info.GroupLanes() * 3u;
	} else if (!GraphicsResolvePrimitiveDrawPlan(ucfg->GetPrimType(), index_count, vs_input_info.buffers_num, false, &primitive_plan))
	{
		static std::atomic_uint32_t unsupported_auto_draws {0};
		if (unsupported_auto_draws.fetch_add(1, std::memory_order_relaxed) < 16u)
		{
			KYTY_LOG_DEBUG( "WARNING: skipping unsupported auto-draw primitive: type=%u count=%u vertex_buffers=%d\n",
			             ucfg->GetPrimType(), index_count, vs_input_info.buffers_num);
		}
		MaybeDumpAutoDrawSkip("unsupported-primitive", index_count, draw_modifier);
		return;
	}
	MaybeDumpPrimitiveDrawPlan("auto", ucfg->GetPrimType(), index_count, vs_input_info.buffers_num, false, primitive_plan);

	std::unique_ptr<ShaderPixelInputInfo> analysed_ps;
	if (prepared == nullptr)
	{
		analysed_ps = std::make_unique<ShaderPixelInputInfo>();
	}
	ShaderPixelInputInfo& ps_input_info = prepared != nullptr ? prepared->ps : *analysed_ps;
	if (prepared == nullptr)
	{
		ShaderGetInputInfoPS(&pixel_shader_info, &shader_regs, &vs_input_info, ctx->GetRenderTargetMask(), &ps_input_info, !ps_required);
	}
	if (DrawProbeSelectorSet())
	{
		ps_input_info.fragment_tap = ShaderResolveFragmentTapConfig(pixel_shader_info.ps_regs.chksum, false, index_count);
	}
	if (DrawProbeSelectorSet() && ShaderPixelInput0ProbeEligible(Config::IsNextGen(), pixel_shader_info.ps_embedded))
	{
		ps_input_info.input0_probe = ShaderResolvePixelProbeConfig(pixel_shader_info.ps_regs.chksum, false, index_count,
		                                                          ps_input_info.stage_enabled);
	}
	ValidatePixelProbeSelection(pixel_shader_info, shader_regs, &vs_input_info, &ps_input_info);
	GuestDeviceAddressTable device_address_table {};
	if (!PrepareVertexStreamsForRead(buffer, vs_input_info, nullptr, pending_submission) ||
	    PrepareGuestDeviceAddressForRead(buffer, geometry_pass ? geometry_front->bind : vs_input_info.bind, &ps_input_info.bind,
	                                     &device_address_table, pending_submission) != GuestDeviceAddressReadPreparation::Ready)
	{
		return;
	}
	GpuMemoryMutationConflictScope mutation_conflict(pending_submission);
	const auto depth_only_resolution = PrepareDepthOnlyDisplayResolutionCohort(buffer, color_info, depth_info);
	RequireSupportedRenderResolutionPlan(depth_only_resolution);
	const auto resolution = PrepareDisplayResolutionCohort(buffer, &color_info, depth_info, &ps_input_info);
	RequireSupportedRenderResolutionPlan(resolution);
	const auto target_resolution = PrepareRenderTargetResolutionCohort(buffer, &color_info, depth_info, &ps_input_info);
	RequireSupportedRenderResolutionPlan(target_resolution);
	const auto materialization_start = DrawStageClock::now();
	DebugStatsRecordDrawStateSetup(DrawStageSpanNs(state_setup_start, materialization_start));
	const auto& materialization_resolution = SelectMaterializationResolution(color_info, depth_only_resolution, resolution,
	                                                                         target_resolution);
	MaterializeRenderDepthInfo(
	    submit_id, buffer, &depth_info,
	    materialization_resolution.classification == ResolutionClassification::Scaled ? materialization_resolution.host_extent.width : 0,
	    materialization_resolution.classification == ResolutionClassification::Scaled ? materialization_resolution.host_extent.height : 0,
	    &sample_locations);
	MaterializeRenderColorInfo(submit_id, buffer, &color_info);
	CommitMaterializedRenderResolutionPlan(materialization_resolution, color_info, depth_info);
	// Guest depth size 0 can materialize as 1x1 while color is full-screen; drop it
	// before framebuffer/pipeline creation so Xe does not hang on illegal FB extent.
	SanitizeRenderDepthAgainstColor(&color_info, &depth_info);
	CollapseRenderColorLayersWithoutLayerExport(&color_info, ctx->GetShaderRegisters().m_paClVsOutCntl);
	ps_input_info.dual_source_blend = ResolveDrawDualSourceBlend(ctx, sh_ctx->GetPs(), color_info, ps_input_info);
	const auto pipeline_setup_start = DrawStageClock::now();
	DebugStatsRecordDrawMaterialization(DrawStageSpanNs(materialization_start, pipeline_setup_start));
	const auto depth_access = ResolveDrawDepthStencilAccess(buffer, depth_info, vs_input_info.bind, ps_input_info.bind, *sh_ctx);
	auto* framebuffer = g_render_ctx->GetFramebufferCache()->CreateFramebuffer(&color_info, &depth_info, depth_access, attachmentless_extent);
	const VulkanImage* stencil_attached_depth =
	    depth_access == DepthStencilAttachmentAccess::DepthReadOnly ? depth_info.vulkan_buffer : nullptr;

	if (framebuffer == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer == nullptr condition ignored (continuing)\n"); }
	if (framebuffer->render_pass == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer->render_pass == nullptr condition ignored (continuing)\n"); }

	// GE_INDX_OFFSET is the first vertex of an auto-index draw, as it is the base
	// vertex of an indexed one; batches sharing one vertex buffer depend on it.
	// An indirect draw adds its start vertex the same way.
	int32_t resolved_first_vertex = 0;
	if (!ShaderResolveVertexOffset(ucfg->GetIndexOffset(), geometry_pass ? *geometry_front : vs_input_info, &resolved_first_vertex,
	                               vertex_offset_add))
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: auto-draw vertex offset is outside int32 range; draw skipped\n");
		return;
	}
	if (geometry_pass)
	{
		RecordGeometryPass(submit_id, buffer, *ctx, *sh_ctx, &*geometry_front, geometry_plan, resolved_first_vertex, first_instance,
		                   &device_address_table, &vs_input_info, 0u, pending_submission);
		if (pending_submission->sequence != 0)
		{
			return;
		}
		resolved_first_vertex = 0;
		instance_count        = 1;
		first_instance        = 0;
	}
	// After the pass, which may move the recording to a new command buffer.
	auto* vk_buffer = buffer->StateTarget();
	const uint32_t actual_vertex_count = primitive_plan.chunked ? index_count : primitive_plan.draw_count;
	const auto     vertex_requirement  = ResolveLinearVertexRecords(resolved_first_vertex, actual_vertex_count);
	if (!vertex_requirement.valid)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: auto-draw vertex range is invalid; draw skipped\n");
		return;
	}
	const uint32_t vertex_records = vertex_requirement.records;

	bool clear_only = false;
	if (static const char* ab = std::getenv("KYTY_AB_CLEAR_ONLY_AUTO_RT_ADDR"); ab != nullptr && ab[0] != '\0')
	{
		char*      end        = nullptr;
		const auto clear_addr = std::strtoull(ab, &end, 0);
		const auto* target    = RenderColorFirstConfiguredAttachment(color_info);
		clear_only            = end != ab && target != nullptr && clear_addr == target->base_addr;
	}
	if ((vs_input_info.clip_probe.enabled || ps_input_info.input0_probe.enabled) && clear_only)
	{
		// Preserve the existing clear-only render-pass path, but never let its
		// no-draw branch consume the process-wide selected probe reservation.
		vs_input_info.clip_probe                = {};
		vs_input_info.clip_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
		ps_input_info.input0_probe                = {};
		ps_input_info.input0_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
	}

	MaybeDumpAutoDrawReady(color_info, depth_info, *ctx, *sh_ctx, vs_input_info, ps_input_info, index_count, ucfg->GetPrimType());
	MaybeDumpUiDraw(color_info, vs_input_info, ps_input_info, *ctx, *ucfg, index_count, 0xffffffffu, false,
	                static_cast<uint32_t>(draw_modifier));

	auto* vertex_clip_probe = ReserveVertexClipProbe(buffer, &vs_input_info, &ps_input_info, vertex_shader_info.gs_regs.chksum,
	                                                pixel_shader_info.ps_regs.chksum, false, index_count, depth_info, color_info,
	                                                *framebuffer);
	if (vertex_clip_probe != nullptr && ps_input_info.input0_probe.kind == ShaderPixelProbeKind::FinalMrtResult)
	{
		TraceRenderTargetLifetimeProbeDepthAttempt(
		    submit_id, pixel_shader_info.ps_regs.chksum, vertex_shader_info.gs_regs.chksum, false, index_count,
		    ps_input_info.input0_probe.match_ordinal, ps_input_info.input0_probe.mrt_target,
		    ps_input_info.input0_probe.export_ordinal, depth_info, *framebuffer, *ctx, sample_locations);
	}
	const bool prepared_ids = prepared != nullptr && ps_input_info.host_to_guest_scale == prepared->ids_host_to_guest_scale &&
	                          ps_input_info.dual_source_blend == prepared->ids_dual_source_blend;
	auto*      pipeline     = g_render_ctx->GetPipelineCache()->CreatePipeline(
	    buffer, framebuffer, &color_info, &depth_info, &vs_input_info, ctx, sh_ctx, &ps_input_info, primitive_plan.topology, primitive_plan.expand_rects,
	    sample_locations, prepared_ids && !geometry_pass ? &prepared->vs_id : nullptr, prepared_ids ? &prepared->ps_id : nullptr,
	    &device_address_table);
	DebugStatsRecordDrawPipelineSetup(DrawStageElapsedNs(pipeline_setup_start));
	// Later geometry passes may read what this draw writes.
	if (pipeline->writes_guest_memory)
	{
		buffer->BreakGeometrySegment();
	}

	const uint32_t first_vertex = static_cast<uint32_t>(resolved_first_vertex);
	if (pipeline->transport != nullptr && !clear_only)
	{
		// A transport-selected pixel program carries its work in the capture,
		// shade and resolve passes; recording a plain draw with that pipeline
		// would bind a pipeline this draw does not execute.
		FragmentTransportGeometry geometry {};
		geometry.first_vertex        = first_vertex;
		geometry.indices_snapshotted = true;
		framebuffer = FragmentTransportLoadingFramebuffer(buffer, framebuffer, &color_info, &depth_info, depth_access, attachmentless_extent,
		                                                  sample_locations);
		GraphicsRenderFragmentTransportDraw(submit_id, buffer, sh_ctx, framebuffer, &color_info, &depth_info, sample_locations, vs_input_info,
		                                    ps_input_info, vertex_requirement.first, vertex_records, device_address_table,
		                                    stencil_attached_depth, pipeline, primitive_plan, instance_count, first_instance, geometry);
		return;
	}

	// EXIT_NOT_IMPLEMENTED(vs_input_info.buffers_num > 1);

	const auto resource_binding_start = DrawStageClock::now();
	buffer->SeparateDepthKillDraw(ps_input_info.ps_pixel_kill_enable && depth_info.depth_write_enable && !depth_info.suppress_depth_write);
	buffer->BindDrawPipeline(vk_buffer, pipeline->pipeline);

	SetDynamicParams(buffer, vk_buffer, pipeline);

	const auto     vertex_buffer_binding_start = DrawStageClock::now();
	BindVertexBuffers(submit_id, buffer, vk_buffer, vs_input_info, vertex_requirement.first, vertex_records, true, first_instance,
	                  instance_count);
	DebugStatsRecordDrawVertexBufferBinding(DrawStageElapsedNs(vertex_buffer_binding_start));

	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline_layout, vs_input_info.bind,
	                VK_SHADER_STAGE_VERTEX_BIT, DescriptorCache::Stage::Vertex, 0, nullptr, sh_ctx->GetVs().gs_regs.chksum,
	                stencil_attached_depth, nullptr, &device_address_table, ScaledImageReadAccess::Refused, &color_info);

	uint32_t declared_vertex_records = 0;
	for (int buffer_index = 0; buffer_index < vs_input_info.buffers_num; ++buffer_index)
	{
		const auto& stream = vs_input_info.buffers[buffer_index];
		declared_vertex_records = stream.instance ? declared_vertex_records : std::max(declared_vertex_records, stream.num_records);
	}
	const auto guest_vp_xy = State::ResolveViewportXy(ctx->GetScreenViewport().viewports[0].xscale,
	                                                  ctx->GetScreenViewport().viewports[0].xoffset,
	                                                  ctx->GetScreenViewport().viewports[0].yscale,
	                                                  ctx->GetScreenViewport().viewports[0].yoffset);
	const auto guest_vp_z = State::ResolveViewportDepth(
	    ctx->GetScreenViewport().viewports[0].zscale, ctx->GetScreenViewport().viewports[0].zoffset,
	    ctx->GetClipControl().dx_clip_space, g_render_ctx->GetGraphicCtx()->depth_range_unrestricted_supported,
	    ctx->GetScreenViewport().viewports[0].zmin, ctx->GetScreenViewport().viewports[0].zmax);
	const DrawMaterialTraceContext material_trace {.ps_checksum = sh_ctx->GetPs().ps_regs.chksum,
	                                               .ps_addr = sh_ctx->GetPs().ps_regs.data_addr,
	                                               .ps_in_control = ctx->GetShaderRegisters().ps_in_control,
	                                               .ps_required_subgroup = ps_input_info.required_subgroup_size,
	                                               .vs_checksum = sh_ctx->GetVs().gs_regs.chksum,
	                                               .vs_addr = sh_ctx->GetVs().vs_regs.data_addr != 0
	                                                              ? sh_ctx->GetVs().vs_regs.data_addr
	                                                              : sh_ctx->GetVs().es_regs.data_addr,
	                                               .vs_export_count = vs_input_info.export_count,
	                                               .vertex_float_mode = vs_input_info.gs_prolog
	                                                                        ? sh_ctx->GetVs().gs_regs.rsrc1.float_mode
	                                                                        : sh_ctx->GetVs().vs_regs.rsrc1.float_mode,
	                                               .vertex_dx10_clamp = vs_input_info.gs_prolog
	                                                                         ? sh_ctx->GetVs().gs_regs.rsrc1.dx10_clamp
	                                                                         : sh_ctx->GetVs().vs_regs.rsrc1.dx10_clamp,
	                                               .vertex_ieee_mode = vs_input_info.gs_prolog
	                                                                      ? sh_ctx->GetVs().gs_regs.rsrc1.ieee_mode
	                                                                      : sh_ctx->GetVs().vs_regs.rsrc1.ieee_mode,
	                                               .indexed = false,
	                                               .primitive_type = ucfg->GetPrimType(),
	                                               .guest_count = index_count,
	                                               .index_type = 0,
	                                               .index_addr = 0,
	                                               .index_size = 0,
	                                               .vertex_offset = resolved_first_vertex,
	                                               .instance_count = instance_count,
	                                               .first_instance = first_instance,
	                                               .required_vertex_records = vertex_records,
	                                               .vertex_input = &vs_input_info,
	                                               .color = &color_info,
	                                               .depth = &depth_info,
	                                               .hardware = ctx,
	                                               .framebuffer = framebuffer,
	                                               .declared_vertex_records = declared_vertex_records,
	                                               .target_mask = ctx->GetRenderTargetMask(),
	                                               .blend_enable = ctx->GetBlendControl(0).enable ? 1u : 0u,
	                                               .blend_src = ctx->GetBlendControl(0).color_srcblend,
	                                               .blend_op = ctx->GetBlendControl(0).color_comb_fcn,
	                                               .blend_dst = ctx->GetBlendControl(0).color_destblend,
	                                               .blend_bypass = ctx->GetRenderTarget(0).info.blend_bypass ? 1u : 0u,
	                                               .color_mask = State::ResolveColorWriteAgainstDepth(
	                                                   State::ResolveColorWriteMask(ctx->GetRenderTargetMask(),
	                                                                                ctx->GetShaderRegisters().m_cbShaderMask, 0),
	                                                   ctx->GetDepthControl().color_writes_on_depth_pass_disable,
	                                                   ctx->GetDepthControl().color_writes_on_depth_fail_enable),
	                                               .color_on_depth_fail =
	                                                   ctx->GetDepthControl().color_writes_on_depth_fail_enable ? 1u : 0u,
	                                               .color_off_depth_pass =
	                                                   ctx->GetDepthControl().color_writes_on_depth_pass_disable ? 1u : 0u,
	                                               .cull_front = ctx->GetModeControl().cull_front ? 1u : 0u,
	                                               .cull_back = ctx->GetModeControl().cull_back ? 1u : 0u,
	                                               .face = ctx->GetModeControl().face ? 1u : 0u,
	                                               .vp_x = guest_vp_xy.x,
	                                               .vp_y = guest_vp_xy.y,
	                                               .vp_width = guest_vp_xy.width,
	                                               .vp_height = guest_vp_xy.height,
	                                               .vp_zmin = guest_vp_z.min_depth,
	                                               .vp_zmax = guest_vp_z.max_depth,
	                                               .dx_clip = ctx->GetClipControl().dx_clip_space ? 1u : 0u,
	                                               .ps_input_num = ps_input_info.input_num,
	                                               .interpolators = {ps_input_info.interpolator_settings[0],
	                                                                 ps_input_info.interpolator_settings[1],
	                                                                 ps_input_info.interpolator_settings[2],
	                                                                 ps_input_info.interpolator_settings[3],
	                                                                 ps_input_info.interpolator_settings[4],
	                                                                 ps_input_info.interpolator_settings[5],
	                                                                 ps_input_info.interpolator_settings[6],
	                                                                 ps_input_info.interpolator_settings[7]}};
	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline_layout, ps_input_info.bind,
	                VK_SHADER_STAGE_FRAGMENT_BIT, DescriptorCache::Stage::Pixel, 0, &material_trace, sh_ctx->GetPs().ps_regs.chksum,
	                stencil_attached_depth, nullptr, &device_address_table, ResolvePixelScaledImageReadAccess(ps_input_info),
	                &color_info);
	if (mutation_conflict.Close())
	{
		return;
	}
	TraceRenderTargetLifetimeDraw(submit_id, material_trace);
	DebugStatsRecordDrawResourceBinding(DrawStageElapsedNs(resource_binding_start));

	const auto command_emission_start = DrawStageClock::now();
	if (vertex_clip_probe != nullptr)
	{
		vertex_clip_probe->Arm(buffer, pipeline->pipeline_layout);
		vertex_clip_probe->CaptureAttachmentBeforePass(buffer);
	}
	buffer->BeginRenderPass(framebuffer, &color_info, &depth_info, &sample_locations);
	auto* pass_buffer = buffer->RecordInsideRenderPass();
	if (vertex_clip_probe != nullptr)
	{
		vertex_clip_probe->BeginDepthPassQuery(buffer);
	}

	uint32_t host_draws = 0;
	if (!clear_only && primitive_plan.chunked)
	{
		for (uint32_t i = 0; i < index_count; i += primitive_plan.chunk_count)
		{
			vkCmdDraw(pass_buffer, primitive_plan.chunk_count, instance_count, first_vertex + i, first_instance);
			DebugStatsRecordDraw();
			host_draws++;
		}
	} else if (!clear_only)
	{
		vkCmdDraw(pass_buffer, primitive_plan.draw_count, instance_count, first_vertex, first_instance);
		DebugStatsRecordDraw();
		host_draws++;
		// The repeat would count samples twice in an active depth-pass query.
		if (g_render_ctx->GetGraphicCtx()->stencil_only_write_resync && vertex_clip_probe == nullptr && IsStencilOnlyDraw(*pipeline))
		{
			RecordStencilOnlyWriteResync(buffer, *pipeline, primitive_plan.draw_count, instance_count, first_vertex, first_instance);
		}
	}
	if (host_draws != 0u)
	{
		RecordRecentGuestDraw(submit_id, buffer, *sh_ctx, VulkanRecentDrawKind::Draw, ucfg->GetPrimType(), index_count, instance_count,
		                      static_cast<int32_t>(first_vertex), 0u, host_draws);
	}
	if (vertex_clip_probe != nullptr)
	{
		vertex_clip_probe->EndDepthPassQuery(buffer);
	}

	// The pass stays open for a following draw on the same framebuffer. The
	// vertex-clip probe reads its results with transfers outside it.
	if (vertex_clip_probe != nullptr)
	{
		buffer->CloseRenderPass();
		vertex_clip_probe->Finish(buffer);
	}

	MaybeDumpColorTargets(g_render_ctx->GetGraphicCtx(), color_info);

	InvalidateDrawnColorTargets(color_info, ps_input_info);
	InvalidateMemoryObject(depth_info);
	DebugStatsRecordDrawCommandEmission(DrawStageElapsedNs(command_emission_start));
}

// The single writable storage object exactly covering a metadata fill
// destination, live and produced no later than this submission.
static const GpuMemoryRangeProvenanceEntry* FindDepthMetaFillStorage(uint64_t submit_id, uint64_t address, uint64_t size,
                                                                     GpuMemoryRangeProvenance* provenance)
{
	if (size == 0u || !GpuMemoryQueryRangeProvenance(address, size, provenance) || provenance->truncated)
	{
		return nullptr;
	}
	const GpuMemoryRangeProvenanceEntry* storage = nullptr;
	for (uint32_t i = 0; i < provenance->entry_count; ++i)
	{
		const auto& entry = provenance->entries[i];
		if (entry.type != GpuMemoryObjectType::StorageBuffer || entry.relation != GpuMemoryOverlapType::Equals || entry.read_only)
		{
			continue;
		}
		if (storage != nullptr)
		{
			return nullptr;
		}
		storage = &entry;
	}
	if (storage == nullptr || !storage->in_use || !storage->write_back_capable || storage->logical_generation == 0u ||
	    storage->backing_generation == 0u || storage->submit_id > submit_id)
	{
		return nullptr;
	}
	return storage;
}

static bool PublishDepthMetaFillWord(uint64_t submit_id, uint64_t address, uint64_t size, const GpuMemoryRangeProvenanceEntry& storage,
                                     uint32_t word)
{
	DepthMetaStorageIdentity identity {};
	identity.address                     = address;
	identity.size                        = size;
	identity.logical_generation          = storage.logical_generation;
	identity.backing_generation          = storage.backing_generation;
	identity.producer_or_consumer_submit = submit_id;
	return DepthMetaPublishComputeFill(identity, word);
}

static bool TryPublishComputeDepthMetaFill(uint64_t submit_id, const ShaderComputeInputInfo& input, uint32_t thread_group_x,
                                           uint32_t thread_group_y, uint32_t thread_group_z)
{
	const auto& evidence = input.meta_fill;
	const auto& buffers  = input.bind.storage_buffers;
	if (!evidence.valid || buffers.buffers_num != 3 || input.bind.textures2D.textures_num != 0 ||
	    input.bind.samplers.samplers_num != 0 || ShaderGdsBufferBound(input.bind.gds_pointers) ||
	    evidence.workgroup_register != input.workgroup_register || evidence.workgroup_shift != 6u ||
	    input.threads_num[0] != 64u || input.threads_num[1] != 1u || input.threads_num[2] != 1u ||
	    !input.group_id[0] || input.group_id[1] || input.group_id[2] || input.thread_ids_num != 1 ||
	    thread_group_x == 0u || thread_group_y != 1u || thread_group_z != 1u)
	{
		return false;
	}

	const auto find_binding = [&](int start_register)
	{
		int match = -1;
		for (int i = 0; i < buffers.buffers_num; ++i)
		{
			if (buffers.start_register[i] != start_register)
			{
				continue;
			}
			if (match != -1)
			{
				return -1;
			}
			match = i;
		}
		return match;
	};
	const int source_index      = find_binding(evidence.source_start_register);
	const int destination_index = find_binding(evidence.destination_start_register);
	const int parameter_index   = find_binding(evidence.parameter_start_register);
	if (source_index < 0 || destination_index < 0 || parameter_index < 0 || source_index == destination_index ||
	    source_index == parameter_index || destination_index == parameter_index)
	{
		return false;
	}

	const auto& source      = buffers.buffers[source_index];
	const auto& destination = buffers.buffers[destination_index];
	const auto& parameters  = buffers.buffers[parameter_index];
	const auto binding_is_exact = [&](int index, ShaderStorageAccess access, bool read_only)
	{
		return buffers.accesses[index] == access && buffers.sources[index] == ShaderStorageBindingSource::MetadataSharp &&
		       buffers.code_available[index] && buffers.exact_matches[index] && !buffers.unbased_matches[index] &&
		       !buffers.decoded_unknown[index] && !buffers.indirect_descriptor_use[index] &&
		       ShaderStorageUsageIsReadOnly(buffers.usages[index]) == read_only;
	};
	if (!binding_is_exact(source_index, ShaderStorageAccess::Typed, true) ||
	    !binding_is_exact(destination_index, ShaderStorageAccess::Typed, false) ||
	    !binding_is_exact(parameter_index, ShaderStorageAccess::Raw, true) || source.Base48() == 0u ||
	    destination.Base48() == 0u || parameters.Base48() == 0u || source.Stride() != sizeof(uint32_t) ||
	    source.NumRecords() != 1u || destination.Stride() != sizeof(uint32_t) || destination.NumRecords() == 0u ||
	    parameters.Stride() != 4u * sizeof(uint32_t) || parameters.NumRecords() != 1u ||
	    source.Format() != destination.Format() || source.DstSelXYZW() != destination.DstSelXYZW() ||
	    source.SwizzleEnabled() || destination.SwizzleEnabled() || source.IndexStride() != 0u ||
	    destination.IndexStride() != 0u || source.AddTid() || destination.AddTid())
	{
		return false;
	}

	const uint64_t invocation_count = static_cast<uint64_t>(thread_group_x) * input.threads_num[0];
	if (invocation_count != destination.NumRecords())
	{
		return false;
	}

	uint32_t source_word = 0;
	uint32_t parameter_words[4] {};
	if (!GpuMemoryCaptureSnapshotReadOnlyBuffer(source.Base48(), sizeof(source_word), &source_word) ||
	    !GpuMemoryCaptureSnapshotReadOnlyBuffer(parameters.Base48(), sizeof(parameter_words), parameter_words) ||
	    parameter_words[0] != destination.NumRecords() || parameter_words[1] != 0u)
	{
		return false;
	}

	const uint64_t destination_size = ShaderBufferByteSize(destination.Stride(), destination.NumRecords());
	GpuMemoryRangeProvenance provenance {};
	const auto* storage = FindDepthMetaFillStorage(submit_id, destination.Base48(), destination_size, &provenance);
	return storage != nullptr && PublishDepthMetaFillWord(submit_id, destination.Base48(), destination_size, *storage, source_word);
}

// The generic uniform fill kernel also resets HTILE. A fill of storage bound as
// a depth target's metadata publishes the same event as the dedicated metadata
// kernel, so the next bind of that target sees the clear in recording order.
static bool PublishUniformDepthMetaFill(uint64_t submit_id, const ComputeUniformBufferFill& fill)
{
	const auto& words = fill.words;
	if (words[1] != words[0] || words[2] != words[0] || words[3] != words[0])
	{
		return false;
	}
	GpuMemoryRangeProvenance provenance {};
	const auto* storage = FindDepthMetaFillStorage(submit_id, fill.address, fill.size, &provenance);
	return storage != nullptr && storage->depth_meta_bound &&
	       PublishDepthMetaFillWord(submit_id, fill.address, fill.size, *storage, words[0]);
}

static bool BuildComputeDispatchInput(HW::Context* ctx, HW::Shader* sh_ctx, uint32_t thread_group_x, uint32_t thread_group_y,
                                      uint32_t thread_group_z, uint32_t mode, ShaderComputeInputInfo* input_info,
                                      ShaderComputeWaveDispatchPlan* plan)
{
	EXIT_IF(ctx == nullptr);
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(sh_ctx == nullptr || input_info == nullptr || plan == nullptr);

	const auto& cs_disable_regs = sh_ctx->GetCs().cs_regs;
	const bool  cs_disabled     = (cs_disable_regs.chksum != 0 ? ShaderIsDisabled2(cs_disable_regs.data_addr, cs_disable_regs.chksum)
	                                                           : ShaderIsDisabled(cs_disable_regs.data_addr));
	if (cs_disabled)
	{
		return false;
	}

	const auto& cs_regs         = sh_ctx->GetCs();
	const auto& sh_regs         = ctx->GetShaderRegisters();
	const auto* graphic_context = g_render_ctx->GetGraphicCtx();
	EXIT_IF(graphic_context == nullptr);

	ShaderComputeWavePreflightRequest request {};
	request.is_next_gen           = Config::IsNextGen();
	request.dispatch_mode         = ShaderComputeDispatchExecutionMode(mode, request.is_next_gen);
	request.raw_dispatch_count[0] = thread_group_x;
	request.raw_dispatch_count[1] = thread_group_y;
	request.raw_dispatch_count[2] = thread_group_z;
	request.local_size[0]         = cs_regs.cs_regs.num_thread_x;
	request.local_size[1]         = cs_regs.cs_regs.num_thread_y;
	request.local_size[2]         = cs_regs.cs_regs.num_thread_z;
	request.lds_dwords            = ShaderComputeLdsDwords(cs_regs.cs_regs.lds_size);
	request.tg_size_en            = cs_regs.cs_regs.tg_size_en != 0u;
	request.vgpr_granules         = cs_regs.cs_regs.vgprs;
	request.sgpr_granules         = cs_regs.cs_regs.sgprs;
	// These are the ordinary GFX10.3 group-count modes. Unknown scheduling or
	// partial controls never inherit a verified guest lane order. Thread counts
	// (USE_THREAD_DIMENSIONS, 0x20) that are whole groups launch exactly that
	// group-count dispatch; a partial last group keeps the order unverified,
	// unless the group is one row: a thread's flat index is then its X thread
	// ID, so thread x sits in wave x / 64, lane x % 64 whether or not the group
	// is cut short, and EXEC clears the rest (RDNA2 ISA: EXEC is the work-item
	// valid mask, VGPR0 the X thread ID).
	const bool whole_groups = request.local_size[0] != 0u && request.local_size[1] != 0u && request.local_size[2] != 0u &&
	                          thread_group_x % request.local_size[0] == 0u && thread_group_y % request.local_size[1] == 0u &&
	                          thread_group_z % request.local_size[2] == 0u;
	const bool     one_row    = request.local_size[0] != 0u && request.local_size[1] == 1u && request.local_size[2] == 1u;
	const uint32_t group_mode = whole_groups || one_row ? request.dispatch_mode & ~0x20u : request.dispatch_mode;
	request.lane_order        = request.is_next_gen && (group_mode == 0x01u || group_mode == 0x41u) ? ShaderGuestLaneOrder::LinearXFirst
	                                                                                                : ShaderGuestLaneOrder::Unverified;
	const auto                    capabilities = ShaderComputeWaveVulkanBuildCapabilities(graphic_context->compute_wave_vulkan_state);
	const auto preflight = ShaderBuildComputeWaveDispatchPlan(request, capabilities, plan);
	if (preflight.status == ShaderComputeWavePreflightStatus::NoWork)
	{
		return false;
	}
	if (preflight.status != ShaderComputeWavePreflightStatus::Supported)
	{
		EXIT("compute dispatch admission rejected: mode=0x%08" PRIx32 " reason=%s\n", mode,
		     ShaderComputeWavePreflightReasonName(preflight.reason));
	}
	input_info->wave_layout                 = plan->wave_layout;
	input_info->native_equivalent_valid     = plan->native_equivalent_valid;
	input_info->native_equivalent_layout    = plan->native_equivalent_layout;
	input_info->wave32_split_valid          = plan->wave32_split_valid;
	input_info->wave32_split_layout         = plan->wave32_split_layout;
	input_info->native_equivalence_required = plan->native_equivalence_required;
	input_info->thread_limits_used          = plan->thread_limits_used;
	for (int axis = 0; axis < 3; axis++)
	{
		input_info->thread_limits[axis] = plan->thread_limits[axis];
	}
	ShaderGetInputInfoCS(&cs_regs, &sh_regs, plan->dispatch_mode, input_info);
	return true;
}

ComputeDispatchResult GraphicsRenderDispatchDirect(
    uint64_t submit_id, CommandBuffer* buffer, HW::Context* ctx, HW::Shader* sh_ctx, uint32_t thread_group_x,
    uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode, uint64_t indirect_args_address,
    bool processor_writeback_complete, SubmissionId* pending_submission, GuestDeviceStoreReport* store_report)
{
	EXIT_IF(pending_submission == nullptr || store_report == nullptr || store_report->buffer != nullptr);
	*pending_submission = {};
	EXIT_IF(ctx == nullptr);
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(buffer == nullptr);
	EXIT_IF(buffer->IsInvalid());

	Core::LockGuard lock(g_render_ctx->GetMutex());
	const bool indirect = indirect_args_address != 0u;
	if (indirect)
	{
		// The plan reads the group counts only for its zero and host-limit checks;
		// the device conversion applies both to the recorded counts.
		thread_group_x = 1u;
		thread_group_y = 1u;
		thread_group_z = 1u;
	}
	ShaderComputeInputInfo input_info;
	ShaderComputeWaveDispatchPlan plan {};
	if (!BuildComputeDispatchInput(ctx, sh_ctx, thread_group_x, thread_group_y, thread_group_z, mode, &input_info, &plan))
	{
		return ComputeDispatchResult::Completed;
	}
	// Seeding, metadata and uniform fills derive work from the group counts on the host.
	if (indirect && ((plan.dispatch_mode != 0x01u && plan.dispatch_mode != 0x41u) || input_info.thread_limits_used ||
	                 input_info.meta_fill.valid || input_info.uniform_buffer_fill.valid))
	{
		return ComputeDispatchResult::IndirectArgumentsOnHost;
	}
	// Storage results reach a reader through overlays in queue order, but a
	// guest-address store writes the imported pages directly: pending storage
	// write-backs on this processor must drain first so they neither mask the
	// target with a read-only overlay nor overwrite the store on a later write-back.
	if (input_info.bind.device_address_used && !processor_writeback_complete &&
	    (input_info.bind.device_store_used || GuestDeviceAddressPendingWriteBackOutsideStorage()))
	{
		return ComputeDispatchResult::ProcessorWriteBackRequired;
	}
	thread_group_x = plan.group_count[0];
	thread_group_y = plan.group_count[1];
	thread_group_z = plan.group_count[2];
	const auto gate = input_info.empty_gate;
	if (gate.storage_buffer_index >= 0 && gate.storage_buffer_index < input_info.bind.storage_buffers.buffers_num)
	{
		const auto& resource = input_info.bind.storage_buffers.buffers[gate.storage_buffer_index];
		const uint64_t bytes = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
		const uint64_t base = resource.Base48();
		uint32_t gate_value = UINT32_MAX;
		if (base != 0u && bytes >= sizeof(gate_value) && gate.byte_offset <= bytes - sizeof(gate_value) &&
		    base <= UINT64_MAX - gate.byte_offset &&
		    GpuMemoryCaptureSnapshotReadOnlyBuffer(base + gate.byte_offset, sizeof(gate_value), &gate_value) &&
		    gate_value == 0u)
		{
			// The proven scalar gate clears EXEC on every path to each image
			// store. No descriptor or image needs materialization for this dispatch.
			return ComputeDispatchResult::Completed;
		}
	}

	GpuMemoryGdsSource indirect_source {};
	if (indirect)
	{
		indirect_source = GpuMemoryAcquireGdsSource(g_render_ctx->GetGraphicCtx(), buffer, indirect_args_address, 3u * sizeof(uint32_t));
		// Arguments another queue still writes are read on the device once the recording awaits it.
		if (indirect_source.status == GpuMemoryGdsSourceStatus::SubmissionCompletionRequired)
		{
			*pending_submission = indirect_source.dependency;
			return ComputeDispatchResult::SubmissionCompletionRequired;
		}
		if (indirect_source.status != GpuMemoryGdsSourceStatus::DeviceBuffer)
		{
			return ComputeDispatchResult::IndirectArgumentsOnHost;
		}
	}

	GuestDeviceAddressTable device_address_table {};
	switch (PrepareGuestDeviceAddressForRead(buffer, input_info.bind, nullptr, &device_address_table, pending_submission))
	{
		case GuestDeviceAddressReadPreparation::Ready: break;
		case GuestDeviceAddressReadPreparation::PendingWriteBack:
		{
			return ComputeDispatchResult::SubmissionCompletionRequired;
		}
		case GuestDeviceAddressReadPreparation::PendingReader:
		{
			return ComputeDispatchResult::ReaderCompletionRequired;
		}
	}
	GpuMemoryMutationConflictScope mutation_conflict(pending_submission);

	const auto& cs_regs = sh_ctx->GetCs();
	// Diagnostic A/B only (not a product fix):
	//   KYTY_AB_SKIP_ALL_CS=1 — skip every compute dispatch
	//   KYTY_AB_SKIP_TEX_CS=1 — skip compute that binds textures
	//   KYTY_AB_SKIP_CS_ADDR=0x... — skip one guest CS data address (hex)
	if (static const char* ab_all = std::getenv("KYTY_AB_SKIP_ALL_CS"); ab_all != nullptr && ab_all[0] != '\0')
	{
		KYTY_LOG_DEBUG( "KYTY_AB_SKIP_ALL_CS skip shader=0x%012" PRIx64 "\n", cs_regs.cs_regs.data_addr);
		return ComputeDispatchResult::Completed;
	}
	if (static const char* ab_skip = std::getenv("KYTY_AB_SKIP_TEX_CS");
	    ab_skip != nullptr && ab_skip[0] != '\0' && input_info.bind.textures2D.textures_num > 0)
	{
		KYTY_LOG_DEBUG( "KYTY_AB_SKIP_TEX_CS skip shader=0x%012" PRIx64 " textures=%d\n", cs_regs.cs_regs.data_addr,
		             input_info.bind.textures2D.textures_num);
		return ComputeDispatchResult::Completed;
	}
	if (static const char* ab_addr = std::getenv("KYTY_AB_SKIP_CS_ADDR"); ab_addr != nullptr && ab_addr[0] != '\0')
	{
		char*      end      = nullptr;
		const auto skip_addr = std::strtoull(ab_addr, &end, 0);
		if (end != ab_addr && skip_addr == cs_regs.cs_regs.data_addr)
		{
			KYTY_LOG_DEBUG( "KYTY_AB_SKIP_CS_ADDR skip shader=0x%012" PRIx64 "\n", cs_regs.cs_regs.data_addr);
			return ComputeDispatchResult::Completed;
		}
	}
	static const char* dump_dispatch = std::getenv("KYTY_DUMP_DISPATCH");
	static const char* dump_cs_id    = std::getenv("KYTY_DUMP_CS_ID");
	static const char* dump_texture  = std::getenv("KYTY_DUMP_CS_TEXTURE");
	bool               selected_cs   = true;
	bool               selector_used = false;
	if (dump_cs_id != nullptr && dump_cs_id[0] != '\0')
	{
		selector_used       = true;
		char*      end      = nullptr;
		const auto selected = std::strtoull(dump_cs_id, &end, 16);
		selected_cs         = end != dump_cs_id && *end == '\0' && selected == cs_regs.cs_regs.chksum;
	}
	if (dump_texture != nullptr && dump_texture[0] != '\0')
	{
		selector_used = true;
		selected_cs   = selected_cs && DispatchTextureExtentMatches(input_info, dump_texture);
	}
	selected_cs = selector_used && selected_cs;
	static uint32_t    dispatch_logs = 0;
	uint32_t           dispatch_limit = 256u;
	if (static const char* env_limit = std::getenv("KYTY_DUMP_DISPATCH_LIMIT"); env_limit != nullptr && env_limit[0] != '\0')
	{
		const auto parsed = std::strtoul(env_limit, nullptr, 10);
		if (parsed > 0u && parsed <= 100000u)
		{
			dispatch_limit = static_cast<uint32_t>(parsed);
		}
	}
	if (((dump_dispatch != nullptr && dump_dispatch[0] != '\0') || selected_cs) &&
	    dispatch_logs < dispatch_limit && (selected_cs || GraphicsRunGetFrameNum() <= 5 || std::strcmp(dump_dispatch, "all") == 0))
	{
		++dispatch_logs;
		KYTY_LOG_WARN(
		             "KYTY_DUMP_DISPATCH frame=%d shader=0x%012" PRIx64 " groups=%ux%ux%u local=%ux%ux%u mode=0x%x "
		             "storage=%d textures=%d direct=%d\n",
		             GraphicsRunGetFrameNum(), cs_regs.cs_regs.data_addr, thread_group_x, thread_group_y, thread_group_z,
		             input_info.threads_num[0], input_info.threads_num[1], input_info.threads_num[2], mode,
		             input_info.bind.storage_buffers.buffers_num, input_info.bind.textures2D.textures_num,
		             input_info.bind.direct_sgprs.sgprs_num);
		for (int i = 0; i < input_info.bind.storage_buffers.buffers_num; ++i)
		{
			const auto& resource = input_info.bind.storage_buffers.buffers[i];
			KYTY_LOG_WARN(
			             "  storage[%d] reg=%d slot=%d usage=%u access=%u addr=0x%012" PRIx64
			             " stride=%u records=%u fmt=%u dstsel=0x%03" PRIx32 " add_tid=%u fields=%08x,%08x,%08x,%08x\n",
			             i, input_info.bind.storage_buffers.start_register[i], input_info.bind.storage_buffers.slots[i],
			             static_cast<unsigned>(input_info.bind.storage_buffers.usages[i]),
			             static_cast<unsigned>(input_info.bind.storage_buffers.accesses[i]), resource.Base48(), resource.Stride(),
			             resource.NumRecords(), resource.Format(), resource.DstSelXYZW(), resource.AddTid() ? 1u : 0u, resource.fields[0],
			             resource.fields[1], resource.fields[2], resource.fields[3]);
			if (resource.Base48() != 0u && resource.Stride() == 16u && resource.NumRecords() <= 16u)
			{
				const auto* words = reinterpret_cast<const uint32_t*>(resource.Base48());
				KYTY_LOG_WARN("    words=");
				for (uint32_t word = 0; word < resource.NumRecords() * 4u; ++word)
				{
					KYTY_LOG_WARN("%s%08x", word == 0u ? "" : ",", words[word]);
				}
				KYTY_LOG_WARN("\n");
			}
		}
		for (int i = 0; i < input_info.bind.textures2D.textures_num; ++i)
		{
			const auto& texture = input_info.bind.textures2D.desc[i].texture;
			KYTY_LOG_WARN(
			             "  texture[%d] reg=%d slot=%d usage=%u addr=0x%012" PRIx64
			             " fmt=%u tile=%u size=%ux%u type=%u fields=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
			             i, input_info.bind.textures2D.desc[i].start_register, input_info.bind.textures2D.desc[i].slot,
			             static_cast<unsigned>(input_info.bind.textures2D.desc[i].usage), texture.Base40(), texture.Format(),
			             texture.TileMode(), static_cast<unsigned>(texture.Width5()) + 1u, static_cast<unsigned>(texture.Height5()) + 1u,
			             texture.Type(), texture.fields[0], texture.fields[1], texture.fields[2], texture.fields[3], texture.fields[4],
			             texture.fields[5], texture.fields[6], texture.fields[7]);
		}
		for (int i = 0; i < input_info.bind.direct_sgprs.sgprs_num; ++i)
		{
			KYTY_LOG_WARN("  direct[%d] reg=%d value=0x%08x\n", i, input_info.bind.direct_sgprs.start_register[i],
			             input_info.bind.direct_sgprs.sgprs[i].field);
		}
	}

	VulkanBuffer* indirect_args = nullptr;
	if (indirect)
	{
		const auto capabilities = ShaderComputeWaveVulkanBuildCapabilities(g_render_ctx->GetGraphicCtx()->compute_wave_vulkan_state);
		indirect_args = GraphicsRenderRecordDispatchIndirectArgs(buffer, indirect_source.buffer, indirect_source.offset,
		                                                         capabilities.max_group_count);
		if (indirect_args == nullptr)
		{
			return ComputeDispatchResult::IndirectArgumentsOnHost;
		}
	}

	auto* vk_buffer = buffer->RecordOutsideRenderPassSync();

	auto* pipeline = g_render_ctx->GetPipelineCache()->CreatePipeline(buffer, &input_info, &sh_ctx->GetCs(), &ctx->GetShaderRegisters());

	vkCmdBindPipeline(vk_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);

	constexpr uint32_t kDispatchComputeShaderEnable = 0x01u;
	constexpr uint32_t kDispatchPartialThreadGroups = 0x02u;
	ComputeUniformBufferFill fill;
	ComputeBlockHeadFill     block_heads;
	const bool proven_fill = !indirect && (mode & kDispatchComputeShaderEnable) != 0u && (mode & kDispatchPartialThreadGroups) == 0u &&
	                         ResolveComputeUniformBufferFill(input_info, thread_group_x, thread_group_y, thread_group_z, &fill, &block_heads);
	const uint64_t storage_seed_skip_mask =
	    indirect ? 0u : ShaderComputeStorageSeedSkipMask(input_info, Config::IsNextGen(), thread_group_x, thread_group_y, thread_group_z);
	if (input_info.bind.device_store_used)
	{
		if (!GuestDeviceStoreReportCreate(g_render_ctx->GetGraphicCtx(), device_address_table,
		                                  static_cast<uint32_t>(cs_regs.cs_regs.chksum), store_report))
		{
			EXIT("cannot allocate the guest store report of shader %08" PRIx32 "\n", static_cast<uint32_t>(cs_regs.cs_regs.chksum));
		}
		device_address_table.store_report = store_report->device;
	}
	BindDescriptors(submit_id, buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline_layout, input_info.bind,
	                VK_SHADER_STAGE_COMPUTE_BIT, DescriptorCache::Stage::Compute, storage_seed_skip_mask, nullptr,
	                cs_regs.cs_regs.chksum, nullptr, input_info.storage_image_tile_coverage, &device_address_table);
	buffer->FlushDeferredState();
	if (mutation_conflict.Close())
	{
		GuestDeviceStoreReportDestroy(g_render_ctx->GetGraphicCtx(), store_report);
		return ComputeDispatchResult::SubmissionCompletionRequired;
	}
	if (!indirect)
	{
		(void)TryPublishComputeDepthMetaFill(submit_id, input_info, thread_group_x, thread_group_y, thread_group_z);
	}

	// Materialization may dispatch a host compute kernel. Restore the guest
	// pipeline after all preparation has completed.
	vkCmdBindPipeline(vk_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
	GraphicsOperationTraceDispatch(input_info.bind);
	// The buffer write always happens: as the dispatch, or for a proven fill of one repeated word as a
	// transfer fill, which an in-place range already holding that fill skips. A proven full uniform fill
	// additionally updates its exact color-image aliases and depth and stencil planes in this recording;
	// partial thread groups would leave the range uncovered.
	bool transfer_recorded = false;
	if (proven_fill && RecordComputeUniformFillTransfer(buffer, fill))
	{
		transfer_recorded = true;
	} else
	{
		buffer->MarkBarrierProducers(CommandBuffer::BarrierProducerCompute);
		if (indirect)
		{
			vkCmdDispatchIndirect(vk_buffer, indirect_args->buffer, 0);
		} else
		{
			vkCmdDispatch(vk_buffer, thread_group_x, thread_group_y, thread_group_z);
		}
	}
	buffer->StoreBackDepthPlanes();
	if (proven_fill)
	{
		(void)PropagateComputeUniformColorFill(buffer, fill);
		(void)PropagateComputeUniformStencilFill(buffer, fill);
		(void)PropagateComputeUniformDepthFill(buffer, fill);
		(void)PublishComputeColorMetaClear(buffer, fill);
		(void)PublishUniformDepthMetaFill(submit_id, fill);
		(void)PublishComputeUniformFillToGuestAddress(buffer, fill, transfer_recorded);
	}
	if (block_heads.size != 0u)
	{
		(void)PublishComputeColorBlockHeads(buffer, block_heads);
	}
	DebugStatsRecordDispatch();
	if (VulkanRecentDrawTraceTrail() != nullptr)
	{
		VulkanRecentDraw dispatch;
		dispatch.kind          = VulkanRecentDrawKind::Dispatch;
		dispatch.guest_submit  = submit_id;
		dispatch.cs_checksum   = cs_regs.cs_regs.chksum;
		// Device-side counts are unknown to the host.
		dispatch.groups[0]     = indirect ? 0u : thread_group_x;
		dispatch.groups[1]     = indirect ? 0u : thread_group_y;
		dispatch.groups[2]     = indirect ? 0u : thread_group_z;
		dispatch.host_commands = 1;
		VulkanRecentDrawRecord(buffer, dispatch);
	}
	if (store_report->buffer != nullptr)
	{
		// The host reads the report once the submission completes.
		VkMemoryBarrier barrier {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
		vkCmdPipelineBarrier(buffer->RecordOutsideRenderPassSync(), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0,
		                     nullptr);
		return ComputeDispatchResult::CompletedWithGuestStores;
	}
	return ComputeDispatchResult::Completed;
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
