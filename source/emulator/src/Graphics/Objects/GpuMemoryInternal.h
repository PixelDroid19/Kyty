#ifndef EMULATOR_SRC_GRAPHICS_OBJECTS_GPUMEMORYINTERNAL_H_
#define EMULATOR_SRC_GRAPHICS_OBJECTS_GPUMEMORYINTERNAL_H_

// GpuMemory module map (edit the smallest file that owns the contract):
//
//   GpuMemory.cpp            init, allocated ranges, public C wrappers, Free
//   GpuMemoryCreate.cpp      CreateObject + create_* policies + Update/Version
//   GpuMemoryFind.cpp        FindObjects / FindBlocks / QueryOverlaps / maps
//   GpuMemoryWriteback.cpp   WriteBack / Flush / FrameDone
//   GpuMemoryVulkan.cpp      VulkanAllocate/Free/Map/Bind + memory stats
//   GpuMemoryResources.cpp   GpuResources + Register/Unregister public API
//   GpuMemoryDbg.cpp         sqlite debug dump helpers
//   GpuMemoryInternal.h      GpuMemory / GpuResources private types + helpers
//
// Texture↔StorageTexture Equals alias policy lives in GpuMemory.h
// (GpuMemoryAllowsTextureStorageAlias) and is applied in GpuMemoryCreate.cpp.
// Pending StorageBuffer↔DepthStencil create-time link uses
// GpuMemoryShouldLinkPendingDepthStencilStorage; WriteBack invalidates the
// linked depth parent through the ordinary parent walk.

#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/GpuMemoryHostResultPages.h"

#include "Kyty/Core/Database.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Hashmap.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Graphics/GpuDeferredDeletionQueue.h"
#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GpuMemoryMaterializationCache.h"
#include "Emulator/Graphics/GpuMemoryRangeQueryCache.h"
#include "Emulator/Graphics/GraphicContext.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <climits>
#include <set>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// Changes when a device-address read may have new storage work; see StorageScanMemo.
extern std::atomic<uint64_t> g_storage_scan_generation;


struct StorageTextureRawRenderSource;

constexpr int VADDR_BLOCKS_MAX = GPU_MEMORY_RANGE_SET_MAX;

enum class DebugStatsGpuMemoryLinkedTopology: uint8_t;

using OverlapType = GpuMemoryOverlapType;

enum class GpuMemoryRangeReleaseMode : uint8_t
{
	ObjectsOnly,
	PhysicalLifetime,
	Unmap,
};

constexpr uint32_t GpuMemoryStatsTypeIndex(GpuMemoryObjectType type)
{
	return static_cast<uint32_t>(type) - static_cast<uint32_t>(GpuMemoryObjectType::VideoOutBuffer);
}

constexpr uint64_t ObjectsRelation(GpuMemoryObjectType b, OverlapType relation, GpuMemoryObjectType a)
{
	return static_cast<uint64_t>(a) * static_cast<uint64_t>(GpuMemoryObjectType::Max) * static_cast<uint64_t>(OverlapType::Max) +
	       static_cast<uint64_t>(b) * static_cast<uint64_t>(OverlapType::Max) + static_cast<uint64_t>(relation);
}

// Hashes of a storage range's bytes on its partly covered first and last pages,
// taken when the object last matched guest memory (a write-back re-baseline, a guest
// upload or creation from guest bytes). They stand for the guest bytes there while the
// object's content sequence is the one they were taken at and, unless they cover the
// whole range, its generation too.
struct GpuMemoryStorageEdges
{
	uint64_t head_hash        = 0;
	uint64_t tail_hash        = 0;
	uint64_t generation       = 0;
	uint64_t content_sequence = 0;
	bool     valid            = false;
};

// Takes the edges of [vaddr, vaddr + size) as guest memory holds them now; valid only if
// the range stayed unchanged since `read` began.
GpuMemoryStorageEdges GpuMemoryTakeStorageEdges(GpuMemoryObjectType type, uint64_t vaddr, uint64_t size,
                                                const GpuDirtyReadObservation& read);

// Content hash / wall-clock helpers shared by Create, Update, WriteBack.
uint64_t GpuMemoryCalcHash(GpuMemoryObjectType type, const uint8_t* buf, uint64_t size);
uint64_t GpuMemoryGetCurrentTime();

class GpuMap1
{
public:
	GpuMap1()  = default;
	~GpuMap1() = default;

	KYTY_CLASS_NO_COPY(GpuMap1);

	void Insert(uint64_t vaddr, int id)
	{
		auto& ids = m_map[vaddr];
		if (!ids.Contains(id))
		{
			ids.Add(id);
		}
	}

