#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICCONTEXT_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICCONTEXT_H_

#include "Kyty/Core/Common.h"
#include "Kyty/Core/Threads.h"

#include "Emulator/Common.h"
#include "Emulator/Graphics/GpuSubmissionTracker.h"
#include "Emulator/Graphics/Objects/GpuWritebackPageCache.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/SampleLocations.h"
#include "Emulator/Graphics/ShaderComputeWaveVulkan.h"
#include "Emulator/Graphics/VulkanBlend.h"
#include "Emulator/Graphics/VulkanSampler.h"

#include <vulkan/vulkan_core.h> // IWYU pragma: export

#include <atomic>
#include <memory>
#include <vector>

// The ratified derivative feature has the same ABI as the NV structure in
// older headers. Device creation still enables the KHR extension explicitly.
#ifndef VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
#define VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME "VK_KHR_compute_shader_derivatives"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR \
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_NV
using VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR = VkPhysicalDeviceComputeShaderDerivativesFeaturesNV;
#endif

// Vendored vulkan_core.h may predate VK_EXT_depth_clip_control; define the ABI
// locally when the header lacks it so capability-driven hosts can enable it.
#ifndef VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME
#define VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME "VK_EXT_depth_clip_control"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT static_cast<VkStructureType>(1000355000)
#define VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT static_cast<VkStructureType>(1000355001)
typedef struct VkPhysicalDeviceDepthClipControlFeaturesEXT
{
	VkStructureType sType;
	void*           pNext;
	VkBool32        depthClipControl;
} VkPhysicalDeviceDepthClipControlFeaturesEXT;
typedef struct VkPipelineViewportDepthClipControlCreateInfoEXT
{
	VkStructureType sType;
	const void*     pNext;
	VkBool32        negativeOneToOne;
} VkPipelineViewportDepthClipControlCreateInfoEXT;
#endif

#ifndef VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME
#define VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME "VK_EXT_depth_range_unrestricted"
#endif

#ifndef VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME
#define VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME "VK_EXT_load_store_op_none"
#endif

#ifndef VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME
#define VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME "VK_KHR_load_store_op_none"
#endif

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

[[nodiscard]] constexpr VkAttachmentStoreOp VulkanAttachmentStoreOpNone()
{
	// The vendored header exposes the original alias; KHR and EXT use the same
	// registry value when their corresponding device extension is enabled.
	return VK_ATTACHMENT_STORE_OP_NONE_QCOM;
}

struct PresentationEncodeStage;
struct PresentationDownscaleStage;
struct PresentationViewStage;
struct PresentationFsrStage;
struct PresentationFsr3Stage;
struct TransientSnapshotPool;
class DeferredReplayWorker;
struct VulkanBuffer;

struct VulkanSwapchain
{
	VkSwapchainKHR swapchain                  = nullptr;
	VkFormat       swapchain_format           = VK_FORMAT_UNDEFINED;
	VkExtent2D     swapchain_extent           = {};
	VkImage*       swapchain_images           = nullptr;
	VkImageView*   swapchain_image_views      = nullptr;
	uint32_t       swapchain_images_count     = 0;
	VkSemaphore*   render_finished_semaphores = nullptr;
	VkFence        present_complete_fence     = nullptr;
	uint32_t       current_index              = 0;
	// sRGB encoding stage for linear-light present sources; owned by PresentationScaler.
	PresentationEncodeStage* encode_stage = nullptr;
	// 2:1 prefilter stage for present downscales; owned by PresentationScaler.
	PresentationDownscaleStage* downscale_stage = nullptr;
	// The letterboxed view of the Fit and Integer scalings; owned by PresentationScaler.
	PresentationViewStage* view_stage = nullptr;
	// FSR 1.0 passes of the Fsr presentation filter; owned by PresentationScaler.
	PresentationFsrStage* fsr_stage = nullptr;
	// FSR 3.1 upscaler of the Fsr3 presentation filter; owned by PresentationScaler.
	PresentationFsr3Stage* fsr3_stage = nullptr;
};

