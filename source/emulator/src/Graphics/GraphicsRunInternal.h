#ifndef EMULATOR_SRC_GRAPHICS_GRAPHICSRUNINTERNAL_H_
#define EMULATOR_SRC_GRAPHICS_GRAPHICSRUNINTERNAL_H_

#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/LinkList.h"
#include "Kyty/Core/Threads.h"

#include "Emulator/Graphics/CommandProcessorSubmissionSlots.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/GpuSubmissionCoordinator.h"
#include "Emulator/Graphics/GpuSubmissionPublicationGate.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/Graphics.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Kernel/Pthread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#ifdef KYTY_EMU_ENABLED

#define KYTY_HW_CTX_PARSER_ARGS                                                                                                            \
	[[maybe_unused]] CommandProcessor *cp, uint32_t cmd_id, [[maybe_unused]] uint32_t cmd_offset, const uint32_t *buffer,                  \
	    [[maybe_unused]] uint32_t dw, [[maybe_unused]] uint32_t available_dw
#define KYTY_HW_UC_PARSER_ARGS                                                                                                             \
	[[maybe_unused]] CommandProcessor *cp, uint32_t cmd_id, [[maybe_unused]] uint32_t cmd_offset, const uint32_t *buffer,                  \
	    [[maybe_unused]] uint32_t dw, [[maybe_unused]] uint32_t available_dw
#define KYTY_HW_SH_PARSER_ARGS                                                                                                             \
	[[maybe_unused]] CommandProcessor *cp, uint32_t cmd_id, [[maybe_unused]] uint32_t cmd_offset, const uint32_t *buffer,                  \
	    [[maybe_unused]] uint32_t dw, [[maybe_unused]] uint32_t available_dw
#define KYTY_HW_CTX_INDIRECT_ARGS CommandProcessor *cp, [[maybe_unused]] uint32_t cmd_offset, uint32_t value
#define KYTY_HW_UC_INDIRECT_ARGS  CommandProcessor *cp, [[maybe_unused]] uint32_t cmd_offset, uint32_t value
#define KYTY_HW_SH_INDIRECT_ARGS  CommandProcessor *cp, [[maybe_unused]] uint32_t cmd_offset, uint32_t value

#define KYTY_HW_CTX_PARSER(f) uint32_t f(KYTY_HW_CTX_PARSER_ARGS)
#define KYTY_HW_UC_PARSER(f)  uint32_t f(KYTY_HW_UC_PARSER_ARGS)
#define KYTY_HW_SH_PARSER(f)  uint32_t f(KYTY_HW_SH_PARSER_ARGS)

#define KYTY_CP_OP_PARSER_ARGS                                                                                                             \
	[[maybe_unused]] CommandProcessor *cp, [[maybe_unused]] uint32_t cmd_id, [[maybe_unused]] const uint32_t *buffer,                      \
	    [[maybe_unused]] uint32_t dw, [[maybe_unused]] uint32_t available_dw, [[maybe_unused]] uint32_t num_dw
#define KYTY_CP_OP_PARSER(f) uint32_t f(KYTY_CP_OP_PARSER_ARGS)