	void Erase(uint64_t vaddr, int id)
	{
		auto& ids = m_map[vaddr];
		ids.Remove(id);
		if (ids.IsEmpty())
		{
			m_map.Remove(vaddr);
		}
	}

	// Callers read the ids without changing the map. A returned copy allocated
	// on every lookup and was copied again when the caller iterated it.
	[[nodiscard]] const Vector<int>& FindAll(uint64_t vaddr) const
	{
		static const Vector<int> kNoIds;
		const auto*              ids = m_map.Find(vaddr);
		return ids != nullptr ? *ids : kNoIds;
	}

	[[nodiscard]] bool IsEmpty() const
	{
		int num = 0;
		m_map.ForEach(
		    [](auto /*key*/, auto value, void* arg)
		    {
			    (*static_cast<int*>(arg)) += value->Size();
			    return true;
		    },
		    &num);
		return num == 0;
	}

private:
	Core::Hashmap<uint64_t, Vector<int>> m_map;
};

// Candidate index for range queries over a heap's object blocks. Blocks are
// kept in size classes, each ordered by start address: a block of a class
// overlaps [vaddr, end) only if it starts in (vaddr - largest, end), where
// largest is the class's largest live block. Thousands of small objects near
// a range then cost nothing unless they are within reach of it.
class GpuMap2
{
public:
	GpuMap2()  = default;
	~GpuMap2() = default;

	KYTY_CLASS_NO_COPY(GpuMap2);

	void Insert(uint64_t vaddr, uint64_t size, int id)
	{
		EXIT_IF(size == 0);
		EXIT_IF(vaddr > UINT64_MAX - (size - 1u));
		auto& level = m_levels[LevelOf(size)];
		level.blocks.insert({vaddr, id, size});
		level.sizes.insert(size);
	}

	void Erase(uint64_t vaddr, uint64_t size, int id)
	{
		EXIT_IF(size == 0);
		auto&      level = m_levels[LevelOf(size)];
		const auto block = level.blocks.find({vaddr, id, size});
		EXIT_IF(block == level.blocks.end());
		level.blocks.erase(block);
		level.sizes.erase(level.sizes.find(size));
	}

	// Ids of the blocks overlapping [vaddr, vaddr + size), each once.
	[[nodiscard]] Vector<int> FindAll(uint64_t vaddr, uint64_t size) const
	{
		Vector<int> ret;
		FindAll(&vaddr, &size, 1, &ret);
		return ret;
	}

	// The same into `ret`, which is cleared first; per-lookup callers reuse its capacity.
	void FindAll(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, Vector<int>* ret) const
	{
		EXIT_IF(vaddr == nullptr);
		EXIT_IF(size == nullptr);
		EXIT_IF(ret == nullptr);
		ret->Clear();
		std::unordered_set<int> seen;
		for (int i = 0; i < vaddr_num; i++)
		{
			EXIT_IF(size[i] == 0);
			const uint64_t end = size[i] > UINT64_MAX - vaddr[i] ? UINT64_MAX : vaddr[i] + size[i];
			for (const auto& level: m_levels)
			{
				if (level.blocks.empty())
				{
					continue;
				}
				const uint64_t largest = *level.sizes.rbegin();
				const uint64_t from    = vaddr[i] >= largest ? vaddr[i] - largest + 1u : 0u;
				for (auto block = level.blocks.lower_bound({from, INT_MIN, 0}); block != level.blocks.end() && block->vaddr < end; ++block)
				{
					if (block->vaddr + block->size > vaddr[i])
					{
						AddUnique(ret, &seen, block->id);
					}
				}
			}
		}
	}

	[[nodiscard]] bool IsEmpty() const
	{
		return std::all_of(m_levels.begin(), m_levels.end(), [](const auto& level) { return level.blocks.empty(); });
	}

private:
	struct IndexedBlock
	{
		uint64_t vaddr = 0;
		int      id    = 0;
		uint64_t size  = 0;

		bool operator<(const IndexedBlock& other) const { return std::tie(vaddr, id, size) < std::tie(other.vaddr, other.id, other.size); }
	};

	struct Level
	{
		// An object may index the same block twice; each Insert pairs with one Erase.
		std::multiset<IndexedBlock> blocks;
		std::multiset<uint64_t>     sizes;
	};

	// Classes of up to 256 B, 4 KiB, 64 KiB, 1 MiB, 16 MiB and larger.
	static constexpr int LEVELS = 6;

