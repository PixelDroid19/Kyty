#include "Emulator/Graphics/GraphicsRender.h"

#include "GraphicsRenderInternal.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Hash.h"
#include "Kyty/Core/Hashmap.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/DescriptorBufferInvalidation.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/Shader.h"
#include "GraphicsRenderDescriptorLimits.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Log.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <limits>


// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// A sampled descriptor declares SHADER_READ_ONLY_OPTIMAL; an image still in
// UNDEFINED means no transition was recorded for this submission. Trace the
// resource when the validation layer is localizing such a bind.
static void TraceUndefinedSampledImage(const VulkanImage* image, const char* list, int index)
{
	static const bool enabled = std::getenv("KYTY_DESC_LAYOUT_TRACE") != nullptr;
	if (!enabled || image == nullptr || image->layout != VK_IMAGE_LAYOUT_UNDEFINED)
	{
		return;
	}
	std::fprintf(stderr,
	             "KYTY_DESC_LAYOUT_TRACE list=%s index=%d image=%p type=%d format=%d extent=%ux%u mips=%u layers=%u usage=0x%x\n",
	             list, index, reinterpret_cast<const void*>(image->image), static_cast<int>(image->type), static_cast<int>(image->format),
	             image->extent.width, image->extent.height, image->mip_levels, image->array_layers, static_cast<unsigned>(image->usage));
}

// DescriptorCache, DeleteFramebuffer/Descriptor, stencil + Find* helpers

static int SampledViewIndex(int view)
{
	return view & ~VulkanImage::VIEW_STENCIL_ATTACHED_DEPTH;
}

static bool IsDepthSampledView(int view)
{
	return SampledViewIndex(view) == VulkanImage::VIEW_DEPTH_TEXTURE || SampledViewIndex(view) == VulkanImage::VIEW_DEPTH_TEXTURE_ARRAY ||
	       SampledViewIndex(view) == VulkanImage::VIEW_STENCIL_TEXTURE;
}

// A depth plane sampled while the same image's stencil is a writable attachment
// is in the combined depth-read-only/stencil-attachment layout.
static VkImageLayout SampledDepthLayout(int view)
{
	return (view & VulkanImage::VIEW_STENCIL_ATTACHED_DEPTH) != 0 ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
	                                                              : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
}

// A sampled image that is also bound as a storage image in the same bind
// must be declared GENERAL in both descriptors: GENERAL serves sampled
// reads as well as storage access, while READ_ONLY would contradict the
// GENERAL layout the storage transition leaves behind. Depth-stencil images
// keep their existing views (that alias class stays a hard error at bind).
static bool IsStorageAliasedSampledImage(const VulkanImage* image, VulkanImage* const* storage_images, int storage_num)
{
	if (image == nullptr || image->type == VulkanImageType::DepthStencil)
	{
		return false;
	}
	for (int i = 0; i < storage_num; i++)
	{
		const auto* storage_image = storage_images[i];
		if (storage_image == nullptr)
		{
			continue;
		}
		if (image == storage_image || image->image == storage_image->image)
		{
			return true;
		}
	}
	return false;
}

static const char* DescriptorStageName(VkShaderStageFlags stage)
{
	if (stage == VK_SHADER_STAGE_VERTEX_BIT) { return "vertex"; }
	if (stage == VK_SHADER_STAGE_FRAGMENT_BIT) { return "fragment"; }
	if (stage == VK_SHADER_STAGE_COMPUTE_BIT) { return "compute"; }
	return "unknown";
}

static bool DescriptorCountsMatch(const ShaderDescriptorLimits::DescriptorCounts& a,
                                  const ShaderDescriptorLimits::DescriptorCounts& b)
{
	return a.sampled_images == b.sampled_images && a.storage_images == b.storage_images && a.samplers == b.samplers &&
	       a.storage_buffers == b.storage_buffers && a.uniform_buffers == b.uniform_buffers;
}

static void LogDescriptorLimitFailure(const ShaderDescriptorLimits::Check& check, const char* stage, const char* device)
{
	KYTY_LOG_ERROR("KYTY_VULKAN_DESCRIPTOR_LIMIT stage=%s device=\"%s\" limit=%s requested=%" PRIu64 " supported=%" PRIu64
	               " recoverable=0\n",
	               stage, device, ShaderDescriptorLimits::FailureName(check.failure), check.requested, check.limit);
}

static VkDescriptorType DescriptorTypeToVulkan(ShaderDescriptorLimits::DescriptorType type)
{
	switch (type)
	{
		case ShaderDescriptorLimits::DescriptorType::StorageBuffer: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		case ShaderDescriptorLimits::DescriptorType::SampledImage: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		case ShaderDescriptorLimits::DescriptorType::StorageImage: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		case ShaderDescriptorLimits::DescriptorType::Sampler: return VK_DESCRIPTOR_TYPE_SAMPLER;
		case ShaderDescriptorLimits::DescriptorType::UniformBuffer: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		default: return VK_DESCRIPTOR_TYPE_MAX_ENUM;
	}
}

static VkShaderStageFlags DescriptorStageFlags(DescriptorCache::Stage stage)
{
	switch (stage)
	{
		case DescriptorCache::Stage::Vertex: return VK_SHADER_STAGE_VERTEX_BIT;
		case DescriptorCache::Stage::Pixel: return VK_SHADER_STAGE_FRAGMENT_BIT;
		case DescriptorCache::Stage::Compute: return VK_SHADER_STAGE_COMPUTE_BIT;
		default: return 0;
	}
}

static bool create_layout(GraphicContext* gctx, const ShaderDescriptorLayoutPlan& plan, VkShaderStageFlags stage,
                          VkDescriptorSetLayout* dst)
{
	if (gctx == nullptr || dst == nullptr || gctx->physical_device == nullptr || gctx->device == nullptr || stage == 0)
	{
		KYTY_LOG_ERROR("KYTY_VULKAN_DESCRIPTOR_LIMIT stage=%s reason=missing_graphics_device_context recoverable=0\n",
		               DescriptorStageName(stage));
		return false;
	}
	*dst = VK_NULL_HANDLE;
	ShaderDescriptorLimits::DescriptorCounts expected_counts {};
	const auto                               expected_result = ShaderCountDescriptorLayoutPlan(plan, &expected_counts);
	if (expected_result.failure != ShaderDescriptorLimits::Failure::None)
	{
		LogDescriptorLimitFailure(expected_result, DescriptorStageName(stage), "unknown");
		return false;
	}
	if (plan.binding_count == 0)
	{
		return true;
	}

	std::array<VkDescriptorSetLayoutBinding, ShaderDescriptorLayoutPlan::MAX_BINDINGS>                   bindings {};
	std::array<ShaderDescriptorLimits::DescriptorBindingCount, ShaderDescriptorLayoutPlan::MAX_BINDINGS> counted {};
	for (size_t i = 0; i < plan.binding_count; ++i)
	{
		const auto& binding = plan.bindings[i];
		const auto  type    = DescriptorTypeToVulkan(binding.type);
		if (type == VK_DESCRIPTOR_TYPE_MAX_ENUM || binding.count == 0)
		{
			return false;
		}
		bindings[i] = {binding.binding, type, binding.count, stage, nullptr};
		counted[i]  = {binding.type, bindings[i].descriptorCount};
	}
	ShaderDescriptorLimits::DescriptorCounts actual_counts {};
	const auto actual_result = ShaderDescriptorLimits::CountBindings(counted.data(), plan.binding_count, &actual_counts);
	if (actual_result.failure != ShaderDescriptorLimits::Failure::None || !DescriptorCountsMatch(expected_counts, actual_counts))
	{
		KYTY_LOG_ERROR("KYTY_VULKAN_DESCRIPTOR_LAYOUT_MISMATCH stage=%s recoverable=0\n", DescriptorStageName(stage));
		return false;
	}
	VkPhysicalDeviceProperties properties {};
	vkGetPhysicalDeviceProperties(gctx->physical_device, &properties);
	const auto limits         = ShaderDescriptorLimitsFromVulkan(properties.limits);
	const auto stage_check    = ShaderDescriptorLimits::CheckPerStage(actual_counts, limits);
	const auto pipeline_check = ShaderDescriptorLimits::CheckPipelineLayout(actual_counts, limits);
	if (stage_check.failure != ShaderDescriptorLimits::Failure::None)
	{
		LogDescriptorLimitFailure(stage_check, DescriptorStageName(stage), properties.deviceName);
		return false;
	}
	if (pipeline_check.failure != ShaderDescriptorLimits::Failure::None)
	{
		LogDescriptorLimitFailure(pipeline_check, DescriptorStageName(stage), properties.deviceName);
		return false;
	}
	// The caller also validates aggregate descriptors across the pipeline's sets.
	VkDescriptorSetLayoutCreateInfo info {};
	info.sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	info.bindingCount = static_cast<uint32_t>(plan.binding_count);
	info.pBindings    = bindings.data();
	const auto result = vkCreateDescriptorSetLayout(gctx->device, &info, nullptr, dst);
	if (result != VK_SUCCESS || *dst == VK_NULL_HANDLE)
	{
		*dst = VK_NULL_HANDLE;
		KYTY_LOG_ERROR("KYTY_VULKAN_DESCRIPTOR_LAYOUT_CREATE stage=%s device=\"%s\" result=%d recoverable=0\n", DescriptorStageName(stage),
		               properties.deviceName, static_cast<int>(result));
		return false;
	}
	return true;
}