namespace Kyty::Libs::Graphics {

using hw_ctx_parser_func_t   = uint32_t (*)(KYTY_HW_CTX_PARSER_ARGS);
using hw_uc_parser_func_t    = uint32_t (*)(KYTY_HW_UC_PARSER_ARGS);
using hw_sh_parser_func_t    = uint32_t (*)(KYTY_HW_SH_PARSER_ARGS);
using cp_op_parser_func_t    = uint32_t (*)(KYTY_CP_OP_PARSER_ARGS);
using hw_ctx_indirect_func_t = void (*)(KYTY_HW_CTX_INDIRECT_ARGS);
using hw_uc_indirect_func_t  = void (*)(KYTY_HW_UC_INDIRECT_ARGS);
using hw_sh_indirect_func_t  = void (*)(KYTY_HW_SH_INDIRECT_ARGS);

enum class GraphicsRunType3DispatchStatus : uint8_t
{
	Ready,
	InvalidEnvelope,
	MissingHandler,
	OverConsumed,
};

struct GraphicsRunType3DispatchResult
{
	GraphicsRunType3DispatchStatus status         = GraphicsRunType3DispatchStatus::InvalidEnvelope;
	uint32_t                       packet_body_dw = 0;
	uint32_t                       consumed_dw    = 0;
};

[[nodiscard]] GraphicsRunType3DispatchResult GraphicsRunDispatchType3Packet(CommandProcessor* cp, uint32_t cmd_id, const uint32_t* body,
                                                                            uint32_t available_body_dw, uint32_t num_dw,
                                                                            cp_op_parser_func_t handler);
[[nodiscard]] bool GraphicsRunType3PacketAt(const uint32_t* stream, uint32_t available_dw, uint32_t offset, uint32_t expected_header);
[[nodiscard]] bool GraphicsRunIndirectArgumentAddress(uint64_t base, uint32_t offset, uint64_t size, uint64_t* address);

// Jump tables populated once by graphics_init_jmp_tables_*(). The per-domain
// parser units register their functions here at startup.
extern hw_ctx_parser_func_t   g_hw_ctx_func[Pm4::CX_NUM];
extern hw_ctx_indirect_func_t g_hw_ctx_indirect_func[Pm4::CX_NUM];
extern hw_sh_parser_func_t    g_hw_sh_func[Pm4::SH_NUM];
extern hw_sh_indirect_func_t  g_hw_sh_indirect_func[Pm4::SH_NUM];
extern hw_uc_parser_func_t    g_hw_uc_func[Pm4::UC_NUM];
extern hw_uc_indirect_func_t  g_hw_uc_indirect_func[Pm4::UC_NUM];
extern hw_sh_parser_func_t    g_hw_sh_custom_func[Pm4::R_NUM];
extern cp_op_parser_func_t    g_cp_op_func[256];
extern cp_op_parser_func_t    g_cp_op_custom_func[Pm4::R_NUM];

[[nodiscard]] const char* gpu_submission_result_name(GpuSubmissionResult result);
void require_submission_success(GpuSubmissionResult result, const char* operation, int queue, uint32_t slot);
[[nodiscard]] const char* gpu_submission_publication_result_name(GpuSubmissionPublicationResult result);
void require_publication_success(GpuSubmissionPublicationResult result, const char* operation, int queue, SubmissionId submission);

void GraphicsRunTraceAaRegisterWrite(const char* path, const char* name, uint32_t value);
void GraphicsRunTraceWait(const char* stage, int queue, uint64_t address, uint64_t value, uint64_t reference, uint64_t mask,
                          uint64_t sequence, uint64_t elapsed_ns);

inline void trace_aa_register_write(const char* path, const char* name, uint32_t value)
{
	GraphicsRunTraceAaRegisterWrite(path, name, value);
}

class Gpu;
class DrawFront;

extern Gpu* g_gpu;

void graphics_init_jmp_tables();

// Hardware register parsers. Each lives in GraphicsRunRegisterParsers.cpp and
// is registered into the jump tables at startup.
KYTY_HW_CTX_PARSER(hw_ctx_ignore);
KYTY_HW_CTX_PARSER(hw_ctx_set_aa_config);
KYTY_HW_CTX_PARSER(hw_ctx_set_aa_sample_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_blend_color);
KYTY_HW_CTX_PARSER(hw_ctx_set_blend_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_clip_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_color_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_alpha_to_mask);
KYTY_HW_CTX_PARSER(hw_ctx_set_color_info);
KYTY_HW_CTX_PARSER(hw_ctx_set_depth_clear);
KYTY_HW_CTX_PARSER(hw_ctx_set_depth_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_depth_render_target);
KYTY_HW_CTX_PARSER(hw_ctx_set_eqaa_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_generic_scissor);
KYTY_HW_CTX_PARSER(hw_ctx_set_guard_bands);
KYTY_HW_CTX_PARSER(hw_ctx_set_hardware_screen_offset);
KYTY_HW_CTX_PARSER(hw_ctx_set_line_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_mode_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_polygon_offset);
KYTY_HW_CTX_PARSER(hw_ctx_set_ps_input);
KYTY_HW_CTX_PARSER(hw_ctx_set_render_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_render_target);
KYTY_HW_CTX_PARSER(hw_ctx_set_render_target_mask);
KYTY_HW_CTX_PARSER(hw_ctx_set_scan_mode_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_screen_scissor);
KYTY_HW_CTX_PARSER(hw_ctx_set_shader_stages);
KYTY_HW_CTX_PARSER(hw_ctx_set_stencil_clear);
KYTY_HW_CTX_PARSER(hw_ctx_set_stencil_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_stencil_info);
KYTY_HW_CTX_PARSER(hw_ctx_set_stencil_mask);
KYTY_HW_CTX_PARSER(hw_ctx_set_viewport_scale_offset);
KYTY_HW_CTX_PARSER(hw_ctx_set_viewport_transform_control);
KYTY_HW_CTX_PARSER(hw_ctx_set_viewport_z);
KYTY_HW_CTX_PARSER(hw_ctx_set_window_offset);
KYTY_HW_SH_PARSER(hw_sh_set_cs_num_thread);
KYTY_HW_SH_PARSER(hw_sh_set_cs_pgm);
KYTY_HW_SH_PARSER(hw_sh_set_cs_resource_limits);
KYTY_HW_SH_PARSER(hw_sh_set_user_accum);
KYTY_HW_SH_PARSER(hw_sh_set_cs_rsrc);
KYTY_HW_SH_PARSER(hw_sh_set_cs_shader);
KYTY_HW_SH_PARSER(hw_sh_set_cs_user_sgpr);
KYTY_HW_SH_PARSER(hw_sh_set_gs_user_sgpr);
KYTY_HW_SH_PARSER(hw_sh_set_gs_user_data_address);
KYTY_HW_SH_PARSER(hw_sh_set_es_rsrc1);
KYTY_HW_SH_PARSER(hw_sh_set_ps_embedded);
KYTY_HW_SH_PARSER(hw_sh_set_ps_shader);
KYTY_HW_SH_PARSER(hw_sh_set_ps_user_sgpr);
KYTY_HW_SH_PARSER(hw_sh_set_vs_embedded);
KYTY_HW_SH_PARSER(hw_sh_set_vs_shader);
KYTY_HW_SH_PARSER(hw_sh_set_vs_user_sgpr);
KYTY_HW_SH_PARSER(hw_sh_update_ps_shader);
KYTY_HW_SH_PARSER(hw_sh_update_vs_shader);
KYTY_HW_UC_PARSER(hw_uc_set_primitive_type);

// Command processor opcode parsers. Each lives in GraphicsRunOpParsers.cpp
// and is registered into the jump tables at startup.
KYTY_CP_OP_PARSER(cp_op_acquire_mem);
KYTY_CP_OP_PARSER(cp_op_clear_state);
KYTY_CP_OP_PARSER(cp_op_context_state);
KYTY_CP_OP_PARSER(cp_op_custom_dma_data);
KYTY_CP_OP_PARSER(cp_op_dispatch_direct);
KYTY_CP_OP_PARSER(cp_op_dispatch_indirect);
KYTY_CP_OP_PARSER(cp_op_dispatch_reset);
KYTY_CP_OP_PARSER(cp_op_dma_data);
KYTY_CP_OP_PARSER(cp_op_draw_index);
KYTY_CP_OP_PARSER(cp_op_draw_index_auto);
KYTY_CP_OP_PARSER(cp_op_draw_index_indirect);
KYTY_CP_OP_PARSER(cp_op_draw_indirect);
KYTY_CP_OP_PARSER(cp_op_draw_index_offset);
KYTY_CP_OP_PARSER(cp_op_draw_reset);
KYTY_CP_OP_PARSER(cp_op_dump_const_ram);
KYTY_CP_OP_PARSER(cp_op_event_write);
KYTY_CP_OP_PARSER(cp_op_event_write_eop);
KYTY_CP_OP_PARSER(cp_op_event_write_eos);
KYTY_CP_OP_PARSER(cp_op_flip);
KYTY_CP_OP_PARSER(cp_op_get_lod_stats);
KYTY_CP_OP_PARSER(cp_op_increment_ce_counter);
KYTY_CP_OP_PARSER(cp_op_increment_de_counter);
KYTY_CP_OP_PARSER(cp_op_index_base);
KYTY_CP_OP_PARSER(cp_op_index_buffer_size);
KYTY_CP_OP_PARSER(cp_op_index_type);
KYTY_CP_OP_PARSER(cp_op_indirect_buffer);
KYTY_CP_OP_PARSER(cp_op_indirect_buffer_end);
KYTY_CP_OP_PARSER(cp_op_indirect_cx_regs);
KYTY_CP_OP_PARSER(cp_op_indirect_sh_regs);
KYTY_CP_OP_PARSER(cp_op_indirect_uc_regs);
KYTY_CP_OP_PARSER(cp_op_nop);
KYTY_CP_OP_PARSER(cp_op_rewind);
KYTY_CP_OP_PARSER(cp_op_num_instances);
KYTY_CP_OP_PARSER(cp_op_set_predication);
KYTY_CP_OP_PARSER(cp_op_one_reg_write);
KYTY_CP_OP_PARSER(cp_op_pop_marker);
KYTY_CP_OP_PARSER(cp_op_push_marker);
KYTY_CP_OP_PARSER(cp_op_release_mem);
KYTY_CP_OP_PARSER(cp_op_set_base);
KYTY_CP_OP_PARSER(cp_op_set_context_reg);
KYTY_CP_OP_PARSER(cp_op_set_shader_reg);
KYTY_CP_OP_PARSER(cp_op_set_uconfig_reg);
KYTY_CP_OP_PARSER(cp_op_set_uconfig_reg_index);
KYTY_CP_OP_PARSER(cp_op_wait_flip_done);
KYTY_CP_OP_PARSER(cp_op_wait_on_ce_counter);
KYTY_CP_OP_PARSER(cp_op_wait_on_de_counter_diff);
KYTY_CP_OP_PARSER(cp_op_wait_reg_mem);
KYTY_CP_OP_PARSER(cp_op_wait_reg_mem_32);
KYTY_CP_OP_PARSER(cp_op_wait_reg_mem_64);
KYTY_CP_OP_PARSER(cp_op_write_const_ram);
KYTY_CP_OP_PARSER(cp_op_write_data);

uint64_t SuspendedWaitNowNs();
uint64_t SuspendedWaitTimeoutMs();

class ScopedDebugStatsTimer
{
public:
	using RecordFunc = void (*)(uint64_t);

