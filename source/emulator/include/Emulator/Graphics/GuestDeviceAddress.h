#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GUESTDEVICEADDRESS_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GUESTDEVICEADDRESS_H_

#include "Emulator/Common.h"
#include "Emulator/Graphics/GpuSubmissionTracker.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

struct VkBuffer_T;
struct VkCommandBuffer_T;
struct VkDeviceMemory_T;

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

struct GraphicContext;
struct VulkanBuffer;
struct GuestInPlaceWindow;
struct GpuMemoryStoragePublication;
struct GpuMemoryStorageWriteIdentity;
struct GpuMemoryStorageSnapshot;

// Guest GPU-visible mappings imported as host-pointer device memory, so a
// shader can dereference a computed guest address. Guest and host virtual
// addresses are identical; a device-resident table translates guest ranges to
// device addresses. The table starts with kGuestDeviceAddressNullBytes of
// zeros, the target of any unmapped guest address, followed by (count + 1)
// 1-based entries of eight dwords (entry 0 is all zeros, entries 1..count hold
// {guest_base, size, device, span}), followed by a 4-level branchless radix
// word pool (GuestDeviceAddressBuildRadix) covering 48-bit guest addresses:
//   L0: bits [47:36] (4096 slots, 64 GiB each)
//   L1: bits [35:21] (32768 slots, 2 MiB each)
//   L2: bits [20:12] (512 slots, 4 KiB each)
//   L3: bits [11:2]  (1024 slots, 4 bytes each, only for pages with sub-page overlays)
// A miss reads at most 128 bytes of the zero prefix, so the prefix also holds,
// at kGuestDeviceAddressDirectoryHeaderOffset, the radix header:
//   {radix_byte_offset_lo, radix_byte_offset_hi, root_word_offset, store_flags_byte_offset}
// The store flags hold one dword per entry (0..count): nonzero when the entry
// imports the guest's own direct-memory pages, so a device store through it
// reaches guest memory. Snapshot and overlay entries are copies and hold 0.
constexpr uint32_t kGuestDeviceAddressEntryDwords           = 8;
constexpr uint32_t kGuestDeviceAddressNullBytes             = 256;
constexpr uint32_t kGuestDeviceAddressPageBytes             = 4096;
constexpr uint32_t kGuestDeviceAddressDirectoryHeaderOffset = 128;
constexpr uint32_t kGuestDeviceAddressRadixLeafBit          = 0x80000000u;
constexpr uint32_t kGuestDeviceAddressRadixRootOffset       = 4u;

// One table entry as the device reads it.
struct GuestDeviceAddressEntry
{
	uint64_t guest  = 0;
	uint64_t size   = 0;
	uint64_t device = 0;
	uint64_t span   = 0;
};

// Builds the 4-level radix word pool for `count` disjoint sorted entries.
// Words [0..3] are always zero (miss/leaf sink); when `count > 0`, the L0 root
// table starts at word offset kGuestDeviceAddressRadixRootOffset.
[[nodiscard]] std::vector<uint32_t> GuestDeviceAddressBuildRadix(const GuestDeviceAddressEntry* entries, uint32_t count);

// `entries` with the bytes of each of `overlays` cut out and translated by the
// overlay instead. Inputs and result are sorted by guest base and disjoint; an
// entry's remaining pieces keep translating from its own device range. A load
// that starts before an overlay and runs into it still reads the entry.
[[nodiscard]] std::vector<GuestDeviceAddressEntry> GuestDeviceAddressOverlayEntries(const std::vector<GuestDeviceAddressEntry>& entries,
                                                                                   const std::vector<GuestDeviceAddressEntry>& overlays);

struct GuestDeviceAddressTable
{
	uint64_t address     = 0;
	uint32_t entry_count = 0;
	// The entries the device table holds, for translations resolved at bind.
	std::shared_ptr<const std::vector<GuestDeviceAddressEntry>> entries;
	// Device address of the GuestDeviceStoreReport of a dispatch that stores
	// through guest addresses; 0 otherwise.
	uint64_t store_report = 0;
};

