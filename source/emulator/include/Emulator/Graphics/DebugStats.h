#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_DEBUGSTATS_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_DEBUGSTATS_H_

#include "Kyty/Core/Common.h"
#include "Kyty/Sys/SysTimer.h"

#include "Emulator/Common.h"

#include <array>
#include <chrono>
#include <cstdint>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// Nanoseconds per time-stamp counter tick in 32.32 fixed point; zero when the
// counter cannot be used.
struct DebugStatsClockScale
{
	uint64_t multiplier = 0;
};

extern const DebugStatsClockScale g_debug_stats_clock_scale;

// Clock for elapsed-time statistics. It reads the invariant time-stamp counter
// scaled to nanoseconds, about a third of the cost of a steady_clock read, and
// reads steady_clock on hosts where the counter is not usable.
struct DebugStatsClock
{
	using duration                  = std::chrono::nanoseconds;
	using rep                       = duration::rep;
	using period                    = duration::period;
	using time_point                = std::chrono::time_point<DebugStatsClock>;
	static constexpr bool is_steady = true;

	static time_point now() noexcept
	{
		const uint64_t multiplier = g_debug_stats_clock_scale.multiplier;
		if (multiplier == 0)
		{
			return time_point(std::chrono::duration_cast<duration>(std::chrono::steady_clock::now().time_since_epoch()));
		}
		const uint64_t ticks = sys_read_cycle_counter();
		const uint64_t ns    = (ticks >> 32u) * multiplier + (((ticks & 0xffffffffu) * multiplier) >> 32u);
		return time_point(duration(static_cast<rep>(ns)));
	}
};

constexpr uint32_t kDebugStatsGpuMemoryTypeCount = 9;
constexpr uint32_t kDebugStatsSlowFrameCapacity  = 64;
constexpr uint32_t kDebugStatsGpuMemorySlowCreateCapacity = 64;
constexpr uint64_t kDebugStatsGpuMemorySlowCreateThresholdNs = 5'000'000;

enum class DebugStatsGpuMemoryCreateOutcome
{
	CachedReuse,
	FastReuse,
	ExactReuse,
	CoveredReuse,
	NewStandalone,
	NewLinked,
	NewFromObjects,
	ReclaimNew
};

enum class DebugStatsGpuMemoryLinkedTopology: uint8_t
{
	BufferOnlyReadOnly,
	SurfaceConnected,
	MutableOrOther,
	TraversalTruncated,
};

// Bounded host-only diagnostics for one CreateObject operation. No guest
// addresses or object identifiers are retained.
struct DebugStatsGpuMemorySlowCreateRecord
{
	uint64_t seq                      = 0;
	uint64_t duration_us              = 0;
	uint32_t type_index               = 0;
	DebugStatsGpuMemoryCreateOutcome outcome = DebugStatsGpuMemoryCreateOutcome::FastReuse;
	uint64_t requested_bytes          = 0;
	uint32_t range_count              = 0;
	uint64_t backing_lock_wait_ns     = 0;
	uint64_t registry_lock_wait_ns    = 0;
	uint64_t classification_ns        = 0;
	uint32_t overlap_candidates       = 0;
	uint32_t overlap_relation_mask    = 0;
	uint32_t reclaimed_objects        = 0;
	bool     create_from_objects      = false;
	uint64_t hash_calls               = 0;
	uint64_t hash_bytes               = 0;
	uint64_t hash_ns                  = 0;
	uint64_t vulkan_allocate_calls    = 0;
	uint64_t vulkan_allocate_ns       = 0;
	uint64_t vulkan_bind_calls        = 0;
	uint64_t vulkan_bind_ns           = 0;
	uint64_t create_func_calls        = 0;
	uint64_t create_func_ns           = 0;
	uint64_t update_func_calls        = 0;
	uint64_t update_func_ns           = 0;
	uint64_t dirty_register_ns        = 0;
	uint64_t dirty_prepare_ns         = 0;
	uint64_t dirty_track_ns           = 0;
	uint64_t upload_calls             = 0;
	uint64_t upload_bytes             = 0;
	uint64_t upload_ns                = 0;
};

