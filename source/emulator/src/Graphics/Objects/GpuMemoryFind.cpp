#include "GpuMemoryInternal.h"

#include "Kyty/Core/Database.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Hashmap.h"
#include "Kyty/Core/MagicEnum.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/GpuDeferredDeletionQueue.h"
#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GpuMemoryMaterializationCache.h"
#include "Emulator/Graphics/GpuMemoryRangeQueryCache.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/Objects/DepthMeta.h"
#include "Emulator/Graphics/Objects/DepthStencilBuffer.h"
#include "Emulator/Graphics/Objects/GpuMemoryTransientBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/Texture.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>

#define XXH_INLINE_ALL
#include <xxhash/xxhash.h>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

Vector<GpuMemoryObject> GpuMemory::FindObjects(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type,
                                               bool exact, bool only_first, const SubmissionId* submission)
{
	KYTY_PROFILER_BLOCK("GpuMemory::FindObjects", profiler::colors::Green200);

	EXIT_IF(vaddr == nullptr || size == nullptr || vaddr_num > VADDR_BLOCKS_MAX || vaddr_num <= 0);

	Core::LockGuard lock(m_mutex);

	Vector<GpuMemoryObject> ret;

	int heap_id = GetHeapId(vaddr[0], size[0]);
	if (heap_id < 0)
	{
		return ret;
	}

	auto& heap = m_heaps[heap_id];

	if (exact)
	{
		int fast_id = -1;
		if (FindFast(heap_id, vaddr, size, vaddr_num, type, only_first, &fast_id))
		{
			auto& h = heap.objects[fast_id];
			EXIT_IF(h.free);
			if (submission != nullptr)
			{
				RecordUse(&h.info, *submission);
				h.info.use_last_frame = GpuMemoryAliasLookupUseFrame(m_current_frame, h.info.use_last_frame);
			}
			ret.Add(h.info.object);
		}
		return ret;
	}

	auto objects = FindBlocks(heap_id, vaddr, size, vaddr_num, only_first);

	for (const auto& obj: objects)
	{
		auto& h = heap.objects[obj.object_id];
		EXIT_IF(h.free);
		const bool same_base = (h.block.vaddr_num > 0 && h.block.vaddr[0] == vaddr[0]);
		if (h.info.object.type == type && GpuMemoryFindObjectsAcceptsRelation(obj.relation, exact, same_base))
		{
			if (submission != nullptr)
			{
				RecordUse(&h.info, *submission);
				h.info.use_last_frame = GpuMemoryAliasLookupUseFrame(m_current_frame, h.info.use_last_frame);
			}
			ret.Add(h.info.object);
		}
	}

	return ret;
}

Vector<GpuMemoryObject> GpuMemory::FindIntersectingObjects(uint64_t vaddr, uint64_t size, const SubmissionId& submission)
{
	Core::LockGuard lock(m_mutex);
	Vector<GpuMemoryObject> ret;
	std::vector<int> heaps;
	HeapsIntersecting(&vaddr, &size, 1, &heaps);
	for (const int heap_id: heaps)
	{
		auto& heap = m_heaps[heap_id];
		for (const auto& block: FindBlocks(heap_id, &vaddr, &size, 1))
		{
			auto& object = heap.objects[block.object_id];
			EXIT_IF(object.free);
			RecordUse(&object.info, submission);
			object.info.use_last_frame = GpuMemoryAliasLookupUseFrame(m_current_frame, object.info.use_last_frame);
			ret.Add(object.info.object);
		}
	}
	return ret;
}

Vector<GpuMemoryObject> GpuMemory::FindEqualObjects(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type, const SubmissionId& submission)
{
	Core::LockGuard lock(m_mutex);

	Vector<GpuMemoryObject> ret;

	const int heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return ret;
	}
	auto& heap = m_heaps[heap_id];
	for (int obj_id: heap.objects_map1->FindAll(vaddr))
	{
		auto& h = heap.objects[obj_id];
		EXIT_IF(h.free);
		if (h.info.object.type != type ||
		    GpuMemoryClassifyRangeSets(h.block.vaddr, h.block.size, h.block.vaddr_num, &vaddr, &size, 1, false) != OverlapType::Equals)
		{
			continue;
		}
		RecordUse(&h.info, submission);
		h.info.use_last_frame = GpuMemoryAliasLookupUseFrame(m_current_frame, h.info.use_last_frame);
		ret.Add(h.info.object);
	}
	return ret;
}

