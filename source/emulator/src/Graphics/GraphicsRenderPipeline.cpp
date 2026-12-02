#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/ShaderComputeWaveVulkan.h"

#include "GraphicsRenderInternal.h"
#include "GraphicsRenderPipelineLimits.h"
#include "ShaderSpirvInternal.h"
#include "ShaderSpirvToolchain.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/File.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"
#include "Kyty/Core/VirtualMemory.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/ComputePipelinePrecompile.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/DiagnosticDump.h"
#include "Emulator/Graphics/FragmentTransportCapture.h"
#include "Emulator/Graphics/FragmentTransportLayout.h"
#include "Emulator/Graphics/FragmentTransportResolve.h"
#include "Emulator/Graphics/FragmentTransportRuntime.h"
#include "Emulator/Graphics/FragmentTransportShade.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/PipelineCacheStore.h"
#include "Emulator/Graphics/RenderResolutionPolicy.h"
#include "Emulator/Graphics/RenderResolutionTransform.h"
#include "Emulator/Graphics/SampleLocations.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Graphics/ShaderTranslationCache.h"
#include "Emulator/Graphics/SpirvBinaryCacheStore.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/VulkanVertexInputLayout.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Kernel/TimePort.h"
#include "Emulator/Log.h"
#include "Emulator/Ports/ProgressPort.h"
#include "Emulator/Profiler.h"

#include "spirv/unified1/spirv.hpp"

#include <algorithm>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {


namespace {

std::atomic_uint32_t g_vertex_input_layout_log_count {0};

bool VertexInputLayoutLogEnabled()
{
	const char* value = std::getenv("KYTY_VIL_LOG");
	return value != nullptr && std::strcmp(value, "0") != 0 && std::strcmp(value, "off") != 0 && std::strcmp(value, "false") != 0;
}

// Device selection requires maxSamplerAnisotropy >= 16, so every level is valid.
float HostTextureAnisotropyRatio()
{
	switch (Config::GetTextureAnisotropy())
	{
		case Config::TextureAnisotropy::Guest: return 1.0f;
		case Config::TextureAnisotropy::X2: return 2.0f;
		case Config::TextureAnisotropy::X4: return 4.0f;
		case Config::TextureAnisotropy::X8: return 8.0f;
		case Config::TextureAnisotropy::X16: return 16.0f;
	}
	return 1.0f;
}

} // namespace

// SamplerCache::GetSamplerId, PipelineCache, CreatePipelineInternal

VulkanColorAttachmentBlendAdmission VulkanValidateColorAttachmentBlendRequest(VkPhysicalDevice physical_device,
                                                                              VkFormat attachment_format, bool blend_enable,
                                                                              bool blend_bypass)
{
	if (physical_device == VK_NULL_HANDLE || attachment_format == VK_FORMAT_UNDEFINED)
	{
		return VulkanColorAttachmentBlendAdmission::InvalidInput;
	}
	if (VulkanResolveColorAttachmentBlendEnable(blend_enable, blend_bypass) == VK_FALSE)
	{
		return VulkanColorAttachmentBlendAdmission::Supported;
	}

	VkFormatProperties properties {};
	vkGetPhysicalDeviceFormatProperties(physical_device, attachment_format, &properties);
	return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0u
	           ? VulkanColorAttachmentBlendAdmission::Supported
	           : VulkanColorAttachmentBlendAdmission::MissingFormatFeature;
}

