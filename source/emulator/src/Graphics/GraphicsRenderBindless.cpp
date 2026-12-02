#include "GraphicsRenderBindless.h"

#include "GraphicsRenderInternal.h"

#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/VirtualMemory.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/Gen5TextureArrayLayout.h"
#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/Gen5TextureVolumeLayout.h"
#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/GuestTextureLayout.h"
#include "Emulator/Graphics/Objects/DepthStencilBuffer.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/RenderTexture.h"
#include "Emulator/Graphics/Objects/StorageTexture.h"
#include "Emulator/Graphics/Objects/Texture.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/Objects/VulkanImageBuilder.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"
#include "Emulator/Graphics/Tile.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Kernel/Memory.h"
#include "Emulator/Log.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstring>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

bool WordsAllZero(const uint32_t* words, size_t count)
{
	for (size_t i = 0; i < count; ++i)
	{
		if (words[i] != 0u)
		{
			return false;
		}
	}
	return true;
}

uint32_t BindlessSampledViewMinLod(uint32_t min_lod, const VulkanImageViewDescriptor& view, uint32_t image_levels)
{
	const uint32_t level_count =
	    view.level_count == VK_REMAINING_MIP_LEVELS ? image_levels - view.base_mip_level : view.level_count;
	if (min_lod <= view.base_mip_level * 256u || level_count == 0u)
	{
		return 0u;
	}
	return std::min(min_lod, (view.base_mip_level + level_count - 1u) * 256u);
}

// Fast candidate check for a raw 8-dword Gen5 T# in a descriptor heap.
// Returns true and outputs (guest_addr, guest_size) when the slot describes a supported sampled image.
bool ParseCandidateGen5TSharp(const uint32_t words[8], uint64_t* guest_addr_out, uint64_t* guest_size_out)
{
	if (!Config::IsNextGen() || WordsAllZero(words, 8))
	{
		return false;
	}
	ShaderTextureResource r {};
	std::memcpy(r.fields, words, sizeof(r.fields));
	const uint64_t addr = r.Base40();
	if (addr == 0u)
	{
		return false;
	}
	const uint8_t  type = r.Type();
	const uint32_t tile = static_cast<uint32_t>(r.TileMode());
	const uint16_t fmt  = static_cast<uint16_t>(r.Format());
	if (!ShaderGen5TextureTypeIsImage(type))
	{
		return false;
	}
	if (tile != 0u && tile != 1u && tile != 5u && tile != 9u && tile != 24u && tile != 27u)
	{
		return false;
	}
	if (!VulkanSupportsGen5ImageFormat(GuestImageUsage::Sampled, fmt))
	{
		return false;
	}
	const auto numeric = VulkanGen5ImageNumericType(fmt);
	if (numeric == GuestImageNumericType::Unsupported || numeric == GuestImageNumericType::SignedInteger)
	{
		return false;
	}
	const auto     shape             = ShaderGen5SampledTextureShapeForType(type);
	const bool     three_dimensional = (shape == ShaderGen5SampledTextureShape::ThreeDimensional);
	const bool     arrayed_2d        = (shape == ShaderGen5SampledTextureShape::TwoDimensionalArray);
	const uint32_t width             = static_cast<uint32_t>(r.Width5()) + 1u;
	uint32_t       height            = static_cast<uint32_t>(r.Height5()) + 1u;
	if (type == 12u)
	{
		height = 1u;
		if (tile != 0u || ShaderGen5TextureIsBlockCompressed(fmt))
		{
			return false;
		}
	}
	const uint32_t depth  = (three_dimensional || arrayed_2d) ? static_cast<uint32_t>(r.Depth()) + 1u : 1u;
	const uint32_t levels = static_cast<uint32_t>(r.MaxMip()) + 1u;
	uint32_t       pitch  = 0u;
	if (tile == 27u)
	{
		pitch = TileAlign64KBPitch(width, ShaderGen5TextureBytesPerElement(fmt));
	} else if (tile == 9u && ShaderGen5TextureIsBlockCompressed(fmt))
	{
		pitch = width;
	} else if (tile == 9u || tile == 24u)
	{
		pitch = TileAlign64KBPitch(width, ShaderGen5TextureBytesPerElement(fmt));
	} else if (!three_dimensional && (tile == 5u || tile == 1u))
	{
		pitch = width;
	} else
	{
		pitch = ShaderGen5ResolveLinearPitch(width, fmt, type, r.fields[4]);
	}
	if (pitch == 0u)
	{
		return false;
	}
	TileSizeAlign size {};
	const bool    check_depth = (tile == 24u);
	if (!three_dimensional && !arrayed_2d && (tile == 5u || tile == 1u) && levels > 1u)
	{
		Gen5TextureMipLayout mip_layout {};
		const auto           get_layout = (tile == 5u) ? Gen5GetStandard4KBTextureMipLayout : Gen5GetStandard256BTextureMipLayout;
		if (!get_layout(fmt, width, height, pitch, levels, &mip_layout))
		{
			return false;
		}
		size = mip_layout.tiled;
	} else if (three_dimensional)
	{
		Gen5TextureVolumeLayout volume_layout {};
		if (!Gen5GetVolumeTextureLayout(fmt, width, height, depth, pitch, levels, tile, &volume_layout))
		{
			return false;
		}
		size = volume_layout.tiled;
	} else if (arrayed_2d && !check_depth)
	{
		Gen5TextureArrayLayout array_layout {};
		if (!Gen5GetTextureArrayLayout(fmt, width, height, pitch, levels, tile, depth, &array_layout))
		{
			return false;
		}
		size.size  = static_cast<uint32_t>(array_layout.tiled_size);
		size.align = array_layout.tiled_slice.align;
	} else if (!TileTryGetTextureSize2(fmt, width, height, pitch, levels, tile, &size, nullptr, nullptr))
	{
		// Heap words are probed, not known T#s: one the sizer cannot lay out is not a sampled image.
		return false;
	}
	if (size.size == 0u)
	{
		return false;
	}
	*guest_addr_out = addr;
	*guest_size_out = size.size;
	return true;
}

bool ImageIsActiveAttachmentOrStorage(const VulkanImage* img, const VulkanImage* stencil_attached_depth,
                                      const RenderColorInfo* pass_color, VulkanImage* const* storage_images, int storage_images_num)
{
	if (img == nullptr)
	{
		return true;
	}
	if (stencil_attached_depth != nullptr && (img == stencil_attached_depth || img->image == stencil_attached_depth->image))
	{
		return true;
	}
	if (pass_color != nullptr)
	{
		for (uint32_t i = 0; i < pass_color->targets_num && i < RenderColorInfo::TARGETS_MAX; ++i)
		{
			const auto* att = pass_color->attachment[i].vulkan_buffer;
			if (att != nullptr && (img == att || img->image == att->image))
			{
				return true;
			}
		}
	}
	if (storage_images != nullptr)
	{
		for (int i = 0; i < storage_images_num; ++i)
		{
			if (storage_images[i] != nullptr && (img == storage_images[i] || img->image == storage_images[i]->image))
			{
				return true;
			}
		}
	}
	return false;
}

uint64_t ClampMappedHeapBytes(uint64_t base, uint64_t requested_bytes, uint64_t max_bytes)
{
	if (base == 0u || max_bytes == 0u)
	{
		return 0u;
	}
	uint64_t limit = (requested_bytes != 0u) ? std::min(requested_bytes, max_bytes) : max_bytes;
	Kernel::Memory::KernelMappedRange mapped {};
	if (Kernel::Memory::KernelQueryMappedRange(base, 4096u, &mapped) && mapped.size > 0u && base >= mapped.base)
	{
		const uint64_t avail = mapped.base + mapped.size - base;
		if (requested_bytes == 0u)
		{
			limit = std::min(limit, avail);
		}
	}
	return limit;
}

} // namespace