Vector<GpuMemoryObject> GpuMemory::FindObjectsWithRange(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type,
                                                        const SubmissionId& submission)
{
	Core::LockGuard lock(m_mutex);

	Vector<GpuMemoryObject> ret;

	const int heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return ret;
	}
	auto& heap = m_heaps[heap_id];
	for (const auto& block: FindBlocks(heap_id, &vaddr, &size, 1, false))
	{
		auto& h = heap.objects[block.object_id];
		EXIT_IF(h.free);
		if (h.info.object.type != type || !GpuMemoryBlockSetHasRange(h.block.vaddr, h.block.size, h.block.vaddr_num, vaddr, size))
		{
			continue;
		}
		RecordUse(&h.info, submission);
		h.info.use_last_frame = GpuMemoryAliasLookupUseFrame(m_current_frame, h.info.use_last_frame);
		ret.Add(h.info.object);
	}
	return ret;
}

bool GpuMemory::DescribeObject(uint64_t vaddr, uint64_t size, const void* obj, GpuMemoryObjectDescription* out)
{
	EXIT_IF(obj == nullptr || out == nullptr);

	Core::LockGuard lock(m_mutex);

	const int heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return false;
	}
	auto& heap = m_heaps[heap_id];
	for (const auto& block: FindBlocks(heap_id, &vaddr, &size, 1))
	{
		const auto& h = heap.objects[block.object_id];
		EXIT_IF(h.free);
		if (h.info.object.obj != obj)
		{
			continue;
		}
		if (h.block.vaddr_num != 1)
		{
			return false;
		}
		out->type  = h.info.object.type;
		out->vaddr = h.block.vaddr[0];
		out->size  = h.block.size[0];
		std::memcpy(out->params, h.info.params, sizeof(out->params));
		return true;
	}
	return false;
}

bool GpuMemory::QueryOverlaps(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryOverlapSnapshot* out)
{
	if (out == nullptr)
	{
		return false;
	}
	*out = GpuMemoryOverlapSnapshot {};

	if (vaddr == nullptr || size == nullptr || vaddr_num <= 0 || vaddr_num > VADDR_BLOCKS_MAX)
	{
		return false;
	}
	for (int i = 0; i < vaddr_num; i++)
	{
		if (size[i] == 0 || vaddr[i] > UINT64_MAX - (size[i] - 1))
		{
			return false;
		}
	}

	Core::LockGuard lock(m_mutex);
	const auto query = GpuMemoryRangeQueryKey::Create(vaddr, size, vaddr_num, false);
	return QueryOverlapsLocked(vaddr, size, vaddr_num, query, out);
}

bool GpuMemory::QueryRangeProvenance(uint64_t vaddr, uint64_t size, GpuMemoryRangeProvenance* out)
{
	if (out == nullptr)
	{
		return false;
	}
	*out = GpuMemoryRangeProvenance {};
	if (vaddr == 0 || size == 0 || vaddr > UINT64_MAX - (size - 1u))
	{
		return false;
	}

	Core::LockGuard lock(m_mutex);
	const int       heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return false;
	}
	const auto& heap = m_heaps[heap_id];
	// The exact overlap set, as every other range query sees it. Only the
	// returned entries are bounded; a bucket walk capped by candidates would
	// report truncation for large surfaces whose edge buckets hold many
	// unrelated small objects.
	for (const auto& block: FindBlocks(heap_id, &vaddr, &size, 1, false))
	{
		if (out->total_count != UINT32_MAX)
		{
			out->total_count++;
		}
		if (out->entry_count == GpuMemoryRangeProvenance::ENTRIES_MAX)
		{
			out->truncated = true;
			continue;
		}
		const auto& stored = heap.objects[block.object_id];
		EXIT_IF(stored.free);
		const auto& info  = stored.info;
		auto&       entry = out->entries[out->entry_count++];
		entry.type                  = info.object.type;
		entry.relation              = block.relation;
		entry.heap_id               = heap_id;
		entry.object_id             = block.object_id;
		entry.logical_generation    = info.logical_generation;
		entry.backing_generation    = info.backing_generation;
		entry.content_sequence      = info.content_sequence;
		entry.content_origin        = info.content_origin;
		entry.submit_id             = info.submit_id;
		entry.cpu_update_time       = info.cpu_update_time;
		entry.gpu_update_time       = info.gpu_update_time;
		entry.read_only             = info.read_only;
		entry.in_use                = info.in_use;
		entry.write_back_capable    = info.write_back_func != nullptr && !info.read_only;
		entry.dependencies_complete = m_deferred_deletions.AreDependenciesComplete(info.submission_uses.Dependencies());
		entry.check_hash            = info.check_hash;
		entry.dirty_registered      = info.dirty_registered;
		entry.depth_meta_bound      = info.depth_meta_bound;
		entry.storage_depth_view = info.object.type == GpuMemoryObjectType::Texture && info.params[TextureObject::PARAM_DEPTH_VIEW] != 0u &&
		                           info.params[TextureObject::PARAM_SKIP_GUEST_UPLOAD] != 0u;
	}
	return true;
}