uint64_t SamplerCache::GetSamplerId(const ShaderSamplerResource& r, State::ImageSampleOperation operation, bool allow_unnormalized,
                                    bool uses_r_coordinate, bool integer_border)
{
	if (operation == State::ImageSampleOperation::Mixed)
	{
		EXIT("unsupported sampler contract: operation=mixed\n");
	}
	const auto& enabled_sampler     = g_render_ctx->GetGraphicCtx()->enabled_sampler_features;
	const auto  unnormalized_policy = State::ResolveUnnormalizedSamplerPolicy(r.ForceUnormCoords(), allow_unnormalized);
	VkSamplerAddressMode address[3] {};
	if (!VulkanResolveSamplerAddressMode(State::ResolveSamplerAddressMode(r.ClampX()), enabled_sampler, r.ForceUnormCoords(), &address[0]) ||
	    !VulkanResolveSamplerAddressMode(State::ResolveSamplerAddressMode(r.ClampY()), enabled_sampler, r.ForceUnormCoords(), &address[1]) ||
	    (uses_r_coordinate &&
	     !VulkanResolveSamplerAddressMode(State::ResolveSamplerAddressMode(r.ClampZ()), enabled_sampler, r.ForceUnormCoords(), &address[2])))
	{
		EXIT("unsupported sampler coordinate lowering: clamp=%u,%u,%u unnormalized=%u view_allows_unnormalized=%u operation=%u "
		     "mirror_clamp_enabled=%u uses_r=%u sampler=%08x %08x %08x %08x\n",
		     r.ClampX(), r.ClampY(), r.ClampZ(), r.ForceUnormCoords() ? 1u : 0u, allow_unnormalized ? 1u : 0u,
		     static_cast<uint32_t>(operation), enabled_sampler.mirror_clamp_to_edge, uses_r_coordinate ? 1u : 0u, r.fields[0],
		     r.fields[1], r.fields[2], r.fields[3]);
	}
	Core::LockGuard lock(m_mutex);
	uint32_t        m_samplers_size = m_samplers.Size();
	for (uint32_t i = 0; i < m_samplers_size; i++)
	{
		const auto& s = m_samplers.At(i);
		if (s.r.fields[0] == r.fields[0] && s.r.fields[1] == r.fields[1] && s.r.fields[2] == r.fields[2] &&
		    s.r.fields[3] == r.fields[3] && s.operation == operation && s.allow_unnormalized == allow_unnormalized &&
		    s.uses_r_coordinate == uses_r_coordinate && s.integer_border == integer_border)
		{
			return i;
		}
	}
	Sampler s;
	s.r                   = r;
	s.operation           = operation;
	s.allow_unnormalized  = allow_unnormalized;
	s.uses_r_coordinate   = uses_r_coordinate;
	s.integer_border      = integer_border;
	s.vk                  = nullptr;

	auto mag_filter = r.XyMagFilter();
	auto min_filter = r.XyMinFilter();

	const auto anisotropy = State::ResolveSamplerAnisotropy(mag_filter, min_filter, r.MaxAnisoRatio(), HostTextureAnisotropyRatio());

	auto              mip_filter = r.MipFilter();
	const auto        lod_range  = State::ResolveSamplerLodRange(r.MinLod(), r.MaxLod(), r.LodBias(), mip_filter);
	const float       min_lod    = lod_range.min_lod;
	const float       max_lod    = lod_range.max_lod;

	VkSamplerCreateInfo sampler_info {};
	const auto          sampler_comparison = State::ResolveSamplerComparison(r.DepthCompareFunc(), operation);
	if (sampler_comparison.enabled && unnormalized_policy.disable_comparison)
	{
		EXIT("unsupported sampler contract: operation=%u unnormalized=1\n", static_cast<uint32_t>(operation));
	}

	auto get_compare_op = [](State::SamplerCompareOp compare)
	{
		switch (compare)
		{
			case State::SamplerCompareOp::Never: return VK_COMPARE_OP_NEVER;
			case State::SamplerCompareOp::Less: return VK_COMPARE_OP_LESS;
			case State::SamplerCompareOp::Equal: return VK_COMPARE_OP_EQUAL;
			case State::SamplerCompareOp::LessOrEqual: return VK_COMPARE_OP_LESS_OR_EQUAL;
			case State::SamplerCompareOp::Greater: return VK_COMPARE_OP_GREATER;
			case State::SamplerCompareOp::NotEqual: return VK_COMPARE_OP_NOT_EQUAL;
			case State::SamplerCompareOp::GreaterOrEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
			case State::SamplerCompareOp::Always: return VK_COMPARE_OP_ALWAYS;
		}
		return VK_COMPARE_OP_NEVER;
	};

	VkBorderColor border = integer_border ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
	switch (r.BorderColorType())
	{
		case 1: border = integer_border ? VK_BORDER_COLOR_INT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK; break;
		case 2: border = integer_border ? VK_BORDER_COLOR_INT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE; break;
		default: break;
	}

	sampler_info.sType                   = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	sampler_info.pNext                   = nullptr;
	sampler_info.flags                   = 0;
	sampler_info.magFilter               = (mag_filter == 0 || mag_filter == 2 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
	sampler_info.minFilter               = (min_filter == 0 || min_filter == 2 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
	sampler_info.mipmapMode              = (mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST);
	sampler_info.addressModeU            = address[0];
	sampler_info.addressModeV            = address[1];
	sampler_info.addressModeW            = address[2];
	sampler_info.mipLodBias              = lod_range.lod_bias;
	sampler_info.anisotropyEnable        = (anisotropy.enabled ? VK_TRUE : VK_FALSE);
	sampler_info.maxAnisotropy           = anisotropy.max_ratio;
	sampler_info.compareEnable           = sampler_comparison.enabled ? VK_TRUE : VK_FALSE;
	sampler_info.compareOp               = get_compare_op(sampler_comparison.function);
	sampler_info.minLod                  = min_lod;
	sampler_info.maxLod                  = max_lod;
	sampler_info.borderColor             = border;
	sampler_info.unnormalizedCoordinates = (unnormalized_policy.enabled ? VK_TRUE : VK_FALSE);
	if (unnormalized_policy.enabled)
	{
		sampler_info.addressModeU     = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler_info.addressModeV     = sampler_info.addressModeU;
		sampler_info.addressModeW     = sampler_info.addressModeU;
		sampler_info.mipmapMode       = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sampler_info.minLod           = 0.0f;
		sampler_info.maxLod           = 0.0f;
		sampler_info.anisotropyEnable = VK_FALSE;
		sampler_info.maxAnisotropy    = 1.0f;
		sampler_info.compareEnable    = VK_FALSE;
		sampler_info.mipLodBias       = 0.0f;
	}

	vkCreateSampler(g_render_ctx->GetGraphicCtx()->device, &sampler_info, nullptr, &s.vk);
	if (s.vk == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: s.vk == nullptr condition ignored (continuing)\n"); }

	m_samplers.Add(s);
	return m_samplers_size;
}

static VkBlendFactor get_blend_factor(uint32_t factor)
{
	switch (factor)
	{
		case /* Zero */ 0x00000000: return VK_BLEND_FACTOR_ZERO;
		case /* One */ 0x00000001: return VK_BLEND_FACTOR_ONE;
		case /* SrcColor */ 0x00000002: return VK_BLEND_FACTOR_SRC_COLOR;
		case /* OneMinusSrcColor */ 0x00000003: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
		case /* SrcAlpha */ 0x00000004: return VK_BLEND_FACTOR_SRC_ALPHA;
		case /* OneMinusSrcAlpha */ 0x00000005: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		case /* DestAlpha */ 0x00000006: return VK_BLEND_FACTOR_DST_ALPHA;
		case /* OneMinusDestAlpha */ 0x00000007: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
		case /* DestColor */ 0x00000008: return VK_BLEND_FACTOR_DST_COLOR;
		case /* OneMinusDestColor */ 0x00000009: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
		case /* SrcAlphaSaturate */ 0x0000000a: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
		case /* ConstantColor */ 0x0000000d: return VK_BLEND_FACTOR_CONSTANT_COLOR;
		case /* OneMinusConstantColor */ 0x0000000e: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
		case /* Src1Color */ 0x0000000f: return VK_BLEND_FACTOR_SRC1_COLOR;
		case /* InverseSrc1Color */ 0x00000010: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
		case /* Src1Alpha */ 0x00000011: return VK_BLEND_FACTOR_SRC1_ALPHA;
		case /* InverseSrc1Alpha */ 0x00000012: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
		case /* ConstantAlpha */ 0x00000013: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
		case /* OneMinusConstantAlpha */ 0x00000014: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
		default: KYTY_LOG_DEBUG("WARNING: unknown blend factor %u (continuing)\n", factor); break;
	}
	return VK_BLEND_FACTOR_ZERO;
}

// An alpha-only target (HW::kColorExportOrderOneChannelAlpha) stores W, which the guest
// blends with its alpha equation; the host blends the channel with its colour equation.
// Each factor takes its alpha-equation value: destination alpha is the stored channel (a
// host format without alpha reads 1), and colour factors read alpha.
static uint8_t AlphaChannelBlendFactor(uint8_t factor)
{
	switch (factor)
	{
		case /* DestAlpha */ 0x06: return /* DestColor */ 0x08;
		case /* OneMinusDestAlpha */ 0x07: return /* OneMinusDestColor */ 0x09;
		case /* SrcAlphaSaturate */ 0x0a: return /* One */ 0x01;
		case /* ConstantColor */ 0x0d: return /* ConstantAlpha */ 0x13;
		case /* OneMinusConstantColor */ 0x0e: return /* OneMinusConstantAlpha */ 0x14;
		case /* Src1Color */ 0x0f: return /* Src1Alpha */ 0x11;
		case /* InverseSrc1Color */ 0x10: return /* InverseSrc1Alpha */ 0x12;
		default: return factor;
	}
}

static HW::BlendControl AlphaOnlyTargetBlend(const HW::BlendControl& guest)
{
	HW::BlendControl host = guest;
	if (guest.separate_alpha_blend)
	{
		host.color_srcblend  = guest.alpha_srcblend;
		host.color_comb_fcn  = guest.alpha_comb_fcn;
		host.color_destblend = guest.alpha_destblend;
	}
	host.color_srcblend  = AlphaChannelBlendFactor(host.color_srcblend);
	host.color_destblend = AlphaChannelBlendFactor(host.color_destblend);
	return host;
}

struct BlendFactors
{
	VkBlendFactor src;
	VkBlendFactor dst;
};

static BlendFactors get_blend_factors(uint32_t src_factor, uint32_t dst_factor)
{
	switch (src_factor)
	{
		case /* BothSrcAlpha */ 0x0000000b: return {VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA};
		case /* BothInverseSrcAlpha */ 0x0000000c: return {VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA};
		default: break;
	}
	return {get_blend_factor(src_factor), get_blend_factor(dst_factor)};
}

static VkBlendOp get_blend_op(uint32_t op)
{
	switch (op)
	{
		case /* Add */ 0x00000000: return VK_BLEND_OP_ADD;
		case /* Subtract */ 0x00000001: return VK_BLEND_OP_SUBTRACT;
		case /* Min */ 0x00000002: return VK_BLEND_OP_MIN;
		case /* Max */ 0x00000003: return VK_BLEND_OP_MAX;
		case /* ReverseSubtract */ 0x00000004: return VK_BLEND_OP_REVERSE_SUBTRACT;
		default: KYTY_LOG_DEBUG("WARNING: unknown blend operation %u (continuing)\n", op); break;
	}
	return VK_BLEND_OP_ADD;
}

static void CreateLayout(VkDescriptorSetLayout* set_layouts, uint32_t* set_layouts_num, VkPushConstantRange* push_constant_info,
                         uint32_t* push_constant_info_num, const ShaderBindResources& bind, VkShaderStageFlags vk_stage,
                         DescriptorCache::Stage stage)
{
	EXIT_IF(set_layouts == nullptr);
	EXIT_IF(set_layouts_num == nullptr);
	EXIT_IF(push_constant_info == nullptr);
	EXIT_IF(push_constant_info_num == nullptr);

	const bool need_descriptor = ShaderBindRequiresDescriptorSet(bind);

	EXIT_IF(need_descriptor && bind.push_constant_size == 0);

	if (bind.push_constant_size != 0 && !bind.vsharp_uniform_buffer)
	{
		auto index = *push_constant_info_num;

		push_constant_info[index].stageFlags = vk_stage;
		push_constant_info[index].offset     = bind.push_constant_offset;
		push_constant_info[index].size       = bind.push_constant_size;
		(*push_constant_info_num)++;
	}

	if (need_descriptor)
	{
		EXIT_IF(bind.descriptor_set_slot != *set_layouts_num);

		set_layouts[*set_layouts_num] = g_render_ctx->GetDescriptorCache()->GetDescriptorSetLayout(stage, bind /*, bind_params*/);
		EXIT_IF(set_layouts[*set_layouts_num] == VK_NULL_HANDLE);
		(*set_layouts_num)++;
	}
}

// Placeholder set for guest stages a host shader does not read. It stays alive
// for the device lifetime, so pipelines keep a stable layout identity.
VkDescriptorSetLayout EmptyDescriptorSetLayout(VkDevice device)
{
	static std::once_flag    once;
	static VkDescriptorSetLayout layout = VK_NULL_HANDLE;
	std::call_once(once,
	               [device]
	               {
		               VkDescriptorSetLayoutCreateInfo info {};
		               info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		               info.bindingCount = 0;
		               vkCreateDescriptorSetLayout(device, &info, nullptr, &layout);
	               });
	return layout;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static VulkanPipeline* CreatePipelineInternal(VkRenderPass render_pass, const ShaderVertexInputInfo* vs_input_info,
                                              const Vector<uint32_t>& vs_shader, const ShaderPixelInputInfo* ps_input_info,
                                              const Vector<uint32_t>& ps_shader, const Vector<uint32_t>& geometry_shader,
                                              const PipelineStaticParameters* static_params,
                                              PipelineDynamicParameters* dynamic_params, VkDescriptorSetLayout transport_layout,
                                              bool host_pixel_shader)
{
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(render_pass == nullptr);
	EXIT_IF(static_params == nullptr);
	EXIT_IF(dynamic_params == nullptr);

	auto* pipeline           = new VulkanPipeline;
	pipeline->static_params  = static_params;
	pipeline->dynamic_params = dynamic_params;

	auto* gctx = g_render_ctx->GetGraphicCtx();

	EXIT_IF(gctx == nullptr);
	if (static_params->sample_shading_enable && !gctx->sample_rate_shading_supported) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: static_params->sample_shading_enable && !gctx->sample_rate_shading_supported condition ignored (continuing)\n"); }

	VkShaderModule vert_shader_module = nullptr;
	VkShaderModule frag_shader_module = nullptr;
	VkShaderModule geometry_shader_module = nullptr;

	VkShaderModuleCreateInfo create_info {};

	create_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	create_info.pNext = nullptr;
	create_info.flags = 0;

	const bool has_fragment_stage = !ps_shader.IsEmpty();
	const auto check_subgroups = [gctx](const Vector<uint32_t>& binary, VkShaderStageFlagBits stage)
	{
		const auto check = ShaderCheckSubgroupModule(binary.GetDataConst(), binary.Size(), stage, gctx->subgroup_stages,
		                                              gctx->subgroup_operations, gctx->compute_wave_vulkan_state,
		                                              gctx->shader_maximal_reconvergence_enabled);
		if (!check.supported)
		{
			EXIT("subgroup-module admission stage=0x%x word=%zu required_ops=0x%x reason=%s\n",
			     static_cast<uint32_t>(stage), check.word, check.required_operations, check.reason);
		}
		return check.required_operations;
	};
	// Both cache hits and newly emitted modules pass through this boundary.
	const auto vertex_ops = check_subgroups(vs_shader, VK_SHADER_STAGE_VERTEX_BIT);
	const auto fragment_ops = has_fragment_stage ? check_subgroups(ps_shader, VK_SHADER_STAGE_FRAGMENT_BIT) : 0u;
	if (!geometry_shader.IsEmpty()) { (void)check_subgroups(geometry_shader, VK_SHADER_STAGE_GEOMETRY_BIT); }
	const auto select_native = [gctx](const ShaderNativeWaveInfo& wave, uint32_t requested, VkShaderStageFlagBits stage,
	                                  uint32_t operations, uint32_t spirv_version, const String8& detail)
	{
		if (operations == 0u) { return ShaderNativeSubgroupSelection {true, 0, false}; } // Host-built embedded module.
		// These stages use flags0. SPIR-V 1.6 itself permits varying widths.
		const auto selection = ShaderSelectNativeSubgroup(gctx->compute_wave_vulkan_state, stage, gctx->subgroup_size,
		                                                  wave.guest_wave_size, wave.proof == ShaderNativeWaveProof::LaneLocal ||
		                                                  wave.proof == ShaderNativeWaveProof::QuadLocal ||
		                                                  wave.proof == ShaderNativeWaveProof::FragmentPartialWave,
		                                                  wave.proof == ShaderNativeWaveProof::FragmentNeutral32,
		                                                  spirv_version >= 0x00010600u);
		// Every guest lane exists in an exact-width subgroup, so a participation
		// refusal does not apply there. Semantic refusals still stop the draw.
		const bool  exact_host = wave.proof == ShaderNativeWaveProof::ExactSubgroup && selection.supported &&
		                        selection.size == wave.guest_wave_size;
		const char* reason = exact_host && ShaderNativeWaveParticipationRefusal(wave.refusal_reason) ? nullptr
		                                                                                            : wave.refusal_reason;
		if (reason == nullptr && wave.proof == ShaderNativeWaveProof::Unclassified) { reason = "unclassified guest wave"; }
		if (reason == nullptr && requested != 0 && requested != wave.guest_wave_size) { reason = "inconsistent guest width metadata"; }
		if (reason == nullptr && !selection.supported) { reason = "exact guest lane map or explicit width-neutral proof unavailable"; }
		if (reason != nullptr)
		{
			EXIT("native-wave admission stage=0x%x guest=%u proof=%u requested=%u host_default=%u host_range=%u..%u "
			     "spirv=0x%08x pc=0x%x reason=%s %s\n",
			     static_cast<uint32_t>(stage), wave.guest_wave_size, static_cast<uint32_t>(wave.proof), requested,
			     gctx->subgroup_size, gctx->compute_wave_vulkan_state.min_subgroup_size,
			     gctx->compute_wave_vulkan_state.max_subgroup_size, spirv_version, wave.refusal_pc, reason, detail.c_str());
		}
		return selection;
	};
	const auto vertex_mapping = select_native(vs_input_info->native_wave, vs_input_info->required_subgroup_size,
	                                          VK_SHADER_STAGE_VERTEX_BIT, vertex_ops, vs_shader.At(1),
	                                          ShaderVertexNggFrontRefusal(*vs_input_info));
	ShaderNativeSubgroupSelection fragment_mapping;
	if (has_fragment_stage && !host_pixel_shader)
	{
		fragment_mapping = select_native(ps_input_info->native_wave, ps_input_info->required_subgroup_size,
		                                 VK_SHADER_STAGE_FRAGMENT_BIT, fragment_ops, ps_shader.At(1), String8());
	}
	create_info.codeSize = static_cast<size_t>(vs_shader.Size()) * 4;
	create_info.pCode    = vs_shader.GetDataConst();
	vkCreateShaderModule(gctx->device, &create_info, nullptr, &vert_shader_module);
	if (has_fragment_stage)
	{
		create_info.codeSize = static_cast<size_t>(ps_shader.Size()) * 4;
		create_info.pCode    = ps_shader.GetDataConst();
		vkCreateShaderModule(gctx->device, &create_info, nullptr, &frag_shader_module);
	}

	if (vert_shader_module == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: vert_shader_module == nullptr condition ignored (continuing)\n"); }
	if (has_fragment_stage && frag_shader_module == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: has_fragment_stage && frag_shader_module == nullptr condition ignored (continuing)\n"); }

	const VkSpecializationMapEntry program_window_spec_map {0u, 0u, sizeof(VkBool32)};
	const VkBool32                 program_window_spec_true = VK_TRUE;
	VkSpecializationInfo           program_window_spec_info {};
	program_window_spec_info.mapEntryCount = 1u;
	program_window_spec_info.pMapEntries   = &program_window_spec_map;
	program_window_spec_info.dataSize      = sizeof(program_window_spec_true);
	program_window_spec_info.pData         = &program_window_spec_true;

	VkPipelineShaderStageCreateInfo vert_shader_stage_info {};
	vert_shader_stage_info.sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	vert_shader_stage_info.pNext               = nullptr;
	vert_shader_stage_info.flags               = 0;
	vert_shader_stage_info.stage               = VK_SHADER_STAGE_VERTEX_BIT;
	vert_shader_stage_info.module              = vert_shader_module;
	vert_shader_stage_info.pName               = "main";
	vert_shader_stage_info.pSpecializationInfo = static_params->vs_program_window_covers ? &program_window_spec_info : nullptr;

	VkPipelineShaderStageCreateInfo frag_shader_stage_info {};
	frag_shader_stage_info.sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	frag_shader_stage_info.pNext               = nullptr;
	frag_shader_stage_info.flags               = 0;
	frag_shader_stage_info.stage               = VK_SHADER_STAGE_FRAGMENT_BIT;
	frag_shader_stage_info.module              = frag_shader_module;
	frag_shader_stage_info.pName               = "main";
	frag_shader_stage_info.pSpecializationInfo =
	    (has_fragment_stage && !host_pixel_shader && static_params->ps_program_window_covers) ? &program_window_spec_info : nullptr;

	VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT vert_required_subgroup_size {};
	VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT frag_required_subgroup_size {};
	if (vertex_ops != 0u)
	{
		EXIT_IF(!ShaderAttachNativeSubgroup(gctx->compute_wave_vulkan_state, vertex_mapping, &vert_shader_stage_info,
		                                    &vert_required_subgroup_size));
	}
	if (fragment_ops != 0u && !host_pixel_shader)
	{
		EXIT_IF(!ShaderAttachNativeSubgroup(gctx->compute_wave_vulkan_state, fragment_mapping, &frag_shader_stage_info,
		                                    &frag_required_subgroup_size));
	}

	VkPipelineShaderStageCreateInfo shader_stages[3] = {vert_shader_stage_info, frag_shader_stage_info};
	uint32_t shader_stage_count = has_fragment_stage ? 2u : 1u;
	if (!geometry_shader.IsEmpty())
	{
		create_info.codeSize = static_cast<size_t>(geometry_shader.Size()) * sizeof(uint32_t);
		create_info.pCode = geometry_shader.GetDataConst();
		EXIT_IF(vkCreateShaderModule(gctx->device, &create_info, nullptr, &geometry_shader_module) != VK_SUCCESS);
		auto& stage = shader_stages[shader_stage_count++];
		stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stage.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
		stage.module = geometry_shader_module;
		stage.pName = "main";
	}


	VulkanVertexInputLayout input_layout {};
	if (!VulkanBuildVertexInputLayout(*vs_input_info, &input_layout))
	{
		const bool log_vil_failure = VertexInputLayoutLogEnabled() &&
		                             g_vertex_input_layout_log_count.fetch_add(1, std::memory_order_relaxed) < 32u;
		if (log_vil_failure)
		{
			if (FILE* f = fopen("/tmp/kyty_vil.log", "a"))
			{
				// Decoded counts are reported as-is; the fixed arrays bound the traversal.
				const int buffer_count   = std::min(vs_input_info->buffers_num, ShaderVertexInputInfo::RES_MAX);
				const int resource_count = std::min(vs_input_info->resources_num, ShaderVertexInputInfo::RES_MAX);
				fprintf(f, "VIL FAIL: resources=%d buffers=%d\n", vs_input_info->resources_num, vs_input_info->buffers_num);
				for (int bi = 0; bi < buffer_count; bi++)
				{
					const auto& b = vs_input_info->buffers[bi];
					fprintf(f, "  buf[%d] addr=0x%llx stride=%u records=%u attr_num=%d\n", bi, (unsigned long long)b.addr, b.stride,
					        b.num_records, b.attr_num);
					for (int ai = 0; ai < b.attr_num && ai < ShaderVertexInputBuffer::ATTR_MAX; ai++)
					{
						fprintf(f, "    attr[%d] resource=%d offset=%u\n", ai, b.attr_indices[ai], b.attr_offsets[ai]);
					}
				}
				for (int ri = 0; ri < resource_count; ri++)
				{
					const auto& r = vs_input_info->resources[ri];
					fprintf(f,
					        "  res[%d] fields=%08x,%08x,%08x,%08x format=%u dfmt=%u nfmt=%u records=%llu stride=%u addtid=%d swizzle=%d "
					        "dst=%d/%d dsel=%u,%u,%u,%u\n",
					        ri, r.fields[0], r.fields[1], r.fields[2], r.fields[3], (unsigned)r.Format(), (unsigned)r.Dfmt(), (unsigned)r.Nfmt(),
					        (unsigned long long)r.NumRecords(), (unsigned)r.Stride(), r.AddTid() ? 1 : 0, r.SwizzleEnabled() ? 1 : 0,
					        vs_input_info->resources_dst[ri].register_start, vs_input_info->resources_dst[ri].registers_num, r.DstSelX(), r.DstSelY(),
					        r.DstSelZ(), r.DstSelW());
				}
				fclose(f);
			}
		}
		EXIT("unsupported vertex input layout: resources=%d buffers=%d\n", vs_input_info->resources_num,
		     vs_input_info->buffers_num);
	}

	VkPipelineVertexInputStateCreateInfo vertex_input_info {};
	vertex_input_info.sType                           = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertex_input_info.pNext                           = nullptr;
	vertex_input_info.flags                           = 0;
	vertex_input_info.vertexBindingDescriptionCount   = input_layout.binding_count;
	vertex_input_info.pVertexBindingDescriptions      = input_layout.bindings;
	vertex_input_info.vertexAttributeDescriptionCount = input_layout.attribute_count;
	vertex_input_info.pVertexAttributeDescriptions    = input_layout.attributes;

	VkPipelineInputAssemblyStateCreateInfo input_assembly {};
	input_assembly.sType                  = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	input_assembly.pNext                  = nullptr;
	input_assembly.flags                  = 0;
	input_assembly.topology               = static_params->topology;
	input_assembly.primitiveRestartEnable = VK_FALSE;

	const bool unrestricted = g_render_ctx->GetGraphicCtx()->depth_range_unrestricted_supported;

	VkViewport viewport {};
	VkRect2D   scissor {};

	if (!dynamic_params->vk_dynamic_state_viewport)
	{
		const auto depth_range = State::ResolveViewportDepth(dynamic_params->viewport_scale[2], dynamic_params->viewport_offset[2],
		                                                     static_params->dx_clip_space, unrestricted,
		                                                     dynamic_params->viewport_depth_clamp[0],
		                                                     dynamic_params->viewport_depth_clamp[1]);
		const auto xy          = State::ResolveViewportXy(dynamic_params->viewport_scale[0], dynamic_params->viewport_offset[0],
		                                                  dynamic_params->viewport_scale[1], dynamic_params->viewport_offset[1]);
		viewport.x             = xy.x;
		viewport.y             = xy.y;
		viewport.width         = xy.width;
		viewport.height        = xy.height;
		viewport.minDepth      = depth_range.min_depth;
		viewport.maxDepth      = depth_range.max_depth;
	}

	if (!dynamic_params->vk_dynamic_state_scissor)
	{
		scissor.offset = {dynamic_params->scissor_ltrb[0], dynamic_params->scissor_ltrb[1]};
		scissor.extent = {static_cast<uint32_t>(dynamic_params->scissor_ltrb[2] - dynamic_params->scissor_ltrb[0]),
		                  static_cast<uint32_t>(dynamic_params->scissor_ltrb[3] - dynamic_params->scissor_ltrb[1])};
	}

	const bool depth_clip_control_supported = g_render_ctx->GetGraphicCtx()->depth_clip_control_supported;
	if (!static_params->dx_clip_space && !depth_clip_control_supported) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !static_params->dx_clip_space && !depth_clip_control_supported condition ignored (continuing)\n"); }

	VkPipelineViewportDepthClipControlCreateInfoEXT depth_clip_control {};
	depth_clip_control.sType            = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT;
	depth_clip_control.pNext            = nullptr;
	depth_clip_control.negativeOneToOne = (static_params->dx_clip_space ? VK_FALSE : VK_TRUE);

	VkPipelineViewportStateCreateInfo viewport_state {};
	viewport_state.sType         = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewport_state.pNext         = (depth_clip_control_supported ? &depth_clip_control : nullptr);
	viewport_state.flags         = 0;
	viewport_state.viewportCount = 1;
	viewport_state.pViewports    = (dynamic_params->vk_dynamic_state_viewport ? nullptr : &viewport);
	viewport_state.scissorCount  = 1;
	viewport_state.pScissors     = (dynamic_params->vk_dynamic_state_scissor ? nullptr : &scissor);

	VkCullModeFlags cull_mode = VK_CULL_MODE_NONE;
	cull_mode |= (static_params->cull_back ? VK_CULL_MODE_BACK_BIT : 0u);
	cull_mode |= (static_params->cull_front ? VK_CULL_MODE_FRONT_BIT : 0u);

	// Diagnostic A/B only, never acceptance: KYTY_AB_NO_CULL=1 removes face culling for every pipeline.
	static const bool ab_no_cull = [] { const char* v = std::getenv("KYTY_AB_NO_CULL"); return v != nullptr && v[0] == '1'; }();
	if (ab_no_cull) { cull_mode = VK_CULL_MODE_NONE; }

	VkFrontFace front_face = (static_params->face ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);

	const bool depth_clip_supported = g_render_ctx->GetGraphicCtx()->depth_clip_enable_supported;

	VkPipelineRasterizationDepthClipStateCreateInfoEXT clip_ext {};
	clip_ext.sType           = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
	clip_ext.pNext           = nullptr;
	clip_ext.flags           = 0;
	clip_ext.depthClipEnable = (static_params->depth_clip_enable ? VK_TRUE : VK_FALSE);
	// Diagnostic A/B only, never acceptance: KYTY_AB_NO_DEPTH_CLIP=1 clamps instead of clipping depth for every pipeline.
	static const bool ab_no_depth_clip = [] { const char* v = std::getenv("KYTY_AB_NO_DEPTH_CLIP"); return v != nullptr && v[0] == '1'; }();
	if (ab_no_depth_clip) { clip_ext.depthClipEnable = VK_FALSE; }

	VkPipelineRasterizationStateCreateInfo rasterizer {};
	rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterizer.pNext                   = (depth_clip_supported ? &clip_ext : nullptr);
	rasterizer.flags                   = 0;
	rasterizer.depthClampEnable        = (static_params->depth_clamp_enable || ab_no_depth_clip ? VK_TRUE : VK_FALSE);
	rasterizer.rasterizerDiscardEnable = VK_FALSE;
	rasterizer.polygonMode             = VK_POLYGON_MODE_FILL;
	rasterizer.cullMode                = cull_mode;
	rasterizer.frontFace               = front_face;
	rasterizer.depthBiasEnable         = static_params->depth_bias_enable ? VK_TRUE : VK_FALSE;
	rasterizer.depthBiasConstantFactor = dynamic_params->depth_bias_constant_factor;
	rasterizer.depthBiasClamp          = dynamic_params->depth_bias_clamp;
	rasterizer.depthBiasSlopeFactor    = dynamic_params->depth_bias_slope_factor;
	rasterizer.lineWidth               = dynamic_params->line_width;

	VkPipelineMultisampleStateCreateInfo multisampling {};
	multisampling.sType                 = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisampling.pNext                 = nullptr;
	multisampling.flags                 = 0;
	multisampling.sampleShadingEnable   = static_params->sample_shading_enable ? VK_TRUE : VK_FALSE;
	multisampling.rasterizationSamples  = static_params->rasterization_samples;
	multisampling.minSampleShading      = 1.0f;
	multisampling.pSampleMask           = nullptr;
	multisampling.alphaToCoverageEnable = VK_FALSE;
	multisampling.alphaToOneEnable      = VK_FALSE;

	VkSampleLocationEXT sample_location_values[kVulkanSampleLocationMaxCount] = {};
	VkSampleLocationsInfoEXT sample_location_info {};
	VkPipelineSampleLocationsStateCreateInfoEXT sample_location_pipeline_state {};
	if (VulkanSampleLocationsEnabled(static_params->sample_locations))
	{
		if (!VulkanSampleLocationsPopulateInfo(static_params->sample_locations, sample_location_values,
		                                                       &sample_location_info)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !VulkanSampleLocationsPopulateInfo(static_params->sample_locations, sample_locat condition ignored (continuing)\n"); }
		sample_location_pipeline_state.sType                 = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
		sample_location_pipeline_state.sampleLocationsEnable = VK_TRUE;
		sample_location_pipeline_state.sampleLocationsInfo   = sample_location_info;
		multisampling.pNext                                  = &sample_location_pipeline_state;
	}

	// CB_TARGET_MASK: 4 bits per MRT (RGBA). One blend attachment per active target.
	EXIT_IF(static_params->color_targets_num > 8u);
	VkPipelineColorBlendAttachmentState color_blend_attachments[8] {};
	VkBool32                            color_write_enables[8] {};
	for (uint32_t rt = 0; rt < static_params->color_targets_num; rt++)
	{
		const uint32_t        nibble           = static_params->color_mask[rt] & 0xFu;
		VkColorComponentFlags color_write_mask = 0;
		if ((nibble & 0x1u) != 0)
		{
			color_write_mask |= static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_R_BIT);
		}
		if ((nibble & 0x2u) != 0)
		{
			color_write_mask |= static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_G_BIT);
		}
		if ((nibble & 0x4u) != 0)
		{
			color_write_mask |= static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_B_BIT);
		}
		if ((nibble & 0x8u) != 0)
		{
			color_write_mask |= static_cast<VkColorComponentFlags>(VK_COLOR_COMPONENT_A_BIT);
		}

		auto& att               = color_blend_attachments[rt];
		att.colorWriteMask      = color_write_mask;
		att.blendEnable         = VulkanResolveColorAttachmentBlendEnable(static_params->blend_enable[rt], static_params->blend_bypass[rt]);
		const auto color_blend  = get_blend_factors(static_params->color_srcblend[rt], static_params->color_destblend[rt]);
		const auto alpha_blend  = (static_params->separate_alpha_blend[rt]
		                               ? get_blend_factors(static_params->alpha_srcblend[rt], static_params->alpha_destblend[rt])
		                               : color_blend);
		att.srcColorBlendFactor = color_blend.src;
		att.dstColorBlendFactor = color_blend.dst;
		att.colorBlendOp        = get_blend_op(static_params->color_comb_fcn[rt]);
		att.srcAlphaBlendFactor = alpha_blend.src;
		att.dstAlphaBlendFactor = alpha_blend.dst;
		att.alphaBlendOp        = (static_params->separate_alpha_blend[rt] ? get_blend_op(static_params->alpha_comb_fcn[rt]) : att.colorBlendOp);
		color_write_enables[rt] = (pipeline->dynamic_params->color_write_enable ? VK_TRUE : VK_FALSE);
	}

	bool cwe_supported = g_render_ctx->GetGraphicCtx()->color_write_enable_supported;

	VkPipelineColorWriteCreateInfoEXT color_write {};
	color_write.sType              = VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT;
	color_write.pNext              = nullptr;
	color_write.attachmentCount    = static_params->color_targets_num;
	color_write.pColorWriteEnables = color_write_enables;

	// Without VK_EXT_color_write_enable (MoltenVK) fold the enable bit into the
	// attachment's write mask instead of chaining the extension struct.
	if (!cwe_supported && !pipeline->dynamic_params->color_write_enable)
	{
		for (uint32_t rt = 0; rt < static_params->color_targets_num; rt++)
		{
			color_blend_attachments[rt].colorWriteMask = 0;
		}
	}

	// A dual-source variant writes MRT1 as Location 0 Index 1, so only Location 0 is a fragment output location.
	const uint32_t secondary_output_mask = ps_input_info->dual_source_blend ? 1u : 0u;
	uint32_t       fragment_output_mask  = has_fragment_stage ? 1u : 0u;
	for (uint32_t rt = 1u; rt < 8u; ++rt)
	{
		if (ps_input_info->target_output_mode[rt] != 0u && !(secondary_output_mask != 0u && rt == 1u)) { fragment_output_mask |= 1u << rt; }
	}
	const auto blend_admission = VulkanValidateBlendAttachments(gctx->blend_capabilities, color_blend_attachments,
	                                                            static_params->color_targets_num, secondary_output_mask, fragment_output_mask);
	if (blend_admission != VulkanBlendAdmission::Supported)
	{
		EXIT("unsupported graphics blend state: reason=%u targets=%u independent_enabled=%u dual_source_enabled=%u "
		     "max_targets=%u max_dual_source_targets=%u secondary_outputs=%u\n",
		     static_cast<uint32_t>(blend_admission), static_params->color_targets_num,
		     gctx->blend_capabilities.enabled.independent_blend, gctx->blend_capabilities.enabled.dual_source_blend,
		     gctx->blend_capabilities.max_color_attachments, gctx->blend_capabilities.max_dual_source_attachments,
		     secondary_output_mask);
	}

	VkPipelineColorBlendStateCreateInfo color_blending {};
	color_blending.sType           = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	color_blending.pNext           = (cwe_supported ? &color_write : nullptr);
	color_blending.flags           = 0;
	color_blending.logicOpEnable   = VK_FALSE;
	color_blending.logicOp         = VK_LOGIC_OP_COPY;
	color_blending.attachmentCount = static_params->color_targets_num;
	color_blending.pAttachments    = color_blend_attachments;
	if (!dynamic_params->vk_dynamic_state_blend_constants)
	{
		color_blending.blendConstants[0] = dynamic_params->blend_color_red;
		color_blending.blendConstants[1] = dynamic_params->blend_color_green;
		color_blending.blendConstants[2] = dynamic_params->blend_color_blue;
		color_blending.blendConstants[3] = dynamic_params->blend_color_alpha;
	}

	VkDescriptorSetLayout set_layouts[4]  = {};
	uint32_t              set_layouts_num = 0;

	VkPushConstantRange push_constant_info[3];
	uint32_t            push_constant_info_num = 0;

	CreateLayout(set_layouts, &set_layouts_num, push_constant_info, &push_constant_info_num, vs_input_info->bind,
	             /*additional_params->vs_bind,*/ VK_SHADER_STAGE_VERTEX_BIT, DescriptorCache::Stage::Vertex);
	if (!host_pixel_shader)
	{
		CreateLayout(set_layouts, &set_layouts_num, push_constant_info, &push_constant_info_num, ps_input_info->bind,
		             /*additional_params->ps_bind,*/ VK_SHADER_STAGE_FRAGMENT_BIT, DescriptorCache::Stage::Pixel);
	}
	if (transport_layout != VK_NULL_HANDLE)
	{
		// The host capture and resolve shaders read only the transport set, at
		// index two; missing guest sets stay as empty layouts.
		while (set_layouts_num < 2u)
		{
			set_layouts[set_layouts_num++] = EmptyDescriptorSetLayout(gctx->device);
		}
		EXIT_IF(set_layouts_num != 2u);
		set_layouts[set_layouts_num++] = transport_layout;
		// The capture and resolve parameters take the pixel-stage slot after the
		// guest vertex stage's user data, so both blocks stay live in one draw.
		push_constant_info[push_constant_info_num].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		push_constant_info[push_constant_info_num].offset     = ps_input_info->bind.push_constant_offset;
		push_constant_info[push_constant_info_num].size       = FragmentTransport::KERNEL_PARAMETER_BYTES;
		push_constant_info_num++;
	}
	if (transport_layout == VK_NULL_HANDLE && (vs_input_info->clip_probe.enabled || ps_input_info->input0_probe.enabled))
	{
		const uint32_t descriptor_set = vs_input_info->clip_probe.enabled ? vs_input_info->clip_probe_descriptor_set
		                                                               : ps_input_info->input0_probe_descriptor_set;
		EXIT_IF((vs_input_info->clip_probe.enabled &&
		         (!vs_input_info->clip_probe.draw_scoped || vs_input_info->clip_probe_descriptor_set != descriptor_set)) ||
		        (ps_input_info->input0_probe.enabled &&
		         (!ps_input_info->input0_probe.draw_scoped || ps_input_info->input0_probe_descriptor_set != descriptor_set)) ||
		        descriptor_set == kVertexClipProbeInvalidDescriptorSet || descriptor_set != set_layouts_num || set_layouts_num >= 3u);
		auto* vertex_clip_probe = g_render_ctx->GetVertexClipProbeRenderer();
		EXIT_IF(vertex_clip_probe == nullptr || vertex_clip_probe->GetDescriptorSetLayout() == VK_NULL_HANDLE);
		set_layouts[set_layouts_num++] = vertex_clip_probe->GetDescriptorSetLayout();
	}
	if (vs_input_info->bind.bindless_heap.used || (!host_pixel_shader && ps_input_info->bind.bindless_heap.used))
	{
		while (set_layouts_num < 3u)
		{
			set_layouts[set_layouts_num++] = EmptyDescriptorSetLayout(gctx->device);
		}
		EXIT_IF(set_layouts_num != 3u);
		set_layouts[set_layouts_num++] = g_render_ctx->GetBindlessHeapCache()->GetDescriptorSetLayout();
	}

	VkPipelineLayoutCreateInfo pipeline_layout_info {};
	pipeline_layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipeline_layout_info.pNext                  = nullptr;
	pipeline_layout_info.flags                  = 0;
	pipeline_layout_info.setLayoutCount         = set_layouts_num;
	pipeline_layout_info.pSetLayouts            = (set_layouts_num > 0 ? set_layouts : nullptr);
	pipeline_layout_info.pushConstantRangeCount = push_constant_info_num;
	pipeline_layout_info.pPushConstantRanges    = push_constant_info_num > 0 ? push_constant_info : nullptr;

	EXIT_IF(pipeline->pipeline_layout != nullptr);

	const ShaderBindResources* descriptor_stages[] = {&vs_input_info->bind, &ps_input_info->bind};
	// Declared color Output variables, including a dual-source Index 1 secondary.
	// maxFragmentCombinedOutputResources is not a Location count.
	uint32_t fragment_outputs = 1;
	for (uint32_t rt = 1; rt < 8; ++rt)
	{
		fragment_outputs += ps_input_info->target_output_mode[rt] != 0 ? 1u : 0u;
	}
	ValidatePipelineDescriptorLimits(gctx, descriptor_stages, 2,
	                                 vs_input_info->clip_probe.enabled || ps_input_info->input0_probe.enabled,
	                                 static_params->color_targets_num, fragment_outputs);
	const auto layout_result = vkCreatePipelineLayout(gctx->device, &pipeline_layout_info, nullptr, &pipeline->pipeline_layout);
	if (layout_result != VK_SUCCESS || pipeline->pipeline_layout == VK_NULL_HANDLE)
	{
		EXIT("graphics pipeline layout creation failed: VkResult=%d\n", static_cast<int>(layout_result));
	}

	VkPipelineDepthStencilStateCreateInfo depth_stencil_info {};
	depth_stencil_info.sType                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depth_stencil_info.pNext                 = nullptr;
	depth_stencil_info.flags                 = 0;
	depth_stencil_info.depthTestEnable       = (static_params->depth_test_enable ? VK_TRUE : VK_FALSE);
	depth_stencil_info.depthWriteEnable      = (static_params->depth_write_enable ? VK_TRUE : VK_FALSE);
	depth_stencil_info.depthCompareOp        = static_params->depth_compare_op;
	depth_stencil_info.depthBoundsTestEnable = (static_params->depth_bounds_test_enable ? VK_TRUE : VK_FALSE);
	depth_stencil_info.stencilTestEnable     = (static_params->stencil_test_enable ? VK_TRUE : VK_FALSE);
	depth_stencil_info.front.failOp          = static_params->stencil_front.failOp;
	depth_stencil_info.front.passOp          = static_params->stencil_front.passOp;
	depth_stencil_info.front.depthFailOp     = static_params->stencil_front.depthFailOp;
	depth_stencil_info.front.compareOp       = static_params->stencil_front.compareOp;
	depth_stencil_info.front.compareMask     = dynamic_params->stencil_front.compareMask;
	depth_stencil_info.front.writeMask       = dynamic_params->stencil_front.writeMask;
	depth_stencil_info.front.reference       = dynamic_params->stencil_front.reference;
	depth_stencil_info.back.failOp           = static_params->stencil_back.failOp;
	depth_stencil_info.back.passOp           = static_params->stencil_back.passOp;
	depth_stencil_info.back.depthFailOp      = static_params->stencil_back.depthFailOp;
	depth_stencil_info.back.compareOp        = static_params->stencil_back.compareOp;
	depth_stencil_info.back.compareMask      = dynamic_params->stencil_back.compareMask;
	depth_stencil_info.back.writeMask        = dynamic_params->stencil_back.writeMask;
	depth_stencil_info.back.reference        = dynamic_params->stencil_back.reference;
	depth_stencil_info.minDepthBounds        = static_params->depth_min_bounds;
	depth_stencil_info.maxDepthBounds        = static_params->depth_max_bounds;

	VkDynamicState dynamic_states[11]   = {};
	uint32_t       dynamic_states_count = 0;
	if (dynamic_params->vk_dynamic_state_line_width)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_LINE_WIDTH;
	}
	if (dynamic_params->vk_dynamic_state_stencil_compare_mask)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
	}
	if (dynamic_params->vk_dynamic_state_stencil_reference)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
	}
	if (dynamic_params->vk_dynamic_state_stencil_write_mask)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
	}
	if (dynamic_params->vk_dynamic_state_color_write_enable_ext && cwe_supported)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT;
	}
	if (dynamic_params->vk_dynamic_state_viewport)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_VIEWPORT;
	}
	if (dynamic_params->vk_dynamic_state_scissor)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_SCISSOR;
	}
	if (dynamic_params->vk_dynamic_state_blend_constants)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
	}
	if (dynamic_params->vk_dynamic_state_depth_bias)
	{
		dynamic_states[dynamic_states_count++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
	}

	VkPipelineDynamicStateCreateInfo dynamic_state {};
	dynamic_state.sType             = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamic_state.pNext             = nullptr;
	dynamic_state.flags             = 0;
	dynamic_state.dynamicStateCount = dynamic_states_count;
	dynamic_state.pDynamicStates    = dynamic_states;

	VkGraphicsPipelineCreateInfo pipeline_info {};
	pipeline_info.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
	VkPipelineCreationFeedback           feedback {};
	VkPipelineCreationFeedbackCreateInfo feedback_info {};
	feedback_info.sType               = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO;
	feedback_info.pPipelineCreationFeedback = &feedback;
	pipeline_info.pNext               = &feedback_info;
	pipeline_info.flags               = 0;
	pipeline_info.stageCount          = shader_stage_count;
	pipeline_info.pStages             = shader_stages;
	pipeline_info.pVertexInputState   = &vertex_input_info;
	pipeline_info.pInputAssemblyState = &input_assembly;
	pipeline_info.pTessellationState  = nullptr;
	pipeline_info.pViewportState      = &viewport_state;
	pipeline_info.pRasterizationState = &rasterizer;
	pipeline_info.pMultisampleState   = &multisampling;
	pipeline_info.pDepthStencilState  = (static_params->with_depth ? &depth_stencil_info : nullptr);
	pipeline_info.pColorBlendState    = &color_blending;
	pipeline_info.pDynamicState       = &dynamic_state;
	pipeline_info.layout              = pipeline->pipeline_layout;
	pipeline_info.renderPass          = render_pass;
	pipeline_info.subpass             = 0;
	pipeline_info.basePipelineHandle  = nullptr;
	pipeline_info.basePipelineIndex   = -1;

	EXIT_IF(pipeline->pipeline != nullptr);

	const auto     vk_create_start = DebugStatsClock::now();
	std::shared_lock cache_access(PipelineCacheAccess());
	const VkResult create_result =
	    vkCreateGraphicsPipelines(gctx->device, gctx->pipeline_cache, 1, &pipeline_info, nullptr, &pipeline->pipeline);
	PipelineCacheStoreRecordCreation(create_result, feedback);
	const auto vk_create_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - vk_create_start).count();
	DebugStatsRecordVkPipelineCreate(DebugStatsPipelineKind::Graphics, static_cast<uint64_t>(vk_create_ns));

	if (pipeline->pipeline == nullptr || create_result != VK_SUCCESS)
	{
		static const char* cached_dump_dir = nullptr;
		static bool        cached_dump_checked = false;
		if (!cached_dump_checked)
		{
			cached_dump_dir = std::getenv("KYTY_PIPELINE_FAIL_DUMP");
			cached_dump_checked = true;
		}
		if (const char* dump_dir = cached_dump_dir)
		{
			if (dump_dir[0] != '\0')
			{
				const auto write_spv = [&](const char* name, const Vector<uint32_t>& words) {
					const auto status = DiagnosticDumpProcessWriter().Write(dump_dir, name, words.IsEmpty() ? nullptr : words.GetDataConst(),
					                                                        static_cast<size_t>(words.Size()) * sizeof(uint32_t));
					KYTY_LOG_DEBUG("KYTY_PIPELINE_FAIL_DUMP %s words=%u status=%s\n", name, static_cast<unsigned>(words.Size()),
					               DiagnosticDumpStatusName(status));
				};
				write_spv("fail_vs.spv", vs_shader);
				write_spv("fail_ps.spv", ps_shader);
				KYTY_LOG_DEBUG(
				             "KYTY_PIPELINE_FAIL_DUMP result=%d vs_words=%u ps_words=%u stages=%u color_targets=%u depth=%d\n",
				             static_cast<int>(create_result), static_cast<unsigned>(vs_shader.Size()),
				             static_cast<unsigned>(ps_shader.Size()), has_fragment_stage ? 2u : 1u,
				             static_params->color_targets_num, static_params->with_depth ? 1 : 0);
			}
		}
		EXIT("vkCreateGraphicsPipelines failed: result=%d pipeline=%p\n", static_cast<int>(create_result),
		     static_cast<void*>(pipeline->pipeline));
	}

	if (frag_shader_module != nullptr)
	{
		vkDestroyShaderModule(gctx->device, frag_shader_module, nullptr);
	}
	vkDestroyShaderModule(gctx->device, vert_shader_module, nullptr);
	if (geometry_shader_module != VK_NULL_HANDLE) { vkDestroyShaderModule(gctx->device, geometry_shader_module, nullptr); }

	return pipeline;
}

