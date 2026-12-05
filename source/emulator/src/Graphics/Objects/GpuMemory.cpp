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
#include "Emulator/Graphics/GuestDeviceAddress.h"
#include "Emulator/Graphics/Objects/DepthMeta.h"
#include "Emulator/Graphics/Objects/DepthStencilBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/GuestMemory.h"
#include "Emulator/Profiler.h"
#include "Emulator/Log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <set>
#include <vector>

#define XXH_INLINE_ALL
#include <xxhash/xxhash.h>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

GpuMemory*    g_gpu_memory    = nullptr;
GpuResources* g_gpu_resources = nullptr;

uint64_t GpuMemory::NextContentSequence()
{
	EXIT_IF(m_content_sequence == UINT64_MAX);
	return ++m_content_sequence;
}

namespace {

enum class GuestSpanStatus : uint8_t
{
	Readable,
	Unmapped,
	Incomplete,
	NotReadable,
};

const char* GuestSpanStatusName(GuestSpanStatus status)
{
	switch (status)
	{
		case GuestSpanStatus::Unmapped: return "unmapped";
		case GuestSpanStatus::Incomplete: return "incompletely mapped";
		case GuestSpanStatus::NotReadable: return "non-CPU-readable";
		case GuestSpanStatus::Readable: break;
	}
	return "readable";
}

// Validates the single run that starts at cursor. The mapped record and the
// protection record must both contain cursor; the run ends at the nearer of
// their exclusive ends or at end. On success *next is always beyond cursor.
GuestSpanStatus GpuMemoryGuestSpanStep(const Emulator::GuestMemory::Port& guest_memory, uint64_t cursor, uint64_t end, uint64_t* next)
{
	// Asking for one byte returns the record that contains cursor, not one that spans the whole request.
	Emulator::GuestMemory::MappedRange mapped {};
	if (!guest_memory.QueryMappedRange(cursor, 1, &mapped) || mapped.kind == Emulator::GuestMemory::MappedRangeKind::None)
	{
		return GuestSpanStatus::Unmapped;
	}
	const bool kind_ok = mapped.kind == Emulator::GuestMemory::MappedRangeKind::Physical ||
	                     mapped.kind == Emulator::GuestMemory::MappedRangeKind::Flexible;
	if (!kind_ok || mapped.base == 0 || mapped.size == 0 || cursor < mapped.base || cursor - mapped.base >= mapped.size ||
	    mapped.size > UINT64_MAX - mapped.base)
	{
		return GuestSpanStatus::Incomplete;
	}

	void* protection_start = nullptr;
	void* protection_end   = nullptr;
	int   protection       = 0;
	if (guest_memory.QueryProtection(reinterpret_cast<void*>(cursor), &protection_start, &protection_end, &protection) != 0)
	{
		return GuestSpanStatus::NotReadable;
	}
	// QueryProtection reports an inclusive end; an end at UINT64_MAX has no exclusive form.
	const uint64_t start = reinterpret_cast<uint64_t>(protection_start);
	const uint64_t last  = reinterpret_cast<uint64_t>(protection_end);
	if (protection_start == nullptr || protection_end == nullptr || start > cursor || last < cursor || last == UINT64_MAX)
	{
		return GuestSpanStatus::Incomplete;
	}
	if ((protection & 0x3) == 0)
	{
		return GuestSpanStatus::NotReadable;
	}

	const uint64_t bound = std::min(std::min(end, mapped.base + mapped.size), last + 1);
	if (bound <= cursor)
	{
		return GuestSpanStatus::Incomplete;
	}
	*next = bound;
	return GuestSpanStatus::Readable;
}

// Every byte of [addr, addr + size) must lie in a CPU-readable guest segment
// before the range may be hashed. Adjacent segments join; a hole stops the walk.
GuestSpanStatus GpuMemoryValidateCpuReadableSpan(const Emulator::GuestMemory::Port& guest_memory, uint64_t addr, uint64_t size)
{
	if (size > UINT64_MAX - addr)
	{
		return GuestSpanStatus::Incomplete;
	}
	const uint64_t end = addr + size;
	for (uint64_t cursor = addr; cursor < end;)
	{
		uint64_t next     = cursor;
		const auto status = GpuMemoryGuestSpanStep(guest_memory, cursor, end, &next);
		if (status != GuestSpanStatus::Readable)
		{
			return status;
		}
		cursor = next;
	}
	return GuestSpanStatus::Readable;
}

} // namespace

uint64_t GpuMemoryCalcHash(GpuMemoryObjectType type, const uint8_t* buf, uint64_t size)
{
	KYTY_PROFILER_FUNCTION();

	if (size == 0 || buf == nullptr)
	{
		return 0;
	}
	// GPU-only guest mappings are not host-readable; hashing them faults. Once
	// the guest-memory boundary is installed, every GpuMemory range must resolve
	// through it. Unit tests construct host-only fixtures before that boundary is
	// installed and retain the historical direct-hash path.
	{
		auto&                              guest_memory = Emulator::GuestMemory::GetPort();
		const uint64_t                     addr = reinterpret_cast<uint64_t>(buf);
		// Guest malloc memory served from the host heap (no application heap yet) is
		// host-readable and not a guest mapping; its content must still be hashed or
		// buffers the title rewrites every frame never look changed.
		if (guest_memory.IsInstalled() && !GpuMemoryIsHostGuestMallocRange(addr, size))
		{
			const auto status = GpuMemoryValidateCpuReadableSpan(guest_memory, addr, size);
			if (status != GuestSpanStatus::Readable)
			{
				KYTY_LOG_LIMIT(Log::Level::Warn, 8,
				               "WARNING: GpuMemoryCalcHash skipping %s guest range type=%u buf=0x%012" PRIx64 " size=0x%012" PRIx64 "\n",
				               GuestSpanStatusName(status), static_cast<unsigned>(type), addr, size);
				return 0;
			}
		}
	}
	const auto start   = DebugStatsClock::now();
	const auto result  = XXH3_64bits(buf, size);
	const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - start).count();
	DebugStatsRecordGpuMemoryHash(GpuMemoryStatsTypeIndex(type), size, static_cast<uint64_t>(elapsed));
	DebugStatsGpuMemoryCreateTrace::AddCurrentPhase(DebugStatsGpuMemoryCreatePhase::Hash, static_cast<uint64_t>(elapsed), size);
	return result;
}