struct VulkanCommandPool
{
	// Extra primaries of each slot for the geometry segments of its recording, two per segment; allocated with
	// the pool, since other threads may record into its buffers at any later time.
	static constexpr uint32_t CHUNKS_PER_SLOT = 8;

	Core::Mutex      mutex;
	VkCommandPool    pool          = nullptr;
	VkCommandBuffer* buffers       = nullptr;
	// CHUNKS_PER_SLOT per slot, in slot order.
	VkCommandBuffer* chunks        = nullptr;
	VkFence*         fences        = nullptr;
	VkSemaphore*     semaphores    = nullptr;
	bool*            busy          = nullptr;
	uint32_t         buffers_count = 0;
	// Guest snapshots shared by the command buffers of this pool; owned by the command buffer code.
	TransientSnapshotPool* snapshots = nullptr;
	// Fragment-transport storage shared by the command buffers of this pool; owned by the command buffer code.
	VulkanBuffer* transport_storage = nullptr;
	// Records draw-tail commands of this pool's command buffers off the command processor; created on
	// first use and owned by the command buffer code.
	DeferredReplayWorker* replay = nullptr;
	// Geometry-pass output shared by the command buffers of this pool, and the smaller ones it replaced, which
	// recordings in flight may still read; owned by the command buffer code.
	VulkanBuffer*              geometry_output = nullptr;
	std::vector<VulkanBuffer*> retired_geometry_outputs;
};

struct VulkanQueueInfo
{
	Core::Mutex* mutex    = nullptr;
	uint32_t     family   = static_cast<uint32_t>(-1);
	uint32_t     index    = static_cast<uint32_t>(-1);
	VkQueue      vk_queue = nullptr;
	// Meaningful bits of the family's timestamps; zero when the family cannot write them.
	uint32_t timestamp_valid_bits = 0;
	// Signaled by every command-processor submission with a value that rises in
	// submission order (guarded by mutex), so rings wait for completion.
	VkSemaphore timeline       = nullptr;
	uint64_t    timeline_value = 0;
};

struct GpuDetileContext;

struct GraphicContext
{
	static constexpr int QUEUES_NUM          = 11;
	static constexpr int QUEUE_GFX           = 8;
	static constexpr int QUEUE_GFX_NUM       = 1;
	static constexpr int QUEUE_UTIL          = 9;
	static constexpr int QUEUE_UTIL_NUM      = 1;
	static constexpr int QUEUE_PRESENT       = 10;
	static constexpr int QUEUE_PRESENT_NUM   = 1;
	static constexpr int QUEUE_COMPUTE_START = 0;
	static constexpr int QUEUE_COMPUTE_NUM   = 8;

	uint32_t                 screen_width    = 0;
	uint32_t                 screen_height   = 0;
	VkInstance               instance        = nullptr;
	VkDebugUtilsMessengerEXT debug_messenger = nullptr;
	VkPhysicalDevice         physical_device = nullptr;
	VkDevice                 device          = nullptr;
	VkPipelineCache          pipeline_cache  = nullptr;
	VulkanQueueInfo          queues[QUEUES_NUM];
	Core::Mutex              queue_mutexes[QUEUES_NUM];
	uint32_t                 queue_mutex_count = 0;
	// Distinct families of the queues above. Queues never transfer ownership,
	// so with more than one family every image and buffer is shared CONCURRENT.
	uint32_t resource_families[QUEUES_NUM] = {};
	uint32_t resource_family_count         = 0;
	// Diagnostic compute detile owns Vulkan objects through this exact context;
	// it is never cached only by a raw VkDevice handle.
	Core::Mutex       gpu_detile_mutex;
	GpuDetileContext* gpu_detile_context = nullptr;

	// VK_EXT_color_write_enable is unavailable on some drivers (notably MoltenVK
	// on Apple Silicon). When false, color write masking falls back to being
	// baked into the pipeline instead of set as dynamic state.
	bool color_write_enable_supported = true;
	VulkanBlendCapabilities blend_capabilities;
	// Published only after successful logical-device creation.
	VulkanSamplerFeatures enabled_sampler_features;