// The Vulkan inputs of one compute pipeline, decided on the dispatching thread.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static ComputePipelineRecipe BuildComputePipelineRecipe(const ShaderComputeInputInfo* input_info, const Vector<uint32_t>& cs_shader)
{
	auto* gctx = g_render_ctx->GetGraphicCtx();

	EXIT_IF(gctx == nullptr);

	const auto subgroup_check = ShaderCheckSubgroupModule(cs_shader.GetDataConst(), cs_shader.Size(),
	                                                       VK_SHADER_STAGE_COMPUTE_BIT, gctx->subgroup_stages,
	                                                       gctx->subgroup_operations, gctx->compute_wave_vulkan_state,
	                                                       gctx->shader_maximal_reconvergence_enabled);
	if (!subgroup_check.supported)
	{
		EXIT("subgroup-module admission stage=compute word=%zu required_ops=0x%x reason=%s\n",
		     subgroup_check.word, subgroup_check.required_operations, subgroup_check.reason);
	}

	VkPipelineShaderStageCreateInfo comp_shader_stage_info {};
	comp_shader_stage_info.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	comp_shader_stage_info.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT required_subgroup_size {};
	if (input_info->native_wave_sensitive)
	{
		// A split guest wave identifies its parts by SubgroupId, so it always requires the exact width.
		const bool split = input_info->wave_layout.strategy == ShaderComputeWaveStrategy::Split64On32;
		if (split ? (input_info->wave_layout.guest_wave_size != 64u && input_info->wave_layout.guest_wave_size != 32u) ||
		                input_info->required_subgroup_size != input_info->wave_layout.native_subgroup_size
		          : input_info->required_subgroup_size != 32u || input_info->wave_layout.strategy != ShaderComputeWaveStrategy::Native ||
		                input_info->wave_layout.guest_wave_size != 32u)
		{
			EXIT("native-wave compute sensitivity has inconsistent guest-width metadata\n");
		}
		bool require_size = split;
		if (!split)
		{
			const auto selection = ShaderSelectNativeSubgroup(gctx->compute_wave_vulkan_state, VK_SHADER_STAGE_COMPUTE_BIT,
			                                                   gctx->subgroup_size, input_info->required_subgroup_size,
			                                                   false, false, cs_shader.At(1) >= 0x00010600u);
			if (!selection.supported)
			{
				EXIT("native-wave compute shader requires exact subgroup width 32, unavailable from the default width or enabled compute subgroup-size control\n");
			}
			require_size = selection.require_size;
		}
		auto native_layout = input_info->wave_layout;
		native_layout.native_subgroup_size = input_info->required_subgroup_size;
		const auto capabilities = ShaderComputeWaveVulkanBuildCapabilities(gctx->compute_wave_vulkan_state);
		if (!ShaderComputeWaveVulkanAttachRequiredSubgroupSize(native_layout, capabilities, &comp_shader_stage_info,
		                                                     &required_subgroup_size, require_size, cs_shader.At(1)))
		{
			EXIT("native-wave compute layout lacks full subgroups or exceeds exact-width workgroup limits\n");
		}
	} else if (input_info->required_subgroup_size != 0u)
	{
		EXIT("compute subgroup-size metadata requires a native-wave sensitivity proof\n");
	}

	const auto&                bind                 = input_info->bind;
	const ShaderBindResources* descriptor_stages[] = {&bind};
	ValidatePipelineDescriptorLimits(gctx, descriptor_stages, 1, false);

	VkPhysicalDeviceProperties properties {};
	vkGetPhysicalDeviceProperties(gctx->physical_device, &properties);

	ComputePipelineRecipe recipe;
	recipe.vendor_id              = properties.vendorID;
	recipe.device_id              = properties.deviceID;
	recipe.stage_flags            = comp_shader_stage_info.flags;
	recipe.required_subgroup_size = comp_shader_stage_info.pNext == &required_subgroup_size ? required_subgroup_size.requiredSubgroupSize : 0u;
	if (bind.push_constant_size != 0 && !bind.vsharp_uniform_buffer)
	{
		recipe.push_constant_offset = bind.push_constant_offset;
		recipe.push_constant_size   = bind.push_constant_size;
	}
	recipe.has_set_layout   = ShaderBindRequiresDescriptorSet(bind);
	recipe.has_bindless_set = bind.bindless_heap.used;
	EXIT_IF(recipe.has_set_layout && bind.push_constant_size == 0);
	EXIT_IF(recipe.has_set_layout && bind.descriptor_set_slot != 0);
	EXIT_IF(recipe.has_bindless_set && bind.bindless_heap.descriptor_set_slot != 1u);
	EXIT_IF(recipe.has_set_layout && !ShaderBuildDescriptorLayoutPlan(bind, &recipe.plan));
	recipe.spirv.assign(cs_shader.GetDataConst(), cs_shader.GetDataConst() + cs_shader.Size());
	return recipe;
}

