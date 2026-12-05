#include "Emulator/Graphics/Objects/RenderTexture.h"

#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/Objects/VulkanImageBuilder.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <limits>
#include <vector>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

bool ResolveRenderTextureArrayView(uint64_t bytes_per_layer, uint32_t base_layer, uint32_t last_layer,
	                               RenderTextureArrayView* view)
{
	if (view == nullptr)
	{
		return false;
	}
	*view = {};
	if (bytes_per_layer == 0 || last_layer < base_layer || last_layer == std::numeric_limits<uint32_t>::max())
	{
		return false;
	}
	const uint32_t image_layers = last_layer + 1u;
	if (bytes_per_layer > std::numeric_limits<uint64_t>::max() / image_layers)
	{
		return false;
	}
	view->image_layers      = image_layers;
	view->base_layer        = base_layer;
	view->layer_count       = last_layer - base_layer + 1u;
	view->full_backing_size = bytes_per_layer * image_layers;
	return true;
}

bool ResolveRenderTextureVolumeView(uint64_t bytes_per_slice, uint32_t depth, uint32_t base_slice, uint32_t last_slice,
                                    RenderTextureArrayView* view)
{
	if (view == nullptr)
	{
		return false;
	}
	*view = {};
	if (bytes_per_slice == 0 || depth == 0 || base_slice >= depth || last_slice < base_slice ||
	    bytes_per_slice > std::numeric_limits<uint64_t>::max() / depth)
	{
		return false;
	}
	const uint32_t last     = std::min(last_slice, depth - 1u);
	view->image_layers      = depth;
	view->base_layer        = base_slice;
	view->layer_count       = last - base_slice + 1u;
	view->full_backing_size = bytes_per_slice * depth;
	return true;
}

// Everything except the layer count: format, guest and host extent, tiling,
// pitch, ownership, sample count and mip levels.
static bool RenderTextureSharesImageDescription(const uint64_t* existing, const uint64_t* incoming)
{
	for (int param = RenderTextureObject::PARAM_FORMAT; param <= RenderTextureObject::PARAM_SAMPLES; param++)
	{
		if (existing[param] != incoming[param])
		{
			return false;
		}
	}
	return existing[RenderTextureObject::PARAM_HOST_WIDTH] == incoming[RenderTextureObject::PARAM_HOST_WIDTH] &&
	       existing[RenderTextureObject::PARAM_HOST_HEIGHT] == incoming[RenderTextureObject::PARAM_HOST_HEIGHT] &&
	       existing[RenderTextureObject::PARAM_MIP_LEVELS] == incoming[RenderTextureObject::PARAM_MIP_LEVELS] &&
	       existing[RenderTextureObject::PARAM_VOLUME] == incoming[RenderTextureObject::PARAM_VOLUME];
}

bool RenderTextureCanCopyGrowingBacking(const uint64_t* existing, const uint64_t* incoming)
{
	if (existing == nullptr || incoming == nullptr)
	{
		return false;
	}
	if (!RenderTextureSharesImageDescription(existing, incoming))
	{
		return false;
	}
	if (existing[RenderTextureObject::PARAM_TILED] == 0u || existing[RenderTextureObject::PARAM_WRITE_BACK] != 0u ||
	    existing[RenderTextureObject::PARAM_VOLUME] != 0u)
	{
		return false;
	}
	const auto existing_layers = existing[RenderTextureObject::PARAM_ARRAY_LAYERS];
	const auto incoming_layers = incoming[RenderTextureObject::PARAM_ARRAY_LAYERS];
	return existing_layers > 0u && incoming_layers > existing_layers;
}

bool RenderTextureCanReuseLargerBacking(const uint64_t* existing, const uint64_t* incoming)
{
	if (existing == nullptr || incoming == nullptr)
	{
		return false;
	}
	// A volume's depth is its MIP0_DEPTH, not a view of a deeper allocation.
	if (!RenderTextureSharesImageDescription(existing, incoming) || existing[RenderTextureObject::PARAM_VOLUME] != 0u)
	{
		return false;
	}
	const auto existing_layers = existing[RenderTextureObject::PARAM_ARRAY_LAYERS];
	const auto incoming_layers = incoming[RenderTextureObject::PARAM_ARRAY_LAYERS];
	return incoming_layers > 0u && existing_layers >= incoming_layers;
}

bool RenderTextureChangesHostExtent(const uint64_t* existing, const uint64_t* incoming)
{
	if (existing == nullptr || incoming == nullptr)
	{
		return false;
	}
	for (int param = RenderTextureObject::PARAM_FORMAT; param <= RenderTextureObject::PARAM_ARRAY_LAYERS; param++)
	{
		if (existing[param] != incoming[param])
		{
			return false;
		}
	}
	if (existing[RenderTextureObject::PARAM_MIP_LEVELS] != incoming[RenderTextureObject::PARAM_MIP_LEVELS] ||
	    existing[RenderTextureObject::PARAM_VOLUME] != incoming[RenderTextureObject::PARAM_VOLUME])
	{
		return false;
	}
	return existing[RenderTextureObject::PARAM_HOST_WIDTH] != incoming[RenderTextureObject::PARAM_HOST_WIDTH] ||
	       existing[RenderTextureObject::PARAM_HOST_HEIGHT] != incoming[RenderTextureObject::PARAM_HOST_HEIGHT];
}