bool GpuMemory::QueryOverlapsLocked(const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
	                                const GpuMemoryRangeQueryKey& query, GpuMemoryOverlapSnapshot* out)
{
	*out = GpuMemoryOverlapSnapshot {};
	if (m_overlap_snapshot_cache.Lookup(query, out))
	{
		return true;
	}

	std::vector<int> heap_ids;
	HeapsIntersecting(vaddr, size, vaddr_num, &heap_ids);
	if (heap_ids.empty())
	{
		m_overlap_snapshot_cache.Store(query, *out);
		return true;
	}

	for (const int heap_id: heap_ids)
	{
		const auto& heap    = m_heaps[heap_id];
		const auto  objects = FindBlocks(static_cast<int>(heap_id), vaddr, size, vaddr_num);
		for (const auto& object: objects)
		{
			const auto& stored = heap.objects[object.object_id];
			EXIT_IF(stored.free);

			out->total_count++;
			if (object.relation == GpuMemoryOverlapType::Equals)
			{
				out->exact_count++;
			}

			GpuMemoryOverlapEntry* entry = nullptr;
			for (uint32_t i = 0; i < out->entry_count; i++)
			{
				if (out->entries[i].type == stored.info.object.type && out->entries[i].relation == object.relation)
				{
					entry = &out->entries[i];
					break;
				}
			}
			if (entry == nullptr)
			{
				if (out->entry_count == GpuMemoryOverlapSnapshot::ENTRIES_MAX)
				{
					out->truncated = true;
					continue;
				}
				entry                = &out->entries[out->entry_count++];
				entry->type          = stored.info.object.type;
				entry->relation      = object.relation;
				entry->exact         = object.relation == GpuMemoryOverlapType::Equals;
				entry->all_read_only = true;
			}
			entry->all_read_only = entry->all_read_only && stored.info.read_only;
			entry->count++;
		}
	}

	m_overlap_snapshot_cache.Store(query, *out);
	return true;
}

bool GpuMemory::RangeHoldsGuestBytes(uint64_t vaddr, uint64_t size)
{
	if (size == 0 || vaddr > UINT64_MAX - (size - 1u))
	{
		return false;
	}
	// Draws check thousands of ranges a frame inside a few allocations. A window
	// proven allocated and free of host results stays proven until the
	// generation moves; a range answered from it orders before that change.
	struct Window
	{
		const GpuMemory* owner      = nullptr;
		uint64_t         generation = UINT64_MAX;
		uint64_t         begin      = 0;
		uint64_t         end        = 0;
	};
	constexpr uint64_t                            kWindowBytes = 1024u * 1024u;
	constexpr uint64_t                            kWindows     = 256u;
	thread_local std::array<Window, kWindows>* const windows   = new std::array<Window, kWindows>;
	auto&          window     = (*windows)[(vaddr / kWindowBytes) % kWindows];
	const uint64_t generation = m_guest_bytes_generation.load(std::memory_order_acquire);
	if (window.owner == this && window.generation == generation && vaddr >= window.begin && vaddr < window.end &&
	    size <= window.end - vaddr)
	{
		return true;
	}
	Core::LockGuard lock(m_mutex);
	if (ValidateAllocatedRangeLocked(vaddr, size) != GpuMemoryRangeValidationStatus::Valid)
	{
		return false;
	}
	if (m_host_result_pages.Any(vaddr, size))
	{
		const int heap_id = GetHeapId(vaddr, size);
		if (heap_id < 0)
		{
			return false;
		}
		for (const auto& found: FindBlocks(heap_id, &vaddr, &size, 1))
		{
			const auto& object = m_heaps[heap_id].objects[found.object_id];
			if (object.free || !object.host_result_counted)
			{
				continue;
			}
			if (object.info.object.type == GpuMemoryObjectType::StorageBuffer && object.info.object.obj != nullptr &&
			    static_cast<const StorageVulkanBuffer*>(object.info.object.obj)->guest_in_place)
			{
				continue;
			}
			return false;
		}
	}
	const uint64_t stable = m_guest_bytes_generation.load(std::memory_order_relaxed);
	const auto     after  = std::upper_bound(m_heap_index.begin(), m_heap_index.end(), vaddr,
	                                         [](uint64_t value, const HeapSpan& span) { return value < span.begin; });
	if ((stable & 1u) != 0u || after == m_heap_index.begin())
	{
		return true;
	}
	const auto&    span  = *std::prev(after);
	const uint64_t align = vaddr - vaddr % kWindowBytes;
	const uint64_t begin = std::max(span.begin, align);
	const uint64_t end   = std::min(span.end, align > UINT64_MAX - kWindowBytes ? UINT64_MAX : align + kWindowBytes);
	if (begin < end && !m_host_result_pages.Any(begin, end - begin))
	{
		window = {this, stable, begin, end};
	}
	return true;
}