uint64_t GpuMemoryGetCurrentTime()
{
	static std::atomic_uint64_t t(0);
	return ++t;
}

void GpuMemory::SetAllocatedRange(uint64_t vaddr, uint64_t size)
{
	EXIT_IF(size == 0);

	Core::LockGuard backing_lock(m_backing_mutation_mutex);
	if (IsAllocated(vaddr, size)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: IsAllocated(vaddr, size) condition ignored (continuing)\n"); }

	Core::LockGuard lock(m_mutex);

	Heap h;
	h.range.vaddr   = vaddr;
	h.range.size    = size;
	h.objects_map1  = new GpuMap1;
	h.objects_map2  = new GpuMap2;
	// The overlap query cache is created by the first query and sized to the
	// heap's objects: a title can register over 12,000 heaps.

	m_heaps.Add(h);
	if (!InsertDisjointHeapSpan(static_cast<int>(m_heaps.Size()) - 1))
	{
		RebuildHeapIndex();
	}
	m_allocated_prefix_cache.Invalidate();
	m_overlap_snapshot_cache.Invalidate();
}

bool GpuMemory::IsAllocated(uint64_t vaddr, uint64_t size)
{
	if (size == 0)
	{
		return false;
	}

	Core::LockGuard lock(m_mutex);

	return (GetHeapId(vaddr, size) >= 0);
}

GpuMemoryRangeValidationStatus GpuMemory::ValidateAllocatedRange(uint64_t vaddr, uint64_t size)
{
	if (size == 0 || vaddr > UINT64_MAX - (size - 1u))
	{
		return GpuMemoryRangeValidationStatus::InvalidArgument;
	}

	Core::LockGuard lock(m_mutex);
	return ValidateAllocatedRangeLocked(vaddr, size);
}

GpuMemoryRangeValidationStatus GpuMemory::ValidateAllocatedRangeLocked(uint64_t vaddr, uint64_t size) const
{
	// Every heap open over vaddr starts at or before it, so the furthest end
	// among them decides whether one heap holds the whole range.
	const auto after = std::upper_bound(m_heap_index.begin(), m_heap_index.end(), vaddr,
	                                    [](uint64_t value, const HeapSpan& span) { return value < span.begin; });
	if (after != m_heap_index.begin() && vaddr < std::prev(after)->end && size <= std::prev(after)->max_end - vaddr)
	{
		return GpuMemoryRangeValidationStatus::Valid;
	}
	return GpuMemoryRangeValidationStatus::Unallocated;
}

uint64_t GpuMemory::GetAllocatedRangePrefix(uint64_t vaddr, uint64_t maximum_size)
{
	if (maximum_size == 0)
	{
		return 0;
	}

	Core::LockGuard lock(m_mutex);
	const uint64_t query_size = maximum_size;
	const auto     query      = GpuMemoryRangeQueryKey::Create(&vaddr, &query_size, 1, false);
	uint64_t       cached     = 0;
	if (m_allocated_prefix_cache.Lookup(query, &cached))
	{
		return cached;
	}
	// The first heap in index order that covers vaddr, as GetHeapId resolves it.
	if (const int heap_id = HeapAt(vaddr); heap_id >= 0)
	{
		const auto&    heap      = m_heaps[heap_id];
		const uint64_t available = heap.range.size - (vaddr - heap.range.vaddr);
		const uint64_t prefix    = available < maximum_size ? available : maximum_size;
		m_allocated_prefix_cache.Store(query, prefix);
		return prefix;
	}
	m_allocated_prefix_cache.Store(query, 0);
	return 0;
}

int GpuMemory::HeapAt(uint64_t address) const
{
	const auto after = std::upper_bound(m_heap_index.begin(), m_heap_index.end(), address,
	                                    [](uint64_t value, const HeapSpan& span) { return value < span.begin; });
	if (after == m_heap_index.begin())
	{
		return -1;
	}
	const auto& span = *std::prev(after);
	return address < span.end ? span.heap_id : -1;
}

// The lowest-index heap that holds either the first or the last byte.
int GpuMemory::GetHeapId(uint64_t vaddr, uint64_t size) const
{
	const int first = HeapAt(vaddr);
	const int last  = HeapAt(vaddr + size - 1);
	if (first < 0 || last < 0)
	{
		return first < 0 ? last : first;
	}
	return std::min(first, last);
}

// Heap ids past a removed heap shift down by one; its own objects are gone.
void GpuMemory::ForgetHeapStorageObjects(int removed_heap_id)
{
	const auto shift = [removed_heap_id](const std::set<std::pair<int, int>>& objects)
	{
		std::set<std::pair<int, int>> shifted;
		for (const auto& [heap_id, object_id]: objects)
		{
			if (heap_id != removed_heap_id)
			{
				shifted.emplace(heap_id > removed_heap_id ? heap_id - 1 : heap_id, object_id);
			}
		}
		return shifted;
	};
	m_storage_objects    = shift(m_storage_objects);
	m_writable_storage   = shift(m_writable_storage);
	m_pending_write_back = shift(m_pending_write_back);
	m_deferred_alias_storage = shift(m_deferred_alias_storage);
	m_storage_scan_changes.clear();
	GpuMemoryInvalidateStorageScans();
}

std::atomic<uint64_t> g_storage_scan_generation {1};

GpuMemory::StorageScanMemo& GpuMemory::StorageScanMemoFor(GpuQueueId consumer)
{
	for (auto& memo: m_storage_scan_memos)
	{
		if (memo.queue == consumer.Value())
		{
			return memo;
		}
	}
	m_storage_scan_memos.push_back({consumer.Value()});
	return m_storage_scan_memos.back();
}

void GpuMemory::RecordStorageScanChange(int heap_id, int object_id)
{
	static constexpr size_t MAX_CHANGES = 4096;
	const auto*             storage     = static_cast<const VulkanBuffer*>(m_heaps[heap_id].objects[object_id].info.object.obj);
	if (!storage->guest_in_place || m_storage_scan_changes.size() >= MAX_CHANGES)
	{
		m_storage_scan_changes.clear();
		GpuMemoryInvalidateStorageScans();
		return;
	}
	m_storage_scan_changes.emplace_back(heap_id, object_id);
}

void GpuMemoryInvalidateStorageScans()
{
	g_storage_scan_generation.fetch_add(1, std::memory_order_acq_rel);
}

void GpuMemory::SyncWriteBackIndexes(int heap_id, int object_id)
{
	const std::pair<int, int> key {heap_id, object_id};
	auto&                     object = m_heaps[heap_id].objects[object_id];
	const auto&               info   = object.info;
	const bool                result = GpuMemoryObjectMayHoldHostResult(info.object.type, info.read_only,
	                                                                    info.in_use);
	SetHostResultPagesCounted(&object, !object.free && result);
	const bool                pending =
	    !object.free && object.info.in_use && !object.info.read_only && object.info.write_back_func != nullptr;
	if (pending)
	{
		m_pending_write_back.insert(key);
	} else
	{
		m_pending_write_back.erase(key);
	}
	if (pending && object.info.object.obj != nullptr && m_storage_objects.count(key) != 0u)
	{
		m_writable_storage.insert(key);
		RecordStorageScanChange(heap_id, object_id);
	} else
	{
		m_writable_storage.erase(key);
		m_deferred_alias_storage.erase(key);
	}
}

// Sweeps the heap boundaries once: every elementary span keeps the lowest
// heap index open over it, so overlapping heaps resolve as a linear scan would.
void GpuMemory::RebuildHeapIndex()
{
	m_guest_bytes_generation.fetch_add(1, std::memory_order_acq_rel);
	struct Edge
	{
		uint64_t address = 0;
		int      heap_id = -1;
		bool     opens   = false;
	};
	const auto&       heaps = m_heaps;
	std::vector<Edge> edges;
	edges.reserve(static_cast<size_t>(heaps.Size()) * 2u);
	for (uint32_t heap_id = 0; heap_id < heaps.Size(); heap_id++)
	{
		const auto& range = heaps[heap_id].range;
		EXIT_IF(range.vaddr + range.size < range.vaddr);
		if (range.size == 0)
		{
			continue;
		}
		edges.push_back({range.vaddr, static_cast<int>(heap_id), true});
		edges.push_back({range.vaddr + range.size, static_cast<int>(heap_id), false});
	}
	std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.address < b.address; });
	std::multiset<int> open;
	m_heap_index.clear();
	m_heap_index_open.clear();
	for (size_t index = 0; index < edges.size();)
	{
		const uint64_t begin = edges[index].address;
		for (; index < edges.size() && edges[index].address == begin; index++)
		{
			if (edges[index].opens)
			{
				open.insert(edges[index].heap_id);
				continue;
			}
			open.erase(open.find(edges[index].heap_id));
		}
		if (open.empty() || index == edges.size())
		{
			continue;
		}
		if (!m_heap_index.empty() && m_heap_index.back().end == begin && m_heap_index.back().open_count == open.size() &&
		    std::equal(open.begin(), open.end(), m_heap_index_open.begin() + m_heap_index.back().open_first))
		{
			m_heap_index.back().end = edges[index].address;
			continue;
		}
		uint64_t max_end = 0;
		for (const int heap_id: open)
		{
			max_end = std::max(max_end, heaps[heap_id].range.vaddr + heaps[heap_id].range.size);
		}
		HeapSpan span {begin, edges[index].address, *open.begin(), static_cast<uint32_t>(m_heap_index_open.size()),
		               static_cast<uint32_t>(open.size()), max_end};
		m_heap_index_open.insert(m_heap_index_open.end(), open.begin(), open.end());
		m_heap_index.push_back(span);
	}
	m_guest_bytes_generation.fetch_add(1, std::memory_order_release);
}