RenderTextureFormatInfo ResolveRenderTextureFormat(uint32_t format, uint32_t channel_type, uint32_t channel_order)
{
	// COMP_SWAP ALT_REV (3) on a one-channel format keeps the memory layout; the pixel
	// export moves W into the channel (HW::kColorExportOrderOneChannelAlpha).
	if (format == 0x1u && channel_type == 0x0u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R8Unorm, 1};
	}
	if (format == 0x1u && channel_type == 0x4u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R8Uint, 1};
	}
	if (format == 0x2u && channel_type == 0x7u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R16Sfloat, 2};
	}
	if (format == 0x2u && channel_type == 0x4u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R16Uint, 2};
	}
	if (format == 0x2u && channel_type == 0x0u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R16Unorm, 2};
	}
	// COMP_SWAP ALT (1) on a two-channel format keeps the memory layout; the pixel
	// export moves W into the second channel (HW::kColorExportOrderTwoChannelAlt).
	if (format == 0x3u && channel_type == 0x0u && (channel_order == 0x0u || channel_order == 0x1u))
	{
		return {RenderTextureFormat::R8G8Unorm, 2};
	}
	if (format == 0x3u && channel_type == 0x4u && (channel_order == 0x0u || channel_order == 0x1u))
	{
		return {RenderTextureFormat::R8G8Uint, 2};
	}
	if (format == 0x4u && channel_type == 0x7u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R32Sfloat, 4};
	}
	if (format == 0x4u && channel_type == 0x4u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R32Uint, 4};
	}
	if (format == 0x4u && channel_type == 0x5u && (channel_order == 0x0u || channel_order == 0x3u))
	{
		return {RenderTextureFormat::R32Sint, 4};
	}
	if (format == 0x5u && channel_type == 0x7u && (channel_order == 0x0u || channel_order == 0x1u))
	{
		return {RenderTextureFormat::R16G16Sfloat, 4};
	}
	if (format == 0x5u && channel_type == 0x4u && (channel_order == 0x0u || channel_order == 0x1u))
	{
		return {RenderTextureFormat::R16G16Uint, 4};
	}
	if (format == 0x5u && channel_type == 0x0u && (channel_order == 0x0u || channel_order == 0x1u))
	{
		return {RenderTextureFormat::R16G16Unorm, 4};
	}
	// CB data formats 6 (10_11_11) and 7 (11_11_10) with FLOAT both pack into
	// the same 32-bit 10/11/11 layout. Vulkan's only colour-attachable match is
	// B10G11R11_UFLOAT_PACK32.
	if ((format == 0x6u || format == 0x7u) && channel_type == 0x7u && channel_order == 0x0u)
	{
		return {RenderTextureFormat::B10G11R11Ufloat, 4};
	}
	// CB COLOR_2_10_10_10 packs channel 0 in the low ten bits: the standard
	// swap is R10G10B10A2 (Vulkan A2B10G10R10); the alternate swap exchanges R and B.
	if (format == 0x9u && channel_type == 0x0u && channel_order == 0x0u)
	{
		return {RenderTextureFormat::A2B10G10R10Unorm, 4};
	}
	if (format == 0x9u && channel_type == 0x0u && channel_order == 0x1u)
	{
		return {RenderTextureFormat::A2R10G10B10Unorm, 4};
	}
	if (format == 0xau && channel_type == 0x0u && channel_order == 0x0u)
	{
		return {RenderTextureFormat::R8G8B8A8Unorm, 4};
	}
	if (format == 0xau && channel_type == 0x6u && channel_order == 0x0u)
	{
		return {RenderTextureFormat::R8G8B8A8Srgb, 4};
	}
	if (format == 0xau && channel_type == 0x1u && channel_order == 0x0u)
	{
		return {RenderTextureFormat::R8G8B8A8Snorm, 4};
	}
	if (format == 0xau && channel_type == 0x4u && channel_order == 0x0u)
	{
		return {RenderTextureFormat::R8G8B8A8Uint, 4};
	}
	if (format == 0xau && channel_type == 0x0u && channel_order == 0x1u)
	{
		return {RenderTextureFormat::B8G8R8A8Unorm, 4};
	}
	if (format == 0xau && channel_type == 0x6u && channel_order == 0x1u)
	{
		return {RenderTextureFormat::B8G8R8A8Srgb, 4};
	}
	// CB COLOR_32_32 (format 11) with UINT, SINT, or FLOAT.
	if (format == 0xbu && channel_order == 0x0u)
	{
		switch (channel_type)
		{
			case 0x4u: return {RenderTextureFormat::R32G32Uint, 8};
			case 0x5u: return {RenderTextureFormat::R32G32Sint, 8};
			case 0x7u: return {RenderTextureFormat::R32G32Sfloat, 8};
			default: break;
		}
	}
	if (format == 0xcu && channel_order == 0x0u)
	{
		switch (channel_type)
		{
			case 0x0u: return {RenderTextureFormat::R16G16B16A16Unorm, 8};
			case 0x1u: return {RenderTextureFormat::R16G16B16A16Snorm, 8};
			case 0x4u: return {RenderTextureFormat::R16G16B16A16Uint, 8};
			case 0x5u: return {RenderTextureFormat::R16G16B16A16Sint, 8};
			case 0x7u: return {RenderTextureFormat::R16G16B16A16Sfloat, 8};
			default: break;
		}
	}
	if (format == 0xcu && channel_type == 0x7u && (channel_order == 0x1u || channel_order == 0x2u))
	{
		return {RenderTextureFormat::R16G16B16A16Sfloat, 8};
	}
	// CB COLOR_32_32_32_32 (format 14) with UINT, SINT, or FLOAT.
	if (format == 0xeu && channel_order == 0x0u)
	{
		switch (channel_type)
		{
			case 0x4u: return {RenderTextureFormat::R32G32B32A32Uint, 16};
			case 0x5u: return {RenderTextureFormat::R32G32B32A32Sint, 16};
			case 0x7u: return {RenderTextureFormat::R32G32B32A32Sfloat, 16};
			default: break;
		}
	}
	return {};
}

