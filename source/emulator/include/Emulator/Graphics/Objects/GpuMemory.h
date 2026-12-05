#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_OBJECTS_GPUMEMORY_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_OBJECTS_GPUMEMORY_H_

#include "Kyty/Core/Common.h"
#include "Kyty/Core/Vector.h"
#include "Kyty/Core/VirtualMemory.h"

#include <functional>
#include <utility>
#include <vector>

#include "Emulator/Common.h"
#include "Emulator/Graphics/GpuDeferredDeletionQueue.h"
#include "Emulator/Graphics/GpuSubmissionTracker.h"
#include "Emulator/Graphics/Objects/GpuMemoryOverlap.h"
#include "Emulator/Graphics/Objects/GpuWritebackPageCache.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// Submission-scoped alias lookup is a real resource use. Keep the logical
// liveness clock independent from submission dependency tracking so eviction
// cannot classify a currently sampled GPU-only image as stale.
[[nodiscard]] inline uint64_t GpuMemoryAliasLookupUseFrame(uint64_t current_frame, uint64_t /*previous_use_frame*/)
{
	return current_frame;
}

// Frame retirement runs periodically. Its bounded work budget must still
// exceed the recent creation rate, otherwise transient standalone images grow
// without bound even when every candidate is safe to retire.
[[nodiscard]] inline uint32_t GpuMemoryRetirementBatchLimit(uint32_t transient_creates_since_last_pass)
{
	constexpr uint32_t kMinimumBatch = 256;
	constexpr uint32_t kMaximumBatch = 2048;
	const uint32_t     doubled =
	    transient_creates_since_last_pass > kMaximumBatch / 2u ? kMaximumBatch : transient_creates_since_last_pass * 2u;
	return doubled > kMinimumBatch ? doubled : kMinimumBatch;
}

class CommandBuffer;
class CommandProcessor;
struct GraphicContext;
struct VulkanMemory;
struct VulkanBuffer;
struct VulkanImage;

enum class GpuMemoryMode
{
	NoAccess,
	Read,
	Write,
	ReadWrite
};

enum class GpuMemoryObjectType : uint64_t
{
	Invalid,
	VideoOutBuffer,
	DepthStencilBuffer,
	Label,
	IndexBuffer,
	VertexBuffer,
	StorageBuffer,
	Texture,
	RenderTexture,
	StorageTexture,

	Max
};

// A buffer owns device content only while it is writable and in use, that is
// until its GPU writes are written back. Read-only views and written-back
// storage hold guest bytes or a copy of a linked peer.
[[nodiscard]] inline bool GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType type, bool owns_device_content,
                                                               bool depth_meta_bound)
{
	const bool buffer_type = type == GpuMemoryObjectType::StorageBuffer || type == GpuMemoryObjectType::VertexBuffer ||
	                         type == GpuMemoryObjectType::IndexBuffer;
	return buffer_type && !owns_device_content && !depth_meta_bound;
}

// Frame retirement ages objects in presented frames, so a phase that records
// many submissions between two presents (a loading screen) ages nothing while
// it creates buffers. Once this many bytes of buffers were created since the
// last retirement pass, creation retires buffers that own no device content and
// whose recorded submissions have all completed.
constexpr uint64_t kGpuMemoryBufferPressureRetireBytes = 256u * 1024u * 1024u;

[[nodiscard]] inline bool GpuMemoryBufferPressureRetirementDue(uint64_t buffer_bytes_since_last_pass)
{
	return buffer_bytes_since_last_pass >= kGpuMemoryBufferPressureRetireBytes;
}

enum class GpuMemoryScenario
{
	Common,
	GenerateMips,
	TextureTriplet
};

enum class GpuMemoryRangeValidationStatus : uint8_t
{
	Valid,
	InvalidArgument,
	Unallocated,
};

struct GpuMemoryOverlapEntry
{
	GpuMemoryObjectType  type          = GpuMemoryObjectType::Invalid;
	GpuMemoryOverlapType relation      = GpuMemoryOverlapType::None;
	uint32_t             count         = 0;
	bool                 exact         = false;
	bool                 all_read_only = false;
};

struct GpuMemoryOverlapSnapshot
{
	static constexpr uint32_t ENTRIES_MAX = 16;

	GpuMemoryOverlapEntry entries[ENTRIES_MAX] {};
	uint32_t              entry_count = 0;
	uint32_t              total_count = 0;
	uint32_t              exact_count = 0;
	bool                  truncated   = false;
};

enum class GpuMemoryContentOrigin : uint8_t
{
	Unknown,
	CpuUpload,
	GpuWriteBack,
	AliasInvalidation,
	GpuAliasMaterialization,
};

[[nodiscard]] inline GpuMemoryContentOrigin GpuMemoryCreationContentOrigin(GpuMemoryObjectType type, bool create_from_objects,
                                                                          bool fell_back_to_cpu)
{
	if (create_from_objects && !fell_back_to_cpu)
	{
		return GpuMemoryContentOrigin::GpuAliasMaterialization;
	}
	const bool guest_uploaded = type == GpuMemoryObjectType::IndexBuffer || type == GpuMemoryObjectType::VertexBuffer ||
	                            type == GpuMemoryObjectType::StorageBuffer || type == GpuMemoryObjectType::Texture;
	return guest_uploaded ? GpuMemoryContentOrigin::CpuUpload : GpuMemoryContentOrigin::Unknown;
}

// Opt-in draw diagnostics use this bounded, point-in-time view. The sequence
// orders tracked content transitions within one process; it is not a guest
// fence or a substitute for submission dependencies.
struct GpuMemoryRangeProvenanceEntry
{
	GpuMemoryObjectType    type                  = GpuMemoryObjectType::Invalid;
	GpuMemoryOverlapType   relation              = GpuMemoryOverlapType::None;
	int32_t                heap_id               = -1;
	int32_t                object_id             = -1;
	uint64_t               logical_generation    = 0;
	uint64_t               backing_generation    = 0;
	uint64_t               content_sequence      = 0;
	GpuMemoryContentOrigin content_origin        = GpuMemoryContentOrigin::Unknown;
	uint64_t               submit_id             = 0;
	uint64_t               cpu_update_time        = 0;
	uint64_t               gpu_update_time        = 0;
	bool                   read_only              = false;
	bool                   in_use                 = false;
	bool                   write_back_capable     = false;
	bool                   dependencies_complete = false;
	bool                   check_hash             = false;
	bool                   dirty_registered       = false;
	bool                   depth_meta_bound       = false;
	// A depth-reference texture detiled from a storage buffer on every bind:
	// it holds no guest bytes and no content newer than that buffer.
	bool storage_depth_view = false;
};

struct GpuMemoryRangeProvenance
{
	static constexpr uint32_t ENTRIES_MAX = 16;

	GpuMemoryRangeProvenanceEntry entries[ENTRIES_MAX] {};
	uint32_t                      entry_count = 0;
	// Exact only when truncated is false. Otherwise this is the number of
	// matching live objects observed before the bounded scan stopped.
	uint32_t                      total_count = 0;
	bool                          truncated   = false;
};

// One block of a multi-block object (a depth image's depth, stencil or HTILE plane) is exactly the range.
[[nodiscard]] inline bool GpuMemoryBlockSetHasRange(const uint64_t* block_vaddr, const uint64_t* block_size, int block_num,
                                                    uint64_t vaddr, uint64_t size)
{
	for (int i = 0; i < block_num; ++i)
	{
		if (block_vaddr[i] == vaddr && block_size[i] == size)
		{
			return true;
		}
	}
	return false;
}

// Non-exact FindObjects relations for sample→RT aliasing.
// GpuMemoryClassifyRange(existing, query):
//   IsContainedWithin = existing RT sits inside the sample query
//   Contains          = sample sits inside an existing live RT
// PreferGpuMemoryAliasIndex selects among multiple matches; do not EXIT on
// Size()>1 (that historically soft-locked / aborted boot). Accept Contains
// for both same-base size-mismatch and offset-into-parent samples so the
// sampler binds the live RT instead of tile-27-uploading empty GPU-owned
// guest memory (opaque-black props). Cropped VkImageView for offset UVs is
// a separate follow-up; binding the parent image is still correct content.
// Crosses rejected (partial overlap / wrong-sized bind).
inline bool GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType relation, bool exact, bool same_base = false)
{
	(void)same_base;
	if (relation == GpuMemoryOverlapType::Equals)
	{
		return true;
	}
	if (exact)
	{
		return false;
	}
	if (relation == GpuMemoryOverlapType::IsContainedWithin)
	{
		return true;
	}
	return relation == GpuMemoryOverlapType::Contains;
}

// When non-exact FindRenderTexture returns multiple overlapping GPU images for
// one sample bind, prefer the tightest cover: smallest object_size that still
// covers sample_size. If every object is smaller than the sample
// (IsContainedWithin-only set), prefer the largest object under the sample.
// Call sites should pass guest allocation bytes (VulkanImage::guest_size vs
// sample size.size) when every match recorded them; otherwise a same-unit
// proxy such as pixel area. sample_size == 0 means "prefer the smallest
// object" and must not be used at the sample-bind call site.
// Inventing a new GPU image or falling through to guest-memory upload here
// previously painted opaque-black props; aborting on Size()>1 killed boot.
[[nodiscard]] inline size_t PreferGpuMemoryAliasIndex(const uint64_t* object_sizes, size_t count, uint64_t sample_size)
{
	if (object_sizes == nullptr || count == 0)
	{
		return 0;
	}
	if (sample_size == 0)
	{
		size_t best = 0;
		for (size_t i = 1; i < count; i++)
		{
			if (object_sizes[i] < object_sizes[best])
			{
				best = i;
			}
		}
		return best;
	}
	size_t best_cover = 0;
	bool   have_cover = false;
	for (size_t i = 0; i < count; i++)
	{
		if (object_sizes[i] < sample_size)
		{
			continue;
		}
		if (!have_cover || object_sizes[i] < object_sizes[best_cover])
		{
			best_cover = i;
			have_cover = true;
		}
	}
	if (have_cover)
	{
		return best_cover;
	}
	size_t best = 0;
	for (size_t i = 1; i < count; i++)
	{
		if (object_sizes[i] > object_sizes[best])
		{
			best = i;
		}
	}
	return best;
}