struct DebugStatsGpuMemorySlowCreateSnapshot
{
	uint32_t capacity = kDebugStatsGpuMemorySlowCreateCapacity;
	uint32_t size     = 0;
	uint64_t dropped  = 0;
	std::array<DebugStatsGpuMemorySlowCreateRecord, kDebugStatsGpuMemorySlowCreateCapacity> records {};
};

enum class DebugStatsGpuMemoryCreatePhase
{
	BackingLockWait,
	RegistryLockWait,
	Classification,
	Hash,
	VulkanAllocate,
	VulkanBind,
	CreateFunc,
	UpdateFunc,
	DirtyRegister,
	DirtyPrepare,
	DirtyTrack,
	Upload
};

class DebugStatsGpuMemoryCreateTrace final
{
public:
	DebugStatsGpuMemoryCreateTrace(uint32_t type_index, uint64_t requested_bytes, uint32_t range_count);
	~DebugStatsGpuMemoryCreateTrace();

	KYTY_CLASS_NO_COPY(DebugStatsGpuMemoryCreateTrace);

	void AddPhase(DebugStatsGpuMemoryCreatePhase phase, uint64_t elapsed_ns, uint64_t bytes = 0);
	void SetClassification(uint32_t candidates, uint32_t relation_mask, uint32_t reclaimed, bool create_from_objects);
	void SetLinkedTopology(DebugStatsGpuMemoryLinkedTopology topology);
	void Complete(DebugStatsGpuMemoryCreateOutcome outcome);

	static void AddCurrentPhase(DebugStatsGpuMemoryCreatePhase phase, uint64_t elapsed_ns, uint64_t bytes = 0);

	[[nodiscard]] DebugStatsClock::time_point Start() const { return m_start; }

private:
	DebugStatsGpuMemorySlowCreateRecord* m_previous = nullptr;
	DebugStatsGpuMemorySlowCreateRecord  m_record {};
	DebugStatsClock::time_point          m_start;
	uint32_t                             m_type_index = 0;
	DebugStatsGpuMemoryCreateOutcome     m_outcome    = DebugStatsGpuMemoryCreateOutcome::FastReuse;
	DebugStatsGpuMemoryLinkedTopology    m_linked_topology = DebugStatsGpuMemoryLinkedTopology::MutableOrOther;
	bool                                 m_completed  = false;
};

struct DebugStatsGpuMemoryTypeSnapshot
{
	uint64_t cached_reuse     = 0;
	uint64_t fast_reuse       = 0;
	uint64_t exact_reuse      = 0;
	uint64_t covered_reuse    = 0;
	uint64_t new_standalone   = 0;
	uint64_t new_linked       = 0;
	uint64_t new_from_objects = 0;
	uint64_t created_from_objects = 0;
	uint64_t reclaim_new      = 0;
	uint64_t logical_free     = 0;
	uint64_t live             = 0;
	uint64_t linked_buffer_only_read_only = 0;
	uint64_t linked_surface_connected      = 0;
	uint64_t linked_mutable_or_other       = 0;
	uint64_t linked_traversal_truncated    = 0;
	uint64_t writeback_calls  = 0;
	uint64_t writeback_bytes  = 0;
	uint64_t writeback_ns     = 0;
	uint64_t writeback_max_ns = 0;
	uint64_t hash_calls              = 0;
	uint64_t hash_bytes              = 0;
	uint64_t hash_ns                 = 0;
	uint64_t hash_max_ns             = 0;
	uint64_t hash_tracked_changed    = 0;
	uint64_t hash_tracked_unchanged  = 0;
	uint64_t hash_fallback_changed   = 0;
	uint64_t hash_fallback_unchanged = 0;
};

// Host-only diagnostic counters. Never gate guest correctness on these values.
struct DebugStatsSnapshot
{
	double   fps                = 0.0;
	double   flip_per_sec       = 0.0;
	double   frame_time_ms      = 0.0;
	double   draws_per_sec      = 0.0;
	double   draws_per_frame    = 0.0;
	double   dispatches_per_sec = 0.0;
	double   alloc_mib_per_sec  = 0.0;
	uint64_t live_objects       = 0;
	uint64_t creates_window     = 0;
	uint64_t frees_window       = 0;
	double   cpu_percent        = 0.0;
	double   heap_mib           = 0.0;
	bool     host_sample_ok     = false;
	// Last VideoOut → swapchain blit source (guest display buffer).
	uint32_t present_src_w      = 0;
	uint32_t present_src_h      = 0;
	uint32_t present_dst_w      = 0;
	uint32_t present_dst_h      = 0;
	uint32_t present_src_layout = 0; // VkImageLayout as uint
	uint32_t present_src_format = 0; // VkFormat as uint
};