	explicit ScopedDebugStatsTimer(RecordFunc record): m_record(record), m_start(DebugStatsClock::now()) {}
	~ScopedDebugStatsTimer()
	{
		const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - m_start).count();
		m_record(static_cast<uint64_t>(elapsed_ns));
	}

	KYTY_CLASS_NO_COPY(ScopedDebugStatsTimer);

private:
	RecordFunc                            m_record;
	DebugStatsClock::time_point           m_start;
};

inline void TraceWait(const char* stage, int queue, uint64_t address, uint64_t value, uint64_t reference, uint64_t mask, uint64_t sequence,
                      uint64_t elapsed_ns = 0)
{
	GraphicsRunTraceWait(stage, queue, address, value, reference, mask, sequence, elapsed_ns);
}

class CommandProcessor
{
public:
	struct FlipInfo
	{
		int     handle    = 0;
		int     index     = 0;
		int     flip_mode = 0;
		int64_t flip_arg  = 0;
	};

	CommandProcessor(GpuSubmissionCoordinator* submission_coordinator, int queue)
	    : m_submission_slots(submission_coordinator, GpuQueueId(static_cast<uint32_t>(queue))),
	      m_publication_gate(GpuQueueId(static_cast<uint32_t>(queue))), m_queue(queue), m_submission_coordinator(submission_coordinator)
	{
		EXIT_IF(submission_coordinator == nullptr);
		EXIT_IF(queue < 0 || queue >= GraphicContext::QUEUES_NUM);
	}
	virtual ~CommandProcessor() { KYTY_NOT_IMPLEMENTED; }

	KYTY_CLASS_NO_COPY(CommandProcessor);

	void Reset();
	void ApplyContextState(uint32_t operation);