// Creates the pipeline a recipe describes. Any thread may call it: it uses only
// the device, the shared pipeline cache and the locked descriptor-layout cache.
static VkResult CreateComputePipelineFromRecipe(GraphicContext* gctx, const ComputePipelineRecipe& recipe, VkPipelineLayout* layout,
                                                VkPipeline* pipeline)
{
	VkShaderModuleCreateInfo create_info {};
	create_info.sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	create_info.codeSize = recipe.spirv.size() * sizeof(uint32_t);
	create_info.pCode    = recipe.spirv.data();

	VkShaderModule comp_shader_module = VK_NULL_HANDLE;
	VkResult       result             = vkCreateShaderModule(gctx->device, &create_info, nullptr, &comp_shader_module);
	if (result != VK_SUCCESS)
	{
		return result;
	}

	VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT required_subgroup_size {};
	VkPipelineShaderStageCreateInfo                        comp_shader_stage_info {};
	comp_shader_stage_info.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	comp_shader_stage_info.flags  = recipe.stage_flags;
	comp_shader_stage_info.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
	comp_shader_stage_info.module = comp_shader_module;
	comp_shader_stage_info.pName  = "main";
	if (recipe.required_subgroup_size != 0u)
	{
		required_subgroup_size.sType                = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT;
		required_subgroup_size.requiredSubgroupSize = recipe.required_subgroup_size;
		comp_shader_stage_info.pNext                = &required_subgroup_size;
	}

	VkDescriptorSetLayout set_layouts[2]   = {};
	uint32_t              set_layout_count = 0u;
	if (recipe.has_set_layout)
	{
		set_layouts[0] = g_render_ctx->GetDescriptorCache()->GetDescriptorSetLayout(DescriptorCache::Stage::Compute, recipe.plan);
		set_layout_count = 1u;
	}
	if (recipe.has_bindless_set)
	{
		if (set_layout_count == 0u)
		{
			set_layouts[0] = EmptyDescriptorSetLayout(gctx->device);
		}
		set_layouts[1]   = g_render_ctx->GetBindlessHeapCache()->GetDescriptorSetLayout();
		set_layout_count = 2u;
	}
	const VkPushConstantRange push_constant_info {VK_SHADER_STAGE_COMPUTE_BIT, recipe.push_constant_offset, recipe.push_constant_size};

	VkPipelineLayoutCreateInfo pipeline_layout_info {};
	pipeline_layout_info.sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	pipeline_layout_info.setLayoutCount         = set_layout_count;
	pipeline_layout_info.pSetLayouts            = set_layout_count > 0u ? set_layouts : nullptr;
	pipeline_layout_info.pushConstantRangeCount = recipe.push_constant_size != 0u ? 1u : 0u;
	pipeline_layout_info.pPushConstantRanges    = recipe.push_constant_size != 0u ? &push_constant_info : nullptr;

	const bool layout_missing = (recipe.has_set_layout && set_layouts[0] == VK_NULL_HANDLE) ||
	                            (recipe.has_bindless_set && (set_layouts[0] == VK_NULL_HANDLE || set_layouts[1] == VK_NULL_HANDLE));
	result = layout_missing ? VK_ERROR_INITIALIZATION_FAILED
	                        : vkCreatePipelineLayout(gctx->device, &pipeline_layout_info, nullptr, layout);
	if (result == VK_SUCCESS)
	{
		VkPipelineCreationFeedback           feedback {};
		VkPipelineCreationFeedbackCreateInfo feedback_info {};
		feedback_info.sType                     = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO;
		feedback_info.pPipelineCreationFeedback = &feedback;

		VkComputePipelineCreateInfo info {};
		info.sType             = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		info.pNext             = &feedback_info;
		info.stage             = comp_shader_stage_info;
		info.layout            = *layout;
		info.basePipelineIndex = -1;
		std::shared_lock cache_access(PipelineCacheAccess());
		result                 = vkCreateComputePipelines(gctx->device, gctx->pipeline_cache, 1, &info, nullptr, pipeline);
		PipelineCacheStoreRecordCreation(result, feedback);
	}
	vkDestroyShaderModule(gctx->device, comp_shader_module, nullptr);
	return result;
}

// Background compile of a recipe recorded in an earlier session; the driver
// caches keep the result for the dispatch that needs it.
static bool PrecompileComputePipeline(const ComputePipelineRecipe& recipe)
{
	auto*            gctx     = g_render_ctx->GetGraphicCtx();
	VkPipelineLayout layout   = VK_NULL_HANDLE;
	VkPipeline       pipeline = VK_NULL_HANDLE;
	const auto       result   = CreateComputePipelineFromRecipe(gctx, recipe, &layout, &pipeline);
	if (pipeline != VK_NULL_HANDLE)
	{
		vkDestroyPipeline(gctx->device, pipeline, nullptr);
	}
	if (layout != VK_NULL_HANDLE)
	{
		vkDestroyPipelineLayout(gctx->device, layout, nullptr);
	}
	return result == VK_SUCCESS;
}

static VulkanPipeline* CreatePipelineInternal(const ShaderComputeInputInfo* input_info, const Vector<uint32_t>& cs_shader,
                                              const PipelineStaticParameters* static_params, PipelineDynamicParameters* dynamic_params)
{
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(static_params == nullptr);
	EXIT_IF(dynamic_params == nullptr);

	auto* pipeline           = new VulkanPipeline;
	pipeline->static_params  = static_params;
	pipeline->dynamic_params = dynamic_params;

	auto* gctx = g_render_ctx->GetGraphicCtx();

	EXIT_IF(gctx == nullptr);

	const auto recipe = BuildComputePipelineRecipe(input_info, cs_shader);
	// Without a directory the recipes are neither read nor recorded.
	const auto precompile_directory = Config::ShaderCacheEnabled() ? ComputePipelinePrecompileDirectory() : std::filesystem::path();
	ComputePipelinePrecompileStart(precompile_directory, recipe.vendor_id, recipe.device_id, PrecompileComputePipeline);
	ComputePipelinePrecompileClaim(recipe);

	EXIT_IF(pipeline->pipeline_layout != nullptr);
	EXIT_IF(pipeline->pipeline != nullptr);

	const auto     vk_create_start = DebugStatsClock::now();
	const VkResult create_result   = CreateComputePipelineFromRecipe(gctx, recipe, &pipeline->pipeline_layout, &pipeline->pipeline);
	const auto     vk_create_ns    = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - vk_create_start).count();
	DebugStatsRecordVkPipelineCreate(DebugStatsPipelineKind::Compute, static_cast<uint64_t>(vk_create_ns));

	if (pipeline->pipeline_layout == VK_NULL_HANDLE)
	{
		EXIT("compute pipeline layout creation failed: VkResult=%d\n", static_cast<int>(create_result));
	}
	if (pipeline->pipeline == nullptr || create_result != VK_SUCCESS)
	{
		if (const char* dump_dir = std::getenv("KYTY_PIPELINE_FAIL_DUMP"))
		{
			if (dump_dir[0] != '\0')
			{
				const auto status = DiagnosticDumpProcessWriter().Write(dump_dir, "fail_cs.spv", cs_shader.IsEmpty() ? nullptr : cs_shader.GetDataConst(),
				                                                        static_cast<size_t>(cs_shader.Size()) * sizeof(uint32_t));
				KYTY_LOG_DEBUG("KYTY_PIPELINE_FAIL_DUMP fail_cs.spv words=%u result=%d status=%s\n", static_cast<unsigned>(cs_shader.Size()),
				               static_cast<int>(create_result), DiagnosticDumpStatusName(status));
			}
		}
		EXIT("vkCreateComputePipelines failed: result=%d pipeline=%p\n", static_cast<int>(create_result),
		     static_cast<void*>(pipeline->pipeline));
	}

	return pipeline;
}

