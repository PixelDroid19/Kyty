#ifndef EMULATOR_SRC_GRAPHICS_GRAPHICSRENDERBINDLESS_H_
#define EMULATOR_SRC_GRAPHICS_GRAPHICSRENDERBINDLESS_H_

#include "Kyty/Core/Common.h"
#include "Kyty/Core/Threads.h"

#include "Emulator/Common.h"
#include "Emulator/Graphics/GpuSubmissionTracker.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/Shader.h"

#include <cstdint>
#include <unordered_map>
#include <vector>
#include <vulkan/vulkan_core.h>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

class CommandBuffer;
struct RenderColorInfo;

// Vulkan 1.2 GPU-indexed descriptor heap cache (UPDATE_AFTER_BIND + PARTIALLY_BOUND +
// UPDATE_UNUSED_WHILE_PENDING). Shared across compute (Set 1) and graphics (Set 3) stages.
class BindlessHeapCache
{
public:
	BindlessHeapCache() = default;
	~BindlessHeapCache() = default;
	KYTY_CLASS_NO_COPY(BindlessHeapCache);

	// Thread-safe: may be called from compute precompile worker threads.
	VkDescriptorSetLayout GetDescriptorSetLayout();

	// Synchronizes guest heap changes, live GPU images, GPU miss ring entries and image layouts,
	// flushes metadata updates in-order into `buffer`, and binds the bindless descriptor set.
	void PrepareAndBind(uint64_t submit_id, CommandBuffer* buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
	                    const ShaderBindResources& bind, const VulkanImage* stencil_attached_depth,
	                    const RenderColorInfo* pass_color, VulkanImage* const* storage_images, int storage_images_num);

	// Clears any slots pointing at `image` before deferred destruction of its Vulkan views.
	void OnImageDeleted(VulkanImage* image);

	void DeleteAllForTesting(GraphicContext* ctx);

private:
	static constexpr uint32_t MAX_HEAPS              = 4u;
	static constexpr uint32_t MISS_RING_ENTRIES      = 16384u;
	static constexpr uint32_t META_HEADER_WORDS      = 36u;
	static constexpr uint32_t MAX_MISSES_PER_BIND    = 256u;
	static constexpr uint32_t EAGER_SLOT_THRESHOLD   = 512u;

	struct TextureSlotState
	{
		uint32_t     tsharp[8]  = {};
		uint64_t     guest_addr = 0;
		uint64_t     guest_size = 0;
		VulkanImage* image      = nullptr;
		uint64_t     image_id   = 0;
		VkImageView  vk_view         = VK_NULL_HANDLE;
		VkImageView  storage_vk_view = VK_NULL_HANDLE;
		VkImageLayout vk_layout      = VK_IMAGE_LAYOUT_UNDEFINED;
		uint32_t     meta_class = 7u; // 0 = unmaterialized, 1..6 = bound class, 7 = empty/invalid
		bool         gpu_owned  = false;
	};

	struct SamplerSlotState
	{
		uint32_t  ssharp[4] = {};
		VkSampler vk_sampler = VK_NULL_HANDLE;
		bool      valid      = false;
	};

	struct Heap
	{
		uint64_t tex_base   = 0;
		uint64_t tex_bytes  = 0;
		uint32_t tex_slots  = 0;
		uint64_t samp_base  = 0;
		uint64_t samp_bytes = 0;
		uint32_t samp_slots = 0;

		VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
		VulkanBuffer    meta_buf;
		VulkanBuffer    miss_buf;
		uint32_t*       miss_mapped      = nullptr;
		uint32_t        miss_read_cursor = 0;
		bool            meta_initialized = false;
		bool            header_dirty     = true;

		bool                  tex_dirty_registered = false;
		uint64_t              tex_evidence_version = 0;
		uint64_t              tex_dirty_snapshot   = 0;
		std::vector<uint64_t> tex_page_gens;

		bool                  samp_dirty_registered = false;
		uint64_t              samp_evidence_version = 0;
		uint64_t              samp_dirty_snapshot   = 0;

		uint64_t last_graph_generation = 0;
		uint64_t last_pin_submit_id    = 0;
		bool     has_last_pin_submit   = false;
		SubmissionId last_pin_submission {};