// A heap that overlaps no span adds one span of its own, which no neighbor can
// merge with: the index a full sweep would build, without re-sorting every heap.
bool GpuMemory::InsertDisjointHeapSpan(int heap_id)
{
	const auto& range = m_heaps[heap_id].range;
	EXIT_IF(range.vaddr + range.size < range.vaddr);
	const uint64_t end   = range.vaddr + range.size;
	const auto     after = std::upper_bound(m_heap_index.begin(), m_heap_index.end(), range.vaddr,
	                                        [](uint64_t value, const HeapSpan& span) { return value < span.begin; });
	if ((after != m_heap_index.begin() && std::prev(after)->end > range.vaddr) || (after != m_heap_index.end() && after->begin < end))
	{
		return false;
	}
	m_guest_bytes_generation.fetch_add(1, std::memory_order_acq_rel);
	m_heap_index.insert(after, HeapSpan {range.vaddr, end, heap_id, static_cast<uint32_t>(m_heap_index_open.size()), 1u, end});
	m_heap_index_open.push_back(heap_id);
	m_guest_bytes_generation.fetch_add(1, std::memory_order_release);
	return true;
}

// Every heap that intersects any of the ranges, ascending: the heaps a
// linear walk would visit, without walking the heaps that miss.
void GpuMemory::HeapsIntersecting(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, std::vector<int>* out) const
{
	out->clear();
	for (int i = 0; i < vaddr_num; i++)
	{
		if (size[i] == 0)
		{
			continue;
		}
		const uint64_t end  = vaddr[i] + size[i] < vaddr[i] ? UINT64_MAX : vaddr[i] + size[i];
		auto           span = std::upper_bound(m_heap_index.begin(), m_heap_index.end(), vaddr[i],
		                                       [](uint64_t value, const HeapSpan& s) { return value < s.begin; });
		if (span != m_heap_index.begin() && std::prev(span)->end > vaddr[i])
		{
			--span;
		}
		for (; span != m_heap_index.end() && span->begin < end; ++span)
		{
			out->insert(out->end(), m_heap_index_open.begin() + span->open_first,
			            m_heap_index_open.begin() + span->open_first + span->open_count);
		}
	}
	std::sort(out->begin(), out->end());
	out->erase(std::unique(out->begin(), out->end()), out->end());
}