bool PipelineStaticParameters::operator==(const PipelineStaticParameters& other) const
{
	// NOLINTNEXTLINE(bugprone-suspicious-memory-comparison,cert-exp42-c,cert-flp37-c)
	return (0 == memcmp(this, &other, sizeof(struct PipelineStaticParameters)));
}

bool PipelineDynamicParameters::operator==(const PipelineDynamicParameters& other) const
{
	EXIT_IF(vk_dynamic_state_line_width != other.vk_dynamic_state_line_width ||
	        vk_dynamic_state_stencil_compare_mask != other.vk_dynamic_state_stencil_compare_mask ||
	        vk_dynamic_state_stencil_write_mask != other.vk_dynamic_state_stencil_write_mask ||
	        vk_dynamic_state_stencil_reference != other.vk_dynamic_state_stencil_reference ||
	        vk_dynamic_state_color_write_enable_ext != other.vk_dynamic_state_color_write_enable_ext ||
	        vk_dynamic_state_viewport != other.vk_dynamic_state_viewport || vk_dynamic_state_scissor != other.vk_dynamic_state_scissor ||
	        vk_dynamic_state_blend_constants != other.vk_dynamic_state_blend_constants ||
	        vk_dynamic_state_depth_bias != other.vk_dynamic_state_depth_bias);

	if (!vk_dynamic_state_line_width)
	{
		if (line_width != other.line_width)
		{
			return false;
		}
	}
	if (!vk_dynamic_state_stencil_compare_mask)
	{
		if (stencil_front.compareMask != other.stencil_front.compareMask || stencil_back.compareMask != other.stencil_back.compareMask)
		{
			return false;
		}
	}
	if (!vk_dynamic_state_stencil_write_mask)
	{
		if (stencil_front.writeMask != other.stencil_front.writeMask || stencil_back.writeMask != other.stencil_back.writeMask)
		{
			return false;
		}
	}
	if (!vk_dynamic_state_stencil_reference)
	{
		if (stencil_front.reference != other.stencil_front.reference || stencil_back.reference != other.stencil_back.reference)
		{
			return false;
		}
	}
	if (!vk_dynamic_state_color_write_enable_ext)
	{
		if (color_write_enable != other.color_write_enable)
		{
			return false;
		}
	}
	if (!vk_dynamic_state_viewport)
	{
		if (viewport_scale[0] != other.viewport_scale[0] || viewport_scale[1] != other.viewport_scale[1] ||
		    viewport_scale[2] != other.viewport_scale[2] || viewport_offset[0] != other.viewport_offset[0] ||
		    viewport_offset[1] != other.viewport_offset[1] || viewport_offset[2] != other.viewport_offset[2] ||
		    viewport_depth_clamp[0] != other.viewport_depth_clamp[0] || viewport_depth_clamp[1] != other.viewport_depth_clamp[1])
		{
			return false;
		}
	}
	if (!vk_dynamic_state_scissor)
	{
		if (scissor_ltrb[0] != other.scissor_ltrb[0] || scissor_ltrb[1] != other.scissor_ltrb[1] ||
		    scissor_ltrb[2] != other.scissor_ltrb[2] || scissor_ltrb[3] != other.scissor_ltrb[3])
		{
			return false;
		}
	}
	if (!vk_dynamic_state_blend_constants)
	{
		if (blend_color_red != other.blend_color_red || blend_color_green != other.blend_color_green ||
		    blend_color_blue != other.blend_color_blue || blend_color_alpha != other.blend_color_alpha)
		{
			return false;
		}
	}
	if (!vk_dynamic_state_depth_bias)
	{
		if (depth_bias_constant_factor != other.depth_bias_constant_factor || depth_bias_clamp != other.depth_bias_clamp ||
		    depth_bias_slope_factor != other.depth_bias_slope_factor)
		{
			return false;
		}
	}
	return true;
}

void PipelineCache::DeletePipelineInternal(uint32_t id)
{
	if (!m_pipelines.IndexValid(id)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_pipelines.IndexValid(id) condition ignored (continuing)\n"); }

	Pipeline& p = m_pipelines[id];
	if (p.pipeline == nullptr)
	{
		return;
	}

	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(p.pipeline->pipeline == nullptr);
	EXIT_IF(p.pipeline->pipeline_layout == nullptr);
	EXIT_IF(p.static_params == nullptr);
	EXIT_IF(p.dynamic_params == nullptr);

	EXIT_IF(p.pipeline->static_params != p.static_params);
	EXIT_IF(p.pipeline->dynamic_params != p.dynamic_params);
	if (!p.lifetime.RequestRetirement())
	{
		return;
	}

	DumpPipeline("delete", id);

	const auto [first, last] = m_pipeline_index.equal_range(PipelineIndexKey(p));
	for (auto it = first; it != last; ++it)
	{
		if (it->second == id)
		{
			m_pipeline_index.erase(it);
			break;
		}
	}

	delete p.static_params;
	delete p.dynamic_params;

	p.static_params  = nullptr;
	p.dynamic_params = nullptr;

	auto* gctx = g_render_ctx->GetGraphicCtx();

	EXIT_IF(gctx == nullptr);

	vkDestroyPipeline(gctx->device, p.pipeline->pipeline, nullptr);
	vkDestroyPipelineLayout(gctx->device, p.pipeline->pipeline_layout, nullptr);

	if (p.transport != nullptr)
	{
		p.transport->resolve = nullptr;
		FragmentTransportDestroyPasses(p.transport);
		p.transport = nullptr;
	}
	delete p.pipeline;
	p = {};
}

PipelineCache::Pipeline* PipelineCache::Find(const Pipeline& p)
{
	const auto [first, last] = m_pipeline_index.equal_range(PipelineIndexKey(p));
	for (auto it = first; it != last; ++it)
	{
		auto& pn = m_pipelines[it->second];
		// Pipelines of one key share their shaders' hashes and mostly differ in pass and
		// state: compare those before walking the shader ids. Dynamic parameters stay last,
		// their comparison requires pipelines of the same shaders.
		if (pn.pipeline != nullptr && !pn.lifetime.RetirementRequested() && p.render_pass == pn.render_pass &&
		    *p.static_params == *pn.static_params && p.vs_shader_id == pn.vs_shader_id && p.ps_shader_id == pn.ps_shader_id &&
		    p.cs_shader_id == pn.cs_shader_id && *p.dynamic_params == *pn.dynamic_params)
		{
			pn.last_use = ++m_use_clock;
			return &pn;
		}
	}
	return nullptr;
}

uint64_t PipelineCache::PipelineIndexKey(const Pipeline& p)
{
	uint64_t key = 0;
	for (const uint32_t part: {p.vs_shader_id.hash0, p.vs_shader_id.crc32, p.ps_shader_id.hash0, p.ps_shader_id.crc32,
	                           p.cs_shader_id.hash0, p.cs_shader_id.crc32})
	{
		key = (key ^ part) * 0x100000001b3ULL;
	}
	return key;
}

void PipelineCache::StorePipeline(uint32_t slot, const Pipeline& p)
{
	if (slot < m_pipelines.Size())
	{
		if (m_pipelines[slot].pipeline != nullptr)
		{
			DebugStatsRecordPipelineEviction();
			DeletePipelineInternal(slot);
		}
		m_pipelines[slot] = p;
	} else
	{
		EXIT_IF(slot != m_pipelines.Size());
		m_pipelines.Add(p);
	}
	auto& entry                = m_pipelines[slot];
	entry.last_use             = ++m_use_clock;
	entry.pipeline->cache_slot = slot;
	m_pipeline_index.emplace(PipelineIndexKey(entry), slot);
}

uint32_t PipelineCache::FindAvailableSlot()
{
	for (uint32_t index = 0; index < m_pipelines.Size(); index++)
	{
		if (m_pipelines[index].pipeline == nullptr)
		{
			return index;
		}
	}

	if (m_pipelines.Size() < PipelineCache::MAX_PIPELINES)
	{
		return m_pipelines.Size();
	}

	const auto evict = PipelineCacheLeastRecentlyUsedIndex(
	    m_pipelines.Size(),
	    [this](uint32_t index) { return m_pipelines[index].pipeline != nullptr && m_pipelines[index].lifetime.CanEvict(); },
	    [this](uint32_t index) { return m_pipelines[index].last_use; });
	if (evict == UINT32_MAX)
	{
		EXIT("pipeline cache limit reached: all %u pipeline entries are leased by recorded command buffers\n",
		     PipelineCache::MAX_PIPELINES);
	}
	return evict;
}

void PipelineCache::AttachPipelineLease(CommandBuffer* recording_buffer, Pipeline& pipeline)
{
	EXIT_IF(recording_buffer == nullptr);
	EXIT_IF(pipeline.pipeline == nullptr);
	if (!pipeline.lifetime.Acquire())
	{
		EXIT("attempted to lease a retired or saturated Vulkan pipeline\n");
	}

	bool added = false;
	if (!recording_buffer->AttachPipelineLease(pipeline.pipeline, &added))
	{
		(void)pipeline.lifetime.Release();
		EXIT("failed to attach Vulkan pipeline to its recording command buffer\n");
	}
	if (!added)
	{
		EXIT_IF(pipeline.lifetime.Release());
	}
}

void PipelineCache::SaveDriverCacheIfDue(bool force)
{
	if (m_driver_cache_checkpoint.valid())
	{
		if (m_driver_cache_checkpoint.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		{
			return;
		}
		FinishDriverCacheCheckpoint(m_driver_cache_checkpoint.get());
	}

	auto* ctx = g_render_ctx->GetGraphicCtx();
	if (ctx == nullptr || ctx->physical_device == nullptr || ctx->device == nullptr || ctx->pipeline_cache == nullptr)
	{
		return;
	}
	// A clean cache is never due, so its per-lookup call skips the clock read.
	if (m_driver_cache_write_budget_exhausted || !m_driver_cache_dirty)
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const auto elapsed_seconds =
	    m_driver_cache_attempted_once
	        ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now - m_last_driver_cache_attempt).count())
	        : 0u;
	if (!force &&
	    !PipelineCacheStoreCheckpointDue(m_driver_cache_dirty, m_driver_cache_attempted_once, elapsed_seconds,
	                                     m_driver_cache_bytes_attempted))
	{
		return;
	}

	VkPhysicalDeviceProperties properties {};
	vkGetPhysicalDeviceProperties(ctx->physical_device, &properties);

	const size_t budget           = PipelineCacheStoreSessionWriteBudgetBytes();
	const size_t remaining_budget = m_driver_cache_bytes_attempted < budget ? budget - m_driver_cache_bytes_attempted : 0u;
	m_driver_cache_attempted_once = true;
	m_last_driver_cache_attempt   = now;
	// Pipelines added while the checkpoint runs mark the cache dirty again.
	m_driver_cache_dirty = false;

	auto run_checkpoint = [device = ctx->device, cache = ctx->pipeline_cache, properties, remaining_budget]()
	{
		DriverCacheCheckpoint checkpoint;
		const auto            start = DebugStatsClock::now();
		checkpoint.result =
		    PipelineCacheStoreSave(device, cache, properties, remaining_budget, &checkpoint.attempted_size);
		checkpoint.elapsed_ns = static_cast<uint64_t>(
		    std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - start).count());
		return checkpoint;
	};
	// Serializing and writing a large blob takes hundreds of milliseconds on a slow volume, and
	// PipelineCacheStoreSave takes PipelineCacheAccess() exclusively, which can wait behind
	// background precompile workers; never block the command thread on it.
	m_driver_cache_checkpoint = std::async(std::launch::async, std::move(run_checkpoint));
}

void PipelineCache::FinishDriverCacheCheckpoint(const DriverCacheCheckpoint& checkpoint)
{
	if (checkpoint.result == PipelineCacheStoreSaveResult::Unchanged)
	{
		return;
	}
	DebugStatsPipelineCacheCheckpointOutcome outcome = DebugStatsPipelineCacheCheckpointOutcome::Failed;
	if (checkpoint.result == PipelineCacheStoreSaveResult::Written)
	{
		outcome = DebugStatsPipelineCacheCheckpointOutcome::Written;
	} else if (checkpoint.result == PipelineCacheStoreSaveResult::BudgetExceeded)
	{
		outcome = DebugStatsPipelineCacheCheckpointOutcome::BudgetExceeded;
	}
	DebugStatsRecordPipelineCacheCheckpoint(outcome, static_cast<uint64_t>(checkpoint.attempted_size), checkpoint.elapsed_ns);

	const size_t budget                   = PipelineCacheStoreSessionWriteBudgetBytes();
	m_driver_cache_bytes_attempted        = PipelineCacheStoreAccountWriteAttempt(m_driver_cache_bytes_attempted, checkpoint.attempted_size);
	m_driver_cache_write_budget_exhausted = m_driver_cache_bytes_attempted >= budget ||
	                                        checkpoint.result == PipelineCacheStoreSaveResult::BudgetExceeded;
	if (checkpoint.result == PipelineCacheStoreSaveResult::Failed)
	{
		// The entries the failed write carried are still only in the driver cache.
		m_driver_cache_dirty = true;
		return;
	}
	if (checkpoint.result == PipelineCacheStoreSaveResult::Written && Config::GetPrintfDirection() != Log::Direction::Silent)
	{
		KYTY_LOG_DEBUG("Saved Vulkan pipeline cache: %zu bytes\n", checkpoint.attempted_size);
	}
}

// A resolution cohort shares one guest and one host extent, so its first
// attachment describes the framebuffer. Depth-only passes use the depth image.
static const VulkanImage* ResolutionScaledFramebufferImage(const RenderColorInfo& color, const RenderDepthInfo& depth)
{
	const auto*        attachment = RenderColorFirstConfiguredAttachment(color);
	const VulkanImage* image      = attachment != nullptr ? attachment->vulkan_buffer : depth.vulkan_buffer;
	return image != nullptr && image->IsResolutionScaled() ? image : nullptr;
}

static uint32_t TransportColorMask(const PipelineStaticParameters& state)
{
	uint32_t mask = 0;
	for (uint32_t target = 0; target < std::min(state.color_targets_num, 8u); ++target)
	{
		mask |= (state.color_mask[target] & 15u) << (target * 4u);
	}
	return mask;
}

static void TransportResolveColorFormats(const RenderColorInfo& color, FragmentTransport::ResolveColorFormat formats[8])
{
	for (uint32_t target = 0; target < 8u; ++target)
	{
		formats[target] = FragmentTransport::ResolveColorFormat::Float;
	}
	for (uint32_t target = 0; target < std::min(color.targets_num, 8u); ++target)
	{
		if (!RenderColorSlotActive(color, target))
		{
			continue;
		}
		switch (color.attachment[target].attachment_format)
		{
			case VK_FORMAT_R8_UINT:
			case VK_FORMAT_R8G8_UINT:
			case VK_FORMAT_R8G8B8A8_UINT:
			case VK_FORMAT_R16_UINT:
			case VK_FORMAT_R16G16_UINT:
			case VK_FORMAT_R16G16B16A16_UINT:
			case VK_FORMAT_R32_UINT:
			case VK_FORMAT_R32G32_UINT:
			case VK_FORMAT_R32G32B32A32_UINT: formats[target] = FragmentTransport::ResolveColorFormat::Uint; break;
			case VK_FORMAT_R8_SINT:
			case VK_FORMAT_R8G8_SINT:
			case VK_FORMAT_R8G8B8A8_SINT:
			case VK_FORMAT_R16_SINT:
			case VK_FORMAT_R16G16_SINT:
			case VK_FORMAT_R16G16B16A16_SINT:
			case VK_FORMAT_R32_SINT:
			case VK_FORMAT_R32G32_SINT:
			case VK_FORMAT_R32G32B32A32_SINT: formats[target] = FragmentTransport::ResolveColorFormat::Sint; break;
			default: break;
		}
	}
}