	static int LevelOf(uint64_t size)
	{
		int level = 0;
		for (uint64_t limit = 256u; level < LEVELS - 1 && size > limit; limit <<= 4u)
		{
			level++;
		}
		return level;
	}

	// Order-preserving union of candidates. A query reaching thousands of
	// small objects dedups through a set, not a scan per id.
	static void AddUnique(Vector<int>* ret, std::unordered_set<int>* seen, int id)
	{
		constexpr uint32_t kLinearLimit = 32;
		if (seen->empty())
		{
			if (ret->Contains(id))
			{
				return;
			}
			ret->Add(id);
			if (ret->Size() == kLinearLimit)
			{
				seen->insert(ret->begin(), ret->end());
			}
			return;
		}
		if (seen->insert(id).second)
		{
			ret->Add(id);
		}
	}

	std::array<Level, LEVELS> m_levels;
};

class GpuMemory
{
public:
	GpuMemory()
	{
		if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); }
		DbgInit();
	}
	virtual ~GpuMemory() { KYTY_NOT_IMPLEMENTED; }
	KYTY_CLASS_NO_COPY(GpuMemory);

	bool                           IsAllocated(uint64_t vaddr, uint64_t size);
	GpuMemoryRangeValidationStatus ValidateAllocatedRange(uint64_t vaddr, uint64_t size);
	[[nodiscard]] uint64_t         GetAllocatedRangePrefix(uint64_t vaddr, uint64_t maximum_size);
	void                           SetAllocatedRange(uint64_t vaddr, uint64_t size);
	void                           Free(GraphicContext* ctx, uint64_t vaddr, uint64_t size, GpuMemoryRangeReleaseMode mode);

	void* CreateObject(uint64_t submit_id, GraphicContext* ctx, CommandBuffer* buffer, const uint64_t* vaddr, const uint64_t* size,
	                   int vaddr_num, const GpuObject& info);
	void  ResetHash(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type);
	void  ResetPlaneHash(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type);
	void  FrameDone(GraphicContext* ctx);

	[[nodiscard]] uint64_t ObjectGraphGeneration() const { return m_object_graph_generation.load(std::memory_order_acquire); }
	[[nodiscard]] uint64_t CurrentFrame();
	void                   StampCachedUseCapture(GpuMemoryCachedUseCapture* capture, bool end);
	[[nodiscard]] bool     RepeatCachedUses(uint64_t submit_id, CommandBuffer* buffer, const GpuMemoryCachedUseCapture& capture);

	Vector<GpuMemoryObject> FindObjects(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type, bool exact,
	                                    bool only_first, const SubmissionId* submission = nullptr);
	Vector<GpuMemoryObject> FindIntersectingObjects(uint64_t vaddr, uint64_t size, const SubmissionId& submission);
	Vector<GpuMemoryObject> FindEqualObjects(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type, const SubmissionId& submission);
	Vector<GpuMemoryObject> FindObjectsWithRange(uint64_t vaddr, uint64_t size, GpuMemoryObjectType type, const SubmissionId& submission);
	bool                    QueryOverlaps(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryOverlapSnapshot* out);
	bool                    QueryRangeProvenance(uint64_t vaddr, uint64_t size, GpuMemoryRangeProvenance* out);
	void                    LinkDepthMetaStorage(uint64_t depth_vaddr, uint64_t depth_size, uint64_t htile_addr, uint64_t htile_size);
	bool                    DescribeObject(uint64_t vaddr, uint64_t size, const void* obj, GpuMemoryObjectDescription* out);
	bool                    CanSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, GpuMemorySnapshotAdmission admission);
	[[nodiscard]] bool      RangeHoldsGuestBytes(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool      ConfirmGuestStoreRange(uint64_t vaddr, uint64_t size, char* detail, size_t detail_size);
	bool                    CaptureSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, void* dst, uint64_t* validation_ns,
	                                                      uint64_t* copy_ns, GpuMemorySnapshotAdmission admission);
	bool                    CompareSnapshotReadOnlyBuffer(uint64_t vaddr, uint64_t size, const void* snapshot, bool* matches,
	                                                      uint64_t* validation_ns, uint64_t* compare_ns,
	                                                      GpuMemorySnapshotAdmission admission);

	// Sync: GPU -> CPU
	void WriteBackCompletedSubmission(GraphicContext* ctx, SubmissionId submission);
	void WriteBackAllCompleted(GraphicContext* ctx);
	[[nodiscard]] bool WriteBackStorageRanges(GraphicContext* ctx, GpuMemoryGuestRangeQuery ranges,
	                                          GpuQueueId consumer, SubmissionId* dependency);
	[[nodiscard]] bool PendingStorageWriteBack(GpuMemoryGuestRangeQuery ranges, GpuQueueId consumer,
	                                           const std::vector<SubmissionId>&          device_awaited,
	                                           std::vector<GpuMemoryStoragePublication>* publishable, SubmissionId* dependency);
	[[nodiscard]] bool WriteBackStorageForGuestSeed(GraphicContext* ctx, uint64_t vaddr, uint64_t size, GpuQueueId consumer,
	                                                SubmissionId* dependency);
	void CollectStorageForGuestSeed(uint64_t vaddr, uint64_t size, SubmissionId reader, std::vector<GpuMemoryStorageSeedSource>* sources);
	void DeferPendingStorageAliases();
	[[nodiscard]] bool PendingWriteBackOutsideStorage(GpuMemoryGuestRangeQuery ranges);
	[[nodiscard]] bool FindExactWritableStorage(uint64_t vaddr, uint64_t size, GpuMemoryStorageWriteIdentity* identity);
	[[nodiscard]] bool FindStorageContaining(uint64_t vaddr, uint64_t size, uint64_t* object_vaddr, uint64_t* object_size);
	[[nodiscard]] bool FindVertexContaining(uint64_t vaddr, uint64_t size, uint64_t* object_vaddr, uint64_t* object_size);
	void               MarkInPlaceStorageOrdered(const GpuMemoryStorageWriteIdentity& identity, GpuQueueId consumer);
	[[nodiscard]] bool MarkStorageGuestPublished(const GpuMemoryStorageWriteIdentity& identity, SubmissionId publication,
	                                             const GpuWritebackPageCache::UniformWords* uniform_words);
	[[nodiscard]] GpuMemoryGdsSource AcquireGdsSource(GraphicContext* ctx, CommandBuffer* buffer, uint64_t vaddr, uint64_t size);
	void DeferUntilSubmissionsComplete(std::vector<SubmissionId> submissions, std::function<void()> task);
	[[nodiscard]] bool SubmissionsComplete(const std::vector<SubmissionId>& submissions) const;

	// Sync: CPU -> GPU
	void Flush(GraphicContext* ctx, uint64_t vaddr, uint64_t size);
	void FlushAll(GraphicContext* ctx);

	void DbgInit();
	void DbgDbDump();
	void DbgDbSave(const String& file_name);
	void CompleteSubmission(SubmissionId submission);
	void ListLiveImageRanges(std::vector<GpuMemoryLiveImageRange>* out);
	void RecordImageUsesForSubmission(const SubmissionId& submission, const uint64_t* sorted_unique_ids, size_t count,
	                                  std::vector<uint64_t>* missing_ids);