void BindlessHeapCache::EnsureLayoutAndPoolLocked(GraphicContext* gctx)
{
	if (m_layout != VK_NULL_HANDLE)
	{
		return;
	}
	EXIT_IF(gctx == nullptr || gctx->device == VK_NULL_HANDLE);
	if (!gctx->bindless_descriptors_supported || gctx->bindless_max_sampled_images == 0u || gctx->bindless_max_samplers == 0u)
	{
		EXIT("bindless descriptor heap requires Vulkan 1.2 descriptor indexing features\n");
	}
	m_max_sampled_images = gctx->bindless_max_sampled_images;
	m_max_storage_images = gctx->bindless_max_storage_images;
	m_max_samplers       = gctx->bindless_max_samplers;

	constexpr VkShaderStageFlags kAllStages =
	    VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	constexpr VkDescriptorBindingFlags kBindlessFlags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
	                                                    VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
	                                                    VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;

	const uint32_t               binding_count = m_max_storage_images > 0u ? 15u : 9u;
	VkDescriptorSetLayoutBinding bindings[15]  = {};
	VkDescriptorBindingFlags     flags[15]     = {};
	for (uint32_t i = 0; i < 6u; ++i)
	{
		bindings[i].binding         = i;
		bindings[i].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		bindings[i].descriptorCount = m_max_sampled_images;
		bindings[i].stageFlags      = kAllStages;
		flags[i]                    = kBindlessFlags;
	}
	bindings[6].binding         = 6u;
	bindings[6].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
	bindings[6].descriptorCount = m_max_samplers;
	bindings[6].stageFlags      = kAllStages;
	flags[6]                    = kBindlessFlags;

	bindings[7].binding         = 7u;
	bindings[7].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	bindings[7].descriptorCount = 1u;
	bindings[7].stageFlags      = kAllStages;
	flags[7]                    = 0u;

	bindings[8].binding         = 8u;
	bindings[8].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	bindings[8].descriptorCount = 1u;
	bindings[8].stageFlags      = kAllStages;
	flags[8]                    = 0u;

	if (m_max_storage_images > 0u)
	{
		for (uint32_t i = 0; i < 6u; ++i)
		{
			bindings[9u + i].binding         = 9u + i;
			bindings[9u + i].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			bindings[9u + i].descriptorCount = m_max_storage_images;
			bindings[9u + i].stageFlags      = kAllStages;
			flags[9u + i]                    = kBindlessFlags;
		}
	}

	VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info {};
	flags_info.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
	flags_info.bindingCount  = binding_count;
	flags_info.pBindingFlags = flags;

	VkDescriptorSetLayoutCreateInfo layout_info {};
	layout_info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layout_info.pNext        = &flags_info;
	layout_info.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
	layout_info.bindingCount = binding_count;
	layout_info.pBindings    = bindings;

	const VkResult layout_res = vkCreateDescriptorSetLayout(gctx->device, &layout_info, nullptr, &m_layout);
	if (layout_res != VK_SUCCESS || m_layout == VK_NULL_HANDLE)
	{
		EXIT("vkCreateDescriptorSetLayout failed for bindless heap: VkResult=%d\n", static_cast<int>(layout_res));
	}

	const uint32_t       pool_size_count = m_max_storage_images > 0u ? 4u : 3u;
	VkDescriptorPoolSize pool_sizes[4]   = {};
	pool_sizes[0].type            = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	pool_sizes[0].descriptorCount = 6u * m_max_sampled_images * MAX_HEAPS;
	pool_sizes[1].type            = VK_DESCRIPTOR_TYPE_SAMPLER;
	pool_sizes[1].descriptorCount = m_max_samplers * MAX_HEAPS;
	pool_sizes[2].type            = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	pool_sizes[2].descriptorCount = 2u * MAX_HEAPS;
	if (m_max_storage_images > 0u)
	{
		pool_sizes[3].type            = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		pool_sizes[3].descriptorCount = 6u * m_max_storage_images * MAX_HEAPS;
	}

	VkDescriptorPoolCreateInfo pool_info {};
	pool_info.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pool_info.flags         = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	pool_info.maxSets       = MAX_HEAPS;
	pool_info.poolSizeCount = pool_size_count;
	pool_info.pPoolSizes    = pool_sizes;

	const VkResult pool_res = vkCreateDescriptorPool(gctx->device, &pool_info, nullptr, &m_pool);
	if (pool_res != VK_SUCCESS || m_pool == VK_NULL_HANDLE)
	{
		EXIT("vkCreateDescriptorPool failed for bindless heap: VkResult=%d\n", static_cast<int>(pool_res));
	}
}

VkDescriptorSetLayout BindlessHeapCache::GetDescriptorSetLayout()
{
	Core::LockGuard lock(m_mutex);
	auto*           gctx = g_render_ctx != nullptr ? g_render_ctx->GetGraphicCtx() : nullptr;
	EnsureLayoutAndPoolLocked(gctx);
	return m_layout;
}

void BindlessHeapCache::AttachSamplerHeapLocked(Heap& heap, uint64_t samp_base, uint64_t samp_bytes)
{
	if (samp_base == 0u)
	{
		return;
	}
	const uint64_t eff_bytes = ClampMappedHeapBytes(samp_base, samp_bytes, static_cast<uint64_t>(m_max_samplers) * 16u);
	const uint32_t slots     = static_cast<uint32_t>(std::min<uint64_t>(eff_bytes / 16u, m_max_samplers));
	if (slots == 0u)
	{
		return;
	}
	heap.samp_base  = samp_base;
	heap.samp_bytes = static_cast<uint64_t>(slots) * 16u;
	heap.samp_slots = slots;
	heap.samp_state.assign(slots, SamplerSlotState {});
	std::memset(heap.sampler_valid_mask, 0, sizeof(heap.sampler_valid_mask));
	heap.header_dirty = true;
	auto& tracker     = GpuDirtyPageTracker::Instance();
	if (tracker.Enabled())
	{
		heap.samp_dirty_registered = tracker.RegisterRange(static_cast<uintptr_t>(heap.samp_base), static_cast<size_t>(heap.samp_bytes));
	}
}

BindlessHeapCache::Heap* BindlessHeapCache::FindOrCreateHeapLocked(GraphicContext* gctx, const ShaderBindResources& bind)
{
	const auto&    bh        = bind.bindless_heap;
	const uint64_t tex_base  = bh.uses_texture_heap ? bh.texture_heap_base : 0u;
	const uint64_t tex_bytes =
	    bh.uses_texture_heap ? ClampMappedHeapBytes(tex_base, bh.texture_heap_bytes, static_cast<uint64_t>(m_max_sampled_images) * 32u)
	                         : 0u;
	const uint32_t tex_slots = static_cast<uint32_t>(std::min<uint64_t>(tex_bytes / 32u, m_max_sampled_images));
	const uint64_t norm_tex_bytes = static_cast<uint64_t>(tex_slots) * 32u;

	const uint64_t samp_base = bh.uses_sampler_heap ? bh.sampler_heap_base : 0u;
	const uint64_t samp_bytes =
	    bh.uses_sampler_heap ? ClampMappedHeapBytes(samp_base, bh.sampler_heap_bytes, static_cast<uint64_t>(m_max_samplers) * 16u) : 0u;
	const uint32_t samp_slots      = static_cast<uint32_t>(std::min<uint64_t>(samp_bytes / 16u, m_max_samplers));
	const uint64_t norm_samp_bytes = static_cast<uint64_t>(samp_slots) * 16u;

	// A window that starts inside a heap reads the same guest words through it: its shader counts slots
	// from the heap base. A window of known size must also end inside the heap.
	const auto holds = [](uint64_t heap_base, uint64_t heap_bytes, uint64_t base, uint64_t known_bytes, uint64_t stride)
	{
		const uint64_t delta = base - heap_base;
		return base >= heap_base && delta < heap_bytes && delta % stride == 0u && known_bytes <= heap_bytes - delta;
	};
	const uint64_t known_tex_bytes  = bh.texture_heap_bytes != 0u ? norm_tex_bytes : 0u;
	const uint64_t known_samp_bytes = bh.sampler_heap_bytes != 0u ? norm_samp_bytes : 0u;
	for (auto* existing: m_heaps)
	{
		const bool tex_ok  = !bh.uses_texture_heap || holds(existing->tex_base, existing->tex_bytes, tex_base, known_tex_bytes, 32u);
		const bool samp_ok = !bh.uses_sampler_heap || existing->samp_base == 0u ||
		                     holds(existing->samp_base, existing->samp_bytes, samp_base, known_samp_bytes, 16u);
		if (tex_ok && samp_ok)
		{
			if (bh.uses_sampler_heap && existing->samp_base == 0u && samp_slots > 0u)
			{
				AttachSamplerHeapLocked(*existing, samp_base, norm_samp_bytes);
			}
			return existing;
		}
	}

	if (m_heaps.size() >= MAX_HEAPS)
	{
		EXIT("bindless descriptor heap limit (%u) exceeded: tex=0x%012" PRIx64 " bytes=%" PRIu64 "\n", MAX_HEAPS, tex_base, norm_tex_bytes);
	}

	auto* heap      = new Heap;
	heap->tex_base  = tex_base;
	heap->tex_bytes = norm_tex_bytes;
	heap->tex_slots = tex_slots;
	heap->tex_state.resize(tex_slots);

	VkDescriptorSetAllocateInfo alloc_info {};
	alloc_info.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	alloc_info.descriptorPool     = m_pool;
	alloc_info.descriptorSetCount = 1u;
	alloc_info.pSetLayouts        = &m_layout;
	const VkResult alloc_res      = vkAllocateDescriptorSets(gctx->device, &alloc_info, &heap->descriptor_set);
	if (alloc_res != VK_SUCCESS || heap->descriptor_set == VK_NULL_HANDLE)
	{
		EXIT("vkAllocateDescriptorSets failed for bindless heap: VkResult=%d\n", static_cast<int>(alloc_res));
	}

	const uint64_t meta_bytes = static_cast<uint64_t>(META_HEADER_WORDS + m_max_sampled_images) * sizeof(uint32_t);
	heap->meta_buf.usage           = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	heap->meta_buf.memory.property = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
	VulkanCreateBuffer(gctx, meta_bytes, &heap->meta_buf);

	const uint64_t miss_bytes = static_cast<uint64_t>(1u + MISS_RING_ENTRIES) * sizeof(uint32_t);
	heap->miss_buf.usage           = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	heap->miss_buf.memory.property = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VulkanCreateBuffer(gctx, miss_bytes, &heap->miss_buf);
	void* mapped = nullptr;
	VulkanMapMemory(gctx, &heap->miss_buf.memory, &mapped);
	EXIT_IF(mapped == nullptr);
	heap->miss_mapped = static_cast<uint32_t*>(mapped);
	std::memset(heap->miss_mapped, 0, static_cast<size_t>(miss_bytes));

	VkDescriptorBufferInfo meta_info {heap->meta_buf.buffer, 0u, meta_bytes};
	VkDescriptorBufferInfo miss_info {heap->miss_buf.buffer, 0u, miss_bytes};
	VkWriteDescriptorSet   writes[2] = {};
	writes[0].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[0].dstSet          = heap->descriptor_set;
	writes[0].dstBinding      = 7u;
	writes[0].descriptorCount = 1u;
	writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[0].pBufferInfo     = &meta_info;
	writes[1].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[1].dstSet          = heap->descriptor_set;
	writes[1].dstBinding      = 8u;
	writes[1].descriptorCount = 1u;
	writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[1].pBufferInfo     = &miss_info;
	vkUpdateDescriptorSets(gctx->device, 2u, writes, 0u, nullptr);

	auto& tracker = GpuDirtyPageTracker::Instance();
	if (tracker.Enabled() && heap->tex_bytes > 0u)
	{
		heap->tex_dirty_registered = tracker.RegisterRange(static_cast<uintptr_t>(heap->tex_base), static_cast<size_t>(heap->tex_bytes));
	}
	if (bh.uses_sampler_heap && samp_slots > 0u)
	{
		AttachSamplerHeapLocked(*heap, samp_base, norm_samp_bytes);
	}
	m_heaps.push_back(heap);
	KYTY_LOG_DEBUG("BindlessHeapCache: created heap tex=0x%012" PRIx64 " (%u slots) samp=0x%012" PRIx64 " (%u slots)\n",
	               heap->tex_base, heap->tex_slots, heap->samp_base, heap->samp_slots);
	return heap;
}