// One transported draw state: the host capture and resolve graphics pipelines
// plus the split compute pass that shades captured lanes. The resolve pipeline
// carries the guest draw's fixed-function state so depth, stencil, blending and
// MRT writes apply exactly once per pixel.
static FragmentTransportPasses* CreateFragmentTransportPasses(VulkanFramebuffer* framebuffer, const RenderColorInfo& color,
                                                              const ShaderVertexInputInfo& vs_input, const Vector<uint32_t>& vs_shader,
                                                              const ShaderPixelInputInfo& ps_input, const ShaderCode& ps_code,
                                                              const Vector<uint32_t>& geometry_shader,
                                                              const PipelineStaticParameters& static_params,
                                                              PipelineDynamicParameters* dynamic_params, uint32_t user_sgprs,
                                                              uint32_t vgprs, uint32_t lds_dwords, const String8& requirement_facts)
{
	auto* gctx = g_render_ctx->GetGraphicCtx();
	if (gctx == nullptr)
	{
		return nullptr;
	}
	if (static_params.rasterization_samples != VK_SAMPLE_COUNT_1_BIT)
	{
		EXIT("fragment transport needs single-sample rasterization: %s\n", requirement_facts.c_str());
	}
	FragmentTransport::ResolveColorFormat resolve_formats[8] {};
	TransportResolveColorFormats(color, resolve_formats);
	VkPhysicalDeviceProperties properties {};
	vkGetPhysicalDeviceProperties(gctx->physical_device, &properties);
	if (static_cast<uint64_t>(ps_input.bind.push_constant_offset) + FragmentTransport::KERNEL_PARAMETER_BYTES >
	    properties.limits.maxPushConstantsSize)
	{
		EXIT("fragment transport parameters at push offset %u exceed the push constant limit %u: %s\n", ps_input.bind.push_constant_offset,
		     properties.limits.maxPushConstantsSize, requirement_facts.c_str());
	}
	const VkDescriptorSetLayout transport_layout = FragmentTransportDescriptorSetLayout();
	if (transport_layout == VK_NULL_HANDLE)
	{
		EXIT("fragment transport descriptor layout is unavailable: %s\n", requirement_facts.c_str());
	}

	ShaderFragmentComputeInfo info;
	info.descriptor_set     = 2u;
	info.input_binding      = 3u;
	info.output_binding     = 4u;
	info.initial_vgpr_count = FragmentTransportInitialVgprs(ps_input);
	info.user_sgpr_count    = user_sgprs;
	info.parameter_state    = ShaderFragmentParameterState::Virtualized;

	const uint32_t resolved_inputs = SpirvResolvePixelParameterCount(ps_code, ps_input.input_num);

	Vector<uint32_t> capture_binary;
	Vector<uint32_t> resolve_binary;
	Vector<uint32_t> shade_binary;
	String8          error;
	ShaderPixelInputInfo capture_input = ps_input;
	capture_input.input_num            = resolved_inputs;
	const auto capture_source          = FragmentTransport::GenerateCaptureSource(ps_code, capture_input, info);
	if (capture_source.StartsWith("OpKyty"))
	{
		uint32_t interp_count = 0;
		int      first_interp = -1;
		for (uint32_t i = 0; i < ps_code.GetInstructions().Size(); ++i)
		{
			const auto& instruction = ps_code.GetInstructions().At(i);
			if (instruction.type == ShaderInstructionType::VInterpP1F32 || instruction.type == ShaderInstructionType::VInterpP2F32 ||
			    instruction.type == ShaderInstructionType::VInterpMovF32)
			{
				++interp_count;
				if (first_interp < 0)
				{
					first_interp = static_cast<int>(instruction.src[1].constant.u);
				}
			}
		}
		EXIT("fragment transport capture inputs are unavailable: %s custom=%u scale=%u interp=%u/%d %s\n", capture_source.TrimRight().c_str(),
		     ps_input.custom_interpolation.Enabled() ? 1u : 0u, ps_input.host_to_guest_scale.IsIdentity() ? 1u : 0u, interp_count, first_interp,
		     requirement_facts.c_str());
	}
	if (!ShaderToolchain::Run(capture_source, &capture_binary, &error))
	{
		EXIT("fragment transport capture assembly failed: %s %s\n", error.c_str(), requirement_facts.c_str());
	}
	const auto resolve_source = FragmentTransport::GenerateResolveSource(2u, ps_input.bind.push_constant_offset, TransportColorMask(static_params),
	                                                                    ShaderHasPixelDepthExport(ps_code), resolve_formats);
	if (!ShaderToolchain::Run(resolve_source, &resolve_binary, &error))
	{
		EXIT("fragment transport resolve assembly failed: %s %s\n", error.c_str(), requirement_facts.c_str());
	}
	// The shade splits the guest wave64 by the same register rule as guest compute: a
	// part narrower than 32 lanes keeps a large pixel program out of spills.
	const uint32_t part_lanes = ShaderSplitWavePartLanes(ShaderComputeWaveVulkanBuildCapabilities(gctx->compute_wave_vulkan_state), vgprs);
	if (!FragmentTransportBuildShadeModule(ps_code, ps_input, user_sgprs, lds_dwords, part_lanes, &shade_binary, &error))
	{
		EXIT("fragment transport shade compilation failed: %s %s\n", error.c_str(), requirement_facts.c_str());
	}

	auto* passes            = new FragmentTransportPasses;
	passes->lane_words      = FragmentTransportLaneWords(ps_code, ps_input);
	passes->initial_vgpr    = info.initial_vgpr_count;
	passes->capture_static  = new PipelineStaticParameters(static_params);
	passes->capture_dynamic = new PipelineDynamicParameters(*dynamic_params);
	passes->capture_static->depth_test_enable        = false;
	passes->capture_static->depth_write_enable       = false;
	passes->capture_static->depth_bounds_test_enable = false;
	passes->capture_static->stencil_test_enable      = false;
	passes->capture_static->depth_bias_enable        = false;
	passes->capture_static->sample_shading_enable    = false;
	for (uint32_t target = 0; target < 8u; ++target)
	{
		passes->capture_static->color_mask[target]   = 0;
		passes->capture_static->blend_enable[target] = false;
	}

	passes->capture = CreatePipelineInternal(framebuffer->render_pass, &vs_input, vs_shader, &ps_input, capture_binary, geometry_shader,
	                                         passes->capture_static, passes->capture_dynamic, transport_layout, true);
	passes->resolve = CreatePipelineInternal(framebuffer->render_pass, &vs_input, vs_shader, &ps_input, resolve_binary, geometry_shader,
	                                         &static_params, dynamic_params, transport_layout, true);
	if (passes->capture == nullptr || passes->resolve == nullptr)
	{
		EXIT("fragment transport pipeline creation failed: %s\n", requirement_facts.c_str());
	}
	if (!FragmentTransportCreateShadePipeline(gctx->device, gctx->pipeline_cache, ps_input.bind, shade_binary, part_lanes, transport_layout,
	                                          &passes->shade_layout, &passes->shade, &error))
	{
		EXIT("fragment transport split compute pipeline creation failed: %s %s\n", error.c_str(), requirement_facts.c_str());
	}
	return passes;
}

namespace {

// Another command thread may hold the cache through a long compile; waiting
// for it counts as compiling, not as a stuck command batch.
class PipelineCacheLock
{
public:
	// NOLINTNEXTLINE(google-runtime-references)
	explicit PipelineCacheLock(Core::Mutex& mutex): m_mutex(mutex)
	{
		if (!m_mutex.TryLock())
		{
			const ::Kyty::Emulator::Ports::ScopedCommandPhase compile(::Kyty::Emulator::Ports::CommandPhase::PipelineCompile);
			const Kernel::TimePort::GuestClockHold clock_hold;
			m_mutex.Lock();
		}
	}

	~PipelineCacheLock() { m_mutex.Unlock(); }

	KYTY_CLASS_NO_COPY(PipelineCacheLock);

private:
	Core::Mutex& m_mutex;
};

// The rect stage forwards the position and the vertex parameters only, and takes the single
// geometry slot. Without it the rect is drawn as its first triangle, which is reported.
bool RectGeometryAvailable(const GraphicContext& gctx, const ShaderVertexInputInfo& vs, const ShaderPixelInputInfo& ps,
                           uint32_t parameter_count)
{
	VkPhysicalDeviceProperties properties {};
	vkGetPhysicalDeviceProperties(gctx.physical_device, &properties);
	const auto&    limits     = properties.limits;
	const uint32_t components = parameter_count * 4u + 4u;
	const char*    missing    = nullptr;
	if (!gctx.geometry_shader_supported) { missing = "no geometry shader support"; }
	else if (vs.position1_usage != ShaderVertexPosition1Usage::Unknown) { missing = "a layer or clip distance export"; }
	else if (ps.custom_interpolation.Enabled()) { missing = "the interpolation stage takes the geometry slot"; }
	else if (components > limits.maxGeometryOutputComponents || components * 4u > limits.maxGeometryTotalOutputComponents ||
	         limits.maxGeometryOutputVertices < 4u || components > limits.maxGeometryInputComponents)
	{
		missing = "geometry limits";
	}
	if (missing == nullptr) { return true; }
	KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: rect list drawn as its first triangle: %s (parameters=%u)\n", missing,
	               parameter_count);
	return false;
}

// Vertex parameters the pixel stage reads flat; the rect stage keeps their provoking value.
uint32_t RectFlatParameters(const ShaderPixelInputInfo& ps)
{
	uint32_t flat = 0;
	for (uint32_t input = 0; input < ps.input_num; ++input)
	{
		ShaderPixelInterpolator decoded {};
		if (!ShaderPixelInputActive(ps, input) || !ShaderDecodePixelInterpolator(ps.interpolator_settings[input], &decoded)) { continue; }
		if (decoded.source == ShaderPixelInterpolatorSource::Parameter && decoded.flat) { flat |= 1u << decoded.location; }
	}
	return flat;
}

} // namespace