private:
	static constexpr int OBJ_OVERLAPS_MAX = 2;

	struct AllocatedRange
	{
		uint64_t vaddr = 0;
		uint64_t size  = 0;
	};

	struct ObjectInfo
	{
		GpuMemoryObject              object;
		uint64_t                     params[GpuObject::PARAMS_MAX]      = {};
		uint64_t                     hash[VADDR_BLOCKS_MAX]             = {};
		uint64_t                     cpu_update_time                    = 0;
		uint64_t                     gpu_update_time                    = 0;
		uint64_t                     submit_id                          = 0;
		GpuObject::create_func_t     create_func                        = nullptr;
		GpuObject::write_back_func_t write_back_func                    = nullptr;
		GpuObject::delete_func_t     delete_func                        = nullptr;
		GpuObject::update_func_t     update_func                        = nullptr;
		uint64_t                     use_last_frame                     = 0;
		uint64_t                     use_num                            = 0;
		bool                         in_use                             = false;
		bool                         read_only                          = false;
		bool                         check_hash                         = false;
		bool                         dirty_registered                   = false;
		bool                         depth_meta_bound                   = false;
		uint64_t                     dirty_generation[VADDR_BLOCKS_MAX] = {};
		GpuMemoryStorageEdges        storage_edges;
		// Tracker page generations at the last upload of a storage buffer; the
		// next upload copies only the pages whose generation moved since.
		std::vector<uint64_t>        page_generations;
		uint64_t                     content_sequence                  = 0;
		GpuMemoryContentOrigin       content_origin                    = GpuMemoryContentOrigin::Unknown;
		GpuSubmissionHighWater       submission_uses;
		// Writable uses since creation, and the count a device-side publication
		// to the guest device-address view covered (0: none) with its queue.
		uint64_t                            write_uses                 = 0;
		// Logical times (GpuMemoryGetCurrentTime) of the latest writable use and
		// of the latest device write recorded into this object.
		uint64_t                            write_time                 = 0;
		uint64_t                            device_write_time          = 0;
		uint64_t                            guest_published_write_uses = 0;
		uint64_t                            in_place_ordered_write_uses = 0;
		uint32_t                            in_place_ordered_queue      = 0;
		uint32_t                            guest_published_queue      = 0;
		bool                                guest_published_uniform    = false;
		GpuWritebackPageCache::UniformWords guest_published_words {};
		// Incarnation of the host Vulkan backing, not a content revision.
		// In-place uploads retain it; an atomic COW swap advances it.
		uint64_t backing_generation = 1;
		// Incarnation of this logical slot. Reusing a freed object id advances
		// it so bounded acquisition caches cannot observe an ABA replacement.
		uint64_t     logical_generation = 1;
		VulkanMemory mem;
	};

	struct OverlappedBlock
	{
		OverlapType relation  = OverlapType::None;
		int         object_id = -1;
	};

	using OverlapQueryCache = GpuMemoryAdaptiveRangeQueryCache<Vector<OverlappedBlock>, 4096>;

	struct Materialization
	{
		int                                   heap_id                  = -1;
		int                                   object_id                = -1;
		uint64_t                              logical_generation       = 0;
		GpuObject::create_func_t              create_func              = nullptr;
		GpuObject::create_from_objects_func_t create_from_objects_func = nullptr;
		GpuObject::write_back_func_t          write_back_func          = nullptr;
		GpuObject::delete_func_t              delete_func              = nullptr;
		GpuObject::update_func_t              update_func              = nullptr;
	};

	using MaterializationCache = GpuMemoryMaterializationCache<Materialization, 2048>;
	using AllocatedPrefixCache     = GpuMemoryRangeQueryCache<uint64_t, 4096>;
	using OverlapSnapshotCache     = GpuMemoryRangeQueryCache<GpuMemoryOverlapSnapshot, 16384>;

	struct Block
	{
		uint64_t vaddr[VADDR_BLOCKS_MAX] = {};
		uint64_t size[VADDR_BLOCKS_MAX]  = {};
		int      vaddr_num               = 0;
	};

	struct Object
	{
		Block                   block;
		ObjectInfo              info;
		Vector<OverlappedBlock> others;
		GpuMemoryScenario       scenario     = GpuMemoryScenario::Common;
		bool                    free         = true;
		bool                    host_result_counted = false; // its pages are in m_host_result_pages
		int                     next_free_id = -1;
	};

	struct Heap
	{
		AllocatedRange     range;
		Vector<Object>     objects;
		uint64_t           objects_size  = 0;
		int                first_free_id = -1;
		GpuMap1*           objects_map1  = nullptr;
		GpuMap2*           objects_map2  = nullptr;
		OverlapQueryCache* overlap_cache = nullptr;
	};

	struct Destructor
	{
		void*                    obj         = nullptr;
		GpuObject::delete_func_t delete_func = nullptr;
		GpuMemoryObjectType      type        = GpuMemoryObjectType::Invalid;
		GpuSubmissionHighWater   submission_uses;
		VulkanMemory             mem;
	};

	[[nodiscard]] Destructor Free(int heap_id, int object_id);
	void RequireDetachable(GraphicContext* ctx, int heap_id, int object_id, Vector<Destructor>* destructors, const char* operation,
	                       GpuMemoryObjectType incoming_type = GpuMemoryObjectType::Invalid);
	// Retires buffers that own no device content and whose submissions have
	// completed, without a frame age (GpuMemoryBufferPressureRetirementDue).
	void RetireBuffersUnderPressureLocked(Vector<Destructor>* destructors);
	void WriteBackObjectLocked(GraphicContext* ctx, int heap_id, int object_id, Vector<Destructor>* destructors,
	                           const SubmissionId* publishing_submission = nullptr);
	void PublishStorageSnapshotsLocked(SubmissionId submission);
	void PublishStorageSnapshotLocked(const GpuMemoryStorageSnapshot& snapshot);
	void RecordUse(ObjectInfo* object, SubmissionId submission);
	void RecordUse(ObjectInfo* object, CommandBuffer* buffer);
	void RecordCachedReuse(int heap_id, int object_id, bool read_only, uint64_t check_hash, CommandBuffer* buffer);
	void ScheduleDestructors(GraphicContext* ctx, Vector<Destructor>* destructors);
	void ScheduleDestructorsOutsideMutationLocks(GraphicContext* ctx, Vector<Destructor>* destructors);
	void VersionBacking(GraphicContext* ctx, int heap_id, int obj_id, Vector<Destructor>* destructors,
	                    const uint64_t* source_vaddr = nullptr);

	Vector<OverlappedBlock> FindBlocks(int heap_id, const uint64_t* vaddr, const uint64_t* size, int vaddr_num, bool only_first = false);
	bool  FindFast(int heap_id, const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type, bool only_first,
	               int* id);
	Block CreateBlock(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, int heap_id, int obj_id);
	void  DeleteBlock(Block* b, int heap_id, int obj_id);
	// Keeps m_host_result_pages equal to the live objects that may hold a host result.
	void  SetHostResultPagesCounted(Object* object, bool counted);
	void  Link(int heap_id, int id1, int id2, OverlapType rel, GpuMemoryScenario scenario);
	[[nodiscard]] uint64_t NextContentSequence();
	[[nodiscard]] DebugStatsGpuMemoryLinkedTopology ClassifyLinkedStorageTopology(
	    int heap_id, const Vector<OverlappedBlock>& parents, const GpuObject& incoming) const;
	[[nodiscard]] int GetHeapId(uint64_t vaddr, uint64_t size) const;
	[[nodiscard]] int HeapAt(uint64_t address) const;
	void              HeapsIntersecting(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, std::vector<int>* out) const;
	void              RebuildHeapIndex();
	[[nodiscard]] bool InsertDisjointHeapSpan(int heap_id);
	void              ForgetHeapStorageObjects(int removed_heap_id);
	// (heap id, object id) of each in-use writable StorageBuffer overlapping a range
	// whose writes are not published to the guest device-address view on `consumer`.
	// `ranges` answers whether a block meets one of the queried guest ranges.
	[[nodiscard]] std::vector<std::pair<int, int>> CollectWritableStorage(GpuMemoryGuestRangeQuery ranges, GpuQueueId consumer) const;
	[[nodiscard]] std::vector<std::pair<int, int>> CollectWritableStorageIn(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool                             StorageContentTracked(int heap_id, const Object& object) const;
	[[nodiscard]] bool StorageIsWholeGuestContent(int heap_id, const Object& object) const;
	bool                                           ConfirmStorageEdgesUnchanged(int heap_id, int object_id);
	GpuMemoryRangeValidationStatus ValidateAllocatedRangeLocked(uint64_t vaddr, uint64_t size) const;
	bool TransientReadOnlyOverlapsAllowedLocked(uint64_t vaddr, uint64_t size, const GpuMemoryRangeQueryKey& query,
	                                            GpuMemorySnapshotAdmission admission);
	// Whether a writable storage buffer whose GPU writes are not yet published covers part of the range.
	[[nodiscard]] bool WritableStorageOverlapsLocked(uint64_t vaddr, uint64_t size);
	bool QueryOverlapsLocked(const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
	                         const GpuMemoryRangeQueryKey& query, GpuMemoryOverlapSnapshot* out);

	// Update (CPU -> GPU)
	void Update(uint64_t submit_id, GraphicContext* ctx, int heap_id, int obj_id, Vector<Destructor>* destructors = nullptr);

	bool create_existing(const Vector<OverlappedBlock>& others, const GpuObject& info, int heap_id, const uint64_t* vaddr,
	                     const uint64_t* size, int vaddr_num, int* id, bool* covered_reuse, int* stale_reuse_id);
	bool create_generate_mips(const Vector<OverlappedBlock>& others, GpuMemoryObjectType type, int heap_id);
	bool create_texture_triplet(const Vector<OverlappedBlock>& others, GpuMemoryObjectType type, int heap_id);
	bool create_mip_level_storage(const Vector<OverlappedBlock>& others, GpuMemoryObjectType type, int heap_id);
	bool create_cpu_texture_storage_alias(const Vector<OverlappedBlock>& others, const GpuObject& info, int heap_id,
	                                     const uint64_t* vaddr, const uint64_t* size, int vaddr_num) const;
	bool create_maybe_deleted(const Vector<OverlappedBlock>& others, GpuMemoryObjectType type, int heap_id);
	bool create_all_the_same(const Vector<OverlappedBlock>& others, int heap_id);
	// The parent a new depth target or storage view takes its raw texels from: of the Equals parents it reinterprets
	// (StorageTextureSharesDepthTexels), the one the device wrote last,
	// after every writable use or upload of each other overlapping parent, none of them pending a write-back.
	// -1 when none qualifies.
	[[nodiscard]] int create_texel_bits_seed(const Vector<OverlappedBlock>& others, const GpuObject& info, int heap_id) const;
	// Raw composite sources: a tiled render target or storage image whose blocks
	// a linear storage image reinterprets, and the time its device content was
	// last written (0 when the device never wrote it).
	[[nodiscard]] static bool create_describe_raw_source(const Object& parent, uint64_t neo, StorageTextureRawRenderSource* source);
	[[nodiscard]] static uint64_t create_raw_source_write_time(const ObjectInfo& owner);

	[[nodiscard]] String create_dbg_exit(const String& msg, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
	                                     const Vector<OverlappedBlock>& others, GpuMemoryObjectType type);
	// One line per overlapping parent (type, relation, scenario, parent count, range, raw parameters)
	// plus the parameters of the object being created: what a refused overlap needs to be classified.
	[[nodiscard]] String create_dbg_parents(int heap_id, const Vector<OverlappedBlock>& others, const GpuObject& info);

	Core::Mutex m_mutex;
	// Serializes logical object graph mutations while VersionBacking temporarily
	// releases m_mutex for host allocation/upload work.
	Core::Mutex m_backing_mutation_mutex;

	Vector<Heap> m_heaps;
	// [begin, end) address spans, sorted and disjoint, each naming the lowest heap
	// index that covers it: GetHeapId's first-match answer by binary search.
	// Every covering heap, ascending, is m_heap_index_open[open_first, +open_count);
	// max_end is the furthest end among them.
	struct HeapSpan
	{
		uint64_t begin      = 0;
		uint64_t end        = 0;
		int      heap_id    = -1;
		uint32_t open_first = 0;
		uint32_t open_count = 0;
		uint64_t max_end    = 0;
	};
	std::vector<HeapSpan> m_heap_index;
	std::vector<int>      m_heap_index_open;
	// (heap id, object id) of every live StorageBuffer object with a write-back:
	// the only objects a device-address write-back or its wait can touch.
	std::set<std::pair<int, int>> m_storage_objects;
	// The in-use, writable subset of m_storage_objects: the only candidates of
	// the per-draw pending-write scans, which titles with thousands of live
	// storage buffers otherwise pay in full for every device-address draw.
	std::set<std::pair<int, int>> m_writable_storage;
	// The per-draw scans above mostly repeat with nothing new to do. A consumer's
	// scan that found nothing stays true until g_storage_scan_generation changes,
	// except for the in-place objects bound since, listed in m_storage_scan_changes;
	// the write-back scan skips those while they are in flight, so it waits for a
	// completion instead. Every scan asks about the same device-address ranges.
	struct StorageScanMemo
	{
		uint32_t queue                  = 0;
		uint64_t pending_generation     = 0;
		size_t   pending_changes_seen   = 0;
		uint64_t write_back_generation  = 0;
		uint64_t write_back_completions = 0;
	};
	std::vector<StorageScanMemo>     m_storage_scan_memos;
	std::vector<std::pair<int, int>> m_storage_scan_changes;
	StorageScanMemo&                 StorageScanMemoFor(GpuQueueId consumer);
	void                             RecordStorageScanChange(int heap_id, int object_id);
	[[nodiscard]] bool               StorageScanCandidate(int heap_id, int object_id, GpuMemoryGuestRangeQuery ranges, GpuQueueId consumer) const;
	// (heap id, object id) of every live object whose GPU writes are not yet
	// written back (in use, writable, with a write-back): the only candidates
	// of a completed-submission write-back, which otherwise visits every object
	// of every heap on each completion.
	std::set<std::pair<int, int>> m_pending_write_back;
	void                          SyncWriteBackIndexes(int heap_id, int object_id);
	// The m_writable_storage members a consolidated wait left with aliases
	// (DeferPendingStorageAliases); they leave with the write-back.
	std::set<std::pair<int, int>> m_deferred_alias_storage;
	[[nodiscard]] bool            DeferredAliasUseConflicts(int heap_id, const Vector<OverlappedBlock>& links, GpuMemoryObjectType type,
	                                                        const uint64_t* params);

	// The last few cached hits of CreateObject, answered without hashing the key or finding the heap.
	struct RecentMaterialization
	{
		GpuMemoryMaterializationKey key;
		Materialization             value;
		uint64_t                    graph_generation = 0;
		uint64_t                    heap_generation  = 0;
		uint64_t                    cache_removals   = 0;
	};
	// Direct-mapped: a draw samples several textures, so a short ring evicts them before the next draw.
	static constexpr size_t                                    RECENT_MATERIALIZATIONS = 256;
	std::array<RecentMaterialization, RECENT_MATERIALIZATIONS> m_recent_materializations {};
	[[nodiscard]] const RecentMaterialization*                 FindRecentMaterialization(const GpuMemoryMaterializationKey& key) const;
	void RememberRecentMaterialization(const GpuMemoryMaterializationKey& key, const Materialization& value);
	static size_t RecentMaterializationSlot(const GpuMemoryMaterializationKey& key)
	{
		return static_cast<size_t>(key.QuickHash()) & (RECENT_MATERIALIZATIONS - 1u);
	}

	// The last few targets ResetHash found by exact range: a draw invalidates the same
	// colour and depth objects again and again while the object graph is unchanged.
	struct ResetHashFind
	{
		uint64_t            vaddr[VADDR_BLOCKS_MAX] {};
		uint64_t            size[VADDR_BLOCKS_MAX] {};
		int                 vaddr_num        = 0;
		GpuMemoryObjectType type             = GpuMemoryObjectType::Invalid;
		int                 heap_id          = -1;
		int                 object_id        = -1;
		uint64_t            graph_generation = 0;
		uint64_t            heap_generation  = 0;
	};
	static constexpr size_t                     RESET_HASH_FINDS = 4;
	std::array<ResetHashFind, RESET_HASH_FINDS> m_reset_hash_finds {};
	size_t                                      m_reset_hash_find_next = 0;
	[[nodiscard]] const ResetHashFind*          FindResetHashTarget(const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
	                                                                GpuMemoryObjectType type) const;
	void RememberResetHashTarget(const uint64_t* vaddr, const uint64_t* size, int vaddr_num, GpuMemoryObjectType type, int heap_id,
	                             int object_id);

	// Advances whenever an object block enters or leaves a heap. Lookup results
	// over the object graph stay valid while it is unchanged.
	std::atomic<uint64_t> m_object_graph_generation {1};
	// Odd while the heap index or the host-result pages change, even otherwise:
	// RangeHoldsGuestBytes answers from a per-thread window while it is unchanged.
	// Each instance starts apart so a window never outlives the memory it proved.
	static uint64_t       FirstGuestBytesGeneration()
	{
		static std::atomic<uint64_t> next {0};
		return next.fetch_add(uint64_t {1} << 40u, std::memory_order_relaxed);
	}
	std::atomic<uint64_t> m_guest_bytes_generation {FirstGuestBytesGeneration()};

	uint64_t m_current_frame                      = 0;
	uint64_t m_content_sequence                   = 0;
	uint32_t m_transient_creates_since_retirement = 0;
	uint64_t m_buffer_bytes_since_retirement      = 0;
	uint32_t m_retirement_heap_cursor            = 0;
	uint32_t m_retirement_object_cursor          = 0;

	MaterializationCache m_materialization_cache;
	AllocatedPrefixCache     m_allocated_prefix_cache;
	OverlapSnapshotCache     m_overlap_snapshot_cache;
	GpuMemoryHostResultPages m_host_result_pages;
	// FindBlocks' candidate ids; reused under m_mutex so a lookup does not allocate them.
	Vector<int> m_find_blocks_candidates;

	GpuDeferredDeletionQueue m_deferred_deletions;

	Core::Database::Connection m_db;
	Core::Database::Statement* m_db_add_range  = nullptr;
	Core::Database::Statement* m_db_add_object = nullptr;
};