	void               BufferInit();
	SubmissionId       BufferFlush();
	void               BufferWait();
	// True while a submitted command buffer has not completed yet.
	[[nodiscard]] bool PumpCompletedSubmissions();
	// Queue timeline semaphore and the value it reaches when the oldest
	// submitted command buffer completes; false when none is pending.
	[[nodiscard]] bool OldestSubmittedTimeline(VkDevice* device, VkSemaphore* semaphore, uint64_t* value);
	void               SubmitAndWait();
	void               WaitSubmission(SubmissionId submission);
	// Non-blocking: true once the submission completed (or was retired from the slots).
	[[nodiscard]] bool IsSubmissionComplete(SubmissionId submission);
	// Submits the submission if it is still being recorded and returns the timeline value its
	// completion signals; false once it completed.
	[[nodiscard]] bool SubmitForDeviceWait(SubmissionId submission, VkSemaphore* timeline, uint64_t* value);
	// Orders the recording after another queue's submission on the device; false when the
	// dependency is this queue's, already awaited, or complete, so it is waited for on the host.
	[[nodiscard]] bool AwaitOnDevice(SubmissionId submission);
	[[nodiscard]] bool ConsolidateWaitProducer(const SubmissionDependency& dependency);
	[[nodiscard]] bool OwnsSubmissionQueue(SubmissionId submission) const
	{
		return submission.queue == GpuQueueId(static_cast<uint32_t>(m_queue));
	}

	void RunLock() { m_run_mutex.Lock(); }
	void RunUnlock() { m_run_mutex.Unlock(); }

	// Diagnostic deadline only: this processor's queue and the pending-producer
	// search for a suspended wait as it stands when the deadline expires.
	[[nodiscard]] int QueueIndex() const { return m_queue; }
	[[nodiscard]] GpuSubmissionResult FindSuspendedWaitProducer(const void* address, uint32_t size_bytes, uint64_t reference,
	                                                           uint64_t mask, SubmissionDependency* dependency);

	HW::Context*    GetCtx() { return &m_ctx; }
	HW::UserConfig* GetUcfg() { return &m_ucfg; }
	HW::Shader*     GetShCtx() { return &m_sh_ctx; }