void GpuMemory::Free(GraphicContext* ctx, uint64_t vaddr, uint64_t size, GpuMemoryRangeReleaseMode mode)
{
	KYTY_PROFILER_BLOCK("GpuMemory::Free", profiler::colors::Green300);

	if (mode != GpuMemoryRangeReleaseMode::ObjectsOnly)
	{
		// The caller owns the GPU admission gate and has drained every queue.
		// Publish completed GPU writes before detaching resources from the range.
		WriteBackAllCompleted(ctx);
	}

	Core::LockGuard backing_lock(m_backing_mutation_mutex);
	m_mutex.Lock();

	KYTY_LOG_DEBUG("Release gpu objects:\n");
	KYTY_LOG_DEBUG("\t gpu_vaddr = 0x%016" PRIx64 "\n", vaddr);
	KYTY_LOG_DEBUG("\t size   = 0x%016" PRIx64 "\n", size);

	int heap_id = GetHeapId(vaddr, size);

	if (heap_id < 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: heap_id < 0 condition ignored (continuing)\n"); }

	auto object_ids = FindBlocks(heap_id, &vaddr, &size, 1);

	Vector<Destructor> destructors;

	for (const auto& obj: object_ids)
	{
		switch (obj.relation)
		{
			case OverlapType::Equals:
			case OverlapType::IsContainedWithin:
			case OverlapType::Crosses: RequireDetachable(ctx, heap_id, obj.object_id, &destructors, "range_free"); break;
			// The stored object is the parent of the range being released.  It
			// remains live because freeing a child view must not destroy its
			// backing allocation.
			case OverlapType::Contains: break;
			default: GpuMemoryDbgDump(); EXIT("unknown obj.relation: %s\n", Core::EnumName(obj.relation).C_Str());
		}
	}
	for (const auto& obj: object_ids)
	{
		if (obj.relation != OverlapType::Contains)
		{
			destructors.Add(Free(heap_id, obj.object_id));
		}
	}

	if (mode == GpuMemoryRangeReleaseMode::Unmap)
	{
		// Already holding m_mutex — avoid IsAllocated's recursive re-lock.
		if (GetHeapId(vaddr, size) < 0)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !IsAllocated(vaddr, size) condition ignored (continuing)\n");
		}

		int index = 0;
		for (auto& a: m_heaps)
		{
			if (a.range.vaddr == vaddr && a.range.size == size)
			{
				EXIT_IF(a.objects_map1 == nullptr);
				EXIT_IF(a.objects_map2 == nullptr);
				if (heap_id != index) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: heap_id != index condition ignored (continuing)\n"); }
				if (a.objects_size != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: a.objects_size != 0 condition ignored (continuing)\n"); }
				if (!a.objects_map1->IsEmpty()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !a.objects_map1->IsEmpty() condition ignored (continuing)\n"); }
				if (!a.objects_map2->IsEmpty()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !a.objects_map2->IsEmpty() condition ignored (continuing)\n"); }

				for (auto& object: a.objects)
				{
					SetHostResultPagesCounted(&object, false);
				}
				delete a.objects_map1;
				delete a.objects_map2;
				delete a.overlap_cache;

				m_heaps.RemoveAt(index);
				RebuildHeapIndex();
				ForgetHeapStorageObjects(index);
				m_allocated_prefix_cache.Invalidate();
				m_overlap_snapshot_cache.Invalidate();
				break;
			}
			index++;
		}

		if (GetHeapId(vaddr, size) >= 0)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: IsAllocated(vaddr, size) condition ignored (continuing)\n");
		}
	}

	ScheduleDestructorsOutsideMutationLocks(ctx, &destructors);
	m_mutex.Unlock();
}

void GpuMemory::RequireDetachable(GraphicContext* ctx, int heap_id, int object_id, Vector<Destructor>* destructors, const char* operation,
                                  GpuMemoryObjectType incoming_type)
{
	EXIT_IF(ctx == nullptr || destructors == nullptr || operation == nullptr);
	auto& heap = m_heaps[heap_id];
	auto& h    = heap.objects[object_id];
	EXIT_IF(h.free);
	auto& object = h.info;

	if (object.in_use && object.write_back_func != nullptr && !object.read_only)
	{
		const auto dependencies = object.submission_uses.Dependencies();
		if (m_deferred_deletions.AreDependenciesComplete(dependencies))
		{
			WriteBackObjectLocked(ctx, heap_id, object_id, destructors);
			EXIT_IF(object.in_use);
			return;
		}

		KYTY_LOG_DEBUG(
		             "GpuMemory detach blocked: operation=%s incoming=%s type=%s heap=%d id=%d generation=%" PRIu64
		             " ranges=%d dependencies=%zu\n",
		             operation, Core::EnumName(incoming_type).C_Str(), Core::EnumName(object.object.type).C_Str(), heap_id, object_id,
		             object.backing_generation, h.block.vaddr_num, dependencies.size());
		for (int vi = 0; vi < h.block.vaddr_num; vi++)
		{
			KYTY_LOG_DEBUG( "  range[%d]=0x%016" PRIx64 "+0x%016" PRIx64 "\n", vi, h.block.vaddr[vi], h.block.size[vi]);
		}
		for (const auto& dependency: dependencies)
		{
			KYTY_LOG_DEBUG( "  dependency queue=%" PRIu32 " sequence=%" PRIu64 " complete=%d\n", dependency.queue.Value(),
			             dependency.sequence, m_deferred_deletions.AreDependenciesComplete({dependency}) ? 1 : 0);
		}
		EXIT("GpuMemory cannot detach an in-use write-back object before its completion callback\n");
	}
}

GpuMemory::Destructor GpuMemory::Free(int heap_id, int object_id)
{
	KYTY_PROFILER_BLOCK("GpuMemory::Free", profiler::colors::Green400);

	auto& heap = m_heaps[heap_id];

	auto& h = heap.objects[object_id];
	EXIT_IF(h.free);
	auto&       o     = h.info;
	const auto& block = h.block;
	// Every caller preflights the complete reclaim set before mutating it.
	// Reaching this point with unpublished GPU content would make the
	// transaction partial, so retain a hard invariant here.
	EXIT_IF(o.in_use && o.write_back_func != nullptr && !o.read_only);

	if (o.dirty_registered)
	{
		for (int vi = 0; vi < block.vaddr_num; vi++)
		{
			(void)GpuDirtyPageTracker::Instance().UnregisterRange(block.vaddr[vi], block.size[vi]);
		}
		o.dirty_registered = false;
	}

	EXIT_IF(o.delete_func == nullptr);

	Destructor ret {};

	uint64_t freed_bytes = 0;
	for (int vi = 0; vi < block.vaddr_num; vi++)
	{
		freed_bytes += block.size[vi];
	}
	DebugStatsRecordFree(freed_bytes);
	DebugStatsRecordGpuMemoryFree(GpuMemoryStatsTypeIndex(o.object.type));

	if (o.delete_func != nullptr)
	{
		if (Config::GetPrintfDirection() != Log::Direction::Silent)
		{
			for (int vi = 0; vi < block.vaddr_num; vi++)
			{
				KYTY_LOG_DEBUG("Delete: type = %s, vaddr = 0x%016" PRIx64 ", size = 0x%016" PRIx64 "\n", Core::EnumName(o.object.type).C_Str(),
				       block.vaddr[vi], block.size[vi]);
			}
		}
		// o.delete_func(ctx, o.object.obj, &o.mem);
		ret.delete_func     = o.delete_func;
		ret.obj             = o.object.obj;
		ret.type            = o.object.type;
		ret.submission_uses = o.submission_uses;
		ret.mem             = o.mem;
	}

	// Drop bidirectional alias links before recycling the slot. Multi-parent
	// reclaim (VB/Texture delete_all) otherwise leaves free object_ids in peer
	// others lists; WriteBack then EXIT_IF(parent.free) on those dangling links
	// (captured dual-strict after GPU-owned RT WriteBack skip). Treat the link
	// list as untrusted state: an object can be recycled while a cached overlap
	// entry still refers to the old slot, so never index the object table before
	// validating the id. Remove malformed reverse links as well, otherwise the
	// next reclaim would walk the same stale id again.
	const uint32_t object_count = heap.objects.Size();
	for (uint32_t oi = 0; oi < h.others.Size(); oi++)
	{
		const auto& other = h.others.At(oi);
		if (other.object_id < 0 || static_cast<uint32_t>(other.object_id) >= object_count)
		{
			continue;
		}

		auto& peer = heap.objects[other.object_id];
		if (peer.free)
		{
			continue;
		}

		for (uint32_t pi = peer.others.Size(); pi > 0;)
		{
			--pi;
			const auto& link = peer.others.At(pi);
			if (link.object_id == object_id || link.object_id < 0 || static_cast<uint32_t>(link.object_id) >= object_count)
			{
				peer.others.RemoveAt(pi);
			}
		}
	}
	h.others.Clear();

	m_storage_objects.erase({heap_id, object_id});
	m_writable_storage.erase({heap_id, object_id});
	m_pending_write_back.erase({heap_id, object_id});
	m_deferred_alias_storage.erase({heap_id, object_id});
	h.free             = true;
	h.next_free_id     = heap.first_free_id;
	heap.first_free_id = object_id;
	SetHostResultPagesCounted(&h, false);
	DeleteBlock(&h.block, heap_id, object_id);

	return ret;
}

void GpuMemoryInit()
{
	EXIT_IF(g_gpu_memory != nullptr);
	EXIT_IF(g_gpu_resources != nullptr);

	g_gpu_memory    = new GpuMemory;
	g_gpu_resources = new GpuResources;

	GpuMemoryVulkanStatsInit();
}

void GpuMemorySetAllocatedRange(uint64_t vaddr, uint64_t size)
{
	EXIT_IF(g_gpu_memory == nullptr);

	g_gpu_memory->SetAllocatedRange(vaddr, size);
}

GpuMemoryRangeValidationStatus GpuMemoryValidateAllocatedRange(uint64_t vaddr, uint64_t size)
{
	if (g_gpu_memory == nullptr)
	{
		return GpuMemoryRangeValidationStatus::Unallocated;
	}
	return g_gpu_memory->ValidateAllocatedRange(vaddr, size);
}

uint64_t GpuMemoryGetAllocatedRangePrefix(uint64_t vaddr, uint64_t maximum_size)
{
	if (g_gpu_memory == nullptr)
	{
		return 0;
	}
	return g_gpu_memory->GetAllocatedRangePrefix(vaddr, maximum_size);
}

uint64_t GpuMemoryGetMappedRangePrefix(uint64_t vaddr, uint64_t maximum_size)
{
	if (vaddr > UINT64_MAX - maximum_size)
	{
		return 0;
	}
	uint64_t covered = 0;
	while (covered < maximum_size)
	{
		const uint64_t prefix = GpuMemoryGetAllocatedRangePrefix(vaddr + covered, maximum_size - covered);
		if (prefix == 0)
		{
			break;
		}
		covered += prefix;
	}
	return covered;
}

bool GpuMemoryRangeHoldsGuestBytes(uint64_t vaddr, uint64_t size)
{
	return g_gpu_memory != nullptr && g_gpu_memory->RangeHoldsGuestBytes(vaddr, size);
}

bool GpuMemoryConfirmGuestStoreRange(uint64_t vaddr, uint64_t size, char* detail, size_t detail_size)
{
	return g_gpu_memory != nullptr && g_gpu_memory->ConfirmGuestStoreRange(vaddr, size, detail, detail_size);
}

bool GpuMemoryCanSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, GpuMemorySnapshotAdmission admission)
{
	return g_gpu_memory != nullptr && g_gpu_memory->CanSnapshotReadOnlyBuffer(vaddr, size, admission);
}

bool GpuMemoryCaptureSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, void* dst, uint64_t* validation_ns, uint64_t* copy_ns,
                                            GpuMemorySnapshotAdmission admission)
{
	return g_gpu_memory != nullptr &&
	       g_gpu_memory->CaptureSnapshotReadOnlyBuffer(vaddr, size, dst, validation_ns, copy_ns, admission);
}