// A texture-backed storage view is a distinct GPU object that may share the
// same allocation. Keep this policy explicit: only the relations observed in
// the Gen5 resource stream are accepted, while other containment directions
// remain strict errors until their producer contract is captured.
//
// Observed relations (strict captures):
//   - Texture Contains StorageBuffer (full sub-allocation view)
//   - Texture Crosses StorageBuffer (partial range view; same link policy)
//   - Texture Equals StorageTexture (same guest range as sampled + storage view)
// Inverse StorageBuffer Equals Texture/RenderTexture/StorageTexture also allowed.
// Inverse StorageTexture Equals Texture is allowed (CreateFromObjects path for Texture).
inline bool GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                               GpuMemoryObjectType incoming_type)
{
	if (existing_type == GpuMemoryObjectType::StorageBuffer && relation == GpuMemoryOverlapType::Equals &&
	    (incoming_type == GpuMemoryObjectType::RenderTexture || incoming_type == GpuMemoryObjectType::StorageTexture ||
	     incoming_type == GpuMemoryObjectType::Texture))
	{
		return true;
	}

	// Same guest range re-bound as sampled Texture and RW StorageTexture (or reverse).
	// Link both views; StorageTexture CreateFromObjects is null so ST is created
	// standalone while remaining linked for lifetime/writeback.
	if (relation == GpuMemoryOverlapType::Equals &&
	    ((existing_type == GpuMemoryObjectType::Texture && incoming_type == GpuMemoryObjectType::StorageTexture) ||
	     (existing_type == GpuMemoryObjectType::StorageTexture && incoming_type == GpuMemoryObjectType::Texture)))
	{
		return true;
	}

	if (existing_type != GpuMemoryObjectType::Texture || incoming_type != GpuMemoryObjectType::StorageBuffer)
	{
		return false;
	}

	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses;
}

// A storage image whose first dispatch covers every texel can start with
// undefined contents while older surface views remain alive. Smaller sampled
// and storage views are linked for lifetime and independent reads, never used
// to seed the fully overwritten destination.
inline bool GpuMemoryAllowsOverwrittenStorageTextureParent(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                           GpuMemoryObjectType incoming_type, bool skip_seed)
{
	if (!skip_seed || incoming_type != GpuMemoryObjectType::StorageTexture)
	{
		return false;
	}
	if (existing_type == GpuMemoryObjectType::StorageTexture)
	{
		return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
		       relation == GpuMemoryOverlapType::IsContainedWithin;
	}
	if (existing_type == GpuMemoryObjectType::Texture)
	{
		return relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin;
	}
	if (existing_type != GpuMemoryObjectType::RenderTexture && existing_type != GpuMemoryObjectType::StorageBuffer)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
	       relation == GpuMemoryOverlapType::IsContainedWithin;
}

// A render target or storage image that only crosses a new storage view (each
// starts outside the other) cannot share its texel addressing: a view never
// extends past its resource, so neither is a view of the other and the overlap
// is recycled memory (captured: a 3840x2160 storage chain declared over
// 2432x1368 targets and a shifted copy of the same chain). Link it; the new
// view seeds from guest memory.
inline bool GpuMemoryAllowsStorageTextureCrossingRecycledImage(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                               GpuMemoryObjectType incoming_type)
{
	return incoming_type == GpuMemoryObjectType::StorageTexture && relation == GpuMemoryOverlapType::Crosses &&
	       (existing_type == GpuMemoryObjectType::RenderTexture || existing_type == GpuMemoryObjectType::StorageTexture);
}

// Incoming StorageTexture covering a smaller sampled Texture (a texture whose
// levels a compute pass writes after one level was sampled). A sampled Texture
// only caches guest bytes, so when it is the only overlapping object the guest
// memory is current: the storage image seeds from it and both views are linked.
inline bool GpuMemoryAllowsStorageTextureOverSampledTexture(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                           GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::Texture && relation == GpuMemoryOverlapType::IsContainedWithin &&
	       incoming_type == GpuMemoryObjectType::StorageTexture;
}

// Content origins whose bytes guest memory already holds: a CPU upload, or a
// view invalidated by a linked view's write-back, which reloads guest bytes at
// its next use (captured: a 676x540 texture at the base of a new 512x512
// storage view, invalidated by the write-back of a storage buffer that the
// view also holds).
inline bool GpuMemoryContentFollowsGuestBytes(GpuMemoryContentOrigin origin)
{
	return origin == GpuMemoryContentOrigin::CpuUpload || origin == GpuMemoryContentOrigin::AliasInvalidation;
}

// Incoming StorageTexture at, inside or crossing a CPU-uploaded sampled Texture
// (captured: a 0x30000 storage view at the base of a 0x120000 texture, and a
// 0x120000 six-layer view over the exact range of a texture of another shape,
// in recycled allocations that render targets and vertex buffers also
// describe; a view inside a 0x1e0000 texture that is the only parent; and a
// 0x30000 view inside a 1248x1440 texture invalidated by a write-back, beside a
// render target and a read-only storage buffer; a 0x20000 view crossing a
// 0x1e000 texture in a recycled allocation). Only a CPU upload or a
// write-back invalidation proves the texture holds no bytes newer than guest
// memory.
inline bool GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                         GpuMemoryContentOrigin existing_origin, GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::Texture &&
	       (relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals ||
	        relation == GpuMemoryOverlapType::Crosses) &&
	       GpuMemoryContentFollowsGuestBytes(existing_origin) && incoming_type == GpuMemoryObjectType::StorageTexture;
}

// Sampled Texture whose pixels came from a render target (materialized from it,
// or a view that skipped its guest upload under it), overlapping an incoming
// StorageTexture without crossing it (captured: a 0x120000 six-layer storage
// view Equals two render targets and the texture copied from one of them; a
// 0x30000 view at the base of the same three; a 1920x1080 64-bit view holding
// a 1920x1080 target and its skip-upload view). It is linked only beside a
// render target the same create links, which stays the owner of those bytes.
inline bool GpuMemoryAllowsStorageTextureOverMaterializedTexture(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                                bool existing_holds_surface_pixels,
                                                                GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::Texture && existing_holds_surface_pixels &&
	       incoming_type == GpuMemoryObjectType::StorageTexture &&
	       (relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin ||
	        relation == GpuMemoryOverlapType::Contains);
}

// Read-only VertexBuffer inside or across an incoming StorageTexture of a
// recycled allocation (captured: two 0xa0 buffers and a CPU-uploaded 1024x540
// texture inside a new 1024x1024 storage image). The buffer only caches guest
// bytes, so it is reclaimed as under an incoming Texture.
inline bool GpuMemoryAllowsStorageTextureReclaimVertex(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                       bool existing_read_only, GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::VertexBuffer && existing_read_only &&
	       incoming_type == GpuMemoryObjectType::StorageTexture &&
	       (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin);
}

// Incoming StorageTexture inside a larger read-only VertexBuffer uploaded by the
// CPU (captured story start: a 0x120000 six-layer view at the base of a
// 0x152eec vertex upload). The buffer extends past the view, so it is linked
// as a guest-byte cache rather than reclaimed; the storage image seeds from
// guest memory.
inline bool GpuMemoryAllowsStorageTextureInsideVertexCache(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                          bool existing_read_only, GpuMemoryContentOrigin existing_origin,
                                                          GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::VertexBuffer && existing_read_only &&
	       existing_origin == GpuMemoryContentOrigin::CpuUpload && incoming_type == GpuMemoryObjectType::StorageTexture &&
	       relation == GpuMemoryOverlapType::Contains;
}

// A StorageBuffer only caches guest bytes when it is a read-only CPU upload, an
// idle CPU upload with no device write since its last refresh (a writable use
// only goes idle through a write-back, and one that changed the bytes would
// have made it a GpuWriteBack), or when its latest writable use was already
// written back (or a linked view's write-back invalidated it) and no use since
// then can write (idle, or every use of the current period is read-only).
inline bool GpuMemoryStorageBufferCachesGuestBytes(bool read_only, GpuMemoryContentOrigin origin, bool in_use, uint64_t write_time,
                                                   uint64_t cpu_update_time, uint64_t gpu_update_time, uint64_t device_write_time)
{
	if (origin == GpuMemoryContentOrigin::CpuUpload)
	{
		return read_only || (!in_use && device_write_time < gpu_update_time);
	}
	return (origin == GpuMemoryContentOrigin::GpuWriteBack || origin == GpuMemoryContentOrigin::AliasInvalidation) &&
	       (!in_use || read_only) && write_time <= cpu_update_time;
}

// Incoming StorageTexture over a StorageBuffer that caches guest bytes, in any
// overlap (captured story start: a 0x30000 128x128 eight-level view at the base
// of a 0x1fa400 CPU upload, and a 0x120000 six-layer view holding a 0x110000
// one; story scene: a 0x100000 16x1020 RGBA16F mode-27 view holding a 0x90000
// buffer idle since its write-back; selection load: a 0x80000 512x512 view
// holding a 0x48000 buffer refreshed from guest memory after its last writable
// use; a 0x20000 256x256 view holding a 0x14000 buffer whose write-back left
// its bytes unchanged). The storage image seeds from guest memory and both are
// linked.
inline bool GpuMemoryAllowsStorageTextureOverStorageCache(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                          bool existing_caches_guest_bytes, GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::StorageBuffer && existing_caches_guest_bytes &&
	       incoming_type == GpuMemoryObjectType::StorageTexture &&
	       (relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals ||
	        relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin);
}