VkDescriptorSetLayout DescriptorCache::GetOrCreateLayout(Stage stage, const ShaderDescriptorLayoutPlan& plan)
{
	if (plan.binding_count > plan.bindings.size())
	{
		return VK_NULL_HANDLE;
	}
	const auto key   = plan.CacheKey(static_cast<uint32_t>(stage));
	const auto found = m_descriptor_set_layouts.find(key);
	if (found != m_descriptor_set_layouts.end())
	{
		return found->second;
	}
	// Retain layouts for the lifetime of their descriptor sets and pipelines.
	// Bound host growth without evicting a handle still referenced by either.
	constexpr size_t MAX_LAYOUTS = 65536;
	if (m_descriptor_set_layouts.size() >= MAX_LAYOUTS)
	{
		KYTY_LOG_ERROR("KYTY_VULKAN_DESCRIPTOR_LAYOUT_CAPACITY layouts=%zu limit=%zu recoverable=0\n", m_descriptor_set_layouts.size(),
		               MAX_LAYOUTS);
		return VK_NULL_HANDLE;
	}
	VkDescriptorSetLayout layout = VK_NULL_HANDLE;
	if (!create_layout(g_render_ctx->GetGraphicCtx(), plan, DescriptorStageFlags(stage), &layout))
	{
		return VK_NULL_HANDLE;
	}
	m_descriptor_set_layouts.emplace(key, layout);
	return layout;
}

void DescriptorCache::CreatePool()
{
	KYTY_PROFILER_BLOCK("DescriptorCache::CreatePool");

	auto* gctx = g_render_ctx->GetGraphicCtx();
	EXIT_IF(gctx == nullptr);

	static const uint32_t max_sets = 512;

	VkDescriptorPoolSize pool_size[5];
	pool_size[0].type            = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	pool_size[0].descriptorCount = max_sets * (BUFFERS_MAX + GDS_BUFFER_MAX);
	pool_size[1].type            = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	pool_size[1].descriptorCount = max_sets * TEXTURES_SAMPLED_MAX * 7;
	pool_size[2].type            = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	pool_size[2].descriptorCount = max_sets * TEXTURES_STORAGE_MAX;
	pool_size[3].type            = VK_DESCRIPTOR_TYPE_SAMPLER;
	pool_size[3].descriptorCount = max_sets * SAMPLERS_MAX;
	pool_size[4].type            = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	pool_size[4].descriptorCount = max_sets;

	VkDescriptorPoolCreateInfo pool_info {};
	pool_info.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pool_info.pNext         = nullptr;
	pool_info.flags         = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
	pool_info.poolSizeCount = 5;
	pool_info.pPoolSizes    = pool_size;
	pool_info.maxSets       = max_sets;

	Pool pool {};

	if (const VkResult result = vkCreateDescriptorPool(gctx->device, &pool_info, nullptr, &pool.pool); result != VK_SUCCESS)
	{
		EXIT("vkCreateDescriptorPool failed: result=%d pools=%u live_sets=%u\n", static_cast<int>(result), static_cast<unsigned>(m_pools.Size()),
		     m_live_sets);
	}

	pool.free           = true;
	pool.next_free_pool = m_first_free_pool;
	m_first_free_pool   = static_cast<int>(m_pools.Size());

	m_pools.Add(pool);
}

VulkanDescriptorSet* DescriptorCache::Allocate(Stage stage, const ShaderDescriptorLayoutPlan& plan)
{
	KYTY_PROFILER_BLOCK("DescriptorCache::Allocate");
	Core::LockGuard lock(m_mutex);
	auto* gctx = g_render_ctx->GetGraphicCtx();
	EXIT_IF(gctx == nullptr);
	const VkDescriptorSetLayout layout = GetOrCreateLayout(stage, plan);
	if (layout == VK_NULL_HANDLE)
	{
		return nullptr;
	}
	// The caller writes every binding of the layout, so a released set of the
	// same layout serves without a pool allocation.
	if (const auto recycled = m_recycled_sets.find(layout); recycled != m_recycled_sets.end() && !recycled->second.empty())
	{
		const auto position = recycled->second.back();
		auto*      set      = *position;
		recycled->second.pop_back();
		m_recycled_order.erase(position);
		return set;
	}

	auto* ret = new VulkanDescriptorSet;

	ret->set = nullptr;

	for (int try_num = 0; try_num < 2; try_num++)
	{
		int pool_id = m_first_free_pool;
		while (pool_id != -1)
		{
			auto& pool = m_pools[pool_id];

			VkDescriptorSetAllocateInfo alloc_info {};
			alloc_info.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			alloc_info.pNext              = nullptr;
			alloc_info.descriptorPool     = pool.pool;
			alloc_info.descriptorSetCount = 1;
			alloc_info.pSetLayouts        = &layout;

			ret->pool_id = pool_id;
			ret->layout  = layout;

			EXIT_IF(!pool.free);

			{
				KYTY_PROFILER_BLOCK("vkAllocateDescriptorSets");

				auto result = vkAllocateDescriptorSets(gctx->device, &alloc_info, &ret->set);

				if (result == VK_SUCCESS)
				{
					return ret;
				}
			}

			pool.free         = false;
			m_first_free_pool = pool.next_free_pool;
			pool_id           = pool.next_free_pool;
		}

		CreatePool();
	}

	delete ret;
	return nullptr;
}

void DescriptorCache::Free(VulkanDescriptorSet* set)
{
	EXIT_IF(set == nullptr);

	Core::LockGuard lock(m_mutex);

	auto* gctx = g_render_ctx->GetGraphicCtx();
	EXIT_IF(gctx == nullptr);
	EXIT_IF(!m_pools.IndexValid(set->pool_id));

	auto& pool = m_pools[set->pool_id];

	vkFreeDescriptorSets(gctx->device, pool.pool, 1, &set->set);

	if (!pool.free)
	{
		pool.free           = true;
		pool.next_free_pool = m_first_free_pool;
		m_first_free_pool   = set->pool_id;
	}

	delete set;
}

void DescriptorCache::Recycle(VulkanDescriptorSet* set)
{
	EXIT_IF(set == nullptr);

	Core::LockGuard lock(m_mutex);
	if (m_recycled_order.size() >= RECYCLED_SETS_MAX)
	{
		FreeOldestRecycled();
	}
	m_recycled_order.push_back(set);
	m_recycled_sets[set->layout].push_back(std::prev(m_recycled_order.end()));
}

// The oldest released set is also the oldest of its layout, so it leads that
// layout's positions.
void DescriptorCache::FreeOldestRecycled()
{
	auto* oldest    = m_recycled_order.front();
	auto  positions = m_recycled_sets.find(oldest->layout);
	EXIT_IF(positions == m_recycled_sets.end() || positions->second.empty() || *positions->second.front() != oldest);
	positions->second.pop_front();
	if (positions->second.empty())
	{
		m_recycled_sets.erase(positions);
	}
	m_recycled_order.pop_front();
	Free(oldest);
}

uint32_t DescriptorCache::CalcHash(const Set& s)
{
	// FNV-1a over whole words: every lookup hashes the full layout key, and a
	// per-byte mix of each word cost more than the rest of the lookup.
	uint32_t hash = 2166136261u;
	for (uint32_t word: s.layout_key)
	{
		hash = (hash ^ word) * 16777619u;
	}
	hash += Core::hash8(static_cast<uint8_t>(s.stage));
	hash ^= Core::hash8(static_cast<uint8_t>(s.storage_buffers.size()));
	hash += Core::hash8(static_cast<uint8_t>(s.textures2d_sampled_num));
	hash ^= Core::hash8(static_cast<uint8_t>(s.textures2d_sampled_depth_num));
	hash ^= Core::hash8(static_cast<uint8_t>(s.textures3d_sampled_num));
	hash += Core::hash8(static_cast<uint8_t>(s.textures2d_array_sampled_num));
	hash ^= Core::hash8(static_cast<uint8_t>(s.textures2d_sampled_uint_num));
	hash += Core::hash8(static_cast<uint8_t>(s.textures2d_array_sampled_uint_num));
	hash ^= Core::hash8(static_cast<uint8_t>(s.textures3d_sampled_uint_num));
	hash ^= Core::hash8(static_cast<uint8_t>(s.textures2d_storage_num));
	hash += Core::hash8(static_cast<uint8_t>(s.samplers_id.size()));
	hash ^= Core::hash8(static_cast<uint8_t>(s.gds_buffers_num));
	for (const auto& buffer: s.storage_buffers)
	{
		hash += Core::hash64(buffer.unique_id);
		hash ^= Core::hash64(buffer.range);
	}
	for (const auto& image: s.images)
	{
		hash = (hash * 33u) ^ Core::hash64(image.unique_id);
		hash += Core::hash8(image.view);
	}
	for (const uint64_t sampler: s.samplers_id)
	{
		hash ^= Core::hash64(sampler);
	}
	for (int i = 0; i < s.gds_buffers_num; i++)
	{
		hash += Core::hash64(s.gds_buffers_id[i]);
	}
	hash ^= Core::hash8(static_cast<uint8_t>(s.vsharp_uniform_buffer));
	if (s.vsharp_uniform_buffer)
	{
		hash += Core::hash64(s.vsharp_uniform_buffer_key.unique_id);
		hash ^= Core::hash64(s.vsharp_uniform_buffer_key.range);
	}
	return hash;
}