bool GpuMemoryCompareSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, const void* snapshot, bool* matches,
	                                        uint64_t* validation_ns, uint64_t* compare_ns, GpuMemorySnapshotAdmission admission)
{
	return g_gpu_memory != nullptr &&
	       g_gpu_memory->CompareSnapshotReadOnlyBuffer(vaddr, size, snapshot, matches, validation_ns, compare_ns, admission);
}

void GpuMemoryFree(GraphicContext* ctx, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	g_gpu_memory->Free(ctx, vaddr, size, GpuMemoryRangeReleaseMode::ObjectsOnly);
}

void GpuMemoryInvalidateMappedRangeQuiesced(GraphicContext* ctx, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	g_gpu_memory->Free(ctx, vaddr, size, GpuMemoryRangeReleaseMode::PhysicalLifetime);
	LabelReleaseMappedRange(vaddr, size);
}

void GpuMemoryFreeMappedRangeQuiesced(GraphicContext* ctx, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	g_gpu_memory->Free(ctx, vaddr, size, GpuMemoryRangeReleaseMode::Unmap);
	LabelReleaseMappedRange(vaddr, size);
}

void* GpuMemoryCreateObject(uint64_t submit_id, GraphicContext* ctx, CommandBuffer* buffer, uint64_t vaddr, uint64_t size,
                            const GpuObject& info)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	return g_gpu_memory->CreateObject(submit_id, ctx, buffer, &vaddr, &size, 1, info);
}