// Incoming StorageTexture over a StorageBuffer whose content was published to
// guest memory (uploaded, written back or invalidated), whose current use can
// still write and which holds no device write since (captured: a 0x560000
// view at the base of a 0x1a28000 buffer, a 0xe00000 view around a 0x1c000
// buffer, a 0x280000 view equal to a buffer in a multi-parent arena). The view
// seeds from guest memory; queue order keeps the buffer's use first and its
// write-back, if the bytes changed, invalidates the linked view.
inline bool GpuMemoryAllowsStorageTextureOverWritableStorageUpload(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                                    GpuMemoryContentOrigin existing_origin, bool existing_has_device_write,
                                                                    GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::StorageBuffer &&
	       (relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals ||
	        relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin) &&
	       (existing_origin == GpuMemoryContentOrigin::CpuUpload || existing_origin == GpuMemoryContentOrigin::GpuWriteBack ||
	        existing_origin == GpuMemoryContentOrigin::AliasInvalidation) &&
	       !existing_has_device_write && incoming_type == GpuMemoryObjectType::StorageTexture;
}

// Incoming StorageTexture fully inside a live RenderTexture allocation.
// Captured worldmap load: a 240x135 fmt-64 storage view (0x43800) inside a
// 2432x1368 R16G16B16A16 target. The guest reuses part of the target's tiled
// backing as UAV memory; the views have different formats, so no pixel copy
// can seed the storage image. Link both: the storage view seeds from guest
// bytes while write-back keeps the shared range coherent.
inline bool GpuMemoryAllowsStorageTextureContainedInRenderTarget(GpuMemoryObjectType existing_type,
                                                                 GpuMemoryOverlapType relation,
                                                                 GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::RenderTexture && incoming_type == GpuMemoryObjectType::StorageTexture &&
	       relation == GpuMemoryOverlapType::Contains;
}

// A depth-mip storage view may share its backing with the exact CPU-uploaded
// sampled mip chain while older, larger GPU surfaces remain linked. The exact
// texture is checked separately for format, extent, levels and update order.
inline bool GpuMemoryAllowsDepthMipStorageParent(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation)
{
	if (existing_type == GpuMemoryObjectType::Texture)
	{
		return relation == GpuMemoryOverlapType::Equals;
	}
	return (existing_type == GpuMemoryObjectType::RenderTexture ||
	        existing_type == GpuMemoryObjectType::StorageTexture) && relation == GpuMemoryOverlapType::Contains;
}

// VertexBuffer parent of an incoming StorageBuffer (multi-parent link path).
// Matches CreateObject multi_vertex_storage_alias / multi_mixed_storage_alias.
inline bool GpuMemoryAllowsVertexStorageShare(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                              GpuMemoryObjectType incoming_type)
{
	if (existing_type != GpuMemoryObjectType::VertexBuffer || incoming_type != GpuMemoryObjectType::StorageBuffer)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin ||
	       relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals;
}

// IndexBuffer ↔ StorageBuffer alias (same relations as VertexStorageShare):
//   - Contains: larger IB covers a small storage view
//   - IsContainedWithin: larger StorageBuffer covers smaller mesh IBs
//   - Crosses: partial overlap with read-only storage views
// Keep both bindings; write-back invalidation walks the alias links.
inline bool GpuMemoryAllowsIndexStorageShare(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                             GpuMemoryObjectType incoming_type)
{
	if (existing_type != GpuMemoryObjectType::IndexBuffer || incoming_type != GpuMemoryObjectType::StorageBuffer)
	{
		return false;
	}
	// Exact IB/storage views are independent bindings over the same guest bytes.
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::IsContainedWithin ||
	       relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::Equals;
}

// Incoming VertexBuffer fully or partially covered by an existing storage,
// color-target, or depth-target allocation (captured: VB Contained in
// StorageBuffer + RenderTexture that share the same guest range).
// Also captured multi-parent create: new VB 0x12500 with parents
// SB/RT IsContainedWithin (surface sits inside the new VB range) and
// SB/RT Crosses — link all surface directions rather than EXIT.
// A later scene-load capture has a large VB crossing active depth and stencil
// planes plus a co-located SB/RT pair, and a recycled range has a small VB
// inside an active depth target. A recycled range can also hold a whole depth
// target next to one that crosses its end (captured: VB 0x8abd0 over two 256x256
// D16 targets, one inside and one crossing). Link every DS form that shares part
// of the VB range; reclaiming the active depth target would discard guest GPU state.
inline bool GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                    GpuMemoryObjectType incoming_type)
{
	if (incoming_type != GpuMemoryObjectType::VertexBuffer)
	{
		return false;
	}
	if (existing_type == GpuMemoryObjectType::DepthStencilBuffer)
	{
		return relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::Contains ||
		       relation == GpuMemoryOverlapType::IsContainedWithin;
	}
	if (existing_type != GpuMemoryObjectType::StorageBuffer && existing_type != GpuMemoryObjectType::RenderTexture &&
	    existing_type != GpuMemoryObjectType::Texture && existing_type != GpuMemoryObjectType::StorageTexture)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
	       relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin;
}

// Incoming IndexBuffer inside an existing surface allocation. Captured post-Play
// dual-strict: Texture Contains IndexBuffer (vaddr size 0xe4 under a larger
// Texture). Link both — never reclaim the Texture for a tiny index range.
// Same surface types as VertexContainedInSurface, including its depth rule: a
// small index range crossing an active depth target's planes, or inside them, links
// instead of reclaiming the depth state. Peer IndexBuffer reclaim stays on the
// ObjectsRelation delete_all path.
inline bool GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                   GpuMemoryObjectType incoming_type)
{
	if (incoming_type != GpuMemoryObjectType::IndexBuffer)
	{
		return false;
	}
	if (existing_type == GpuMemoryObjectType::DepthStencilBuffer)
	{
		return relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::Contains;
	}
	if (existing_type != GpuMemoryObjectType::StorageBuffer && existing_type != GpuMemoryObjectType::RenderTexture &&
	    existing_type != GpuMemoryObjectType::Texture && existing_type != GpuMemoryObjectType::StorageTexture)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
	       relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin;
}

// Index and vertex buffers request the bytes one draw reads, so a draw often
// requests a shorter prefix of the same guest allocation as an earlier one.
// Reuse only an already-created buffer that starts at the exact same guest
// address and fully covers the requested bytes. Offset views require an
// explicit Vulkan bind offset and therefore remain a separate contract.
inline bool GpuMemoryCanReuseBufferPrefix(uint64_t existing_addr, uint64_t existing_size, uint64_t incoming_addr, uint64_t incoming_size)
{
	if (existing_size == 0 || incoming_size == 0 || existing_addr != incoming_addr)
	{
		return false;
	}
	return existing_size >= incoming_size;
}

// Peer VertexBuffer overlapping an incoming VertexBuffer: reclaim (delete) the
// older VB. Captured multi-parent set mixes surface links with VB
// IsContainedWithin + Crosses parents of the same new VertexBuffer.
inline bool GpuMemoryAllowsVertexReclaimVertex(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                               GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::VertexBuffer && incoming_type == GpuMemoryObjectType::VertexBuffer &&
	       (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin ||
	        relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals);
}

// Incoming VertexBuffer overlapping an existing IndexBuffer. Captured after
// WaitRegMem64 advance: Texture Contains + IndexBuffer Crosses a new VB
// (0x480 under Texture 0x150000, IB 0xf0). Link the IB — do not reclaim it.
inline bool GpuMemoryAllowsVertexLinkIndexBuffer(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                 GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::IndexBuffer && incoming_type == GpuMemoryObjectType::VertexBuffer &&
	       (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin ||
	        relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals);
}

// Peer IndexBuffer overlapping an incoming IndexBuffer: reclaim the older IB.
// Captured multi-parent: old IB IsContainedWithin (0xe4 under new 0xfc) + VB
// Contains the new IndexBuffer.
inline bool GpuMemoryAllowsIndexReclaimIndex(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                             GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::IndexBuffer && incoming_type == GpuMemoryObjectType::IndexBuffer &&
	       (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin ||
	        relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals);
}

// Incoming IndexBuffer covered by an existing VertexBuffer. Link the VB —
// same family as VertexLinkIndexBuffer (inverse create direction).
inline bool GpuMemoryAllowsIndexLinkVertexBuffer(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                 GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::VertexBuffer && incoming_type == GpuMemoryObjectType::IndexBuffer &&
	       (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin ||
	        relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals);
}

// Incoming Texture overlapping existing StorageBuffer/RenderTexture/Texture.
// Used with multi-parent Texture create that also reclaims VertexBuffers.
// Captured: SB/RT Contains + SB/RT IsContainedWithin (larger texture over a
// second surface pair); Texture Crosses peer Texture; exact VideoOutBuffer view
// when a display allocation is also registered as StorageBuffer.
inline bool GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                     GpuMemoryObjectType incoming_type)
{
	if (incoming_type != GpuMemoryObjectType::Texture)
	{
		return false;
	}
	if (existing_type == GpuMemoryObjectType::VideoOutBuffer)
	{
		return relation == GpuMemoryOverlapType::Equals;
	}
	if (existing_type != GpuMemoryObjectType::StorageBuffer && existing_type != GpuMemoryObjectType::RenderTexture &&
	    existing_type != GpuMemoryObjectType::StorageTexture && existing_type != GpuMemoryObjectType::Texture)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
	       relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin;
}

// Incoming Texture crossing the metadata plane of an existing depth surface.
// Captured mixed-parent set: the texture also crosses the matching color
// RT/StorageBuffer pair and contains the 0x8000 depth-metadata StorageBuffer.
// Keep the depth object linked; image materialization still comes from the
// color surface selected by the mixed-parent path.
inline bool GpuMemoryAllowsTextureLinkDepthMetadata(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                    GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::DepthStencilBuffer && relation == GpuMemoryOverlapType::Crosses &&
	       incoming_type == GpuMemoryObjectType::Texture;
}

