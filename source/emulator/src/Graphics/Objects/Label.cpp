#include "Emulator/Graphics/Objects/Label.h"

#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/LabelSubmissionTracker.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Log.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {


class CommandProcessor;

enum LabelStatus
{
	New,
	Active,
	ActiveDeleted,
	NotActive,
};

struct LabelCallbacks
{
	SubmissionId              submission;
	uint64_t*                  dst_gpu_addr64       = nullptr;
	uint64_t                   value64              = 0;
	uint32_t*                  dst_gpu_addr32       = nullptr;
	uint32_t                   value32              = 0;
	uint64_t                   store_bytes          = 0;
	// A GPU-owned destination can be released before the fence fires; a plain
	// host variable cannot. Record which kind this label points at.
	bool           dst_tracked = false;
	LabelCallback callback_1 = nullptr;
	LabelCallback callback_2 = nullptr;
	uint64_t                   args[LABEL_ARGS_MAX] = {};
};

struct Label
{
	VkDevice          device = nullptr;
	VkEvent           event  = nullptr;
	LabelStatus       status = LabelStatus::New;
	LabelCallbacks    callbacks;
	CommandProcessor* cp = nullptr;
	bool              exact_submission_completed = false;
};

class LabelManager
{
public:
	LabelManager()
	{
		if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); }
		Core::Thread t(ThreadRun, this);
		t.Detach();
	}
	virtual ~LabelManager() { KYTY_NOT_IMPLEMENTED; }
	KYTY_CLASS_NO_COPY(LabelManager);

	Label* Create64(GraphicContext* ctx, uint64_t* dst_gpu_addr, uint64_t value, LabelCallback callback_1,
	                LabelCallback callback_2, const uint64_t* args);
	Label* Create32(GraphicContext* ctx, uint32_t* dst_gpu_addr, uint32_t value, uint32_t dst_word_count,
	                LabelCallback callback_1, LabelCallback callback_2, const uint64_t* args);
	void   Delete(Label* label);
	void   Set(CommandBuffer* buffer, Label* label);
	void   DrainCompleted();
	void   CompleteSubmission(SubmissionId submission);
	[[nodiscard]] GpuWritebackResult WriteBackCopy(void* guest_dst, const void* gpu_src, uint64_t size,
	                                              GpuWritebackPageCache* page_cache, LabelStoragePublication* publication);
	[[nodiscard]] bool WriteBackAdoptUniform(uint64_t guest_addr, uint64_t size, const GpuWritebackPageCache::UniformWords& words,
	                                         GpuWritebackPageCache* page_cache, LabelStoragePublication* publication,
	                                         GpuWritebackResult* result);
	void StorageUpload(void* gpu_dst, const void* guest_src, uint64_t size, const std::vector<GpuByteRun>& runs,
	                   GpuWritebackPageCache* page_cache, LabelStoragePublication* publication);
	[[nodiscard]] bool StorageNeedsUpload(uint64_t addr, uint64_t size, const LabelStoragePublication& publication);
	[[nodiscard]] bool RangeHasFence(uint64_t addr, uint64_t size);
	[[nodiscard]] bool WriteBackAdoptDevice(uint64_t guest_addr, const void* gpu_src, uint64_t size, GpuWritebackPageCache* page_cache,
	                                        LabelStoragePublication* publication, GpuWritebackResult* result);
	void   ReleaseMappedRange(uint64_t addr, uint64_t bytes);

private:
	static void ThreadRun(void* data);
	void FireCallbacks(const Vector<LabelCallbacks>& fired_labels);

	bool        Remove(Label* label);
	static void Destroy(Label* label);

	Core::Mutex    m_mutex;
	Core::CondVar  m_cond_var;
	Vector<Label*> m_labels;
	// Exact logical submission containing each active Label's vkCmdSetEvent.
	// Protected by m_mutex together with m_labels and Label::status.
	LabelSubmissionTracker m_submission_labels;
	// Legacy labels that are not bound to an exact submission may still need
	// destruction on the Label thread.
	Vector<Label*> m_deferred_destroy;
	LabelFenceRegistry m_fence_holes;

	void RegisterFenceHole(uint64_t addr, uint64_t bytes);
};

static LabelManager* g_label_manager = nullptr;

LabelFenceRegistrationStatus LabelFenceRegistry::Register(uint64_t addr, uint64_t bytes)
{
	if (bytes == 0 || bytes > UINT64_MAX - addr)
	{
		return LabelFenceRegistrationStatus::InvalidArgument;
	}

	const auto [hole, inserted] = m_holes.try_emplace({addr, addr + bytes});
	EXIT_IF(hole->second.pending == UINT64_MAX);
	hole->second.pending++;
	m_max_bytes = std::max(m_max_bytes, bytes);
	return inserted ? LabelFenceRegistrationStatus::Inserted : LabelFenceRegistrationStatus::AlreadyRegistered;
}

LabelFenceRegistry::Holes::const_iterator LabelFenceRegistry::FirstCandidate(uint64_t addr) const
{
	return m_holes.lower_bound({addr > m_max_bytes ? addr - m_max_bytes : 0u, 0u});
}