	// VK_EXT_depth_clip_enable is likewise absent on MoltenVK.
	bool depth_clip_enable_supported = true;
	// Core depthClamp is optional. It is the fallback for a guest request to
	// disable paired Z clipping only when the extension above is unavailable.
	bool depth_clamp_supported = false;

	// VK_EXT_depth_clip_control selects Vulkan clip Z in [-W,+W] (OpenGL) vs [0,+W]
	// (DX). When false, OpenGL guest clip space cannot be expressed natively.
	bool depth_clip_control_supported = false;

	// VK_EXT_depth_range_unrestricted allows viewport min/maxDepth outside [0,1].
	bool depth_range_unrestricted_supported = false;

	// A read-only attachment sampled by the same draw must use STORE_OP_NONE;
	// STORE and DONT_CARE may still perform attachment writes.
	bool load_store_op_none_supported = false;

	// Core depthBiasClamp is optional and must be enabled explicitly at device creation.
	bool depth_bias_clamp_supported = false;

	// Per-sample fragment execution is optional and must be enabled explicitly
	// before a graphics pipeline can request sample shading.
	bool sample_rate_shading_supported = false;
	bool geometry_shader_supported = false;
	// A nonzero firstInstance in indirect draw arguments requires drawIndirectFirstInstance.
	bool draw_indirect_first_instance_supported = false;
	bool compute_derivative_group_linear_supported = false;
	bool compute_derivative_group_linear_enabled = false;
	// VK_KHR_shader_maximal_reconvergence lets a fragment shader keep every
	// active lane in subgroup scope; the wave-tier admission needs it so the
	// guest wave64 neutral region sees all lanes a partial wave carries.
	bool shader_maximal_reconvergence_supported = false;
	bool shader_maximal_reconvergence_enabled   = false;
	// VK_EXT_image_view_min_lod clamps sampled LOD per view; it carries the
	// guest T# MIN_LOD, which streaming titles raise above non-resident mips.
	bool image_view_min_lod_supported = false;
	// VK_EXT_shader_image_atomic_int64 enables 64-bit integer atomics on R64_UINT storage images.
	bool shader_image_int64_atomics_supported = false;
	// VK_EXT_device_fault describes a device loss (faulting addresses, vendor fault codes).
	bool device_fault_supported = false;
	// Intel parts lose the device (engine reset, fixed-function units busy, shader units idle) in depth passes that
	// mix consecutive pixel-killing draws with depth writes, unless a pipelined timestamp separates those draws.
	bool separate_depth_kill_draws = false;
	// Intel's Mesa driver emits its pixel-shader stall sync only when "depth or stencil writes enabled" changes, so a
	// stencil-only draw followed by a depth-writing one gets no stall, which can lose the device.
	bool stencil_only_write_resync = false;
	// VK_KHR/EXT_calibrated_timestamps in the host performance counter's domain: end-of-pipe clock marks then carry
	// the device time of their position in the stream. Null when the device cannot relate the two clocks.
	PFN_vkGetCalibratedTimestampsKHR get_calibrated_timestamps = nullptr;
	VkTimeDomainKHR                  host_time_domain          = VK_TIME_DOMAIN_DEVICE_KHR;
	float                            timestamp_period_ns       = 0.0f;

	// Vulkan subgroup limits used to validate shaders that require an exact guest
	// wave width. A zero maximum means the physical-device query was unavailable.
	uint32_t subgroup_size                  = 0;
	uint32_t subgroup_min_size              = 0;
	uint32_t subgroup_max_size              = 0;
	VkShaderStageFlags subgroup_stages      = 0;
	VkSubgroupFeatureFlags subgroup_operations = 0;
	// Extension advertisement is diagnostic only; wave execution consumes the
	// separate support and enabled fields in compute_wave_vulkan_state.
	bool subgroup_size_control_supported = false;
	// Guest memory is reachable through device-addressable buffers (buffer
	// device address, 64-bit shader integers and a host pointer or dma-buf
	// import for direct memory).
	bool guest_device_address_supported = false;
	VkDeviceSize min_storage_buffer_offset_alignment = 0;
	// Device-addressable buffers can import host pointers.
	bool guest_host_pointer_import_supported = false;
	// Device-addressable buffers can import dma-buf descriptors.
	bool guest_dma_buf_import_supported = false;
	// Every import type the device uses also imports as a vertex buffer, so a
	// draw can fetch its streams from the imported guest pages.
	bool guest_draw_input_import_supported = false;
	ShaderComputeWaveVulkanState compute_wave_vulkan_state {};