VulkanPipeline* PipelineCache::CreatePipeline(CommandBuffer* recording_buffer, VulkanFramebuffer* framebuffer, RenderColorInfo* color,
                                              RenderDepthInfo* depth,
                                              const ShaderVertexInputInfo* vs_input_info, HW::Context* ctx, HW::Shader* sh_ctx,
                                              const ShaderPixelInputInfo* ps_input_info, VkPrimitiveTopology topology, bool expand_rects,
                                              const VulkanSampleLocationState& sample_locations, ShaderId* prepared_vs_id,
                                              ShaderId* prepared_ps_id, const GuestDeviceAddressTable* device_address_table)
{
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Gfx)", profiler::colors::DeepOrangeA200);

	EXIT_IF(recording_buffer == nullptr);
	EXIT_IF(framebuffer == nullptr);
	EXIT_IF(depth == nullptr);
	EXIT_IF(color == nullptr);

	const PipelineCacheLock lock(m_mutex);

	const auto&                vs_regs = sh_ctx->GetVs();
	const auto&                ps_regs = sh_ctx->GetPs();
	const auto&                sh_regs = ctx->GetShaderRegisters();
	const HW::BlendColor&      bclr    = ctx->GetBlendColor();
	const HW::ScreenViewport&  vp      = ctx->GetScreenViewport();
	const HW::ScanModeControl& smc     = ctx->GetScanModeControl();
	const HW::ModeControl&     mc      = ctx->GetModeControl();

	if (ps_regs.ps_embedded && ps_input_info->stage_enabled && RenderColorSlotActive(*color, 0u))
	{
		const auto format = color->attachment[0].attachment_format;
		if (format == VK_FORMAT_R8_UINT || format == VK_FORMAT_R16_UINT || format == VK_FORMAT_R16G16_UINT ||
		    format == VK_FORMAT_R16G16B16A16_UINT)
		{
			// The embedded pixel template writes a floating-point output at location zero.
			EXIT("embedded pixel shader has no unsigned color export interface: format=%u\n", static_cast<unsigned>(format));
		}
	}

	if (Log::ShouldLog(Log::Level::Debug) && Config::GetPrintfDirection() != Log::Direction::Silent)
	{
		ShaderDbgDumpInputInfo(vs_input_info);
		ShaderDbgDumpInputInfo(ps_input_info);
	}

	ShaderRequireVertexProgram(&vs_regs, vs_input_info);
	auto* gctx = g_render_ctx->GetGraphicCtx();
	EXIT_IF(gctx == nullptr);

	// Built in place: every draw makes both ids, and a copy would allocate them again. Ids prepared
	// with the inputs move in.
	Pipeline p {};
	p.render_pass  = framebuffer->compatibility;
	p.ps_shader_id = prepared_ps_id != nullptr ? std::move(*prepared_ps_id) : ShaderGetIdPS(&ps_regs, ps_input_info);
	p.vs_shader_id = prepared_vs_id != nullptr ? std::move(*prepared_vs_id) : ShaderGetIdVS(&vs_regs, vs_input_info);
	const ShaderId& vs_id = p.vs_shader_id;
	const ShaderId& ps_id = p.ps_shader_id;
	PipelineStaticParameters  lookup_static {};
	PipelineDynamicParameters lookup_dynamic {};
	p.static_params  = &lookup_static;
	p.dynamic_params = &lookup_dynamic;

	p.dynamic_params->vk_dynamic_state_line_width           = true;
	p.dynamic_params->vk_dynamic_state_stencil_compare_mask = true;
	p.dynamic_params->vk_dynamic_state_stencil_reference    = true;
	p.dynamic_params->vk_dynamic_state_stencil_write_mask   = true;
	p.dynamic_params->vk_dynamic_state_viewport             = true;
	p.dynamic_params->vk_dynamic_state_scissor              = true;
	p.dynamic_params->vk_dynamic_state_blend_constants      = true;
	p.dynamic_params->vk_dynamic_state_depth_bias           = true;
	p.dynamic_params->color_write_enable                    = true;

	if (depth->depth_test_enable && ps_input_info->ps_execute_on_noop) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth->depth_test_enable && ps_input_info->ps_execute_on_noop condition ignored (continuing)\n"); }

	const auto scissor = State::ResolveScissor(vp, smc, 0);

	p.dynamic_params->viewport_scale[0]  = vp.viewports[0].xscale;
	p.dynamic_params->viewport_scale[1]  = vp.viewports[0].yscale;
	p.dynamic_params->viewport_scale[2]  = vp.viewports[0].zscale;
	p.dynamic_params->viewport_offset[0] = vp.viewports[0].xoffset;
	p.dynamic_params->viewport_offset[1] = vp.viewports[0].yoffset;
	p.dynamic_params->viewport_offset[2] = vp.viewports[0].zoffset;
	p.dynamic_params->viewport_depth_clamp[0] = vp.viewports[0].zmin;
	p.dynamic_params->viewport_depth_clamp[1] = vp.viewports[0].zmax;
	const auto& clip_control                  = ctx->GetClipControl();
	p.static_params->dx_clip_space            = clip_control.dx_clip_space;
	const auto depth_clip_state =
	    State::ResolveDepthClipState(clip_control, gctx->depth_clip_enable_supported, gctx->depth_clamp_supported);
	p.static_params->depth_clip_enable  = depth_clip_state.depth_clip_enable;
	p.static_params->depth_clamp_enable = depth_clip_state.depth_clamp_enable;
	const auto program_window_covers    = [device_address_table](const ShaderBindResources& bind) -> bool
	{
		if (device_address_table == nullptr || !bind.device_address_used || !bind.program_base_used ||
		    bind.program_window_required_bytes == 0u)
		{
			return false;
		}
		uint64_t device = 0;
		uint32_t bytes  = 0;
		GuestDeviceAddressWindow(*device_address_table, bind.program_base, &device, &bytes);
		return static_cast<uint64_t>(bytes) >= bind.program_window_required_bytes;
	};
	p.static_params->vs_program_window_covers = vs_input_info != nullptr && program_window_covers(vs_input_info->bind);
	p.static_params->ps_program_window_covers =
	    ps_input_info != nullptr && ps_input_info->stage_enabled && !ps_regs.ps_embedded && program_window_covers(ps_input_info->bind);
	p.dynamic_params->scissor_ltrb[0]    = scissor.left;
	p.dynamic_params->scissor_ltrb[1]    = scissor.top;
	p.dynamic_params->scissor_ltrb[2]    = scissor.right;
	p.dynamic_params->scissor_ltrb[3]    = scissor.bottom;
	if (const auto* scaled_image = ResolutionScaledFramebufferImage(*color, *depth); scaled_image != nullptr)
	{
		RenderResolutionTransform transform;
		const ResolutionExtent        guest {scaled_image->guest_extent.width, scaled_image->guest_extent.height};
		const ResolutionExtent        host {scaled_image->extent.width, scaled_image->extent.height};
		if (CreateRenderResolutionTransform(guest, host, &transform) != RenderResolutionTransformStatus::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: CreateRenderResolutionTransform(guest, host, &transform) != RenderResolutionTransformStatus::Success condition ignored (continuing)\n"); }

		const auto         xy = State::ResolveViewportXy(p.dynamic_params->viewport_scale[0], p.dynamic_params->viewport_offset[0],
		                                                 p.dynamic_params->viewport_scale[1], p.dynamic_params->viewport_offset[1]);
		ResolutionViewport guest_viewport {xy.x, xy.y, xy.width, xy.height, 0.0, 1.0};
		ResolutionViewport host_viewport;
		if (MapRenderResolutionViewport(transform, guest_viewport, &host_viewport) != RenderResolutionTransformStatus::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: MapRenderResolutionViewport(transform, guest_viewport, &host_viewport) != RenderResolutionTransformStatus::Success condition ignored (continuing)\n"); }
		p.dynamic_params->viewport_scale[0]  = static_cast<float>(host_viewport.width * 0.5);
		p.dynamic_params->viewport_scale[1]  = static_cast<float>(host_viewport.height * 0.5);
		p.dynamic_params->viewport_offset[0] = static_cast<float>(host_viewport.x + host_viewport.width * 0.5);
		p.dynamic_params->viewport_offset[1] = static_cast<float>(host_viewport.y + host_viewport.height * 0.5);

		ResolutionScissorRect       host_scissor;
		const ResolutionScissorRect guest_scissor {scissor.left, scissor.top, scissor.right, scissor.bottom};
		if (MapRenderResolutionScissor(transform, guest_scissor, &host_scissor) != RenderResolutionTransformStatus::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: MapRenderResolutionScissor(transform, guest_scissor, &host_scissor) != RenderResolutionTransformStatus::Success condition ignored (continuing)\n"); }
		p.dynamic_params->scissor_ltrb[0] = static_cast<int>(host_scissor.left);
		p.dynamic_params->scissor_ltrb[1] = static_cast<int>(host_scissor.top);
		p.dynamic_params->scissor_ltrb[2] = static_cast<int>(host_scissor.right);
		p.dynamic_params->scissor_ltrb[3] = static_cast<int>(host_scissor.bottom);
	}
	const auto framebuffer_scissor = State::ClampScissorToExtent(
	    {p.dynamic_params->scissor_ltrb[0], p.dynamic_params->scissor_ltrb[1], p.dynamic_params->scissor_ltrb[2],
	     p.dynamic_params->scissor_ltrb[3]},
	    framebuffer->extent.width, framebuffer->extent.height);
	p.dynamic_params->scissor_ltrb[0] = framebuffer_scissor.left;
	p.dynamic_params->scissor_ltrb[1] = framebuffer_scissor.top;
	p.dynamic_params->scissor_ltrb[2] = framebuffer_scissor.right;
	p.dynamic_params->scissor_ltrb[3] = framebuffer_scissor.bottom;
	p.static_params->topology                 = topology;
	p.static_params->expand_rects             = expand_rects;
	p.static_params->rasterization_samples    = resolve_render_attachment_sample_count(*color, *depth);
	p.static_params->sample_locations         = sample_locations;
	if (p.static_params->sample_locations.sample_count != p.static_params->rasterization_samples) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: p.static_params->sample_locations.sample_count != p.static_params->rasterization_samples condition ignored (continuing)\n"); }
	p.static_params->sample_shading_enable    = p.static_params->rasterization_samples != VK_SAMPLE_COUNT_1_BIT &&
	                                        ctx->GetEqaaControl().ps_iter_samples != 0;
	if (p.static_params->sample_shading_enable && !gctx->sample_rate_shading_supported) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: p.static_params->sample_shading_enable && !gctx->sample_rate_shading_supported condition ignored (continuing)\n"); }
	p.static_params->with_depth               = (depth->format != VK_FORMAT_UNDEFINED && depth->vulkan_buffer != nullptr);
	p.static_params->depth_test_enable        = depth->depth_test_enable;
	p.static_params->depth_write_enable       = (depth->depth_write_enable && !depth->suppress_depth_write);
	p.static_params->depth_compare_op         = depth->depth_compare_op;
	p.static_params->depth_bounds_test_enable = depth->depth_bounds_test_enable;
	p.static_params->depth_min_bounds         = depth->depth_min_bounds;
	p.static_params->depth_max_bounds         = depth->depth_max_bounds;
	p.static_params->stencil_test_enable      = depth->stencil_test_enable;
	p.static_params->stencil_front            = depth->stencil_static_front;
	p.static_params->stencil_back             = depth->stencil_static_back;
	p.static_params->color_targets_num        = color->targets_num;
	if (!RenderColorHasActiveTarget(*color))
	{
		// Depth-only: FramebufferCache attaches one dummy color image so the
		// Vulkan render pass stays valid; the pipeline must match that count
		// with a zero write mask (no color output). An attachment-less pass,
		// which only runs the pixel shader's memory effects, has no color slot.
		p.static_params->color_targets_num = p.static_params->with_depth ? 1u : 0u;
		p.static_params->color_mask[0]     = 0;
		p.static_params->blend_enable[0]   = false;
	} else
	{
		if (p.static_params->color_targets_num > 8) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: p.static_params->color_targets_num > 8 condition ignored (continuing)\n"); }
		for (uint32_t rt = 0; rt < p.static_params->color_targets_num; rt++)
		{
			// A NULL export sends no color even when the guest leaves CB masks set.
			// Vulkan must not write an undefined fragment output to those attachments.
			if (!RenderColorSlotConfigured(*color, rt) || ps_input_info->has_only_null_exports)
			{
				p.static_params->color_mask[rt]   = 0;
				p.static_params->blend_enable[rt] = false;
				continue;
			}
			const uint8_t requested_mask = State::ResolveColorWriteAgainstDepth(
			    State::ResolveColorWriteMask(ctx->GetRenderTargetMask(), sh_regs.m_cbShaderMask, rt),
			    ctx->GetDepthControl().color_writes_on_depth_pass_disable, ctx->GetDepthControl().color_writes_on_depth_fail_enable);
			const uint8_t export_enable           = ps_input_info->color_exports.enable[rt];
			const bool    export_summary_available = !ps_regs.ps_embedded;
			const uint8_t export_admitted_mask =
			    State::ResolveColorWriteAgainstExport(requested_mask, export_enable, export_summary_available);
			if (export_summary_available && export_enable == 0u)
			{
				p.static_params->color_mask[rt]   = export_admitted_mask;
				p.static_params->blend_enable[rt] = false;
				continue;
			}
			const bool uint16_mrt_output = ps_input_info->target_output_mode[rt] == 7u &&
			                               ps_input_info->target_output_number[rt] == 4u &&
			                               ps_input_info->target_output_order[rt] == 0u;
			const uint8_t output_order   = ps_input_info->target_output_order[rt];
			const auto    blend          = output_order == HW::kColorExportOrderOneChannelAlpha ? AlphaOnlyTargetBlend(ctx->GetBlendControl(rt))
			                                                                                    : ctx->GetBlendControl(rt);
			p.static_params->color_mask[rt] = uint16_mrt_output
			                                      ? State::ResolveColorWriteAgainstUint16Export(export_admitted_mask, export_enable)
			                                      : export_admitted_mask;
			// The guest mask names export components; the attachment's second, respectively only, channel holds W.
			const uint8_t mask = p.static_params->color_mask[rt];
			if (output_order == HW::kColorExportOrderTwoChannelAlt)
			{
				p.static_params->color_mask[rt] = static_cast<uint8_t>((mask & 1u) | ((mask >> 2u) & 2u));
			}
			if (output_order == HW::kColorExportOrderOneChannelAlpha)
			{
				p.static_params->color_mask[rt] = static_cast<uint8_t>((mask >> 3u) & 1u);
			}
			p.static_params->color_srcblend[rt]       = blend.color_srcblend;
			p.static_params->color_comb_fcn[rt]       = blend.color_comb_fcn;
			p.static_params->color_destblend[rt]      = blend.color_destblend;
			p.static_params->alpha_srcblend[rt]       = blend.alpha_srcblend;
			p.static_params->alpha_comb_fcn[rt]       = blend.alpha_comb_fcn;
			p.static_params->alpha_destblend[rt]      = blend.alpha_destblend;
			p.static_params->separate_alpha_blend[rt] = blend.separate_alpha_blend;
			p.static_params->blend_enable[rt]         = blend.enable;
			p.static_params->blend_bypass[rt]         = ctx->GetRenderTarget(rt).info.blend_bypass;
		}
	}
	p.static_params->cull_back  = mc.cull_back;
	p.static_params->cull_front = mc.cull_front;
	p.static_params->face       = mc.face;
	const auto depth_bias       = State::ResolveDepthBias(mc, ctx->GetPolygonOffset());
	if (depth_bias.enabled && (!std::isfinite(depth_bias.constant_factor) || !std::isfinite(depth_bias.clamp) ||
	                                            !std::isfinite(depth_bias.slope_factor))) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth_bias.enabled && (!std::isfinite(depth_bias.constant_factor) || !std::isfin condition ignored (continuing)\n"); }
	if (depth_bias.enabled && depth_bias.clamp != 0.0f && !g_render_ctx->GetGraphicCtx()->depth_bias_clamp_supported) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth_bias.enabled && depth_bias.clamp != 0.0f && !g_render_ctx->GetGraphicCtx()->depth_bias_clamp_supported condition ignored (continuing)\n"); }
	p.static_params->depth_bias_enable           = depth_bias.enabled;
	p.dynamic_params->depth_bias_constant_factor = depth_bias.constant_factor;
	p.dynamic_params->depth_bias_clamp           = depth_bias.clamp;
	p.dynamic_params->depth_bias_slope_factor    = depth_bias.slope_factor;
	p.dynamic_params->blend_color_red            = bclr.red;
	p.dynamic_params->blend_color_green          = bclr.green;
	p.dynamic_params->blend_color_blue           = bclr.blue;
	p.dynamic_params->blend_color_alpha          = bclr.alpha;

	p.dynamic_params->line_width    = ctx->GetLineWidth();
	p.dynamic_params->stencil_front = depth->stencil_dynamic_front;
	p.dynamic_params->stencil_back  = depth->stencil_dynamic_back;
	// CB_COLOR_CONTROL.mode selects special color operations. The guest's
	// per-attachment write permission comes from CB_TARGET_MASK above; using
	// mode here disables valid scanout and render-target draws on other modes.
	p.dynamic_params->color_write_enable = true;

	const auto lookup_start = DebugStatsClock::now();
	auto*      found        = Find(p);
	const auto lookup_ns    = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - lookup_start).count();
	DebugStatsRecordPipelineLookup(DebugStatsPipelineKind::Graphics, found != nullptr, static_cast<uint64_t>(lookup_ns));

	if (found != nullptr)
	{
		*found->dynamic_params = lookup_dynamic;
		AttachPipelineLease(recording_buffer, *found);
		SaveDriverCacheIfDue();
		// Prepared ids go back to their record, so the front thread that built them also frees them.
		if (prepared_vs_id != nullptr)
		{
			*prepared_vs_id = std::move(p.vs_shader_id);
		}
		if (prepared_ps_id != nullptr)
		{
			*prepared_ps_id = std::move(p.ps_shader_id);
		}
		return found->pipeline;
	}
	// A stored pipeline owns its parameters; only a miss needs heap copies.
	p.static_params  = new PipelineStaticParameters(lookup_static);
	p.dynamic_params = new PipelineDynamicParameters(lookup_dynamic);

	const auto miss_start = DebugStatsClock::now();
	const ::Kyty::Emulator::Ports::ScopedCommandPhase compile(::Kyty::Emulator::Ports::CommandPhase::PipelineCompile);
	const Kernel::TimePort::GuestClockHold clock_hold;
	for (uint32_t rt = 0; rt < p.static_params->color_targets_num; rt++)
	{
		if (!RenderColorSlotActive(*color, rt))
		{
			continue;
		}

		const auto& attachment = color->attachment[rt];
		const auto  admission  = VulkanValidateColorAttachmentBlendRequest(gctx->physical_device, attachment.attachment_format,
		                                                                  p.static_params->blend_enable[rt],
		                                                                  p.static_params->blend_bypass[rt]);
		if (admission != VulkanColorAttachmentBlendAdmission::Supported)
		{
			EXIT("unsupported graphics color attachment blend: reason=%u target=%u format=%u blend_enable=%u blend_bypass=%u\n",
			     static_cast<uint32_t>(admission), rt, static_cast<uint32_t>(attachment.attachment_format),
			     p.static_params->blend_enable[rt] ? 1u : 0u, p.static_params->blend_bypass[rt] ? 1u : 0u);
		}
	}

	if (vs_input_info->position1_usage == ShaderVertexPosition1Usage::ClipDistance0 ||
	    vs_input_info->position1_usage == ShaderVertexPosition1Usage::ClipDistances4)
	{
		VkPhysicalDeviceFeatures features {};
		vkGetPhysicalDeviceFeatures(gctx->physical_device, &features);
		EXIT_IF(features.shaderClipDistance != VK_TRUE);
	}
	if (ps_input_info->AncillaryEnabled())
	{
		// The fragment Layer input needs the Geometry capability. The sample
		// index field and a layer through the interpolation geometry stage are
		// not provided.
		EXIT_IF(!gctx->geometry_shader_supported);
		EXIT_IF(p.static_params->sample_shading_enable || ps_input_info->custom_interpolation.Enabled());
	}
	if (ps_input_info->custom_interpolation.Enabled())
	{
		EXIT_IF(!gctx->geometry_shader_supported);
		EXIT_IF(p.static_params->topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST &&
		        p.static_params->topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP &&
		        p.static_params->topology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN);
		VkPhysicalDeviceProperties properties {};
		vkGetPhysicalDeviceProperties(gctx->physical_device, &properties);
		const auto& limits = properties.limits;
		const auto components = ps_input_info->custom_interpolation.location_count * 4u;
		EXIT_IF(components > limits.maxFragmentInputComponents || components + 5u > limits.maxGeometryOutputComponents ||
		        (components + 5u) * 3u > limits.maxGeometryTotalOutputComponents || limits.maxGeometryOutputVertices < 3u ||
		        static_cast<uint32_t>(vs_input_info->export_count) * 4u + 4u > limits.maxGeometryInputComponents);
	}


	auto* translation_cache = g_render_ctx->GetShaderTranslationCache();
	EXIT_IF(translation_cache == nullptr);
	const auto optimization = Config::GetShaderOptimizationType();
	const bool next_gen     = Config::IsNextGen();
	const bool debug_printf = Config::SpirvDebugPrintfEnabled();
	const auto vs_translation =
	    translation_cache->GetOrCompile(ShaderModuleKey::Create(vs_id, ShaderModuleStage::Vertex, optimization, next_gen, debug_printf,
	                                                           vs_input_info->clip_probe.diagnostic_identity),
	                                    [&]
	                                    {
		                                    if (vs_input_info->geometry_pull)
		                                    {
			                                    return ShaderCompileGeometryPullVS(*vs_input_info);
		                                    }
		                                    auto vs_code = ShaderParseVS(&vs_regs, &sh_regs, vs_input_info);
		                                    return ShaderRecompileVS(vs_code, vs_input_info);
	                                    });
	DebugStatsRecordShaderTranslationCache(vs_translation.hit, vs_translation.evicted);


	// A geometry pull reads only the records of its pass.
	bool writes_guest_memory =
	    ShaderGdsBufferBound(vs_input_info->bind.gds_pointers) ||
	    (!vs_input_info->geometry_pull && ShaderCodeWritesStorage(ShaderParseVS(&vs_regs, &sh_regs, vs_input_info)));

	if (ps_input_info->stage_enabled)
	{
		const auto ps_transport_code = ShaderParsePS(&ps_regs, &sh_regs);
		writes_guest_memory          = writes_guest_memory || ShaderGdsBufferBound(ps_input_info->bind.gds_pointers) ||
		                      ShaderCodeWritesStorage(ps_transport_code);
		const auto requirement       = FragmentTransportRequire(ps_transport_code, *ps_input_info,
		                                                        static_cast<uint32_t>(ps_regs.ps_regs.rsrc2.user_sgpr), *p.static_params,
		                                                        framebuffer->extent);
		if (requirement.required)
		{
			if (p.static_params->expand_rects)
			{
				KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: rect list drawn as its first triangle: fragment transport\n");
			}
			ShaderTranslationCacheResult transport_geometry;
			if (ps_input_info->custom_interpolation.Enabled())
			{
				transport_geometry = translation_cache->GetOrCompile(
				    ShaderModuleKey::Create(ps_id, ShaderModuleStage::GeometryForwardingPrimitiveId, optimization, next_gen),
				    [&] { return ShaderCompileInterpolationGeometry(*ps_input_info, true); });
				EXIT_IF(transport_geometry.binary.IsEmpty());
			}
			auto* passes = CreateFragmentTransportPasses(framebuffer, *color, *vs_input_info, vs_translation.binary, *ps_input_info,
			                                             ps_transport_code, transport_geometry.binary, *p.static_params, p.dynamic_params,
			                                             static_cast<uint32_t>(ps_regs.ps_regs.rsrc2.user_sgpr),
			                                             (static_cast<uint32_t>(ps_regs.ps_regs.rsrc1.vgprs) + 1u) * 4u,
			                                             ps_transport_code.GetPixelExtraLdsDwords(), requirement.facts);
			const uint32_t transport_slot = FindAvailableSlot();
			p.pipeline                    = passes->resolve;
			p.transport                   = passes;
			p.pipeline->transport         = passes;
			p.pipeline->framebuffer_extent = framebuffer->extent;
			p.pipeline->writes_guest_memory = writes_guest_memory;
			StorePipeline(transport_slot, p);
			AttachPipelineLease(recording_buffer, m_pipelines[static_cast<int>(transport_slot)]);
			m_driver_cache_dirty = m_driver_cache_dirty || PipelineCacheStoreTakeAddedEntries();
			SaveDriverCacheIfDue();
			return m_pipelines[static_cast<int>(transport_slot)].pipeline;
		}
	}

	ShaderTranslationCacheResult ps_translation;
	if (ps_input_info->stage_enabled)
	{
		ps_translation =
		    translation_cache->GetOrCompile(ShaderModuleKey::Create(ps_id, ShaderModuleStage::Pixel, optimization, next_gen,
		                                                           debug_printf, ps_input_info->fragment_tap.diagnostic_identity ^
		                                                                             ps_input_info->input0_probe.diagnostic_identity),
		                                    [&]
		                                    {
			                                    auto ps_code = ShaderParsePS(&ps_regs, &sh_regs);
			                                    return ShaderRecompilePS(ps_code, ps_input_info);
		                                    });
		DebugStatsRecordShaderTranslationCache(ps_translation.hit, ps_translation.evicted);
	}

	EXIT_IF(vs_translation.binary.IsEmpty());
	if (ps_input_info->stage_enabled && ps_translation.binary.IsEmpty())
	{
		KYTY_LOG_DEBUG(
		             "Pixel shader translation returned no binary: addr=0x%016" PRIx64 " checksum=0x%016" PRIx64 " hash=0x%08" PRIx32
		             " crc=0x%08" PRIx32 " ids=%u cache_hit=%u\n",
		             ps_regs.ps_regs.data_addr, ps_regs.ps_regs.chksum, ps_id.hash0, ps_id.crc32, static_cast<uint32_t>(ps_id.ids.Size()),
		             ps_translation.hit ? 1u : 0u);
	}
	EXIT_IF(ps_input_info->stage_enabled && ps_translation.binary.IsEmpty());
	ShaderTranslationCacheResult geometry_translation;
	if (ps_input_info->custom_interpolation.Enabled())
	{
		geometry_translation = translation_cache->GetOrCompile(
		    ShaderModuleKey::Create(ps_id, ShaderModuleStage::Geometry, optimization, next_gen),
		    [&] { return ShaderCompileInterpolationGeometry(*ps_input_info, false); });
		DebugStatsRecordShaderTranslationCache(geometry_translation.hit, geometry_translation.evicted);
		EXIT_IF(geometry_translation.binary.IsEmpty());
	} else if (p.static_params->expand_rects)
	{
		const uint32_t parameters = SpirvResolveVertexParameterCount(ShaderParseVS(&vs_regs, &sh_regs, vs_input_info), vs_input_info);
		if (RectGeometryAvailable(*gctx, *vs_input_info, *ps_input_info, parameters))
		{
			const uint32_t flat = RectFlatParameters(*ps_input_info);
			geometry_translation = translation_cache->GetOrCompile(
			    ShaderModuleKey::Create(vs_id, ShaderModuleStage::RectGeometry, optimization, next_gen, false, flat),
			    [&] { return ShaderCompileRectGeometry(parameters, flat); });
			DebugStatsRecordShaderTranslationCache(geometry_translation.hit, geometry_translation.evicted);
			EXIT_IF(geometry_translation.binary.IsEmpty());
		}
	}

	const uint32_t slot = FindAvailableSlot();
	p.pipeline = CreatePipelineInternal(framebuffer->render_pass, vs_input_info, vs_translation.binary, ps_input_info,
	                                    ps_translation.binary, geometry_translation.binary, p.static_params, p.dynamic_params,
	                                    VK_NULL_HANDLE, false);

	if (p.pipeline == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: p.pipeline == nullptr condition ignored (continuing)\n"); }
	p.pipeline->framebuffer_extent  = framebuffer->extent;
	p.pipeline->writes_guest_memory = writes_guest_memory;

	StorePipeline(slot, p);
	AttachPipelineLease(recording_buffer, m_pipelines[static_cast<int>(slot)]);
	DumpPipeline("create", static_cast<int>(slot));

	const auto miss_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - miss_start).count();
	m_driver_cache_dirty = m_driver_cache_dirty || PipelineCacheStoreTakeAddedEntries();
	SaveDriverCacheIfDue(miss_ns >= 2000000000LL);
	DebugStatsRecordPipelineMiss(DebugStatsPipelineKind::Graphics, static_cast<uint64_t>(miss_ns));
	return m_pipelines[static_cast<int>(slot)].pipeline;
}

VulkanPipeline* PipelineCache::CreatePipeline(CommandBuffer* recording_buffer, const ShaderComputeInputInfo* input_info,
                                              const HW::ComputeShaderInfo* cs_regs, const HW::ShaderRegisters* sh_regs)
{
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Compute)", profiler::colors::RedA100);

	EXIT_IF(recording_buffer == nullptr);
	EXIT_IF(cs_regs == nullptr);
	EXIT_IF(sh_regs == nullptr);

	const PipelineCacheLock lock(m_mutex);

	if (Log::ShouldLog(Log::Level::Debug) && Config::GetPrintfDirection() != Log::Direction::Silent)
	{
		ShaderDbgDumpInputInfo(input_info);
	}

	auto cs_id = ShaderGetIdCS(cs_regs, input_info);

	Pipeline p {};
	p.cs_shader_id   = cs_id;
	PipelineStaticParameters  lookup_static {};
	PipelineDynamicParameters lookup_dynamic {};
	p.static_params  = &lookup_static;
	p.dynamic_params = &lookup_dynamic;

	p.dynamic_params->vk_dynamic_state_line_width           = true;
	p.dynamic_params->vk_dynamic_state_stencil_compare_mask = true;
	p.dynamic_params->vk_dynamic_state_stencil_reference    = true;
	p.dynamic_params->vk_dynamic_state_stencil_write_mask   = true;
	p.dynamic_params->color_write_enable                    = true;

	const auto lookup_start = DebugStatsClock::now();
	auto*      found        = Find(p);
	const auto lookup_ns    = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - lookup_start).count();
	DebugStatsRecordPipelineLookup(DebugStatsPipelineKind::Compute, found != nullptr, static_cast<uint64_t>(lookup_ns));

	if (found != nullptr)
	{
		*found->dynamic_params = lookup_dynamic;
		AttachPipelineLease(recording_buffer, *found);
		SaveDriverCacheIfDue();
		return found->pipeline;
	}
	// A stored pipeline owns its parameters; only a miss needs heap copies.
	p.static_params  = new PipelineStaticParameters(lookup_static);
	p.dynamic_params = new PipelineDynamicParameters(lookup_dynamic);

	const auto miss_start = DebugStatsClock::now();
	const ::Kyty::Emulator::Ports::ScopedCommandPhase compile(::Kyty::Emulator::Ports::CommandPhase::PipelineCompile);
	const Kernel::TimePort::GuestClockHold clock_hold;

	auto* translation_cache = g_render_ctx->GetShaderTranslationCache();
	EXIT_IF(translation_cache == nullptr);
	const auto cs_translation =
	    translation_cache->GetOrCompile(ShaderModuleKey::Create(cs_id, ShaderModuleStage::Compute, Config::GetShaderOptimizationType(),
	                                                            Config::IsNextGen(), Config::SpirvDebugPrintfEnabled()),
	                                    [&]
	                                    {
		                                    auto cs_code = ShaderParseCS(cs_regs, sh_regs);
		                                    return ShaderRecompileCS(cs_code, input_info);
	                                    });
	DebugStatsRecordShaderTranslationCache(cs_translation.hit, cs_translation.evicted);
	if (cs_translation.binary.IsEmpty())
	{
		EXIT("compute shader translation failed: hash0=%08" PRIx32 " crc=%08" PRIx32 "\n", cs_id.hash0, cs_id.crc32);
	}

	const uint32_t slot = FindAvailableSlot();
	p.pipeline = CreatePipelineInternal(input_info, cs_translation.binary, p.static_params, p.dynamic_params /*, params2*/);

	if (p.pipeline == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: p.pipeline == nullptr condition ignored (continuing)\n"); }

	StorePipeline(slot, p);
	AttachPipelineLease(recording_buffer, m_pipelines[static_cast<int>(slot)]);
	DumpPipeline("create", static_cast<int>(slot));

	const auto miss_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - miss_start).count();
	m_driver_cache_dirty = m_driver_cache_dirty || PipelineCacheStoreTakeAddedEntries();
	SaveDriverCacheIfDue(miss_ns >= 2000000000LL);
	DebugStatsRecordPipelineMiss(DebugStatsPipelineKind::Compute, static_cast<uint64_t>(miss_ns));
	return m_pipelines[static_cast<int>(slot)].pipeline;
}