LabelFenceReleaseStatus LabelFenceRegistry::ReleaseAllocation(uint64_t addr, uint64_t bytes)
{
	if (bytes == 0 || bytes > UINT64_MAX - addr)
	{
		return LabelFenceReleaseStatus::InvalidArgument;
	}

	const uint64_t end   = addr + bytes;
	const auto     first = FirstCandidate(addr);
	auto           last  = first;
	bool           released = false;
	for (; last != m_holes.end() && last->first.first < end; ++last)
	{
		const auto [hole_begin, hole_end] = last->first;
		if (addr >= hole_end)
		{
			continue;
		}
		if (hole_begin < addr || hole_end > end)
		{
			return LabelFenceReleaseStatus::PartialOverlap;
		}
		released = true;
	}

	if (!released)
	{
		return LabelFenceReleaseStatus::NotFound;
	}

	bool widest_released = false;
	for (auto it = first; it != last;)
	{
		const auto [hole_begin, hole_end] = it->first;
		if (hole_begin < addr || hole_end > end)
		{
			++it;
			continue;
		}
		widest_released = widest_released || hole_end - hole_begin == m_max_bytes;
		it              = m_holes.erase(it);
	}
	if (widest_released)
	{
		m_max_bytes = 0;
		for (const auto& [range, hole]: m_holes)
		{
			m_max_bytes = std::max(m_max_bytes, range.second - range.first);
		}
	}
	return LabelFenceReleaseStatus::Released;
}

void LabelFenceRegistry::Snapshot(uint64_t addr, uint64_t bytes, Vector<uint64_t>* begin, Vector<uint64_t>* end) const
{
	EXIT_IF(begin == nullptr);
	EXIT_IF(end == nullptr);
	EXIT_IF(bytes > UINT64_MAX - addr);

	begin->Clear();
	end->Clear();
	for (auto it = FirstCandidate(addr); it != m_holes.end() && it->first.first < addr + bytes; ++it)
	{
		if (addr < it->first.second)
		{
			begin->Add(it->first.first);
			end->Add(it->first.second);
		}
	}
}

void LabelManager::RegisterFenceHole(uint64_t addr, uint64_t bytes)
{
	const auto result = m_fence_holes.Register(addr, bytes);
	if (result == LabelFenceRegistrationStatus::InvalidArgument) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: result == LabelFenceRegistrationStatus::InvalidArgument condition ignored (continuing)\n"); }
}

void LabelFenceRegistry::Complete(uint64_t addr, uint64_t bytes)
{
	EXIT_IF(bytes == 0 || bytes > UINT64_MAX - addr);
	const auto hole = m_holes.find({addr, addr + bytes});
	if (hole == m_holes.end())
	{
		EXIT("Completion of unregistered label destination\n");
	}
	EXIT_IF(hole->second.pending == 0 || m_version == UINT64_MAX);
	hole->second.pending--;
	hole->second.completed_version = ++m_version;
}

void LabelFenceRegistry::SnapshotExcluded(uint64_t addr, uint64_t bytes, uint64_t acquired_version, Vector<uint64_t>* begin,
                                          Vector<uint64_t>* end) const
{
	EXIT_IF(begin == nullptr || end == nullptr);
	EXIT_IF(bytes > UINT64_MAX - addr);
	begin->Clear();
	end->Clear();
	for (auto it = FirstCandidate(addr); it != m_holes.end() && it->first.first < addr + bytes; ++it)
	{
		if (addr >= it->first.second)
		{
			continue;
		}
		if (it->second.pending != 0 || it->second.completed_version > acquired_version)
		{
			begin->Add(it->first.first);
			end->Add(it->first.second);
		}
	}
}

bool LabelFenceRegistry::NeedsUpload(uint64_t addr, uint64_t bytes, uint64_t acquired_version) const
{
	EXIT_IF(bytes == 0 || bytes > UINT64_MAX - addr);
	for (auto it = FirstCandidate(addr); it != m_holes.end() && it->first.first < addr + bytes; ++it)
	{
		if (addr < it->first.second && it->second.completed_version > acquired_version)
		{
			return true;
		}
	}
	return false;
}

void LabelStoragePublication::Upload(const LabelFenceRegistry& registry, void* gpu_dst, const void* guest_src, uint64_t size,
                                      const std::vector<GpuByteRun>& runs, GpuWritebackPageCache* page_cache)
{
	EXIT_IF(gpu_dst == nullptr || guest_src == nullptr || page_cache == nullptr || size == 0 || runs.empty());
	const auto base = reinterpret_cast<uint64_t>(guest_src);
	EXIT_IF(size > UINT64_MAX - base);
	const bool whole = runs.size() == 1u && runs[0].offset == 0u && runs[0].bytes == size;
	for (const auto& run: runs)
	{
		EXIT_IF(run.bytes == 0u || run.offset > size || run.bytes > size - run.offset);
		if (gpu_dst != guest_src)
		{
			std::memcpy(static_cast<uint8_t*>(gpu_dst) + run.offset, static_cast<const uint8_t*>(guest_src) + run.offset, run.bytes);
		}
		if (!whole)
		{
			page_cache->Refresh(gpu_dst, run);
		}
	}
	if (whole)
	{
		page_cache->Reset(gpu_dst, size);
	}
	m_version = registry.Version();
	m_fences.clear();
	m_cpu_conflict = false;
	Vector<uint64_t> begin;
	Vector<uint64_t> end;
	registry.Snapshot(base, size, &begin, &end);
	for (uint32_t i = 0; i < begin.Size(); ++i)
	{
		const auto first = std::max(base, begin.At(i));
		const auto last = std::min(base + size, end.At(i));
		if (first >= last) { continue; }
		FenceBaseline fence;
		fence.offset = first - base;
		fence.word_size = end.At(i) - begin.At(i) == sizeof(uint64_t) ? sizeof(uint64_t) : sizeof(uint32_t);
		fence.whole_words = end.At(i) - begin.At(i) == sizeof(uint64_t)
		                        ? first == begin.At(i) && last == end.At(i)
		                        : (first - begin.At(i)) % sizeof(uint32_t) == 0 && (last - first) % sizeof(uint32_t) == 0;
		const auto* source = static_cast<const uint8_t*>(gpu_dst) + fence.offset;
		fence.bytes.assign(source, source + (last - first));
		m_fences.push_back(std::move(fence));
	}
}