	void SetIndexType(uint32_t index_type_and_size);
	void SetIndexBaseAddress(uint64_t index_base_addr);
	void SetIndexBufferSize(uint32_t index_buffer_size);
	void SetIndirectArgsBaseAddress(uint32_t base_index, uint64_t address);
	void SetNumInstances(uint32_t num_instances);
	void DrawIndex(uint32_t index_count, const void* index_addr, uint64_t draw_modifier, uint32_t type);
	void DrawIndexOffset(uint32_t index_offset, uint32_t index_count, uint32_t flags);
	void DrawIndexIndirect(uint32_t data_offset, uint32_t initiator);
	void DrawIndirect(uint32_t data_offset, uint32_t initiator);
	void DrawIndexAuto(uint32_t index_count, uint64_t draw_modifier);
	void WriteAtEndOfPipe32(uint32_t cache_policy, uint32_t event_write_dest, uint32_t eop_event_type, uint32_t cache_action,
	                        uint32_t event_index, uint32_t event_write_source, void* dst_gpu_addr, uint32_t value,
	                        uint32_t interrupt_selector);
	void WriteAtEndOfPipe64(uint32_t cache_policy, uint32_t event_write_dest, uint32_t eop_event_type, uint32_t cache_action,
	                        uint32_t event_index, uint32_t event_write_source, void* dst_gpu_addr, uint64_t value,
	                        uint32_t interrupt_selector, uint32_t interrupt_context_id);
	// queued_at_submit: the submit already counted this flip as pending.
	void Flip(bool queued_at_submit);
	void Flip(void* dst_gpu_addr, uint32_t value);
	void FlipWithInterrupt(uint32_t eop_event_type, uint32_t cache_action, void* dst_gpu_addr, uint32_t value);
	void QueueQueuedGraphicsInterrupt();
	void WriteBack();
	// Copies guest bytes the processor reads at record time once no GPU writer owns newer content.
	[[nodiscard]] bool ReadCurrentGuestBytes(uint64_t vaddr, void* dst, uint64_t size);
	void MemoryBarrier(uint8_t producers = CommandBuffer::BarrierProducerAll);
	void RenderTextureBarrier(uint64_t vaddr, uint64_t size);
	void DepthStencilBarrier(uint64_t vaddr, uint64_t size);
	void DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode);
	// Records one dispatch; a nonzero indirect_args_address takes the group counts from that
	// record on the device. False when those arguments have to be read on the host instead.
	[[nodiscard]] bool RecordDispatch(uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode,
	                                  uint64_t indirect_args_address);
	void DispatchIndirect(uint32_t data_offset, uint32_t mode);
	void DispatchIndirectAbsolute(uint64_t address, uint32_t mode);
	void WaitFlipDone(uint32_t video_out_handle, uint32_t display_buffer_index);
	void TriggerEvent(uint32_t event_type, uint32_t event_index, uint64_t event_address = 0);

	void                           SetUserDataMarker(HW::UserSgprType type) { m_user_data_marker = type; }
	[[nodiscard]] HW::UserSgprType GetUserDataMarker() const { return m_user_data_marker; }
	void                           SetEmbeddedDataMarker(const uint32_t* buffer, uint32_t num_dw, uint32_t align) {}
	void                           PushMarker(const char* str) {}
	void                           PopMarker() {}

	void PrefetchL2(void* addr, uint32_t size) {}
	void ClearGds(uint64_t dw_offset, uint64_t dw_count, uint32_t clear_value);
	void WriteGds(uint64_t dw_offset, uint64_t src_vaddr, uint64_t dw_count);
	void CopyGds(uint64_t src_dw_offset, uint64_t dst_dw_offset, uint64_t dw_count);
	void ReadGds(uint32_t* dst, uint64_t dw_offset, uint64_t dw_count);
	// Integration seam: the open recording, so a fixture can record a production GPU writer ahead
	// of a packet. Not for runtime use.
	[[nodiscard]] CommandBuffer* RecordingBufferForTesting()
	{
		Core::LockGuard lock(m_mutex);
		return m_current_buffer >= 0 ? m_buffer[m_current_buffer] : nullptr;
	}

	void ResetDeCe();
	void WaitCe();
	void WaitDeDiff(uint32_t diff);
	void IncremenetDe();
	void IncremenetCe();

	void WriteConstRam(uint32_t offset, const uint32_t* src, uint32_t dw_num);
	void DumpConstRam(uint32_t* dst, uint32_t offset, uint32_t dw_num);

	struct SuspendedRun
	{
		uint32_t*   data             = nullptr;
		uint32_t    num_dw           = 0;
		// Where data lives in guest memory; null when its words have no single guest origin.
		const uint32_t* guest_data   = nullptr;
		const void* address          = nullptr;
		uint64_t    reference        = 0;
		uint64_t    mask             = 0;
		uint32_t    function         = 0;
		uint32_t    size             = 0;
		uint64_t    blocked_since_ns = 0;
		// Ordered on the device behind a producer of another queue (PassSuspendedWaitOnDevice).
		bool passed_on_device = false;
		// A REWIND, which the guest releases after its submit returns.
		bool rewind = false;
	};

	[[nodiscard]] bool PassSuspendedWaitOnDevice(const SuspendedRun& suspended);
	void WaitRegMem32(uint32_t func, const uint32_t* addr, uint32_t ref, uint32_t mask, uint32_t poll);
	void WaitRegMem64(uint32_t func, const uint64_t* addr, uint64_t ref, uint64_t mask, uint32_t poll);
	[[nodiscard]] bool BranchCompare(uint32_t func, const uint64_t* addr, uint64_t ref, uint64_t mask);
	void WriteData(uint32_t* dst, const uint32_t* src, uint32_t dw_num, uint32_t write_control, bool custom, bool matching_wait_mem64);
	[[nodiscard]] bool HasPendingDeferredWrite(const uint32_t* dst, uint32_t size_bytes) const;
	void DeferWriteData(uint32_t* dst, const uint32_t* src, uint32_t dw_num);
	void RetireBeforeStore(uint64_t dst, uint32_t size_bytes);
	[[nodiscard]] bool DeferImmediateStore(uint64_t dst, uint32_t value);

	// guest_data: where data lives in guest memory (data itself for a live run,
	// the copied buffer for a snapshot), or null when it has no single origin.
	void Run(uint32_t* data, uint32_t num_dw, const uint32_t* source_data, const uint32_t* guest_data);
	[[nodiscard]] bool TakeSuspendedRun(SuspendedRun* run);
	[[nodiscard]] bool IsSuspendRunRequested() const { return m_suspend_run_requested; }
	void               MarkSuspendedWaitRewind() { m_suspended_run.rewind = true; }
	[[nodiscard]] const uint32_t* GetActiveRunBegin() const { return m_active_run_begin; }
	[[nodiscard]] const uint32_t* GetActiveRunGuest() const { return m_active_run_guest; }
	[[nodiscard]] const uint32_t* GetActiveRunEnd() const { return m_active_run_end; }

	[[nodiscard]] const FlipInfo& GetFlip() const { return m_flip; }
	void                          SetFlipsQueuedAtSubmit(uint32_t count)
	{
		EXIT_IF(m_flips_queued_at_submit != 0u);
		m_flips_queued_at_submit = count;
	}
	[[nodiscard]] bool TakeFlipQueuedAtSubmit()
	{
		if (m_flips_queued_at_submit == 0u)
		{
			return false;
		}
		m_flips_queued_at_submit--;
		return true;
	}
	void                          SetFlip(const FlipInfo& flip)
	{
		m_flip                        = flip;
		m_flip_issued                 = false;
		m_completion_callback_sources = 0u;
	}
	[[nodiscard]] bool    FlipIssued() const { return m_flip_issued; }
	[[nodiscard]] bool    CompletionCallbackIssued() const { return m_completion_callback_sources != 0u; }
	[[nodiscard]] uint8_t CompletionCallbackSources() const { return m_completion_callback_sources; }
	// A wait on a plain label store was answered by queue order or by a device wait on the
	// producer's queue; the batch still retires that submission before it ends.
	[[nodiscard]] bool TakeConsolidatedPlainWait()
	{
		const bool pending        = m_consolidated_plain_wait;
		m_consolidated_plain_wait = false;
		m_consolidated_producers.clear();
		return pending;
	}

	[[nodiscard]] uint64_t GetSumbitId() const { return m_sumbit_id; }
	void                   SetSumbitId(uint64_t sumbit_id) { m_sumbit_id = sumbit_id; }