VulkanPipeline* PipelineCache::CreateGeometryPipeline(CommandBuffer* recording_buffer, const ShaderVertexInputInfo* input_info,
                                                      const ShaderGeometryComputeInfo& geometry, const HW::VertexShaderInfo* vs_regs,
                                                      const HW::ShaderRegisters* sh_regs)
{
	KYTY_PROFILER_BLOCK("PipelineCache::CreateGeometryPipeline", profiler::colors::RedA100);

	EXIT_IF(recording_buffer == nullptr || input_info == nullptr || vs_regs == nullptr || sh_regs == nullptr);

	const PipelineCacheLock lock(m_mutex);

	auto id = ShaderGetIdVS(vs_regs, input_info);
	id.ids.Add(0x47454f31u); // GEO1: merged ES+GS compute pass.
	id.ids.Add(static_cast<uint32_t>(geometry.topology));
	id.ids.Add(geometry.primitives_per_group);
	id.ids.Add(geometry.parameter_count);
	id.ids.Add(geometry.lds_dwords);
	id.ids.Add(geometry.waves);
	id.ids.Add(geometry.indexed ? geometry.index_format + 1u : 0u);
	id.ids.Add(geometry.part_lanes);
	if (geometry.device_block)
	{
		id.ids.Add(0x44424c4bu); // DBLK: block read from device memory.
	}

	Pipeline p {};
	p.cs_shader_id   = id;
	p.static_params  = new PipelineStaticParameters {};
	p.dynamic_params = new PipelineDynamicParameters {};

	auto* found = Find(p);
	DebugStatsRecordPipelineLookup(DebugStatsPipelineKind::Compute, found != nullptr, 0u);
	if (found != nullptr)
	{
		delete p.static_params;
		delete p.dynamic_params;
		AttachPipelineLease(recording_buffer, *found);
		return found->pipeline;
	}

	const auto miss_start = DebugStatsClock::now();
	const ::Kyty::Emulator::Ports::ScopedCommandPhase compile(::Kyty::Emulator::Ports::CommandPhase::PipelineCompile);
	const Kernel::TimePort::GuestClockHold clock_hold;
	const auto code       = ShaderParseVS(vs_regs, sh_regs, input_info);
	const auto host       = SpirvGeometryComputeHostInfo(code, *input_info, geometry);

	auto* translation_cache = g_render_ctx->GetShaderTranslationCache();
	EXIT_IF(translation_cache == nullptr);
	const auto translation =
	    translation_cache->GetOrCompile(ShaderModuleKey::Create(id, ShaderModuleStage::Compute, Config::GetShaderOptimizationType(),
	                                                            Config::IsNextGen(), Config::SpirvDebugPrintfEnabled()),
	                                    [&] { return ShaderRecompileGeometryCS(code, *input_info, geometry); });
	DebugStatsRecordShaderTranslationCache(translation.hit, translation.evicted);
	EXIT_IF(translation.binary.IsEmpty());

	const uint32_t slot = FindAvailableSlot();
	p.pipeline          = CreatePipelineInternal(&host, translation.binary, p.static_params, p.dynamic_params);
	p.pipeline->writes_guest_memory = ShaderCodeWritesStorage(code) || ShaderGdsBufferBound(input_info->bind.gds_pointers);
	StorePipeline(slot, p);
	AttachPipelineLease(recording_buffer, m_pipelines[static_cast<int>(slot)]);
	DumpPipeline("create", static_cast<int>(slot));

	const auto miss_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - miss_start).count();
	m_driver_cache_dirty = m_driver_cache_dirty || PipelineCacheStoreTakeAddedEntries();
	SaveDriverCacheIfDue(miss_ns >= 2000000000LL);
	DebugStatsRecordPipelineMiss(DebugStatsPipelineKind::Compute, static_cast<uint64_t>(miss_ns));
	return m_pipelines[static_cast<int>(slot)].pipeline;
}

void PipelineCache::DeletePipeline(VulkanPipeline* pipeline)
{
	Core::LockGuard lock(m_mutex);

	auto index = m_pipelines.Find(pipeline, [](auto r, auto p) { return p == r.pipeline; });

	EXIT_IF(!m_pipelines.IndexValid(index));

	if (m_pipelines.IndexValid(index))
	{
		DeletePipelineInternal(index);
	}
}

void PipelineCache::DeleteAllPipelines()
{
	Core::LockGuard lock(m_mutex);

	for (uint32_t index = 0; index < m_pipelines.Size(); index++)
	{
		DeletePipelineInternal(index);
	}
}

void PipelineCache::ReleasePipelineLease(VulkanPipeline* pipeline)
{
	EXIT_IF(pipeline == nullptr);
	Core::LockGuard lock(m_mutex);
	const uint32_t  index = pipeline->cache_slot;
	EXIT_IF(!m_pipelines.IndexValid(index) || m_pipelines[index].pipeline != pipeline);

	Pipeline& entry = m_pipelines[index];
	EXIT_IF(entry.lifetime.ReferenceCount() == 0);
	if (entry.lifetime.Release())
	{
		DeletePipelineInternal(index);
	}
}

void PipelineCache::DumpToFile(Core::File* f, const Pipeline& p) {}

void PipelineCache::DumpPipeline(const char* action, uint32_t id)
{
	EXIT_IF(!m_pipelines.IndexValid(id));
	EXIT_IF(action == nullptr);

	static std::atomic_int dump_id = 0;

	if (Config::PipelineDumpEnabled())
	{
		Core::File f;
		String     file_name = Config::GetPipelineDumpFolder().FixDirectorySlash() +
		                       String::FromPrintf("%04d_%04d_pipeline_%u_%s.log", GraphicsRunGetFrameNum(), dump_id++, id, action);
		Core::File::CreateDirectories(file_name.DirectoryWithoutFilename());
		f.Create(file_name);
		if (f.IsInvalid())
		{
			KYTY_LOG_DEBUG(FG_BRIGHT_RED "Can't create file: %s\n" FG_DEFAULT, file_name.C_Str());
			return;
		}
		Pipeline& p = m_pipelines[id];
		DumpToFile(&f, p);
		f.Close();
	}
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