	// VK_EXT_sample_locations is optional at device discovery time. A draw that
	// programs custom guest locations is rejected when the selected host cannot
	// represent the exact state.
	VulkanSampleLocationCapabilities sample_location_capabilities;

	// Vulkan 1.2 descriptor indexing for GPU-indexed descriptor heaps.
	bool     bindless_descriptors_supported = false;
	uint32_t bindless_max_sampled_images    = 0;
	uint32_t bindless_max_storage_images    = 0;
	uint32_t bindless_max_samplers          = 0;
};

// vkDeviceWaitIdle needs every queue externally synchronized, but submitters
// only hold their own queue's mutex: wait for each queue under that mutex.
inline void VulkanWaitQueuesIdle(GraphicContext* ctx)
{
	for (const auto& queue: ctx->queues)
	{
		if (queue.vk_queue == nullptr || queue.mutex == nullptr)
		{
			continue;
		}
		Core::LockGuard lock(*queue.mutex);
		vkQueueWaitIdle(queue.vk_queue);
	}
}

inline void VulkanApplyResourceSharing(const GraphicContext& ctx, VkSharingMode* mode, uint32_t* family_count, const uint32_t** families)
{
	if (ctx.resource_family_count < 2)
	{
		*mode = VK_SHARING_MODE_EXCLUSIVE;
		return;
	}
	*mode         = VK_SHARING_MODE_CONCURRENT;
	*family_count = ctx.resource_family_count;
	*families     = ctx.resource_families;
}

struct VulkanMemory
{
	VkMemoryRequirements  requirements = {};
	VkMemoryPropertyFlags property     = 0;
	VkDeviceMemory        memory       = nullptr;
	VkDeviceSize          offset       = 0;
	uint32_t              type         = 0;
	uint64_t              unique_id    = 0;
	void*                 pool_block   = nullptr; // set when `memory` is a shared block sub-allocated at `offset`
};

enum class VulkanImageType
{
	Unknown,
	VideoOut,
	DepthStencil,
	Texture,
	StorageTexture,
	RenderTexture
};

struct VulkanImageViewDescriptor
{
	VkImage            image            = nullptr;
	VkImageViewType    view_type        = VK_IMAGE_VIEW_TYPE_2D;
	VkFormat           format           = VK_FORMAT_UNDEFINED;
	VkComponentMapping components       = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
	                                       VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
	VkImageAspectFlags aspect_mask      = VK_IMAGE_ASPECT_COLOR_BIT;
	uint32_t           base_mip_level   = 0;
	uint32_t           level_count      = 1;
	uint32_t           base_array_layer = 0;
	uint32_t           layer_count      = 1;
	// Zero inherits the image usage; a view in another format of a mutable
	// image restricts itself to the usage its format supports.
	VkImageUsageFlags usage = 0;
	// Minimum sampled LOD in image levels, unsigned 4.8 fixed point (the T#
	// MIN_LOD encoding); zero leaves the view unclamped.
	uint32_t min_lod = 0;
};