// What one dispatch stored through guest device addresses, written by the
// device: word 0 holds kGuestDeviceStoreFault when a store found no writable
// entry, words 2..3 the guest address of one such store, and from byte
// kGuestDeviceStoreReportHeaderBytes, for each table entry (0..count), the
// pages {first, end} it stored, relative to the entry's guest base.
constexpr uint32_t kGuestDeviceStoreReportHeaderBytes = 16;
constexpr uint32_t kGuestDeviceStoreFault             = 1;

struct GuestDeviceStoreReport
{
	VkBuffer_T*       buffer = nullptr;
	VkDeviceMemory_T* memory = nullptr;
	uint32_t*         words  = nullptr;
	uint64_t          device = 0;
	uint32_t          shader = 0; // checksum named when the report exits
	std::shared_ptr<const std::vector<GuestDeviceAddressEntry>> entries;
};

// Allocates the cleared report of one dispatch reading `table`.
[[nodiscard]] bool GuestDeviceStoreReportCreate(GraphicContext* ctx, const GuestDeviceAddressTable& table, uint32_t shader,
                                                GuestDeviceStoreReport* report);
// Frees a report whose dispatch was not recorded or has completed.
void GuestDeviceStoreReportDestroy(GraphicContext* ctx, GuestDeviceStoreReport* report);
// After the dispatch completed: announces the stored guest pages as host
// writes, then frees the report. Exits when a store found no writable guest
// page, or landed on pages a GPU object holds a result for that the guest
// does not show, which would overwrite it.
void GuestDeviceStoreReportConsume(GraphicContext* ctx, GuestDeviceStoreReport* report);

// The run of bytes from `guest` that `table` translates contiguously: every
// access of `bytes` at offset `o` with o + bytes <= *window_bytes translates to
// *device + o, as the device lookup does. *window_bytes is 0 when no entry
// holds `guest`, and saturates at the largest 32-bit count.
void GuestDeviceAddressWindow(const GuestDeviceAddressTable& table, uint64_t guest, uint64_t* device, uint32_t* window_bytes);

enum class GuestDeviceAddressPrepareResult: uint8_t
{
	Ready,
	PendingReader,
	Failed,
};

// A load of `bytes` at `offset` into a chunk matches only when it starts in
// the guest `size` and ends inside the imported `span`. An access that would
// walk off the allocation misses, instead of faulting the device.
[[nodiscard]] constexpr bool GuestDeviceAddressAccessFits(uint64_t size, uint64_t span, uint64_t offset, uint64_t bytes)
{
	if (bytes == 0 || offset >= size || offset >= span || bytes > span - offset)
	{
		return false;
	}
	return true;
}

// Bookkeeping only; safe to call from the kernel mapping path. A range that
// views the kernel's physical backing is rescanned for newly resident pages
// only when that backing's population changed; any other range on every
// preparation. Untouched pages read as zero, like the table's null target.
void GuestDeviceAddressRegisterRange(uint64_t vaddr, uint64_t size, bool physical_backing);

// Marks a point after which guest memory may hold pages the GPU must see: a
// command-processor run begins or ends, or a packet other than a register write
// or a direct draw completed, or the emulator wrote guest memory back. The
// physical population is queried again only after such a point or an announced
// host write (GpuDirtyPageTracker::HostWriteEpoch), so a page first touched by
// the guest is imported by the first preparation after the guest orders it.
void GuestDeviceAddressNoteOrderingPoint() noexcept;

// Must run with GPU submissions quiesced: drops the imports overlapping the
// range (its protection or contents may have changed); they are imported
// again on the next use. The range stays registered.
void GuestDeviceAddressInvalidateRangeQuiesced(GraphicContext* ctx, uint64_t vaddr, uint64_t size);

// Must run with GPU submissions quiesced: destroys imports of the range and
// every table still retained in the retirement list.
void GuestDeviceAddressReleaseRangeQuiesced(GraphicContext* ctx, uint64_t vaddr, uint64_t size);

// True when a registered range overlaps [vaddr, vaddr + size).
bool GuestDeviceAddressOverlapsRegisteredRange(uint64_t vaddr, uint64_t size);