uint32_t RenderTextureBytesPerElement(RenderTextureFormat format)
{
	switch (format)
	{
		case RenderTextureFormat::R8Unorm:
		case RenderTextureFormat::R8Uint: return 1;
		case RenderTextureFormat::R8G8Unorm:
		case RenderTextureFormat::R8G8Uint:
		case RenderTextureFormat::R16Sfloat:
		case RenderTextureFormat::R16Uint:
		case RenderTextureFormat::R16Unorm: return 2;
		case RenderTextureFormat::R8G8B8A8Unorm:
		case RenderTextureFormat::R8G8B8A8Srgb:
		case RenderTextureFormat::R8G8B8A8Snorm:
		case RenderTextureFormat::R8G8B8A8Uint:
		case RenderTextureFormat::B8G8R8A8Unorm:
		case RenderTextureFormat::B8G8R8A8Srgb:
		case RenderTextureFormat::R16G16Sfloat:
		case RenderTextureFormat::R16G16Uint:
		case RenderTextureFormat::R16G16Unorm:
		case RenderTextureFormat::R32Uint:
		case RenderTextureFormat::R32Sint:
		case RenderTextureFormat::R32Sfloat:
		case RenderTextureFormat::B10G11R11Ufloat:
		case RenderTextureFormat::A2R10G10B10Unorm:
		case RenderTextureFormat::A2B10G10R10Unorm: return 4;
		case RenderTextureFormat::R16G16B16A16Unorm:
		case RenderTextureFormat::R16G16B16A16Snorm:
		case RenderTextureFormat::R16G16B16A16Uint:
		case RenderTextureFormat::R16G16B16A16Sint:
		case RenderTextureFormat::R16G16B16A16Sfloat:
		case RenderTextureFormat::R32G32Sfloat:
		case RenderTextureFormat::R32G32Uint:
		case RenderTextureFormat::R32G32Sint: return 8;
		case RenderTextureFormat::R32G32B32A32Sfloat:
		case RenderTextureFormat::R32G32B32A32Uint:
		case RenderTextureFormat::R32G32B32A32Sint: return 16;
		case RenderTextureFormat::Unknown: break;
	}
	return 0;
}

static bool buffer_is_tiled(uint64_t vaddr, uint64_t size)
{
	if ((size & 0x7u) == 0)
	{
		const auto* ptr     = reinterpret_cast<const uint64_t*>(vaddr);
		const auto* ptr_end = reinterpret_cast<const uint64_t*>(vaddr + size / 8);
		for (uint64_t element = *ptr; ptr < ptr_end; ptr++)
		{
			if (element != *ptr)
			{
				return true;
			}
		}
		return false;
	}
	return true;
}

static void create_render_texture_image_views(GraphicContext* ctx, RenderTextureVulkanImage* vk_obj)
{
	EXIT_IF(ctx == nullptr);
	EXIT_IF(vk_obj == nullptr);
	if (!VulkanCreateStandardColorImageViews(ctx, vk_obj))
	{
		EXIT("failed to create render-texture image views\n");
	}
}