struct VulkanImage
{
	// Last batch of asynchronous fills that writes this image (0: none).
	uint64_t fill_batch = 0;
	static constexpr int VIEW_STORAGE_MIP_BASE  = 11;
	static constexpr int VIEW_STORAGE_MIP_COUNT = 16;
	static constexpr int VIEW_MAX               = VIEW_STORAGE_MIP_BASE + VIEW_STORAGE_MIP_COUNT;
	// Descriptor-cache keys store view indices in one byte. Never evict a view
	// while a cached/in-flight descriptor can refer to it; retire with its image.
	static constexpr int VIEW_CACHE_LIMIT       = 256;
	static constexpr int VIEW_DEFAULT       = 0;
	static constexpr int VIEW_BGRA          = 1;
	static constexpr int VIEW_DEPTH_TEXTURE = 2;
	static constexpr int VIEW_ABGR          = 3;
	static constexpr int VIEW_ARRAY          = 4;
	static constexpr int VIEW_3D             = 5;
	static constexpr int VIEW_STENCIL_TEXTURE = 6;
	static constexpr int VIEW_DEPTH_TEXTURE_ARRAY = 7;
	static constexpr int VIEW_STORAGE_ARRAY       = 8;
	static constexpr int VIEW_COLOR_UNORM         = 9;
	static constexpr int VIEW_COLOR_SRGB          = 10;
	// Flag on a sampled depth view id: the image is the draw's depth attachment
	// with a writable stencil plane, so the descriptor declares
	// DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL. Strip it before indexing.
	static constexpr int VIEW_STENCIL_ATTACHED_DEPTH = 1 << 30;

	explicit VulkanImage(VulkanImageType type): type(type) {}

	void SetNativeExtent(uint32_t width, uint32_t height)
	{
		guest_extent = {width, height};
		extent       = guest_extent;
	}

	void SetHostExtent(uint32_t width, uint32_t height) { extent = {width, height}; }

	[[nodiscard]] VkExtent2D GetGuestExtent() const { return guest_extent; }

	[[nodiscard]] VkExtent2D GetHostExtent() const { return extent; }

	[[nodiscard]] bool MatchesGuestExtent(uint32_t width, uint32_t height) const
	{
		return guest_extent.width == width && guest_extent.height == height;
	}

	[[nodiscard]] bool IsResolutionScaled() const
	{
		return guest_extent.width != extent.width || guest_extent.height != extent.height;
	}

	VulkanImageType        type                 = VulkanImageType::Unknown;
	VkFormat               format               = VK_FORMAT_UNDEFINED;
	// Guest descriptor/layout calculations always use guest_extent. extent is
	// the independently selectable Vulkan storage extent.
	VkExtent2D             guest_extent         = {};
	VkExtent2D             extent               = {};
	// Exact allocation extent from VkImageCreateInfo. This can exceed the
	// logical extent when storage mips are packed into one host image.
	VkExtent3D             physical_extent      = {};
	VkImage                image                = nullptr;
	std::vector<VkImageView> image_view = std::vector<VkImageView>(VIEW_MAX, nullptr);
	std::vector<VulkanImageViewDescriptor> cached_view_descriptors;
	VkImageType           image_type           = VK_IMAGE_TYPE_2D;
	VkImageUsageFlags      usage                = 0;
	VkImageLayout          layout               = VK_IMAGE_LAYOUT_UNDEFINED;
	VkSampleCountFlagBits  samples               = VK_SAMPLE_COUNT_1_BIT;
	uint32_t               mip_levels            = 1;
	uint32_t               array_layers          = 1;
	Graphics::VulkanMemory memory;
	// Guest allocation size used by PreferGpuMemoryAliasIndex when sampling.
	uint64_t               guest_size           = 0;
	// Created mutable with every same-size table format as a view format.
	bool                   mutable_format       = false;
	// Created with R64_UINT in its view formats and extended usage, so a
	// 64-bit image atomic may bind it through an R64_UINT storage view.
	bool                   r64_atomic_view      = false;
	// Stamps from VulkanImageNextStamp: when a storage bind last let a
	// dispatch write this image, and when this image's content was last
	// established (guest upload, copy from its parents or a block refresh).
	uint64_t               storage_write_stamp  = 0;
	uint64_t               content_stamp        = 0;
};

// One process-wide order for the stamps above.
[[nodiscard]] inline uint64_t VulkanImageNextStamp()
{
	static std::atomic<uint64_t> stamp {0};
	return ++stamp;
}

struct VideoOutVulkanImage: public VulkanImage
{
	VideoOutVulkanImage(): VulkanImage(VulkanImageType::VideoOut) {}