bool LabelStoragePublication::NeedsUpload(const LabelFenceRegistry& registry, uint64_t addr, uint64_t size) const
{
	return m_cpu_conflict || registry.NeedsUpload(addr, size, m_version);
}

template <typename T> static bool PublishFenceWord(uint64_t address, const uint8_t* before, const uint8_t* after)
{
	static_assert(sizeof(std::atomic<T>) == sizeof(T));
	static_assert(alignof(std::atomic<T>) <= alignof(T));
	static_assert(std::atomic<T>::is_always_lock_free);
	T expected = 0;
	T desired = 0;
	std::memcpy(&expected, before, sizeof(T));
	std::memcpy(&desired, after, sizeof(T));
	// Guest stores are native memory accesses. Use the same lock-free atomic
	// guest-memory convention as the libc atomic HLE, rather than a check/copy
	// window in which a newer CPU store could be overwritten.
	return reinterpret_cast<std::atomic<T>*>(address)->compare_exchange_strong(expected, desired, std::memory_order_seq_cst);
}

GpuWritebackResult LabelStoragePublication::Copy(const LabelFenceRegistry& registry, void* guest_dst, const void* gpu_src,
                                                  uint64_t size, GpuWritebackPageCache* page_cache,
                                                  GpuWritebackPageCache::NotifyWriteFunc notify_write, void* notify_opaque)
{
	EXIT_IF(guest_dst == nullptr || gpu_src == nullptr || page_cache == nullptr);
	const auto base = reinterpret_cast<uint64_t>(guest_dst);
	EXIT_IF(size == 0 || size > UINT64_MAX - base);
	Vector<uint64_t> begin;
	Vector<uint64_t> end;
	// Bulk page copies always retain the holes. Eligible words are published
	// separately by CAS, making a concurrent CPU store authoritative as well.
	registry.Snapshot(base, size, &begin, &end);
	auto result = page_cache->CopyChangedPages(guest_dst, gpu_src, size, begin.GetData(), end.GetData(),
	                                           static_cast<int>(begin.Size()), notify_write, notify_opaque);
	registry.SnapshotExcluded(base, size, m_version, &begin, &end);
	if (m_cpu_conflict) { return result; }
	for (auto& fence: m_fences)
	{
		EXIT_IF(fence.offset > size || fence.bytes.size() > size - fence.offset);
		const uint64_t word_size = fence.word_size;
		if (!fence.whole_words || (base + fence.offset) % word_size != 0 || fence.bytes.size() % word_size != 0)
		{
			// A clipped or unaligned label has no proven whole-word atomic host
			// publication here. Retain its protection instead of splitting a store.
			continue;
		}
		for (uint64_t offset = 0; offset < fence.bytes.size(); offset += word_size)
		{
			const uint64_t address = base + fence.offset + offset;
			bool wider_word = false;
			if (word_size == sizeof(uint32_t))
			{
				for (const auto& other: m_fences)
				{
					if (other.word_size == sizeof(uint64_t) && base + other.offset < address + word_size &&
					    address < base + other.offset + other.bytes.size())
					{
						wider_word = true;
						break;
					}
				}
			}
			// Never publish a dword first and then discover a CPU conflict in the
			// overlapping qword. The widest known store owns that atomic decision.
			if (wider_word) { continue; }
			uint8_t desired[sizeof(uint64_t)] {};
			std::memcpy(desired, fence.bytes.data() + offset, word_size);
			bool changed = false;
			for (uint64_t byte = 0; byte < word_size; ++byte)
			{
				const uint64_t byte_address = address + byte;
				bool excluded = false;
				for (uint32_t i = 0; i < begin.Size(); ++i)
				{
					if (begin.At(i) <= byte_address && byte_address < end.At(i)) { excluded = true; break; }
				}
				if (!excluded)
				{
					const auto value = static_cast<const uint8_t*>(gpu_src)[fence.offset + offset + byte];
					changed = changed || value != desired[byte];
					desired[byte] = value;
				}
			}
			if (!changed) { continue; }
			notify_write(notify_opaque, address, word_size);
			const auto* expected = fence.bytes.data() + offset;
			const bool published = word_size == sizeof(uint64_t) ? PublishFenceWord<uint64_t>(address, expected, desired)
			                                                       : PublishFenceWord<uint32_t>(address, expected, desired);
			if (!published)
			{
				// Do not retry a stale GPU delta after a CPU ABA. The next genuinely
				// quiescent use must acquire fresh guest bytes by uploading again.
				m_cpu_conflict = true;
				return result;
			}
			result.content_changed = true;
			// Overlapping 32/64-bit reservations share the same guest bytes; a
			// successful publication is not a CPU conflict for the other view.
			for (auto& other: m_fences)
			{
				const uint64_t first = std::max(address, base + other.offset);
				const uint64_t last = std::min(address + word_size, base + other.offset + other.bytes.size());
				if (first < last)
				{
					std::memcpy(other.bytes.data() + (first - base - other.offset), desired + (first - address), last - first);
				}
			}
		}
	}
	return result;
}