private:
	void DispatchIndirectAtAddress(uint64_t address, uint32_t mode);
	bool                 DrawIndexIndirectOnDevice(uint64_t args_address);
	void                 ResolveNumInstancesLatch();
	// The inputs prepared ahead for the indexed draw this processor is at, or null.
	PreparedDrawInputs*  TakePreparedDrawInputs();
	void                 StopDrawFronts();
	void                 ReleaseDrawFronts();
	static constexpr int VK_BUFFERS_NUM = static_cast<int>(CommandProcessorSubmissionSlots::SlotCount);
	void                 CompleteSubmittedThroughLocked(SubmissionId target, SubmissionId* latest_completed);
	void                 TryCompleteSubmittedLocked(SubmissionId* latest_completed);
	SubmissionId         SubmitCurrentLocked(SubmissionId* latest_completed);
	void                 PublishCompletedSubmissions();
	void                 WaitUntilPublishedUnlessReentrant(SubmissionId submission);
	SubmissionId         BufferFlushForGpuWait();
	void                 WaitProducer(SubmissionId producer);
	void                 SubmitRecordedWorkIfGpuIdle();
	void                 SubmitRecordedDispatchesBeforeDraw();

	struct Counter
	{
		Core::Mutex   mutex;
		Core::CondVar cond_var;
		uint32_t      value = 0;
	};

	HW::Context      m_ctx;
	std::optional<HW::Context> m_saved_ctx;
	HW::UserConfig   m_ucfg;
	HW::Shader       m_sh_ctx;
	HW::UserSgprType m_user_data_marker    = HW::UserSgprType::Unknown;
	uint32_t         m_index_type_and_size = 0;
	uint32_t         m_index_buffer_size   = 0;
	uint64_t         m_index_base_addr     = 0;
	uint64_t         m_draw_indirect_args_base_addr     = 0;
	uint64_t         m_dispatch_indirect_args_base_addr = 0;
	uint32_t         m_num_instances       = 1;
	// A device-side DRAW_INDEX_INDIRECT of this submission latched NUM_INSTANCES; m_num_instances
	// holds it only once the host reads the latch after that submission completes.
	bool         m_num_instances_latched = false;
	SubmissionId m_num_instances_latch;

	Core::Mutex m_mutex;
	Core::Mutex m_run_mutex;

	CommandBuffer*                  m_buffer[VK_BUFFERS_NUM] = {};
	int                             m_current_buffer         = -1;
	CommandProcessorSubmissionSlots m_submission_slots;
	GpuSubmissionPublicationGate    m_publication_gate;
	int                             m_queue = -1;

	Counter m_de_counter;
	Counter m_ce_counter;

	uint32_t m_const_ram[0x3000] = {0};

	FlipInfo m_flip;
	bool     m_flip_issued                 = false;
	uint32_t m_flips_queued_at_submit      = 0;
	// Submission that recorded the latest GPU flip to each display buffer
	// index. Its flip request reaches the flip queue only on completion.
	struct RecordedFlip
	{
		int          handle = 0;
		SubmissionId submission;
		bool         valid = false;
	};
	std::array<RecordedFlip, 16> m_recorded_flips {};
	void                         RecordFlipSubmissionLocked();
	// Which completion callbacks the batch recorded (GraphicsBatchCanDeferSubmissionCompletion bits).
	uint8_t  m_completion_callback_sources = 0u;
	bool     m_consolidated_plain_wait     = false;
	// The newest consolidated producer of each queue.
	std::vector<SubmissionId> m_consolidated_producers;
	// Draws and dispatches recorded since this processor's last submission.
	uint32_t        m_operations_since_submit     = 0;
	// When this processor last submitted a command buffer.
	std::chrono::steady_clock::time_point m_last_submit_time;
	// A guest dispatch is recorded in the current command buffer.
	bool            m_dispatch_recorded           = false;
	uint64_t        m_recorded_dispatch_groups    = 0;
	uint32_t        m_recorded_dispatches         = 0;
	uint64_t m_sumbit_id                   = 0;
	uint64_t m_synthetic_occlusion_counter = 0;
	uint32_t m_last_pm4_op                 = 0;
	uint32_t m_last_pm4_dw                 = 0;
	const uint32_t* m_active_run_begin     = nullptr;
	const uint32_t* m_active_run_end       = nullptr;
	const uint32_t* m_active_run_guest     = nullptr;
	// The header of the packet this processor is at.
	const uint32_t* m_packet               = nullptr;
	// Prepare the inputs of the indexed draws that follow; their shadow processors only replay registers.
	std::array<DrawFront*, 2>    m_draw_fronts {};
	std::atomic<const uint32_t*> m_draw_front_claimed {nullptr};
	// A shadow processor's own front.
	DrawFront*                      m_draw_front        = nullptr;
	bool                            m_draw_front_shadow = false;
	GpuSubmissionCoordinator* const m_submission_coordinator;
	bool            m_suspend_run_requested = false;
	bool            m_suspended_run_valid   = false;
	SuspendedRun    m_suspended_run;

	void RequestSuspendedWait(const void* address, uint32_t size, uint32_t function, uint64_t reference, uint64_t mask)
	{
		m_suspend_run_requested = true;
		m_suspended_run.address = address;
		m_suspended_run.size = size;
		m_suspended_run.function = function;
		m_suspended_run.reference = reference;
		m_suspended_run.mask = mask;
	}
};

// Wakes a ring when the GPU completes its oldest pending submission, which
// signals its queue timeline (CommandBuffer::Execute). Otherwise the ring sees
// a completion only when its bounded wait expires, and a guest spinning on an
// end-of-pipe label loses up to that bound per submission.
class SubmissionTimelineWaiter
{
public:
	SubmissionTimelineWaiter(Core::Mutex* ring_mutex, Core::CondVar* ring_cond_var)
	    : m_ring_mutex(ring_mutex), m_ring_cond_var(ring_cond_var)
	{
	}
	~SubmissionTimelineWaiter() { KYTY_NOT_IMPLEMENTED; }

	KYTY_CLASS_NO_COPY(SubmissionTimelineWaiter);

	// Called with the ring mutex held. False when the value already fired but
	// its fence was not yet visible: the ring keeps its bounded wait then.
	bool Arm(VkDevice device, VkSemaphore semaphore, uint64_t value);

private:
	static void ThreadRun(void* data);

	Core::Mutex    m_mutex;
	Core::CondVar  m_cond_var;
	Core::Mutex*   m_ring_mutex    = nullptr;
	Core::CondVar* m_ring_cond_var = nullptr;
	VkDevice       m_device        = nullptr;
	VkSemaphore    m_semaphore     = nullptr;
	uint64_t       m_target        = 0;
	uint64_t       m_fired         = 0;
	bool           m_started       = false;
};