bool DescriptorCache::SameBindings(const Set& a, const Set& b)
{
	return a.stage == b.stage && a.layout_key == b.layout_key && a.textures2d_sampled_num == b.textures2d_sampled_num &&
	       a.textures2d_sampled_depth_num == b.textures2d_sampled_depth_num &&
	       a.textures2d_array_sampled_num == b.textures2d_array_sampled_num && a.textures3d_sampled_num == b.textures3d_sampled_num &&
	       a.textures2d_sampled_uint_num == b.textures2d_sampled_uint_num &&
	       a.textures2d_array_sampled_uint_num == b.textures2d_array_sampled_uint_num &&
	       a.textures3d_sampled_uint_num == b.textures3d_sampled_uint_num && a.textures2d_storage_num == b.textures2d_storage_num &&
	       a.gds_buffers_num == b.gds_buffers_num && a.storage_buffers == b.storage_buffers && a.images == b.images &&
	       a.samplers_id == b.samplers_id && std::equal(a.gds_buffers_id, a.gds_buffers_id + a.gds_buffers_num, b.gds_buffers_id) &&
	       a.vsharp_uniform_buffer == b.vsharp_uniform_buffer &&
	       (!a.vsharp_uniform_buffer || a.vsharp_uniform_buffer_key == b.vsharp_uniform_buffer_key);
}

// Called under m_mutex. True when a set with this hash was asked for before: one
// slot per hash bucket remembers the last hash that missed there.
bool DescriptorCache::AdmitSet(uint64_t hash)
{
	if (m_seen_set_hashes.empty())
	{
		m_seen_set_hashes.resize(SEEN_SET_HASHES);
	}
	auto& seen = m_seen_set_hashes[(hash * 0x9E3779B97F4A7C15ull) >> (64u - SEEN_SET_HASHES_BITS)];
	if (seen == hash)
	{
		return true;
	}
	seen = hash;
	return false;
}

int DescriptorCache::FindSet(const Set& s)
{
	const int* head = m_sets_by_hash.Find(s.hash);
	if (head == nullptr)
	{
		return -1;
	}
	for (int index = *head; index != -1; index = m_sets[index].next_same_hash)
	{
		const auto& set = m_sets[index];
		if (set.set != nullptr && SameBindings(set, s))
		{
			return index;
		}
	}
	return -1;
}