bool LabelStoragePublication::AdoptUniform(uint64_t guest_addr, uint64_t size, const GpuWritebackPageCache::UniformWords& words,
                                           GpuWritebackPageCache* page_cache, GpuWritebackPageCache::NotifyWriteFunc notify_write,
                                           void* notify_opaque, GpuWritebackResult* result)
{
	EXIT_IF(page_cache == nullptr || notify_write == nullptr || result == nullptr || size == 0 || guest_addr > UINT64_MAX - size);
	if (!m_fences.empty() || m_cpu_conflict || size % GpuWritebackPageCache::kUniformRecordBytes != 0u)
	{
		return false;
	}
	*result = {};
	if (page_cache->AdoptUniform(words, size))
	{
		// The device wrote through a physical alias; the dirty tracker saw no fault.
		notify_write(notify_opaque, guest_addr, size);
		result->content_changed = true;
		result->changed_pages   = (size + 4095u) / 4096u;
	}
	return true;
}

bool LabelStoragePublication::AdoptDevice(uint64_t guest_addr, const void* gpu_src, uint64_t size, GpuWritebackPageCache* page_cache,
                                          GpuWritebackPageCache::NotifyWriteFunc notify_write, void* notify_opaque,
                                          GpuWritebackResult* result)
{
	EXIT_IF(gpu_src == nullptr || page_cache == nullptr || notify_write == nullptr || result == nullptr || size == 0 ||
	        guest_addr > UINT64_MAX - size);
	if (!m_fences.empty() || m_cpu_conflict)
	{
		return false;
	}
	*result = page_cache->AdoptChangedPages(guest_addr, gpu_src, size, notify_write, notify_opaque);
	return true;
}

void LabelManager::FireCallbacks(const Vector<LabelCallbacks>& fired_labels)
{
	static const bool eop_trace = (std::getenv("KYTY_EOP_TRACE") != nullptr);
	Vector<bool>      allow_store;

	// Phase 1: side effects that may write guest memory (WriteBack / GDS).
	// Defer EOP stores so a later WriteBack cannot zero an earlier fence
	// (WaitRegMem64 timeout val=0 ref=1).
	for (auto& label: fired_labels)
	{
		bool write = true;
		if (label.callback_1 != nullptr)
		{
			write = label.callback_1(label.submission, label.args);
		}
		allow_store.Add(write);
	}

	// Phase 2: publish EOP fence values after all WriteBacks. The allocation
	// check takes the GPU memory lock, which the release path takes before this
	// manager's mutex; validate first, then store under the publication lock.
	for (int i = 0; i < static_cast<int>(fired_labels.Size()); i++)
	{
		auto&      label   = fired_labels.At(i);
		const bool wants64 = allow_store.At(i) && label.dst_gpu_addr64 != nullptr;
		const bool wants32 = allow_store.At(i) && label.dst_gpu_addr32 != nullptr;
		const bool store64 =
		    wants64 && (!label.dst_tracked || GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(label.dst_gpu_addr64), sizeof(uint64_t)) ==
		                                       GpuMemoryRangeValidationStatus::Valid);
		const bool store32 =
		    wants32 && (!label.dst_tracked || GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(label.dst_gpu_addr32), sizeof(uint32_t)) ==
		                                       GpuMemoryRangeValidationStatus::Valid);
		{
			Core::LockGuard publication_lock(m_mutex);
			if (store64)
			{
				*label.dst_gpu_addr64 = label.value64;

				KYTY_LOG_DEBUG(FG_BRIGHT_GREEN "EndOfPipe Signal!!! [0x%016" PRIx64 "] <- 0x%016" PRIx64 "\n" FG_DEFAULT,
				               reinterpret_cast<uint64_t>(label.dst_gpu_addr64), label.value64);
			}
			if (store32)
			{
				*label.dst_gpu_addr32 = label.value32;

				KYTY_LOG_DEBUG(FG_BRIGHT_GREEN "EndOfPipe Signal!!! [0x%016" PRIx64 "] <- 0x%08" PRIx32 "\n" FG_DEFAULT,
				               reinterpret_cast<uint64_t>(label.dst_gpu_addr32), label.value32);
			}
			if (label.store_bytes != 0)
			{
				const auto address = label.dst_gpu_addr64 != nullptr ? reinterpret_cast<uint64_t>(label.dst_gpu_addr64)
				                                                       : reinterpret_cast<uint64_t>(label.dst_gpu_addr32);
				m_fence_holes.Complete(address, label.store_bytes);
			}
		}
		if ((wants64 && !store64) || (wants32 && !store32))
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: label destination released before publication, write skipped\n");
		}
	}

	// Phase 3: interrupts / flips that depend on fence memory being visible.
	uint32_t interrupt_cbs = 0;
	for (auto& label: fired_labels)
	{
		if (label.callback_2 != nullptr)
		{
			interrupt_cbs++;
			label.callback_2(label.submission, label.args);
		}
	}

	if (eop_trace && !fired_labels.IsEmpty())
	{
		static std::atomic<uint32_t> fire_logs {0};
		const uint32_t               n = fire_logs.fetch_add(1);
		if (n < 128u)
		{
			uint32_t fence32 = 0;
			uint32_t fence64 = 0;
			uint32_t flip_only = 0;
			for (int i = 0; i < static_cast<int>(fired_labels.Size()); i++)
			{
				const auto& label = fired_labels.At(i);
				if (label.dst_gpu_addr64 != nullptr)
				{
					fence64++;
				} else if (label.dst_gpu_addr32 != nullptr)
				{
					fence32++;
				} else if (label.callback_1 != nullptr)
				{
					flip_only++;
				}
			}
			KYTY_LOG_DEBUG(
			             "EOP_FIRE labels=%u interrupt_cbs=%u fence32=%u fence64=%u flip_only=%u\n",
			             static_cast<unsigned>(fired_labels.Size()), interrupt_cbs, fence32, fence64, flip_only);
			// Last few fires before a present cliff: dump published fence words.
			if (n >= 96u)
			{
				for (int i = 0; i < static_cast<int>(fired_labels.Size()); i++)
				{
					if (!allow_store.At(i))
					{
						continue;
					}
					const auto& label = fired_labels.At(i);
					if (label.dst_gpu_addr64 != nullptr &&
					    (!label.dst_tracked ||
					     GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(label.dst_gpu_addr64), sizeof(uint64_t)) ==
					         GpuMemoryRangeValidationStatus::Valid))
					{
						KYTY_LOG_DEBUG( "EOP_FENCE64 addr=0x%016" PRIx64 " val=0x%016" PRIx64 "\n",
						             reinterpret_cast<uint64_t>(label.dst_gpu_addr64), *label.dst_gpu_addr64);
					}
					if (label.dst_gpu_addr32 != nullptr &&
					    (!label.dst_tracked ||
					     GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(label.dst_gpu_addr32), sizeof(uint32_t)) ==
					         GpuMemoryRangeValidationStatus::Valid))
					{
						KYTY_LOG_DEBUG( "EOP_FENCE32 addr=0x%016" PRIx64 " val=0x%08" PRIx32 "\n",
						             reinterpret_cast<uint64_t>(label.dst_gpu_addr32), *label.dst_gpu_addr32);
					}
				}
			}
		}
	}
}