enum class DebugStatsWaitRegMemClass: uint8_t
{
	Satisfied,
	CurrentProducer,
	QueuedProducer,
	ProducerMismatch,
	ProducerNotFound
};

// Bounded temporal correlation captured at a slow VideoOut flip. These deltas
// identify work observed between adjacent flips; they do not establish that
// any recorded operation caused the slow frame.
struct DebugStatsSlowFrameRecord
{
	uint64_t duration_us                 = 0;
	uint64_t flip_seq                    = 0;
	uint64_t gfx_pipeline_miss_count     = 0;
	uint64_t gfx_pipeline_miss_ns        = 0;
	uint64_t compute_pipeline_miss_count = 0;
	uint64_t compute_pipeline_miss_ns    = 0;
	uint64_t spirv_compile_count         = 0;
	uint64_t spirv_compile_ns            = 0;
	uint64_t gpu_memory_create_calls     = 0;
	uint64_t gpu_memory_create_ns        = 0;
	uint64_t upload_calls                = 0;
	uint64_t upload_bytes                = 0;
	uint64_t upload_ns                   = 0;
	uint64_t writeback_calls             = 0;
	uint64_t writeback_bytes             = 0;
	uint64_t writeback_ns                = 0;
};

struct DebugStatsSlowFrameSnapshot
{
	uint32_t capacity = kDebugStatsSlowFrameCapacity;
	uint32_t size     = 0;
	uint64_t dropped  = 0;
	std::array<DebugStatsSlowFrameRecord, kDebugStatsSlowFrameCapacity> records {};
};