// Incoming sampled Texture over the range of an existing depth surface, inside
// it or around it (captured: a 512x512 BC3 texture over a 512x512 D16 target; a
// 128x128 BC3 mip chain at the base of a 128x128 D32 target; a 64x64 BC chain at
// the base of a 128x128 D16 target that a CPU-uploaded 128x128 BC chain also
// contains, in the mixed-parent form; a 1024x1024 eleven-level BC chain around
// five 256x256 D16 slices of a layered pass). Depth-tiled reads
// of a depth surface bind the depth image before any Texture is created, so this
// is a colour view of a recycled range. Depth images publish no guest bytes:
// the texture uploads guest memory, and the depth object stays linked.
inline bool GpuMemoryAllowsTextureOverDepthRange(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                 GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::DepthStencilBuffer &&
	       (relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::Contains ||
	        relation == GpuMemoryOverlapType::IsContainedWithin) &&
	       incoming_type == GpuMemoryObjectType::Texture;
}

// Incoming storage image inside or around the range of an existing depth
// surface (captured: a 128x128 eight-level six-layer colour image at the base
// of a 1024x1024 D16 target; a 960x540 six-level RGBA16F image at the base of
// a 960x540 D32 target). Storage views of a depth plane bind the depth image
// itself, and one at the same range is checked by its shape, so this is a
// colour view of a recycled range: the storage view seeds from guest memory,
// as above, and the depth object stays linked.
inline bool GpuMemoryAllowsStorageTextureOverDepthRange(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                        GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::DepthStencilBuffer &&
	       (relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::IsContainedWithin) &&
	       incoming_type == GpuMemoryObjectType::StorageTexture;
}

// VertexBuffer parent of an incoming Texture that should be reclaimed (delete).
inline bool GpuMemoryAllowsTextureReclaimVertex(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::VertexBuffer && incoming_type == GpuMemoryObjectType::Texture &&
	       (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin);
}

// Larger VertexBuffer fully covering an incoming Texture: keep both linked
// (single-parent path already allows Contains/Equals). Captured multi-parent
// Texture 0x1000 with VB Contains + SB Contains + RT Contains.
inline bool GpuMemoryAllowsTextureLinkVertex(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                             GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::VertexBuffer && incoming_type == GpuMemoryObjectType::Texture &&
	       (relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Equals);
}

// Incoming Texture overlapping an existing IndexBuffer. Keep the index view
// linked; do not reclaim it when materializing the larger texture. Inverse of
// GpuMemoryAllowsIndexContainedInSurface (existing surface, incoming IB).
// Relations are existing-relative-to-query: IsContainedWithin when the IB
// sits inside the texture, Crosses for partial contact, Contains when a larger
// IB fully covers a smaller texture view.
inline bool GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                  GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::IndexBuffer && incoming_type == GpuMemoryObjectType::Texture &&
	       (relation == GpuMemoryOverlapType::IsContainedWithin || relation == GpuMemoryOverlapType::Crosses ||
	        relation == GpuMemoryOverlapType::Contains);
}

// Incoming RenderTexture sharing guest memory with existing surfaces or partial
// VertexBuffers. Supported multi-parent forms:
//   - StorageBuffer Equals + StorageBuffer Contains + RenderTexture Contains
//   - RenderTexture Contains + StorageBuffer Contains + StorageBuffer Equals
//   - VertexBuffer Contains + StorageBuffer/RenderTexture surface parents
//   - DepthStencilBuffer Crosses + exact StorageBuffer/Texture peers
//   - DepthStencilBuffer Contains (a 3360x1892 R8 target at the base of a
//     recycled 2048x2048 D16 shadow allocation)
// The depth surface extends past the colour target in both depth forms and
// remains live; one the colour target fully covers is reclaimed instead
// (GpuMemoryAllowsRenderTargetReclaimDepth).
inline bool GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                    GpuMemoryObjectType incoming_type)
{
	if (incoming_type != GpuMemoryObjectType::RenderTexture)
	{
		return false;
	}
	if (existing_type == GpuMemoryObjectType::DepthStencilBuffer)
	{
		return relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::Contains;
	}
	if (existing_type == GpuMemoryObjectType::VideoOutBuffer)
	{
		return relation == GpuMemoryOverlapType::Equals;
	}
	// A render target allocation can reuse memory an index view was bound to
	// earlier, wholly or partly (a 120x67 target over two index views, one of
	// them crossing its end). Both are read-only fetch caches, linked like the
	// vertex views below.
	if (existing_type == GpuMemoryObjectType::IndexBuffer || existing_type == GpuMemoryObjectType::VertexBuffer)
	{
		return relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::IsContainedWithin ||
		       relation == GpuMemoryOverlapType::Contains;
	}
	if (existing_type == GpuMemoryObjectType::StorageBuffer || existing_type == GpuMemoryObjectType::RenderTexture ||
	    existing_type == GpuMemoryObjectType::Texture || existing_type == GpuMemoryObjectType::StorageTexture)
	{
		return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
		       relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin;
	}
	return false;
}

// A colour target declared over a depth target's whole allocation, exactly or
// within a larger range, re-describes it (captured: a 960x540 colour target over
// a 960x540 depth target and two storage images of a recycled allocation; a
// 1920x1080 colour target over a smaller depth target and 13 other views of a
// recycled transient pool). The inverse of GpuMemoryAllowsDepthStencilReclaimSurface:
// depth images publish no guest bytes, so the depth object is reclaimed while the
// other parents stay linked. A depth target that extends past the colour target
// stays live (GpuMemoryAllowsRenderTargetSurfaceAlias).
inline bool GpuMemoryAllowsRenderTargetReclaimDepth(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                    GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::DepthStencilBuffer &&
	       (relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin) &&
	       incoming_type == GpuMemoryObjectType::RenderTexture;
}

// A depth/stencil binding supersedes an earlier generic surface view of the
// same guest allocation. This is the single-parent form of the existing
// multi-plane depth reclaim path.
inline bool GpuMemoryAllowsDepthStencilReclaimSurface(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                      GpuMemoryObjectType incoming_type)
{
	if (incoming_type != GpuMemoryObjectType::DepthStencilBuffer || existing_type == GpuMemoryObjectType::DepthStencilBuffer)
	{
		return false;
	}
	const bool surface = existing_type == GpuMemoryObjectType::Texture || existing_type == GpuMemoryObjectType::StorageBuffer ||
	                     existing_type == GpuMemoryObjectType::StorageTexture || existing_type == GpuMemoryObjectType::RenderTexture ||
	                     existing_type == GpuMemoryObjectType::VertexBuffer;
	return surface && (relation == GpuMemoryOverlapType::Crosses || relation == GpuMemoryOverlapType::Contains ||
	                   relation == GpuMemoryOverlapType::IsContainedWithin || relation == GpuMemoryOverlapType::Equals);
}

// A depth target declared over any part of an older depth target replaces it: the
// guest re-describes that allocation, at another extent or over some slices of a
// depth array (captured: a 2048x2048 target over the first two 1536x1536 slices of a
// shadow array). Depth images publish no guest bytes, and reclaimed objects are
// destroyed only after their queued uses complete, so no in-flight image is discarded
// and no content is invented.
inline bool GpuMemoryAllowsDepthStencilRedeclaration(GpuMemoryObjectType existing_type, GpuMemoryObjectType incoming_type)
{
	return existing_type == GpuMemoryObjectType::DepthStencilBuffer && incoming_type == GpuMemoryObjectType::DepthStencilBuffer;
}

// A writable storage view with pending GPU work cannot be reclaimed while a
// later command buffer is still being recorded. Keep the depth view linked;
// the storage completion callback publishes the guest bytes and invalidates
// the linked depth object before its next use (standard WriteBack parent walk).
// Type/relation policy only — pair with GpuMemoryHasPendingWritableWriteBack.
inline bool GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                                           GpuMemoryObjectType incoming_type)
{
	if (existing_type != GpuMemoryObjectType::StorageBuffer || incoming_type != GpuMemoryObjectType::DepthStencilBuffer)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
	       relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin;
}

// Runtime gate for an in-flight writable object that still owns unpublished
// GPU content. Used with PendingDepthStencilStorageAlias so create reclaim
// cannot detach the storage view before its completion callback.
[[nodiscard]] inline bool GpuMemoryHasPendingWritableWriteBack(bool in_use, bool read_only, bool has_write_back_func,
                                                               bool dependencies_complete)
{
	return in_use && has_write_back_func && !read_only && !dependencies_complete;
}

// A completed queue may publish a writable object only after every other
// queue that uses the same object has completed. A later use on this queue
// also defers publication until that later submission completes.
[[nodiscard]] inline bool GpuMemoryCanWriteBackAtSubmission(const GpuSubmissionHighWater& uses,
                                                            const GpuDeferredDeletionQueue& completions, SubmissionId publishing)
{
	SubmissionId latest;
	if (!uses.LatestForQueue(publishing.queue, &latest) || latest.sequence > publishing.sequence)
	{
		return false;
	}
	std::vector<SubmissionId> other_queues;
	for (const auto& dependency: uses.Dependencies())
	{
		if (dependency.queue != publishing.queue)
		{
			other_queues.push_back(dependency);
		}
	}
	return completions.AreDependenciesComplete(other_queues);
}

// Combined create-time decision: link pending StorageBuffer under an incoming
// DepthStencilBuffer instead of reclaiming it.
[[nodiscard]] inline bool GpuMemoryShouldLinkPendingDepthStencilStorage(GpuMemoryObjectType existing_type,
                                                                       GpuMemoryOverlapType relation,
                                                                       GpuMemoryObjectType incoming_type, bool in_use, bool read_only,
                                                                       bool has_write_back_func, bool dependencies_complete)
{
	return GpuMemoryAllowsPendingDepthStencilStorageAlias(existing_type, relation, incoming_type) &&
	       GpuMemoryHasPendingWritableWriteBack(in_use, read_only, has_write_back_func, dependencies_complete);
}