void BindlessHeapCache::UnbindSlotLocked(Heap& heap, uint32_t slot, uint32_t new_meta)
{
	auto& st = heap.tex_state[slot];
	if (st.image_id != 0u)
	{
		const auto it = heap.slots_by_image.find(st.image_id);
		if (it != heap.slots_by_image.end())
		{
			auto& vec = it->second;
			vec.erase(std::remove(vec.begin(), vec.end(), slot), vec.end());
			if (vec.empty())
			{
				heap.slots_by_image.erase(it);
				heap.gpu_owned_images.erase(st.image_id);
			}
		}
	}
	st.image           = nullptr;
	st.image_id        = 0u;
	st.vk_view         = VK_NULL_HANDLE;
	st.storage_vk_view = VK_NULL_HANDLE;
	st.vk_layout       = VK_IMAGE_LAYOUT_UNDEFINED;
	st.gpu_owned       = false;
	if (st.meta_class != new_meta)
	{
		st.meta_class                  = new_meta;
		heap.pending_meta_updates[slot] = new_meta;
	}
}

void BindlessHeapCache::BindSlotLocked(Heap& heap, uint32_t slot, const ResolvedSlot& resolved,
                                       std::vector<VkDescriptorImageInfo>* image_infos, std::vector<VkWriteDescriptorSet>* writes)
{
	auto& st = heap.tex_state[slot];
	if (resolved.meta_class < 1u || resolved.meta_class > 6u || resolved.image == nullptr || resolved.vk_view == VK_NULL_HANDLE)
	{
		UnbindSlotLocked(heap, slot, resolved.meta_class);
		return;
	}
	const uint64_t new_id = resolved.image->memory.unique_id;
	if (st.meta_class == resolved.meta_class && st.image == resolved.image && st.image_id == new_id &&
	    st.vk_view == resolved.vk_view && st.storage_vk_view == resolved.storage_vk_view && st.vk_layout == resolved.vk_layout)
	{
		return;
	}
	if (st.image_id != 0u && st.image_id != new_id)
	{
		const auto it = heap.slots_by_image.find(st.image_id);
		if (it != heap.slots_by_image.end())
		{
			auto& vec = it->second;
			vec.erase(std::remove(vec.begin(), vec.end(), slot), vec.end());
			if (vec.empty())
			{
				heap.slots_by_image.erase(it);
				heap.gpu_owned_images.erase(st.image_id);
			}
		}
	}
	if (st.image_id != new_id)
	{
		heap.slots_by_image[new_id].push_back(slot);
	}
	if (resolved.gpu_owned)
	{
		heap.gpu_owned_images[new_id] = resolved.image;
	}
	st.image           = resolved.image;
	st.image_id        = new_id;
	st.vk_view         = resolved.vk_view;
	st.storage_vk_view = resolved.storage_vk_view;
	st.vk_layout       = resolved.vk_layout;
	st.gpu_owned       = resolved.gpu_owned;
	st.meta_class      = resolved.meta_class;
	heap.pending_meta_updates[slot] = resolved.meta_class;

	const size_t info_idx = image_infos->size();
	image_infos->push_back({VK_NULL_HANDLE, resolved.vk_view, resolved.vk_layout});
	VkWriteDescriptorSet w {};
	w.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	w.dstSet          = heap.descriptor_set;
	w.dstBinding      = resolved.meta_class - 1u;
	w.dstArrayElement = slot;
	w.descriptorCount = 1u;
	w.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	// pImageInfo is patched once all pushes finish (vector reallocation safety).
	w.pImageInfo      = reinterpret_cast<const VkDescriptorImageInfo*>(info_idx);
	writes->push_back(w);

	if (resolved.storage_vk_view != VK_NULL_HANDLE && slot < m_max_storage_images)
	{
		const size_t sinfo_idx = image_infos->size();
		image_infos->push_back({VK_NULL_HANDLE, resolved.storage_vk_view, VK_IMAGE_LAYOUT_GENERAL});
		VkWriteDescriptorSet sw {};
		sw.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		sw.dstSet          = heap.descriptor_set;
		sw.dstBinding      = 9u + (resolved.meta_class - 1u);
		sw.dstArrayElement = slot;
		sw.descriptorCount = 1u;
		sw.descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		sw.pImageInfo      = reinterpret_cast<const VkDescriptorImageInfo*>(sinfo_idx);
		writes->push_back(sw);
	}
}