void* GpuMemoryCreateObject(uint64_t submit_id, GraphicContext* ctx, CommandBuffer* buffer, const uint64_t* vaddr, const uint64_t* size,
                            int vaddr_num, const GpuObject& info)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	return g_gpu_memory->CreateObject(submit_id, ctx, buffer, vaddr, size, vaddr_num, info);
}

Vector<GpuMemoryObject> GpuMemoryFindObjects(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type, bool exact, bool only_first)
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->FindObjects(&vaddr, &size, 1, type, exact, only_first);
}

Vector<GpuMemoryObject> GpuMemoryFindObjects(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type,
                                             bool exact, bool only_first)
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->FindObjects(vaddr, size, vaddr_num, type, exact, only_first);
}

bool GpuMemoryRepeatCachedUses(uint64_t submit_id, CommandBuffer* buffer, const GpuMemoryCachedUseCapture& capture)
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->RepeatCachedUses(submit_id, buffer, capture);
}

uint64_t GpuMemoryObjectGraphGeneration()
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->ObjectGraphGeneration();
}

void GpuMemory::ListLiveImageRanges(std::vector<GpuMemoryLiveImageRange>* out)
{
	EXIT_IF(out == nullptr);
	out->clear();
	Core::LockGuard lock(m_mutex);
	for (const auto& heap: m_heaps)
	{
		for (const auto& obj: heap.objects)
		{
			if (obj.free || obj.block.vaddr_num <= 0)
			{
				continue;
			}
			const auto type = obj.info.object.type;
			if (type != GpuMemoryObjectType::RenderTexture && type != GpuMemoryObjectType::DepthStencilBuffer &&
			    type != GpuMemoryObjectType::StorageTexture && type != GpuMemoryObjectType::VideoOutBuffer &&
			    type != GpuMemoryObjectType::Texture)
			{
				continue;
			}
			for (int b = 0; b < obj.block.vaddr_num; ++b)
			{
				if (obj.block.vaddr[b] != 0u && obj.block.size[b] != 0u)
				{
					out->push_back({obj.block.vaddr[b], obj.block.size[b], type});
				}
			}
		}
	}
}

void GpuMemoryListLiveImageRanges(std::vector<GpuMemoryLiveImageRange>* out)
{
	EXIT_IF(g_gpu_memory == nullptr);
	g_gpu_memory->ListLiveImageRanges(out);
}