// Incoming StorageBuffer overlapping existing color/depth surfaces (not only
// Texture alias / Vertex share). Captured: RT+SB Crosses and IsContainedWithin
// multi-parent set during the same load path as RenderTexture surface alias.
// Also captured dual-strict after VOP1 SDWA: StorageBuffer 0x8000 Crosses an
// active DepthStencilBuffer (htile/depth plane view) — link, do not reclaim DS.
inline bool GpuMemoryAllowsStorageSurfaceShare(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                               GpuMemoryObjectType incoming_type)
{
	if (incoming_type != GpuMemoryObjectType::StorageBuffer)
	{
		return false;
	}
	if (existing_type != GpuMemoryObjectType::StorageBuffer && existing_type != GpuMemoryObjectType::RenderTexture &&
	    existing_type != GpuMemoryObjectType::Texture && existing_type != GpuMemoryObjectType::StorageTexture &&
	    existing_type != GpuMemoryObjectType::DepthStencilBuffer)
	{
		return false;
	}
	return relation == GpuMemoryOverlapType::Contains || relation == GpuMemoryOverlapType::Crosses ||
	       relation == GpuMemoryOverlapType::Equals || relation == GpuMemoryOverlapType::IsContainedWithin;
}

// Classify one parent in a multi-parent StorageBuffer topology. Every parent
// must independently support the exact role and overlap relation before the
// new view is linked.
inline bool GpuMemoryAllowsStorageParent(GpuMemoryObjectType existing_type, GpuMemoryOverlapType relation,
                                         GpuMemoryObjectType incoming_type)
{
	return GpuMemoryAllowsTextureStorageAlias(existing_type, relation, incoming_type) ||
	       GpuMemoryAllowsVertexStorageShare(existing_type, relation, incoming_type) ||
	       GpuMemoryAllowsIndexStorageShare(existing_type, relation, incoming_type) ||
	       GpuMemoryAllowsStorageSurfaceShare(existing_type, relation, incoming_type);
}

// WriteBack (GPU -> CPU) hash bookkeeping for aliased objects.
//
// Observed Gen5 topology (private title after post-menu load): a RW
// StorageBuffer write-back target shares guest memory with several
// VertexBuffers (Crosses / IsContainedWithin) and often one Equals peer
// (RenderTexture / StorageTexture / Texture). WriteBack still maps GPU memory
// once; hash policy is:
//   - Equals parents: invalidate + re-hash from CPU (same as single-parent path)
//   - Crosses / Contains / IsContainedWithin: invalidate only (partial overlap)
//   - no parents or only non-Equals: recompute self hash from CPU after write-back
// Any other relation is unsupported and must fail structurally.
//
// GPU-owned tiled RenderTextures (PARAM_TILED set, PARAM_WRITE_BACK clear) have
// no CPU upload path. Captured multi-parent write-back links always pair a RW
// StorageBuffer with RT Contains/Crosses parents on the post-Play path. Zeroing
// those parents' hash/submit_id only forces a no-op Update (after layout fix) or
// historically discarded contents via UNDEFINED. Skip parent invalidate entirely
// for that class — GPU image remains source of truth.
//
// RenderTextureObject param slots (must stay in sync with RenderTexture.h):
//   PARAM_TILED = 3, PARAM_WRITE_BACK = 6
inline bool GpuMemoryIsGpuOwnedRenderTextureParams(const uint64_t* params)
{
	if (params == nullptr)
	{
		return false;
	}
	return params[3] != 0 && params[6] == 0;
}

inline bool GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType parent_type, const uint64_t* parent_params)
{
	if (parent_type == GpuMemoryObjectType::StorageTexture)
	{
		return true;
	}
	return parent_type == GpuMemoryObjectType::RenderTexture && GpuMemoryIsGpuOwnedRenderTextureParams(parent_params);
}

// True when a parent's write-back refresh reads the guest bytes the write-back
// publishes, so it must run before the parent's next use. A skipped parent is
// not refreshed, a skip-guest Texture (TextureObject::PARAM_SKIP_GUEST_UPLOAD
// = 8) refreshes to transparent black or from the device, and a depth target
// keeps no guest hash and has no upload, so neither reads guest bytes.
inline bool GpuMemoryWriteBackRefreshReadsGuestBytes(GpuMemoryObjectType parent_type, const uint64_t* parent_params)
{
	if (GpuMemorySkipWriteBackParentInvalidate(parent_type, parent_params) || parent_type == GpuMemoryObjectType::DepthStencilBuffer)
	{
		return false;
	}
	return parent_type != GpuMemoryObjectType::Texture || parent_params[8] == 0;
}

enum class GpuMemoryWriteBackParentAction : uint8_t
{
	PropagateEquals, // full hash recompute via Update (Equals alias)
	InvalidateOnly,  // zero hash; next use reloads from CPU
	Unsupported
};

inline GpuMemoryWriteBackParentAction GpuMemoryWriteBackParentActionFor(GpuMemoryOverlapType relation)
{
	switch (relation)
	{
		case GpuMemoryOverlapType::Equals: return GpuMemoryWriteBackParentAction::PropagateEquals;
		case GpuMemoryOverlapType::Crosses:
		case GpuMemoryOverlapType::Contains:
		case GpuMemoryOverlapType::IsContainedWithin: return GpuMemoryWriteBackParentAction::InvalidateOnly;
		case GpuMemoryOverlapType::None:
		case GpuMemoryOverlapType::Max: return GpuMemoryWriteBackParentAction::Unsupported;
	}
	return GpuMemoryWriteBackParentAction::Unsupported;
}

// Returns false if any parent relation is unsupported for WriteBack.
// out_recompute_self is true when no Equals parent exists (self hash after write-back).
// out_equals_count / out_invalidate_count classify parents for callers that walk the list.
inline bool GpuMemoryWriteBackClassifyParents(const GpuMemoryOverlapType* relations, uint32_t count, bool* out_recompute_self,
                                              uint32_t* out_equals_count, uint32_t* out_invalidate_count)
{
	if (out_recompute_self == nullptr || out_equals_count == nullptr || out_invalidate_count == nullptr)
	{
		return false;
	}
	*out_recompute_self   = true;
	*out_equals_count     = 0;
	*out_invalidate_count = 0;
	if (relations == nullptr || count == 0)
	{
		return true;
	}
	for (uint32_t i = 0; i < count; i++)
	{
		switch (GpuMemoryWriteBackParentActionFor(relations[i]))
		{
			case GpuMemoryWriteBackParentAction::PropagateEquals:
				(*out_equals_count)++;
				*out_recompute_self = false;
				break;
			case GpuMemoryWriteBackParentAction::InvalidateOnly: (*out_invalidate_count)++; break;
			case GpuMemoryWriteBackParentAction::Unsupported: return false;
		}
	}
	// Only non-Equals parents: still recompute self after GPU->CPU write-back.
	if (*out_equals_count == 0)
	{
		*out_recompute_self = true;
	}
	return true;
}

struct GpuMemoryObject
{
	GpuMemoryObjectType type = GpuMemoryObjectType::Invalid;
	void*               obj  = nullptr;
};

enum class GpuMemoryDepthD16Source : uint8_t
{
	Unsupported,
	Guest,
	StorageBuffer,
};