void BindlessHeapCache::SyncTextureHeapGuestBytesLocked(Heap& heap)
{
	if (heap.tex_slots == 0u || heap.tex_base == 0u)
	{
		return;
	}
	auto&      tracker      = GpuDirtyPageTracker::Instance();
	const bool initial_scan = !heap.meta_initialized;

	if (!initial_scan && heap.tex_dirty_registered && tracker.Enabled())
	{
		const uint64_t ev = tracker.EvidenceVersion();
		if (ev == heap.tex_evidence_version)
		{
			return;
		}
		heap.tex_evidence_version = ev;
		if (!tracker.ChangedSince(static_cast<uintptr_t>(heap.tex_base), static_cast<size_t>(heap.tex_bytes), heap.tex_dirty_snapshot))
		{
			return;
		}
	}

	const uint64_t page_size  = tracker.Enabled() ? tracker.PageSize() : 4096u;
	const size_t   page_count = (heap.tex_dirty_registered && tracker.Enabled())
	                                ? tracker.PageCount(static_cast<uintptr_t>(heap.tex_base), static_cast<size_t>(heap.tex_bytes))
	                                : 0u;
	std::vector<uint64_t> cur_gens;
	bool                  use_page_diff = false;
	if (!initial_scan && page_count > 0u && heap.tex_page_gens.size() == page_count)
	{
		cur_gens.resize(page_count);
		use_page_diff = tracker.PageGenerations(static_cast<uintptr_t>(heap.tex_base), static_cast<size_t>(heap.tex_bytes),
		                                        cur_gens.data(), cur_gens.size());
	}

	const auto scan_slot_range = [&](uint32_t first_slot, uint32_t end_slot)
	{
		const uint32_t clamped_end = std::min(end_slot, heap.tex_slots);
		if (first_slot >= clamped_end)
		{
			return;
		}
		const uint64_t range_addr  = heap.tex_base + static_cast<uint64_t>(first_slot) * 32u;
		const uint64_t range_bytes = static_cast<uint64_t>(clamped_end - first_slot) * 32u;
		if (!Core::VirtualMemory::IsRangeReadable(range_addr, range_bytes))
		{
			return;
		}
		const auto* src = reinterpret_cast<const uint32_t*>(range_addr);
		for (uint32_t slot = first_slot; slot < clamped_end; ++slot)
		{
			const uint32_t* words = src + static_cast<size_t>(slot - first_slot) * 8u;
			auto&           st    = heap.tex_state[slot];
			if (!initial_scan && std::memcmp(st.tsharp, words, sizeof(st.tsharp)) == 0)
			{
				continue;
			}
			std::memcpy(st.tsharp, words, sizeof(st.tsharp));
			uint64_t gaddr = 0u;
			uint64_t gsize = 0u;
			const bool valid = ParseCandidateGen5TSharp(words, &gaddr, &gsize);
			if (valid)
			{
				if (st.guest_addr != gaddr || st.guest_size != gsize)
				{
					st.guest_addr       = gaddr;
					st.guest_size       = gsize;
					heap.addr_index_dirty = true;
				}
				UnbindSlotLocked(heap, slot, 0u);
				// Note: UnbindSlotLocked sets meta_class = 0 and records pending_meta_updates[slot] = 0
				// (even on initial_scan where meta_class started at 7).
			} else
			{
				if (st.guest_addr != 0u || st.guest_size != 0u)
				{
					st.guest_addr         = 0u;
					st.guest_size         = 0u;
					heap.addr_index_dirty = true;
				}
				UnbindSlotLocked(heap, slot, 7u);
			}
		}
	};

	if (use_page_diff && page_size > 0u)
	{
		const uint64_t first_page_base = heap.tex_base & ~(page_size - 1u);
		for (size_t p = 0; p < page_count; ++p)
		{
			if (cur_gens[p] == heap.tex_page_gens[p])
			{
				continue;
			}
			const uint64_t p_start = first_page_base + static_cast<uint64_t>(p) * page_size;
			const uint64_t p_end   = p_start + page_size;
			const uint64_t lo      = std::max(p_start, heap.tex_base);
			const uint64_t hi      = std::min(p_end, heap.tex_base + heap.tex_bytes);
			if (lo < hi)
			{
				const uint32_t s0 = static_cast<uint32_t>((lo - heap.tex_base) / 32u);
				const uint32_t s1 = static_cast<uint32_t>((hi - heap.tex_base + 31u) / 32u);
				scan_slot_range(s0, s1);
				(void)tracker.Rearm(static_cast<uintptr_t>(p_start), static_cast<size_t>(page_size));
			}
			heap.tex_page_gens[p] = cur_gens[p];
		}
	} else
	{
		scan_slot_range(0u, heap.tex_slots);
		if (heap.tex_dirty_registered && tracker.Enabled())
		{
			(void)tracker.PrepareForRead(static_cast<uintptr_t>(heap.tex_base), static_cast<size_t>(heap.tex_bytes));
			if (page_count > 0u)
			{
				heap.tex_page_gens.resize(page_count);
				(void)tracker.PageGenerations(static_cast<uintptr_t>(heap.tex_base), static_cast<size_t>(heap.tex_bytes),
				                              heap.tex_page_gens.data(), heap.tex_page_gens.size());
			}
		}
	}

	if (heap.tex_dirty_registered && tracker.Enabled())
	{
		heap.tex_dirty_snapshot   = tracker.SnapshotGeneration(static_cast<uintptr_t>(heap.tex_base), static_cast<size_t>(heap.tex_bytes));
		heap.tex_evidence_version = tracker.EvidenceVersion();
	}
}