		std::vector<TextureSlotState> tex_state;
		std::vector<SamplerSlotState> samp_state;
		uint32_t                      sampler_valid_mask[32] = {};

		// Sorted (guest_addr, slot) index over non-zero texture slots for O(log N) live-image matching.
		std::vector<std::pair<uint64_t, uint32_t>> sorted_addr_slots;
		bool                                       addr_index_dirty = true;

		// Reverse map: VulkanImage::memory.unique_id -> list of bound slots.
		std::unordered_map<uint64_t, std::vector<uint32_t>> slots_by_image;
		// Unique currently-bound GPU-owned images (RenderTexture/DepthStencil/StorageTexture/VideoOut).
		std::unordered_map<uint64_t, VulkanImage*>          gpu_owned_images;
		// Pending per-slot metadata writes (slot -> value) flushed in-order via vkCmdUpdateBuffer.
		std::unordered_map<uint32_t, uint32_t>              pending_meta_updates;
	};

	struct ResolvedSlot
	{
		VulkanImage*  image           = nullptr;
		VkImageView   vk_view         = VK_NULL_HANDLE;
		VkImageView   storage_vk_view = VK_NULL_HANDLE;
		VkImageLayout vk_layout       = VK_IMAGE_LAYOUT_UNDEFINED;
		uint32_t      meta_class      = 7u;
		bool          gpu_owned       = false;
	};

	void EnsureLayoutAndPoolLocked(GraphicContext* gctx);
	Heap* FindOrCreateHeapLocked(GraphicContext* gctx, const ShaderBindResources& bind);
	void  AttachSamplerHeapLocked(Heap& heap, uint64_t samp_base, uint64_t samp_bytes);
	void  UnbindSlotLocked(Heap& heap, uint32_t slot, uint32_t new_meta);
	void  BindSlotLocked(Heap& heap, uint32_t slot, const ResolvedSlot& resolved,
	                     std::vector<VkDescriptorImageInfo>* image_infos, std::vector<VkWriteDescriptorSet>* writes);
	void  SyncTextureHeapGuestBytesLocked(Heap& heap);
	void  SyncSamplerHeapLocked(GraphicContext* gctx, Heap& heap);
	void  RebuildAddressIndexLocked(Heap& heap);
	void  SyncLiveImagesLocked(uint64_t submit_id, CommandBuffer* buffer, Heap& heap,
	                           std::vector<VkDescriptorImageInfo>* image_infos, std::vector<VkWriteDescriptorSet>* writes);
	void  DrainMissRingLocked(uint64_t submit_id, CommandBuffer* buffer, Heap& heap,
	                          std::vector<VkDescriptorImageInfo>* image_infos, std::vector<VkWriteDescriptorSet>* writes);
	bool  ResolveTextureSlot(uint64_t submit_id, CommandBuffer* buffer, const uint32_t tsharp[8], bool allow_guest_upload,
	                         ResolvedSlot* out);
	void  FlushMetaUpdatesLocked(CommandBuffer* buffer, Heap& heap);
	void  TransitionGpuOwnedImagesLocked(CommandBuffer* buffer, Heap& heap, const VulkanImage* stencil_attached_depth,
	                                     const RenderColorInfo* pass_color, VulkanImage* const* storage_images,
	                                     int storage_images_num, bool storage_write);
	void  DrainDeletedImagesLocked();
	void  PinBoundImagesForSubmissionLocked(CommandBuffer* buffer, Heap& heap);

	Core::Mutex           m_mutex;
	Core::Mutex           m_deleted_mutex;
	std::vector<uint64_t> m_deleted_image_ids;
	VkDescriptorSetLayout m_layout              = VK_NULL_HANDLE;
	VkDescriptorPool      m_pool                = VK_NULL_HANDLE;
	uint32_t              m_max_sampled_images  = 0;
	uint32_t              m_max_storage_images  = 0;
	uint32_t              m_max_samplers        = 0;
	std::vector<Heap*>    m_heaps;
};

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_SRC_GRAPHICS_GRAPHICSRENDERBINDLESS_H_ */