// stale_render_textures, stale_storage_textures: render targets and storage
// images over the range that the caller has proven cannot hold the sample
// (another extent left after the guest reused the memory). They do not own
// the bytes; every one of them must be counted. A storage buffer that covers
// only part of the range owns no newer bytes once it is read-only or idle,
// which the provenance must show.
[[nodiscard]] inline GpuMemoryDepthD16Source GpuMemoryClassifyDepthD16Source(
    const GpuMemoryOverlapSnapshot& snapshot, const GpuMemoryRangeProvenance* provenance = nullptr, uint32_t stale_render_textures = 0u,
    uint32_t stale_storage_textures = 0u)
{
	if (snapshot.total_count == 0u)
	{
		return GpuMemoryDepthD16Source::Guest;
	}
	if (snapshot.truncated || snapshot.entry_count == 0u)
	{
		return GpuMemoryDepthD16Source::Unsupported;
	}
	// An overlap entry groups equal type/relation pairs, so entry_count can
	// be smaller than total_count. Trust guest bytes under Texture views only
	// when every participating object still records a CPU-uploaded origin.
	const GpuMemoryOverlapEntry* texture = nullptr;
	const GpuMemoryOverlapEntry* storage = nullptr;
	uint32_t                     counted = 0u;
	uint32_t                     render_textures = 0u;
	uint32_t                     storage_textures = 0u;
	uint32_t                     partial_storage  = 0u;
	for (uint32_t index = 0; index < snapshot.entry_count; ++index)
	{
		const auto& entry = snapshot.entries[index];
		if (entry.count == 0u || entry.count > snapshot.total_count - counted)
		{
			return GpuMemoryDepthD16Source::Unsupported;
		}
		counted += entry.count;
		if (entry.type == GpuMemoryObjectType::Texture)
		{
			texture = &entry;
			continue;
		}
		if (entry.type == GpuMemoryObjectType::RenderTexture && stale_render_textures != 0u)
		{
			render_textures += entry.count;
			continue;
		}
		if (entry.type == GpuMemoryObjectType::StorageTexture && stale_storage_textures != 0u)
		{
			storage_textures += entry.count;
			continue;
		}
		if (entry.type == GpuMemoryObjectType::StorageBuffer &&
		    (entry.relation == GpuMemoryOverlapType::IsContainedWithin || entry.relation == GpuMemoryOverlapType::Crosses))
		{
			partial_storage += entry.count;
			continue;
		}
		if (entry.count != 1u)
		{
			return GpuMemoryDepthD16Source::Unsupported;
		}
		if (entry.type == GpuMemoryObjectType::StorageBuffer &&
		           (entry.relation == GpuMemoryOverlapType::Contains || entry.relation == GpuMemoryOverlapType::Equals) &&
		           storage == nullptr)
		{
			storage = &entry;
		} else
		{
			return GpuMemoryDepthD16Source::Unsupported;
		}
	}
	if (counted != snapshot.total_count || render_textures != stale_render_textures || storage_textures != stale_storage_textures)
	{
		return GpuMemoryDepthD16Source::Unsupported;
	}
	bool storage_depth_views = false;
	if (texture != nullptr || partial_storage != 0u)
	{
		// A large range can hit the provenance scan's page cap after it has
		// already found every object. The independent, complete overlap count
		// proves that no other owner was omitted when counts and relations match.
		if (provenance == nullptr || provenance->total_count != snapshot.total_count ||
		    provenance->entry_count != provenance->total_count)
		{
			return GpuMemoryDepthD16Source::Unsupported;
		}
		for (uint32_t index = 0u; index < provenance->entry_count; index++)
		{
			const auto& object = provenance->entries[index];
			if (object.type == GpuMemoryObjectType::Texture && object.storage_depth_view)
			{
				storage_depth_views = true;
			} else if (object.type == GpuMemoryObjectType::Texture &&
			           (object.content_origin != GpuMemoryContentOrigin::CpuUpload || object.write_back_capable))
			{
				return GpuMemoryDepthD16Source::Unsupported;
			} else if (object.type == GpuMemoryObjectType::StorageBuffer &&
			           (object.relation == GpuMemoryOverlapType::IsContainedWithin || object.relation == GpuMemoryOverlapType::Crosses) &&
			           object.in_use && !object.read_only)
			{
				return GpuMemoryDepthD16Source::Unsupported;
			}
			uint32_t matches = 0u;
			for (uint32_t overlap = 0u; overlap < snapshot.entry_count; overlap++)
			{
				const auto& entry = snapshot.entries[overlap];
				matches += object.type == entry.type && object.relation == entry.relation ? 1u : 0u;
			}
			if (matches != 1u)
			{
				return GpuMemoryDepthD16Source::Unsupported;
			}
		}
		for (uint32_t overlap = 0u; overlap < snapshot.entry_count; overlap++)
		{
			const auto& entry = snapshot.entries[overlap];
			uint32_t    matches = 0u;
			for (uint32_t index = 0u; index < provenance->entry_count; index++)
			{
				const auto& object = provenance->entries[index];
				matches += object.type == entry.type && object.relation == entry.relation ? 1u : 0u;
			}
			if (matches != entry.count)
			{
				return GpuMemoryDepthD16Source::Unsupported;
			}
		}
	}
	// A storage depth view is detiled again from the writable buffer that
	// holds the range; without that buffer nothing refreshes it.
	if (storage_depth_views && (storage == nullptr || storage->all_read_only))
	{
		return GpuMemoryDepthD16Source::Unsupported;
	}
	if (storage != nullptr)
	{
		return storage->all_read_only ? GpuMemoryDepthD16Source::Guest : GpuMemoryDepthD16Source::StorageBuffer;
	}
	return texture != nullptr || render_textures != 0u || storage_textures != 0u || partial_storage != 0u
	           ? GpuMemoryDepthD16Source::Guest
	           : GpuMemoryDepthD16Source::Unsupported;
}

enum class GpuMemoryMutationAction : uint8_t
{
	None,
	UpdateInPlace,
	VersionBacking,
	RejectWriteBackConflict,
};

[[nodiscard]] constexpr GpuMemoryMutationAction GpuMemoryChooseMutationAction(bool content_changed, bool update_suppressed,
                                                                              bool backing_has_pending_uses, bool write_back_capable)
{
	if (!content_changed || update_suppressed)
	{
		return GpuMemoryMutationAction::None;
	}
	if (!backing_has_pending_uses)
	{
		return GpuMemoryMutationAction::UpdateInPlace;
	}
	return write_back_capable ? GpuMemoryMutationAction::RejectWriteBackConflict : GpuMemoryMutationAction::VersionBacking;
}

// Preserve any write intent until the backing is published. Once the previous
// use period has ended, the incoming access mode starts a new period.
[[nodiscard]] constexpr bool GpuMemoryMergeReadOnlyUse(bool currently_in_use, bool current_read_only, bool incoming_read_only)
{
	return currently_in_use ? (current_read_only && incoming_read_only) : incoming_read_only;
}

class GpuObject
{
public:
	using create_func_t              = void* (*)(GraphicContext * ctx, const uint64_t* params, const uint64_t* vaddr, const uint64_t* size,
	                                             int vaddr_num, VulkanMemory* mem);
	using create_from_objects_func_t = void* (*)(GraphicContext * ctx, CommandBuffer* buffer, const uint64_t* params,
	                                             GpuMemoryScenario scenario, const Vector<GpuMemoryObject>& objects, VulkanMemory* mem);
	using write_back_func_t          = GpuWritebackResult (*)(GraphicContext* ctx, const uint64_t* params, void* obj, const uint64_t* vaddr,
	                                                          const uint64_t* size, int vaddr_num);
	using delete_func_t              = void (*)(GraphicContext* ctx, void* obj, VulkanMemory* mem);
	using update_func_t = void (*)(GraphicContext* ctx, const uint64_t* params, void* obj, const uint64_t* vaddr, const uint64_t* size,
	                               int vaddr_num);

	static constexpr int PARAMS_MAX = 13;

	GpuObject()          = default;
	virtual ~GpuObject() = default;

	KYTY_CLASS_DEFAULT_COPY(GpuObject);

	virtual bool Equal(const uint64_t* other) const = 0;
	// virtual bool Reuse(const uint64_t* /*other*/) const { return false; };

	[[nodiscard]] virtual create_func_t              GetCreateFunc() const            = 0;
	[[nodiscard]] virtual create_from_objects_func_t GetCreateFromObjectsFunc() const = 0;
	[[nodiscard]] virtual write_back_func_t          GetWriteBackFunc() const         = 0;
	[[nodiscard]] virtual delete_func_t              GetDeleteFunc() const            = 0;
	[[nodiscard]] virtual update_func_t              GetUpdateFunc() const            = 0;

	uint64_t            params[PARAMS_MAX] = {};
	bool                check_hash         = false;
	bool                read_only          = false;
	GpuMemoryObjectType type               = GpuMemoryObjectType::Invalid;
};

void GpuMemoryInit();

// Bootstrap HLE-owned allocations may live in the host userspace heap (Linux
// ~0x7f00...-0x8000...) before the guest application heap is available. Those
// ranges never go through MapDirectMemory and are not GPU heaps until
// CreateObject lazily covers them. Pure predicate for tests and call sites.
[[nodiscard]] inline bool GpuMemoryIsHostGuestMallocRange(uint64_t vaddr, uint64_t size)
{
	if (size == 0 || vaddr == 0)
	{
		return false;
	}
	const uint64_t end = vaddr + size;
	if (end < vaddr)
	{
		return false; // overflow
	}
	// Match the host process heap / mmap interval on 64-bit Linux. Guest virtual
	// addresses outside this interval must remain unallocated until the guest
	// memory subsystem explicitly maps them.
	constexpr uint64_t kHostHeapLo = 0x500000000000ull;
	constexpr uint64_t kHostHeapHi = 0x800000000000ull;
	return vaddr >= kHostHeapLo && end <= kHostHeapHi;
}

// Page-aligned cover used when lazily registering a host-malloc range as a heap.
inline void GpuMemoryHostGuestMallocPageCover(uint64_t vaddr, uint64_t size, uint64_t* out_start, uint64_t* out_size)
{
	constexpr uint64_t kPage = 0x1000ull;
	const uint64_t     start = vaddr & ~(kPage - 1ull);
	const uint64_t     end   = (vaddr + size + kPage - 1ull) & ~(kPage - 1ull);
	if (out_start != nullptr)
	{
		*out_start = start;
	}
	if (out_size != nullptr)
	{
		*out_size = (end > start) ? (end - start) : kPage;
	}
}

void                                         GpuMemorySetAllocatedRange(uint64_t vaddr, uint64_t size);
[[nodiscard]] GpuMemoryRangeValidationStatus GpuMemoryValidateAllocatedRange(uint64_t vaddr, uint64_t size);
// Returns the contiguous allocation starting at vaddr, capped at maximum_size.
// A zero result means no registered GPU allocation begins at vaddr.
[[nodiscard]] uint64_t                       GpuMemoryGetAllocatedRangePrefix(uint64_t vaddr, uint64_t maximum_size);
// Returns how much of [vaddr, vaddr + maximum_size) adjacent registered GPU
// allocations cover without a gap. The guest maps GPU memory in many adjacent
// pieces (mostly 64 KiB), and one resource may span several of them.
[[nodiscard]] uint64_t                       GpuMemoryGetMappedRangePrefix(uint64_t vaddr, uint64_t maximum_size);
void                                         GpuMemoryFree(GraphicContext* ctx, uint64_t vaddr, uint64_t size);
// Requires GraphicsRunWithQuiescedSubmissions to own the admission gate. The
// guest VA must remain mapped until this call has written back and detached
// every resource in the range.
void  GpuMemoryInvalidateMappedRangeQuiesced(GraphicContext* ctx, uint64_t vaddr, uint64_t size);
void  GpuMemoryFreeMappedRangeQuiesced(GraphicContext* ctx, uint64_t vaddr, uint64_t size);
void* GpuMemoryCreateObject(uint64_t submit_id, GraphicContext* ctx, CommandBuffer* buffer, uint64_t vaddr, uint64_t size,
                            const GpuObject& info);
void* GpuMemoryCreateObject(uint64_t submit_id, GraphicContext* ctx, CommandBuffer* buffer, const uint64_t* vaddr, const uint64_t* size,
                            int vaddr_num, const GpuObject& info);