// The submission each finished batch ended with. A release ticket retires once the batches it covers finished and
// their submissions completed on the device, the state Gpu::WaitLocked guarantees.
class BatchEndLog
{
public:
	void Note(uint64_t count, SubmissionId submission)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_ends.push_back({count, submission});
		if (m_ends.size() > kCapacity)
		{
			m_ends.pop_front();
		}
	}

	// Submission of the batch that finished at `count`. An aged-out count answers with the oldest kept one,
	// which is later and therefore only delays retirement; a count past the newest answers with the newest.
	[[nodiscard]] bool Find(uint64_t count, SubmissionId* submission) const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (m_ends.empty())
		{
			return false;
		}
		const auto it = std::find_if(m_ends.begin(), m_ends.end(), [count](const End& end) { return end.count >= count; });
		*submission   = (it != m_ends.end() ? *it : m_ends.back()).submission;
		return true;
	}

private:
	struct End
	{
		uint64_t     count;
		SubmissionId submission;
	};
	static constexpr size_t kCapacity = 256;

	mutable std::mutex m_mutex;
	std::deque<End>    m_ends;
};

class GraphicsRing
{
public:
	GraphicsRing() { if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); } }
	virtual ~GraphicsRing() { KYTY_NOT_IMPLEMENTED; }

	KYTY_CLASS_NO_COPY(GraphicsRing);

	struct DecodeCompletion
	{
		void Wait()
		{
			Core::LockGuard lock(mutex);
			while (!complete)
			{
				Kernel::PthreadInterruptibleWait(&condition, &mutex);
			}
		}

		void Signal()
		{
			{
				Core::LockGuard lock(mutex);
				complete = true;
			}
			condition.SignalAll();
		}

		Core::Mutex   mutex;
		Core::CondVar condition;
		bool          complete = false;
	};

	// Queues a batch and returns the decode its submitter awaits before returning to the guest, or null.
	// The caller awaits it after leaving the submission admission gate.
	[[nodiscard]] std::shared_ptr<DecodeCompletion> Submit(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer,
	                                                       uint32_t num_const_dw, int handle, int index, int flip_mode, int64_t flip_arg,
	                                                       bool with_api_flip, GraphicsSubmissionCompletion completion);
	void Done();
	void WaitForIdle();
	bool IsIdle();
	void HoldParkedDecode(bool hold);

	// Monotonic counters for release tickets: a ticket holds EnqueuedBatches() and is retired once
	// FinishedBatches() reaches it. Finished means the batch ran to its end, the point WaitForIdle waits for.
	[[nodiscard]] uint64_t EnqueuedBatches() const { return m_enqueued_batches.load(); }
	// Retired: the first `count` batches ran to their end and their submissions completed on the device.
	[[nodiscard]] bool     IsRetired(uint64_t count) const;
	void                   WaitRetired(uint64_t count);

	void SetCp(CommandProcessor* cp)
	{
		m_cp = cp;
		Start();
	}

private:
	void Start()
	{
		Core::Thread t(ThreadBatchRun, this);
		t.Detach();
	}

	struct CmdBuffer
	{
		struct Snapshot
		{
			std::vector<uint32_t>                               words;
			std::vector<std::shared_ptr<std::vector<uint32_t>>> indirect_register_blocks;
		};

		std::shared_ptr<Snapshot> snapshot;
		uint32_t*                 data        = nullptr;
		const uint32_t*           source_data = nullptr;
		uint32_t                  num_dw      = 0;
	};

	struct CmdBatch
	{
		CmdBuffer draw_buffer;
		CmdBuffer const_buffer;

		CommandProcessor::FlipInfo flip;
		// True only for GraphicsRunSubmitAndFlip. Do not infer from flip.handle:
		// handle 0 is a legal VideoOut handle, and plain Submit also stores zeros.
		bool                           with_api_flip = false;
		GraphicsSubmissionCompletion completion   = GraphicsSubmissionCompletion::None;
		std::shared_ptr<DecodeCompletion> decode_completion;
		// Signalled when this batch's decode ends or is suspended; the next submitter that returns early waits on it.
		std::shared_ptr<DecodeCompletion> follow_completion;
		// Its submitter already returned (or may return) before this batch decodes: its memory waits must all be
		// produced inside it, so it can never need the guest to release its decode.
		bool                              returns_before_decode = false;
		// Top-level R_FLIP packets the submit already counted as pending.
		uint32_t                          flips_queued_at_submit = 0;
	};

	static void ThreadBatchRun(void* data);
	static CmdBuffer SnapshotCommandBuffer(uint32_t* data, uint32_t num_dw);

	CmdBatch GetCmdBatch();
	void     SetDecodeReleased(const CmdBatch* current, bool released);

	Core::Mutex          m_mutex;
	// Set while decode waits on a value no submitted GPU work produces.
	bool                 m_decode_released = false;
	// Follow completion of the latest submitted batch.
	std::shared_ptr<DecodeCompletion> m_previous_follow_completion;
	// Set by a quiesce: decode parked on such a value counts as drained and does not resume until the hold ends.
	bool                 m_parked_decode_hold = false;
	// Only the ring thread touches it: a deferred completion it still pumps while idle.
	bool                 m_async_completion_pending = false;
	Core::CondVar        m_cond_var;
	Core::CondVar        m_idle_cond_var;
	Core::CondVar        m_finished_cond_var;
	std::atomic_uint64_t m_enqueued_batches {0};
	std::atomic_uint64_t m_finished_batches {0};
	BatchEndLog          m_batch_ends;
	SubmissionTimelineWaiter m_timeline_waiter {&m_mutex, &m_cond_var};
	Core::List<CmdBatch> m_cmd_batches;
	bool                 m_done = true;
	bool                 m_idle = true;

	CommandProcessor* m_cp = nullptr;
};