void BindlessHeapCache::SyncSamplerHeapLocked(GraphicContext* gctx, Heap& heap)
{
	if (heap.samp_slots == 0u || heap.samp_base == 0u)
	{
		return;
	}
	auto& tracker = GpuDirtyPageTracker::Instance();
	if (!heap.header_dirty && heap.samp_dirty_registered && tracker.Enabled())
	{
		const uint64_t ev = tracker.EvidenceVersion();
		if (ev == heap.samp_evidence_version)
		{
			return;
		}
		heap.samp_evidence_version = ev;
		if (!tracker.ChangedSince(static_cast<uintptr_t>(heap.samp_base), static_cast<size_t>(heap.samp_bytes), heap.samp_dirty_snapshot))
		{
			return;
		}
	}
	if (!Core::VirtualMemory::IsRangeReadable(heap.samp_base, heap.samp_bytes))
	{
		return;
	}
	const auto* src             = reinterpret_cast<const uint32_t*>(heap.samp_base);
	const auto& enabled_sampler = gctx->enabled_sampler_features;

	std::vector<VkDescriptorImageInfo> infos;
	std::vector<VkWriteDescriptorSet>  writes;
	bool                               mask_changed = false;

	for (uint32_t slot = 0; slot < heap.samp_slots; ++slot)
	{
		const uint32_t* words = src + static_cast<size_t>(slot) * 4u;
		auto&           st    = heap.samp_state[slot];
		if (!heap.header_dirty && std::memcmp(st.ssharp, words, sizeof(st.ssharp)) == 0)
		{
			continue;
		}
		std::memcpy(st.ssharp, words, sizeof(st.ssharp));
		bool      valid      = false;
		VkSampler vk_sampler = VK_NULL_HANDLE;
		if (!WordsAllZero(words, 4))
		{
			ShaderSamplerResource r {};
			std::memcpy(r.fields, words, sizeof(r.fields));
			VkSamplerAddressMode addr[3] {};
			const bool addr_ok =
			    VulkanResolveSamplerAddressMode(State::ResolveSamplerAddressMode(r.ClampX()), enabled_sampler, r.ForceUnormCoords(), &addr[0]) &&
			    VulkanResolveSamplerAddressMode(State::ResolveSamplerAddressMode(r.ClampY()), enabled_sampler, r.ForceUnormCoords(), &addr[1]) &&
			    VulkanResolveSamplerAddressMode(State::ResolveSamplerAddressMode(r.ClampZ()), enabled_sampler, r.ForceUnormCoords(), &addr[2]);
			const auto op = (r.DepthCompareFunc() != 0u && r.DepthCompareFunc() != 7u) ? State::ImageSampleOperation::DepthReference
			                                                                           : State::ImageSampleOperation::Regular;
			const auto unorm = State::ResolveUnnormalizedSamplerPolicy(r.ForceUnormCoords(), true);
			const auto cmp   = State::ResolveSamplerComparison(r.DepthCompareFunc(), op);
			if (addr_ok && !(cmp.enabled && unorm.disable_comparison))
			{
				const uint64_t sid = g_render_ctx->GetSamplerCache()->GetSamplerId(r, op, true, true, false);
				vk_sampler         = g_render_ctx->GetSamplerCache()->GetSampler(sid);
				valid              = (vk_sampler != VK_NULL_HANDLE);
			}
		}
		const uint32_t word_idx = slot >> 5u;
		const uint32_t bit_mask = 1u << (slot & 31u);
		if (valid)
		{
			if ((heap.sampler_valid_mask[word_idx] & bit_mask) == 0u)
			{
				heap.sampler_valid_mask[word_idx] |= bit_mask;
				mask_changed = true;
			}
			if (st.vk_sampler != vk_sampler)
			{
				const size_t idx = infos.size();
				infos.push_back({vk_sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
				VkWriteDescriptorSet w {};
				w.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
				w.dstSet          = heap.descriptor_set;
				w.dstBinding      = 6u;
				w.dstArrayElement = slot;
				w.descriptorCount = 1u;
				w.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLER;
				w.pImageInfo      = reinterpret_cast<const VkDescriptorImageInfo*>(idx);
				writes.push_back(w);
			}
		} else if ((heap.sampler_valid_mask[word_idx] & bit_mask) != 0u)
		{
			heap.sampler_valid_mask[word_idx] &= ~bit_mask;
			mask_changed = true;
		}
		st.vk_sampler = vk_sampler;
		st.valid      = valid;
	}

	if (!writes.empty())
	{
		for (auto& w: writes)
		{
			const auto idx = reinterpret_cast<size_t>(w.pImageInfo);
			w.pImageInfo   = &infos[idx];
		}
		vkUpdateDescriptorSets(gctx->device, static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);
	}
	if (mask_changed)
	{
		heap.header_dirty = true;
	}
	if (heap.samp_dirty_registered && tracker.Enabled())
	{
		(void)tracker.PrepareForRead(static_cast<uintptr_t>(heap.samp_base), static_cast<size_t>(heap.samp_bytes));
		heap.samp_dirty_snapshot   = tracker.SnapshotGeneration(static_cast<uintptr_t>(heap.samp_base), static_cast<size_t>(heap.samp_bytes));
		heap.samp_evidence_version = tracker.EvidenceVersion();
	}
}

void BindlessHeapCache::RebuildAddressIndexLocked(Heap& heap)
{
	if (!heap.addr_index_dirty)
	{
		return;
	}
	heap.sorted_addr_slots.clear();
	for (uint32_t slot = 0; slot < heap.tex_slots; ++slot)
	{
		if (heap.tex_state[slot].guest_addr != 0u)
		{
			heap.sorted_addr_slots.emplace_back(heap.tex_state[slot].guest_addr, slot);
		}
	}
	std::sort(heap.sorted_addr_slots.begin(), heap.sorted_addr_slots.end());
	heap.addr_index_dirty = false;
}

bool BindlessHeapCache::ResolveTextureSlot(uint64_t submit_id, CommandBuffer* buffer, const uint32_t words[8], bool allow_guest_upload,
                                           ResolvedSlot* out)
{
	EXIT_IF(out == nullptr);
	*out = {};
	uint64_t gaddr = 0u;
	uint64_t gsize = 0u;
	if (!ParseCandidateGen5TSharp(words, &gaddr, &gsize))
	{
		out->meta_class = 7u;
		return false;
	}
	ShaderTextureResource r {};
	std::memcpy(r.fields, words, sizeof(r.fields));

	const uint8_t  type              = r.Type();
	const auto     shape             = ShaderGen5SampledTextureShapeForType(type);
	const bool     three_dimensional = (shape == ShaderGen5SampledTextureShape::ThreeDimensional);
	const bool     arrayed_2d        = (shape == ShaderGen5SampledTextureShape::TwoDimensionalArray);
	const uint8_t  host_type         = ShaderGen5HostSampledTextureType(type, shape);
	const uint32_t tile              = static_cast<uint32_t>(r.TileMode());
	const uint16_t fmt               = static_cast<uint16_t>(r.Format());
	const uint32_t width             = static_cast<uint32_t>(r.Width5()) + 1u;
	const uint32_t height            = (type == 12u) ? 1u : (static_cast<uint32_t>(r.Height5()) + 1u);
	const uint32_t depth             = (three_dimensional || arrayed_2d) ? static_cast<uint32_t>(r.Depth()) + 1u : 1u;
	const uint32_t base_array        = arrayed_2d ? static_cast<uint32_t>(r.BaseArray5()) : 0u;
	const uint32_t base_level        = (r.MaxMip() == 0u) ? 0u : static_cast<uint32_t>(r.BaseLevel());
	const uint32_t view_last_level   = (r.MaxMip() == 0u) ? 0u : static_cast<uint32_t>(r.LastLevel());
	const uint32_t levels            = static_cast<uint32_t>(r.MaxMip()) + 1u;
	const uint32_t view_layers       = arrayed_2d ? depth : 1u;
	const uint32_t swizzle           = r.DstSelXYZW();
	uint32_t       view_swizzle      = swizzle;
	const bool     use_srgb          = false;
	const bool     check_depth       = (tile == 24u);
	const bool     neo               = Config::IsNeo();

	uint32_t pitch = 0u;
	if (tile == 27u)
	{
		pitch = TileAlign64KBPitch(width, ShaderGen5TextureBytesPerElement(fmt));
	} else if (tile == 9u && ShaderGen5TextureIsBlockCompressed(fmt))
	{
		pitch = width;
	} else if (tile == 9u || tile == 24u)
	{
		pitch = TileAlign64KBPitch(width, ShaderGen5TextureBytesPerElement(fmt));
	} else if (!three_dimensional && (tile == 5u || tile == 1u))
	{
		pitch = width;
	} else
	{
		pitch = ShaderGen5ResolveLinearPitch(width, fmt, type, r.fields[4]);
	}

	uint64_t size_bytes = gsize;
	if (tile == 0u && levels == 1u && !three_dimensional && !arrayed_2d)
	{
		const uint32_t bpe       = ShaderGen5TextureBytesPerElement(fmt);
		const uint64_t row_bytes = static_cast<uint64_t>(width) * bpe;
		if (row_bytes <= UINT32_MAX)
		{
			const uint64_t footprint = GuestTextureLayoutGetLinearFootprint(gaddr, static_cast<uint32_t>(row_bytes), height);
			if (footprint != 0u && footprint <= UINT32_MAX)
			{
				size_bytes = footprint;
				if (fmt == 1u && bpe == 1u)
				{
					view_swizzle = DstSel(4, 4, 4, 4);
				}
			}
		}
	}

	const auto numeric = VulkanGen5ImageNumericType(fmt);
	const bool is_uint = (numeric == GuestImageNumericType::UnsignedInteger);
	const uint32_t cls = three_dimensional ? (is_uint ? 6u : 3u) : (arrayed_2d ? (is_uint ? 5u : 2u) : (is_uint ? 4u : 1u));

	VulkanImage* tex                = nullptr;
	bool         depth_texture      = false;
	bool         stencil_texture    = false;
	bool         render_texture     = false;
	VkFormat     reinterpret_format = VK_FORMAT_UNDEFINED;

	// 1. Live DepthStencil / Stencil plane.
	if (check_depth && fmt == 5u && !arrayed_2d && !three_dimensional)
	{
		tex = FindStencilPlane(buffer, gaddr, size_bytes, width, height);
		if (tex != nullptr)
		{
			depth_texture   = true;
			stencil_texture = true;
		}
	}
	if (check_depth && !stencil_texture)
	{
		auto dtex = FindDepthStencil(buffer, gaddr, size_bytes, true);
		if (dtex.IsEmpty())
		{
			dtex = FindDepthStencil(buffer, gaddr, size_bytes, false);
		}
		if (!dtex.IsEmpty())
		{
			size_t alias_index = 0u;
			if (dtex.Size() > 1)
			{
				uint64_t   sizes[16] = {};
				const auto n         = static_cast<size_t>(std::min<uint32_t>(dtex.Size(), 16u));
				bool       use_bytes = true;
				for (size_t i = 0; i < n; ++i)
				{
					sizes[i] = dtex.At(static_cast<int>(i))->guest_size;
					use_bytes = use_bytes && (sizes[i] != 0u);
				}
				if (use_bytes)
				{
					alias_index = PreferGpuMemoryAliasIndex(sizes, n, size_bytes);
				} else
				{
					for (size_t i = 0; i < n; ++i)
					{
						const auto e = dtex.At(static_cast<int>(i))->GetGuestExtent();
						sizes[i]     = static_cast<uint64_t>(e.width) * e.height;
					}
					alias_index = PreferGpuMemoryAliasIndex(sizes, n, static_cast<uint64_t>(width) * height);
				}
			}
			tex           = dtex.At(static_cast<int>(alias_index));
			depth_texture = true;
		}
	}

	// 2. Live RenderTexture / StorageTexture / VideoOut.
	if (!depth_texture)
	{
		auto       rtex     = FindRenderTexture(buffer, gaddr, size_bytes, true);
		const bool rt_exact = !rtex.IsEmpty();
		if (rtex.IsEmpty())
		{
			rtex = FindRenderTexture(buffer, gaddr, size_bytes, false);
		}
		if (!rtex.IsEmpty())
		{
			const size_t cand_n = static_cast<size_t>(std::min<uint32_t>(rtex.Size(), 16u));
			VkFormat     cand_fmt[16]     = {};
			uint32_t     cand_w[16]       = {};
			uint32_t     cand_h[16]       = {};
			uint32_t     cand_mips[16]    = {};
			uint32_t     cand_layers[16]  = {};
			bool         cand_mutable[16] = {};
			for (size_t i = 0; i < cand_n; ++i)
			{
				const auto* c    = rtex.At(static_cast<int>(i));
				cand_fmt[i]      = c->format;
				cand_mutable[i]  = c->mutable_format;
				const auto ext   = c->GetGuestExtent();
				cand_w[i]        = ext.width;
				cand_h[i]        = ext.height;
				cand_mips[i]     = c->mip_levels;
				cand_layers[i]   = c->array_layers;
			}
			int    filtered[16] = {};
			size_t filtered_n   = 0u;
			bool   reject_alias = false;
			if (Gen5PickSampleSurfaceAliases(fmt, use_srgb, width, height, view_last_level + 1u, view_layers, cand_n, cand_fmt, cand_w,
			                                 cand_h, cand_mips, cand_layers, filtered, &filtered_n, &reject_alias))
			{
				if (reject_alias)
				{
					const int gamma = Gen5PickGammaTwinSurfaceAlias(fmt, use_srgb, width, height, view_last_level + 1u, view_layers, cand_n,
					                                                cand_fmt, cand_mutable, cand_w, cand_h, cand_mips, cand_layers,
					                                                &reinterpret_format);
					if (gamma >= 0)
					{
						reject_alias = false;
						filtered[0]  = gamma;
						filtered_n   = 1u;
					}
				}
				if (!reject_alias)
				{
					const bool   use_filter = filtered_n > 0u;
					const size_t n          = use_filter ? filtered_n : cand_n;
					size_t       pick       = 0u;
					if (n > 1u)
					{
						uint64_t sizes[16] = {};
						bool     use_bytes = true;
						for (size_t i = 0; i < n; ++i)
						{
							const int ri = use_filter ? filtered[i] : static_cast<int>(i);
							sizes[i]     = rtex.At(ri)->guest_size;
							use_bytes    = use_bytes && (sizes[i] != 0u);
						}
						pick = use_bytes ? PreferGpuMemoryAliasIndex(sizes, n, size_bytes) : 0u;
					}
					const int chosen = use_filter ? filtered[pick] : static_cast<int>(pick);
					tex              = rtex.At(chosen);
					render_texture   = true;
					const auto* chain = rt_exact ? nullptr : FindLatestStorageTexture(buffer, gaddr, size_bytes);
					if (chain != nullptr && chain->storage_write_stamp > std::max(tex->storage_write_stamp, tex->content_stamp))
					{
						tex                = nullptr;
						render_texture     = false;
						reinterpret_format = VK_FORMAT_UNDEFINED;
					}
				}
			}
		}

		if (!render_texture)
		{
			Vector<StorageTextureVulkanImage*> stex;
			if (auto* latest = FindLatestStorageTexture(buffer, gaddr, size_bytes); latest != nullptr)
			{
				stex.Add(latest);
			} else
			{
				stex = FindOverlappingStorageTextures(buffer, gaddr, size_bytes);
			}
			if (!stex.IsEmpty())
			{
				const size_t cand_n = static_cast<size_t>(std::min<uint32_t>(stex.Size(), 16u));
				VkFormat     cand_fmt[16]    = {};
				uint32_t     cand_w[16]      = {};
				uint32_t     cand_h[16]      = {};
				uint32_t     cand_mips[16]   = {};
				uint32_t     cand_layers[16] = {};
				for (size_t i = 0; i < cand_n; ++i)
				{
					const auto* c  = stex.At(static_cast<int>(i));
					cand_fmt[i]    = c->format;
					const auto ext = c->GetGuestExtent();
					cand_w[i]      = ext.width;
					cand_h[i]      = ext.height;
					cand_mips[i]   = c->mip_levels;
					cand_layers[i] = c->array_layers;
				}
				int    filtered[16] = {};
				size_t filtered_n   = 0u;
				bool   reject_st    = false;
				if (Gen5PickSampleSurfaceAliases(fmt, use_srgb, width, height, view_last_level + 1u, view_layers, cand_n, cand_fmt, cand_w,
				                                 cand_h, cand_mips, cand_layers, filtered, &filtered_n, &reject_st))
				{
					if (!reject_st)
					{
						const int chosen = filtered_n > 0u ? filtered[0] : 0;
						auto*     st     = stex.At(chosen);
						tex              = st;
						StorageTextureMergeCpuWrites(buffer, st);
					} else
					{
						const VkFormat sample_format =
						    VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0u, 0u, fmt, use_srgb);
						for (size_t ci = 0; ci < cand_n; ++ci)
						{
							auto* cand = stex.At(static_cast<int>(ci));
							if (cand->mutable_format && VulkanColorFormatsShareTexels(cand->format, sample_format) &&
							    cand_w[ci] == width && cand_h[ci] == height && cand_mips[ci] >= view_last_level + 1u &&
							    cand_layers[ci] >= view_layers)
							{
								tex                = cand;
								reinterpret_format = sample_format;
								StorageTextureMergeCpuWrites(buffer, cand);
								break;
							}
						}
					}
				}
			}
		}

		if (tex == nullptr)
		{
			const auto video = VideoOut::VideoOutGetImageForSubmission(gaddr, buffer);
			if (video.image != nullptr && video.buffer_size == size_bytes && video.buffer_pitch == pitch &&
			    video.image->MatchesGuestExtent(width, height))
			{
				const VkFormat sample_format = VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0u, 0u, fmt, use_srgb);
				if (VulkanGen5SampleFormatMatchesEffective(fmt, use_srgb, video.image->format))
				{
					tex = video.image;
				} else if (video.image->mutable_format && VulkanColorFormatsShareTexels(video.image->format, sample_format))
				{
					tex                = video.image;
					reinterpret_format = sample_format;
				}
			}
		}
	}

	// 3. Guest-memory texture upload (only when allowed, i.e., demand miss or small heap).
	if (tex == nullptr)
	{
		if (!allow_guest_upload)
		{
			out->meta_class = 0u;
			return false;
		}
		if (!Kernel::Memory::KernelRangeResidentOrPrt(gaddr, size_bytes) && !Core::VirtualMemory::IsRangeReadable(gaddr, size_bytes))
		{
			out->meta_class = 7u;
			return false;
		}
		if (check_depth)
		{
			if (State::Gen5DepthSampleBytesPerElement(fmt) == 0u || arrayed_2d || three_dimensional || levels > 1u || r.MsaaDepth())
			{
				out->meta_class = 7u;
				return false;
			}
			TextureObject info(0, 0, fmt, width, height, pitch, base_level, levels, tile, neo, view_swizzle, use_srgb, false, host_type,
			                   depth, base_array, true);
			tex = static_cast<TextureVulkanImage*>(
			    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, gaddr, size_bytes, info));
			depth_texture = (tex != nullptr);
		} else
		{
			bool live_cover = false;
			if (tile == 27u || tile == 9u)
			{
				const bool bc         = ShaderGen5TextureIsBlockCompressed(fmt);
				const auto holds_samp = [&](const VulkanImage* cover)
				{
					const auto ext = cover->GetGuestExtent();
					return Gen5SurfaceExtentMayHoldSample(ext.width, ext.height, width, height, levels, bc);
				};
				for (const auto* cover: FindRenderTexture(buffer, gaddr, size_bytes, false))
				{
					live_cover = live_cover || holds_samp(cover);
				}
				for (const auto* cover: FindOverlappingStorageTextures(buffer, gaddr, size_bytes))
				{
					live_cover = live_cover || holds_samp(cover);
				}
			}
			const bool    skip_guest = !Gen5SampleMayGuestUploadTiled(tile, fmt, live_cover);
			TextureObject info(0, 0, fmt, width, height, pitch, base_level, levels, tile, neo, view_swizzle, use_srgb, skip_guest, host_type,
			                   depth, base_array);
			tex = static_cast<TextureVulkanImage*>(
			    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, gaddr, size_bytes, info));
		}
		if (tex == nullptr)
		{
			out->meta_class = 7u;
			return false;
		}
	}

	if (r.MetaCompress())
	{
		ColorDccImage dcc {};
		dcc.address           = gaddr;
		dcc.size              = size_bytes;
		dcc.dcc_addr          = r.MetaAddr() << 8u;
		dcc.width             = width;
		dcc.height            = height;
		dcc.bytes_per_element = ShaderGen5TextureBytesPerElement(fmt);
		dcc.alpha_on_msb      = r.DccAlphaPos();
		dcc.single_surface    = (levels == 1u && !arrayed_2d && !three_dimensional);
		ConsumeImageColorDccClear(buffer, dcc);
	}

	buffer->ReadImage(tex);

	// 4. Resolve VkImageView and expected VkImageLayout.
	auto*       gctx          = g_render_ctx->GetGraphicCtx();
	const bool  min_lod_views = (r.MinLod() != 0u) && gctx->image_view_min_lod_supported;
	int         view_index    = VulkanImage::VIEW_DEFAULT;
	VkImageLayout vk_layout   = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	if (depth_texture)
	{
		vk_layout  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
		view_index = stencil_texture ? VulkanImage::VIEW_STENCIL_TEXTURE
		                             : (arrayed_2d ? VulkanImage::VIEW_DEPTH_TEXTURE_ARRAY : VulkanImage::VIEW_DEPTH_TEXTURE);
	} else if (tex->type == VulkanImageType::RenderTexture || tex->type == VulkanImageType::StorageTexture ||
	           tex->type == VulkanImageType::VideoOut)
	{
		if (view_last_level < base_level)
		{
			out->meta_class = 7u;
			return false;
		}
		const uint32_t alias_swizzle = VulkanGen5SampleSurfaceSelectors(
		    fmt, use_srgb, reinterpret_format != VK_FORMAT_UNDEFINED ? reinterpret_format : tex->format, view_swizzle);
		VulkanImageViewDescriptor desc {};
		const VkImageViewType     vtype =
		    three_dimensional ? VK_IMAGE_VIEW_TYPE_3D : (arrayed_2d ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
		if (!VulkanPlanSampledImageView(*tex, vtype, VK_IMAGE_ASPECT_COLOR_BIT, base_level, view_last_level - base_level + 1u, base_array,
		                                arrayed_2d ? (depth - base_array) : 1u, alias_swizzle, &desc))
		{
			out->meta_class = 7u;
			return false;
		}
		if (reinterpret_format != VK_FORMAT_UNDEFINED)
		{
			desc.format = reinterpret_format;
			desc.usage  = VK_IMAGE_USAGE_SAMPLED_BIT;
		}
		if (min_lod_views)
		{
			desc.min_lod = BindlessSampledViewMinLod(r.MinLod(), desc, tex->mip_levels);
		}
		view_index = VulkanGetOrCreateCachedImageView(gctx->device, tex, desc);
	} else
	{
		view_index = three_dimensional ? VulkanImage::VIEW_3D : (arrayed_2d ? VulkanImage::VIEW_ARRAY : VulkanImage::VIEW_DEFAULT);
		if (min_lod_views && tex->type == VulkanImageType::Texture && view_index >= 0 &&
		    view_index <= VulkanImage::VIEW_DEPTH_TEXTURE_ARRAY)
		{
			auto desc    = static_cast<const TextureVulkanImage*>(tex)->standard_view_descriptors[view_index];
			desc.min_lod = BindlessSampledViewMinLod(r.MinLod(), desc, tex->mip_levels);
			if (desc.image == tex->image && desc.min_lod != 0u)
			{
				const int clamped = VulkanGetOrCreateCachedImageView(gctx->device, tex, desc);
				if (clamped >= 0)
				{
					view_index = clamped;
				}
			}
		}
	}

	if (view_index < 0 || static_cast<size_t>(view_index) >= tex->image_view.size() || tex->image_view[view_index] == VK_NULL_HANDLE)
	{
		out->meta_class = 7u;
		return false;
	}

	out->image           = tex;
	out->vk_view         = tex->image_view[view_index];
	out->storage_vk_view = VK_NULL_HANDLE;
	if (!depth_texture && (tex->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0 && base_level < tex->mip_levels)
	{
		VulkanImageViewDescriptor sdesc {};
		sdesc.image            = tex->image;
		sdesc.view_type        = three_dimensional ? VK_IMAGE_VIEW_TYPE_3D
		                                           : (arrayed_2d ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
		sdesc.format           = (reinterpret_format != VK_FORMAT_UNDEFINED) ? reinterpret_format : tex->format;
		sdesc.aspect_mask      = VK_IMAGE_ASPECT_COLOR_BIT;
		sdesc.base_mip_level   = base_level;
		sdesc.level_count      = 1u;
		sdesc.base_array_layer = arrayed_2d ? base_array : 0u;
		sdesc.layer_count      = arrayed_2d ? std::max<uint32_t>(1u, depth - base_array) : 1u;
		sdesc.usage            = VK_IMAGE_USAGE_STORAGE_BIT;
		const int sview_index  = VulkanGetOrCreateCachedImageView(gctx->device, tex, sdesc);
		if (sview_index >= 0 && static_cast<size_t>(sview_index) < tex->image_view.size())
		{
			out->storage_vk_view = tex->image_view[sview_index];
		}
	}
	out->vk_layout  = vk_layout;
	out->meta_class = cls;
	out->gpu_owned  = (tex->type != VulkanImageType::Texture);
	return true;
}

void BindlessHeapCache::SyncLiveImagesLocked(uint64_t submit_id, CommandBuffer* buffer, Heap& heap,
                                             std::vector<VkDescriptorImageInfo>* image_infos, std::vector<VkWriteDescriptorSet>* writes)
{
	const uint64_t graph_gen = GpuMemoryObjectGraphGeneration();
	if (heap.meta_initialized && graph_gen == heap.last_graph_generation && !heap.addr_index_dirty)
	{
		return;
	}
	RebuildAddressIndexLocked(heap);
	heap.last_graph_generation = graph_gen;
	if (heap.sorted_addr_slots.empty())
	{
		return;
	}

	// Small heaps: eagerly populate every candidate slot on first bind so even first-frame reads hit immediately.
	if (!heap.meta_initialized && heap.sorted_addr_slots.size() <= EAGER_SLOT_THRESHOLD)
	{
		for (const auto& [addr, slot]: heap.sorted_addr_slots)
		{
			(void)addr;
			ResolvedSlot resolved {};
			if (ResolveTextureSlot(submit_id, buffer, heap.tex_state[slot].tsharp, true, &resolved))
			{
				BindSlotLocked(heap, slot, resolved, image_infos, writes);
			} else
			{
				UnbindSlotLocked(heap, slot, resolved.meta_class);
			}
		}
		return;
	}

	// Large heaps: match live GPU-owned surfaces (RenderTexture / DepthStencil / StorageTexture / VideoOut)
	// against the sorted guest-address index in O(L log N). Static guest textures materialize via miss ring.
	std::vector<GpuMemoryLiveImageRange> live_ranges;
	GpuMemoryListLiveImageRanges(&live_ranges);
	std::vector<uint32_t> matched_slots;
	for (const auto& range: live_ranges)
	{
		if (range.type == GpuMemoryObjectType::Texture || range.vaddr == 0u || range.size == 0u)
		{
			continue;
		}
		const uint64_t lo = range.vaddr;
		const uint64_t hi = (range.vaddr <= UINT64_MAX - range.size) ? (range.vaddr + range.size) : UINT64_MAX;
		auto           it = std::lower_bound(heap.sorted_addr_slots.begin(), heap.sorted_addr_slots.end(),
		                                     std::pair<uint64_t, uint32_t> {lo, 0u});
		for (; it != heap.sorted_addr_slots.end() && it->first < hi; ++it)
		{
			matched_slots.push_back(it->second);
		}
	}
	if (matched_slots.empty())
	{
		return;
	}
	std::sort(matched_slots.begin(), matched_slots.end());
	matched_slots.erase(std::unique(matched_slots.begin(), matched_slots.end()), matched_slots.end());

	for (const uint32_t slot: matched_slots)
	{
		ResolvedSlot resolved {};
		if (ResolveTextureSlot(submit_id, buffer, heap.tex_state[slot].tsharp, false, &resolved))
		{
			BindSlotLocked(heap, slot, resolved, image_infos, writes);
		}
	}
}

void BindlessHeapCache::DrainMissRingLocked(uint64_t submit_id, CommandBuffer* buffer, Heap& heap,
                                            std::vector<VkDescriptorImageInfo>* image_infos, std::vector<VkWriteDescriptorSet>* writes)
{
	if (heap.miss_mapped == nullptr || heap.tex_slots == 0u)
	{
		return;
	}
	uint32_t processed = 0u;
	while (processed < MAX_MISSES_PER_BIND)
	{
		const uint32_t ring_idx = 1u + (heap.miss_read_cursor & (MISS_RING_ENTRIES - 1u));
		auto*          word_ptr = reinterpret_cast<std::atomic<uint32_t>*>(&heap.miss_mapped[ring_idx]);
		const uint32_t entry    = word_ptr->load(std::memory_order_acquire);
		if ((entry & 0x80000000u) == 0u)
		{
			break;
		}
		word_ptr->store(0u, std::memory_order_release);
		heap.miss_read_cursor++;
		const uint32_t slot = entry & 0x7fffffffu;
		if (slot >= heap.tex_slots)
		{
			continue;
		}
		processed++;
		if (heap.tex_state[slot].meta_class >= 1u && heap.tex_state[slot].meta_class <= 6u)
		{
			// Already resolved (e.g., by live-image sync) since the GPU pushed this miss.
			heap.pending_meta_updates[slot] = heap.tex_state[slot].meta_class;
			continue;
		}
		ResolvedSlot resolved {};
		if (ResolveTextureSlot(submit_id, buffer, heap.tex_state[slot].tsharp, true, &resolved))
		{
			BindSlotLocked(heap, slot, resolved, image_infos, writes);
		} else
		{
			UnbindSlotLocked(heap, slot, 7u);
		}
	}
}

void BindlessHeapCache::FlushMetaUpdatesLocked(CommandBuffer* buffer, Heap& heap)
{
	const bool need_init   = !heap.meta_initialized;
	const bool need_header = need_init || heap.header_dirty;
	const bool need_slots  = !heap.pending_meta_updates.empty();
	if (!need_init && !need_header && !need_slots)
	{
		return;
	}
	VkCommandBuffer cmd = buffer->RecordOutsideRenderPass();
	if (need_init)
	{
		const uint64_t total_bytes = static_cast<uint64_t>(META_HEADER_WORDS + m_max_sampled_images) * sizeof(uint32_t);
		VulkanCmdFillBuffer(cmd, heap.meta_buf.buffer, 0u, total_bytes, 7u);
		heap.meta_initialized = true;
	}
	if (need_header)
	{
		uint32_t header[META_HEADER_WORDS] = {};
		header[0]                          = heap.tex_slots;
		header[1]                          = heap.samp_slots;
		header[2]                          = static_cast<uint32_t>(heap.tex_base);
		header[3]                          = static_cast<uint32_t>(heap.samp_base);
		std::memcpy(&header[4], heap.sampler_valid_mask, sizeof(heap.sampler_valid_mask));
		vkCmdUpdateBuffer(cmd, heap.meta_buf.buffer, 0u, sizeof(header), header);
		heap.header_dirty = false;
	}
	if (need_slots)
	{
		std::vector<std::pair<uint32_t, uint32_t>> sorted;
		sorted.reserve(heap.pending_meta_updates.size());
		for (const auto& kv: heap.pending_meta_updates)
		{
			sorted.push_back(kv);
		}
		std::sort(sorted.begin(), sorted.end());
		heap.pending_meta_updates.clear();

		// Coalesce contiguous slot runs and chunk to Vulkan's 65536-byte vkCmdUpdateBuffer limit.
		constexpr size_t      kMaxWordsPerUpdate = 16384u;
		std::vector<uint32_t> run;
		size_t                i = 0u;
		while (i < sorted.size())
		{
			const uint32_t start_slot = sorted[i].first;
			run.clear();
			run.push_back(sorted[i].second);
			++i;
			while (i < sorted.size() && sorted[i].first == start_slot + run.size() && run.size() < kMaxWordsPerUpdate)
			{
				run.push_back(sorted[i].second);
				++i;
			}
			const VkDeviceSize offset = static_cast<VkDeviceSize>(META_HEADER_WORDS + start_slot) * sizeof(uint32_t);
			const VkDeviceSize bytes  = static_cast<VkDeviceSize>(run.size()) * sizeof(uint32_t);
			vkCmdUpdateBuffer(cmd, heap.meta_buf.buffer, offset, bytes, run.data());
		}
	}

	VkBufferMemoryBarrier barrier {};
	barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	barrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer              = heap.meta_buf.buffer;
	barrier.offset              = 0u;
	barrier.size                = VK_WHOLE_SIZE;
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
	                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	                     0u, 0u, nullptr, 1u, &barrier, 0u, nullptr);
}

void BindlessHeapCache::TransitionGpuOwnedImagesLocked(CommandBuffer* buffer, Heap& heap, const VulkanImage* stencil_attached_depth,
                                                       const RenderColorInfo* pass_color, VulkanImage* const* storage_images,
                                                       int storage_images_num, bool storage_write)
{
	for (const auto& [id, img]: heap.gpu_owned_images)
	{
		(void)id;
		if (ImageIsActiveAttachmentOrStorage(img, stencil_attached_depth, pass_color, storage_images, storage_images_num))
		{
			continue;
		}
		buffer->ReadImage(img);
		if (img->type == VulkanImageType::DepthStencil)
		{
			GraphicsRenderDepthStencilBarrier(buffer, img);
		} else if (storage_write && (img->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0)
		{
			GraphicsRenderStorageImageBarrier(buffer, img);
			img->storage_write_stamp = VulkanImageNextStamp();
		} else if (img->type == VulkanImageType::RenderTexture || img->type == VulkanImageType::VideoOut ||
		           img->type == VulkanImageType::StorageTexture)
		{
			GraphicsRenderRenderTextureBarrier(buffer, img);
		}
	}
}

void BindlessHeapCache::DrainDeletedImagesLocked()
{
	std::vector<uint64_t> deleted;
	{
		Core::LockGuard lock(m_deleted_mutex);
		if (m_deleted_image_ids.empty())
		{
			return;
		}
		deleted.swap(m_deleted_image_ids);
	}
	for (auto* heap: m_heaps)
	{
		for (const uint64_t id: deleted)
		{
			const auto it = heap->slots_by_image.find(id);
			if (it == heap->slots_by_image.end())
			{
				continue;
			}
			const auto slots = it->second;
			for (const uint32_t slot: slots)
			{
				auto& st = heap->tex_state[slot];
				st.image           = nullptr;
				st.image_id        = 0u;
				st.vk_view         = VK_NULL_HANDLE;
				st.storage_vk_view = VK_NULL_HANDLE;
				st.vk_layout       = VK_IMAGE_LAYOUT_UNDEFINED;
				st.gpu_owned = false;
				const uint32_t next_meta = (st.guest_addr != 0u) ? 0u : 7u;
				if (st.meta_class != next_meta)
				{
					st.meta_class                   = next_meta;
					heap->pending_meta_updates[slot] = next_meta;
				}
			}
			heap->slots_by_image.erase(id);
			heap->gpu_owned_images.erase(id);
		}
	}
}

void BindlessHeapCache::PinBoundImagesForSubmissionLocked(CommandBuffer* buffer, Heap& heap)
{
	if (heap.slots_by_image.empty())
	{
		return;
	}
	SubmissionId cur_sub {};
	if (!buffer->GetSubmissionId(&cur_sub))
	{
		return;
	}
	if (heap.has_last_pin_submit && heap.last_pin_submission == cur_sub)
	{
		return;
	}
	std::vector<uint64_t> ids;
	ids.reserve(heap.slots_by_image.size());
	for (const auto& [id, slots]: heap.slots_by_image)
	{
		(void)slots;
		ids.push_back(id);
	}
	std::sort(ids.begin(), ids.end());
	std::vector<uint64_t> missing;
	GpuMemoryRecordImageUsesForSubmission(buffer, ids.data(), ids.size(), &missing);
	for (const uint64_t id: missing)
	{
		const auto it = heap.slots_by_image.find(id);
		if (it == heap.slots_by_image.end())
		{
			continue;
		}
		const auto slots = it->second;
		for (const uint32_t slot: slots)
		{
			auto& st     = heap.tex_state[slot];
			st.image     = nullptr;
			st.image_id  = 0u;
			st.vk_view   = VK_NULL_HANDLE;
			st.vk_layout = VK_IMAGE_LAYOUT_UNDEFINED;
			st.gpu_owned = false;
			const uint32_t next_meta = (st.guest_addr != 0u) ? 0u : 7u;
			if (st.meta_class != next_meta)
			{
				st.meta_class                   = next_meta;
				heap.pending_meta_updates[slot] = next_meta;
			}
		}
		heap.slots_by_image.erase(id);
		heap.gpu_owned_images.erase(id);
	}
	heap.last_pin_submission = cur_sub;
	heap.has_last_pin_submit = true;
}

void BindlessHeapCache::PrepareAndBind(uint64_t submit_id, CommandBuffer* buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
                                       const ShaderBindResources& bind, const VulkanImage* stencil_attached_depth,
                                       const RenderColorInfo* pass_color, VulkanImage* const* storage_images, int storage_images_num)
{
	KYTY_PROFILER_FUNCTION();
	if (!bind.bindless_heap.used || buffer == nullptr || layout == VK_NULL_HANDLE)
	{
		return;
	}
	Core::LockGuard lock(m_mutex);
	auto*           gctx = g_render_ctx->GetGraphicCtx();
	EnsureLayoutAndPoolLocked(gctx);
	DrainDeletedImagesLocked();

	auto* heap = FindOrCreateHeapLocked(gctx, bind);
	EXIT_IF(heap == nullptr);

	std::vector<VkDescriptorImageInfo> image_infos;
	std::vector<VkWriteDescriptorSet>  writes;

	SyncTextureHeapGuestBytesLocked(*heap);
	SyncSamplerHeapLocked(gctx, *heap);
	SyncLiveImagesLocked(submit_id, buffer, *heap, &image_infos, &writes);
	DrainMissRingLocked(submit_id, buffer, *heap, &image_infos, &writes);

	if (!writes.empty())
	{
		for (auto& w: writes)
		{
			const auto idx = reinterpret_cast<size_t>(w.pImageInfo);
			w.pImageInfo   = &image_infos[idx];
		}
		vkUpdateDescriptorSets(gctx->device, static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);
	}

	PinBoundImagesForSubmissionLocked(buffer, *heap);
	TransitionGpuOwnedImagesLocked(buffer, *heap, stencil_attached_depth, pass_color, storage_images, storage_images_num,
	                               bind.bindless_heap.uses_storage_write);
	FlushMetaUpdatesLocked(buffer, *heap);

	buffer->DeferredState(buffer->StateTarget())
	    ->BindDescriptorSet(bind_point, layout, bind.bindless_heap.descriptor_set_slot, heap->descriptor_set);
}

void BindlessHeapCache::OnImageDeleted(VulkanImage* image)
{
	if (image == nullptr || image->memory.unique_id == 0u)
	{
		return;
	}
	Core::LockGuard lock(m_deleted_mutex);
	m_deleted_image_ids.push_back(image->memory.unique_id);
}

void BindlessHeapCache::DeleteAllForTesting(GraphicContext* ctx)
{
	EXIT_IF(ctx == nullptr || ctx->device == VK_NULL_HANDLE);
	Core::LockGuard lock(m_mutex);
	{
		Core::LockGuard dlock(m_deleted_mutex);
		m_deleted_image_ids.clear();
	}
	auto& tracker = GpuDirtyPageTracker::Instance();
	for (auto* heap: m_heaps)
	{
		if (heap->tex_dirty_registered)
		{
			(void)tracker.UnregisterRange(static_cast<uintptr_t>(heap->tex_base), static_cast<size_t>(heap->tex_bytes));
		}
		if (heap->samp_dirty_registered)
		{
			(void)tracker.UnregisterRange(static_cast<uintptr_t>(heap->samp_base), static_cast<size_t>(heap->samp_bytes));
		}
		if (heap->meta_buf.buffer != VK_NULL_HANDLE)
		{
			VulkanDeleteBuffer(ctx, &heap->meta_buf);
		}
		if (heap->miss_buf.buffer != VK_NULL_HANDLE)
		{
			VulkanDeleteBuffer(ctx, &heap->miss_buf);
		}
		delete heap;
	}
	m_heaps.clear();
	if (m_pool != VK_NULL_HANDLE)
	{
		vkDestroyDescriptorPool(ctx->device, m_pool, nullptr);
		m_pool = VK_NULL_HANDLE;
	}
	if (m_layout != VK_NULL_HANDLE)
	{
		vkDestroyDescriptorSetLayout(ctx->device, m_layout, nullptr);
		m_layout = VK_NULL_HANDLE;
	}
	m_max_sampled_images = 0u;
	m_max_storage_images = 0u;
	m_max_samplers       = 0u;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