void  GpuMemoryResetHash(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type);
// The device wrote the whole plane [vaddr, vaddr + size) of every `type` object
// that has exactly that block, as ResetHash does for a whole object.
void  GpuMemoryResetPlaneHash(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type);
void  GpuMemoryDbgDump();
void  GpuMemoryFlush(GraphicContext* ctx, uint64_t vaddr, uint64_t size);
void  GpuMemoryFlushAll(GraphicContext* ctx);
void  GpuMemoryFrameDone(GraphicContext* ctx);
void  GpuMemoryFrameDone();
void  GpuMemoryWriteBackCompletedSubmission(GraphicContext* ctx, SubmissionId submission);
void  GpuMemoryCompleteSubmission(SubmissionId submission);
// True when guest [vaddr, vaddr + size) meets one of the queried ranges. Called
// under the GPU-memory lock, so it must not reach GPU memory itself.
using GpuMemoryGuestRangeQuery = bool (*)(uint64_t vaddr, uint64_t size);
// GPU→CPU for the writable StorageBuffers overlapping any of the ranges, except
// those whose writes are already published to the guest device-address view in
// the consumer's queue order. True: a result that stopped being published since
// the pending scan has an incomplete use, `dependency`, the reader must wait for.
[[nodiscard]] bool GpuMemoryWriteBackStorageRanges(GraphicContext* ctx, GpuMemoryGuestRangeQuery ranges,
                                                   GpuQueueId consumer, SubmissionId* dependency);
// A consolidated wait does not wait for the write-back of a writable StorageBuffer
// with an incomplete submission use, yet only that write-back refreshes another GPU
// object whose refresh reads the same guest bytes. Records every such storage: the
// next draw or dispatch that uses one of its aliases waits for its submissions first.
void GpuMemoryDeferPendingStorageAliases();
// True when an object other than a writable StorageBuffer still owes guest bytes
// over one of the ranges: only processor write-back carries its results there.
[[nodiscard]] bool GpuMemoryPendingWriteBackOutsideStorage(GpuMemoryGuestRangeQuery ranges);
// An in-use writable StorageBuffer whose single block is exactly a requested range.
struct GpuMemoryStorageWriteIdentity
{
	int                 heap_id            = -1;
	int                 object_id          = -1;
	uint64_t            logical_generation = 0;
	uint64_t            write_uses         = 0;
	const VulkanBuffer* buffer             = nullptr;
};
// The consumer's queue recorded a barrier after this write of an in-place object.
void GpuMemoryMarkInPlaceStorageOrdered(const GpuMemoryStorageWriteIdentity& identity, GpuQueueId consumer);
[[nodiscard]] bool GpuMemoryFindExactWritableStorage(uint64_t vaddr, uint64_t size, GpuMemoryStorageWriteIdentity* identity);
// The guest range of the only live StorageBuffer overlapping [vaddr, vaddr + size), read-only or
// written by shaders, when that one object holds the whole range in a single block.
[[nodiscard]] bool GpuMemoryFindStorageContaining(uint64_t vaddr, uint64_t size, uint64_t* object_vaddr, uint64_t* object_size);
// The guest range of the only live VertexBuffer overlapping [vaddr, vaddr + size), when that one
// object holds the whole range in a single block.
[[nodiscard]] bool GpuMemoryFindVertexContaining(uint64_t vaddr, uint64_t size, uint64_t* object_vaddr, uint64_t* object_size);
// A pending StorageBuffer result that is, as a whole object, the guest content of
// its range: only the consumer's queue has incomplete uses, no other object shares
// its bytes, no label fence or depth metadata lies in it, and the guest has not
// written the range since the object was last synchronized with it.
struct GpuMemoryStoragePublication
{
	GpuMemoryStorageWriteIdentity identity;
	uint64_t                      vaddr = 0;
	uint64_t                      size  = 0;
	SubmissionId                  dependency;
	uint64_t                      guest_generation = 0; // dirty-tracker generation the guest range last matched
};
// The bytes a device copy took of one write of a storage object, in host-readable memory.
struct GpuMemoryStorageSnapshot
{
	GpuMemoryStorageWriteIdentity identity;
	uint64_t                      vaddr = 0;
	uint64_t                      size  = 0;
	SubmissionId                  recording;
	uint64_t                      offset    = 0; // in the staging memory
	const void*                   data      = nullptr;
	bool                          cancelled = false; // a later write-back published newer bytes
};
// Reports one incomplete submission use of a writable StorageBuffer overlapping
// any of the ranges, with the same publication exemption. With `publishable`,
// results that qualify for publication in the consumer's queue order are listed
// there instead of being reported; uses of other queues that the consumer's
// recording awaits on the device (`device_awaited`) are in that order too. A use
// of another queue the recording does not await yet is reported first.
// Device-address ranges gained a range the storage scans below have not seen. Takes no lock.
void GpuMemoryInvalidateStorageScans();
[[nodiscard]] bool GpuMemoryPendingStorageWriteBack(GpuMemoryGuestRangeQuery ranges, GpuQueueId consumer,
                                                    const std::vector<SubmissionId>&          device_awaited,
                                                    std::vector<GpuMemoryStoragePublication>* publishable, SubmissionId* dependency);
// While armed on this thread, guest bytes that changed under a write-back-capable
// backing with pending uses report one such use through `conflict` and leave the object
// as it was, instead of stopping. The operation records only idempotent binding work
// before Close: on a conflict it abandons itself, and its processor waits for the use
// without recording locks, so the use is written back before the retry uploads the bytes.
class GpuMemoryMutationConflictScope
{
public:
	explicit GpuMemoryMutationConflictScope(SubmissionId* conflict);
	~GpuMemoryMutationConflictScope();
	GpuMemoryMutationConflictScope(const GpuMemoryMutationConflictScope&)            = delete;
	GpuMemoryMutationConflictScope& operator=(const GpuMemoryMutationConflictScope&) = delete;

	// Disarms the scope and tells whether a conflict was reported.
	[[nodiscard]] bool Close();

private:
	SubmissionId* m_conflict = nullptr;
};
// An object seeded from guest bytes in [vaddr, vaddr + size) on the host misses the
// writable StorageBuffer results overlapping it until they are written back, even
// when they are also published to the device-address view. Writes back the completed
// results; a result with incomplete uses only on the consumer's queue is left for a
// device copy (GpuMemoryCollectStorageForGuestSeed). Reports one incomplete use of
// any other result.
[[nodiscard]] bool GpuMemoryWriteBackStorageForGuestSeed(GraphicContext* ctx, uint64_t vaddr, uint64_t size, GpuQueueId consumer,
                                                         SubmissionId* dependency);
// The part [vaddr, vaddr + size) of a writable StorageBuffer result, at `offset` in `buffer`.
struct GpuMemoryStorageSeedSource
{
	const VulkanBuffer* buffer = nullptr;
	uint64_t            offset = 0;
	uint64_t            vaddr  = 0;
	uint64_t            size   = 0;
	// Logical time of the result's last device write (see GpuMemoryGetCurrentTime).
	uint64_t device_write_time = 0;
};
// Advances and returns the logical clock that stamps device writes.
uint64_t GpuMemoryGetCurrentTime();
// The results the guest bytes of [vaddr, vaddr + size) do not hold yet, oldest device
// write first, for `reader` to copy over an object seeded from those bytes. `reader`
// becomes a use of each, so its write-back and release follow the copy.
void GpuMemoryCollectStorageForGuestSeed(uint64_t vaddr, uint64_t size, SubmissionId reader,
                                         std::vector<GpuMemoryStorageSeedSource>* sources);
// The caller recorded in `publication`, after the object's last write, a device
// copy of its whole content into the guest device-address view. Device-address
// consumers on that queue then read the result in GPU order and skip the CPU
// write-back. `publication` becomes a use of the object, so its completed
// write-back, which adopts the published content without writing guest memory,
// and its release both follow the copy. Fails when the object was replaced or
// written again since the identity was taken.
// `uniform_words`, when known, is the content repeated over the whole object; the
// completed submission then writes back without reading the GPU copy.
[[nodiscard]] bool GpuMemoryMarkStorageGuestPublished(const GpuMemoryStorageWriteIdentity& identity, SubmissionId publication,
                                                      const GpuWritebackPageCache::UniformWords* uniform_words);
// Source of a memory->GDS transfer recorded at the current position of `buffer`.
// A range owns device content while an object over it has GPU writes not yet
// written back; only then are the guest bytes stale.
enum class GpuMemoryGdsSourceStatus : uint8_t
{
	// No GPU writer owns the range: the guest bytes are the source.
	GuestBytesCurrent,
	// One writable storage buffer, written only on the recording queue or by submissions the
	// recording awaits on the device, holds the range; those writes precede the copy.
	DeviceBuffer,
	// The recording owns the range in another form: submit and wait, then retry.
	ProcessorWriteBackRequired,
	// Another queue's incomplete submission owns the range: wait for it, then retry.
	SubmissionCompletionRequired,
	// A texture-type writer owns the range; no byte conversion is established.
	Unsupported,
};
struct GpuMemoryGdsSource
{
	GpuMemoryGdsSourceStatus status = GpuMemoryGdsSourceStatus::Unsupported;
	// DeviceBuffer: the backing, kept alive by a use recorded for the recording submission.
	const VulkanBuffer* buffer = nullptr;
	uint64_t            offset = 0;
	// SubmissionCompletionRequired: the submission to wait for.
	SubmissionId dependency;
	// The owning object's type for a refused or flushed range.
	GpuMemoryObjectType writer = GpuMemoryObjectType::Invalid;
};
[[nodiscard]] GpuMemoryGdsSource GpuMemoryAcquireGdsSource(GraphicContext* ctx, CommandBuffer* buffer, uint64_t vaddr, uint64_t size);
// Runs `task` when every submission is published, after its labels have fired.
// A discarded recording's task runs once a later submission on its queue completes.
void GpuMemoryDeferUntilSubmissionsComplete(std::vector<SubmissionId> submissions, std::function<void()> task);
// True when every submission has completed on its queue.
[[nodiscard]] bool GpuMemorySubmissionsComplete(const std::vector<SubmissionId>& submissions);
// Exception handling accepts only a page fault caused by an armed tracker
// protection. Known host/HLE writers use the explicit range notification.
bool GpuMemoryCheckAccessViolation(uint64_t vaddr, Core::VirtualMemory::ExceptionHandler::AccessViolationType access);
bool GpuMemoryNotifyHostWrite(uint64_t vaddr, uint64_t size);
bool GpuMemoryWatcherEnabled();