class ComputeRing
{
public:
	ComputeRing() = default;
	virtual ~ComputeRing() { KYTY_NOT_IMPLEMENTED; }

	KYTY_CLASS_NO_COPY(ComputeRing);

	void MapComputeQueue(uint32_t* ring_addr, uint32_t ring_size_dw, uint32_t* read_ptr_addr);
	void DingDong(uint32_t offset_dw);
	void Done();
	void WaitForIdle();
	bool IsIdle();

	// Same ticket counters as GraphicsRing; a doorbell is the unit, and the run that consumes it finishes it.
	[[nodiscard]] uint64_t EnqueuedBatches() const { return m_enqueued_doorbells.load(); }
	[[nodiscard]] bool     IsRetired(uint64_t count) const;
	void                   WaitRetired(uint64_t count);

	void SetCp(CommandProcessor* cp)
	{
		m_cp = cp;
		Start();
	}

	[[nodiscard]] int GetQueueId() const { return m_queue_id; }
	void              SetQueueId(int id) { m_queue_id = id; }

	void SetActive(bool flag);
	bool IsActive();

private:
	void Start()
	{
		Core::Thread t(ThreadRun, this);
		t.Detach();
	}

	static void ThreadRun(void* data);

	Core::Mutex   m_mutex;
	Core::CondVar m_cond_var;
	Core::CondVar m_idle_cond_var;
	Core::CondVar m_finished_cond_var;
	std::atomic_uint64_t m_enqueued_doorbells {0};
	std::atomic_uint64_t m_finished_doorbells {0};
	BatchEndLog          m_batch_ends;
	SubmissionTimelineWaiter m_timeline_waiter {&m_mutex, &m_cond_var};
	bool          m_done = true;
	bool          m_idle = true;
	// Submitted work whose completions (end-of-pipe labels, interrupts) the
	// idle loop still has to publish; nothing else polls this queue's fences.
	bool          m_completion_pending = false;

	CommandProcessor* m_cp       = nullptr;
	int               m_queue_id = -1;

	bool      m_active                  = false;
	uint32_t* m_ring_addr               = nullptr;
	uint32_t* m_read_ptr_addr           = nullptr;
	uint32_t* m_internal_buffer         = nullptr;
	uint32_t  m_ring_size_dw            = 0;
	uint32_t  m_run_offset_dw           = 0;
	uint32_t  m_last_dingdong_offset_dw = 0;
};

class Gpu
{
public:
	Gpu()
	{
		if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); }
		Init();
	}
	virtual ~Gpu() { KYTY_NOT_IMPLEMENTED; }

	KYTY_CLASS_NO_COPY(Gpu);

	void     Submit(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer, uint32_t num_const_dw,
	                GraphicsSubmissionCompletion completion);
	bool     SubmitAgcAsync(uint32_t queue_handle, uint32_t* cmd_buffer, uint32_t num_dw);
	void     SubmitAndFlip(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer, uint32_t num_const_dw, int handle,
	                       int index, int flip_mode, int64_t flip_arg);
	uint32_t MapComputeQueue(uint32_t pipe_id, uint32_t queue_id, uint32_t* ring_addr, uint32_t ring_size_dw, uint32_t* read_ptr_addr);
	void     Unmap(uint32_t ring_id);
	void     DingDong(uint32_t ring_id, uint32_t offset_dw);
	void     Done();
	void     Wait();
	void     WaitSubmission(SubmissionId submission);
	bool     SubmitForDeviceWait(SubmissionId submission, VkSemaphore* timeline, uint64_t* value);
	bool     RunQuiesced(GraphicsRunQuiescedAction action, void* data);
	// A ticket stands for the work every ring had in flight when it was taken (0 when none). It never
	// quiesces: later submissions are not part of it, so guest memory it protects must not be reachable by them.
	uint64_t TakeReleaseTicket();
	bool     IsReleaseTicketRetired(uint64_t ticket);
	void     WaitReleaseTicket(uint64_t ticket);
	int      GetFrameNum();
	bool     AreSubmitsAllowed();

private:
	void Init();
	void WaitLocked();
	void HoldParkedDecode(bool hold);

	ComputeRing* GetRing(uint32_t ring_id);

	GpuSubmissionAdmissionGate m_submission_admission_gate;
	std::mutex                 m_topology_mutex;
	GpuSubmissionCoordinator   m_submission_coordinator;

	CommandProcessor* m_gfx_cp   = nullptr;
	GraphicsRing*     m_gfx_ring = nullptr;

	CommandProcessor* m_compute_cp[8]    = {};
	ComputeRing*      m_compute_ring[64] = {};
	GraphicsAgcAsyncQueueSlots m_agc_async_queue_slots;
	GraphicsRing*              m_agc_async_ring[GraphicsAgcAsyncQueueSlots::Capacity] = {};

	std::atomic_int m_done_num = 0;

	struct ReleaseTicket
	{
		uint64_t                                         id = 0;
		std::vector<std::pair<GraphicsRing*, uint64_t>> graphics;
		std::vector<std::pair<ComputeRing*, uint64_t>>  compute;
	};
	[[nodiscard]] static bool IsReleaseTicketFinished(const ReleaseTicket& ticket);
	// Retirement is monotonic in id, so only the front can be the next to retire.
	void PruneRetiredTicketsLocked();

	std::mutex               m_ticket_mutex;
	std::deque<ReleaseTicket> m_release_tickets;
	uint64_t                 m_last_ticket_id    = 0;
	uint64_t                 m_retired_ticket_id = 0;
};

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_SRC_GRAPHICS_GRAPHICSRUNINTERNAL_H_ */