void LabelManager::ThreadRun(void* data)
{
	auto* manager = static_cast<LabelManager*>(data);

	for (;;)
	{
		manager->m_mutex.Lock();

		int active_count = 0;

		Vector<Label*>         deleted_labels;
		Vector<Label*>         deferred_destroy;
		Vector<LabelCallbacks> fired_labels;

		for (auto& label: manager->m_labels)
		{
			if (label->status == LabelStatus::Active || label->status == LabelStatus::ActiveDeleted)
			{
				// Bound labels become visible only after their exact submission
				// fence completes. Event polling is retained solely for any
				// legacy unbound label and is never authoritative for a bound EOP.
				if (manager->m_submission_labels.IsBound(reinterpret_cast<uint64_t>(label)))
				{
					continue;
				}
				active_count++;

				if (vkGetEventStatus(label->device, label->event) == VK_EVENT_SET)
				{
					if (label->status == LabelStatus::ActiveDeleted)
					{
						deleted_labels.Add(label);
					}

					label->status = LabelStatus::NotActive;

					fired_labels.Add(label->callbacks);
				}
			}
		}

		for (auto& label: manager->m_deferred_destroy)
		{
			deferred_destroy.Add(label);
		}
		manager->m_deferred_destroy.Clear();

		if (active_count == 0 && deferred_destroy.IsEmpty())
		{
			manager->m_cond_var.Wait(&manager->m_mutex);
		}

		for (auto& label: deleted_labels)
		{
			bool removed = manager->Remove(label);
			if (!removed) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !removed condition ignored (continuing)\n"); }
		}

		manager->m_mutex.Unlock();

		for (auto& label: deleted_labels)
		{
			Destroy(label);
		}
		for (auto& label: deferred_destroy)
		{
			Destroy(label);
		}

		manager->FireCallbacks(fired_labels);

		Core::Thread::SleepMicro(100);
	}
}

void LabelManager::DrainCompleted()
{
	Vector<LabelCallbacks> fired_labels;

	{
		Core::LockGuard lock(m_mutex);

		for (auto& label: m_labels)
		{
			if (label->status == LabelStatus::Active &&
			    !m_submission_labels.IsBound(reinterpret_cast<uint64_t>(label)) &&
			    vkGetEventStatus(label->device, label->event) == VK_EVENT_SET)
			{
				label->status = LabelStatus::NotActive;
				fired_labels.Add(label->callbacks);
			}
		}
	}

	FireCallbacks(fired_labels);
}