Vector<GpuMemoryObject> GpuMemoryFindObjects(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type, bool exact, bool only_first);
Vector<GpuMemoryObject> GpuMemoryFindObjects(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type,
                                             bool exact, bool only_first);
// Advances whenever an object enters or leaves GPU memory or gets a new backing;
// a lookup that found nothing stays a miss while it is unchanged.
[[nodiscard]] uint64_t GpuMemoryObjectGraphGeneration();
// Guest address range of one live image object in GPU memory (used by bindless heap sync).
struct GpuMemoryLiveImageRange
{
	uint64_t            vaddr = 0;
	uint64_t            size  = 0;
	GpuMemoryObjectType type  = GpuMemoryObjectType::Invalid;
};
void GpuMemoryListLiveImageRanges(std::vector<GpuMemoryLiveImageRange>* out);
// Records submission use on live image objects matching sorted_unique_ids; writes any missing ids to missing_ids.
void GpuMemoryRecordImageUsesForSubmission(CommandBuffer* buffer, const uint64_t* sorted_unique_ids, size_t count,
                                           std::vector<uint64_t>* missing_ids);
// The frame that lookups stamp as the last use of what they find.
[[nodiscard]] uint64_t GpuMemoryCurrentFrame();

// The cached reuses GpuMemoryCreateObject makes on this thread while a capture is open, so the same
// requests later in the same submission can repeat them without resolving their objects again.
struct GpuMemoryCachedUseCapture
{
	static constexpr int USES_MAX = 32;

	struct Use
	{
		int      heap_id            = -1;
		int      object_id          = -1;
		uint64_t logical_generation = 0;
		uint64_t check_hash         = 0;
		bool     read_only          = false;
	};

	Use uses[USES_MAX];
	int uses_num    = 0;
	int creates_num = 0;
	// The registry state the reuses were resolved against (see GpuMemoryEndCachedUseCapture).
	uint64_t graph_generation       = 0;
	uint64_t guest_bytes_generation = 0;
	uint64_t cache_removals         = 0;
	uint64_t frame                  = 0;

	// Every create while open was a cached reuse, and all of them fit.
	[[nodiscard]] bool AllCached() const { return uses_num == creates_num; }
};
// Opens a capture on this thread and records the registry state it starts from.
void GpuMemoryBeginCachedUseCapture(GpuMemoryCachedUseCapture* capture);
// Closes the capture; it stays usable only when every create was a cached reuse and the registry
// state did not change while it was open.
void GpuMemoryEndCachedUseCapture();
// Records the captured reuses again for `buffer` when no object entered or left a heap, no guest
// byte range changed and the materialization cache dropped no entry since the capture, and every
// object is still the live one of this submission. Otherwise records nothing and returns false.
[[nodiscard]] bool GpuMemoryRepeatCachedUses(uint64_t submit_id, CommandBuffer* buffer, const GpuMemoryCachedUseCapture& capture);
// Atomically finds matching objects and records the exact submission high-water
// before exposing their raw Vulkan handles to the caller.
Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(SubmissionId submission, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type,
                                                          bool exact, bool only_first);
Vector<GpuMemoryObject> GpuMemoryFindIntersectingObjectsForSubmission(SubmissionId submission, uint64_t vaddr, uint64_t size);
Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(SubmissionId submission, const uint64_t* vaddr, const uint64_t* size,
                                                          int vaddr_num, GpuMemoryObjectType type, bool exact, bool only_first);
Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type,
                                                          bool exact, bool only_first);
Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(CommandBuffer* buffer, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
                                                          GpuMemoryObjectType type, bool exact, bool only_first);
// Every object of the type whose range is exactly [vaddr, vaddr + size), recording the buffer's submission on each:
// a recycled range can hold several views of one type, each in its own format.
Vector<GpuMemoryObject> GpuMemoryFindEqualObjectsForSubmission(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type);
// Every object of the type with one of its ranges exactly [vaddr, vaddr + size), such as a
// depth-stencil object by its stencil plane, recording the buffer's submission on each.
Vector<GpuMemoryObject> GpuMemoryFindObjectsWithRangeForSubmission(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type);
bool                    GpuMemoryQueryOverlaps(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryOverlapSnapshot* out);
bool                    GpuMemoryQueryRangeProvenance(uint64_t vaddr, uint64_t size, GpuMemoryRangeProvenance* out);
// Marks the storage buffer exactly covering a depth target's HTILE as its metadata when the HTILE sits in another
// guest mapping than the depth plane, where object creation, which searches one mapping, cannot link the two.
void                    GpuMemoryLinkDepthMetaStorage(uint64_t depth_vaddr, uint64_t depth_size, uint64_t htile_addr, uint64_t htile_size);

struct GpuMemoryObjectDescription
{
	GpuMemoryObjectType type                         = GpuMemoryObjectType::Invalid;
	uint64_t            vaddr                        = 0;
	uint64_t            size                         = 0;
	uint64_t            params[GpuObject::PARAMS_MAX] = {};
};
// Describes the single-range object `obj` among the objects overlapping
// [vaddr, vaddr + size): its own guest range and its creation parameters.
bool GpuMemoryDescribeObject(uint64_t vaddr, uint64_t size, const void* obj, GpuMemoryObjectDescription* out);
// Which overlapping GPU objects a read-only snapshot accepts. Read-only buffers
// always qualify. IndexView also accepts writable storage buffers none of whose
// GPU writes is still unpublished, so the guest bytes are current, and the
// surfaces an IndexBuffer object is linked under. StorageView reads the bytes of
// a bound read-only storage view and accepts the surfaces a StorageBuffer object
// is linked under.
enum class GpuMemorySnapshotAdmission: uint8_t
{
	ReadOnlyOverlaps,
	IndexView,
	StorageView,
};
// Validates a bounded allocated range and classifies its cached GPU overlaps.
// Capture/compare additionally require dirty-page tracking and reject a read
// if a CPU/HLE writer changes the range during that transaction.
// Whether guest memory holds the current bytes of an allocated range: no live
// object over any of its pages may hold a GPU result the guest does not show.
[[nodiscard]] bool      GpuMemoryRangeHoldsGuestBytes(uint64_t vaddr, uint64_t size);
// True when no GPU object overlapping [vaddr, vaddr + size) holds an unpublished
// non-in-place write-back that would later overwrite a direct guest-address store.
[[nodiscard]] bool      GpuMemoryConfirmGuestStoreRange(uint64_t vaddr, uint64_t size, char* detail, size_t detail_size);
bool                    GpuMemoryCanSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size,
                                                            GpuMemorySnapshotAdmission admission = GpuMemorySnapshotAdmission::ReadOnlyOverlaps);
bool                    GpuMemoryCaptureSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, void* dst,
                                                                uint64_t* validation_ns = nullptr,
                                                                uint64_t* copy_ns       = nullptr,
                                                                GpuMemorySnapshotAdmission admission = GpuMemorySnapshotAdmission::ReadOnlyOverlaps);
// Validates the same immutable-snapshot contract and compares current guest
// bytes with an existing command-buffer-owned snapshot. A successful call
// reports eligibility separately from byte equality so changed content falls
// through to a fresh capture. Concurrent CPU/HLE writes fail closed.
bool                    GpuMemoryCompareSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, const void* snapshot,
                                                                bool* matches, uint64_t* validation_ns = nullptr,
                                                                uint64_t* compare_ns = nullptr,
                                                                GpuMemorySnapshotAdmission admission = GpuMemorySnapshotAdmission::ReadOnlyOverlaps);

inline bool GpuMemoryCanShareReadOnlyStorageViews(uint64_t existing_addr, uint64_t existing_size, bool existing_read_only,
                                                  uint64_t incoming_addr, uint64_t incoming_size, bool incoming_read_only)
{
	if (!existing_read_only || !incoming_read_only || existing_size == 0 || incoming_size == 0 ||
	    (existing_addr == incoming_addr && existing_size == incoming_size))
	{
		return false;
	}
	return incoming_addr >= existing_addr ? incoming_addr - existing_addr < existing_size : existing_addr - incoming_addr < incoming_size;
}

// Resources sharing a pooled block must not mix linear and optimal tiling
// (bufferImageGranularity), so each kind has its own blocks. DeviceAddress
// buffers are linear and need memory allocated with device addressing.
enum class VulkanMemoryResource
{
	Linear,
	Optimal,
	DeviceAddress,
};

bool VulkanAllocate(GraphicContext* ctx, VulkanMemory* mem, VulkanMemoryResource resource = VulkanMemoryResource::Linear);
// Frees the pooled blocks of ctx's device; call before destroying the device.
void VulkanMemoryPoolRelease(GraphicContext* ctx);
void VulkanAssignMemoryUniqueId(VulkanMemory* mem);
void VulkanFree(GraphicContext* ctx, VulkanMemory* mem);
void VulkanMapMemory(GraphicContext* ctx, VulkanMemory* mem, void** data);
void VulkanUnmapMemory(GraphicContext* ctx, VulkanMemory* mem);
void VulkanBindImageMemory(GraphicContext* ctx, VulkanImage* image, VulkanMemory* mem);
void VulkanBindBufferMemory(GraphicContext* ctx, VulkanBuffer* buffer, VulkanMemory* mem);

void GpuMemoryRegisterOwner(uint32_t* owner_handle, const char* name);
void GpuMemoryRegisterResource(uint32_t* resource_handle, uint32_t owner_handle, const void* memory, size_t size, const char* name,
                               uint32_t type, uint64_t user_data);
void GpuMemoryUnregisterAllResourcesForOwner(uint32_t owner_handle);
void GpuMemoryUnregisterOwnerAndResources(uint32_t owner_handle);
void GpuMemoryUnregisterResource(uint32_t resource_handle);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_OBJECTS_GPUMEMORY_H_ */