static void update_func(GraphicContext* ctx, const uint64_t* params, void* obj, const uint64_t* vaddr, const uint64_t* size, int vaddr_num)
{
	KYTY_PROFILER_BLOCK("RenderTextureObject::update_func");

	EXIT_IF(obj == nullptr);
	EXIT_IF(ctx == nullptr);
	EXIT_IF(params == nullptr);
	EXIT_IF(vaddr == nullptr || size == nullptr || vaddr_num != 1);

	auto* vk_obj = static_cast<RenderTextureVulkanImage*>(obj);

	bool tiled      = (params[RenderTextureObject::PARAM_TILED] != 0);
	bool write_back = (params[RenderTextureObject::PARAM_WRITE_BACK] != 0);
	// bool neo    = (params[RenderTextureObject::PARAM_NEO] != 0);
	auto pitch = params[RenderTextureObject::PARAM_PITCH];
	auto width = params[RenderTextureObject::PARAM_WIDTH];
	// auto height = params[RenderTextureObject::PARAM_HEIGHT];

	// GPU-owned tiled RT (no write-back): first consumer is a render pass.
	// Create leaves layout UNDEFINED once; Update must not force UNDEFINED again.
	// StorageBuffer WriteBack invalidates alias parents (hash/submit_id), which
	// re-enters Update. Marking UNDEFINED then transitioning to COLOR_ATTACHMENT
	// discards prior render-pass contents (white intermediate targets).
	if (!RenderTextureMayCpuUploadOnUpdate(tiled, write_back))
	{
		return;
	}
	if (vk_obj->samples != VK_SAMPLE_COUNT_1_BIT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: vk_obj->samples != VK_SAMPLE_COUNT_1_BIT condition ignored (continuing)\n"); }

	vk_obj->layout = VK_IMAGE_LAYOUT_UNDEFINED;

	if (tiled && buffer_is_tiled(*vaddr, *size))
	{
		if (width != pitch) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: width != pitch condition ignored (continuing)\n"); }
		auto* temp_buf = new uint8_t[*size];
		KYTY_NOT_IMPLEMENTED;
		// TODO()
		// TileConvertTiledToLinear(temp_buf, reinterpret_cast<void*>(*vaddr), TileMode::VideoOutTiled, width, height, neo);
		// UtilFillImage(ctx, vk_obj, temp_buf, *size, pitch);
		delete[] temp_buf;
	} else
	{
		UtilFillImage(ctx, vk_obj, reinterpret_cast<void*>(*vaddr), *size, pitch,
		              static_cast<uint64_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
	}
}

static void update2_func(GraphicContext* ctx, CommandBuffer* buffer, const uint64_t* params, void* obj, GpuMemoryScenario scenario,
                         const Vector<GpuMemoryObject>& objects)
{
	KYTY_PROFILER_BLOCK("RenderTextureObject::update_func");

	EXIT_IF(obj == nullptr);
	EXIT_IF(ctx == nullptr);
	EXIT_IF(params == nullptr);
	EXIT_IF(objects.IsEmpty());

	auto* vk_obj = static_cast<RenderTextureVulkanImage*>(obj);
	if (vk_obj->samples != VK_SAMPLE_COUNT_1_BIT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: vk_obj->samples != VK_SAMPLE_COUNT_1_BIT condition ignored (continuing)\n"); }

	// bool neo    = (params[RenderTextureObject::PARAM_NEO] != 0);
	// auto pitch  = params[RenderTextureObject::PARAM_PITCH];
	auto width  = params[RenderTextureObject::PARAM_WIDTH];
	auto height = params[RenderTextureObject::PARAM_HEIGHT];

	// GPU-owned tiled RT (write_back=0): never force UNDEFINED — that discards
	// prior render-pass contents (white / false-color intermediate targets when
	// the float lighting RT is re-entered via multi-parent Update2). GenerateMips
	// below transitions from the tracked layout via UtilFillImage/ImageToImage.
	const bool tiled     = (params[RenderTextureObject::PARAM_TILED] != 0);
	const bool gpu_owned = tiled && params[RenderTextureObject::PARAM_WRITE_BACK] == 0;
	if (!gpu_owned)
	{
		vk_obj->layout = VK_IMAGE_LAYOUT_UNDEFINED;
	}

	//	if (objects.Size() == 2 && objects.At(0).type == GpuMemoryObjectType::StorageBuffer &&
	//	    objects.At(1).type == GpuMemoryObjectType::StorageTexture && scenario == GpuMemoryScenario::GenerateMips)
	//	{
	//		auto* src_obj = static_cast<StorageTextureVulkanImage*>(objects.At(1).obj);
	if (scenario == GpuMemoryScenario::Common && objects.Size() == 1 &&
	    objects.At(0).type == GpuMemoryObjectType::RenderTexture)
	{
		auto* source = static_cast<RenderTextureVulkanImage*>(objects.At(0).obj);
		EXIT_IF(buffer == nullptr || source == nullptr || source->array_layers == 0u || source->array_layers >= vk_obj->array_layers);
		EXIT_IF(source->format != vk_obj->format || source->samples != vk_obj->samples ||
		        !source->MatchesGuestExtent(vk_obj->GetGuestExtent().width, vk_obj->GetGuestExtent().height) ||
		        source->extent.width != vk_obj->extent.width || source->extent.height != vk_obj->extent.height);

		const uint32_t         levels = std::min(source->mip_levels, vk_obj->mip_levels);
		Vector<ImageImageCopy> regions(static_cast<int>(levels));
		for (uint32_t level = 0; level < levels; level++)
		{
			auto& region       = regions[static_cast<int>(level)];
			region.src_image   = source;
			region.src_level   = level;
			region.dst_level   = level;
			region.width       = std::max(source->extent.width >> level, 1u);
			region.height      = std::max(source->extent.height >> level, 1u);
			region.src_x       = 0;
			region.src_y       = 0;
			region.dst_x       = 0;
			region.dst_y       = 0;
			region.layer_count = source->array_layers;
		}
		UtilImageToImage(buffer, regions, vk_obj, static_cast<uint64_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
	} else if (objects.Size() == 3 && objects.At(0).type == GpuMemoryObjectType::StorageBuffer &&
	    objects.At(1).type == GpuMemoryObjectType::Texture && objects.At(2).type == GpuMemoryObjectType::StorageTexture &&
	    scenario == GpuMemoryScenario::GenerateMips)
	{
		auto* src_obj = static_cast<StorageTextureVulkanImage*>(objects.At(2).obj);

		const auto src_guest_extent = src_obj->GetGuestExtent();
		uint32_t   mip_width        = src_guest_extent.width;
		uint32_t   mip_height       = src_guest_extent.height;

		Vector<ImageImageCopy> regions(1);

		bool updated = false;

		for (uint32_t i = 0; i < 16 && !updated; i++)
		{
			if (mip_width == width && mip_height == height)
			{
				auto mipmap_offset = UtilCalcMipmapOffset(i, width, height);

				regions[0].src_image = src_obj;
				regions[0].src_level = 0;
				regions[0].dst_level = 0;
				regions[0].width     = mip_width;
				regions[0].height    = mip_height;
				regions[0].src_x     = mipmap_offset.first;
				regions[0].src_y     = mipmap_offset.second;
				regions[0].dst_x     = 0;
				regions[0].dst_y     = 0;

				if (buffer == nullptr)
				{
					UtilFillImage(ctx, regions, vk_obj, static_cast<uint64_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
				} else
				{
					UtilImageToImage(buffer, regions, vk_obj, static_cast<uint64_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
				}

				updated = true;
			}

			if (mip_width > 1)
			{
				mip_width /= 2;
			}
			if (mip_height > 1)
			{
				mip_height /= 2;
			}
		}

		if (!updated) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !updated condition ignored (continuing)\n"); }
	} else
	{
		KYTY_NOT_IMPLEMENTED;
	}
}

uint32_t VulkanResolveRenderTextureFormat(RenderTextureFormat format)
{
	switch (format)
	{
		case RenderTextureFormat::R8Unorm: return VK_FORMAT_R8_UNORM;
		case RenderTextureFormat::R8Uint: return VK_FORMAT_R8_UINT;
		case RenderTextureFormat::R8G8Unorm: return VK_FORMAT_R8G8_UNORM;
		case RenderTextureFormat::R8G8Uint: return VK_FORMAT_R8G8_UINT;
		case RenderTextureFormat::R8G8B8A8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
		case RenderTextureFormat::R8G8B8A8Snorm: return VK_FORMAT_R8G8B8A8_SNORM;
		case RenderTextureFormat::R8G8B8A8Uint: return VK_FORMAT_R8G8B8A8_UINT;
		case RenderTextureFormat::R8G8B8A8Srgb: return VK_FORMAT_R8G8B8A8_SRGB;
		case RenderTextureFormat::B8G8R8A8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
		case RenderTextureFormat::B8G8R8A8Srgb: return VK_FORMAT_B8G8R8A8_SRGB;
		case RenderTextureFormat::R16Sfloat: return VK_FORMAT_R16_SFLOAT;
		case RenderTextureFormat::R16G16Sfloat: return VK_FORMAT_R16G16_SFLOAT;
		case RenderTextureFormat::R16Uint: return VK_FORMAT_R16_UINT;
		case RenderTextureFormat::R16Unorm: return VK_FORMAT_R16_UNORM;
		case RenderTextureFormat::R16G16Uint: return VK_FORMAT_R16G16_UINT;
		case RenderTextureFormat::R16G16Unorm: return VK_FORMAT_R16G16_UNORM;
		case RenderTextureFormat::R32Sfloat: return VK_FORMAT_R32_SFLOAT;
		case RenderTextureFormat::R32Uint: return VK_FORMAT_R32_UINT;
		case RenderTextureFormat::R32Sint: return VK_FORMAT_R32_SINT;
		case RenderTextureFormat::B10G11R11Ufloat: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
		case RenderTextureFormat::A2R10G10B10Unorm: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
		case RenderTextureFormat::A2B10G10R10Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
		case RenderTextureFormat::R16G16B16A16Unorm: return VK_FORMAT_R16G16B16A16_UNORM;
		case RenderTextureFormat::R16G16B16A16Snorm: return VK_FORMAT_R16G16B16A16_SNORM;
		case RenderTextureFormat::R16G16B16A16Uint: return VK_FORMAT_R16G16B16A16_UINT;
		case RenderTextureFormat::R16G16B16A16Sint: return VK_FORMAT_R16G16B16A16_SINT;
		case RenderTextureFormat::R16G16B16A16Sfloat: return VK_FORMAT_R16G16B16A16_SFLOAT;
		case RenderTextureFormat::R32G32Sfloat: return VK_FORMAT_R32G32_SFLOAT;
		case RenderTextureFormat::R32G32Uint: return VK_FORMAT_R32G32_UINT;
		case RenderTextureFormat::R32G32Sint: return VK_FORMAT_R32G32_SINT;
		case RenderTextureFormat::R32G32B32A32Sfloat: return VK_FORMAT_R32G32B32A32_SFLOAT;
		case RenderTextureFormat::R32G32B32A32Uint: return VK_FORMAT_R32G32B32A32_UINT;
		case RenderTextureFormat::R32G32B32A32Sint: return VK_FORMAT_R32G32B32A32_SINT;
		case RenderTextureFormat::Unknown: break;
	}
	return VK_FORMAT_UNDEFINED;
}

static RenderTextureVulkanImage* create_render_texture_image(GraphicContext* ctx, const uint64_t* params, VulkanMemory* mem,
                                                             const uint64_t* guest_size)
{
	EXIT_IF(ctx == nullptr || params == nullptr || mem == nullptr);

	const auto width     = params[RenderTextureObject::PARAM_WIDTH];
	const auto height    = params[RenderTextureObject::PARAM_HEIGHT];
	const auto host_width  = params[RenderTextureObject::PARAM_HOST_WIDTH];
	const auto host_height = params[RenderTextureObject::PARAM_HOST_HEIGHT];
	const auto vk_format = static_cast<VkFormat>(VulkanResolveRenderTextureFormat(
	    static_cast<RenderTextureFormat>(params[RenderTextureObject::PARAM_FORMAT])));
	const auto samples    = static_cast<VkSampleCountFlagBits>(params[RenderTextureObject::PARAM_SAMPLES]);
	const auto array_layers = static_cast<uint32_t>(params[RenderTextureObject::PARAM_ARRAY_LAYERS]);
	const auto mip_levels   = static_cast<uint32_t>(params[RenderTextureObject::PARAM_MIP_LEVELS]);
	const bool volume       = params[RenderTextureObject::PARAM_VOLUME] != 0u;
	if (vk_format == VK_FORMAT_UNDEFINED || width == 0 || height == 0 || host_width == 0 || host_height == 0 || array_layers == 0 ||
	    mip_levels == 0 || (mip_levels > 1u && (host_width != width || host_height != height)))
	{
		EXIT("invalid render-texture image description\n");
	}
	if (volume && (mip_levels != 1u || samples != VK_SAMPLE_COUNT_1_BIT || host_width != width || host_height != height))
	{
		EXIT("unsupported volume render target: levels=%u samples=%u guest=%" PRIu64 "x%" PRIu64 " host=%" PRIu64 "x%" PRIu64 "\n",
		     mip_levels, static_cast<uint32_t>(samples), width, height, host_width, host_height);
	}
	VkPhysicalDeviceProperties properties {};
	vkGetPhysicalDeviceProperties(ctx->physical_device, &properties);
	const uint32_t layer_limit = volume ? properties.limits.maxImageDimension3D : properties.limits.maxImageArrayLayers;
	if (array_layers > layer_limit)
	{
		EXIT("render-texture layer count exceeds the device limit: requested=%" PRIu32 " limit=%" PRIu32 "\n", array_layers,
		     layer_limit);
	}

	VulkanResolutionAttachmentRequest capability_request {};
	capability_request.extent       = {static_cast<uint32_t>(host_width), static_cast<uint32_t>(host_height)};
	capability_request.format       = vk_format;
	capability_request.usage        = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
	                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	capability_request.sample_count = samples;
	const auto capability            = EvaluateVulkanResolutionAttachment(ctx, capability_request);
	if (capability.status != VulkanRenderResolutionCapabilityStatus::Success ||
	                     capability.decision.status != RenderResolutionImageCapabilityStatus::Supported) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: capability.status != VulkanRenderResolutionCapabilityStatus::Success || condition ignored (continuing)\n"); }
	VkImageUsageFlags vk_usage = capability_request.usage;
	if (samples == VK_SAMPLE_COUNT_1_BIT)
	{
		auto storage_request = capability_request;
		storage_request.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
		const auto storage_capability = EvaluateVulkanResolutionAttachment(ctx, storage_request);
		if (storage_capability.status == VulkanRenderResolutionCapabilityStatus::Success &&
		    storage_capability.decision.status == RenderResolutionImageCapabilityStatus::Supported)
		{
			vk_usage = storage_request.usage;
		}
	}

	auto* vk_obj = new RenderTextureVulkanImage;
	vk_obj->SetNativeExtent(width, height);
	vk_obj->SetHostExtent(host_width, host_height);
	vk_obj->format = vk_format;
	vk_obj->image  = nullptr;
	vk_obj->samples = samples;
	vk_obj->array_layers = array_layers;
	if (guest_size != nullptr)
	{
		vk_obj->guest_size = *guest_size;
	}
	for (auto& view: vk_obj->image_view)
	{
		view = nullptr;
	}

	// A volume renders its slices through 2D-array views of the 3D image.
	VulkanImageDescriptor image_descriptor {};
	image_descriptor.flags        = volume ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0u;
	image_descriptor.image_type   = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	image_descriptor.extent       = {vk_obj->extent.width, vk_obj->extent.height, volume ? array_layers : 1u};
	image_descriptor.array_layers = volume ? 1u : vk_obj->array_layers;
	image_descriptor.mip_levels   = mip_levels;
	image_descriptor.format = vk_obj->format;
	image_descriptor.samples = vk_obj->samples;
	image_descriptor.usage  = vk_usage;
	auto image_info         = VulkanBuildImageCreateInfo(image_descriptor);
	// Guest memory is untyped: a target rendered in one gamma may be sampled
	// in the other. Only the gamma pair is listed, so the driver keeps its
	// color compression on the target.
	const bool                  allow_r64_atomic = ctx->shader_image_int64_atomics_supported && vk_format == VK_FORMAT_R32G32_UINT;
	const VkFormat              view_formats[2]  = {vk_format, allow_r64_atomic ? VK_FORMAT_R64_UINT : VulkanColorGammaTwin(vk_format)};
	VkImageFormatListCreateInfo format_list {};
	format_list.sType           = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
	format_list.viewFormatCount = 2u;
	format_list.pViewFormats    = view_formats;
	auto mutable_info           = image_info;
	mutable_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | (allow_r64_atomic ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0u);
	mutable_info.pNext = &format_list;
	if (view_formats[1] != VK_FORMAT_UNDEFINED && VulkanImageFormatSupported(ctx, mutable_info))
	{
		image_info              = mutable_info;
		vk_obj->mutable_format  = true;
		vk_obj->r64_atomic_view = allow_r64_atomic;
	}
	if (!VulkanCreateDeviceImage(ctx, image_info, vk_obj, mem))
	{
		EXIT("failed to create render-texture image\n");
	}
	return vk_obj;
}

// The guest addresses every level of a mip-chained target, so levels it never
// renders hold what the CPU wrote there; render passes then update single levels.
// Every array slice holds its own whole chain.
static void fill_render_texture_mip_chain(GraphicContext* ctx, const uint64_t* params, RenderTextureVulkanImage* vk_obj,
                                          uint64_t vaddr, uint64_t size)
{
	const auto      format = static_cast<RenderTextureFormat>(params[RenderTextureObject::PARAM_FORMAT]);
	const uint32_t  layers = vk_obj->array_layers;
	Gen5TextureMipLayout layout {};
	if (!Gen5GetRenderTarget64KBMipLayout(RenderTextureBytesPerElement(format),
	                                      static_cast<uint32_t>(params[RenderTextureObject::PARAM_WIDTH]),
	                                      static_cast<uint32_t>(params[RenderTextureObject::PARAM_HEIGHT]),
	                                      static_cast<uint32_t>(params[RenderTextureObject::PARAM_PITCH]), vk_obj->mip_levels, &layout) ||
	    layers == 0u || layout.tiled.size == 0u || size / layout.tiled.size != layers || size % layout.tiled.size != 0u ||
	    layout.linear_size > UINT32_MAX / layers)
	{
		EXIT("render-target mip chain does not match its guest range: size=0x%" PRIx64 " levels=%u layers=%u\n", size,
		     vk_obj->mip_levels, layers);
	}
	std::vector<uint8_t>    linear(static_cast<size_t>(layout.linear_size) * layers);
	Vector<BufferImageCopy> regions(static_cast<int>(layout.levels * layers));
	for (uint32_t layer = 0; layer < layers; layer++)
	{
		uint8_t* layer_linear = linear.data() + static_cast<size_t>(layout.linear_size) * layer;
		if (!Gen5DetileRenderTarget64KBTextureMipChain(layer_linear, static_cast<size_t>(layout.linear_size),
		                                               reinterpret_cast<const void*>(vaddr + layout.tiled.size * layer), layout.tiled.size,
		                                               layout))
		{
			EXIT("failed to detile a render-target mip chain: size=0x%" PRIx64 " levels=%u layer=%u\n", size, vk_obj->mip_levels, layer);
		}
		for (uint32_t level = 0; level < layout.levels; level++)
		{
			const auto& level_layout = layout.level[level];
			auto&       region       = regions[static_cast<int>(layer * layout.levels + level)];
			region.offset            = static_cast<uint32_t>(layout.linear_size * layer + level_layout.linear_offset);
			region.pitch             = level_layout.element_width;
			region.width             = level_layout.width;
			region.height            = level_layout.height;
			region.dst_level         = level;
			region.dst_array_layer   = layer;
			region.dst_x             = 0;
			region.dst_y             = 0;
		}
	}
	UtilFillImage(ctx, vk_obj, linear.data(), linear.size(), regions, static_cast<uint64_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
}

static void* create_func(GraphicContext* ctx, const uint64_t* params, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
                         VulkanMemory* mem)
{
	KYTY_PROFILER_BLOCK("RenderTextureObject::Create");

	EXIT_IF(vaddr_num != 1 || size == nullptr || vaddr == nullptr);
	auto*      vk_obj = create_render_texture_image(ctx, params, mem, size);
	const auto width  = params[RenderTextureObject::PARAM_WIDTH];
	const auto height = params[RenderTextureObject::PARAM_HEIGHT];

	KYTY_LOG_DEBUG("RenderTextureObject::Create()\n");
	KYTY_LOG_DEBUG("\t mem->requirements.size = %" PRIu64 "\n", mem->requirements.size);
	KYTY_LOG_DEBUG("\t width                  = %" PRIu64 "\n", width);
	KYTY_LOG_DEBUG("\t height                 = %" PRIu64 "\n", height);
	KYTY_LOG_DEBUG("\t size                   = %" PRIu64 "\n", *size);

	// EXIT_NOT_IMPLEMENTED(mem->requirements.size > *size);

	if (vk_obj->mip_levels > 1u)
	{
		fill_render_texture_mip_chain(ctx, params, vk_obj, *vaddr, *size);
	} else
	{
		update_func(ctx, params, vk_obj, vaddr, size, vaddr_num);
	}

	create_render_texture_image_views(ctx, vk_obj);

	return vk_obj;
}

// The same target at another host extent: resample the live image so its
// content survives the extent change.
static void* create_resampled_render_texture(GraphicContext* ctx, CommandBuffer* buffer, const uint64_t* params,
                                             RenderTextureVulkanImage* source, VulkanMemory* mem)
{
	EXIT_IF(buffer == nullptr || source == nullptr || source->guest_size == 0u);
	const uint64_t guest_size = source->guest_size;
	auto*          vk_obj     = create_render_texture_image(ctx, params, mem, &guest_size);

	VkFormatProperties properties {};
	vkGetPhysicalDeviceFormatProperties(ctx->physical_device, vk_obj->format, &properties);
	const bool linear = (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
	UtilBlitImageToImage(buffer, source, vk_obj, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
	                     static_cast<uint64_t>(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));

	create_render_texture_image_views(ctx, vk_obj);
	return vk_obj;
}

static void* create2_func(GraphicContext* ctx, CommandBuffer* buffer, const uint64_t* params, GpuMemoryScenario scenario,
                          const Vector<GpuMemoryObject>& objects, VulkanMemory* mem)
{
	KYTY_PROFILER_BLOCK("RenderTextureObject::CreateFromObjects");

	EXIT_IF(objects.IsEmpty());
	if (scenario == GpuMemoryScenario::Common && objects.Size() == 1 && objects.At(0).type == GpuMemoryObjectType::RenderTexture)
	{
		auto* source = static_cast<RenderTextureVulkanImage*>(objects.At(0).obj);
		EXIT_IF(source == nullptr);
		if (source->array_layers == params[RenderTextureObject::PARAM_ARRAY_LAYERS] &&
		    (source->extent.width != params[RenderTextureObject::PARAM_HOST_WIDTH] ||
		     source->extent.height != params[RenderTextureObject::PARAM_HOST_HEIGHT]))
		{
			return create_resampled_render_texture(ctx, buffer, params, source, mem);
		}
	}
	uint64_t       growing_guest_size = 0;
	const uint64_t* guest_size        = nullptr;
	if (scenario == GpuMemoryScenario::Common && objects.Size() == 1 &&
	    objects.At(0).type == GpuMemoryObjectType::RenderTexture)
	{
		auto* source = static_cast<RenderTextureVulkanImage*>(objects.At(0).obj);
		const auto incoming_layers = params[RenderTextureObject::PARAM_ARRAY_LAYERS];
		EXIT_IF(source == nullptr || source->array_layers == 0u || source->guest_size == 0u ||
		        source->guest_size % source->array_layers != 0u || incoming_layers <= source->array_layers);
		const uint64_t bytes_per_layer = source->guest_size / source->array_layers;
		EXIT_IF(incoming_layers > UINT64_MAX / bytes_per_layer);
		growing_guest_size = bytes_per_layer * incoming_layers;
		guest_size         = &growing_guest_size;
	}
	auto*      vk_obj = create_render_texture_image(ctx, params, mem, guest_size);
	const auto width  = params[RenderTextureObject::PARAM_WIDTH];
	const auto height = params[RenderTextureObject::PARAM_HEIGHT];

	KYTY_LOG_DEBUG("RenderTextureObject::CreateFromObjects()\n");
	KYTY_LOG_DEBUG("\t mem->requirements.size = %" PRIu64 "\n", mem->requirements.size);
	KYTY_LOG_DEBUG("\t width                  = %" PRIu64 "\n", width);
	KYTY_LOG_DEBUG("\t height                 = %" PRIu64 "\n", height);
	// KYTY_LOG_DEBUG("\t size                   = %" PRIu64 "\n", *size);

	// EXIT_NOT_IMPLEMENTED(mem->requirements.size > *size);

	update2_func(ctx, buffer, params, vk_obj, scenario, objects);

	create_render_texture_image_views(ctx, vk_obj);

	return vk_obj;
}

static void delete_func(GraphicContext* ctx, void* obj, VulkanMemory* mem)
{
	KYTY_PROFILER_BLOCK("RenderTextureObject::delete_func");

	auto* vk_obj = reinterpret_cast<RenderTextureVulkanImage*>(obj);

	EXIT_IF(vk_obj == nullptr);
	EXIT_IF(ctx == nullptr);

	DeleteDescriptor(vk_obj);

	DeleteFramebuffer(vk_obj);

	for (auto image_view: vk_obj->image_view)
	{
		if (image_view != nullptr)
		{
			vkDestroyImageView(ctx->device, image_view, nullptr);
		}
	}

	UtilAwaitImageFill(vk_obj);
	vkDestroyImage(ctx->device, vk_obj->image, nullptr);

	VulkanFree(ctx, mem);

	delete vk_obj;
}

static GpuWritebackResult write_back(GraphicContext* ctx, const uint64_t* params, void* obj, const uint64_t* vaddr, const uint64_t* size,
                                     int vaddr_num)
{
	KYTY_PROFILER_BLOCK("RenderTextureObject::write_back");

	EXIT_IF(ctx == nullptr);
	EXIT_IF(obj == nullptr);
	EXIT_IF(vaddr == nullptr || size == nullptr || vaddr_num != 1);

	bool tiled = (params[RenderTextureObject::PARAM_TILED] != 0);
	auto pitch = params[RenderTextureObject::PARAM_PITCH];
	auto width = params[RenderTextureObject::PARAM_WIDTH];

	EXIT_IF(!(params[RenderTextureObject::PARAM_WRITE_BACK] != 0));

	if (tiled) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: tiled condition ignored (continuing)\n"); }
	if (width != pitch) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: width != pitch condition ignored (continuing)\n"); }

	auto* vk_obj = reinterpret_cast<RenderTextureVulkanImage*>(obj);
	if (vk_obj->samples != VK_SAMPLE_COUNT_1_BIT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: vk_obj->samples != VK_SAMPLE_COUNT_1_BIT condition ignored (continuing)\n"); }

	UtilFillBuffer(ctx, reinterpret_cast<void*>(*vaddr), *size, pitch, vk_obj,
	               static_cast<uint64_t>(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
	const uint64_t changed_pages = *size / 4096u + ((*size % 4096u) == 0u ? 0u : 1u);
	return {.changed_pages = changed_pages, .copied_bytes = *size, .content_changed = true};
}

bool RenderTextureObject::Equal(const uint64_t* other) const
{
	return (params[PARAM_FORMAT] == other[PARAM_FORMAT] && params[PARAM_WIDTH] == other[PARAM_WIDTH] &&
	        params[PARAM_HEIGHT] == other[PARAM_HEIGHT] && params[PARAM_TILED] == other[PARAM_TILED] &&
	        params[PARAM_NEO] == other[PARAM_NEO] && params[PARAM_PITCH] == other[PARAM_PITCH] &&
	        params[PARAM_WRITE_BACK] == other[PARAM_WRITE_BACK] && params[PARAM_SAMPLES] == other[PARAM_SAMPLES] &&
	        params[PARAM_ARRAY_LAYERS] == other[PARAM_ARRAY_LAYERS] && params[PARAM_HOST_WIDTH] == other[PARAM_HOST_WIDTH] &&
	        params[PARAM_HOST_HEIGHT] == other[PARAM_HOST_HEIGHT] && params[PARAM_MIP_LEVELS] == other[PARAM_MIP_LEVELS] &&
	        params[PARAM_VOLUME] == other[PARAM_VOLUME]);
}

GpuObject::create_func_t RenderTextureObject::GetCreateFunc() const
{
	return create_func;
}

GpuObject::create_from_objects_func_t RenderTextureObject::GetCreateFromObjectsFunc() const
{
	return create2_func;
}

GpuObject::delete_func_t RenderTextureObject::GetDeleteFunc() const
{
	return delete_func;
}

GpuObject::update_func_t RenderTextureObject::GetUpdateFunc() const
{
	return update_func;
}

GpuObject::write_back_func_t RenderTextureObject::GetWriteBackFunc() const
{
	bool wb = (params[RenderTextureObject::PARAM_WRITE_BACK] != 0);
	return (wb ? write_back : nullptr);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