struct DebugStatsPerformanceSnapshot
{
	uint64_t interval_ms           = 0;
	uint64_t draws                 = 0;
	uint64_t dispatches            = 0;
	uint64_t alloc_bytes           = 0;
	uint64_t free_bytes            = 0;
	uint64_t creates               = 0;
	uint64_t frees                 = 0;
	uint64_t flips                 = 0;
	uint64_t buffer_flushes        = 0;
	uint64_t command_buffers       = 0;
	uint64_t command_processor_runs       = 0;
	uint64_t command_processor_run_ns     = 0;
	uint64_t command_processor_run_max_ns = 0;
	uint64_t draw_processor_calls         = 0;
	uint64_t draw_processor_ns            = 0;
	uint64_t draw_processor_max_ns        = 0;
	uint64_t dispatch_processor_calls     = 0;
	uint64_t dispatch_processor_ns        = 0;
	uint64_t dispatch_processor_max_ns    = 0;
	uint64_t dispatch_writeback_calls = 0;
	uint64_t dispatch_writeback_ns = 0;
	uint64_t dispatch_writeback_max_ns = 0;
	uint64_t guest_address_prepare_calls = 0;
	uint64_t guest_address_prepare_ns = 0;
	uint64_t guest_address_prepare_max_ns = 0;
	uint64_t guest_address_residency_calls = 0;
	uint64_t guest_address_residency_ns = 0;
	uint64_t guest_address_residency_max_ns = 0;
	uint64_t guest_address_population_calls = 0;
	uint64_t guest_address_population_ns = 0;
	uint64_t guest_address_population_max_ns = 0;
	uint64_t guest_address_refresh_calls = 0;
	uint64_t guest_address_refresh_ns = 0;
	uint64_t guest_address_refresh_max_ns = 0;
	uint64_t draw_render_lock_wait_ns       = 0;
	uint64_t draw_render_lock_wait_max_ns   = 0;
	uint64_t draw_state_setup_ns            = 0;
	uint64_t draw_state_setup_max_ns        = 0;
	uint64_t draw_materialization_ns        = 0;
	uint64_t draw_materialization_max_ns    = 0;
	uint64_t draw_pipeline_setup_ns         = 0;
	uint64_t draw_pipeline_setup_max_ns     = 0;
	uint64_t draw_resource_binding_ns       = 0;
	uint64_t draw_resource_binding_max_ns   = 0;
	uint64_t draw_command_emission_ns       = 0;
	uint64_t draw_command_emission_max_ns   = 0;
	uint64_t draw_vertex_buffer_binding_ns     = 0;
	uint64_t draw_vertex_buffer_binding_max_ns = 0;
	uint64_t draw_index_buffer_binding_ns      = 0;
	uint64_t draw_index_buffer_binding_max_ns  = 0;
	uint64_t draw_descriptor_storage_ns        = 0;
	uint64_t draw_descriptor_storage_max_ns    = 0;
	uint64_t                    draw_descriptor_texture_ns        = 0;
	uint64_t                    draw_descriptor_texture_max_ns    = 0;
	uint64_t                    draw_descriptor_sampler_ns        = 0;
	uint64_t                    draw_descriptor_sampler_max_ns    = 0;
	uint64_t                    draw_descriptor_finalize_ns       = 0;
	uint64_t                    draw_descriptor_finalize_max_ns   = 0;
	uint64_t                    transient_buffer_probes           = 0;
	uint64_t                    transient_buffer_hits             = 0;
	uint64_t                    transient_buffer_reuses           = 0;
	uint64_t                    transient_buffer_validate_ns      = 0;
	uint64_t                    transient_buffer_overlap_ns       = 0;
	uint64_t                    transient_buffer_compare_ns       = 0;
	uint64_t                    transient_buffer_upload_ns        = 0;
	uint64_t                    stable_buffer_create_attempts     = 0;
	uint64_t                    stable_buffer_create_captures     = 0;
	uint64_t                    stable_buffer_create_bytes        = 0;
	uint64_t                    stable_buffer_create_fallbacks    = 0;
	uint64_t                    stable_buffer_update_attempts     = 0;
	uint64_t                    stable_buffer_update_captures     = 0;
	uint64_t                    stable_buffer_update_bytes        = 0;
	uint64_t                    stable_buffer_update_deferrals    = 0;
	uint64_t                    submits                           = 0;
	uint64_t                    fence_waits                       = 0;
	uint64_t                    fence_wait_ns                     = 0;
	uint64_t                    fence_wait_max_ns                 = 0;
	uint64_t                    acquires                          = 0;
	uint64_t                    acquire_ns                        = 0;
	uint64_t                    acquire_max_ns                    = 0;
	uint64_t                    presents                          = 0;
	uint64_t                    present_ns                        = 0;
	uint64_t                    present_max_ns                    = 0;
	uint32_t present_src_w         = 0;
	uint32_t present_src_h         = 0;
	uint32_t present_dst_w         = 0;
	uint32_t present_dst_h         = 0;
	uint32_t present_src_layout    = 0;
	uint32_t present_src_format    = 0; // VkFormat of the guest display buffer
	uint64_t wait_reg_mem          = 0;
	uint64_t wait_reg_mem_ns       = 0;
	uint64_t wait_reg_mem_max_ns   = 0;
	uint64_t wait_reg_mem_satisfied        = 0;
	uint64_t wait_reg_mem_current_producer = 0;
	uint64_t wait_reg_mem_queued_producer  = 0;
	uint64_t wait_reg_mem_producer_mismatch  = 0;
	uint64_t wait_reg_mem_producer_not_found = 0;
	uint64_t wait_reg_mem_suspended          = 0;
	uint64_t wait_flip_done        = 0;
	uint64_t wait_flip_done_ns     = 0;
	uint64_t wait_flip_done_max_ns = 0;
	uint64_t render_pass_begins        = 0;
	uint64_t render_pass_continuations = 0;
	uint64_t in_flight_current     = 0;
	uint64_t in_flight_max         = 0;
	uint64_t frame_samples         = 0;
	uint64_t frame_time_p50_us     = 0;
	uint64_t frame_time_p95_us     = 0;
	uint64_t frame_time_p99_us     = 0;
	uint64_t frame_time_max_us     = 0;
	uint64_t frames_over_50ms      = 0;
	uint64_t frames_over_100ms     = 0;
	uint64_t frames_over_250ms     = 0;
	DebugStatsSlowFrameSnapshot slow_frames {};
	uint64_t hash_calls            = 0;
	uint64_t hash_bytes            = 0;
	uint64_t hash_ns               = 0;
	uint64_t hash_max_ns           = 0;
	uint64_t detile_calls          = 0;
	uint64_t detile_bytes          = 0;
	uint64_t detile_ns             = 0;
	uint64_t detile_max_ns         = 0;
	uint64_t upload_calls          = 0;
	uint64_t upload_bytes          = 0;
	uint64_t upload_ns             = 0;
	uint64_t upload_max_ns         = 0;
	uint64_t writeback_calls       = 0;
	uint64_t writeback_bytes       = 0;
	uint64_t writeback_ns          = 0;
	uint64_t writeback_max_ns      = 0;
	uint64_t gfx_pipeline_lookup_hits           = 0;
	uint64_t gfx_pipeline_lookup_misses         = 0;
	uint64_t gfx_pipeline_lookup_ns             = 0;
	uint64_t gfx_pipeline_lookup_max_ns         = 0;
	uint64_t compute_pipeline_lookup_hits       = 0;
	uint64_t compute_pipeline_lookup_misses     = 0;
	uint64_t compute_pipeline_lookup_ns         = 0;
	uint64_t compute_pipeline_lookup_max_ns     = 0;
	uint64_t pipeline_evictions                 = 0;
	uint64_t pipeline_cache_checkpoint_count           = 0;
	uint64_t pipeline_cache_checkpoint_bytes           = 0;
	uint64_t pipeline_cache_checkpoint_ns              = 0;
	uint64_t pipeline_cache_checkpoint_max_ns          = 0;
	uint64_t pipeline_cache_checkpoint_written         = 0;
	uint64_t pipeline_cache_checkpoint_failed          = 0;
	uint64_t pipeline_cache_checkpoint_budget_exceeded = 0;
	// Inclusive miss latency: parse + SPIR-V + Vulkan pipeline creation.
	uint64_t gfx_pipeline_miss_count            = 0;
	uint64_t gfx_pipeline_miss_ns               = 0;
	uint64_t gfx_pipeline_miss_max_ns           = 0;
	uint64_t compute_pipeline_miss_count        = 0;
	uint64_t compute_pipeline_miss_ns           = 0;
	uint64_t compute_pipeline_miss_max_ns       = 0;
	uint64_t shader_ir_input_analysis_count     = 0;
	uint64_t shader_ir_input_analysis_ns        = 0;
	uint64_t shader_ir_input_analysis_max_ns    = 0;
	uint64_t shader_ir_pipeline_miss_count      = 0;
	uint64_t shader_ir_pipeline_miss_ns         = 0;
	uint64_t shader_ir_pipeline_miss_max_ns     = 0;
	uint64_t spirv_source_count                 = 0;
	uint64_t spirv_source_ns                    = 0;
	uint64_t spirv_source_max_ns                = 0;
	uint64_t spirv_compile_count                = 0;
	uint64_t spirv_compile_ns                   = 0;
	uint64_t spirv_compile_max_ns               = 0;
	uint64_t vk_graphics_pipeline_create_count  = 0;
	uint64_t vk_graphics_pipeline_create_ns     = 0;
	uint64_t vk_graphics_pipeline_create_max_ns = 0;
	uint64_t vk_compute_pipeline_create_count   = 0;
	uint64_t vk_compute_pipeline_create_ns      = 0;
	uint64_t vk_compute_pipeline_create_max_ns  = 0;
	uint64_t compute_precompile_count           = 0;
	uint64_t compute_precompile_ns              = 0;
	uint64_t compute_precompile_max_ns          = 0;
	uint64_t compute_precompile_failed          = 0;
	uint64_t compute_precompile_wait_count      = 0;
	uint64_t compute_precompile_wait_ns         = 0;
	uint64_t compute_precompile_wait_max_ns     = 0;
	// Gauges: compiles running now, and how long the oldest current wait has lasted.
	uint64_t compute_precompile_running         = 0;
	uint64_t compute_precompile_waiting_ns      = 0;
	// Gauge: host time the guest clock has been held for synchronous builds since boot.
	uint64_t guest_clock_held_ns                = 0;
	uint64_t shader_translation_cache_hits      = 0;
	uint64_t shader_translation_cache_misses    = 0;
	uint64_t shader_translation_cache_evictions = 0;
	uint64_t gpu_memory_create_calls            = 0;
	uint64_t gpu_memory_create_ns               = 0;
	uint64_t gpu_memory_create_max_ns           = 0;
	std::array<DebugStatsGpuMemoryTypeSnapshot, kDebugStatsGpuMemoryTypeCount> gpu_memory_types {};
	DebugStatsGpuMemorySlowCreateSnapshot gpu_memory_slow_creates {};
	uint64_t live_objects          = 0;
	double   fps                   = 0.0;
	double   frame_time_ms         = 0.0;
};