bool GpuMemory::ConfirmGuestStoreRange(uint64_t vaddr, uint64_t size, char* detail, size_t detail_size)
{
	if (detail != nullptr && detail_size > 0u)
	{
		detail[0] = '\0';
	}
	if (size == 0 || vaddr > UINT64_MAX - (size - 1u))
	{
		return false;
	}
	Core::LockGuard lock(m_mutex);
	if (ValidateAllocatedRangeLocked(vaddr, size) != GpuMemoryRangeValidationStatus::Valid)
	{
		if (detail != nullptr && detail_size > 0u)
		{
			std::snprintf(detail, detail_size, "unallocated");
		}
		return false;
	}
	if (!m_host_result_pages.Any(vaddr, size))
	{
		return true;
	}
	const int heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return false;
	}
	for (const auto& found: FindBlocks(heap_id, &vaddr, &size, 1))
	{
		const auto& object = m_heaps[heap_id].objects[found.object_id];
		if (object.free || !object.host_result_counted)
		{
			continue;
		}
		// Only an in-use writable object with a write-back function can later copy
		// device contents over guest memory; read-only and GPU-owned objects never
		// write back, and the dirty-page notification that follows invalidates them.
		if (object.info.read_only || !object.info.in_use || object.info.write_back_func == nullptr)
		{
			continue;
		}
		if (object.info.object.type == GpuMemoryObjectType::StorageBuffer && object.info.object.obj != nullptr &&
		    static_cast<const StorageVulkanBuffer*>(object.info.object.obj)->guest_in_place)
		{
			continue;
		}
		if (detail != nullptr && detail_size > 0u)
		{
			std::snprintf(detail, detail_size, "type=%u ro=%u in_use=%u obj=[0x%012" PRIx64 ",+0x%" PRIx64 ")",
			              static_cast<unsigned>(object.info.object.type), object.info.read_only ? 1u : 0u,
			              object.info.in_use ? 1u : 0u, object.block.vaddr[0], object.block.size[0]);
		}
		return false;
	}
	return true;
}

bool GpuMemory::CanSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, GpuMemorySnapshotAdmission admission)
{
	if (!GpuMemoryCanUseTransientReadOnlyBuffer(true, size, true, true) || vaddr > UINT64_MAX - (size - 1u))
	{
		return false;
	}

	const auto      query = GpuMemoryRangeQueryKey::Create(&vaddr, &size, 1, false);
	Core::LockGuard lock(m_mutex);
	if (ValidateAllocatedRangeLocked(vaddr, size) != GpuMemoryRangeValidationStatus::Valid)
	{
		return false;
	}
	return TransientReadOnlyOverlapsAllowedLocked(vaddr, size, query, admission);
}