class GpuResources
{
public:
	struct Info
	{
		uint32_t owner  = 0;
		bool     free   = true;
		uint64_t memory = 0;
		size_t   size   = 0;
		String   name;
		uint32_t type      = 0;
		uint64_t user_data = 0;
	};

	GpuResources() { if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); } }
	virtual ~GpuResources() { KYTY_NOT_IMPLEMENTED; }
	KYTY_CLASS_NO_COPY(GpuResources);

	uint32_t AddOwner(const String& name);
	uint32_t AddResource(uint32_t owner_handle, uint64_t memory, size_t size, const String& name, uint32_t type, uint64_t user_data);
	void     DeleteOwner(uint32_t owner_handle);
	void     DeleteResources(uint32_t owner_handle);
	void     DeleteResource(uint32_t resource_handle);

	bool FindInfo(uint64_t memory, Info* dst);

private:
	struct Owner
	{
		String name;
		bool   free = true;
	};

	Core::Mutex m_mutex;

	Vector<Owner> m_owners;
	Vector<Info>  m_infos;
};

extern GpuMemory*    g_gpu_memory;
extern GpuResources* g_gpu_resources;

// Vulkan host-memory accounting (defined in GpuMemoryVulkan.cpp).
void GpuMemoryVulkanStatsInit();


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif // EMULATOR_SRC_GRAPHICS_OBJECTS_GPUMEMORYINTERNAL_H_