void LabelManager::CompleteSubmission(SubmissionId submission)
{
	EXIT_IF(submission.sequence == 0);

	Vector<LabelCallbacks> fired_labels;
	Vector<Label*>         destroy_labels;
	Vector<LabelSubmissionCompletion> completions;

	{
		Core::LockGuard lock(m_mutex);

		const auto result = m_submission_labels.TakeCompleted(submission, &completions);
		if (result != LabelSubmissionResult::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: result != LabelSubmissionResult::Success condition ignored (continuing)\n"); }

		for (const auto& completion: completions)
		{
			auto* label = reinterpret_cast<Label*>(completion.token);
			auto  index = m_labels.Find(label);
			if (!m_labels.IndexValid(index)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_labels.IndexValid(index) condition ignored (continuing)\n"); }

			const auto action = LabelForceCompleteActionFor(label->status == LabelStatus::Active,
			                                                label->status == LabelStatus::ActiveDeleted);
			if (action == LabelForceCompleteKind::Skip) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: action == LabelForceCompleteKind::Skip condition ignored (continuing)\n"); }
			const auto tracked_action = (completion.kind == LabelSubmissionCompletionKind::Destroy
			                                 ? LabelForceCompleteKind::FireDestroy
			                                 : LabelForceCompleteKind::FireKeep);
			if (action != tracked_action) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: action != tracked_action condition ignored (continuing)\n"); }

			label->status                     = LabelStatus::NotActive;
			label->exact_submission_completed = true;
			fired_labels.Add(label->callbacks);
			if (action == LabelForceCompleteKind::FireDestroy)
			{
				destroy_labels.Add(label);
			}
		}

		for (auto& label: destroy_labels)
		{
			auto index = m_labels.Find(label);
			if (!m_labels.IndexValid(index)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_labels.IndexValid(index) condition ignored (continuing)\n"); }
			m_labels.RemoveAt(index);
		}
	}

	FireCallbacks(fired_labels);

	for (auto& label: destroy_labels)
	{
		Destroy(label);
	}
}

// A write-back publishes device results the guest did not write, so it also advances the host-write epoch.
static void NotifyPublishedWrite(uint64_t address, uint64_t bytes)
{
	GpuDirtyPageTracker::NoteHostWrite();
	(void)GpuMemoryNotifyHostWrite(address, bytes);
}

GpuWritebackResult LabelManager::WriteBackCopy(void* guest_dst, const void* gpu_src, uint64_t size,
                                              GpuWritebackPageCache* page_cache, LabelStoragePublication* publication)
{
	EXIT_IF(publication == nullptr);
	// The exclusion snapshot and guest copy must be one transaction with label
	// stores. Otherwise a newer label can publish between those two operations.
	Core::LockGuard lock(m_mutex);
	const auto notify_write = [](void*, uint64_t address, uint64_t bytes) { NotifyPublishedWrite(address, bytes); };
	return publication->Copy(m_fence_holes, guest_dst, gpu_src, size, page_cache, notify_write, nullptr);
}

bool LabelManager::WriteBackAdoptUniform(uint64_t guest_addr, uint64_t size, const GpuWritebackPageCache::UniformWords& words,
                                         GpuWritebackPageCache* page_cache, LabelStoragePublication* publication,
                                         GpuWritebackResult* result)
{
	EXIT_IF(publication == nullptr);
	Core::LockGuard lock(m_mutex);
	const auto notify_write = [](void*, uint64_t address, uint64_t bytes) { NotifyPublishedWrite(address, bytes); };
	return publication->AdoptUniform(guest_addr, size, words, page_cache, notify_write, nullptr, result);
}

bool LabelManager::WriteBackAdoptDevice(uint64_t guest_addr, const void* gpu_src, uint64_t size, GpuWritebackPageCache* page_cache,
                                        LabelStoragePublication* publication, GpuWritebackResult* result)
{
	EXIT_IF(publication == nullptr);
	Core::LockGuard lock(m_mutex);
	const auto notify_write = [](void*, uint64_t address, uint64_t bytes) { NotifyPublishedWrite(address, bytes); };
	return publication->AdoptDevice(guest_addr, gpu_src, size, page_cache, notify_write, nullptr, result);
}

void LabelManager::StorageUpload(void* gpu_dst, const void* guest_src, uint64_t size, const std::vector<GpuByteRun>& runs,
                                  GpuWritebackPageCache* page_cache, LabelStoragePublication* publication)
{
	EXIT_IF(publication == nullptr);
	Core::LockGuard lock(m_mutex);
	publication->Upload(m_fence_holes, gpu_dst, guest_src, size, runs, page_cache);
}

bool LabelManager::StorageNeedsUpload(uint64_t addr, uint64_t size, const LabelStoragePublication& publication)
{
	Core::LockGuard lock(m_mutex);
	return publication.NeedsUpload(m_fence_holes, addr, size);
}

bool LabelManager::RangeHasFence(uint64_t addr, uint64_t size)
{
	Core::LockGuard  lock(m_mutex);
	Vector<uint64_t> begin;
	Vector<uint64_t> end;
	m_fence_holes.Snapshot(addr, size, &begin, &end);
	return !begin.IsEmpty();
}

void LabelManager::ReleaseMappedRange(uint64_t addr, uint64_t bytes)
{
	Core::LockGuard lock(m_mutex);
	const auto      result = m_fence_holes.ReleaseAllocation(addr, bytes);
	if (result == LabelFenceReleaseStatus::InvalidArgument || result == LabelFenceReleaseStatus::PartialOverlap)
	{
		EXIT("Label fence allocation release failed: address=0x%016" PRIx64 ", size=0x%016" PRIx64 ", status=%u\n", addr, bytes,
		     static_cast<uint32_t>(result));
	}
}

Label* LabelManager::Create64(GraphicContext* ctx, uint64_t* dst_gpu_addr, uint64_t value, LabelCallback callback_1,
                              LabelCallback callback_2, const uint64_t* args)
{
	EXIT_IF(ctx == nullptr);
	EXIT_IF(args == nullptr);

	const bool dst_tracked =
	    dst_gpu_addr != nullptr && GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(dst_gpu_addr), sizeof(uint64_t)) ==
	                                   GpuMemoryRangeValidationStatus::Valid;

	Core::LockGuard lock(m_mutex);

	auto* label = new Label;

	label->status                   = LabelStatus::New;
	label->callbacks.dst_gpu_addr64 = dst_gpu_addr;
	label->callbacks.value64        = value;
	label->callbacks.dst_gpu_addr32 = nullptr;
	label->callbacks.value32        = 0;
	label->callbacks.store_bytes    = dst_gpu_addr == nullptr ? 0 : sizeof(uint64_t);
	label->callbacks.dst_tracked    = dst_tracked;
	label->event                    = nullptr;
	label->device                   = ctx->device;
	label->callbacks.callback_1     = callback_1;
	label->callbacks.callback_2     = callback_2;
	label->cp                       = nullptr;

	for (int i = 0; i < LABEL_ARGS_MAX; i++)
	{
		label->callbacks.args[i] = args[i];
	}

	if (dst_gpu_addr != nullptr)
	{
		RegisterFenceHole(reinterpret_cast<uint64_t>(dst_gpu_addr), 8u);
	}

	VkEventCreateInfo create_info {};
	create_info.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
	create_info.pNext = nullptr;
	create_info.flags = 0;

	vkCreateEvent(ctx->device, &create_info, nullptr, &label->event);

	if (label->event == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: label->event == nullptr condition ignored (continuing)\n"); }

	m_labels.Add(label);

	return label;
}

Label* LabelManager::Create32(GraphicContext* ctx, uint32_t* dst_gpu_addr, uint32_t value, uint32_t dst_word_count,
                              LabelCallback callback_1, LabelCallback callback_2, const uint64_t* args)
{
	EXIT_IF(ctx == nullptr);
	EXIT_IF(args == nullptr);

	const bool dst_tracked =
	    dst_gpu_addr != nullptr && GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(dst_gpu_addr), sizeof(uint32_t)) ==
	                                   GpuMemoryRangeValidationStatus::Valid;

	Core::LockGuard lock(m_mutex);

	auto* label = new Label;

	label->status                   = LabelStatus::New;
	label->callbacks.dst_gpu_addr32 = dst_gpu_addr;
	label->callbacks.value32        = value;
	label->callbacks.dst_gpu_addr64 = nullptr;
	label->callbacks.value64        = 0;
	label->callbacks.store_bytes    = dst_gpu_addr == nullptr ? 0 : LabelDwordStoreSizeBytes(dst_word_count);
	label->callbacks.dst_tracked    = dst_tracked;
	label->event                    = nullptr;
	label->device                   = ctx->device;
	label->callbacks.callback_1     = callback_1;
	label->callbacks.callback_2     = callback_2;
	label->cp                       = nullptr;

	for (int i = 0; i < LABEL_ARGS_MAX; i++)
	{
		label->callbacks.args[i] = args[i];
	}

	if (dst_gpu_addr != nullptr && dst_word_count != 0)
	{
		RegisterFenceHole(reinterpret_cast<uint64_t>(dst_gpu_addr), LabelDwordStoreSizeBytes(dst_word_count));
	}

	VkEventCreateInfo create_info {};
	create_info.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;
	create_info.pNext = nullptr;
	create_info.flags = 0;

	vkCreateEvent(ctx->device, &create_info, nullptr, &label->event);

	if (label->event == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: label->event == nullptr condition ignored (continuing)\n"); }

	m_labels.Add(label);

	return label;
}

bool LabelManager::Remove(Label* label)
{
	EXIT_IF(label == nullptr);
	EXIT_IF(label->event == nullptr);
	EXIT_IF(label->device == nullptr);

	Core::LockGuard lock(m_mutex);

	auto index = m_labels.Find(label);

	if (!m_labels.IndexValid(index)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_labels.IndexValid(index) condition ignored (continuing)\n"); }

	if (label->status != LabelStatus::NotActive && label->status != LabelStatus::Active) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: label->status != LabelStatus::NotActive && label->status != LabelStatus::Active condition ignored (continuing)\n"); }

	if (label->status == LabelStatus::Active)
	{
		const auto result = m_submission_labels.MarkDeleted(reinterpret_cast<uint64_t>(label));
		if (result != LabelSubmissionResult::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: result != LabelSubmissionResult::Success condition ignored (continuing)\n"); }
		label->status = LabelStatus::ActiveDeleted;

		return false;
	}

	m_labels.RemoveAt(index);

	return true;
}

void LabelManager::Destroy(Label* label)
{
	EXIT_IF(label == nullptr);
	EXIT_IF(label->event == nullptr);
	EXIT_IF(label->device == nullptr);
	EXIT_IF(label->cp == nullptr);

	if (!label->exact_submission_completed)
	{
		// Legacy/unbound event polling proves only that vkCmdSetEvent executed;
		// it does not prove that every later command referencing the event has
		// completed. Exact-bound labels arrive here only after their fence.
		GraphicsRunCommandProcessorWait(label->cp);
	}

	vkDestroyEvent(label->device, label->event, nullptr);

	delete label;
}

void LabelManager::Delete(Label* label)
{
	if (Remove(label))
	{
		Destroy(label);
	}
}

void LabelManager::Set(CommandBuffer* buffer, Label* label)
{
	EXIT_IF(label == nullptr);
	EXIT_IF(buffer == nullptr);
	EXIT_IF(buffer->IsInvalid());
	EXIT_IF(label->event == nullptr);
	EXIT_IF(label->device == nullptr);

	Core::LockGuard lock(m_mutex);

	auto index = m_labels.Find(label);

	if (!m_labels.IndexValid(index)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_labels.IndexValid(index) condition ignored (continuing)\n"); }

	if (label->status != LabelStatus::New && label->status != LabelStatus::NotActive) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: label->status != LabelStatus::New && label->status != LabelStatus::NotActive condition ignored (continuing)\n"); }
	if (label->status == LabelStatus::NotActive && label->callbacks.store_bytes != 0)
	{
		const auto address = label->callbacks.dst_gpu_addr64 != nullptr ? reinterpret_cast<uint64_t>(label->callbacks.dst_gpu_addr64)
		                                                                 : reinterpret_cast<uint64_t>(label->callbacks.dst_gpu_addr32);
		RegisterFenceHole(address, label->callbacks.store_bytes);
	}

	SubmissionId submission;
	if (!buffer->GetSubmissionId(&submission)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !buffer->GetSubmissionId(&submission) condition ignored (continuing)\n"); }
	const auto bind_result = m_submission_labels.Bind(reinterpret_cast<uint64_t>(label), submission);
	if (bind_result != LabelSubmissionResult::Success) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bind_result != LabelSubmissionResult::Success condition ignored (continuing)\n"); }

	label->callbacks.submission          = submission;
	label->status                        = LabelStatus::Active;
	label->exact_submission_completed = false;

	EXIT_IF(label->event == nullptr);

	label->cp = buffer->GetParent();

	auto* vk_buffer = buffer->RecordOutsideRenderPassSync();

	if (vk_buffer == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: vk_buffer == nullptr condition ignored (continuing)\n"); }

	vkResetEvent(label->device, label->event);
	vkCmdSetEvent(vk_buffer, label->event, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

	m_cond_var.Signal();
}

void LabelInit()
{
	EXIT_IF(g_label_manager != nullptr);

	g_label_manager = new LabelManager;
}

Label* LabelCreate64(GraphicContext* ctx, uint64_t* dst_gpu_addr, uint64_t value, LabelCallback callback_1,
                     LabelCallback callback_2, const uint64_t* args)
{
	EXIT_IF(g_label_manager == nullptr);

	return g_label_manager->Create64(ctx, dst_gpu_addr, value, callback_1, callback_2, args);
}

Label* LabelCreate32(GraphicContext* ctx, uint32_t* dst_gpu_addr, uint32_t value, uint32_t dst_word_count,
                     LabelCallback callback_1, LabelCallback callback_2, const uint64_t* args)
{
	EXIT_IF(g_label_manager == nullptr);

	return g_label_manager->Create32(ctx, dst_gpu_addr, value, dst_word_count, callback_1, callback_2, args);
}

void LabelDelete(Label* label)
{
	EXIT_IF(g_label_manager == nullptr);

	g_label_manager->Delete(label);
}

void LabelSet(CommandBuffer* buffer, Label* label)
{
	EXIT_IF(g_label_manager == nullptr);

	g_label_manager->Set(buffer, label);
}

void LabelDrainCompleted()
{
	EXIT_IF(g_label_manager == nullptr);

	g_label_manager->DrainCompleted();
}

void LabelCompleteSubmission(SubmissionId submission)
{
	EXIT_IF(g_label_manager == nullptr);

	g_label_manager->CompleteSubmission(submission);
}

GpuWritebackResult LabelWriteBackCopy(void* guest_dst, const void* gpu_src, uint64_t size,
                                     GpuWritebackPageCache* page_cache, LabelStoragePublication* publication)
{
	EXIT_IF(g_label_manager == nullptr);

	return g_label_manager->WriteBackCopy(guest_dst, gpu_src, size, page_cache, publication);
}

bool LabelWriteBackAdoptUniform(uint64_t guest_addr, uint64_t size, const GpuWritebackPageCache::UniformWords& words,
                                GpuWritebackPageCache* page_cache, LabelStoragePublication* publication, GpuWritebackResult* result)
{
	EXIT_IF(g_label_manager == nullptr);
	return g_label_manager->WriteBackAdoptUniform(guest_addr, size, words, page_cache, publication, result);
}

bool LabelWriteBackAdoptDevice(uint64_t guest_addr, const void* gpu_src, uint64_t size, GpuWritebackPageCache* page_cache,
                               LabelStoragePublication* publication, GpuWritebackResult* result)
{
	EXIT_IF(g_label_manager == nullptr);
	return g_label_manager->WriteBackAdoptDevice(guest_addr, gpu_src, size, page_cache, publication, result);
}

void LabelStorageUpload(void* gpu_dst, const void* guest_src, uint64_t size, const std::vector<GpuByteRun>& runs,
                        GpuWritebackPageCache* page_cache, LabelStoragePublication* publication)
{
	EXIT_IF(g_label_manager == nullptr);
	g_label_manager->StorageUpload(gpu_dst, guest_src, size, runs, page_cache, publication);
}

bool LabelStorageNeedsUpload(uint64_t addr, uint64_t size, const LabelStoragePublication& publication)
{
	EXIT_IF(g_label_manager == nullptr);
	return g_label_manager->StorageNeedsUpload(addr, size, publication);
}

bool LabelRangeHasFence(uint64_t addr, uint64_t size)
{
	EXIT_IF(g_label_manager == nullptr);
	return g_label_manager->RangeHasFence(addr, size);
}

void LabelReleaseMappedRange(uint64_t addr, uint64_t bytes)
{
	EXIT_IF(g_label_manager == nullptr);

	g_label_manager->ReleaseMappedRange(addr, bytes);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