// The overlap snapshot is cached by range; whether a writable storage object has
// unpublished GPU writes changes with every binding, so it is checked only when
// the read-only classification alone refuses the range.
bool GpuMemory::TransientReadOnlyOverlapsAllowedLocked(uint64_t vaddr, uint64_t size, const GpuMemoryRangeQueryKey& query,
                                                       GpuMemorySnapshotAdmission admission)
{
	GpuMemoryOverlapSnapshot        queried {};
	const GpuMemoryOverlapSnapshot* overlaps = m_overlap_snapshot_cache.BorrowLookup(query);
	if (overlaps == nullptr)
	{
		if (!QueryOverlapsLocked(&vaddr, &size, 1, query, &queried))
		{
			return false;
		}
		overlaps = &queried;
	}
	if (GpuMemoryOverlapsAllowTransientReadOnlyBuffer(*overlaps, false, admission))
	{
		return true;
	}
	return admission == GpuMemorySnapshotAdmission::IndexView && GpuMemoryOverlapsAllowTransientReadOnlyBuffer(*overlaps, true, admission) &&
	       !WritableStorageOverlapsLocked(vaddr, size);
}

bool GpuMemory::WritableStorageOverlapsLocked(uint64_t vaddr, uint64_t size)
{
	const int heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return true;
	}
	for (const auto& found: FindBlocks(heap_id, &vaddr, &size, 1))
	{
		const auto& object = m_heaps[heap_id].objects[found.object_id];
		// Writable storage still in use holds GPU writes the guest bytes do not show yet.
		if (!object.free && object.info.object.type == GpuMemoryObjectType::StorageBuffer && object.info.in_use &&
		    !object.info.read_only)
		{
			return true;
		}
	}
	return false;
}

bool GpuMemory::CaptureSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, void* dst, uint64_t* validation_ns, uint64_t* copy_ns,
                                              GpuMemorySnapshotAdmission admission)
{
	const auto validation_start  = DebugStatsClock::now();
	const auto finish_validation = [&]()
	{
		if (validation_ns != nullptr)
		{
			*validation_ns = static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - validation_start).count());
		}
	};
	if (copy_ns != nullptr)
	{
		*copy_ns = 0u;
	}
	if (dst == nullptr || !GpuMemoryCanUseTransientReadOnlyBuffer(true, size, true, true) || vaddr > UINT64_MAX - (size - 1u))
	{
		finish_validation();
		return false;
	}

	const auto      query = GpuMemoryRangeQueryKey::Create(&vaddr, &size, 1, false);
	Core::LockGuard backing_lock(m_backing_mutation_mutex);
	Core::LockGuard lock(m_mutex);
	if (ValidateAllocatedRangeLocked(vaddr, size) != GpuMemoryRangeValidationStatus::Valid)
	{
		finish_validation();
		return false;
	}
	if (!TransientReadOnlyOverlapsAllowedLocked(vaddr, size, query, admission))
	{
		finish_validation();
		return false;
	}
	finish_validation();
	const auto copy_start = DebugStatsClock::now();
	// A copy that a second pass reads back unchanged is a consistent snapshot
	// unless a store restored a byte's old value in between: every byte held
	// its value from the end of the copy to the start of the check. This costs
	// a second pass over a small buffer instead of arming page protection (two
	// mprotect calls and a TLB shootdown per draw-time snapshot).
	std::memcpy(dst, reinterpret_cast<const void*>(vaddr), static_cast<size_t>(size));
	const bool stable_copy = std::memcmp(dst, reinterpret_cast<const void*>(vaddr), static_cast<size_t>(size)) == 0;
	if (copy_ns != nullptr)
	{
		*copy_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - copy_start).count());
	}
	return stable_copy;
}