enum class DebugStatsPipelineKind
{
	Graphics,
	Compute
};

enum class DebugStatsShaderParseKind
{
	InputAnalysis,
	PipelineMiss
};

enum class DebugStatsPipelineCacheCheckpointOutcome
{
	Written,
	Failed,
	BudgetExceeded
};

void DebugStatsInit();
void DebugStatsShutdown();

[[nodiscard]] double DebugStatsFrameIntervalMs(double current_seconds, double previous_seconds);

void DebugStatsRecordDraw();
void DebugStatsRecordDispatch();
void DebugStatsRecordAlloc(uint64_t bytes);
void DebugStatsRecordFree(uint64_t bytes);
void DebugStatsRecordFlip(double fps, double frame_time_ms);
void DebugStatsRecordBufferFlush();
// A draw either begins a render pass instance or continues the one an earlier draw left open.
void DebugStatsRecordRenderPassBegin();
void DebugStatsRecordRenderPassContinuation();
void DebugStatsRecordCommandBuffer();
void DebugStatsRecordCommandProcessorRun(uint64_t elapsed_ns);
void DebugStatsRecordDrawProcessor(uint64_t elapsed_ns);
void DebugStatsRecordDispatchProcessor(uint64_t elapsed_ns);
void DebugStatsRecordDispatchWriteBack(uint64_t elapsed_ns);
void DebugStatsRecordGuestAddressPrepare(uint64_t elapsed_ns);
void DebugStatsRecordGuestAddressResidency(uint64_t elapsed_ns);
void DebugStatsRecordGuestAddressPopulation(uint64_t elapsed_ns);
void DebugStatsRecordGuestAddressRefresh(uint64_t elapsed_ns);
void DebugStatsRecordDrawRenderLockWait(uint64_t elapsed_ns);
void DebugStatsRecordDrawStateSetup(uint64_t elapsed_ns);
void DebugStatsRecordDrawMaterialization(uint64_t elapsed_ns);
void DebugStatsRecordDrawPipelineSetup(uint64_t elapsed_ns);
void DebugStatsRecordDrawResourceBinding(uint64_t elapsed_ns);
void DebugStatsRecordDrawCommandEmission(uint64_t elapsed_ns);
void DebugStatsRecordDrawVertexBufferBinding(uint64_t elapsed_ns);
void DebugStatsRecordDrawIndexBufferBinding(uint64_t elapsed_ns);
void DebugStatsRecordDrawDescriptorStorage(uint64_t elapsed_ns);
void DebugStatsRecordDrawDescriptorTexture(uint64_t elapsed_ns);
void DebugStatsRecordDrawDescriptorSampler(uint64_t elapsed_ns);
void DebugStatsRecordDrawDescriptorFinalize(uint64_t elapsed_ns);
void DebugStatsRecordTransientBufferProbe(uint64_t validate_ns, uint64_t overlap_ns, uint64_t upload_ns, bool accepted,
	                                      bool reused = false, uint64_t compare_ns = 0);