	// Registration owns the guest resource identity immediately, while Vulkan
	// storage may be materialized by the first renderer/present consumer.
	Core::Mutex materialize_mutex;
	bool        host_extent_selected = false;
	uint64_t    guest_vaddr = 0;
	uint64_t    guest_pitch = 0;
	bool        tiled       = false;
	bool        neo         = false;
};

struct StorageTextureVulkanImage;

// One layer of a DepthSliceArray.
struct DepthSliceArrayLayer
{
	// content_stamp of the slice image last copied into the layer, a digest of the images whose 64 KiB blocks
	// were last assembled into it (over guest bytes read at guest_generation when some blocks lie in no image), or
	// the marker of a read from guest memory.
	uint64_t stamp = 0;
	// Guest range registered with the dirty-page tracker by the first read from guest memory (size 0 before it), and
	// the page generation of the last read.
	uint64_t guest_addr       = 0;
	uint64_t guest_size       = 0;
	uint64_t guest_generation = 0;
};

struct DepthStencilVulkanImage;

// What the last read of a slice array looked at, when every layer it read came from depth images. A later read of
// the same view in the same submission and frame, while no object entered, left or re-backed GPU memory and these
// images and layer states are unchanged, finds the same images, records the same uses and has nothing to copy.
struct DepthSliceArrayRead
{
	struct Source
	{
		const DepthStencilVulkanImage* image         = nullptr;
		uint64_t                       content_stamp = 0;
		uint32_t                       depth_slice   = 0;
	};
	bool                  valid             = false;
	uint64_t              addr              = 0;
	uint64_t              slice_size        = 0;
	uint32_t              fmt               = 0;
	uint32_t              pitch             = 0;
	bool                  plain_guest_depth = false;
	SubmissionId          submission;
	uint64_t              graph_generation = 0;
	uint64_t              frame            = 0;
	std::vector<Source>   sources;
	std::vector<uint64_t> layer_stamps;
};

// An array image that a sampled view of the memory starting at a depth image's depth plane reads, and the state
// of each layer.
struct DepthSliceArray
{
	DepthStencilVulkanImage*          image = nullptr;
	VulkanMemory                      memory;
	std::vector<DepthSliceArrayLayer> layers;
	// A layered pass renders into the array and has not yet copied its layers back to the slice images.
	bool                store_pending = false;
	DepthSliceArrayRead last_read;
};

struct DepthStencilVulkanImage: public VulkanImage
{
	DepthStencilVulkanImage(): VulkanImage(VulkanImageType::DepthStencil) {}
	bool                       compressed                   = false;
	bool                       sample_locations_compatible = false;
	VulkanSampleLocationState last_sample_locations;
	// Guest base of the depth plane this image holds, 0 without one.
	uint64_t depth_vaddr = 0;
	// Guest base of the 8-bit stencil plane this image holds, 0 without one.
	uint64_t stencil_vaddr = 0;
	// Colour copy of the depth plane that storage views address (depth formats are not storage images), created on
	// first use and destroyed with this image.
	StorageTextureVulkanImage* storage_plane = nullptr;
	VulkanMemory               storage_plane_memory;
	// R8 copy of the stencil plane, for the same reason and with the same lifetime.
	StorageTextureVulkanImage* stencil_storage_plane = nullptr;
	VulkanMemory               stencil_storage_plane_memory;
	// DB slice index of the last bind as a render target: the guest bytes of its depth plane XOR it into every
	// 64 KiB block (Tile.h).
	uint32_t depth_slice = 0;
	// Arrays that sampled views of this slice and the memory after it read (each rendered guest slice is its own
	// depth image), one per view extent and layer count. Created on first use and destroyed with this image.
	std::vector<std::unique_ptr<DepthSliceArray>> slice_arrays;
};

struct TextureVulkanImage: public VulkanImage
{
	TextureVulkanImage(): VulkanImage(VulkanImageType::Texture) {}

	// Descriptors of the sampled views created with the image, indexed by view
	// id; a MIN_LOD-clamped variant copies one and caches it.
	VulkanImageViewDescriptor standard_view_descriptors[VIEW_DEPTH_TEXTURE_ARRAY + 1] {};
};