bool GpuMemory::CompareSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, const void* snapshot, bool* matches,
	                                          uint64_t* validation_ns, uint64_t* compare_ns, GpuMemorySnapshotAdmission admission)
{
	const auto validation_start  = DebugStatsClock::now();
	const auto finish_validation = [&]()
	{
		if (validation_ns != nullptr)
		{
			*validation_ns = static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - validation_start).count());
		}
	};
	if (matches == nullptr)
	{
		return false;
	}
	*matches = false;
	if (validation_ns != nullptr)
	{
		*validation_ns = 0u;
	}
	if (compare_ns != nullptr)
	{
		*compare_ns = 0u;
	}
	if (snapshot == nullptr || !GpuMemoryCanUseTransientReadOnlyBuffer(true, size, true, true) ||
	    vaddr > UINT64_MAX - (size - 1u))
	{
		finish_validation();
		return false;
	}

	const auto      query = GpuMemoryRangeQueryKey::Create(&vaddr, &size, 1, false);
	Core::LockGuard backing_lock(m_backing_mutation_mutex);
	Core::LockGuard lock(m_mutex);
	if (ValidateAllocatedRangeLocked(vaddr, size) != GpuMemoryRangeValidationStatus::Valid)
	{
		finish_validation();
		return false;
	}
	if (!TransientReadOnlyOverlapsAllowedLocked(vaddr, size, query, admission))
	{
		finish_validation();
		return false;
	}
	// The validation end is the compare start: one clock read for both.
	const auto compare_start = DebugStatsClock::now();
	if (validation_ns != nullptr)
	{
		*validation_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(compare_start - validation_start).count());
	}
	// No page protection: a CPU store racing this comparison can make it match
	// a state memory never held at one instant, the same race the console GPU
	// has when the guest writes a buffer a pending draw reads. Guests order
	// such stores with labels, which complete before the draw is recorded.
	*matches = std::memcmp(reinterpret_cast<const void*>(vaddr), snapshot, static_cast<size_t>(size)) == 0;
	if (compare_ns != nullptr)
	{
		*compare_ns =
		    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - compare_start).count());
	}
	return true;
}