void DebugStatsRecordStableBufferSource(bool create, uint64_t bytes, bool accepted);
void DebugStatsRecordSubmit();
void DebugStatsRecordSubmissionComplete();
void DebugStatsRecordFenceWait(uint64_t elapsed_ns);
void DebugStatsRecordAcquire(uint64_t elapsed_ns);
void DebugStatsRecordPresent(uint64_t elapsed_ns);
void DebugStatsRecordWaitRegMem(uint64_t elapsed_ns);
void DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass wait_class);
void DebugStatsRecordWaitRegMemSuspended();
void DebugStatsRecordWaitFlipDone(uint64_t elapsed_ns);
void DebugStatsRecordHash(uint64_t bytes, uint64_t elapsed_ns);
void DebugStatsRecordDetile(uint64_t bytes, uint64_t elapsed_ns);
void DebugStatsRecordUpload(uint64_t bytes, uint64_t elapsed_ns);
void DebugStatsRecordWriteBack(uint64_t bytes, uint64_t elapsed_ns);
void DebugStatsRecordPipelineLookup(DebugStatsPipelineKind kind, bool hit, uint64_t elapsed_ns);
void DebugStatsRecordPipelineEviction();
void DebugStatsRecordPipelineCacheCheckpoint(DebugStatsPipelineCacheCheckpointOutcome outcome, uint64_t attempted_bytes,
                                             uint64_t elapsed_ns);