void GpuMemory::RecordImageUsesForSubmission(const SubmissionId& submission, const uint64_t* sorted_unique_ids, size_t count,
                                             std::vector<uint64_t>* missing_ids)
{
	if (missing_ids != nullptr)
	{
		missing_ids->clear();
	}
	if (sorted_unique_ids == nullptr || count == 0u)
	{
		return;
	}
	std::vector<bool> found(count, false);
	{
		Core::LockGuard lock(m_mutex);
		for (auto& heap: m_heaps)
		{
			for (auto& obj: heap.objects)
			{
				if (obj.free || obj.info.object.obj == nullptr)
				{
					continue;
				}
				const auto type = obj.info.object.type;
				if (type != GpuMemoryObjectType::RenderTexture && type != GpuMemoryObjectType::DepthStencilBuffer &&
				    type != GpuMemoryObjectType::StorageTexture && type != GpuMemoryObjectType::VideoOutBuffer &&
				    type != GpuMemoryObjectType::Texture)
				{
					continue;
				}
				const auto* img = static_cast<const VulkanImage*>(obj.info.object.obj);
				const auto* it  = std::lower_bound(sorted_unique_ids, sorted_unique_ids + count, img->memory.unique_id);
				if (it != sorted_unique_ids + count && *it == img->memory.unique_id)
				{
					RecordUse(&obj.info, submission);
					obj.info.use_last_frame = GpuMemoryAliasLookupUseFrame(m_current_frame, obj.info.use_last_frame);
					found[static_cast<size_t>(it - sorted_unique_ids)] = true;
				}
			}
		}
	}
	if (missing_ids != nullptr)
	{
		for (size_t i = 0; i < count; ++i)
		{
			if (!found[i])
			{
				missing_ids->push_back(sorted_unique_ids[i]);
			}
		}
	}
}

void GpuMemoryRecordImageUsesForSubmission(CommandBuffer* buffer, const uint64_t* sorted_unique_ids, size_t count,
                                           std::vector<uint64_t>* missing_ids)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(buffer == nullptr);
	SubmissionId submission {};
	if (!buffer->GetSubmissionId(&submission))
	{
		return;
	}
	g_gpu_memory->RecordImageUsesForSubmission(submission, sorted_unique_ids, count, missing_ids);
}

uint64_t GpuMemoryCurrentFrame()
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->CurrentFrame();
}

Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(SubmissionId submission, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type,
                                                          bool exact, bool only_first)
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->FindObjects(&vaddr, &size, 1, type, exact, only_first, &submission);
}

Vector<GpuMemoryObject> GpuMemoryFindIntersectingObjectsForSubmission(SubmissionId submission, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(g_gpu_memory == nullptr);
	return g_gpu_memory->FindIntersectingObjects(vaddr, size, submission);
}

Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(SubmissionId submission, const uint64_t* vaddr, const uint64_t* size,
                                                          int vaddr_num, GpuMemoryObjectType type, bool exact, bool only_first)
{
	EXIT_IF(g_gpu_memory == nullptr);

	return g_gpu_memory->FindObjects(vaddr, size, vaddr_num, type, exact, only_first, &submission);
}

Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type,
                                                          bool exact, bool only_first)
{
	EXIT_IF(buffer == nullptr);
	SubmissionId submission;
	if (!buffer->GetSubmissionId(&submission)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !buffer->GetSubmissionId(&submission) condition ignored (continuing)\n"); }
	return GpuMemoryFindObjectsForSubmission(submission, vaddr, size, type, exact, only_first);
}

Vector<GpuMemoryObject> GpuMemoryFindEqualObjectsForSubmission(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(buffer == nullptr);
	SubmissionId submission;
	EXIT_IF(!buffer->GetSubmissionId(&submission));
	return g_gpu_memory->FindEqualObjects(vaddr, size, type, submission);
}

Vector<GpuMemoryObject> GpuMemoryFindObjectsWithRangeForSubmission(CommandBuffer* buffer, uint64_t vaddr, uint64_t size, GpuMemoryObjectType type)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(buffer == nullptr);
	SubmissionId submission;
	EXIT_IF(!buffer->GetSubmissionId(&submission));
	return g_gpu_memory->FindObjectsWithRange(vaddr, size, type, submission);
}

Vector<GpuMemoryObject> GpuMemoryFindObjectsForSubmission(CommandBuffer* buffer, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
                                                          GpuMemoryObjectType type, bool exact, bool only_first)
{
	EXIT_IF(buffer == nullptr);
	SubmissionId submission;
	if (!buffer->GetSubmissionId(&submission)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !buffer->GetSubmissionId(&submission) condition ignored (continuing)\n"); }
	return GpuMemoryFindObjectsForSubmission(submission, vaddr, size, vaddr_num, type, exact, only_first);
}

bool GpuMemoryQueryOverlaps(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryOverlapSnapshot* out)
{
	if (out == nullptr)
	{
		return false;
	}
	*out = GpuMemoryOverlapSnapshot {};

	return g_gpu_memory != nullptr && g_gpu_memory->QueryOverlaps(vaddr, size, vaddr_num, out);
}

bool GpuMemoryQueryRangeProvenance(uint64_t vaddr, uint64_t size, GpuMemoryRangeProvenance* out)
{
	if (out == nullptr)
	{
		return false;
	}
	*out = GpuMemoryRangeProvenance {};
	return g_gpu_memory != nullptr && g_gpu_memory->QueryRangeProvenance(vaddr, size, out);
}

void GpuMemoryLinkDepthMetaStorage(uint64_t depth_vaddr, uint64_t depth_size, uint64_t htile_addr, uint64_t htile_size)
{
	if (g_gpu_memory != nullptr)
	{
		g_gpu_memory->LinkDepthMetaStorage(depth_vaddr, depth_size, htile_addr, htile_size);
	}
}

bool GpuMemoryDescribeObject(uint64_t vaddr, uint64_t size, const void* obj, GpuMemoryObjectDescription* out)
{
	if (out == nullptr || obj == nullptr || size == 0)
	{
		return false;
	}
	*out = GpuMemoryObjectDescription {};
	return g_gpu_memory != nullptr && g_gpu_memory->DescribeObject(vaddr, size, obj, out);
}

void GpuMemoryResetHash(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type)
{
	EXIT_IF(g_gpu_memory == nullptr);

	g_gpu_memory->ResetHash(vaddr, size, vaddr_num, type);
}

void GpuMemoryResetPlaneHash(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type)
{
	EXIT_IF(g_gpu_memory == nullptr);

	g_gpu_memory->ResetPlaneHash(vaddr, size, type);
}

void GpuMemoryDbgDump()
{
	EXIT_IF(g_gpu_memory == nullptr);

	// g_gpu_memory->DbgDbDump();
	// g_gpu_memory->DbgDbSave(U"_gpu_memory.db");

	// static int test_ms = 0; // Core::mem_new_state();

	// Core::Thread::Sleep(2000);
	//	Core::MemStats test_mem_stat = {test_ms, 0, 0};
	//	Core::mem_get_stat(&test_mem_stat);
	//	size_t   ut_total_allocated = test_mem_stat.total_allocated;
	//	uint32_t ut_blocks_num      = test_mem_stat.blocks_num;
	//	std::printf("mem stat: state = %d, blocks_num = %u, total_allocated = %" PRIu64 "\n", test_ms, ut_blocks_num, ut_total_allocated);
	// Core::mem_print(6);
	// test_ms = Core::mem_new_state();
}

void GpuMemoryFlush(GraphicContext* ctx, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	// update vulkan objects after CPU-drawing
	g_gpu_memory->Flush(ctx, vaddr, size);
}

void GpuMemoryFlushAll(GraphicContext* ctx)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	// update vulkan objects after CPU-drawing
	g_gpu_memory->FlushAll(ctx);
}