void GpuMemory::ResetHash(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type)
{
	EXIT_IF(type == GpuMemoryObjectType::Invalid);
	EXIT_IF(vaddr == nullptr || size == nullptr || vaddr_num > VADDR_BLOCKS_MAX || vaddr_num <= 0);

	Core::LockGuard backing_lock(m_backing_mutation_mutex);
	Core::LockGuard lock(m_mutex);

	const auto writer = GpuMemoryMaterializationWriter::Create(static_cast<uint32_t>(type), vaddr, size, vaddr_num);
	for (int vi = 0; vi < vaddr_num; vi++)
	{
		m_materialization_cache.InvalidateRange(vaddr[vi], size[vi], writer);
	}

	const ResetHashFind* found   = FindResetHashTarget(vaddr, size, vaddr_num, type);
	int                  heap_id = found != nullptr ? found->heap_id : GetHeapId(vaddr[0], size[0]);

	if (heap_id < 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: heap_id < 0 condition ignored (continuing)\n"); }

	auto& heap = m_heaps[heap_id];

	uint64_t new_hash = 0;

	int fast_id = found != nullptr ? found->object_id : -1;
	if (found != nullptr || FindFast(heap_id, vaddr, size, vaddr_num, type, false, &fast_id))
	{
		if (found == nullptr)
		{
			RememberResetHashTarget(vaddr, size, vaddr_num, type, heap_id, fast_id);
		}
		auto& h = heap.objects[fast_id];
		EXIT_IF(h.free);
		auto& o = h.info;

		if (h.scenario == GpuMemoryScenario::Common)
		{
			for (int vi = 0; vi < vaddr_num; vi++)
			{
				KYTY_LOG_DEBUG("ResetHash: type = %s, vaddr = 0x%016" PRIx64 ", size = 0x%016" PRIx64 ", old_hash = 0x%016" PRIx64
				       ", new_hash = 0x%016" PRIx64 "\n",
				       Core::EnumName(o.object.type).C_Str(), vaddr[vi], size[vi], o.hash[vi], new_hash);
			}
			o.gpu_update_time   = GpuMemoryGetCurrentTime();
			o.device_write_time = o.gpu_update_time;

			return;
		}
	}

	auto object_ids = FindBlocks(heap_id, vaddr, size, vaddr_num);

	if (!object_ids.IsEmpty())
	{
		for (const auto& obj: object_ids)
		{
			auto& h = heap.objects[obj.object_id];
			EXIT_IF(h.free);

			auto& o = h.info;
			if (o.object.type == type)
			{
				if (obj.relation != OverlapType::Equals) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: obj.relation != OverlapType::Equals condition ignored (continuing)\n"); }

				for (int vi = 0; vi < vaddr_num; vi++)
				{
					KYTY_LOG_DEBUG("ResetHash: type = %s, vaddr = 0x%016" PRIx64 ", size = 0x%016" PRIx64 ", old_hash = 0x%016" PRIx64
					       ", new_hash = 0x%016" PRIx64 "\n",
					       Core::EnumName(o.object.type).C_Str(), vaddr[vi], size[vi], o.hash[vi], new_hash);
				}
				o.gpu_update_time   = GpuMemoryGetCurrentTime();
				o.device_write_time = o.gpu_update_time;
			}
		}
	}
}

void GpuMemory::ResetPlaneHash(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type)
{
	EXIT_IF(type == GpuMemoryObjectType::Invalid);
	EXIT_IF(size == 0 || vaddr > UINT64_MAX - size);

	Core::LockGuard backing_lock(m_backing_mutation_mutex);
	Core::LockGuard lock(m_mutex);

	m_materialization_cache.InvalidateRange(vaddr, size);
	const int heap_id = GetHeapId(vaddr, size);
	if (heap_id < 0)
	{
		return;
	}
	auto& heap = m_heaps[heap_id];
	for (const auto& block: FindBlocks(heap_id, &vaddr, &size, 1, false))
	{
		auto& h = heap.objects[block.object_id];
		EXIT_IF(h.free);
		if (h.info.object.type != type || !GpuMemoryBlockSetHasRange(h.block.vaddr, h.block.size, h.block.vaddr_num, vaddr, size))
		{
			continue;
		}
		h.info.gpu_update_time   = GpuMemoryGetCurrentTime();
		h.info.device_write_time = h.info.gpu_update_time;
	}
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
bool GpuMemory::FindFast(int heap_id, const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type, bool only_first,
                         int* id)
{
	KYTY_PROFILER_BLOCK("GpuMemory::FindFast", profiler::colors::Green200);

	auto& heap = m_heaps[heap_id];

	EXIT_IF(id == nullptr);

	for (int vi = 0; vi < vaddr_num; vi++)
	{
		for (int obj_id: heap.objects_map1->FindAll(vaddr[vi]))
		{
			auto& b = heap.objects[obj_id];
			EXIT_IF(b.free);
			if (b.info.object.type == type && GpuMemoryClassifyRangeSets(b.block.vaddr, b.block.size, b.block.vaddr_num, vaddr, size,
			                                                             vaddr_num, only_first) == OverlapType::Equals)
			{
				*id = obj_id;
				return true;
			}
		}
	}

	return false;
}

// A remembered find stays the FindFast answer while no block entered or left a heap
// and the heap index is unchanged.
const GpuMemory::ResetHashFind* GpuMemory::FindResetHashTarget(const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
                                                               GpuMemoryObjectType type) const
{
	const uint64_t graph_generation = m_object_graph_generation.load(std::memory_order_acquire);
	const uint64_t heap_generation  = m_guest_bytes_generation.load(std::memory_order_acquire);
	for (const auto& find: m_reset_hash_finds)
	{
		if (find.vaddr_num != vaddr_num || find.type != type || find.graph_generation != graph_generation ||
		    find.heap_generation != heap_generation || !std::equal(vaddr, vaddr + vaddr_num, find.vaddr) ||
		    !std::equal(size, size + vaddr_num, find.size))
		{
			continue;
		}
		return &find;
	}
	return nullptr;
}

void GpuMemory::RememberResetHashTarget(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type, int heap_id,
                                        int object_id)
{
	auto& find             = m_reset_hash_finds[m_reset_hash_find_next];
	m_reset_hash_find_next = (m_reset_hash_find_next + 1u) % RESET_HASH_FINDS;
	std::copy(vaddr, vaddr + vaddr_num, find.vaddr);
	std::copy(size, size + vaddr_num, find.size);
	find.vaddr_num        = vaddr_num;
	find.type             = type;
	find.heap_id          = heap_id;
	find.object_id        = object_id;
	find.graph_generation = m_object_graph_generation.load(std::memory_order_acquire);
	find.heap_generation  = m_guest_bytes_generation.load(std::memory_order_acquire);
}

Vector<GpuMemory::OverlappedBlock> GpuMemory::FindBlocks(int heap_id, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
                                                         bool only_first)
{
	KYTY_PROFILER_BLOCK("GpuMemory::FindBlocks", profiler::colors::Green100);

	auto& heap = m_heaps[heap_id];

	EXIT_IF(vaddr_num <= 0 || vaddr_num > VADDR_BLOCKS_MAX);
	EXIT_IF(vaddr == nullptr || size == nullptr);
	EXIT_IF(only_first && vaddr_num != 1);

	if (heap.overlap_cache == nullptr)
	{
		heap.overlap_cache = new OverlapQueryCache;
	}
	heap.overlap_cache->Reserve(heap.objects.Size());
	for (int i = 0; i < vaddr_num; ++i)
	{
		// An empty range cannot overlap a GPU object and must not enter the
		// range-query cache, whose keys intentionally reject zero-sized spans.
		if (size[i] == 0)
		{
			return {};
		}
	}
	const auto query = GpuMemoryRangeQueryKey::Create(vaddr, size, vaddr_num, only_first);
	EXIT_IF(!query.Valid());
	if (const auto* cached = heap.overlap_cache->BorrowLookup(query))
	{
		return *cached;
	}

	// Declared after the cache hit, which shares the cached array: a Vector allocates even empty.
	Vector<GpuMemory::OverlappedBlock> ret;
	auto&                              candidates = m_find_blocks_candidates;
	heap.objects_map2->FindAll(vaddr, size, vaddr_num, &candidates);
	if (!candidates.IsEmpty())
	{
		ret.Expand(candidates.Size());
	}
	for (int index: candidates)
	{
		const auto& object = heap.objects[index];
		if (object.free)
		{
			continue;
		}
		const auto relation =
		    GpuMemoryClassifyRangeSets(object.block.vaddr, object.block.size, object.block.vaddr_num, vaddr, size, vaddr_num, only_first);
		if (relation != OverlapType::None)
		{
			ret.Add({relation, index});
		}
	}

	{
		KYTY_PROFILER_BLOCK("sort");
		ret.Sort([](auto& b1, auto& b2) { return b1.object_id < b2.object_id; });
	}
	heap.overlap_cache->Store(query, ret);

	return ret;
}

GpuMemory::Block GpuMemory::CreateBlock(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, int heap_id, int obj_id)
{
	EXIT_IF(vaddr_num > VADDR_BLOCKS_MAX);
	EXIT_IF(vaddr == nullptr || size == nullptr);

	auto& heap = m_heaps[heap_id];
	m_object_graph_generation.fetch_add(1, std::memory_order_release);

	Block nb {};
	nb.vaddr_num = vaddr_num;
	for (int vi = 0; vi < vaddr_num; vi++)
	{
		m_materialization_cache.InvalidateRange(vaddr[vi], size[vi]);
		m_overlap_snapshot_cache.InvalidateRange(vaddr[vi], size[vi]);
		if (heap.overlap_cache != nullptr)
		{
			heap.overlap_cache->InvalidateRange(vaddr[vi], size[vi]);
		}
		nb.vaddr[vi] = vaddr[vi];
		nb.size[vi]  = size[vi];
		heap.objects_size += size[vi];
		heap.objects_map1->Insert(vaddr[vi], obj_id);
		heap.objects_map2->Insert(vaddr[vi], size[vi], obj_id);
	}
	return nb;
}

void GpuMemory::SetHostResultPagesCounted(Object* object, bool counted)
{
	if (object->host_result_counted == counted)
	{
		return;
	}
	object->host_result_counted = counted;
	m_guest_bytes_generation.fetch_add(1, std::memory_order_acq_rel);
	for (int vi = 0; vi < object->block.vaddr_num; vi++)
	{
		if (counted)
		{
			m_host_result_pages.Add(object->block.vaddr[vi], object->block.size[vi]);
		} else
		{
			m_host_result_pages.Remove(object->block.vaddr[vi], object->block.size[vi]);
		}
	}
	m_guest_bytes_generation.fetch_add(1, std::memory_order_release);
}

void GpuMemory::DeleteBlock(Block* b, int heap_id, int obj_id)
{
	auto& heap = m_heaps[heap_id];
	m_object_graph_generation.fetch_add(1, std::memory_order_release);

	for (int vi = 0; vi < b->vaddr_num; vi++)
	{
		m_materialization_cache.InvalidateRange(b->vaddr[vi], b->size[vi]);
		m_overlap_snapshot_cache.InvalidateRange(b->vaddr[vi], b->size[vi]);
		if (heap.overlap_cache != nullptr)
		{
			heap.overlap_cache->InvalidateRange(b->vaddr[vi], b->size[vi]);
		}
		heap.objects_size -= b->size[vi];
		heap.objects_map1->Erase(b->vaddr[vi], obj_id);
		heap.objects_map2->Erase(b->vaddr[vi], b->size[vi], obj_id);
	}
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