void DebugStatsRecordPipelineMiss(DebugStatsPipelineKind kind, uint64_t elapsed_ns);
void DebugStatsRecordShaderIrParse(DebugStatsShaderParseKind kind, uint64_t elapsed_ns);
void DebugStatsRecordSpirvSource(uint64_t elapsed_ns);
void DebugStatsRecordSpirvCompile(uint64_t elapsed_ns);
void DebugStatsRecordVkPipelineCreate(DebugStatsPipelineKind kind, uint64_t elapsed_ns);
// A background compute pipeline compile, and a dispatch that waits for one.
void DebugStatsBeginComputePrecompile();
void DebugStatsEndComputePrecompile(bool created, uint64_t elapsed_ns);
void DebugStatsBeginComputePrecompileWait();
void DebugStatsEndComputePrecompileWait(uint64_t elapsed_ns);
void DebugStatsRecordShaderTranslationCache(bool hit, bool evicted);
void DebugStatsRecordGpuMemoryCreate(uint32_t type_index, DebugStatsGpuMemoryCreateOutcome outcome, uint64_t elapsed_ns,
	                                 const DebugStatsGpuMemorySlowCreateRecord* detail = nullptr,
	                                 DebugStatsGpuMemoryLinkedTopology linked_topology =
	                                     DebugStatsGpuMemoryLinkedTopology::MutableOrOther);
void DebugStatsRecordGpuMemoryFree(uint32_t type_index);
void DebugStatsRecordGpuMemoryWriteBack(uint32_t type_index, uint64_t bytes, uint64_t elapsed_ns);
void DebugStatsRecordGpuMemoryHash(uint32_t type_index, uint64_t bytes, uint64_t elapsed_ns);
void DebugStatsRecordGpuMemoryHashComparison(uint32_t type_index, bool tracked, bool changed);

// Host-only wall-time scope. Construct only after an operation's validation
// gates pass so rejected/skipped work is never counted.
class DebugStatsScopedWork final
{
public:
	using Recorder = void (*)(uint64_t bytes, uint64_t elapsed_ns);

	DebugStatsScopedWork(Recorder recorder, uint64_t bytes): m_recorder(recorder), m_bytes(bytes), m_start(DebugStatsClock::now()) {}
	~DebugStatsScopedWork()
	{
		const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - m_start).count();
		m_recorder(m_bytes, static_cast<uint64_t>(elapsed_ns));
	}

	KYTY_CLASS_NO_COPY(DebugStatsScopedWork);

private:
	Recorder                              m_recorder;
	uint64_t                              m_bytes;
	DebugStatsClock::time_point           m_start;
};

class DebugStatsScopedTimer final
{
public:
	using Recorder = void (*)(uint64_t elapsed_ns);

	explicit DebugStatsScopedTimer(Recorder recorder): m_recorder(recorder), m_start(DebugStatsClock::now()) {}
	~DebugStatsScopedTimer()
	{
		const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - m_start).count();
		m_recorder(static_cast<uint64_t>(elapsed_ns));
	}

	KYTY_CLASS_NO_COPY(DebugStatsScopedTimer);

private:
	Recorder                              m_recorder;
	DebugStatsClock::time_point           m_start;
};

// Call from WindowDrawBuffer with the guest display image and swapchain extent.
void DebugStatsRecordPresentSource(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, uint32_t src_layout,
                                   uint32_t src_format);

// Refresh one-second rates and host CPU/RSS. Call from the window/present thread.
DebugStatsSnapshot DebugStatsTick(double now_seconds);

// Returns counters relative to an agent-owned baseline. Reset advances that
// baseline after taking the snapshot and never mutates the overlay window.
DebugStatsPerformanceSnapshot DebugStatsGetPerformanceSnapshot(bool reset);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_DEBUGSTATS_H_ */