// Called under m_mutex. Shaders may write any slot, so every slot needs a mask.
const VulkanBuffer* DescriptorCache::WriteMaskSink(GraphicContext* gctx)
{
	if (m_write_mask_sink.buffer == nullptr)
	{
		m_write_mask_sink.usage           = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
		m_write_mask_sink.memory.property = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		VulkanCreateBuffer(gctx, 16u, &m_write_mask_sink);
	}
	return &m_write_mask_sink;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
VulkanDescriptorSet* DescriptorCache::GetDescriptor(CommandBuffer* buffer, Stage stage, VulkanBuffer** storage_buffers, VulkanImage** textures2d_sampled,
                                                    const int* textures2d_sampled_view, VulkanImage** textures2d_sampled_depth,
                                                    const int* textures2d_sampled_depth_view, VulkanImage** textures2d_array_sampled,
                                                    const int* textures2d_array_sampled_view, VulkanImage** textures3d_sampled,
	                                                const int* textures3d_sampled_view, VulkanImage** textures2d_sampled_uint,
	                                                const int* textures2d_sampled_uint_view,
	                                                VulkanImage** textures2d_array_sampled_uint,
	                                                const int* textures2d_array_sampled_uint_view,
	                                                VulkanImage** textures3d_sampled_uint, const int* textures3d_sampled_uint_view,
	                                                VulkanImage** textures2d_storage,
                                                    const int* textures2d_storage_view, uint64_t* samplers, VulkanBuffer** gds_buffers,
                                                    VulkanBuffer* vsharp_buffer, const ShaderBindResources& bind)
{
	KYTY_PROFILER_BLOCK("DescriptorCache::GetDescriptor::search");

	TrimSets();
	DeferUncachedSets(buffer);

	int        storage_buffers_num    = bind.storage_buffers.buffers_num;
	const int  sampled_total = bind.textures2D.textures2d_sampled_num + bind.textures2D.textures2d_sampled_depth_num +
	                          bind.textures2D.textures2d_array_sampled_num + bind.textures2D.textures3d_sampled_num;
	const int  sampled_uint_total = bind.textures2D.textures2d_sampled_uint_num + bind.textures2D.textures2d_array_sampled_uint_num +
	                               bind.textures2D.textures3d_sampled_uint_num;
	const bool split_numeric_types = sampled_uint_total > 0 && sampled_uint_total < sampled_total;
	// When any sampled image is unsigned, the layout declares a primary and an
	// unsigned bank for every shape, and the shader statically references both.
	// PrepareTextures fills the primary bank, the unsigned bank, or (split by
	// numeric type) both. Every declared binding must hold valid descriptors, so
	// an unfilled bank mirrors its counterpart: the shader's numeric dispatch
	// reads only the bank of the image's numeric type. Unwritten, a copy
	// kernel's image_load read zero and validation reports the binding.
	const bool unsigned_banks = sampled_uint_total > 0;
	const auto mirror_unfilled_bank = [&](int declared, int declared_uint, VulkanImage**& primary, const int*& primary_view,
	                                      VulkanImage**& uint_images, const int*& uint_view, int* primary_num, int* uint_num)
	{
		const bool primary_filled = !split_numeric_types || declared_uint < declared;
		const bool uint_filled    = split_numeric_types && declared_uint > 0;
		*primary_num              = declared;
		*uint_num                 = unsigned_banks ? declared : 0;
		if (!primary_filled)
		{
			primary      = uint_images;
			primary_view = uint_view;
		} else if (unsigned_banks && !uint_filled)
		{
			uint_images = primary;
			uint_view   = primary_view;
		}
	};
	int textures2d_sampled_num            = 0;
	int textures2d_sampled_uint_num       = 0;
	int textures2d_array_sampled_num      = 0;
	int textures2d_array_sampled_uint_num = 0;
	int textures3d_sampled_num            = 0;
	int textures3d_sampled_uint_num       = 0;
	mirror_unfilled_bank(bind.textures2D.textures2d_sampled_num, bind.textures2D.textures2d_sampled_uint_num, textures2d_sampled,
	                     textures2d_sampled_view, textures2d_sampled_uint, textures2d_sampled_uint_view, &textures2d_sampled_num,
	                     &textures2d_sampled_uint_num);
	mirror_unfilled_bank(bind.textures2D.textures2d_array_sampled_num, bind.textures2D.textures2d_array_sampled_uint_num,
	                     textures2d_array_sampled, textures2d_array_sampled_view, textures2d_array_sampled_uint,
	                     textures2d_array_sampled_uint_view, &textures2d_array_sampled_num, &textures2d_array_sampled_uint_num);
	mirror_unfilled_bank(bind.textures2D.textures3d_sampled_num, bind.textures2D.textures3d_sampled_uint_num, textures3d_sampled,
	                     textures3d_sampled_view, textures3d_sampled_uint, textures3d_sampled_uint_view, &textures3d_sampled_num,
	                     &textures3d_sampled_uint_num);
	int        sampled_descriptor_num = sampled_total;
	int        textures2d_storage_num = bind.textures2D.textures2d_storage_num;
	int        samplers_num           = bind.samplers.samplers_num;
	int        gds_buffers_num        = ShaderGdsBufferBound(bind.gds_pointers) ? 1 : 0;
	const bool vsharp_uniform_buffer  = bind.vsharp_uniform_buffer;

	EXIT_IF(storage_buffers_num < 0 || storage_buffers_num > BUFFERS_MAX);
	EXIT_IF(sampled_descriptor_num < 0 || sampled_descriptor_num > TEXTURES_SAMPLED_MAX);
	EXIT_IF(textures2d_array_sampled_num < 0 || textures2d_array_sampled_num > TEXTURES_SAMPLED_MAX);
	EXIT_IF(textures3d_sampled_num < 0 || textures3d_sampled_num > TEXTURES_SAMPLED_MAX);
	EXIT_IF(textures2d_sampled_uint_num < 0 || textures2d_sampled_uint_num > TEXTURES_SAMPLED_MAX);
	EXIT_IF(textures2d_array_sampled_uint_num < 0 || textures2d_array_sampled_uint_num > TEXTURES_SAMPLED_MAX);
	EXIT_IF(textures3d_sampled_uint_num < 0 || textures3d_sampled_uint_num > TEXTURES_SAMPLED_MAX);
	EXIT_IF(textures2d_storage_num < 0 || textures2d_storage_num > TEXTURES_STORAGE_MAX);
	EXIT_IF(samplers_num < 0 || samplers_num > SAMPLERS_MAX);
	EXIT_IF(storage_buffers == nullptr);
	EXIT_IF(vsharp_uniform_buffer && vsharp_buffer == nullptr);
	ShaderDescriptorLayoutPlan layout_plan {};
	EXIT_IF(!ShaderBuildDescriptorLayoutPlan(bind, &layout_plan));

	Core::LockGuard lock(m_mutex);

	auto* gctx = g_render_ctx->GetGraphicCtx();
	EXIT_IF(gctx == nullptr);

	// The probe's vectors keep their capacity, so a lookup allocates nothing.
	Set& nset = m_probe;
	nset.set                               = nullptr;
	nset.textures2d_sampled_num            = textures2d_sampled_num;
	nset.textures2d_sampled_depth_num      = bind.textures2D.textures2d_sampled_depth_num;
	nset.textures2d_array_sampled_num      = textures2d_array_sampled_num;
	nset.textures3d_sampled_num            = textures3d_sampled_num;
	nset.textures2d_sampled_uint_num       = textures2d_sampled_uint_num;
	nset.textures2d_array_sampled_uint_num = textures2d_array_sampled_uint_num;
	nset.textures3d_sampled_uint_num       = textures3d_sampled_uint_num;
	nset.textures2d_storage_num            = textures2d_storage_num;
	nset.gds_buffers_num                   = gds_buffers_num;
	nset.vsharp_uniform_buffer             = vsharp_uniform_buffer;
	nset.vsharp_uniform_buffer_key         = {};
	nset.stage                             = stage;
	nset.layout_key = layout_plan.CacheKey(static_cast<uint32_t>(stage));
	nset.storage_buffers.clear();
	for (int i = 0; i < storage_buffers_num; i++)
	{
		nset.storage_buffers.push_back(storage_buffers[i] != nullptr ? storage_buffers[i]->DescriptorKey() : VulkanBufferDescriptorKey {});
	}
	nset.images.clear();
	const auto add_images = [&nset](VulkanImage* const* images, const int* views, int num)
	{
		for (int i = 0; i < num; i++)
		{
			nset.images.push_back({images[i] != nullptr ? images[i]->memory.unique_id : 0u, static_cast<uint8_t>(views[i])});
		}
	};
	add_images(textures2d_sampled, textures2d_sampled_view, textures2d_sampled_num);
	add_images(textures2d_sampled_depth, textures2d_sampled_depth_view, nset.textures2d_sampled_depth_num);
	add_images(textures2d_array_sampled, textures2d_array_sampled_view, textures2d_array_sampled_num);
	add_images(textures3d_sampled, textures3d_sampled_view, textures3d_sampled_num);
	add_images(textures2d_sampled_uint, textures2d_sampled_uint_view, textures2d_sampled_uint_num);
	add_images(textures2d_array_sampled_uint, textures2d_array_sampled_uint_view, textures2d_array_sampled_uint_num);
	add_images(textures3d_sampled_uint, textures3d_sampled_uint_view, textures3d_sampled_uint_num);
	add_images(textures2d_storage, textures2d_storage_view, textures2d_storage_num);
	nset.samplers_id.assign(samplers, samplers + samplers_num);
	for (int i = 0; i < gds_buffers_num; i++)
	{
		nset.gds_buffers_id[i] = gds_buffers[i]->memory.unique_id;
	}
	if (vsharp_uniform_buffer)
	{
		nset.vsharp_uniform_buffer_key = vsharp_buffer->DescriptorKey();
	}
	nset.hash = CalcHash(nset);

	// A GPU-owned render target starts UNDEFINED and may be sampled before any
	// pass writes it. The descriptor's declared layout still applies, so record
	// the discard transition here; the cached-set return must not skip it.
	auto transition_undefined_sampled = [&](VulkanImage** images, int count)
	{
		for (int i = 0; i < count; i++)
		{
			auto* image = images[i];
			if (image == nullptr || image->layout != VK_IMAGE_LAYOUT_UNDEFINED)
			{
				continue;
			}
			const auto layout = IsStorageAliasedSampledImage(image, textures2d_storage, textures2d_storage_num)
			                        ? VK_IMAGE_LAYOUT_GENERAL
			                        : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			UtilTransitionColorImageLayout(buffer, image, layout);
		}
	};
	transition_undefined_sampled(textures2d_sampled, textures2d_sampled_num);
	transition_undefined_sampled(textures2d_array_sampled, textures2d_array_sampled_num);
	transition_undefined_sampled(textures3d_sampled, textures3d_sampled_num);
	transition_undefined_sampled(textures2d_sampled_uint, textures2d_sampled_uint_num);
	transition_undefined_sampled(textures2d_array_sampled_uint, textures2d_array_sampled_uint_num);
	transition_undefined_sampled(textures3d_sampled_uint, textures3d_sampled_uint_num);
	for (int i = 0; i < textures2d_storage_num; i++)
	{
		auto* image = textures2d_storage[i];
		if (image != nullptr && image->layout == VK_IMAGE_LAYOUT_UNDEFINED)
		{
			UtilTransitionColorImageLayout(buffer, image, VK_IMAGE_LAYOUT_GENERAL);
		}
	}

	if (const int found = FindSet(nset); found != -1)
	{
		RecordSetUse(found, buffer);
		return m_sets[found].set;
	}

	// A set binding a buffer the snapshot pool just recaptured for another guest range
	// is never looked up again, and a set seen for the first time often is not either:
	// indexing it and trimming it later costs more than its creation. It returns to the
	// recycled sets once its submission completes; a set asked for again is cached.
	SubmissionId uncached_submission {};
	const bool   recaptured = std::any_of(storage_buffers, storage_buffers + storage_buffers_num, [](const VulkanBuffer* storage)
	                                      { return storage != nullptr && storage->uncached_descriptor_sets; });
	const bool   uncached   = (recaptured || !AdmitSet(nset.hash)) && buffer != nullptr && buffer->GetSubmissionId(&uncached_submission);

	KYTY_PROFILER_END_BLOCK;

	KYTY_PROFILER_BLOCK("DescriptorCache::GetDescriptor::create");

	auto* new_set = Allocate(stage, layout_plan);
	EXIT_IF(new_set == nullptr);

	VkDescriptorBufferInfo buffer_info[BUFFERS_MAX];
	for (int i = 0; i < storage_buffers_num; i++)
	{
		// PrepareStorageBuffers must always materialize a carrier (including empty OOB
		// and null V#). A null entry here is a host bug, not a guest layout.
		EXIT_IF(storage_buffers[i] == nullptr || storage_buffers[i]->buffer == nullptr);
		const uint64_t sub = storage_buffers[i]->descriptor_sub_offset;
		EXIT_IF(storage_buffers[i]->guest_offset < sub);
		buffer_info[i].buffer = storage_buffers[i]->buffer;
		buffer_info[i].offset = storage_buffers[i]->guest_offset - sub;
		EXIT_IF(storage_buffers[i]->descriptor_range == 0u);
		buffer_info[i].range  = storage_buffers[i]->descriptor_range + sub;
	}

	const bool             write_mask = bind.storage_buffers.write_mask_binding_index >= 0;
	VkDescriptorBufferInfo write_mask_info[BUFFERS_MAX];
	for (int i = 0; write_mask && i < storage_buffers_num; i++)
	{
		const VulkanBuffer* mask  = storage_buffers[i]->write_mask != nullptr ? storage_buffers[i]->write_mask : WriteMaskSink(gctx);
		write_mask_info[i].buffer = mask->buffer;
		write_mask_info[i].offset = 0;
		write_mask_info[i].range  = mask->descriptor_range;
	}

	VkDescriptorImageInfo texture2d_sampled_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < textures2d_sampled_num; i++)
	{
		texture2d_sampled_info[i].sampler   = nullptr;
		texture2d_sampled_info[i].imageView = textures2d_sampled[i]->image_view[SampledViewIndex(textures2d_sampled_view[i])];
		texture2d_sampled_info[i].imageLayout = IsDepthSampledView(textures2d_sampled_view[i])
		                                             ? SampledDepthLayout(textures2d_sampled_view[i])
		                                             : (IsStorageAliasedSampledImage(textures2d_sampled[i], textures2d_storage,
		                                                                                textures2d_storage_num)
		                                                    ? VK_IMAGE_LAYOUT_GENERAL
		                                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	VkDescriptorImageInfo texture2d_sampled_depth_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < nset.textures2d_sampled_depth_num; i++)
	{
		texture2d_sampled_depth_info[i].sampler     = nullptr;
		texture2d_sampled_depth_info[i].imageView =
		    textures2d_sampled_depth[i]->image_view[SampledViewIndex(textures2d_sampled_depth_view[i])];
		texture2d_sampled_depth_info[i].imageLayout = SampledDepthLayout(textures2d_sampled_depth_view[i]);
	}

	VkDescriptorImageInfo texture2d_array_sampled_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < textures2d_array_sampled_num; i++)
	{
		texture2d_array_sampled_info[i].sampler   = nullptr;
		texture2d_array_sampled_info[i].imageView =
		    textures2d_array_sampled[i]->image_view[SampledViewIndex(textures2d_array_sampled_view[i])];
		texture2d_array_sampled_info[i].imageLayout = IsDepthSampledView(textures2d_array_sampled_view[i])
		                                                   ? SampledDepthLayout(textures2d_array_sampled_view[i])
		                                                   : (IsStorageAliasedSampledImage(textures2d_array_sampled[i], textures2d_storage,
		                                                                                      textures2d_storage_num)
		                                                          ? VK_IMAGE_LAYOUT_GENERAL
		                                                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	VkDescriptorImageInfo texture2d_storage_info[TEXTURES_STORAGE_MAX];
	for (int i = 0; i < textures2d_storage_num; i++)
	{
		texture2d_storage_info[i].sampler     = nullptr;
		texture2d_storage_info[i].imageView   = textures2d_storage[i]->image_view[textures2d_storage_view[i]];
		texture2d_storage_info[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
	}

	VkDescriptorImageInfo sampler_info[SAMPLERS_MAX];
	for (int i = 0; i < samplers_num; i++)
	{
		sampler_info[i].sampler     = g_render_ctx->GetSamplerCache()->GetSampler(samplers[i]);
		sampler_info[i].imageView   = nullptr;
		sampler_info[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	VkDescriptorBufferInfo gds_buffer_info[GDS_BUFFER_MAX];
	for (int i = 0; i < gds_buffers_num; i++)
	{
		gds_buffer_info[i].buffer = gds_buffers[i]->buffer;
		gds_buffer_info[i].offset = 0;
		gds_buffer_info[i].range  = VK_WHOLE_SIZE;
	}

	VkDescriptorImageInfo texture3d_sampled_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < textures3d_sampled_num; i++)
	{
		texture3d_sampled_info[i].sampler     = nullptr;
		texture3d_sampled_info[i].imageView   = textures3d_sampled[i]->image_view[textures3d_sampled_view[i]];
		texture3d_sampled_info[i].imageLayout = IsStorageAliasedSampledImage(textures3d_sampled[i], textures2d_storage,
		                                                           textures2d_storage_num)
		                                                  ? VK_IMAGE_LAYOUT_GENERAL
		                                                  : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	VkDescriptorImageInfo texture2d_sampled_uint_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < textures2d_sampled_uint_num; i++)
	{
		texture2d_sampled_uint_info[i].sampler   = nullptr;
		texture2d_sampled_uint_info[i].imageView =
		    textures2d_sampled_uint[i]->image_view[SampledViewIndex(textures2d_sampled_uint_view[i])];
		texture2d_sampled_uint_info[i].imageLayout = IsDepthSampledView(textures2d_sampled_uint_view[i])
		                                                  ? SampledDepthLayout(textures2d_sampled_uint_view[i])
		                                                  : (IsStorageAliasedSampledImage(textures2d_sampled_uint[i], textures2d_storage,
		                                                                                     textures2d_storage_num)
		                                                         ? VK_IMAGE_LAYOUT_GENERAL
		                                                         : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	VkDescriptorImageInfo texture2d_array_sampled_uint_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < textures2d_array_sampled_uint_num; i++)
	{
		texture2d_array_sampled_uint_info[i].sampler   = nullptr;
		texture2d_array_sampled_uint_info[i].imageView =
		    textures2d_array_sampled_uint[i]->image_view[SampledViewIndex(textures2d_array_sampled_uint_view[i])];
		texture2d_array_sampled_uint_info[i].imageLayout = IsDepthSampledView(textures2d_array_sampled_uint_view[i])
		                                                        ? SampledDepthLayout(textures2d_array_sampled_uint_view[i])
		                                                        : (IsStorageAliasedSampledImage(textures2d_array_sampled_uint[i],
		                                                                                           textures2d_storage,
		                                                                                           textures2d_storage_num)
		                                                               ? VK_IMAGE_LAYOUT_GENERAL
		                                                               : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	VkDescriptorImageInfo texture3d_sampled_uint_info[TEXTURES_SAMPLED_MAX];
	for (int i = 0; i < textures3d_sampled_uint_num; i++)
	{
		texture3d_sampled_uint_info[i].sampler     = nullptr;
		texture3d_sampled_uint_info[i].imageView   = textures3d_sampled_uint[i]->image_view[textures3d_sampled_uint_view[i]];
		texture3d_sampled_uint_info[i].imageLayout = IsStorageAliasedSampledImage(textures3d_sampled_uint[i], textures2d_storage,
		                                                            textures2d_storage_num)
		                                                   ? VK_IMAGE_LAYOUT_GENERAL
		                                                   : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	for (int i = 0; i < textures2d_sampled_num; i++) { TraceUndefinedSampledImage(textures2d_sampled[i], "2d-sampled", i); }
	for (int i = 0; i < nset.textures2d_sampled_depth_num; i++) { TraceUndefinedSampledImage(textures2d_sampled_depth[i], "2d-sampled-depth", i); }
	for (int i = 0; i < textures2d_array_sampled_num; i++) { TraceUndefinedSampledImage(textures2d_array_sampled[i], "2d-array-sampled", i); }
	for (int i = 0; i < textures3d_sampled_num; i++) { TraceUndefinedSampledImage(textures3d_sampled[i], "3d-sampled", i); }
	for (int i = 0; i < textures2d_sampled_uint_num; i++) { TraceUndefinedSampledImage(textures2d_sampled_uint[i], "2d-sampled-uint", i); }
	for (int i = 0; i < textures2d_array_sampled_uint_num; i++) { TraceUndefinedSampledImage(textures2d_array_sampled_uint[i], "2d-array-sampled-uint", i); }
	for (int i = 0; i < textures3d_sampled_uint_num; i++) { TraceUndefinedSampledImage(textures3d_sampled_uint[i], "3d-sampled-uint", i); }
	for (int i = 0; i < textures2d_storage_num; i++) { TraceUndefinedSampledImage(textures2d_storage[i], "2d-storage", i); }

	VkDescriptorBufferInfo vsharp_buffer_info {};
	if (vsharp_uniform_buffer)
	{
		EXIT_IF(vsharp_buffer->descriptor_range != bind.push_constant_size);
		vsharp_buffer_info.buffer = vsharp_buffer->buffer;
		vsharp_buffer_info.offset = 0;
		vsharp_buffer_info.range  = vsharp_buffer->descriptor_range;
	}

	uint32_t binding_num = 0;

	constexpr uint32_t B_MAX = 13;

	VkWriteDescriptorSet descriptor_write[B_MAX];

	if (storage_buffers_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.storage_buffers.binding_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		descriptor_write[binding_num].descriptorCount  = storage_buffers_num;
		descriptor_write[binding_num].pBufferInfo      = buffer_info;
		descriptor_write[binding_num].pImageInfo       = nullptr;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures2d_sampled_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures2d_sampled_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture2d_sampled_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (nset.textures2d_sampled_depth_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_depth_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = nset.textures2d_sampled_depth_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture2d_sampled_depth_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures2d_array_sampled_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_array_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures2d_array_sampled_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture2d_array_sampled_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures2d_storage_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_storage_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures2d_storage_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture2d_storage_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (samplers_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.samplers.binding_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLER;
		descriptor_write[binding_num].descriptorCount  = samplers_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = sampler_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (gds_buffers_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.gds_pointers.binding_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		descriptor_write[binding_num].descriptorCount  = gds_buffers_num;
		descriptor_write[binding_num].pBufferInfo      = gds_buffer_info;
		descriptor_write[binding_num].pImageInfo       = nullptr;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures3d_sampled_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_3d_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures3d_sampled_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture3d_sampled_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures2d_sampled_uint_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_uint_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures2d_sampled_uint_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture2d_sampled_uint_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures2d_array_sampled_uint_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_array_uint_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures2d_array_sampled_uint_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture2d_array_sampled_uint_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (textures3d_sampled_uint_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.textures2D.binding_sampled_3d_uint_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		descriptor_write[binding_num].descriptorCount  = textures3d_sampled_uint_num;
		descriptor_write[binding_num].pBufferInfo      = nullptr;
		descriptor_write[binding_num].pImageInfo       = texture3d_sampled_uint_info;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (vsharp_uniform_buffer)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.vsharp_binding_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		descriptor_write[binding_num].descriptorCount  = 1;
		descriptor_write[binding_num].pBufferInfo      = &vsharp_buffer_info;
		descriptor_write[binding_num].pImageInfo       = nullptr;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	if (write_mask && storage_buffers_num > 0)
	{
		EXIT_IF(binding_num >= B_MAX);
		descriptor_write[binding_num].sType            = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		descriptor_write[binding_num].pNext            = nullptr;
		descriptor_write[binding_num].dstSet           = new_set->set;
		descriptor_write[binding_num].dstBinding       = bind.storage_buffers.write_mask_binding_index;
		descriptor_write[binding_num].dstArrayElement  = 0;
		descriptor_write[binding_num].descriptorType   = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		descriptor_write[binding_num].descriptorCount  = storage_buffers_num;
		descriptor_write[binding_num].pBufferInfo      = write_mask_info;
		descriptor_write[binding_num].pImageInfo       = nullptr;
		descriptor_write[binding_num].pTexelBufferView = nullptr;
		binding_num++;
	}

	vkUpdateDescriptorSets(gctx->device, binding_num, descriptor_write, 0, nullptr);

	if (uncached)
	{
		if (m_uncached_submissions.empty() || m_uncached_submissions.back() != uncached_submission)
		{
			m_uncached_submissions.push_back(uncached_submission);
		}
		m_uncached_sets.push_back(new_set);
		return new_set;
	}

	nset.set = new_set;

	int index = 0;

	if (m_first_free_set != -1)
	{
		index            = m_first_free_set;
		auto& set        = m_sets[m_first_free_set];
		m_first_free_set = set.next_free_set;
		set              = nset;
	} else
	{
		index = static_cast<int>(m_sets.Size());
		m_sets.Add(nset);
	}

	int& head                    = m_sets_by_hash.FindOrInsert(nset.hash);
	m_sets[index].next_same_hash = head;
	head                         = index;
	IndexSet(index);
	m_live_sets++;
	RecordSetUse(index, buffer);

	return new_set;
}

void DescriptorCache::CollectResourceIds(const Set& s, std::vector<uint64_t>* ids)
{
	EXIT_IF(ids == nullptr);
	ids->clear();
	for (const auto& image: s.images)
	{
		ids->push_back(image.unique_id);
	}
	for (const auto& buffer: s.storage_buffers)
	{
		ids->push_back(buffer.unique_id);
	}
	if (s.vsharp_uniform_buffer)
	{
		ids->push_back(s.vsharp_uniform_buffer_key.unique_id);
	}
	std::sort(ids->begin(), ids->end());
	ids->erase(std::unique(ids->begin(), ids->end()), ids->end());
}

void DescriptorCache::IndexSet(int index)
{
	CollectResourceIds(m_sets.At(index), &m_resource_ids);
	auto& set = m_sets[index];
	set.resources.clear();
	for (const auto id: m_resource_ids)
	{
		auto& references = m_sets_by_resource[id];
		set.resources.push_back({id, static_cast<uint32_t>(references.size())});
		references.push_back({index, static_cast<uint32_t>(set.resources.size() - 1u)});
	}
}

VulkanDescriptorSet* DescriptorCache::UnindexSet(int index)
{
	LruUnlink(index);
	auto& set = m_sets[index];
	EXIT_IF(set.set == nullptr);
	for (const auto& resource: set.resources)
	{
		auto it = m_sets_by_resource.find(resource.unique_id);
		EXIT_IF(it == m_sets_by_resource.end() || resource.position >= it->second.size());
		auto&      references = it->second;
		const auto moved      = references.back();
		references[resource.position] = moved;
		m_sets[moved.set].resources[moved.slot].position = resource.position;
		references.pop_back();
		if (references.empty())
		{
			m_sets_by_resource.erase(it);
		}
	}
	auto* released = set.set;
	int*  head     = m_sets_by_hash.Find(set.hash);
	EXIT_IF(head == nullptr);
	if (*head == index)
	{
		if (set.next_same_hash == -1)
		{
			m_sets_by_hash.Erase(set.hash);
		} else
		{
			*head = set.next_same_hash;
		}
	} else
	{
		int previous = *head;
		while (m_sets[previous].next_same_hash != index)
		{
			previous = m_sets[previous].next_same_hash;
			EXIT_IF(previous == -1);
		}
		m_sets[previous].next_same_hash = set.next_same_hash;
	}
	// A free slot keeps the capacity of its binding vectors: the set later copied
	// into it then allocates nothing.
	Set freed;
	const auto keep = [](auto* from, auto* to)
	{
		from->clear();
		std::swap(*from, *to);
	};
	keep(&set.storage_buffers, &freed.storage_buffers);
	keep(&set.images, &freed.images);
	keep(&set.samplers_id, &freed.samplers_id);
	keep(&set.resources, &freed.resources);
	set               = std::move(freed);
	set.next_free_set = m_first_free_set;
	m_first_free_set  = index;
	EXIT_IF(m_live_sets == 0);
	m_live_sets--;
	return released;
}

// A resource can be deleted while a submission that bound one of its sets is
// still pending; only a set with every recorded use complete may be rewritten.
void DescriptorCache::ReleaseSet(int index)
{
	const auto& set      = m_sets.At(index);
	const bool  complete = !set.untracked_use && GpuMemorySubmissionsComplete(set.uses.Dependencies());
	auto*       released = UnindexSet(index);
	if (complete)
	{
		Recycle(released);
		return;
	}
	Free(released);
}

// A set with an untracked use cannot tell when it is idle, so it never joins the trim order.
void DescriptorCache::RecordSetUse(int index, CommandBuffer* buffer)
{
	LruUnlink(index);
	auto&        set = m_sets[index];
	SubmissionId submission {};
	if (buffer == nullptr || !buffer->GetSubmissionId(&submission) || set.uses.RecordUse(submission) != GpuDeferredDeletionResult::Success)
	{
		set.untracked_use = true;
	}
	if (!set.untracked_use)
	{
		LruAppend(index);
	}
}

void DescriptorCache::LruUnlink(int index)
{
	auto& set = m_sets[index];
	if (!set.in_lru)
	{
		return;
	}
	if (set.lru_older != -1)
	{
		m_sets[set.lru_older].lru_newer = set.lru_newer;
	} else
	{
		m_lru_oldest = set.lru_newer;
	}
	if (set.lru_newer != -1)
	{
		m_sets[set.lru_newer].lru_older = set.lru_older;
	} else
	{
		m_lru_newest = set.lru_older;
	}
	set.lru_older = -1;
	set.lru_newer = -1;
	set.in_lru    = false;
}

void DescriptorCache::LruAppend(int index)
{
	auto& set     = m_sets[index];
	set.lru_older = m_lru_newest;
	set.lru_newer = -1;
	set.in_lru    = true;
	if (m_lru_newest != -1)
	{
		m_sets[m_lru_newest].lru_newer = index;
	} else
	{
		m_lru_oldest = index;
	}
	m_lru_newest = index;
}

// Sets are otherwise released only with a resource they reference, so long-lived
// resources bound in many combinations grow the cache until pool allocation fails.
// At the live limit the least recently used tracked sets are unindexed at once and
// freed after every submission that recorded them completes.
void DescriptorCache::TrimSets()
{
	std::vector<SubmissionId>         submissions;
	std::vector<VulkanDescriptorSet*> sets;
	{
		Core::LockGuard lock(m_mutex);
		if (m_live_sets < LIVE_SETS_MAX)
		{
			return;
		}
		sets.reserve(TRIM_SETS);
		for (uint32_t i = 0; i < TRIM_SETS && m_lru_oldest != -1; i++)
		{
			const int   index = m_lru_oldest;
			const auto& uses  = m_sets.At(index).uses.Dependencies();
			// Only a set with a recorded use joins the trim order.
			EXIT_IF(uses.empty());
			submissions.insert(submissions.end(), uses.begin(), uses.end());
			sets.push_back(UnindexSet(index));
		}
	}
	if (sets.empty())
	{
		return;
	}
	// One deferral for the whole trim: these are the least recently used sets, so
	// waiting for the newest of their uses delays their recycling by little.
	// The deletion queue may run a ready task synchronously, and resource deletion
	// enters this cache under the GPU memory lock: enqueue without holding m_mutex.
	GpuMemoryDeferUntilSubmissionsComplete(std::move(submissions), [this, sets = std::move(sets)]() {
		for (auto* set: sets)
		{
			Recycle(set);
		}
	});
}

// A recording's uncached sets wait for its submission as one deferral, made when
// another recording asks for a set. As in TrimSets, the deletion queue may run a
// ready task synchronously: enqueue without holding m_mutex.
void DescriptorCache::DeferUncachedSets(CommandBuffer* buffer)
{
	SubmissionId current {};
	const bool   has_current = buffer != nullptr && buffer->GetSubmissionId(&current);

	std::vector<SubmissionId>         submissions;
	std::vector<VulkanDescriptorSet*> sets;
	{
		Core::LockGuard lock(m_mutex);
		if (m_uncached_sets.empty() || (has_current && m_uncached_submissions.back() == current))
		{
			return;
		}
		submissions.swap(m_uncached_submissions);
		sets.swap(m_uncached_sets);
	}
	GpuMemoryDeferUntilSubmissionsComplete(std::move(submissions), [this, sets = std::move(sets)]() {
		for (auto* set: sets)
		{
			Recycle(set);
		}
	});
}

// Candidates come from the reverse index; `references` keeps each caller's
// exact ownership rule. Sets are released in index order.
template <typename References>
void DescriptorCache::FreeSetsReferencing(uint64_t unique_id, References references)
{
	const auto it = m_sets_by_resource.find(unique_id);
	if (it == m_sets_by_resource.end())
	{
		return;
	}
	std::vector<int> candidates;
	candidates.reserve(it->second.size());
	for (const auto& reference: it->second)
	{
		candidates.push_back(reference.set);
	}
	std::sort(candidates.begin(), candidates.end());
	for (const int index: candidates)
	{
		if (references(m_sets.At(index)))
		{
			ReleaseSet(index);
		}
	}
}

void DescriptorCache::FreeDescriptor(VulkanBuffer* buffer)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(buffer == nullptr);
	if (!VulkanBufferNeedsDescriptorInvalidation(buffer->usage))
	{
		return;
	}

	Core::LockGuard lock(m_mutex);
	const uint64_t  unique_id = buffer->memory.unique_id;
	FreeSetsReferencing(unique_id, [unique_id](const Set& set) {
		return VulkanDescriptorReferencesBuffer(set.storage_buffers.data(), static_cast<int>(set.storage_buffers.size()),
		                                        set.vsharp_uniform_buffer, set.vsharp_uniform_buffer_key, unique_id);
	});
}

void DescriptorCache::FreeDescriptor(VulkanImage* image)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(image == nullptr);

	Core::LockGuard lock(m_mutex);
	const uint64_t  unique_id = image->memory.unique_id;
	FreeSetsReferencing(unique_id, [unique_id](const Set& set) {
		// The depth bank is not matched, as before the compact key.
		const auto depth_begin = set.images.begin() + set.textures2d_sampled_num;
		const auto depth_end   = depth_begin + set.textures2d_sampled_depth_num;
		const auto references  = [unique_id](const ImageSlot& image) { return image.unique_id == unique_id; };
		return std::any_of(set.images.begin(), depth_begin, references) || std::any_of(depth_end, set.images.end(), references);
	});
}

void DescriptorCache::DeleteAllForTesting(GraphicContext* ctx)
{
	EXIT_IF(ctx == nullptr || ctx->device == VK_NULL_HANDLE);
	Core::LockGuard lock(m_mutex);

	for (auto& pool: m_pools)
	{
		if (pool.pool != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorPool(ctx->device, pool.pool, nullptr);
			pool.pool = VK_NULL_HANDLE;
		}
	}
	for (auto& set: m_sets)
	{
		delete set.set;
		set.set = nullptr;
	}
	for (auto* set: m_recycled_order)
	{
		delete set;
	}
	m_recycled_order.clear();
	m_recycled_sets.clear();
	for (const auto& [key, layout]: m_descriptor_set_layouts)
	{
		(void)key;
		if (layout != VK_NULL_HANDLE)
		{
			vkDestroyDescriptorSetLayout(ctx->device, layout, nullptr);
		}
	}

	m_descriptor_set_layouts.clear();
	m_sets_by_hash.Clear();
	m_sets_by_resource.clear();
	m_sets.Clear();
	m_pools.Clear();
	m_first_free_set  = -1;
	m_first_free_pool = -1;
	m_live_sets       = 0;
	m_lru_oldest      = -1;
	m_lru_newest      = -1;
}

VkDescriptorSetLayout DescriptorCache::GetDescriptorSetLayout(Stage stage, const ShaderBindResources& bind)
{
	ShaderDescriptorLayoutPlan plan {};
	EXIT_IF(!ShaderBuildDescriptorLayoutPlan(bind, &plan));
	return GetDescriptorSetLayout(stage, plan);
}

VkDescriptorSetLayout DescriptorCache::GetDescriptorSetLayout(Stage stage, const ShaderDescriptorLayoutPlan& plan)
{
	Core::LockGuard lock(m_mutex);
	return GetOrCreateLayout(stage, plan);
}

void DeleteFramebuffer(VideoOutVulkanImage* image)
{
	g_render_ctx->GetBindlessHeapCache()->OnImageDeleted(image);
	g_render_ctx->GetFramebufferCache()->FreeFramebufferByColor(image);
}

void DeleteFramebuffer(RenderTextureVulkanImage* image)
{
	g_render_ctx->GetFramebufferCache()->FreeFramebufferByColor(image);
}

void DeleteFramebuffer(DepthStencilVulkanImage* image)
{
	g_render_ctx->GetBindlessHeapCache()->OnImageDeleted(image);
	g_render_ctx->ReleaseDepthStencilCopySource(image->memory.unique_id);
	g_render_ctx->GetFramebufferCache()->FreeFramebufferByDepth(image);
}

void DeleteDescriptor(VulkanBuffer* buffer)
{
	g_render_ctx->GetDescriptorCache()->FreeDescriptor(buffer);
}

void DeleteDescriptor(TextureVulkanImage* image)
{
	g_render_ctx->GetBindlessHeapCache()->OnImageDeleted(image);
	g_render_ctx->GetDescriptorCache()->FreeDescriptor(image);
}

void DeleteDescriptor(StorageTextureVulkanImage* image)
{
	g_render_ctx->GetBindlessHeapCache()->OnImageDeleted(image);
	g_render_ctx->GetDescriptorCache()->FreeDescriptor(image);
}

void DeleteDescriptor(RenderTextureVulkanImage* image)
{
	g_render_ctx->GetBindlessHeapCache()->OnImageDeleted(image);
	g_render_ctx->GetDescriptorCache()->FreeDescriptor(image);
}

// Logic ops (0x0a-0x0f) combine the stored value with STENCILOPVAL. Vulkan has no logic stencil ops, so each
// becomes ZERO, INVERT or a set restricted to the bits the op changes (*write_bits, ANDed into the write mask);
// returns false through *exact when one Vulkan op cannot produce the result.
static bool get_stencil_op(VkStencilOp* f, uint32_t* ref, uint8_t* write_bits, bool* exact, uint8_t op, uint8_t testval,
                           uint8_t writemask, uint8_t opval)
{
	VkStencilOp vk      = VK_STENCIL_OP_KEEP;
	uint32_t    r       = opval;
	bool        use_ref = true;
	uint8_t     bits    = 0xffu;
	// NAND and NOR are a single op only when STENCILOPVAL is all zeros or all ones within the write mask.
	const bool opval_none = (opval & writemask) == 0u;
	const bool opval_all  = (opval & writemask) == writemask;
	*exact                = true;

	switch (op)
	{
		case 0x00:
			vk      = VK_STENCIL_OP_KEEP;
			use_ref = false;
			break; /* Keep           */
		case 0x01:
			vk      = VK_STENCIL_OP_ZERO;
			use_ref = false;
			break; /* Zero           */
		case 0x02:
			vk = VK_STENCIL_OP_REPLACE;
			r  = 0xFF;
			break; /* Ones           */
		case 0x03:
			vk = VK_STENCIL_OP_REPLACE;
			r  = testval;
			break;                                                /* ReplaceTest    */
		case 0x04: vk = VK_STENCIL_OP_REPLACE; break; /* ReplaceOp      */
		// Vulkan's increment, decrement and invert ops never read the reference,
		// so they must not displace the compare value (STENCILTESTVAL).
		case 0x05:
			vk      = VK_STENCIL_OP_INCREMENT_AND_CLAMP;
			use_ref = false;
			break; /* AddClamp       */
		case 0x06:
			vk      = VK_STENCIL_OP_DECREMENT_AND_CLAMP;
			use_ref = false;
			break; /* SubClamp       */
		case 0x07:
			vk      = VK_STENCIL_OP_INVERT;
			use_ref = false;
			break; /* Invert         */
		case 0x08:
			vk      = VK_STENCIL_OP_INCREMENT_AND_WRAP;
			use_ref = false;
			break; /* AddWrap        */
		case 0x09:
			vk      = VK_STENCIL_OP_DECREMENT_AND_WRAP;
			use_ref = false;
			break; /* SubWrap        */
		case 0x0a:
			vk      = VK_STENCIL_OP_ZERO;
			bits    = static_cast<uint8_t>(~opval);
			use_ref = false;
			break; /* And            */
		case 0x0b:
			// The reference is also the compare value; keeping testval's bits leaves the compare intact
			// unless opval sets a compared bit testval lacks (checked by the caller).
			vk   = VK_STENCIL_OP_REPLACE;
			r    = static_cast<uint32_t>(testval | opval);
			bits = opval;
			break; /* Or             */
		case 0x0c:
			vk      = VK_STENCIL_OP_INVERT;
			bits    = opval;
			use_ref = false;
			break; /* Xor            */
		case 0x0d:
			if (opval_all)
			{
				vk      = VK_STENCIL_OP_INVERT;
				use_ref = false;
			} else if (opval_none)
			{
				vk = VK_STENCIL_OP_REPLACE;
				r  = 0xFF;
			} else
			{
				use_ref = false;
				*exact  = false;
			}
			break; /* Nand           */
		case 0x0e:
			if (opval_all)
			{
				vk      = VK_STENCIL_OP_ZERO;
				use_ref = false;
			} else if (opval_none)
			{
				vk      = VK_STENCIL_OP_INVERT;
				use_ref = false;
			} else
			{
				use_ref = false;
				*exact  = false;
			}
			break; /* Nor            */
		case 0x0f:
			vk      = VK_STENCIL_OP_INVERT;
			bits    = static_cast<uint8_t>(~opval);
			use_ref = false;
			break; /* Xnor           */
		default: KYTY_LOG_DEBUG("WARNING: invalid PM4 op (continuing)\n"); break;
	}
	*f          = vk;
	*ref        = r;
	*write_bits = bits;
	return use_ref;
}

bool get_stencil_state(PipelineStencilStaticState* s, PipelineStencilDynamicState* d, uint8_t func, uint8_t fail, uint8_t zpass,
                       uint8_t zfail, uint8_t testval, uint8_t mask, uint8_t writemask, uint8_t opval)
{
	EXIT_IF(s == nullptr || d == nullptr);

	uint32_t ref[3]        = {};
	bool     use_ref[3]    = {};
	uint8_t  write_bits[3] = {};
	bool     op_exact[3]   = {};

	use_ref[0]     = get_stencil_op(&s->failOp, ref + 0, write_bits + 0, op_exact + 0, fail, testval, writemask, opval);
	use_ref[1]     = get_stencil_op(&s->passOp, ref + 1, write_bits + 1, op_exact + 1, zpass, testval, writemask, opval);
	use_ref[2]     = get_stencil_op(&s->depthFailOp, ref + 2, write_bits + 2, op_exact + 2, zfail, testval, writemask, opval);
	s->compareOp   = static_cast<VkCompareOp>(func);
	d->compareMask = mask;
	bool exact     = op_exact[0] && op_exact[1] && op_exact[2];

	// The three ops share one write mask: the ops that write must agree on the bits a logic op narrows it to.
	// When they do not, the narrowing ops are dropped (KEEP) so the other ops keep their full mask.
	VkStencilOp* ops[3]     = {&s->failOp, &s->passOp, &s->depthFailOp};
	uint8_t      narrow     = 0xffu;
	bool         narrow_set = false;
	bool         conflict   = false;
	for (int i = 0; i < 3; i++)
	{
		if (*ops[i] == VK_STENCIL_OP_KEEP) { continue; }
		conflict   = conflict || (narrow_set && write_bits[i] != narrow);
		narrow     = write_bits[i];
		narrow_set = true;
	}
	if (conflict)
	{
		exact  = false;
		narrow = 0xffu;
		for (int i = 0; i < 3; i++)
		{
			if (write_bits[i] != 0xffu) { *ops[i] = VK_STENCIL_OP_KEEP; }
		}
	}
	d->writeMask = static_cast<uint8_t>(writemask & narrow);

	if (use_ref[0])
	{
		if ((ref[0] != ref[1] && use_ref[1]) || (ref[0] != ref[2] && use_ref[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (ref[0] != ref[1] && use_ref[1]) || (ref[0] != ref[2] && use_ref[2]) condition ignored (continuing)\n"); }
		d->reference = ref[0];
	} else if (use_ref[1])
	{
		if (ref[1] != ref[2] && use_ref[2]) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ref[1] != ref[2] && use_ref[2] condition ignored (continuing)\n"); }
		d->reference = ref[1];
	} else if (use_ref[2])
	{
		d->reference = ref[2];
	} else
	{
		d->reference = testval;
	}

	// A logic op that writes through the reference moves the compare value off testval.
	const bool logic_op      = fail >= 0x0au || zpass >= 0x0au || zfail >= 0x0au;
	const bool compare_reads = func != VK_COMPARE_OP_NEVER && func != VK_COMPARE_OP_ALWAYS;
	if (logic_op && compare_reads && ((d->reference ^ testval) & mask) != 0u) { exact = false; }
	if (logic_op && !exact)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: stencil logic op not expressible as one Vulkan op (fail=%u zpass=%u zfail=%u opval=0x%02x writemask=0x%02x)\n",
		               fail, zpass, zfail, opval, writemask);
	}
	return exact;
}

Vector<RenderTextureVulkanImage*> FindRenderTexture(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, bool exact)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer == nullptr);

	Vector<RenderTextureVulkanImage*> ret;

	// A recycled range can hold several exact aliases of other formats and extents; callers pick among all of them.
	auto objects = exact ? GpuMemoryFindEqualObjectsForSubmission(buffer, vaddr, size, GpuMemoryObjectType::RenderTexture)
	                     : GpuMemoryFindObjectsForSubmission(buffer, vaddr, size, GpuMemoryObjectType::RenderTexture, false, false);

	for (const auto& obj: objects)
	{
		if (obj.type == GpuMemoryObjectType::RenderTexture)
		{
			ret.Add(static_cast<RenderTextureVulkanImage*>(obj.obj));
		}
	}

	return ret;
}

StorageTextureVulkanImage* FindLatestStorageTexture(CommandBuffer* buffer, uint64_t vaddr, uint64_t size)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer == nullptr);

	// Guest memory is untyped: views of a recycled range in other formats keep the texels of their own last
	// write, and only the view of the latest storage write holds the bytes the guest wrote there.
	StorageTextureVulkanImage* latest = nullptr;
	for (const auto& obj: GpuMemoryFindEqualObjectsForSubmission(buffer, vaddr, size, GpuMemoryObjectType::StorageTexture))
	{
		auto* image = static_cast<StorageTextureVulkanImage*>(obj.obj);
		if (latest == nullptr || image->storage_write_stamp > latest->storage_write_stamp)
		{
			latest = image;
		}
	}
	return latest;
}

Vector<StorageTextureVulkanImage*> FindOverlappingStorageTextures(CommandBuffer* buffer, uint64_t vaddr, uint64_t size)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer == nullptr);

	Vector<StorageTextureVulkanImage*> ret;

	auto objects = GpuMemoryFindObjectsForSubmission(buffer, vaddr, size, GpuMemoryObjectType::StorageTexture, false, false);

	for (const auto& obj: objects)
	{
		if (obj.type == GpuMemoryObjectType::StorageTexture)
		{
			ret.Add(static_cast<StorageTextureVulkanImage*>(obj.obj));
		}
	}

	return ret;
}

// The depth-stencil image whose stencil plane is exactly [vaddr, vaddr + size) and spans width x height texels, or nullptr.
DepthStencilVulkanImage* FindStencilPlane(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, uint32_t width, uint32_t height)
{
	EXIT_IF(buffer == nullptr);
	DepthStencilVulkanImage* found = nullptr;
	for (const auto& object: GpuMemoryFindObjectsWithRangeForSubmission(buffer, vaddr, size, GpuMemoryObjectType::DepthStencilBuffer))
	{
		auto*      image  = static_cast<DepthStencilVulkanImage*>(object.obj);
		const auto extent = image->GetGuestExtent();
		if (image->stencil_vaddr != vaddr || extent.width != width || extent.height != height)
		{
			continue;
		}
		EXIT_IF(found != nullptr && found != image);
		found = image;
	}
	return found;
}

Vector<DepthStencilVulkanImage*> FindDepthStencil(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, bool exact)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer == nullptr);

	Vector<DepthStencilVulkanImage*> ret;

	auto objects = GpuMemoryFindObjectsForSubmission(buffer, vaddr, size, GpuMemoryObjectType::DepthStencilBuffer, exact, true);

	for (const auto& obj: objects)
	{
		if (obj.type == GpuMemoryObjectType::DepthStencilBuffer)
		{
			ret.Add(static_cast<DepthStencilVulkanImage*>(obj.obj));
		}
	}

	return ret;
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