void GpuMemoryFrameDone(GraphicContext* ctx)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	g_gpu_memory->FrameDone(ctx);
	GuestDeviceAddressFrameDone();
}

void GpuMemoryFrameDone()
{
	GpuMemoryFrameDone(WindowGetGraphicContext());
}

void GpuMemoryWriteBackCompletedSubmission(GraphicContext* ctx, SubmissionId submission)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);
	EXIT_IF(submission.sequence == 0);

	g_gpu_memory->WriteBackCompletedSubmission(ctx, submission);
}

void GpuMemoryCompleteSubmission(SubmissionId submission)
{
	EXIT_IF(g_gpu_memory == nullptr);
	g_gpu_memory->CompleteSubmission(submission);
}

bool GpuMemoryWriteBackStorageRanges(GraphicContext* ctx, GpuMemoryGuestRangeQuery ranges,
                                     GpuQueueId consumer, SubmissionId* dependency)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);

	return g_gpu_memory->WriteBackStorageRanges(ctx, ranges, consumer, dependency);
}

bool GpuMemoryPendingStorageWriteBack(GpuMemoryGuestRangeQuery ranges, GpuQueueId consumer, const std::vector<SubmissionId>& device_awaited,
                                      std::vector<GpuMemoryStoragePublication>* publishable, SubmissionId* dependency)
{
	EXIT_IF(g_gpu_memory == nullptr);
	return g_gpu_memory->PendingStorageWriteBack(ranges, consumer, device_awaited, publishable, dependency);
}

bool GpuMemoryWriteBackStorageForGuestSeed(GraphicContext* ctx, uint64_t vaddr, uint64_t size, GpuQueueId consumer,
                                           SubmissionId* dependency)
{
	EXIT_IF(g_gpu_memory == nullptr);
	EXIT_IF(ctx == nullptr);
	return g_gpu_memory->WriteBackStorageForGuestSeed(ctx, vaddr, size, consumer, dependency);
}

void GpuMemoryCollectStorageForGuestSeed(uint64_t vaddr, uint64_t size, SubmissionId reader,
                                         std::vector<GpuMemoryStorageSeedSource>* sources)
{
	EXIT_IF(g_gpu_memory == nullptr);
	g_gpu_memory->CollectStorageForGuestSeed(vaddr, size, reader, sources);
}

void GpuMemoryDeferPendingStorageAliases()
{
	EXIT_IF(g_gpu_memory == nullptr);
	g_gpu_memory->DeferPendingStorageAliases();
}

bool GpuMemoryPendingWriteBackOutsideStorage(GpuMemoryGuestRangeQuery ranges)
{
	EXIT_IF(g_gpu_memory == nullptr);
	return g_gpu_memory->PendingWriteBackOutsideStorage(ranges);
}

bool GpuMemoryFindExactWritableStorage(uint64_t vaddr, uint64_t size, GpuMemoryStorageWriteIdentity* identity)
{
	return g_gpu_memory != nullptr && identity != nullptr && g_gpu_memory->FindExactWritableStorage(vaddr, size, identity);
}

bool GpuMemoryFindStorageContaining(uint64_t vaddr, uint64_t size, uint64_t* object_vaddr, uint64_t* object_size)
{
	return g_gpu_memory != nullptr && g_gpu_memory->FindStorageContaining(vaddr, size, object_vaddr, object_size);
}

bool GpuMemoryFindVertexContaining(uint64_t vaddr, uint64_t size, uint64_t* object_vaddr, uint64_t* object_size)
{
	return g_gpu_memory != nullptr && g_gpu_memory->FindVertexContaining(vaddr, size, object_vaddr, object_size);
}

void GpuMemoryMarkInPlaceStorageOrdered(const GpuMemoryStorageWriteIdentity& identity, GpuQueueId consumer)
{
	EXIT_IF(g_gpu_memory == nullptr);
	g_gpu_memory->MarkInPlaceStorageOrdered(identity, consumer);
}

bool GpuMemoryMarkStorageGuestPublished(const GpuMemoryStorageWriteIdentity& identity, SubmissionId publication,
                                        const GpuWritebackPageCache::UniformWords* uniform_words)
{
	return g_gpu_memory != nullptr && g_gpu_memory->MarkStorageGuestPublished(identity, publication, uniform_words);
}

bool GpuMemoryCheckAccessViolation(uint64_t vaddr, Core::VirtualMemory::ExceptionHandler::AccessViolationType access)
{
	return GpuDirtyPageTrackerHandleAccessFault(vaddr, access);
}

bool GpuMemoryNotifyHostWrite(uint64_t vaddr, uint64_t size)
{
	return GpuDirtyPageTracker::Instance().NotifyWrite(vaddr, size);
}

bool GpuMemoryWatcherEnabled()
{
	return GpuDirtyPageTracker::Instance().Enabled();
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