struct StorageTextureVulkanImage: public VulkanImage
{
	StorageTextureVulkanImage(): VulkanImage(VulkanImageType::StorageTexture) {}
	uint64_t guest_vaddr = 0;
	// A single-level 2D Standard64KB image seeded from guest memory keeps the detiled guest bytes of its last seed or
	// merge (rows of guest_seed_pitch texels), the range it registered with the dirty-page tracker and the generation
	// of that read. Storage images are not written back, so a later CPU write reaches the image only by merging the
	// texels it changed (StorageTextureMergeCpuWrites).
	std::vector<uint8_t> guest_seed;
	uint64_t             guest_seed_addr       = 0;
	uint64_t             guest_seed_size       = 0;
	uint64_t             guest_seed_generation = 0;
	uint32_t             guest_seed_width      = 0;
	uint32_t             guest_seed_height     = 0;
	uint32_t             guest_seed_pitch      = 0;
	uint32_t             guest_seed_bpe        = 0;
	// Normalized identity mapping of every storage view of this image.
	VkComponentMapping storage_components = {};
};

struct RenderTextureVulkanImage: public VulkanImage
{
	RenderTextureVulkanImage(): VulkanImage(VulkanImageType::RenderTexture) {}
	bool fully_defined_from_clear = false;
};

struct VulkanBufferDescriptorKey
{
	uint64_t unique_id = 0;
	uint64_t range     = 0;

	[[nodiscard]] bool operator==(const VulkanBufferDescriptorKey& other) const
	{
		return unique_id == other.unique_id && range == other.range;
	}
	[[nodiscard]] bool operator!=(const VulkanBufferDescriptorKey& other) const { return !(*this == other); }
};

[[nodiscard]] inline bool VulkanDescriptorReferencesBuffer(const VulkanBufferDescriptorKey* storage_buffers,
                                                            int storage_buffers_num, bool vsharp_uniform_buffer,
                                                            const VulkanBufferDescriptorKey& vsharp_uniform_buffer_key,
                                                            uint64_t unique_id)
{
	for (int i = 0; i < storage_buffers_num; i++)
	{
		if (storage_buffers[i].unique_id == unique_id)
		{
			return true;
		}
	}
	return vsharp_uniform_buffer && vsharp_uniform_buffer_key.unique_id == unique_id;
}

struct VulkanBuffer
{
	VkBuffer           buffer = nullptr;
	VulkanMemory       memory;
	VkBufferUsageFlags usage = 0;
	uint64_t           descriptor_range = 0;
	// The page flags translated shaders set when they write this buffer; only
	// storage objects, which are written back page by page, have one.
	VulkanBuffer* write_mask = nullptr;
	// Bound to imported guest pages (GuestDeviceAddressBindInPlace): `memory` holds no allocation.
	bool guest_in_place = false;
	// Where the guest object starts inside `buffer`: memory binds are coarser than guest addresses.
	uint64_t guest_offset = 0;
	// Byte remainder of `guest_offset` below minStorageBufferOffsetAlignment; the
	// descriptor binds at `guest_offset - descriptor_sub_offset` and translated
	// storage loads/stores add this sub-offset from V# word 1 low bits.
	uint32_t descriptor_sub_offset = 0;
	// The transient snapshot pool recaptured this buffer for another guest range: no
	// lookup finds a descriptor set built with it again, so such sets skip the cache.
	bool uncached_descriptor_sets = false;

	[[nodiscard]] VulkanBufferDescriptorKey DescriptorKey() const { return {memory.unique_id, descriptor_range}; }
};

struct GuestInPlaceWindow
{
	uint64_t base = 0;
	uint64_t size = 0;
};

struct StorageVulkanBuffer: public VulkanBuffer
{
	GuestInPlaceWindow    in_place_window;
	uint64_t              guest_addr      = 0;
	uint64_t              guest_size      = 0;
	uint64_t              depth_meta_addr = 0;
	uint64_t              depth_meta_size = 0;
	GpuWritebackPageCache writeback_cache;
	LabelStoragePublication label_publication;
};

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICCONTEXT_H_ */