// Writes back GPU results held in Kyty storage-buffer objects over every
// registered range, so a shader dereferencing guest pointers reads the
// current guest memory. Call before recording such a dispatch on `consumer`.
// Results already published to the imported view on that queue are skipped.
// True: the reader must first wait for `dependency` (GpuMemoryWriteBackStorageRanges).
[[nodiscard]] bool GuestDeviceAddressWriteBack(GraphicContext* ctx, GpuQueueId consumer,
                                               SubmissionId* dependency);

// True when a registered range still waits for GPU results held outside storage
// buffers (GpuMemoryPendingWriteBackOutsideStorage). Storage results reach
// device-address readers through GuestDeviceAddressPendingWriteBack; these need
// the processor write-back before the reader is recorded.
[[nodiscard]] bool GuestDeviceAddressPendingWriteBackOutsideStorage();

// The imported buffer over the guest pages of [vaddr, vaddr + size) and the range's
// offset in it, so a draw fetches the guest's bytes without a copy. False: the range
// is not inside one imported run of direct memory. The buffer lives until its range
// is released or invalidated, which runs with submissions quiesced. `device`, when
// given, receives the device address of vaddr.
[[nodiscard]] bool GuestDeviceAddressResolveDrawInput(const GraphicContext* ctx, uint64_t vaddr,
                                                      uint64_t size, VkBuffer_T** buffer,
                                                      uint64_t* offset, uint64_t* device = nullptr);
// Moves whenever an imported buffer leaves the registry: a buffer
// GuestDeviceAddressResolveDrawInput returned stays valid while this is unchanged.
[[nodiscard]] uint64_t GuestDeviceAddressChunkRemovals();

// Creates `out` directly over the guest pages of [vaddr, vaddr + size), so device
// writes reach guest memory without a copy and CPU stores reach the device. False:
// the range is not one bindable run of direct memory, and `out` stays untouched.
[[nodiscard]] bool GuestDeviceAddressBindInPlace(GraphicContext* ctx, uint64_t vaddr, uint64_t size, uint32_t usage,
                                                 VulkanBuffer* out, GuestInPlaceWindow* window,
                                                 bool allow_sub_offset = false, bool allow_unaligned_write = false);
void               GuestDeviceAddressReleaseInPlace(GraphicContext* ctx, const GuestInPlaceWindow& window);

// The caller holds the render recording lock through the later write-back.
// Wait for a returned dependency only after releasing recording locks, then retry.
// With `publishable`, results the caller can publish in the consumer's queue order
// (GuestDeviceAddressRecordPublication) are listed there instead of reported;
// `device_awaited` names the other queues' submissions the consumer's recording
// waits for on the device (GpuMemoryPendingStorageWriteBack).
[[nodiscard]] bool GuestDeviceAddressPendingWriteBack(GpuQueueId consumer, const std::vector<SubmissionId>& device_awaited,
                                                      std::vector<GpuMemoryStoragePublication>* publishable, SubmissionId* dependency);

// Records into `cmd`, after the GPU work already recorded there, a copy of
// `source` (whose first byte is guest address `vaddr`, `size` bytes) into the
// imported view of that guest range, between barriers ordering it after every
// earlier command and before every later one in the queue. Device-address
// reads recorded later in the queue then observe the result in GPU order, as
// the guest does on unified memory. Only ranges wholly inside chunks that alias
// the guest's physical memory qualify: a snapshot chunk could be refreshed
// from stale guest bytes before the CPU write-back.
[[nodiscard]] bool GuestDeviceAddressRecordPublication(GraphicContext* ctx, VkCommandBuffer_T* cmd, const VulkanBuffer& source,
                                                       uint64_t vaddr, uint64_t size, bool supports_graphics = true,
                                                       bool already_ordered = false);

// For a result GuestDeviceAddressRecordPublication refuses (a device write over part
// of a cache line), records into `cmd` a copy of the storage object into a
// device-local slot that the table maps over the object's guest range. Device-address
// reads recorded later on the queue of `recording` observe the result in GPU order;
// guest memory still receives it from the object's write-back. The slot stays mapped
// until the guest range changes (that write-back included), a device write lands
// over it, or a reader of another queue prepares (GuestDeviceAddressValidateOverlays).
// Completion defers the write-back of an object rewritten every frame, so the copy
// also goes to host-readable staging that write-back completion publishes
// (GuestDeviceAddressTakeSnapshots). Refuses when staging is full, and once two flips
// passed since guest memory last matched the object; the caller's host wait then
// writes it back.
[[nodiscard]] bool GuestDeviceAddressRecordOverlay(GraphicContext* ctx, VkCommandBuffer_T* cmd, SubmissionId recording,
                                                   const GpuMemoryStoragePublication& publication);

// Whether readers on `consumer` observe this exact write of the object at
// [vaddr, vaddr + size) through an overlay, within the flip it may be held for.
// GPU memory asks this under its lock.
[[nodiscard]] bool GuestDeviceAddressOverlayHolds(const GpuMemoryStorageWriteIdentity& identity, uint64_t vaddr, uint64_t size,
                                                  GpuQueueId consumer);

// The object's write-back left guest [vaddr, vaddr + size) holding this write; when
// `rebaselined`, the range matches the tracker at `guest_generation`. An overlay of the
// same object keeps its slot instead of being dropped as changed, and may be held for
// another two flips. Called under the GPU-memory lock.
void GuestDeviceAddressOverlayWrittenBack(const GpuMemoryStorageWriteIdentity& identity, uint64_t vaddr, uint64_t size,
                                          bool rebaselined, uint64_t guest_generation);

// A frame was flipped: overlays held since two flips ago stop deferring write-back.
void GuestDeviceAddressFrameDone();

// Moves out, oldest first, the overlay snapshots whose recording `complete` reports
// done. Their bytes stay readable until GuestDeviceAddressReleaseSnapshots. Called
// under the GPU-memory lock.
[[nodiscard]] std::vector<GpuMemoryStorageSnapshot> GuestDeviceAddressTakeSnapshots(const std::function<bool(SubmissionId)>& complete);
void GuestDeviceAddressReleaseSnapshots(const std::vector<GpuMemoryStorageSnapshot>& snapshots);

// Frees the staging of snapshots that a write-back of their object superseded, once `complete`
// reports their recording done: publication skips them and their copy has finished.
void GuestDeviceAddressReleaseCancelledSnapshots(const std::function<bool(SubmissionId)>& complete);

// Unmaps the overlays a reader on `consumer` must not observe: those of other
// queues and those whose guest range changed. Call before collecting the
// consumer's pending storage results.
void GuestDeviceAddressValidateOverlays(GpuQueueId consumer);
// Drops every active overlay once pending storage results have been written back
// to guest memory, so a dispatch that stores by guest device address sees the
// imported physical pages directly instead of read-only overlay slots.
void GuestDeviceAddressDropAllOverlays();

// Records, with the same ordering and range rules as GuestDeviceAddressRecordPublication,
// `word` repeated over the imported view of `size` bytes at guest address `vaddr`.
// Fails without recording when a piece of the range is not 4-byte aligned.
[[nodiscard]] bool GuestDeviceAddressRecordFill(GraphicContext* ctx, VkCommandBuffer_T* cmd, uint32_t word, uint64_t vaddr, uint64_t size);

// Imports all registered ranges not imported yet and returns the translation
// table. This legacy synchronous helper is for quiesced unit-test setup; runtime
// GPU readers must use GuestDeviceAddressPrepareForRead to track their lifetime.
[[nodiscard]] bool GuestDeviceAddressPrepare(GraphicContext* ctx, uint64_t* table_address, uint32_t* entry_count);

// Prepares the translation table for a command buffer that will read through
// it. If a tracked snapshot refresh or table rebuild must wait for an earlier
// reader, returns that reader without publishing a table. The caller must wait
// outside recording locks and acknowledge the exact completed ID.
[[nodiscard]] GuestDeviceAddressPrepareResult GuestDeviceAddressPrepareForRead(GraphicContext* ctx, SubmissionId reader,
	                                                                          GuestDeviceAddressTable* table,
	                                                                          SubmissionId* dependency);
[[nodiscard]] bool GuestDeviceAddressAcknowledgeReader(SubmissionId completed);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif // EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GUESTDEVICEADDRESS_H_
