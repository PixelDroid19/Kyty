#include "Emulator/Graphics/GraphicsRun.h"

#include "GraphicsComputeRegisters.h"

#include "Kyty/Core/BringUp.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/LinkList.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/VirtualMemory.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/CommandProcessorSubmissionSlots.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GpuSubmissionPublicationGate.h"
#include "Emulator/Graphics/GpuWriteHistory.h"
#include "Emulator/Graphics/GuestDeviceAddress.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/Graphics.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Pm4.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Kernel/Pthread.h"
#include "Emulator/Log.h"
#include "Emulator/Ports/ProgressPort.h"
#include "Emulator/Profiler.h"

#include "GraphicsRunTrace.h"
#include "GraphicsRunWaitPolicy.h"

#include <atomic>
#include <chrono>
#include <cinttypes>
#include <condition_variable>
#include <limits>
#include <memory>
#include <vector>

#ifdef KYTY_EMU_ENABLED

#include "GraphicsRunDrawFront.h"
#include "GraphicsRunInternal.h"

namespace Kyty::Libs::Graphics {


hw_ctx_parser_func_t   g_hw_ctx_func[Pm4::CX_NUM]          = {};
hw_ctx_indirect_func_t g_hw_ctx_indirect_func[Pm4::CX_NUM] = {};
hw_sh_parser_func_t    g_hw_sh_func[Pm4::SH_NUM]           = {};
hw_sh_indirect_func_t  g_hw_sh_indirect_func[Pm4::SH_NUM]  = {};
hw_uc_parser_func_t    g_hw_uc_func[Pm4::UC_NUM]           = {};
hw_uc_indirect_func_t  g_hw_uc_indirect_func[Pm4::UC_NUM]  = {};
hw_sh_parser_func_t    g_hw_sh_custom_func[Pm4::R_NUM]     = {};
cp_op_parser_func_t    g_cp_op_func[256]                   = {};
cp_op_parser_func_t    g_cp_op_custom_func[Pm4::R_NUM]     = {};

Gpu* g_gpu = nullptr;

GraphicsRunType3DispatchResult GraphicsRunDispatchType3Packet(CommandProcessor* cp, uint32_t cmd_id, const uint32_t* body,
                                                              uint32_t available_body_dw, uint32_t num_dw, cp_op_parser_func_t handler)
{
	GraphicsRunType3DispatchResult result {};
	if ((cmd_id >> 30u) != 3u || body == nullptr)
	{
		return result;
	}

	const uint32_t special_packet_dw = Pm4::Pm4SpecialType3PacketDwords(cmd_id);
	const uint32_t packet_dw         = special_packet_dw != 0u ? special_packet_dw : KYTY_PM4_LEN(cmd_id);
	if (packet_dw < 2u)
	{
		return result;
	}

	result.packet_body_dw = packet_dw - 1u;
	if (result.packet_body_dw > available_body_dw)
	{
		return result;
	}
	if (handler == nullptr)
	{
		result.status = GraphicsRunType3DispatchStatus::MissingHandler;
		return result;
	}

	result.consumed_dw = handler(cp, cmd_id, body, result.packet_body_dw, available_body_dw, num_dw);
	if (result.consumed_dw > available_body_dw)
	{
		result.status = GraphicsRunType3DispatchStatus::OverConsumed;
		return result;
	}

	result.status = GraphicsRunType3DispatchStatus::Ready;
	return result;
}

bool GraphicsRunType3PacketAt(const uint32_t* stream, uint32_t available_dw, uint32_t offset, uint32_t expected_header)
{
	if (stream == nullptr || offset >= available_dw || (expected_header >> 30u) != 3u || stream[offset] != expected_header)
	{
		return false;
	}

	const uint32_t special_packet_dw = Pm4::Pm4SpecialType3PacketDwords(expected_header);
	const uint32_t packet_dw         = special_packet_dw != 0u ? special_packet_dw : KYTY_PM4_LEN(expected_header);
	return packet_dw >= 2u && packet_dw <= available_dw - offset;
}

bool GraphicsRunIndirectArgumentAddress(uint64_t base, uint32_t offset, uint64_t size, uint64_t* address)
{
	if (address == nullptr || size == 0u || static_cast<uint64_t>(offset) > std::numeric_limits<uint64_t>::max() - base)
	{
		return false;
	}

	const uint64_t resolved = base + offset;
	if (size > std::numeric_limits<uint64_t>::max() - resolved)
	{
		return false;
	}

	*address = resolved;
	return true;
}

void GraphicsRunInit()
{
	if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); }

	EXIT_IF(g_gpu != nullptr);

	graphics_init_jmp_tables();

	g_gpu = new Gpu;
}

// A submitter awaits its batch's decode outside the admission gate: a batch suspended on a store from
// the CPU keeps its submitter waiting, and a quiesced unmap that runs ahead of that store must still enter.
static void AwaitSubmittedDecode(const std::shared_ptr<GraphicsRing::DecodeCompletion>& decode)
{
	if (decode != nullptr)
	{
		decode->Wait();
	}
}

void Gpu::Submit(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer, uint32_t num_const_dw,
                 GraphicsSubmissionCompletion completion)
{
	AwaitSubmittedDecode(m_submission_admission_gate.RunAdmitted(
	    [&] { return m_gfx_ring->Submit(cmd_draw_buffer, num_draw_dw, cmd_const_buffer, num_const_dw, 0, 0, 0, 0, false, completion); }));
}

bool Gpu::SubmitAgcAsync(uint32_t queue_handle, uint32_t* cmd_buffer, uint32_t num_dw)
{
	std::shared_ptr<GraphicsRing::DecodeCompletion> decode;
	const bool                                      submitted = m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    GraphicsRing* ring = nullptr;
		    {
			    std::lock_guard<std::mutex> topology_lock(m_topology_mutex);
			    bool unavailable[GraphicsAgcAsyncQueueSlots::Capacity] = {};
			    for (int slot = 0; slot < GraphicsAgcAsyncQueueSlots::Capacity; slot++)
			    {
				    unavailable[slot] = m_compute_cp[slot] != nullptr && m_agc_async_ring[slot] == nullptr;
			    }
			    const int slot = m_agc_async_queue_slots.Bind(queue_handle, unavailable);
			    if (slot < 0)
			    {
				    return false;
			    }
			    if (m_agc_async_ring[slot] == nullptr)
			    {
				    EXIT_IF(m_compute_cp[slot] != nullptr);
				    m_compute_cp[slot]   = new CommandProcessor(&m_submission_coordinator, GraphicContext::QUEUE_COMPUTE_START + slot);
				    m_agc_async_ring[slot] = new GraphicsRing;
				    m_agc_async_ring[slot]->SetCp(m_compute_cp[slot]);
			    }
			    ring = m_agc_async_ring[slot];
		    }
		    decode = ring->Submit(cmd_buffer, num_dw, nullptr, 0, 0, 0, 0, 0, false, GraphicsSubmissionCompletion::None);
		    return true;
	    });
	AwaitSubmittedDecode(decode);
	return submitted;
}

void Gpu::SubmitAndFlip(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer, uint32_t num_const_dw, int handle,
                        int index, int flip_mode, int64_t flip_arg)
{
	AwaitSubmittedDecode(m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    return m_gfx_ring->Submit(cmd_draw_buffer, num_draw_dw, cmd_const_buffer, num_const_dw, handle, index, flip_mode, flip_arg, true,
		                              GraphicsSubmissionCompletion::None);
	    }));
}

uint32_t Gpu::MapComputeQueue(uint32_t pipe_id, uint32_t queue_id, uint32_t* ring_addr, uint32_t ring_size_dw, uint32_t* read_ptr_addr)
{
	if (ring_addr == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ring_addr == nullptr condition ignored (continuing)\n"); }
	if (ring_size_dw == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ring_size_dw == 0 condition ignored (continuing)\n"); }
	if (read_ptr_addr == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: read_ptr_addr == nullptr condition ignored (continuing)\n"); }

	return m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    auto v = pipe_id * 8 + queue_id;

		    if (v >= 64) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: v >= 64 condition ignored (continuing)\n"); }

		    //	for (int i = 0; i < 8; i++)
		    //	{
		    //		EXIT_NOT_IMPLEMENTED(m_compute_ring[pipe_id * 8 + i] != nullptr && m_compute_ring[pipe_id * 8 + i]->IsActive());
		    //	}

		    auto* ring = GetRing(v + 1);

		    ring->MapComputeQueue(ring_addr, ring_size_dw, read_ptr_addr);

		    EXIT_IF(!ring->IsActive());

		    *read_ptr_addr = 0;

		    return v + 1;
	    });
}

void Gpu::Unmap(uint32_t ring_id)
{
	m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    if (ring_id < 1 || ring_id > 64) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ring_id < 1 || ring_id > 64 condition ignored (continuing)\n"); }

		    auto* ring = GetRing(ring_id);

		    if (!ring->IsActive()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ring->IsActive() condition ignored (continuing)\n"); }

		    ring->SetActive(false);
	    });
}

void Gpu::DingDong(uint32_t ring_id, uint32_t offset_dw)
{
	m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    if (ring_id < 1 || ring_id > 64) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: ring_id < 1 || ring_id > 64 condition ignored (continuing)\n"); }
		    if (offset_dw == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: offset_dw == 0 condition ignored (continuing)\n"); }

		    auto* ring = GetRing(ring_id);

		    if (!ring->IsActive()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !ring->IsActive() condition ignored (continuing)\n"); }

		    ring->DingDong(offset_dw);
	    });
}

void Gpu::Done()
{
	m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    m_gfx_ring->Done();
		    for (auto* ring: m_agc_async_ring)
		    {
			    if (ring != nullptr)
			    {
				    ring->Done();
			    }
		    }
		    for (auto& cr: m_compute_ring)
		    {
			    if (cr != nullptr)
			    {
				    cr->Done();
			    }
		    }

		    m_done_num++;
	    });
}

bool Gpu::AreSubmitsAllowed()
{
	return m_submission_admission_gate.RunAdmitted(
	    [&]
	    {
		    if (m_gfx_ring->IsIdle())
		    {
			    for (auto* ring: m_agc_async_ring)
			    {
				    if (ring != nullptr && !ring->IsIdle())
				    {
					    return false;
				    }
			    }
			    for (auto& cr: m_compute_ring)
			    {
				    if (cr != nullptr && !cr->IsIdle())
				    {
					    return false;
				    }
			    }
			    return true;
		    }
		    return false;
	    });
}

int Gpu::GetFrameNum()
{
	return m_done_num;
}

void Gpu::Wait()
{
	m_submission_admission_gate.RunAdmitted([&] { WaitLocked(); });
}

void Gpu::WaitLocked()
{
	m_gfx_ring->WaitForIdle();
	for (auto* ring: m_agc_async_ring)
	{
		if (ring != nullptr)
		{
			ring->WaitForIdle();
		}
	}
	m_gfx_cp->SubmitAndWait();
	for (auto& cr: m_compute_ring)
	{
		if (cr != nullptr)
		{
			cr->WaitForIdle();
		}
	}
	for (auto& cp: m_compute_cp)
	{
		if (cp != nullptr)
		{
			cp->SubmitAndWait();
		}
	}
}

uint64_t Gpu::TakeReleaseTicket()
{
	ReleaseTicket ticket;
	const auto    note_graphics = [&](GraphicsRing* ring)
	{
		const uint64_t enqueued = ring->EnqueuedBatches();
		if (!ring->IsRetired(enqueued))
		{
			ticket.graphics.emplace_back(ring, enqueued);
		}
	};
	note_graphics(m_gfx_ring);
	for (auto* ring: m_agc_async_ring)
	{
		if (ring != nullptr)
		{
			note_graphics(ring);
		}
	}
	for (auto* ring: m_compute_ring)
	{
		if (ring == nullptr)
		{
			continue;
		}
		const uint64_t enqueued = ring->EnqueuedBatches();
		if (!ring->IsRetired(enqueued))
		{
			ticket.compute.emplace_back(ring, enqueued);
		}
	}
	if (ticket.graphics.empty() && ticket.compute.empty())
	{
		return 0;
	}

	std::lock_guard<std::mutex> lock(m_ticket_mutex);
	PruneRetiredTicketsLocked();
	ticket.id = ++m_last_ticket_id;
	m_release_tickets.push_back(std::move(ticket));
	return m_last_ticket_id;
}

bool Gpu::IsReleaseTicketFinished(const ReleaseTicket& ticket)
{
	return std::all_of(ticket.graphics.begin(), ticket.graphics.end(),
	                   [](const auto& entry) { return entry.first->IsRetired(entry.second); }) &&
	       std::all_of(ticket.compute.begin(), ticket.compute.end(),
	                   [](const auto& entry) { return entry.first->IsRetired(entry.second); });
}

void Gpu::PruneRetiredTicketsLocked()
{
	while (!m_release_tickets.empty() && IsReleaseTicketFinished(m_release_tickets.front()))
	{
		m_retired_ticket_id = m_release_tickets.front().id;
		m_release_tickets.pop_front();
	}
}

bool Gpu::IsReleaseTicketRetired(uint64_t ticket)
{
	std::lock_guard<std::mutex> lock(m_ticket_mutex);
	PruneRetiredTicketsLocked();
	return ticket <= m_retired_ticket_id;
}

void Gpu::WaitReleaseTicket(uint64_t ticket)
{
	// Rings are never destroyed, so the entry can be waited on without holding the ticket mutex.
	ReleaseTicket pending;
	{
		std::lock_guard<std::mutex> lock(m_ticket_mutex);
		const auto                  it = std::find_if(m_release_tickets.begin(), m_release_tickets.end(),
		                                              [ticket](const ReleaseTicket& entry) { return entry.id == ticket; });
		if (it == m_release_tickets.end())
		{
			return;
		}
		pending = *it;
	}
	for (const auto& [ring, count]: pending.graphics)
	{
		ring->WaitRetired(count);
	}
	for (const auto& [ring, count]: pending.compute)
	{
		ring->WaitRetired(count);
	}
}

bool Gpu::SubmitForDeviceWait(SubmissionId submission, VkSemaphore* timeline, uint64_t* value)
{
	CommandProcessor* owner = nullptr;
	{
		std::lock_guard<std::mutex> topology_lock(m_topology_mutex);
		for (auto* cp: m_compute_cp)
		{
			if (cp != nullptr && cp->OwnsSubmissionQueue(submission))
			{
				owner = cp;
				break;
			}
		}
		if (owner == nullptr && m_gfx_cp->OwnsSubmissionQueue(submission))
		{
			owner = m_gfx_cp;
		}
	}
	EXIT_IF(owner == nullptr);
	return owner->SubmitForDeviceWait(submission, timeline, value);
}

void Gpu::WaitSubmission(SubmissionId submission)
{
	// This is completion of work that already crossed the admission gate, not
	// a new admission. A quiesce drain waits for the ring worker, so taking the
	// gate here would deadlock that worker against WaitForIdle.
	CommandProcessor* owner = nullptr;
	{
		std::lock_guard<std::mutex> topology_lock(m_topology_mutex);
		if (m_gfx_cp->OwnsSubmissionQueue(submission))
		{
			owner = m_gfx_cp;
		} else
		{
			for (auto* cp: m_compute_cp)
			{
				if (cp != nullptr && cp->OwnsSubmissionQueue(submission))
				{
					owner = cp;
					break;
				}
			}
		}
	}
	if (owner != nullptr)
	{
		owner->WaitSubmission(submission);
		return;
	}
	EXIT("GPU submission wait has no owning command processor: queue=%" PRIu32 " sequence=%" PRIu64 "\n", submission.queue.Value(),
	     submission.sequence);
}

bool Gpu::RunQuiesced(GraphicsRunQuiescedAction action, void* data)
{
	EXIT_IF(action == nullptr);
	// The gate holds back the submission or host store a parked wait may need, so
	// draining such a ring to idle would deadlock against its own producer.
	return m_submission_admission_gate.RunQuiesced(
	    [&]
	    {
		    HoldParkedDecode(true);
		    WaitLocked();
	    },
	    [&]
	    {
		    const bool done = action(data);
		    HoldParkedDecode(false);
		    return done;
	    });
}

void Gpu::HoldParkedDecode(bool hold)
{
	m_gfx_ring->HoldParkedDecode(hold);
	for (auto* ring: m_agc_async_ring)
	{
		if (ring != nullptr)
		{
			ring->HoldParkedDecode(hold);
		}
	}
}

void Gpu::Init()
{
	EXIT_IF(m_gfx_cp != nullptr);
	EXIT_IF(m_gfx_ring != nullptr);

	m_gfx_cp   = new CommandProcessor(&m_submission_coordinator, GraphicContext::QUEUE_GFX);
	m_gfx_ring = new GraphicsRing;
	m_gfx_ring->SetCp(m_gfx_cp);

	EXIT_IF(GraphicContext::QUEUE_COMPUTE_NUM < 8);
}

ComputeRing* Gpu::GetRing(uint32_t ring_id)
{
	std::lock_guard<std::mutex> topology_lock(m_topology_mutex);

	int v        = static_cast<int>(ring_id - 1);
	int pipe_id  = v / 8;
	int queue_id = v % 8;
	EXIT_IF(m_agc_async_ring[pipe_id] != nullptr);

	if (m_compute_cp[pipe_id] == nullptr)
	{
		m_compute_cp[pipe_id] = new CommandProcessor(&m_submission_coordinator, GraphicContext::QUEUE_COMPUTE_START + pipe_id);
	}

	if (m_compute_ring[v] == nullptr)
	{
		m_compute_ring[v] = new ComputeRing;
		m_compute_ring[v]->SetQueueId(queue_id);
		m_compute_ring[v]->SetActive(false);
		m_compute_ring[v]->SetCp(m_compute_cp[pipe_id]);
	}

	return m_compute_ring[v];
}

void CommandProcessor::Reset()
{
	// No drain: the index buffers deleted below reach the delete list only after GpuMemory saw every
	// submission that used them complete, and the rest is processor state no recording reads.
	Core::LockGuard lock(m_mutex);

	GraphicsRenderDeleteIndexBuffers();

	m_sh_ctx.Reset();
	m_ucfg.Reset();
	m_ctx.Reset();
	m_saved_ctx.reset();
	m_index_type_and_size = 0;
	m_index_buffer_size   = 0;
	m_index_base_addr     = 0;
	m_user_data_marker    = HW::UserSgprType::Unknown;
	m_synthetic_occlusion_counter = 0;

	std::memset(m_const_ram, 0, sizeof(m_const_ram));
}

void CommandProcessor::ApplyContextState(uint32_t operation)
{
	// Only CX registers participate; SH/UCONFIG and queue execution state
	// remain live while a utility temporarily replaces the drawing context.
	switch (operation)
	{
		case 0: m_ctx.Reset(); break;
		case 1:
		case 3:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			if (operation == 3)
			{
				m_ctx.Reset();
			}
			break;
		case 2:
			EXIT_IF(!m_saved_ctx.has_value());
			m_ctx = *m_saved_ctx;
			m_saved_ctx.reset();
			break;
		default: EXIT("invalid context-state operation: %" PRIu32 "\n", operation);
	}
}

void CommandProcessor::BufferInit()
{
	Core::LockGuard lock(m_mutex);

	if (m_current_buffer < 0)
	{
		for (auto& buf: m_buffer)
		{
			EXIT_IF(buf != nullptr);

			buf = new CommandBuffer(m_queue);
			buf->SetParent(this);
			// buf->SetQueue(m_queue);
		}

		m_current_buffer = 0;
		SubmissionId submission;
		require_submission_success(m_submission_slots.BeginRecording(static_cast<uint32_t>(m_current_buffer), &submission, nullptr),
		                           "BeginRecording", m_queue, static_cast<uint32_t>(m_current_buffer));
		m_buffer[m_current_buffer]->SetSubmissionId(submission);
		m_last_pm4_op = 0;
		m_last_pm4_dw = 0;
		m_buffer[m_current_buffer]->Begin();
	}
}

SubmissionId CommandProcessor::BufferFlush()
{
	SubmissionId latest_completed;
	SubmissionId submitted;

	{
		Core::LockGuard lock(m_mutex);
		submitted = SubmitCurrentLocked(&latest_completed);
	}

	PublishCompletedSubmissions();
	WaitUntilPublishedUnlessReentrant(latest_completed);
	return submitted;
}

SubmissionId CommandProcessor::BufferFlushForGpuWait()
{
	SubmissionId latest_completed;
	SubmissionId submitted;

	{
		Core::LockGuard lock(m_mutex);
		submitted = SubmitCurrentLocked(&latest_completed);
	}

	PublishCompletedSubmissions();
	return submitted;
}

void CommandProcessor::SubmitRecordedWorkIfGpuIdle()
{
	// A title that waits for each frame on the CPU leaves the GPU idle while
	// the next batch is decoded. Submitting what is recorded so far lets the
	// GPU run while decoding continues. Once a submission's worth of
	// operations is recorded, every operation checks whether the queue went
	// idle, so the GPU waits at most one operation for the next batch.
	// A submission costs the CP thread about 30 us, so batches shorter than
	// the interval below are extended; that bounds the cost to a few percent
	// of the CP thread while the GPU waits at most that long.
	constexpr uint32_t operations_per_submission = 8;
	constexpr auto     min_submission_interval   = std::chrono::microseconds(1500);
	if (m_queue != GraphicContext::QUEUE_GFX)
	{
		return;
	}
	{
		Core::LockGuard lock(m_mutex);
		if (++m_operations_since_submit < operations_per_submission)
		{
			return;
		}
		if (std::chrono::steady_clock::now() - m_last_submit_time < min_submission_interval)
		{
			return;
		}
	}
	if (PumpCompletedSubmissions())
	{
		return;
	}
	(void)BufferFlushForGpuWait();
}

void CommandProcessor::SubmitRecordedDispatchesBeforeDraw()
{
	// Mesa's Intel driver can hang the GPU (verified on Gfx12.5) on a draw
	// that follows a dispatch in the same command buffer; a full barrier there
	// does not help, re-emitting all graphics state does. A new command buffer
	// starts with every graphics state emitted again.
	SubmissionId latest_completed;
	{
		Core::LockGuard lock(m_mutex);
		if (!m_dispatch_recorded)
		{
			return;
		}
		(void)SubmitCurrentLocked(&latest_completed);
	}
	PublishCompletedSubmissions();
}

SubmissionId CommandProcessor::SubmitCurrentLocked(SubmissionId* latest_completed)
{
	EXIT_IF(latest_completed == nullptr);
	DebugStatsRecordBufferFlush();
	TryCompleteSubmittedLocked(latest_completed);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
	EXIT_IF(m_buffer[m_current_buffer] == nullptr);

	const uint32_t submitted_slot = static_cast<uint32_t>(m_current_buffer);
	SubmissionId   submitted_id;
	if (!m_buffer[submitted_slot]->GetSubmissionId(&submitted_id)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_buffer[submitted_slot]->GetSubmissionId(&submitted_id) condition ignored (continuing)\n"); }
	if (VulkanSubmitFaultTraceEnabled())
	{
		m_buffer[submitted_slot]->SetSubmitFaultContext(m_sumbit_id, m_last_pm4_op, m_last_pm4_dw);
	}
	m_buffer[submitted_slot]->End();
	m_buffer[submitted_slot]->Execute();
	m_operations_since_submit = 0;
	m_last_submit_time        = std::chrono::steady_clock::now();
	m_dispatch_recorded        = false;
	m_recorded_dispatch_groups = 0;
	m_recorded_dispatches      = 0;
	require_submission_success(m_submission_slots.MarkSubmitted(submitted_slot), "MarkSubmitted", m_queue, submitted_slot);
	require_publication_success(m_publication_gate.RegisterSubmitted(submitted_id), "RegisterSubmitted", m_queue, submitted_id);

	const uint32_t recording_slot = (submitted_slot + 1u) % static_cast<uint32_t>(VK_BUFFERS_NUM);
	EXIT_IF(m_buffer[recording_slot] == nullptr);

	TryCompleteSubmittedLocked(latest_completed);
	if (m_buffer[recording_slot]->IsExecute())
	{
		SubmissionId slot_owner;
		if (!m_buffer[recording_slot]->GetSubmissionId(&slot_owner)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_buffer[recording_slot]->GetSubmissionId(&slot_owner) condition ignored (continuing)\n"); }
		CompleteSubmittedThroughLocked(slot_owner, latest_completed);
	}

	SubmissionId recording_id;
	require_submission_success(m_submission_slots.BeginRecording(recording_slot, &recording_id, nullptr), "BeginRecording", m_queue,
	                           recording_slot);
	m_current_buffer = static_cast<int>(recording_slot);
	m_buffer[recording_slot]->SetSubmissionId(recording_id);
	m_last_pm4_op = 0;
	m_last_pm4_dw = 0;
	m_buffer[recording_slot]->Begin();
	return submitted_id;
}

void CommandProcessor::TryCompleteSubmittedLocked(SubmissionId* latest_completed)
{
	EXIT_IF(latest_completed == nullptr);

	for (;;)
	{
		uint32_t     slot = 0;
		SubmissionId oldest;
		const auto   result = m_submission_slots.GetOldestSubmitted(&slot, &oldest);
		if (result == GpuSubmissionResult::UnknownSubmission)
		{
			return;
		}
		require_submission_success(result, "GetOldestSubmitted", m_queue, slot);
		EXIT_IF(slot >= static_cast<uint32_t>(VK_BUFFERS_NUM));
		EXIT_IF(!m_buffer[slot]->IsExecute());
		if (!m_buffer[slot]->TryCompleteFenceAndResetWithoutLabelCallbacks())
		{
			return;
		}

		require_submission_success(m_submission_slots.MarkFenceCompleted(slot), "MarkFenceCompleted", m_queue, slot);
		require_publication_success(m_publication_gate.MarkFenceComplete(oldest), "MarkFenceComplete", m_queue, oldest);
		*latest_completed = oldest;
	}
}

void CommandProcessor::CompleteSubmittedThroughLocked(SubmissionId target, SubmissionId* latest_completed)
{
	EXIT_IF(latest_completed == nullptr);
	EXIT_IF(!OwnsSubmissionQueue(target));

	for (;;)
	{
		uint32_t     slot = 0;
		SubmissionId oldest;
		require_submission_success(m_submission_slots.GetOldestSubmitted(&slot, &oldest), "GetOldestSubmitted", m_queue, slot);
		EXIT_IF(slot >= static_cast<uint32_t>(VK_BUFFERS_NUM));
		EXIT_IF(!m_buffer[slot]->IsExecute());

		m_buffer[slot]->WaitForFenceAndResetWithoutLabelCallbacks();
		require_submission_success(m_submission_slots.MarkFenceCompleted(slot), "MarkFenceCompleted", m_queue, slot);
		require_publication_success(m_publication_gate.MarkFenceComplete(oldest), "MarkFenceComplete", m_queue, oldest);
		*latest_completed = oldest;

		if (oldest == target)
		{
			return;
		}
	}
}

void CommandProcessor::PublishCompletedSubmissions()
{
	LabelDrainCompleted();
	for (;;)
	{
		SubmissionId ready;
		const auto   result = m_publication_gate.TryAcquireNextForPublication(&ready);
		if (result == GpuSubmissionPublicationResult::NotReady)
		{
			return;
		}
		require_publication_success(result, "TryAcquireNextForPublication", m_queue, ready);
		LabelCompleteSubmission(ready);
		GpuMemoryCompleteSubmission(ready);
		require_publication_success(m_publication_gate.MarkPublished(ready), "MarkPublished", m_queue, ready);
		require_submission_success(m_submission_slots.RetirePublished(ready), "RetirePublished", m_queue, 0);
	}
}

void CommandProcessor::WaitUntilPublishedUnlessReentrant(SubmissionId submission)
{
	if (submission.sequence == 0 || m_publication_gate.IsPublishingOnCurrentThread())
	{
		return;
	}
	const auto started = DebugStatsClock::now();
	TraceWait("publication_begin", m_queue, 0, 0, 0, 0, submission.sequence);
	require_publication_success(m_publication_gate.WaitUntilPublished(submission), "WaitUntilPublished", m_queue, submission);
	const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - started).count();
	TraceWait("publication_end", m_queue, 0, 0, 0, 0, submission.sequence, static_cast<uint64_t>(elapsed));
	// Guest bytes read before this wait returned may precede what the submission published.
	GpuDirtyPageTracker::NoteHostWrite();
}

void CommandProcessor::WaitSubmission(SubmissionId submission)
{
	EXIT_IF(!OwnsSubmissionQueue(submission));

	SubmissionId latest_completed;

	{
		Core::LockGuard lock(m_mutex);

		uint32_t           slot  = 0;
		GpuSubmissionState state = GpuSubmissionState::Completed;
		auto               find  = m_submission_slots.FindSlot(submission, &slot);
		if (find == GpuSubmissionResult::Success)
		{
			require_submission_success(m_submission_slots.GetState(submission, &state), "GetState", m_queue, slot);
		}
		if (find == GpuSubmissionResult::Success && state == GpuSubmissionState::Recording)
		{
			EXIT_IF(slot != static_cast<uint32_t>(m_current_buffer));
			(void)SubmitCurrentLocked(&latest_completed);
			find = m_submission_slots.FindSlot(submission, &slot);
			if (find == GpuSubmissionResult::Success)
			{
				require_submission_success(m_submission_slots.GetState(submission, &state), "GetState", m_queue, slot);
			}
		}
		if (find == GpuSubmissionResult::Success)
		{
			EXIT_IF(state != GpuSubmissionState::Submitted || !m_buffer[slot]->IsExecute());
			CompleteSubmittedThroughLocked(submission, &latest_completed);
		} else if (find != GpuSubmissionResult::UnknownSubmission)
		{
			require_submission_success(find, "FindSlot", m_queue, slot);
		}
	}

	PublishCompletedSubmissions();
	WaitUntilPublishedUnlessReentrant(submission);
	(void)GuestDeviceAddressAcknowledgeReader(submission);
}

bool CommandProcessor::IsSubmissionComplete(SubmissionId submission)
{
	EXIT_IF(!OwnsSubmissionQueue(submission));
	Core::LockGuard lock(m_mutex);

	uint32_t slot = 0;
	if (m_submission_slots.FindSlot(submission, &slot) != GpuSubmissionResult::Success)
	{
		return true;
	}
	GpuSubmissionState state = GpuSubmissionState::Completed;
	require_submission_success(m_submission_slots.GetState(submission, &state), "GetState", m_queue, slot);
	return state == GpuSubmissionState::Completed;
}

bool CommandProcessor::SubmitForDeviceWait(SubmissionId submission, VkSemaphore* timeline, uint64_t* value)
{
	EXIT_IF(!OwnsSubmissionQueue(submission) || timeline == nullptr || value == nullptr);
	Core::LockGuard lock(m_mutex);

	uint32_t           slot  = 0;
	GpuSubmissionState state = GpuSubmissionState::Completed;
	if (m_submission_slots.FindSlot(submission, &slot) != GpuSubmissionResult::Success)
	{
		return false;
	}
	require_submission_success(m_submission_slots.GetState(submission, &state), "GetState", m_queue, slot);
	if (state == GpuSubmissionState::Recording)
	{
		EXIT_IF(slot != static_cast<uint32_t>(m_current_buffer));
		SubmissionId latest_completed;
		(void)SubmitCurrentLocked(&latest_completed);
		if (m_submission_slots.FindSlot(submission, &slot) != GpuSubmissionResult::Success)
		{
			return false;
		}
	}
	VkDevice device = nullptr;
	return m_buffer[slot]->GetTimeline(&device, timeline, value);
}

// A label store pending on this queue is ordered before everything recorded after it. One pending
// on another queue is ordered on the device: the next submission of this queue waits for the
// producer's timeline. Either way the CP passes the wait without the host waiting for the GPU,
// and a later store of this batch retires the producer first (RetireBeforeStore).
bool CommandProcessor::ConsolidateWaitProducer(const SubmissionDependency& dependency)
{
	const bool same_queue = OwnsSubmissionQueue(dependency.producer);
	const auto effects    = static_cast<uint8_t>(dependency.effects);
	if (m_queue != GraphicContext::QUEUE_GFX || !GraphicsWaitRegMemCanConsolidateProducer(effects))
	{
		return false;
	}
	bool awaited = same_queue;
	if (!same_queue)
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		awaited = m_buffer[m_current_buffer]->AwaitsSubmissionOnDevice(dependency.producer);
	}
	if (!awaited)
	{
		// Work recorded before the wait is submitted first so that it does not wait too. A
		// resumed wait packet runs again and finds its producer already awaited.
		BufferFlushForGpuWait();
		(void)AwaitOnDevice(dependency.producer);
	}
	if ((effects & 2u) != 0u)
	{
		GpuMemoryDeferPendingStorageAliases();
	}
	MemoryBarrier();
	m_consolidated_plain_wait = true;
	// A newer producer of a queue covers its older ones.
	for (auto& producer: m_consolidated_producers)
	{
		if (producer.queue == dependency.producer.queue)
		{
			producer.sequence = std::max(producer.sequence, dependency.producer.sequence);
			return true;
		}
	}
	m_consolidated_producers.push_back(dependency.producer);
	return true;
}

bool CommandProcessor::PassSuspendedWaitOnDevice(const SuspendedRun& suspended)
{
	if (m_queue != GraphicContext::QUEUE_GFX)
	{
		return false;
	}
	SubmissionDependency dependency;
	return FindSuspendedWaitProducer(suspended.address, suspended.size, suspended.reference, suspended.mask, &dependency) ==
	           GpuSubmissionResult::Success &&
	       !OwnsSubmissionQueue(dependency.producer) && ConsolidateWaitProducer(dependency);
}

bool CommandProcessor::AwaitOnDevice(SubmissionId submission)
{
	if (OwnsSubmissionQueue(submission))
	{
		return false;
	}
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		if (m_buffer[m_current_buffer]->AwaitsSubmissionOnDevice(submission))
		{
			return false;
		}
	}
	// The owner's lock is taken without this processor's, as for a host wait.
	VkSemaphore timeline = nullptr;
	uint64_t    value    = 0;
	if (!g_gpu->SubmitForDeviceWait(submission, &timeline, &value))
	{
		return false;
	}
	Core::LockGuard lock(m_mutex);
	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
	m_buffer[m_current_buffer]->AwaitSubmissionOnDevice(submission, timeline, value);
	return true;
}

void CommandProcessor::BufferWait()
{
	BufferInit();

	SubmissionId latest_completed;

	{
		Core::LockGuard lock(m_mutex);

		for (;;)
		{
			uint32_t     slot = 0;
			SubmissionId oldest;
			const auto   result = m_submission_slots.GetOldestSubmitted(&slot, &oldest);
			if (result == GpuSubmissionResult::UnknownSubmission)
			{
				break;
			}
			require_submission_success(result, "GetOldestSubmitted", m_queue, slot);
			CompleteSubmittedThroughLocked(oldest, &latest_completed);
		}

		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		EXIT_IF(m_buffer[m_current_buffer]->IsExecute());
		SubmissionId recording;
		uint32_t     recording_slot = 0;
		if (!m_buffer[m_current_buffer]->GetSubmissionId(&recording)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !m_buffer[m_current_buffer]->GetSubmissionId(&recording) condition ignored (continuing)\n"); }
		require_submission_success(m_submission_slots.FindSlot(recording, &recording_slot), "FindSlot", m_queue,
		                           static_cast<uint32_t>(m_current_buffer));
		EXIT_IF(recording_slot != static_cast<uint32_t>(m_current_buffer));
	}

	PublishCompletedSubmissions();
	WaitUntilPublishedUnlessReentrant(latest_completed);
}

GpuSubmissionResult CommandProcessor::FindSuspendedWaitProducer(const void* address, uint32_t size_bytes, uint64_t reference,
                                                                uint64_t mask, SubmissionDependency* dependency)
{
	Core::LockGuard lock(m_mutex);
	return m_submission_slots.FindPendingProducer(reinterpret_cast<uint64_t>(address), size_bytes, reference, mask, dependency);
}

bool CommandProcessor::PumpCompletedSubmissions()
{
	BufferInit();

	SubmissionId latest_completed;
	bool         pending = false;
	{
		Core::LockGuard lock(m_mutex);
		TryCompleteSubmittedLocked(&latest_completed);
		uint32_t     slot = 0;
		SubmissionId oldest;
		const auto   result = m_submission_slots.GetOldestSubmitted(&slot, &oldest);
		if (result != GpuSubmissionResult::UnknownSubmission)
		{
			require_submission_success(result, "GetOldestSubmitted", m_queue, slot);
			pending = true;
		}
	}
	PublishCompletedSubmissions();
	return pending;
}

bool CommandProcessor::OldestSubmittedTimeline(VkDevice* device, VkSemaphore* semaphore, uint64_t* value)
{
	Core::LockGuard lock(m_mutex);
	uint32_t        slot = 0;
	SubmissionId    oldest;
	if (m_submission_slots.GetOldestSubmitted(&slot, &oldest) != GpuSubmissionResult::Success)
	{
		return false;
	}
	EXIT_IF(slot >= static_cast<uint32_t>(VK_BUFFERS_NUM) || m_buffer[slot] == nullptr);
	return m_buffer[slot]->GetTimeline(device, semaphore, value);
}

bool SubmissionTimelineWaiter::Arm(VkDevice device, VkSemaphore semaphore, uint64_t value)
{
	EXIT_IF(device == nullptr || semaphore == nullptr || value == 0);
	Core::LockGuard lock(m_mutex);
	if (value <= m_fired && semaphore == m_semaphore)
	{
		return false;
	}
	if (semaphore != m_semaphore)
	{
		m_fired = 0;
	}
	m_device    = device;
	m_semaphore = semaphore;
	m_target    = value;
	if (!m_started)
	{
		m_started = true;
		Core::Thread t(ThreadRun, this);
		t.Detach();
	}
	m_cond_var.Signal();
	return true;
}

void SubmissionTimelineWaiter::ThreadRun(void* data)
{
	// Bounds one wait so a re-armed target is picked up even if the old one
	// never signals.
	constexpr uint64_t kWaitSliceNs = 100'000'000;

	auto* waiter = static_cast<SubmissionTimelineWaiter*>(data);
	EXIT_IF(waiter == nullptr);

	waiter->m_mutex.Lock();
	for (;;)
	{
		while (waiter->m_target <= waiter->m_fired)
		{
			waiter->m_cond_var.Wait(&waiter->m_mutex);
		}
		VkDevice    device    = waiter->m_device;
		VkSemaphore semaphore = waiter->m_semaphore;
		uint64_t    target    = waiter->m_target;
		waiter->m_mutex.Unlock();

		VkSemaphoreWaitInfo wait_info {};
		wait_info.sType          = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
		wait_info.semaphoreCount = 1;
		wait_info.pSemaphores    = &semaphore;
		wait_info.pValues        = &target;
		const VkResult result    = vkWaitSemaphores(device, &wait_info, kWaitSliceNs);
		if (result != VK_SUCCESS && result != VK_TIMEOUT)
		{
			VulkanReportDeviceFault(result);
			EXIT("vkWaitSemaphores (queue timeline) failed: result=%d\n", static_cast<int>(result));
		}

		waiter->m_mutex.Lock();
		if (result != VK_SUCCESS || semaphore != waiter->m_semaphore)
		{
			continue;
		}
		waiter->m_fired = std::max(waiter->m_fired, target);
		waiter->m_mutex.Unlock();
		waiter->m_ring_mutex->Lock();
		waiter->m_ring_cond_var->Signal();
		waiter->m_ring_mutex->Unlock();
		waiter->m_mutex.Lock();
	}
}

void CommandProcessor::SubmitAndWait()
{
	{
		Core::LockGuard lock(m_mutex);
		// A processor that never recorded has no submission to complete. A
		// quiesce (guest munmap) can precede the render context its buffers need.
		if (m_current_buffer < 0)
		{
			return;
		}
	}
	BufferFlush();
	BufferWait();
}

void CommandProcessor::ResetDeCe()
{
	m_de_counter.mutex.Lock();
	m_de_counter.value = 0;
	m_de_counter.cond_var.Signal();
	m_de_counter.mutex.Unlock();
	m_ce_counter.mutex.Lock();
	m_ce_counter.value = 0;
	m_ce_counter.cond_var.Signal();
	m_ce_counter.mutex.Unlock();
}

void CommandProcessor::WaitCe()
{
	m_de_counter.mutex.Lock();
	auto de_value = m_de_counter.value;
	m_de_counter.mutex.Unlock();

	m_ce_counter.mutex.Lock();
	while (!(m_ce_counter.value > de_value))
	{
		m_ce_counter.cond_var.Wait(&m_ce_counter.mutex);
	}
	m_ce_counter.mutex.Unlock();
}

void CommandProcessor::WaitDeDiff(uint32_t diff)
{
	m_ce_counter.mutex.Lock();
	auto ce_value = m_ce_counter.value;
	m_ce_counter.mutex.Unlock();

	m_de_counter.mutex.Lock();
	while (!(ce_value - m_de_counter.value < diff))
	{
		m_de_counter.cond_var.Wait(&m_de_counter.mutex);
	}
	m_de_counter.mutex.Unlock();
}

void CommandProcessor::IncremenetDe()
{
	BufferFlush();
	BufferWait();

	m_de_counter.mutex.Lock();
	m_de_counter.value++;
	m_de_counter.cond_var.Signal();
	m_de_counter.mutex.Unlock();
}

void CommandProcessor::IncremenetCe()
{
	m_ce_counter.mutex.Lock();
	m_ce_counter.value++;
	m_ce_counter.cond_var.Signal();
	m_ce_counter.mutex.Unlock();
}

void CommandProcessor::WriteConstRam(uint32_t offset, const uint32_t* src, uint32_t dw_num)
{
	Core::LockGuard lock(m_mutex);

	memcpy(m_const_ram + offset / 4, src, static_cast<size_t>(dw_num) * 4);
}

void CommandProcessor::DumpConstRam(uint32_t* dst, uint32_t offset, uint32_t dw_num)
{
	Core::LockGuard lock(m_mutex);

	GpuMemoryNotifyHostWrite(reinterpret_cast<uint64_t>(dst), static_cast<size_t>(dw_num) * 4);

	memcpy(dst, m_const_ram + offset / 4, static_cast<size_t>(dw_num) * 4);

	GraphicsRenderMemoryFlush(reinterpret_cast<uint64_t>(dst), static_cast<size_t>(dw_num) * 4);
	GpuWriteHistoryRecord(GpuWriteHistoryKind::ConstRamDump, reinterpret_cast<uint64_t>(dst),
	                     static_cast<uint64_t>(dw_num) * 4u, m_sumbit_id, 0u, 0u);
}

void CommandProcessor::WaitRegMem32(uint32_t func, const uint32_t* addr, uint32_t ref, uint32_t mask, uint32_t poll)
{
	if (addr == nullptr)
	{
		// Guest WAIT_REG_MEM against memory address 0: nothing in the emulated
		// GPU writes there, so the condition can never change. Titles use it as
		// an unconditional marker; submit the preceding callback-only ReleaseMem
		// before continuing instead of dereferencing address 0/1.
		BufferFlush();
		return;
	}
	(void)poll;

	const ScopedDebugStatsTimer wait_timer(DebugStatsRecordWaitRegMem);
	TraceWait("wait32_begin", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask, m_sumbit_id);
	if (GraphicsWaitRegMemCompare(func, *addr, ref, mask))
	{
		DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass::Satisfied);
		TraceWait("wait32_satisfied", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask, m_sumbit_id);
		return;
	}

	SubmissionDependency dependency;
	const auto           producer = m_submission_slots.FindPendingProducer(reinterpret_cast<uint64_t>(addr), 4, ref, mask, &dependency);
	SubmissionId         current_submission;
	const bool           has_current_submission = m_current_buffer >= 0 && m_current_buffer < VK_BUFFERS_NUM &&
	                                              m_buffer[m_current_buffer] != nullptr &&
	                                              m_buffer[m_current_buffer]->GetSubmissionId(&current_submission);
	const bool           producer_is_current_submission = has_current_submission && dependency.producer == current_submission;
	if (producer == GpuSubmissionResult::Success)
	{
		DebugStatsRecordWaitRegMemClass(producer_is_current_submission ? DebugStatsWaitRegMemClass::CurrentProducer
		                                                                 : DebugStatsWaitRegMemClass::QueuedProducer);
	} else if (producer == GpuSubmissionResult::ProducerValueMismatch)
	{
		DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass::ProducerMismatch);
	} else if (producer == GpuSubmissionResult::ProducerNotFound)
	{
		DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass::ProducerNotFound);
	}
	if (producer != GpuSubmissionResult::Success && producer != GpuSubmissionResult::ProducerValueMismatch &&
	                     producer != GpuSubmissionResult::ProducerNotFound) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: producer != GpuSubmissionResult::Success && producer != GpuSubmissionResult::Pro condition ignored (continuing)\n"); }
	// Submit the command buffer before resolving the dependency so pending EOP
	// labels and completion callbacks become visible. Unknown or mismatched
	// producers use a real DCB suspension instead of a CPU poll.
	// When the awaited producer is already queued, avoid the redundant
	// publication wait for the latest completed submission; the subsequent
	// WaitSubmission for the specific producer covers the needed ordering.
	// A plain label store recorded earlier on this queue, in the current
	// command buffer or in one already submitted, is ordered before everything
	// recorded after it, and it is published when its fence completes either
	// way. A full barrier keeps its memory effects visible without splitting
	// the submission.
	if (producer == GpuSubmissionResult::Success && ConsolidateWaitProducer(dependency))
	{
		return;
	}
	BufferFlushForGpuWait();
	if (producer == GpuSubmissionResult::Success)
	{
		TraceWait("wait32_producer_begin", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask,
		          dependency.producer.sequence);
		g_gpu->WaitSubmission(dependency.producer);
		// A producer recorded in this same command buffer is the exact EOP that
		// follows the preceding clear/write in the guest stream. Once its
		// submission has completed, the command stream may continue even if the
		// guest CPU has already reused the backing word for another value. A
		// host-side re-read in that race would incorrectly suspend and replay the
		// render pass after the producer has already been published.
		if (producer_is_current_submission || GraphicsWaitRegMemCompare(func, *addr, ref, mask))
		{
			return;
		}
	}
	DebugStatsRecordWaitRegMemSuspended();
	TraceWait("wait32_suspended", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask, m_sumbit_id);
	RequestSuspendedWait(addr, sizeof(uint32_t), func, ref, mask);
	return;
}

void CommandProcessor::WaitRegMem64(uint32_t func, const uint64_t* addr, uint64_t ref, uint64_t mask, uint32_t poll)
{
	if (addr == nullptr)
	{
		// A null address is the encoded form of a guest marker when the preceding
		// ReleaseMem has no destination. There is no memory location to poll, so
		// preserve packet ordering by submitting the callback-only packet and
		// continue without dereferencing address 0/1.
		BufferFlush();
		return;
	}
	(void)poll;

	const ScopedDebugStatsTimer wait_timer(DebugStatsRecordWaitRegMem);
	TraceWait("wait64_begin", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask, m_sumbit_id);
	if (GraphicsWaitRegMemCompare(func, *addr, ref, mask))
	{
		DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass::Satisfied);
		TraceWait("wait64_satisfied", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask, m_sumbit_id);
		return;
	}

	SubmissionDependency dependency;
	const auto           producer = m_submission_slots.FindPendingProducer(reinterpret_cast<uint64_t>(addr), 8, ref, mask, &dependency);
	SubmissionId         current_submission;
	const bool           has_current_submission = m_current_buffer >= 0 && m_current_buffer < VK_BUFFERS_NUM &&
	                                              m_buffer[m_current_buffer] != nullptr &&
	                                              m_buffer[m_current_buffer]->GetSubmissionId(&current_submission);
	const bool           producer_is_current_submission = has_current_submission && dependency.producer == current_submission;
	if (producer == GpuSubmissionResult::Success)
	{
		DebugStatsRecordWaitRegMemClass(producer_is_current_submission ? DebugStatsWaitRegMemClass::CurrentProducer
		                                                                 : DebugStatsWaitRegMemClass::QueuedProducer);
	} else if (producer == GpuSubmissionResult::ProducerValueMismatch)
	{
		DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass::ProducerMismatch);
	} else if (producer == GpuSubmissionResult::ProducerNotFound)
	{
		DebugStatsRecordWaitRegMemClass(DebugStatsWaitRegMemClass::ProducerNotFound);
	}
	if (producer != GpuSubmissionResult::Success && producer != GpuSubmissionResult::ProducerValueMismatch &&
	                     producer != GpuSubmissionResult::ProducerNotFound) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: producer != GpuSubmissionResult::Success && producer != GpuSubmissionResult::Pro condition ignored (continuing)\n"); }
	// Submit before resolving the dependency so completion callbacks publish in
	// exact submission order. Suspend only when no matching producer is proven.
	// Avoid the redundant publication wait for the latest completed submission;
	// the subsequent WaitSubmission for the specific producer covers ordering.
	// A plain label store recorded earlier on this queue, in the current
	// command buffer or in one already submitted, is ordered before everything
	// recorded after it, and it is published when its fence completes either
	// way. A full barrier keeps its memory effects visible without splitting
	// the submission.
	if (producer == GpuSubmissionResult::Success && ConsolidateWaitProducer(dependency))
	{
		return;
	}
	BufferFlushForGpuWait();
	if (producer == GpuSubmissionResult::Success)
	{
		TraceWait("wait64_producer_begin", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask,
		          dependency.producer.sequence);
		g_gpu->WaitSubmission(dependency.producer);
		if (producer_is_current_submission || GraphicsWaitRegMemCompare(func, *addr, ref, mask))
		{
			return;
		}
	}
	DebugStatsRecordWaitRegMemSuspended();
	TraceWait("wait64_suspended", m_queue, reinterpret_cast<uint64_t>(addr), *addr, ref, mask, m_sumbit_id);
	RequestSuspendedWait(addr, sizeof(uint64_t), func, ref, mask);
	return;
}

// COND_INDIRECT_BUFFER reads its compare word when the CP reaches the packet.
// A write still pending in a recorded or queued submission precedes the packet
// in stream order, so it is published before the word is read.
bool CommandProcessor::BranchCompare(uint32_t func, const uint64_t* addr, uint64_t ref, uint64_t mask)
{
	if (func == 0u)
	{
		return true;
	}
	SubmissionDependency dependency;
	const auto           producer = m_submission_slots.FindPendingProducer(reinterpret_cast<uint64_t>(addr), 8, ref, mask, &dependency);
	if (producer == GpuSubmissionResult::Success || producer == GpuSubmissionResult::ProducerValueMismatch)
	{
		BufferFlushForGpuWait();
		g_gpu->WaitSubmission(dependency.producer);
	}
	return GraphicsWaitRegMemCompare(func, *addr, ref, mask);
}

bool GraphicsWriteDataPrecedesMatchingWaitMem64(const uint32_t* write_body, uint32_t write_body_dwords, const uint32_t* next_packet,
                                                uint32_t next_packet_dwords)
{
	if (write_body == nullptr || next_packet == nullptr || write_body_dwords != 5u || next_packet_dwords < 9u ||
	    next_packet[0] != 0xc0071058u)
	{
		return false;
	}

	const uint32_t write_confirm = (write_body[0] >> 24u) & 0xffu;
	const uint64_t write_address = write_body[1] | (static_cast<uint64_t>(write_body[2]) << 32u);
	const uint64_t write_value   = write_body[3] | (static_cast<uint64_t>(write_body[4]) << 32u);
	const uint64_t wait_address  = next_packet[1] | (static_cast<uint64_t>(next_packet[2]) << 32u);
	const uint64_t wait_mask     = next_packet[3] | (static_cast<uint64_t>(next_packet[4]) << 32u);
	const uint64_t wait_ref      = next_packet[5] | (static_cast<uint64_t>(next_packet[6]) << 32u);

	return write_confirm == 1u && write_address != 0u && write_address == wait_address &&
	       (write_value & wait_mask) == (wait_ref & wait_mask);
}

GraphicsAgcReleaseMemControl GraphicsDecodeAgcReleaseMemControl(uint32_t control_dw)
{
	GraphicsAgcReleaseMemControl control {};
	control.gcr_cntl  = static_cast<uint16_t>(control_dw & 0xffffu);
	control.data_sel  = static_cast<uint8_t>((control_dw >> 16u) & 0xffu);
	control.interrupt = static_cast<uint8_t>((control_dw >> 24u) & 0x7u);
	return control;
}

uint32_t GraphicsAgcReleaseMemInterruptContextId(uint32_t cmd_id, const uint32_t* body)
{
	constexpr uint32_t ReleaseMemWithContextId = 0xC0061060u;
	constexpr uint32_t ContextIdMask           = 0x07ffffffu;
	return cmd_id == ReleaseMemWithContextId ? (body[6] & ContextIdMask) : 0u;
}

uint32_t GraphicsAgcReleaseMemCacheAction(uint16_t gcr_cntl)
{
	constexpr uint16_t GcrGl2Writeback = 1u << 9u;
	return ((gcr_cntl & GcrGl2Writeback) != 0u) ? 0x38u : 0x00u;
}

bool CommandProcessor::HasPendingDeferredWrite(const uint32_t* dst, uint32_t size_bytes) const
{
	SubmissionDependency dependency {};
	const uint64_t       mask   = size_bytes == 8u ? ~0ull : 0xffffffffull;
	const auto           result = m_submission_slots.FindPendingProducer(reinterpret_cast<uint64_t>(dst), size_bytes, 0, mask, &dependency);
	return result == GpuSubmissionResult::Success || result == GpuSubmissionResult::ProducerValueMismatch;
}

void CommandProcessor::DeferWriteData(uint32_t* dst, const uint32_t* src, uint32_t dw_num)
{
	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
	const uint64_t value = dw_num == 2u ? (src[0] | (static_cast<uint64_t>(src[1]) << 32u)) : src[0];
	if (dw_num == 2u)
	{
		GraphicsRenderWriteAtEndOfPipe64(m_sumbit_id, m_buffer[m_current_buffer], reinterpret_cast<uint64_t*>(dst), value);
	} else
	{
		GraphicsRenderWriteAtEndOfPipe32(m_sumbit_id, m_buffer[m_current_buffer], dst, src[0]);
	}
	const auto register_result =
	    m_submission_slots.RegisterProducer(static_cast<uint32_t>(m_current_buffer), reinterpret_cast<uint64_t>(dst), dw_num * 4u, value);
	require_submission_success(register_result, "RegisterProducer", m_queue, static_cast<uint32_t>(m_current_buffer));
}

void CommandProcessor::WaitProducer(SubmissionId producer)
{
	// Only a producer still in the command buffer being recorded needs a submission; one already
	// submitted is waited for as it is.
	SubmissionId current;
	const bool   recorded = m_current_buffer >= 0 && m_current_buffer < VK_BUFFERS_NUM && m_buffer[m_current_buffer] != nullptr &&
	                      m_buffer[m_current_buffer]->GetSubmissionId(&current) && producer == current;
	if (recorded)
	{
		BufferFlushForGpuWait();
	}
	g_gpu->WaitSubmission(producer);
}

// The CP reaches a DMA_DATA store recorded behind a consolidated wait only after the awaited
// label lands, and after an earlier store to the same bytes deferred to end of pipe. Retiring
// those producers first makes the store visible in that order, and still before any later work
// of this batch reads it.
// A one-dword immediate DMA_DATA store is ordered like a one-dword WRITE_DATA: behind a
// consolidated wait not yet passed on the GPU, or behind an earlier deferred store to the same
// bytes, it is deferred to end of pipe instead of waiting for the GPU. False: store it now.
bool CommandProcessor::DeferImmediateStore(uint64_t dst, uint32_t value)
{
	Core::LockGuard lock(m_mutex);
	auto*           dst_dword = reinterpret_cast<uint32_t*>(dst);
	if ((dst & 3u) != 0u || (!m_consolidated_plain_wait && !HasPendingDeferredWrite(dst_dword, sizeof(value))))
	{
		return false;
	}
	DeferWriteData(dst_dword, &value, 1u);
	return true;
}

void CommandProcessor::RetireBeforeStore(uint64_t dst, uint32_t size_bytes)
{
	if (m_consolidated_plain_wait)
	{
		for (const auto& producer: m_consolidated_producers)
		{
			WaitProducer(producer);
		}
		m_consolidated_producers.clear();
		m_consolidated_plain_wait = false;
	}
	if (size_bytes != 4u && size_bytes != 8u)
	{
		return;
	}
	SubmissionDependency dependency {};
	const uint64_t       mask   = size_bytes == 8u ? ~0ull : 0xffffffffull;
	const auto           result = m_submission_slots.FindPendingProducer(dst, size_bytes, 0, mask, &dependency);
	if (result == GpuSubmissionResult::Success || result == GpuSubmissionResult::ProducerValueMismatch)
	{
		WaitProducer(dependency.producer);
	}
}

void CommandProcessor::WriteData(uint32_t* dst, const uint32_t* src, uint32_t dw_num, uint32_t write_control, bool custom,
                                 bool matching_wait_mem64)
{
	Core::LockGuard lock(m_mutex);

	// Non-custom IT_WRITE_DATA: historical control word.
	if (!custom && write_control != 0x04100500)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: WriteData not supported (continuing)\n");
	}

	// Custom R_WRITE_DATA control = dst | cache_policy<<8 | increment<<16 |
	// write_confirm<<24 (matches GraphicsDcbWriteData). dst bit 0 selects the
	// PM4 engine (micro engine or prefetch parser) and bits 1-4 hold DST_SEL, so
	// 4 and 5 are both DST_SEL 2, a memory write through L2. Software CP always
	// performs an immediate host memcpy, so the engine and the GL2 cache_policy
	// hint have no visible effect.
	//   0x01000004 — dst=4, cache_policy=0, write_confirm=1
	//   0x01000204 — dst=4, cache_policy=2, write_confirm=1 (post-Play load)
	//   0x01000304 — dst=4, cache_policy=3, write_confirm=1
	//   0x01000005 — dst=5, cache_policy=0, write_confirm=1
	if (custom)
	{
		const uint32_t dst_sel       = write_control & 0xffu;
		const uint32_t increment     = (write_control >> 16u) & 0xffu;
		const uint32_t write_confirm = (write_control >> 24u) & 0xffu;
		if ((dst_sel != 4u && dst_sel != 5u) || increment != 0u || write_confirm != 1u)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: WriteData not supported (continuing)\n");
		}
	}

	if (matching_wait_mem64)
	{
		EXIT_IF(!custom || dw_num != 2u);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		const uint64_t value = src[0] | (static_cast<uint64_t>(src[1]) << 32u);
		GraphicsRenderWriteAtEndOfPipe64(m_sumbit_id, m_buffer[m_current_buffer], reinterpret_cast<uint64_t*>(dst), value);
		const auto register_result = m_submission_slots.RegisterProducer(static_cast<uint32_t>(m_current_buffer),
		                                                                 reinterpret_cast<uint64_t>(dst), sizeof(uint64_t), value);
		require_submission_success(register_result, "RegisterProducer", m_queue, static_cast<uint32_t>(m_current_buffer));
		return;
	}

	// The CP performs WRITE_DATA in order. When an earlier write to this address was
	// deferred to end of pipe (a write its WAIT_REG_MEM consumes), an immediate store
	// would land first and then be overwritten; it is deferred behind that one instead.
	if (custom && (dw_num == 1u || dw_num == 2u) && HasPendingDeferredWrite(dst, dw_num * 4u))
	{
		DeferWriteData(dst, src, dw_num);
		return;
	}
	// A consolidated wait was not passed on the GPU yet: the CP reaches a write recorded
	// behind it only after the awaited label lands. Storing it now lets the guest see,
	// for example, its command buffer as consumed and reuse memory that the pending
	// label store still targets.
	if (m_consolidated_plain_wait && (dw_num == 1u || dw_num == 2u))
	{
		DeferWriteData(dst, src, dw_num);
		return;
	}

	GpuMemoryNotifyHostWrite(reinterpret_cast<uint64_t>(dst), static_cast<size_t>(dw_num) * 4);

	memcpy(dst, src, static_cast<size_t>(dw_num) * 4);

	GraphicsRenderMemoryFlush(reinterpret_cast<uint64_t>(dst), static_cast<size_t>(dw_num) * 4);
	GpuWriteHistoryRecord(GpuWriteHistoryKind::WriteData, reinterpret_cast<uint64_t>(dst),
	                     static_cast<uint64_t>(dw_num) * 4u, m_sumbit_id, 0u, 0u);
}

std::shared_ptr<GraphicsRing::DecodeCompletion> GraphicsRing::Submit(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer,
                                                                     uint32_t num_const_dw, int handle, int index, int flip_mode, int64_t flip_arg,
                                                                     bool with_api_flip, GraphicsSubmissionCompletion completion)
{
	EXIT_IF(m_cp == nullptr);

	// Window init is awaited outside the ring lock: a guest thread stopped in
	// that declared wait must not keep other submitters blocked on the lock.
	WindowWaitForGraphicInitialized();

	// A Gen5 DCB submit returns once the batch is decoded: titles rewrite memory
	// the commands point to (embedded descriptor tables) as soon as the submit
	// returns, and the snapshot below covers only the command words.
	const auto decode_completion = completion == GraphicsSubmissionCompletion::QueuedGraphicsInterrupt
	                                   ? std::make_shared<DecodeCompletion>()
	                                   : nullptr;
	std::shared_ptr<DecodeCompletion>           previous_follow_completion;
	bool                                        returns_before_own_decode = false;
	{
		Core::LockGuard lock(m_mutex);

		GraphicsRenderCreateContext();

		if (m_done)
		{
			while (!m_idle)
			{
				Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
			}
			m_done = false;

			m_cp->Reset();
		}

		// Submission transfers ownership to the ring but does not execute PM4.
		// Capture guest-owned command and indirect-register storage before the
		// producer can recycle its recording arena while this batch is queued.
		CmdBatch buf {};
		buf.draw_buffer         = SnapshotCommandBuffer(cmd_draw_buffer, num_draw_dw);
		buf.const_buffer        = SnapshotCommandBuffer(cmd_const_buffer, num_const_dw);
		buf.flip.handle         = handle;
		buf.flip.index          = index;
		buf.flip.flip_mode      = flip_mode;
		buf.flip.flip_arg       = flip_arg;
		buf.with_api_flip       = with_api_flip;
		buf.completion          = completion;
		buf.decode_completion   = decode_completion;
		if (m_decode_released && decode_completion != nullptr)
		{
			decode_completion->Signal();
		}
		if (decode_completion != nullptr)
		{
			buf.follow_completion = std::make_shared<DecodeCompletion>();
			if (m_decode_released)
			{
				buf.follow_completion->Signal();
			}
			previous_follow_completion   = m_decode_released ? nullptr : m_previous_follow_completion;
			m_previous_follow_completion = buf.follow_completion;
			// Only a batch whose memory waits are all produced inside itself can leave its decode running: any
			// other wait may depend on a CPU store the guest makes after this call returns.
			const auto draw_scan      = ScanBatchMemoryWaits(buf.draw_buffer.data, buf.draw_buffer.num_dw);
			returns_before_own_decode = BatchProducesItsOwnWaits(draw_scan, ScanBatchMemoryWaits(buf.const_buffer.data, buf.const_buffer.num_dw));
			buf.returns_before_decode = returns_before_own_decode;
			if (returns_before_own_decode)
			{
				// The guest may poll IsFlipPending as soon as this submit returns, before the batch decodes, and
				// unregister the buffers a flip still in it shows: its flips are pending from the submit.
				for (const uint32_t handle: draw_scan.flip_handles)
				{
					VideoOut::VideoOutQueueGpuFlip(static_cast<int>(handle));
				}
				buf.flips_queued_at_submit = static_cast<uint32_t>(draw_scan.flip_handles.size());
			}
		}

		m_cmd_batches.Add(buf);
		m_enqueued_batches++;
		// A drain must see queued work before the worker wakes to dequeue it.
		m_idle = false;

		m_cond_var.Signal();
	}

	if (decode_completion == nullptr)
	{
		return nullptr;
	}
	// Depth 1: the submitter proceeds once the previous batch has decoded, so one batch stays in flight.
	return returns_before_own_decode ? previous_follow_completion : decode_completion;
}

// The command processor reads through the GPU's contiguous virtual space, so the range may cross from one
// mapping into an adjacent one.
static bool GpuRangeMapped(uint64_t address, uint64_t size)
{
	if (address == 0u || size == 0u || size > std::numeric_limits<uint64_t>::max() - address)
	{
		return false;
	}

	while (size != 0u)
	{
		const uint64_t prefix = GpuMemoryGetAllocatedRangePrefix(address, size);
		if (prefix == 0u || prefix > size)
		{
			return false;
		}
		address += prefix;
		size -= prefix;
	}
	return true;
}

GraphicsRing::CmdBuffer GraphicsRing::SnapshotCommandBuffer(uint32_t* data, uint32_t num_dw)
{
	CmdBuffer result {};
	result.source_data = data;
	result.num_dw      = num_dw;
	if (num_dw == 0)
	{
		EXIT_IF(data != nullptr);
		return result;
	}
	EXIT_IF(data == nullptr);

	auto snapshot = std::make_shared<CmdBuffer::Snapshot>();
	snapshot->words.assign(data, data + num_dw);

	constexpr uint32_t kMaxIndirectRegisters = 4096u;
	uint32_t           offset                = 0;
	while (offset < num_dw)
	{
		const uint32_t header    = snapshot->words[offset];
		const uint32_t remaining = num_dw - offset;
		const uint32_t type      = header >> 30u;
		uint32_t       packet_dw = 1u;

		if (type == 0u || type == 1u)
		{
			packet_dw = header != 0u && remaining >= 2u ? 2u : 1u;
		} else if (type == 3u)
		{
			packet_dw = Pm4::Pm4SpecialType3PacketDwords(header);
			if (packet_dw == 0u)
			{
				packet_dw = KYTY_PM4_LEN(header);
			}
			if (packet_dw > remaining)
			{
				packet_dw = remaining >= 2u ? 2u : 1u;
			}

			const uint32_t custom = KYTY_PM4_R(header);
			const bool indirect_register_packet =
			    header == KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_CX_REGS_INDIRECT) ||
			    header == KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_SH_REGS_INDIRECT) ||
			    header == KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_UC_REGS_INDIRECT);
			if (indirect_register_packet)
			{
				EXIT_IF(packet_dw != 4u || remaining < 4u);
				const uint32_t count = snapshot->words[offset + 1u];
				if (count > kMaxIndirectRegisters)
				{
					EXIT("indirect register packet exceeds the supported bound: class=0x%02" PRIx32 " count=%" PRIu32 "\n",
					     custom, count);
				}
				if (count != 0u)
				{
					const uint64_t address = snapshot->words[offset + 2u] |
					                         (static_cast<uint64_t>(snapshot->words[offset + 3u]) << 32u);
					const uint64_t byte_count = static_cast<uint64_t>(count) * 2u * sizeof(uint32_t);
					if (address == 0u || !GpuRangeMapped(address, byte_count))
					{
						EXIT("indirect register packet references invalid guest storage: class=0x%02" PRIx32
						     " address=0x%016" PRIx64 " count=%" PRIu32 "\n",
						     custom, address, count);
					}

					auto block = std::make_shared<std::vector<uint32_t>>(static_cast<size_t>(count) * 2u);
					std::memcpy(block->data(), reinterpret_cast<const void*>(address), static_cast<size_t>(byte_count));
					const uint64_t captured_address = reinterpret_cast<uint64_t>(block->data());
					snapshot->words[offset + 2u]    = static_cast<uint32_t>(captured_address);
					snapshot->words[offset + 3u]    = static_cast<uint32_t>(captured_address >> 32u);
					snapshot->indirect_register_blocks.push_back(std::move(block));
				}
			}

			if (((header >> 8u) & 0xffu) == Pm4::IT_INDIRECT_BUFFER_END)
			{
				break;
			}
		}

		offset += packet_dw;
	}

	result.snapshot = std::move(snapshot);
	result.data     = result.snapshot->words.data();
	return result;
}

void GraphicsRing::Done()
{
	Core::LockGuard lock(m_mutex);
	if (!m_done)
	{
		while (!m_idle)
		{
			Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
		}
	}
	m_done = true;
}

void GraphicsRing::WaitForIdle()
{
	Core::LockGuard lock(m_mutex);
	while (!m_idle && !(m_parked_decode_hold && m_decode_released))
	{
		Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
	}
}

bool GraphicsRing::IsRetired(uint64_t count) const
{
	SubmissionId submission;
	return m_finished_batches.load() >= count && (!m_batch_ends.Find(count, &submission) || !m_cp->OwnsSubmissionQueue(submission) ||
	                                              m_cp->IsSubmissionComplete(submission));
}

// Waits like WaitForIdle does for the same batches: interruptible at safe points, and for as long as a batch
// suspended on a guest store keeps running. Nothing here releases such a batch early.
void GraphicsRing::WaitRetired(uint64_t count)
{
	{
		Core::LockGuard lock(m_mutex);
		while (m_finished_batches.load() < count)
		{
			Kernel::PthreadInterruptibleWait(&m_finished_cond_var, &m_mutex);
		}
	}
	SubmissionId submission;
	if (m_batch_ends.Find(count, &submission) && m_cp->OwnsSubmissionQueue(submission))
	{
		m_cp->WaitSubmission(submission);
	}
}

void GraphicsRing::HoldParkedDecode(bool hold)
{
	Core::LockGuard lock(m_mutex);
	m_parked_decode_hold = hold;
	m_idle_cond_var.SignalAll();
}

bool GraphicsRing::IsIdle()
{
	Core::LockGuard lock(m_mutex);
	return m_idle;
}

static uint64_t ReadSuspendedRunValue(const CommandProcessor::SuspendedRun& suspended)
{
	EXIT_IF(suspended.address == nullptr || suspended.size == 0);
	const auto address = reinterpret_cast<const volatile uint8_t*>(suspended.address);
	if (suspended.size == sizeof(uint32_t))
	{
		return *reinterpret_cast<const volatile uint32_t*>(address);
	}
	EXIT_IF(suspended.size != sizeof(uint64_t));
	return *reinterpret_cast<const volatile uint64_t*>(address);
}


// A guest store has no host signal, so a suspended wait polls. Waits sit on the frame's critical path a few times a frame,
// and half a poll is lost on each.
static constexpr int SUSPENDED_WAIT_POLL_MICROS = 100;

static bool SuspendedRunReady(const CommandProcessor::SuspendedRun& suspended)
{
	const auto value = ReadSuspendedRunValue(suspended);
	return GraphicsWaitRegMemCompare(suspended.function, value, suspended.reference, suspended.mask);
}

static void WaitForSuspendedRuns(CommandProcessor* cp, CommandProcessor::SuspendedRun* first,
	                             CommandProcessor::SuspendedRun* second = nullptr)
{
	EXIT_IF(cp == nullptr);
	EXIT_IF(first == nullptr && second == nullptr);

	const ::Kyty::Emulator::Ports::ScopedCommandPhase wait(::Kyty::Emulator::Ports::CommandPhase::RegisterWait);
	for (;;)
	{
		if ((first != nullptr && SuspendedRunReady(*first)) || (second != nullptr && SuspendedRunReady(*second)))
		{
			return;
		}

		const auto now_ns = SuspendedWaitNowNs();
		const auto timeout_ns = SuspendedWaitTimeoutMs() * 1'000'000ull;
		for (auto* suspended: {first, second})
		{
			if (suspended == nullptr ||
			    !SuspendedWaitDiagnosticDeadlineReached(now_ns, suspended->blocked_since_ns, timeout_ns) ||
			    SuspendedRunReady(*suspended))
			{
				continue;
			}

			// A host diagnostic deadline can stop and report an unsatisfied guest
			// wait. It cannot complete that wait or execute downstream packets.
			TraceWait("wait_timeout", 0, reinterpret_cast<uint64_t>(suspended->address), ReadSuspendedRunValue(*suspended),
			          suspended->reference, suspended->mask, 0,
			          now_ns - suspended->blocked_since_ns);
			SubmissionDependency dependency;
			const auto producer = cp->FindSuspendedWaitProducer(suspended->address, suspended->size, suspended->reference,
			                                                    suspended->mask, &dependency);
			EXIT("WAIT_REG_MEM diagnostic deadline expired: addr=0x%016" PRIx64 " value=0x%016" PRIx64
			     " ref=0x%016" PRIx64 " mask=0x%016" PRIx64 " func=%" PRIu32 " size=%" PRIu32 " queue=%d producer_now=%d"
			     " producer_queue=%u producer_sequence=%" PRIu64 "\n",
			     reinterpret_cast<uint64_t>(suspended->address), ReadSuspendedRunValue(*suspended), suspended->reference,
			     suspended->mask, suspended->function, suspended->size, cp->QueueIndex(), static_cast<int>(producer),
			     dependency.producer.queue.Value(), dependency.producer.sequence);
		}
		if (static const char* env = std::getenv("KYTY_WAIT_TRACE"); env != nullptr)
		{
			const auto& suspended = first != nullptr ? *first : *second;
			KYTY_LOG_LIMIT(Log::Level::Warn, 8,
			               "KYTY_PENDING_WAIT addr=0x%016" PRIx64 " value=0x%016" PRIx64
			               " ref=0x%016" PRIx64 " mask=0x%016" PRIx64 " func=%" PRIu32 " size=%" PRIu32 "\n",
			               reinterpret_cast<uint64_t>(suspended.address), ReadSuspendedRunValue(suspended), suspended.reference,
			               suspended.mask, suspended.function, suspended.size);
		}

		// Completion callbacks for an already submitted command buffer are
		// published by its owning command processor. Briefly reacquire the run
		// lock to drain those callbacks, then yield so another compute queue can
		// produce the watched label.
		cp->RunLock();
		(void)cp->PumpCompletedSubmissions();
		for (auto* suspended: {first, second})
		{
			if (suspended != nullptr && cp->PassSuspendedWaitOnDevice(*suspended))
			{
				suspended->passed_on_device = true;
				cp->RunUnlock();
				return;
			}
		}
		cp->RunUnlock();
		Core::Thread::SleepMicro(SUSPENDED_WAIT_POLL_MICROS);
	}
}

static void WaitForSuspendedRun(CommandProcessor* cp, CommandProcessor::SuspendedRun* suspended)
{
	WaitForSuspendedRuns(cp, suspended);
}

static bool SuspendedRunsHaveGpuProducer(CommandProcessor* cp, const CommandProcessor::SuspendedRun* first,
                                         const CommandProcessor::SuspendedRun* second)
{
	for (const auto* suspended: {first, second})
	{
		if (suspended == nullptr)
		{
			continue;
		}
		SubmissionDependency dependency;
		if (cp->FindSuspendedWaitProducer(suspended->address, suspended->size, suspended->reference, suspended->mask,
		                                  &dependency) == GpuSubmissionResult::Success)
		{
			return true;
		}
	}
	return false;
}

void GraphicsRing::SetDecodeReleased(const CmdBatch* current, bool released)
{
	EXIT_IF(current == nullptr);

	Core::LockGuard lock(m_mutex);
	if (!released)
	{
		// Decode resumes only after a quiesce that counted it as drained completes its action.
		while (m_parked_decode_hold)
		{
			Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
		}
		m_decode_released = false;
		return;
	}
	m_decode_released = true;
	m_idle_cond_var.SignalAll();
	// The suspended batch's follower is released too, or the next early-returning submitter would wait on it.
	if (current->follow_completion != nullptr)
	{
		current->follow_completion->Signal();
	}
	// The suspended batch keeps waiting: its completion interrupt follows the
	// packets after the wait, so the CP can only consume them once the value
	// lands. Its submitter must not observe completion first, or the title can
	// take a lock ahead of the thread that stores the awaited value. Queued
	// submitters return instead, because the ring cannot decode them until the
	// wait resolves and one of them may carry the CPU store.
	FOR_LIST (index, m_cmd_batches)
	{
		const auto& queued = m_cmd_batches.At(index);
		if (queued.decode_completion != nullptr)
		{
			queued.follow_completion->Signal();
			queued.decode_completion->Signal();
		}
	}
}

GraphicsRing::CmdBatch GraphicsRing::GetCmdBatch()
{
	Core::LockGuard lock(m_mutex);

	while (m_cmd_batches.Size() == 0)
	{
		if (m_async_completion_pending)
		{
			// Publish deferred completions while no batch is queued; the ring is
			// not idle until its last submission retired.
			m_mutex.Unlock();
			m_cp->RunLock();
			const bool  pending  = m_cp->PumpCompletedSubmissions();
			VkDevice    device   = nullptr;
			VkSemaphore timeline = nullptr;
			uint64_t    value    = 0;
			const bool  armable  = pending && m_cp->OldestSubmittedTimeline(&device, &timeline, &value);
			m_cp->RunUnlock();
			m_mutex.Lock();
			m_async_completion_pending = pending;
			if (m_cmd_batches.Size() == 0 && pending)
			{
				if (armable)
				{
					(void)m_timeline_waiter.Arm(device, timeline, value);
				}
				(void)m_cond_var.WaitFor(&m_mutex, 1000u);
			}
			continue;
		}
		m_idle = true;
		m_idle_cond_var.Signal();

		// Do not dump guest slot table from ring-idle: GetCmdBatch idles before
		// guest BSS is mapped, and mincore is not a reliable guard on macOS /
		// Rosetta (SLOT_IDLE_DUMP segfaulted during init).

		m_cond_var.Wait(&m_mutex);
	}

	m_idle = false;

	auto first = m_cmd_batches.First();

	CmdBatch buf = m_cmd_batches.At(first);

	m_cmd_batches.Remove(first);

	return buf;
}

void GraphicsRing::ThreadBatchRun(void* data)
{
	EXIT_IF(data == nullptr);

	static std::atomic_uint64_t seq = 0;

	auto* ring = static_cast<GraphicsRing*>(data);
	auto* cp   = ring->m_cp;

	EXIT_IF(ring == nullptr);
	EXIT_IF(cp == nullptr);

	for (;;)
	{
		CmdBatch buf = ring->GetCmdBatch();
		SubmissionId batch_submission;

		const ::Kyty::Emulator::Ports::ScopedProgress progress(::Kyty::Emulator::Ports::ProgressLane::GraphicsCommands);
		cp->RunLock();
		{
			cp->BufferInit();
			cp->ResetDeCe();
			// The previous batch retired its consolidated wait before it ended.
			EXIT_IF(cp->TakeConsolidatedPlainWait());
			cp->SetFlip(buf.flip);
			cp->SetFlipsQueuedAtSubmit(buf.flips_queued_at_submit);
			cp->SetSumbitId(++seq);

			struct ScheduledStream
			{
				CmdBuffer                      command;
				CommandProcessor::SuspendedRun suspended;
				bool                           blocked   = false;
				bool                           completed = false;
			};

			ScheduledStream constant {buf.const_buffer};
			ScheduledStream draw {buf.draw_buffer};

			auto run_ready_stream = [&](ScheduledStream* stream)
			{
				EXIT_IF(stream == nullptr);
				if (stream->completed)
				{
					return false;
				}
				// The words are a snapshot of the submitted buffer.
				const uint32_t* guest = stream->command.source_data;
				if (stream->blocked)
				{
					if (!stream->suspended.passed_on_device && !SuspendedRunReady(stream->suspended))
					{
						return false;
					}
					stream->command.data   = stream->suspended.data;
					stream->command.num_dw = stream->suspended.num_dw;
					guest                  = stream->suspended.guest_data;
					stream->suspended      = {};
					stream->blocked        = false;
				}

				cp->Run(stream->command.data, stream->command.num_dw, stream->command.source_data, guest);
				stream->command.source_data = nullptr;

				if (cp->TakeSuspendedRun(&stream->suspended))
				{
					stream->blocked = true;
				} else
				{
					stream->completed = true;
				}
				return true;
			};

			while (!constant.completed || !draw.completed)
			{
				bool progressed = run_ready_stream(&constant);
				progressed      = run_ready_stream(&draw) || progressed;
				if (progressed)
				{
					continue;
				}

				auto* constant_wait = constant.blocked ? &constant.suspended : nullptr;
				auto* draw_wait     = draw.blocked ? &draw.suspended : nullptr;
				EXIT_IF(constant_wait == nullptr && draw_wait == nullptr);
				cp->RunUnlock();
				// Decode cannot pass a wait that no submitted GPU work satisfies.
				// Queued submitters return because their next store or submission
				// may be the awaited value; the suspended batch keeps waiting for
				// the command processor to consume its stream.
				const bool host_producer = !SuspendedRunsHaveGpuProducer(cp, constant_wait, draw_wait);
				// The guest releases a REWIND only after its submit returns; the
				// packets after it are read from guest memory once released.
				const bool rewind = (constant_wait != nullptr && constant_wait->rewind) || (draw_wait != nullptr && draw_wait->rewind);
				if (host_producer)
				{
					const auto* wait = constant_wait != nullptr ? constant_wait : draw_wait;
					if (buf.returns_before_decode && !rewind)
					{
						EXIT("Batch that returned before its decode suspended on a wait no submitted work produces: address=0x%016" PRIx64
						     " size=%" PRIu32 "\n",
						     reinterpret_cast<uint64_t>(wait->address), static_cast<uint32_t>(wait->size));
					}
					ring->SetDecodeReleased(&buf, true);
					if (rewind && buf.decode_completion != nullptr)
					{
						buf.decode_completion->Signal();
					}
				}
				WaitForSuspendedRuns(cp, constant_wait, draw_wait);
				if (host_producer)
				{
					ring->SetDecodeReleased(&buf, false);
				}
				cp->RunLock();
			}
			if (buf.completion == GraphicsSubmissionCompletion::QueuedGraphicsInterrupt)
			{
				cp->QueueQueuedGraphicsInterrupt();
			}

			SubmissionId flip_submission = cp->BufferFlush();

			// SubmitAndFlip carries flip args on the batch. DCBs often embed
			// R_FLIP / marker 0x777 (which sets m_flip_issued); when they do not,
			// the API flip must still run or VideoOutSubmitFlip never happens
			// (empty Flip queue → guest ThreadFlag bit 0x1 soft-lock).
			if (GraphicsBatchNeedsApiFlip(buf.with_api_flip, cp->FlipIssued()))
			{
				cp->Flip(false);
				flip_submission = cp->BufferFlush();
			}
			batch_submission = flip_submission;
			// A consolidated wait's label is published with the submission, like
			// any other completion payload of this batch.
			const bool consolidated_wait = cp->TakeConsolidatedPlainWait();
			if (buf.decode_completion != nullptr)
			{
				buf.decode_completion->Signal();
				buf.follow_completion->Signal();
			}
			if (!consolidated_wait && !GraphicsBatchCanDeferSubmissionCompletion(cp->CompletionCallbackSources()) &&
			    GraphicsBatchNeedsSubmissionCompletion(cp->CompletionCallbackIssued()))
			{
				cp->WaitSubmission(flip_submission);
			}
			// Plain end-of-pipe label stores carry no callback source, yet a guest
			// may spin on one after its last submission: the idle pump publishes
			// every completion of this queue once its fence signals.
			ring->m_async_completion_pending = true;
		}
		cp->RunUnlock();

		{
			Core::LockGuard lock(ring->m_mutex);
			ring->m_batch_ends.Note(ring->m_finished_batches.load() + 1u, batch_submission);
			ring->m_finished_batches++;
			ring->m_finished_cond_var.SignalAll();
		}
	}
}

void ComputeRing::ThreadRun(void* data)
{
	EXIT_IF(data == nullptr);

	auto* ring = static_cast<ComputeRing*>(data);
	auto* cp   = ring->m_cp;

	EXIT_IF(ring == nullptr);
	EXIT_IF(cp == nullptr);

	uint32_t* buffer = nullptr;

	KYTY_PROFILER_THREAD("Thread_Compute");

	ring->m_mutex.Lock();

	for (;;)
	{
		while (!(ring->m_active && ring->m_run_offset_dw > 0))
		{
			if (ring->m_completion_pending)
			{
				// A guest may spin on an end-of-pipe label of its last
				// submission; publish it once the fence signals. The ring is not
				// idle until its last submission retired.
				ring->m_mutex.Unlock();
				cp->RunLock();
				const bool  pending  = cp->PumpCompletedSubmissions();
				VkDevice    device   = nullptr;
				VkSemaphore timeline = nullptr;
				uint64_t    value    = 0;
				const bool  armable  = pending && cp->OldestSubmittedTimeline(&device, &timeline, &value);
				cp->RunUnlock();
				ring->m_mutex.Lock();
				ring->m_completion_pending = pending;
				if (pending && !(ring->m_active && ring->m_run_offset_dw > 0))
				{
					if (armable)
					{
						(void)ring->m_timeline_waiter.Arm(device, timeline, value);
					}
					(void)ring->m_cond_var.WaitFor(&ring->m_mutex, 1000u);
				}
				continue;
			}
			ring->m_idle = true;
			// An idle ring has consumed every doorbell, or dropped them because it was deactivated.
			ring->m_finished_doorbells.store(ring->m_enqueued_doorbells.load());
			ring->m_finished_cond_var.SignalAll();
			ring->m_idle_cond_var.Signal();
			ring->m_cond_var.Wait(&ring->m_mutex);
		}

		ring->m_idle = false;

		const uint64_t consumed_doorbells = ring->m_enqueued_doorbells.load();
		auto  pos       = *ring->m_read_ptr_addr;
		auto  num_dw    = ring->m_run_offset_dw;
		auto  next_pos  = pos + num_dw;
		auto  ring_size = ring->m_ring_size_dw;
		auto* ring_addr = ring->m_ring_addr;

		if (next_pos <= ring_size)
		{
			buffer = ring_addr + pos;
		} else
		{
			auto d1 = next_pos - ring_size;
			auto d2 = num_dw - d1;
			buffer  = ring->m_internal_buffer;
			memcpy(buffer, ring_addr + pos, d2 * sizeof(uint32_t));
			memcpy(buffer + d2, ring_addr, d1 * sizeof(uint32_t));
		}

		ring->m_mutex.Unlock();
		SubmissionId run_submission;

		const ::Kyty::Emulator::Ports::ScopedProgress progress(::Kyty::Emulator::Ports::ProgressLane::ComputeCommands);
		cp->RunLock();
		{
			cp->BufferInit();
			cp->ResetDeCe();

			GraphicsDbgDumpDcb("cc", num_dw, buffer);

			uint32_t*       run_data        = buffer;
			const uint32_t* run_source_data = buffer;
			// A wrapped run is assembled from two parts of the ring.
			const uint32_t* run_guest_data  = buffer == ring->m_internal_buffer ? nullptr : buffer;
			uint32_t        run_num_dw      = num_dw;
			for (;;)
			{
				cp->Run(run_data, run_num_dw, run_source_data, run_guest_data);

				CommandProcessor::SuspendedRun suspended;
				if (!cp->TakeSuspendedRun(&suspended))
				{
					break;
				}

				cp->RunUnlock();
				WaitForSuspendedRun(cp, &suspended);
				cp->RunLock();
				run_data   = suspended.data;
				run_num_dw = suspended.num_dw;
				run_source_data = nullptr;
				run_guest_data  = suspended.guest_data;
			}

			run_submission = cp->BufferFlush();
		}
		cp->RunUnlock();

		ring->m_batch_ends.Note(consumed_doorbells, run_submission);
		ring->m_mutex.Lock();

		ring->m_completion_pending = true;
		ring->m_run_offset_dw -= num_dw;
		*ring->m_read_ptr_addr = next_pos % ring_size;
		ring->m_finished_doorbells.store(consumed_doorbells);
		ring->m_finished_cond_var.SignalAll();
	}
}

void ComputeRing::MapComputeQueue(uint32_t* ring_addr, uint32_t ring_size_dw, uint32_t* read_ptr_addr)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_active);

	if (m_ring_size_dw != ring_size_dw)
	{
		delete[] m_internal_buffer;
		m_internal_buffer = new uint32_t[ring_size_dw];
	}

	m_ring_addr               = ring_addr;
	m_ring_size_dw            = ring_size_dw;
	m_read_ptr_addr           = read_ptr_addr;
	m_run_offset_dw           = 0;
	m_last_dingdong_offset_dw = 0;

	*m_read_ptr_addr = 0;
	m_active         = true;

	m_cond_var.Signal();
}

void ComputeRing::DingDong(uint32_t offset_dw)
{
	// Window init is awaited outside the ring lock: a guest thread stopped in
	// that declared wait must not keep other submitters blocked on the lock.
	WindowWaitForGraphicInitialized();

	Core::LockGuard lock(m_mutex);

	EXIT_IF(!m_active);

	GraphicsRenderCreateContext();

	if (m_done)
	{
		while (!m_idle)
		{
			Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
		}
		m_done = false;
		/*m_cp->Reset();*/
	}

	uint32_t advance = (offset_dw + (offset_dw < m_last_dingdong_offset_dw ? m_ring_size_dw : 0)) - m_last_dingdong_offset_dw;

	m_run_offset_dw += advance;
	m_enqueued_doorbells++;

	m_last_dingdong_offset_dw = offset_dw;

	m_cond_var.Signal();
}

void ComputeRing::Done()
{
	Core::LockGuard lock(m_mutex);
	if (!m_done)
	{
		while (!m_idle)
		{
			Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
		}
	}
	m_done = true;
}

bool ComputeRing::IsRetired(uint64_t count) const
{
	SubmissionId submission;
	return m_finished_doorbells.load() >= count && (!m_batch_ends.Find(count, &submission) || !m_cp->OwnsSubmissionQueue(submission) ||
	                                                m_cp->IsSubmissionComplete(submission));
}

void ComputeRing::WaitRetired(uint64_t count)
{
	{
		Core::LockGuard lock(m_mutex);
		while (m_finished_doorbells.load() < count)
		{
			Kernel::PthreadInterruptibleWait(&m_finished_cond_var, &m_mutex);
		}
	}
	SubmissionId submission;
	if (m_batch_ends.Find(count, &submission) && m_cp->OwnsSubmissionQueue(submission))
	{
		m_cp->WaitSubmission(submission);
	}
}

void ComputeRing::WaitForIdle()
{
	Core::LockGuard lock(m_mutex);
	while (!m_idle)
	{
		Kernel::PthreadInterruptibleWait(&m_idle_cond_var, &m_mutex);
	}
}

bool ComputeRing::IsIdle()
{
	Core::LockGuard lock(m_mutex);
	return m_idle;
}

void ComputeRing::SetActive(bool flag)
{
	Core::LockGuard lock(m_mutex);

	m_active = flag;

	m_cond_var.Signal();
}

bool ComputeRing::IsActive()
{
	Core::LockGuard lock(m_mutex);

	return m_active;
}

// Register state, draws and buffer chaining; any other packet may order guest
// memory between the commands before it and the geometry passes after it.
static bool Pm4KeepsGeometrySegment(uint32_t op)
{
	switch (op)
	{
		case Pm4::IT_DRAW_INDEX_2:
		case Pm4::IT_DRAW_INDEX_AUTO:
		case Pm4::IT_DRAW_INDEX_INDIRECT:
		case Pm4::IT_DRAW_INDEX_OFFSET_2:
		case Pm4::IT_DRAW_INDIRECT:
		case Pm4::IT_SET_CONTEXT_REG:
		case Pm4::IT_SET_SH_REG:
		case Pm4::IT_SET_UCONFIG_REG:
		case Pm4::IT_SET_UCONFIG_REG_INDEX:
		case Pm4::IT_NOP:
		case Pm4::IT_INDEX_BASE:
		case Pm4::IT_INDEX_BUFFER_SIZE:
		case Pm4::IT_INDEX_TYPE:
		case Pm4::IT_NUM_INSTANCES:
		case Pm4::IT_SET_BASE:
		case Pm4::IT_INDIRECT_BUFFER:
		case Pm4::IT_INDIRECT_BUFFER_END:
		case Pm4::IT_CLEAR_STATE:
		case Pm4::IT_ONE_REG_WRITE: return true;
		default: return false;
	}
}

void CommandProcessor::Run(uint32_t* data, uint32_t num_dw, const uint32_t* source_data, const uint32_t* guest_data)
{
	KYTY_PROFILER_BLOCK("CommandProcessor::Run");
	const uint32_t* const previous_run_begin = m_active_run_begin;
	const uint32_t* const previous_run_end   = m_active_run_end;
	const uint32_t* const previous_run_guest = m_active_run_guest;
	// Indirect buffers run nested inside the enclosing run, which already counts their time.
	std::optional<ScopedDebugStatsTimer> run_timer;
	if (previous_run_begin == nullptr)
	{
		run_timer.emplace(DebugStatsRecordCommandProcessorRun);
	}
	m_active_run_begin                       = data;
	m_active_run_end                         = data != nullptr ? data + num_dw : nullptr;
	m_active_run_guest                       = guest_data;
	// Work submitted or resumed may read guest writes ordered before it; every exit
	// ends the stretch of packets that change no guest memory.
	struct OrderingPointScope
	{
		OrderingPointScope() { GuestDeviceAddressNoteOrderingPoint(); }
		~OrderingPointScope() { GuestDeviceAddressNoteOrderingPoint(); }
		OrderingPointScope(const OrderingPointScope&)            = delete;
		OrderingPointScope& operator=(const OrderingPointScope&) = delete;
	} const ordering_point_scope;
	const bool submit_fault_trace            = VulkanSubmitFaultTraceEnabled();
	// Recent-draw records name the packet that emitted them; every exit restores
	// the enclosing run's packet.
	struct RecentDrawPacketScope
	{
		VulkanRecentDrawPacket previous;
		~RecentDrawPacketScope() { (void)VulkanRecentDrawSetPacket(previous); }
	} const recent_draw_packet_scope {VulkanRecentDrawSetPacket({})};

	if (source_data != nullptr && num_dw > 0)
	{
		GraphicsRenderMemoryFree(reinterpret_cast<uint64_t>(source_data), static_cast<size_t>(num_dw) * 4);
	}

	auto* cmd             = data;
	auto  dw              = num_dw;
	bool  ordering_packet = false;
	for (;;)
	{
		// Noted once the packet completed, so a wait's producer wrote before the point.
		if (ordering_packet)
		{
			GuestDeviceAddressNoteOrderingPoint();
		}
		if (dw == 0)
		{
			break;
		}

		if (dw > num_dw) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dw > num_dw condition ignored (continuing)\n"); }

		m_packet        = cmd;
		ordering_packet = DrawFrontClassifyPacket(cmd, dw) == DrawFrontPacket::Other;
		// The replay reads packets, registers and guest memory only between packets that change nothing else.
		if (ordering_packet && m_draw_fronts[0] != nullptr && m_draw_fronts[0]->Live())
		{
			StopDrawFronts();
		}

		auto cmd_id = *cmd++;
		dw -= 1;

		// PM4 packet type in bits [31:30]:
		//   3 = Type3 (IT_* opcodes) — primary path
		//   2 = Type2 NOP padding — header only
		//   0 = Type0 register write — header + 1 body dword (single register)
		//   1 = Type1 — classical GCN multi-reg; on Gen5 titles observed only as
		//       fixed 2-dword units (COUNT ignored), same sizing as Type0.
		// Observed post-Play stream: a run of Type0 single-register writes
		// (including header 0x01fe0000) immediately before WaitFlipDone.
		// Gen5 Type1 pairs (e.g. 0x7d0703e0 / 0x7d070440) interleave
		// with Type0 before WaitFlipDone — consume 2 dwords to stay aligned.
		// Also: headers with type bits 11 but COUNT that cannot fit the buffer
		// (e.g. 0xf84d2e90) — same 2-dword align units, not real IT_* packets.
		const uint32_t pkt_type                   = cmd_id >> 30u;
		const uint32_t remaining_including_header = dw + 1u;
		if (pkt_type != 3u)
		{
			if (pkt_type == 2u)
			{
				// Type2 filler: no body.
				continue;
			}
			if (pkt_type == 0u || pkt_type == 1u)
			{
				if (cmd_id == 0u)
				{
					// Zero dwords are padding. Do not consume the following
					// dword as a Type0 body; it can be a real Type3 header.
					continue;
				}
				// Type0/Type1 single-body form: always one body dword.
				// Classical GCN COUNT is ignored until multi-reg bodies are
				// evidenced with a bounded size that matches the stream.
				if (dw < 1)
				{
					// Trailing Type0/1 header with no body at the end of the
					// buffer: padding, nothing to apply.
					continue;
				}
				cmd += 1;
				dw -= 1;
				continue;
			}
			{
				const uint32_t at = num_dw - dw - 1u;
				KYTY_LOG_LIMIT(Log::Level::Warn, 8,
				               "unknown PM4 packet type %u (cmd_id=0x%08" PRIx32 ") at dw=0x%05" PRIx32 " num_dw=0x%05" PRIx32 "\n",
				               pkt_type, cmd_id, at, num_dw);
			}
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown PM4 packet type (continuing)\n");
		}

		// Bit 0 of a Type3 header marks the packet predicated (sceAgcSetPacketPredication).
		// No predicate accepted by SET_PREDICATION skips a packet, so a marked packet executes.
		cmd_id &= ~1u;

		const uint32_t special_packet_dwords = Pm4::Pm4SpecialType3PacketDwords(cmd_id);
		if (special_packet_dwords != 0u)
		{
			if (remaining_including_header < special_packet_dwords)
			{
				// A trailing header without its fixed one-dword body is padding.
				continue;
			}
		} else if (KYTY_PM4_LEN(cmd_id) > remaining_including_header)
		{
			if (dw < 1)
			{
				// Oversized packet at the very end of the buffer: padding.
				continue;
			}
			cmd += 1;
			dw -= 1;
			continue;
		}

		if (dw < 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dw < 1 condition ignored (continuing)\n"); }

		auto op = (cmd_id >> 8u) & 0xffu;
		if (submit_fault_trace)
		{
			m_last_pm4_op = op;
			m_last_pm4_dw = num_dw - dw - 1u;
			(void)VulkanRecentDrawSetPacket({true, op, m_last_pm4_dw});
		}
		if (!Pm4KeepsGeometrySegment(op))
		{
			Core::LockGuard lock(m_mutex);
			EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
			m_buffer[m_current_buffer]->BreakGeometrySegment();
		}

		auto pfunc = g_cp_op_func[op];

		if (pfunc == nullptr)
		{
			const auto* packet_start = cmd - 1;
			if (Config::IsNextGen() && Pm4::Pm4Gen5OpaquePairPrecedesWaitFlipDone(packet_start, remaining_including_header))
			{
				if (dw < 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dw < 1 condition ignored (continuing)\n"); }
				cmd += 1;
				dw -= 1;
				continue;
			}
			const uint32_t at = num_dw - dw - 1u;
			KYTY_LOG_LIMIT(Log::Level::Warn, 8,
			               "unknown op at dw=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " num_dw=0x%05" PRIx32 "\n", at, cmd_id, num_dw);
			uint32_t begin = 0;
			uint32_t end   = (num_dw < 32u) ? num_dw : 32u;
			if (at >= 32u)
			{
				begin = (at > 32u) ? (at - 32u) : 0u;
				end   = ((at + 24u) < num_dw) ? (at + 24u) : num_dw;
			}
			for (uint32_t i = begin; i < end; i++)
			{
				KYTY_LOG_LIMIT(Log::Level::Warn, 8, "\t %05" PRIx32 "%s 0x%08" PRIx32 "\n", i, (i == at) ? " <<<" : "    ", data[i]);
			}
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown PM4 op (continuing)\n");
		}

		auto dispatch = GraphicsRunDispatchType3Packet(this, cmd_id, cmd, dw, num_dw, pfunc);
		if (dispatch.status == GraphicsRunType3DispatchStatus::MissingHandler)
		{
			EXIT("unsupported PM4 op 0x%02" PRIx32 " at dw=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 "\n", op, num_dw - dw - 1u, cmd_id);
		}
		if (dispatch.status == GraphicsRunType3DispatchStatus::InvalidEnvelope)
		{
			EXIT("invalid PM4 packet envelope at dw=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " body_dw=%" PRIu32 " available_dw=%" PRIu32 "\n",
			     num_dw - dw - 1u, cmd_id, dispatch.packet_body_dw, dw);
		}
		if (dispatch.status == GraphicsRunType3DispatchStatus::OverConsumed)
		{
			EXIT("PM4 op 0x%02" PRIx32 " over-consumed packet stream at dw=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " consumed_dw=%" PRIu32
			     " available_dw=%" PRIu32 "\n",
			     op, num_dw - dw - 1u, cmd_id, dispatch.consumed_dw, dw);
		}
		const uint32_t s = dispatch.consumed_dw;

		if (m_suspend_run_requested)
		{
			// Replay the wait packet itself only after its watched value satisfies
			// the guest condition. Never retain a cursor that bypasses the packet.
			// Commands before it were submitted by WaitRegMem32/64.
			m_suspended_run.data            = cmd - 1;
			m_suspended_run.num_dw          = remaining_including_header;
			m_suspended_run.guest_data      = guest_data != nullptr ? guest_data + (cmd - 1 - data) : nullptr;
			m_suspended_run.blocked_since_ns = SuspendedWaitNowNs();
			m_suspended_run_valid           = true;
			m_suspend_run_requested         = false;
			break;
		}

		// KYTY_LOG_DEBUG("\t %05" PRIx32 ": %u\n", num_dw - dw - 1, s);

		cmd += s;
		dw -= s;
	}

	StopDrawFronts();
	m_active_run_begin = previous_run_begin;
	m_active_run_end   = previous_run_end;
	m_active_run_guest = previous_run_guest;
}

bool CommandProcessor::TakeSuspendedRun(SuspendedRun* run)
{
	EXIT_IF(run == nullptr);
	if (!m_suspended_run_valid)
	{
		return false;
	}
	*run                  = m_suspended_run;
	m_suspended_run       = {};
	m_suspended_run_valid = false;
	return true;
}

void CommandProcessor::SetIndexType(uint32_t index_type_and_size)
{
	Core::LockGuard lock(m_mutex);

	m_index_type_and_size = index_type_and_size;
}

void CommandProcessor::SetIndexBaseAddress(uint64_t index_base_addr)
{
	Core::LockGuard lock(m_mutex);

	m_index_base_addr = index_base_addr;
}

void CommandProcessor::SetIndexBufferSize(uint32_t index_buffer_size)
{
	Core::LockGuard lock(m_mutex);

	m_index_buffer_size = index_buffer_size;
}

void CommandProcessor::SetIndirectArgsBaseAddress(uint32_t base_index, uint64_t address)
{
	Core::LockGuard lock(m_mutex);

	switch (base_index)
	{
		case 0: m_draw_indirect_args_base_addr = address; break;
		case 1: m_dispatch_indirect_args_base_addr = address; break;
		default: if (true) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: true condition ignored (continuing)\n"); } break;
	}

	if (static const char* env = std::getenv("KYTY_DUMP_INDIRECT"); env != nullptr)
	{
		KYTY_LOG_LIMIT(Log::Level::Debug, 64, "KYTY_DUMP_INDIRECT set_base index=%u addr=0x%012" PRIx64 "\n", base_index, address);
	}
}

void CommandProcessor::SetNumInstances(uint32_t num_instances)
{
	Core::LockGuard lock(m_mutex);

	if (num_instances == 0)
	{
		num_instances = 1;
	}

	m_num_instances         = num_instances;
	m_num_instances_latched = false;
}

// A dependency on another queue is ordered on the device first; one the draw still reports
// once its recording awaits it needs the result on the host.
template <typename Callback>
static void RetryGuestDeviceAddressDraw(CommandProcessor* cp, const Callback& callback)
{
	SubmissionId pending;
	for (uint32_t attempt = 0; attempt < 64u; ++attempt)
	{
		pending = {};
		callback(&pending);
		if (pending.sequence == 0) { return; }

		// A wait can submit and rotate a recording command buffer. The callback
		// reacquires the processor lock and retries against the new current buffer.
		if (cp->AwaitOnDevice(pending))
		{
			continue;
		}
		g_gpu->WaitSubmission(pending);
	}
	EXIT("device-address draw preparation did not stabilize: queue=%u sequence=%" PRIu64 "\n", pending.queue.Value(),
	     pending.sequence);
}

void CommandProcessor::DrawIndex(uint32_t index_count, const void* index_addr, uint64_t draw_modifier, uint32_t type)
{
	if (m_draw_front_shadow)
	{
		m_draw_front->Prepare(GraphicsRenderPrepareIndexedDrawInputs, m_ctx, m_ucfg, &m_sh_ctx, index_count, m_num_instances);
		return;
	}
	SubmitRecordedDispatchesBeforeDraw();
	ResolveNumInstancesLatch();
	const ScopedDebugStatsTimer draw_timer(DebugStatsRecordDrawProcessor);
	PreparedDrawInputs*         prepared = TakePreparedDrawInputs();
	uint64_t submit_id = 0;
	uint32_t index_type_and_size = 0;
	uint32_t instance_count = 1;
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		submit_id = m_sumbit_id;
		index_type_and_size = m_index_type_and_size;
		instance_count = m_num_instances;
		if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env != nullptr)
		{
			static uint32_t logs = 0;
			if (logs < 48u)
			{
				++logs;
				KYTY_LOG_DEBUG(
			             "KYTY_DUMP_DRAW_INDEX count=%u modifier=0x%016" PRIx64 " type=%u index_addr=0x%012" PRIx64
			             " index_base=0x%012" PRIx64 " index_buf_size=%u index_type=%u\n",
			             index_count, draw_modifier, type, reinterpret_cast<uint64_t>(index_addr), m_index_base_addr,
			             m_index_buffer_size, m_index_type_and_size);
			}
		}
	}
	RetryGuestDeviceAddressDraw(this, [&](SubmissionId* pending)
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		// A retry records against registers a wait may have changed, so it analyses them again.
		GraphicsRenderDrawIndex(submit_id, m_buffer[m_current_buffer], &m_ctx, &m_ucfg, &m_sh_ctx, index_type_and_size, index_count,
		                        index_addr, draw_modifier, type, instance_count, 0, 0, pending, std::exchange(prepared, nullptr));
	});
	ReleaseDrawFronts();
	SubmitRecordedWorkIfGpuIdle();
}

void CommandProcessor::DrawIndexOffset(uint32_t index_offset, uint32_t index_count, uint32_t flags)
{
	if (m_draw_front_shadow)
	{
		m_draw_front->Prepare(GraphicsRenderPrepareIndexedDrawInputs, m_ctx, m_ucfg, &m_sh_ctx, index_count, m_num_instances);
		return;
	}
	SubmitRecordedDispatchesBeforeDraw();
	ResolveNumInstancesLatch();
	const ScopedDebugStatsTimer draw_timer(DebugStatsRecordDrawProcessor);
	PreparedDrawInputs*         prepared = TakePreparedDrawInputs();
	uint64_t submit_id = 0;
	uint32_t index_type_and_size = 0;
	uint32_t instance_count = 1;
	void*    index_addr = nullptr;
	{
		Core::LockGuard lock(m_mutex);

		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		if (m_index_base_addr == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: m_index_base_addr == 0 condition ignored (continuing)\n"); }
		if ((flags & ~0xE0000001u) != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (flags & ~0xE0000001u) != 0 condition ignored (continuing)\n"); }

		uint32_t index_bytes = 0;
		switch (m_index_type_and_size)
		{
			case 0: index_bytes = 2; break;
			case 1: index_bytes = 4; break;
			default: KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown index_type_and_size %u (continuing)\n", m_index_type_and_size); break;
		}

		index_addr = reinterpret_cast<void*>(m_index_base_addr + static_cast<uint64_t>(index_offset) * index_bytes);
		submit_id = m_sumbit_id;
		index_type_and_size = m_index_type_and_size;
		instance_count = m_num_instances;
	}
	RetryGuestDeviceAddressDraw(this, [&](SubmissionId* pending)
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		GraphicsRenderDrawIndex(submit_id, m_buffer[m_current_buffer], &m_ctx, &m_ucfg, &m_sh_ctx, index_type_and_size, index_count,
		                        index_addr, flags, 1, instance_count, 0, 0, pending, std::exchange(prepared, nullptr));
	});
	ReleaseDrawFronts();
	SubmitRecordedWorkIfGpuIdle();
}

// The device reads the record in queue order when the storage buffer an earlier command of this
// queue writes holds it, so the host neither waits for nor reads it.
bool CommandProcessor::DrawIndexIndirectOnDevice(uint64_t args_address)
{
	uint64_t submit_id = 0;
	{
		Core::LockGuard lock(m_mutex);
		// The device draw binds the whole index window, so its size must be known.
		if (m_index_base_addr == 0 || m_index_buffer_size == 0 || m_index_type_and_size > 1u)
		{
			return false;
		}
		submit_id = m_sumbit_id;
	}
	bool recorded = false;
	RetryGuestDeviceAddressDraw(this,
	                            [&](SubmissionId* pending)
	                            {
		                            Core::LockGuard lock(m_mutex);
		                            EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM || m_queue < 0);
		                            auto* buffer = m_buffer[m_current_buffer];
		                            recorded     = GraphicsRenderDrawIndexIndirect(
		                                submit_id, buffer, &m_ctx, &m_ucfg, &m_sh_ctx, m_index_type_and_size, m_index_buffer_size,
		                                reinterpret_cast<const void*>(m_index_base_addr), args_address, static_cast<uint32_t>(m_queue),
		                                m_num_instances_latched ? 0u : m_num_instances, pending);
		                            if (recorded)
		                            {
			                            m_num_instances_latched = true;
			                            EXIT_IF(!buffer->GetSubmissionId(&m_num_instances_latch));
		                            }
	                            });
	return recorded;
}

PreparedDrawInputs* CommandProcessor::TakePreparedDrawInputs()
{
	if (m_draw_fronts[0] == nullptr)
	{
		for (auto& front: m_draw_fronts)
		{
			auto* shadow                = new CommandProcessor(m_submission_coordinator, m_queue);
			front                       = new DrawFront(shadow, &m_draw_front_claimed);
			shadow->m_draw_front        = front;
			shadow->m_draw_front_shadow = true;
		}
	}
	if (m_draw_fronts[0]->Live())
	{
		// Every front learns where the processor is; at most one prepared this draw.
		PreparedDrawInputs* prepared = nullptr;
		bool                stale    = false;
		for (auto* front: m_draw_fronts)
		{
			if (auto* inputs = front->Take(m_packet, m_num_instances); inputs != nullptr)
			{
				// Fronts claim draws exclusively.
				EXIT_IF(prepared != nullptr);
				prepared = inputs;
			}
			stale = stale || front->TookStale();
		}
		if (prepared != nullptr || !stale)
		{
			return prepared;
		}
		// A host write voided the draws the fronts prepared ahead of this one. Replaying again from
		// here prepares the next draws against current memory instead of leaving all of them to this
		// processor.
		StopDrawFronts();
	}
	// The replay is idle. It continues from this draw with the registers this processor holds.
	m_draw_front_claimed.store(m_packet);
	for (auto* front: m_draw_fronts)
	{
		auto* shadow                  = front->Shadow();
		shadow->m_ctx                 = m_ctx;
		shadow->m_ucfg                = m_ucfg;
		shadow->m_sh_ctx              = m_sh_ctx;
		shadow->m_user_data_marker    = m_user_data_marker;
		shadow->m_index_type_and_size = m_index_type_and_size;
		shadow->m_index_buffer_size   = m_index_buffer_size;
		shadow->m_index_base_addr     = m_index_base_addr;
		shadow->m_num_instances       = m_num_instances;
		front->Start(m_packet, m_active_run_end);
	}
	return nullptr;
}

void CommandProcessor::StopDrawFronts()
{
	for (auto* front: m_draw_fronts)
	{
		if (front != nullptr)
		{
			front->Stop();
		}
	}
}

void CommandProcessor::ReleaseDrawFronts()
{
	for (auto* front: m_draw_fronts)
	{
		front->Release();
	}
}

// A direct draw after a device-side DRAW_INDEX_INDIRECT draws as many instances as that record
// latched; the host reads the latch once the recording that holds the record completes.
void CommandProcessor::ResolveNumInstancesLatch()
{
	SubmissionId latch;
	{
		Core::LockGuard lock(m_mutex);
		if (!m_num_instances_latched)
		{
			return;
		}
		latch = m_num_instances_latch;
	}
	WaitSubmission(latch);
	const uint32_t  instances = GraphicsRenderReadDrawIndexedIndirectInstances(static_cast<uint32_t>(m_queue));
	Core::LockGuard lock(m_mutex);
	// Every latch chain starts from a nonzero host value or record count.
	EXIT_IF(instances == 0u);
	m_num_instances         = instances;
	m_num_instances_latched = false;
}

void CommandProcessor::DrawIndexIndirect(uint32_t data_offset, uint32_t initiator)
{
	SubmitRecordedDispatchesBeforeDraw();
	const ScopedDebugStatsTimer draw_timer(DebugStatsRecordDrawProcessor);
	uint64_t submit_id = 0;
	uint32_t index_type_and_size = 0;
	uint32_t index_count = 0;
	uint32_t instance_count = 0;
	int32_t vertex_offset = 0;
	uint32_t first_instance = 0;
	void* index_addr = nullptr;
	struct DrawIndexedIndirectArgs
	{
		uint32_t index_count_per_instance;
		uint32_t instance_count;
		uint32_t start_index_location;
		uint32_t base_vertex_location;
		uint32_t start_instance_location;
	};

	DrawIndexedIndirectArgs args {};
	uint64_t                args_address = 0;
	{
		Core::LockGuard lock(m_mutex);
		if (!GraphicsRunIndirectArgumentAddress(m_draw_indirect_args_base_addr, data_offset, sizeof(args), &args_address) ||
		    !GpuRangeMapped(args_address, sizeof(args)))
		{
			EXIT("DRAW_INDEX_INDIRECT argument range is not fully mapped: base=0x%016" PRIx64 " offset=0x%08" PRIx32 " size=%" PRIu64 "\n",
			     m_draw_indirect_args_base_addr, data_offset, static_cast<uint64_t>(sizeof(args)));
		}
	}
	if (DrawIndexIndirectOnDevice(args_address))
	{
		SubmitRecordedWorkIfGpuIdle();
		return;
	}
	// The arguments can be written by an earlier dispatch of this recording.
	if (!ReadCurrentGuestBytes(args_address, &args, sizeof(args)))
	{
		EXIT("DRAW_INDEX_INDIRECT argument range is not readable guest memory: address=0x%016" PRIx64 " size=%" PRIu64 "\n",
		     args_address, static_cast<uint64_t>(sizeof(args)));
	}
	{
		Core::LockGuard lock(m_mutex);

		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		if (m_index_base_addr == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: m_index_base_addr == 0 condition ignored (continuing)\n"); }
		if ((initiator & ~0x20u) != 2u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: (initiator & ~0x20u) != 2u condition ignored (continuing)\n"); }

		if (args.index_count_per_instance == 0 || args.instance_count == 0)
		{
			if (static const char* env = std::getenv("KYTY_DUMP_INDIRECT"); env != nullptr)
			{
				static uint32_t logs = 0;
				if (logs < 64u)
				{
					++logs;
					KYTY_LOG_DEBUG(
					             "KYTY_DUMP_INDIRECT draw_index_skip offset=0x%08" PRIx32 " count=%u instances=%u base=0x%012" PRIx64
					             "\n",
					             data_offset, args.index_count_per_instance, args.instance_count, m_draw_indirect_args_base_addr);
				}
			}
			return;
		}

		uint32_t index_bytes = 0;
		switch (m_index_type_and_size)
		{
			case 0: index_bytes = 2; break;
			case 1: index_bytes = 4; break;
			case 2: index_bytes = 1; break;
			default: if (true) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: true condition ignored (continuing)\n"); } break;
		}

		// INDEX_BUFFER_SIZE counts the indices from INDEX_BASE, so the record's start index consumes part of it.
		// What the guest reads past that window is not known; the draw keeps only the indices inside it.
		uint32_t window = args.index_count_per_instance;
		if (m_index_buffer_size != 0)
		{
			window = args.start_index_location >= m_index_buffer_size ? 0u : m_index_buffer_size - args.start_index_location;
		}
		index_count = std::min(args.index_count_per_instance, window);
		if (index_count < args.index_count_per_instance)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8,
			               "WARNING: DRAW_INDEX_INDIRECT reads past INDEX_BUFFER_SIZE: start=%u count=%u size=%u, drawing %u\n",
			               args.start_index_location, args.index_count_per_instance, m_index_buffer_size, index_count);
		}
		if (index_count == 0)
		{
			return;
		}
		index_addr = reinterpret_cast<void*>(m_index_base_addr + static_cast<uint64_t>(args.start_index_location) * index_bytes);

		if (static const char* env = std::getenv("KYTY_DUMP_INDIRECT"); env != nullptr)
		{
			const int32_t base_vertex_location = static_cast<int32_t>(args.base_vertex_location);
			static uint32_t logs = 0;
			if (logs < 64u)
			{
				++logs;
				KYTY_LOG_DEBUG(
				             "KYTY_DUMP_INDIRECT draw_index offset=0x%08" PRIx32 " count=%u instances=%u start_index=%u base_vertex=%" PRId32 " "
				             "first_instance=%u initiator=0x%08" PRIx32 "\n",
				             data_offset, index_count, args.instance_count, args.start_index_location, base_vertex_location,
				             args.start_instance_location, initiator);
			}
		}

		m_num_instances         = args.instance_count;
		m_num_instances_latched = false;
		submit_id = m_sumbit_id;
		index_type_and_size = m_index_type_and_size;
		instance_count = args.instance_count;
		vertex_offset = static_cast<int32_t>(args.base_vertex_location);
		first_instance = args.start_instance_location;
	}
	RetryGuestDeviceAddressDraw(this, [&](SubmissionId* pending)
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		GraphicsRenderDrawIndex(submit_id, m_buffer[m_current_buffer], &m_ctx, &m_ucfg, &m_sh_ctx, index_type_and_size, index_count,
		                        index_addr, 0, 1, instance_count, vertex_offset, first_instance, pending);
	});
	SubmitRecordedWorkIfGpuIdle();
}

void CommandProcessor::DrawIndirect(uint32_t data_offset, uint32_t initiator)
{
	SubmitRecordedDispatchesBeforeDraw();
	const ScopedDebugStatsTimer draw_timer(DebugStatsRecordDrawProcessor);
	struct DrawIndirectArgs
	{
		uint32_t vertex_count_per_instance;
		uint32_t instance_count;
		uint32_t start_vertex_location;
		uint32_t start_instance_location;
	};

	uint64_t         submit_id = 0;
	DrawIndirectArgs args {};
	uint64_t         args_address = 0;
	{
		Core::LockGuard lock(m_mutex);
		if (!GraphicsRunIndirectArgumentAddress(m_draw_indirect_args_base_addr, data_offset, sizeof(args), &args_address) ||
		    !GpuRangeMapped(args_address, sizeof(args)))
		{
			EXIT("DRAW_INDIRECT argument range is not fully mapped: base=0x%016" PRIx64 " offset=0x%08" PRIx32 " size=%" PRIu64 "\n",
			     m_draw_indirect_args_base_addr, data_offset, static_cast<uint64_t>(sizeof(args)));
		}
	}
	// The arguments can be written by an earlier dispatch of this recording.
	if (!ReadCurrentGuestBytes(args_address, &args, sizeof(args)))
	{
		EXIT("DRAW_INDIRECT argument range is not readable guest memory: address=0x%016" PRIx64 " size=%" PRIu64 "\n",
		     args_address, static_cast<uint64_t>(sizeof(args)));
	}
	{
		Core::LockGuard lock(m_mutex);

		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		EXIT_IF((initiator & ~0x20u) != 2u);

		if (args.vertex_count_per_instance == 0 || args.instance_count == 0)
		{
			return;
		}
		if (args.start_vertex_location > static_cast<uint32_t>(INT32_MAX))
		{
			EXIT("unsupported indirect draw start vertex: offset=0x%08" PRIx32 " start=%" PRIu32 "\n", data_offset,
			     args.start_vertex_location);
		}

		m_num_instances         = args.instance_count;
		m_num_instances_latched = false;
		submit_id       = m_sumbit_id;
	}
	RetryGuestDeviceAddressDraw(this, [&](SubmissionId* pending)
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		GraphicsRenderDrawIndexAuto(submit_id, m_buffer[m_current_buffer], &m_ctx, &m_ucfg, &m_sh_ctx, args.vertex_count_per_instance, 0,
		                            args.instance_count, static_cast<int32_t>(args.start_vertex_location), args.start_instance_location,
		                            pending);
	});
	SubmitRecordedWorkIfGpuIdle();
}

void CommandProcessor::DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode)
{
	(void)RecordDispatch(thread_group_x, thread_group_y, thread_group_z, mode, 0);
}

bool CommandProcessor::RecordDispatch(uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode,
                                      uint64_t indirect_args_address)
{
	const ScopedDebugStatsTimer dispatch_timer(DebugStatsRecordDispatchProcessor);
	bool processor_writeback_complete = false;
	SubmissionId pending;
	GuestDeviceStoreReport store_report;
	bool                   reader_wait = false;
	for (uint32_t attempt = 0; attempt < 64u;)
	{
		ComputeDispatchResult result;
		{
			Core::LockGuard lock(m_mutex);
			EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
			result = GraphicsRenderDispatchDirect(m_sumbit_id, m_buffer[m_current_buffer], &m_ctx, &m_sh_ctx, thread_group_x,
			                                      thread_group_y, thread_group_z, mode, indirect_args_address,
			                                      processor_writeback_complete, &pending, &store_report);
			const bool recorded = result == ComputeDispatchResult::Completed ||
			                      result == ComputeDispatchResult::CompletedWithGuestStores;
			m_dispatch_recorded = m_dispatch_recorded || recorded;
			if (recorded)
			{
				const uint64_t total_groups =
				    static_cast<uint64_t>(thread_group_x) * static_cast<uint64_t>(thread_group_y) * static_cast<uint64_t>(thread_group_z);
				m_recorded_dispatch_groups += total_groups;
				++m_recorded_dispatches;
			}
		}
		if (result == ComputeDispatchResult::Completed)
		{
			// Split heavy, indirect, or accumulated compute dispatches across submissions
			// so host GPU schedulers (e.g. 640 ms preemption timeout) can preempt between
			// submissions without stalling the command processor on a CPU fence wait.
			bool split_submission = false;
			bool drain_submission = false;
			{
				Core::LockGuard lock(m_mutex);
				split_submission = indirect_args_address != 0u || m_recorded_dispatch_groups >= 256u || m_recorded_dispatches >= 8u;
				drain_submission = indirect_args_address != 0u || m_recorded_dispatch_groups >= 512u;
			}
			if (split_submission)
			{
				SubmissionId latest_completed;
				{
					Core::LockGuard lock(m_mutex);
					const SubmissionId submitted_id = SubmitCurrentLocked(&latest_completed);
					if (drain_submission)
					{
						uint32_t slot = 0;
						if (m_submission_slots.FindSlot(submitted_id, &slot) == GpuSubmissionResult::Success &&
						    m_buffer[slot]->IsExecute())
						{
							CompleteSubmittedThroughLocked(submitted_id, &latest_completed);
						}
					}
				}
				PublishCompletedSubmissions();
				return true;
			}
			SubmitRecordedWorkIfGpuIdle();
			return true;
		}
		if (result == ComputeDispatchResult::CompletedWithGuestStores)
		{
			// Objects caching the stored pages must see them as written before any later recording binds them,
			// and any non-in-place storage bound by this dispatch itself must write back before the store report check.
			WriteBack();
			GuestDeviceStoreReportConsume(WindowGetGraphicContext(), &store_report);
			return true;
		}
		if (result == ComputeDispatchResult::IndirectArgumentsOnHost)
		{
			EXIT_IF(indirect_args_address == 0);
			return false;
		}
		if (result == ComputeDispatchResult::ProcessorWriteBackRequired)
		{
			EXIT_IF(processor_writeback_complete);
			const ScopedDebugStatsTimer writeback_timer(DebugStatsRecordDispatchWriteBack);
			WriteBack();
			processor_writeback_complete = true;
			continue;
		}
		EXIT_IF(result != ComputeDispatchResult::SubmissionCompletionRequired &&
		        result != ComputeDispatchResult::ReaderCompletionRequired);
		reader_wait = result == ComputeDispatchResult::ReaderCompletionRequired;
		++attempt;
		// A writer on another queue is ordered on the device first, as for a draw.
		if (result == ComputeDispatchResult::SubmissionCompletionRequired && AwaitOnDevice(pending))
		{
			continue;
		}
		// Waiting can submit another processor's recording buffer and publish
		// its resources; neither processor nor render recording locks may be held.
		g_gpu->WaitSubmission(pending);
	}
	EXIT("device-address dispatch preparation did not stabilize: queue=%u sequence=%" PRIu64 " wait=%s own_queue=%d\n",
	     pending.queue.Value(), pending.sequence, reader_wait ? "reader" : "submission", OwnsSubmissionQueue(pending) ? 1 : 0);
}

void CommandProcessor::DispatchIndirect(uint32_t data_offset, uint32_t mode)
{
	uint64_t base = 0;
	{
		Core::LockGuard lock(m_mutex);
		base = m_dispatch_indirect_args_base_addr;
	}
	if (base == 0 || base > UINT64_MAX - data_offset)
	{
		EXIT("invalid dispatch-indirect base or offset: base=0x%016" PRIx64 " offset=0x%08" PRIx32 "\n", base,
		     data_offset);
	}
	DispatchIndirectAtAddress(base + data_offset, mode);
}

void CommandProcessor::DispatchIndirectAbsolute(uint64_t address, uint32_t mode)
{
	DispatchIndirectAtAddress(address, mode);
}

void CommandProcessor::DispatchIndirectAtAddress(uint64_t address, uint32_t mode)
{
	struct DispatchIndirectArgs
	{
		uint32_t thread_group_x;
		uint32_t thread_group_y;
		uint32_t thread_group_z;
	};

	if (address == 0)
	{
		EXIT("unreadable dispatch-indirect arguments: address=0x%016" PRIx64 "\n", address);
	}
	// The arguments are often written by an earlier dispatch of this recording; when its storage
	// buffer holds them, the device reads them in queue order and the host does not wait.
	if (RecordDispatch(1, 1, 1, mode, address))
	{
		return;
	}
	DispatchIndirectArgs args {};
	if (!ReadCurrentGuestBytes(address, &args, sizeof(args)))
	{
		EXIT("unreadable dispatch-indirect arguments: address=0x%016" PRIx64 "\n", address);
	}
	{
		Core::LockGuard lock(m_mutex);

		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		if (args.thread_group_x == 0 || args.thread_group_y == 0 || args.thread_group_z == 0)
		{
			if (static const char* env = std::getenv("KYTY_DUMP_INDIRECT"); env != nullptr)
			{
				static uint32_t logs = 0;
				if (logs < 64u)
				{
					++logs;
					KYTY_LOG_DEBUG( "KYTY_DUMP_INDIRECT dispatch_skip address=0x%016" PRIx64 " dims=%ux%ux%u\n", address,
					                args.thread_group_x, args.thread_group_y, args.thread_group_z);
				}
			}
			return;
		}

		if (static const char* env = std::getenv("KYTY_DUMP_INDIRECT"); env != nullptr)
		{
			static uint32_t logs = 0;
			if (logs < 64u)
			{
				++logs;
				KYTY_LOG_DEBUG( "KYTY_DUMP_INDIRECT dispatch address=0x%016" PRIx64 " dims=%ux%ux%u mode=0x%08" PRIx32 "\n",
				             address, args.thread_group_x, args.thread_group_y, args.thread_group_z, mode);
			}
		}
	}
	DispatchDirect(args.thread_group_x, args.thread_group_y, args.thread_group_z, mode);
}

void CommandProcessor::DrawIndexAuto(uint32_t index_count, uint64_t draw_modifier)
{
	if (m_draw_front_shadow)
	{
		m_draw_front->Prepare(GraphicsRenderPrepareAutoDrawInputs, m_ctx, m_ucfg, &m_sh_ctx, index_count, m_num_instances);
		return;
	}
	SubmitRecordedDispatchesBeforeDraw();
	ResolveNumInstancesLatch();
	const ScopedDebugStatsTimer draw_timer(DebugStatsRecordDrawProcessor);
	PreparedDrawInputs*         prepared = TakePreparedDrawInputs();
	uint64_t submit_id = 0;
	uint32_t instance_count = 1;
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		submit_id = m_sumbit_id;
		instance_count = m_num_instances;

		if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env != nullptr)
		{
			static uint32_t auto_logs = 0;
			if (auto_logs < 48u)
			{
				++auto_logs;
				KYTY_LOG_DEBUG(
				             "KYTY_DUMP_DRAW_AUTO count=%u modifier=0x%016" PRIx64 " index_base=0x%012" PRIx64
				             " index_buf_size=%u index_type=%u",
				             index_count, draw_modifier, m_index_base_addr, m_index_buffer_size, m_index_type_and_size);
				if (m_index_base_addr != 0 && index_count > 0 && index_count <= 64)
				{
					KYTY_LOG_DEBUG( " idx=");
					if (m_index_type_and_size == 0)
					{
						const auto* idx = reinterpret_cast<const uint16_t*>(static_cast<uintptr_t>(m_index_base_addr));
						for (uint32_t i = 0; i < index_count; i++)
						{
							KYTY_LOG_DEBUG( "%s%u", (i ? "," : ""), static_cast<unsigned>(idx[i]));
						}
					} else if (m_index_type_and_size == 1)
					{
						const auto* idx = reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(m_index_base_addr));
						for (uint32_t i = 0; i < index_count; i++)
						{
							KYTY_LOG_DEBUG( "%s%u", (i ? "," : ""), idx[i]);
						}
					}
				}
				KYTY_LOG_DEBUG( "\n");
			}
		}
	}
	RetryGuestDeviceAddressDraw(this, [&](SubmissionId* pending)
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		// A retry records against registers a wait may have changed, so it analyses them again.
		GraphicsRenderDrawIndexAuto(submit_id, m_buffer[m_current_buffer], &m_ctx, &m_ucfg, &m_sh_ctx, index_count, draw_modifier,
		                            instance_count, 0, 0, pending, std::exchange(prepared, nullptr));
	});
	ReleaseDrawFronts();
	SubmitRecordedWorkIfGpuIdle();
}

void CommandProcessor::ClearGds(uint64_t dw_offset, uint64_t dw_count, uint32_t clear_value)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	const auto result = GraphicsRenderClearGds(m_buffer[m_current_buffer], dw_offset, dw_count, clear_value);
	if (result != GraphicsGdsTransferResult::Recorded)
	{
		EXIT("GDS clear rejected: offset=%" PRIu64 " count=%" PRIu64 " result=%u\n", dw_offset, dw_count, static_cast<uint32_t>(result));
	}
}

void CommandProcessor::WriteGds(uint64_t dw_offset, uint64_t src_vaddr, uint64_t dw_count)
{
	// The same admission as a device-address dispatch: a source owned by this recording is
	// written back by submitting it, and one owned by another queue is waited for. Neither
	// processor nor render locks are held while waiting.
	SubmissionId dependency;
	for (uint32_t attempt = 0; attempt < 64u; ++attempt)
	{
		GraphicsGdsTransferResult result = GraphicsGdsTransferResult::InvalidRange;
		{
			Core::LockGuard lock(m_mutex);
			EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
			result = GraphicsRenderWriteGdsFromMemory(m_buffer[m_current_buffer], dw_offset, src_vaddr, dw_count, &dependency);
		}
		switch (result)
		{
			case GraphicsGdsTransferResult::Recorded: return;
			case GraphicsGdsTransferResult::ProcessorWriteBackRequired: WriteBack(); continue;
			case GraphicsGdsTransferResult::SubmissionCompletionRequired:
				if (OwnsSubmissionQueue(dependency))
				{
					WaitSubmission(dependency);
				} else
				{
					EXIT_IF(g_gpu == nullptr);
					g_gpu->WaitSubmission(dependency);
				}
				continue;
			default:
				EXIT("memory to GDS rejected: src=0x%016" PRIx64 " offset=%" PRIu64 " count=%" PRIu64 " result=%u\n", src_vaddr, dw_offset,
				     dw_count, static_cast<uint32_t>(result));
		}
	}
	EXIT("memory to GDS source did not stabilize: src=0x%016" PRIx64 " queue=%u sequence=%" PRIu64 "\n", src_vaddr,
	     dependency.queue.Value(), dependency.sequence);
}

void CommandProcessor::CopyGds(uint64_t src_dw_offset, uint64_t dst_dw_offset, uint64_t dw_count)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	const auto result = GraphicsRenderCopyGds(m_buffer[m_current_buffer], src_dw_offset, dst_dw_offset, dw_count);
	if (result != GraphicsGdsTransferResult::Recorded)
	{
		EXIT("GDS copy rejected: src=%" PRIu64 " dst=%" PRIu64 " count=%" PRIu64 " result=%u\n", src_dw_offset, dst_dw_offset, dw_count,
		     static_cast<uint32_t>(result));
	}
}

void CommandProcessor::ReadGds(uint32_t* dst, uint64_t dw_offset, uint64_t dw_count)
{
	// Staging is returned when earlier submissions publish, so one submit-and-wait of this queue
	// frees it unless other queues hold the whole budget.
	for (uint32_t attempt = 0; attempt < 2u; ++attempt)
	{
		GraphicsGdsTransferResult result = GraphicsGdsTransferResult::InvalidRange;
		{
			Core::LockGuard lock(m_mutex);
			EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
			result = GraphicsRenderReadGds(m_buffer[m_current_buffer], dst, dw_offset, dw_count);
		}
		if (result == GraphicsGdsTransferResult::Recorded)
		{
			return;
		}
		if (result != GraphicsGdsTransferResult::StagingBudgetExhausted || attempt != 0u)
		{
			EXIT("GDS read rejected: offset=%" PRIu64 " count=%" PRIu64 " result=%u\n", dw_offset, dw_count, static_cast<uint32_t>(result));
		}
		BufferFlush();
		BufferWait();
	}
}

void CommandProcessor::WaitFlipDone(uint32_t video_out_handle, uint32_t display_buffer_index)
{
	const ScopedDebugStatsTimer wait_timer(DebugStatsRecordWaitFlipDone);

	// The CP waits for the flip to this buffer, not for all earlier work. A GPU
	// flip enters the flip queue only when its submission completes, so only
	// that submission is waited for; the flip queue then waits for its present.
	SubmissionId flip_submission;
	bool         flip_recorded = false;
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		if (display_buffer_index < m_recorded_flips.size())
		{
			const auto& recorded = m_recorded_flips[display_buffer_index];
			flip_recorded        = recorded.valid && recorded.handle == static_cast<int>(video_out_handle);
			flip_submission      = recorded.submission;
		}
	}
	// Submitting keeps the device busy while this processor records on.
	BufferFlush();
	if (flip_recorded)
	{
		g_gpu->WaitSubmission(flip_submission);
	}

	VideoOut::VideoOutWaitFlipDone(static_cast<int>(video_out_handle), static_cast<int>(display_buffer_index));
}

void CommandProcessor::RecordFlipSubmissionLocked()
{
	SubmissionId submission;
	if (m_flip.index < 0 || static_cast<size_t>(m_flip.index) >= m_recorded_flips.size() ||
	    !m_buffer[m_current_buffer]->GetSubmissionId(&submission))
	{
		return;
	}
	m_recorded_flips[static_cast<size_t>(m_flip.index)] = {m_flip.handle, submission, true};
}

void CommandProcessor::WriteAtEndOfPipe32(uint32_t cache_policy, uint32_t event_write_dest, uint32_t eop_event_type, uint32_t cache_action,
                                          uint32_t event_index, uint32_t event_write_source, void* dst_gpu_addr, uint32_t value,
                                          uint32_t interrupt_selector)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	if (Log::ShouldLog(Log::Level::Debug))
	{
		KYTY_LOG_DEBUG("CommandProcessor::WriteAtEndOfPipe32()\n");
		KYTY_LOG_DEBUG("\t cache_policy        = 0x%08" PRIx32 "\n", cache_policy);
		KYTY_LOG_DEBUG("\t event_write_dest    = 0x%08" PRIx32 "\n", event_write_dest);
		KYTY_LOG_DEBUG("\t eop_event_type      = 0x%08" PRIx32 "\n", eop_event_type);
		KYTY_LOG_DEBUG("\t cache_action        = 0x%08" PRIx32 "\n", cache_action);
		KYTY_LOG_DEBUG("\t event_index         = 0x%08" PRIx32 "\n", event_index);
		KYTY_LOG_DEBUG("\t event_write_source  = 0x%08" PRIx32 "\n", event_write_source);
		KYTY_LOG_DEBUG("\t interrupt_selector  = 0x%08" PRIx32 "\n", interrupt_selector);
		KYTY_LOG_DEBUG("\t dst_gpu_addr        = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(dst_gpu_addr));
		KYTY_LOG_DEBUG("\t value               = 0x%08" PRIx32 "\n", value);
	}

	if (cache_policy != 0x00000000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: cache_policy != 0x00000000 condition ignored (continuing)\n"); }
	if (event_write_dest != 0x00000000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: event_write_dest != 0x00000000 condition ignored (continuing)\n"); }
	if (interrupt_selector != 0x0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: interrupt_selector != 0x0 condition ignored (continuing)\n"); }

	if (event_write_source == 0x00000002 && eop_event_type == 0x0000002f && cache_action == 0x00000000 && event_index == 0x00000006)
	{
		GraphicsRenderWriteAtEndOfPipe32(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint32_t*>(dst_gpu_addr), value);
		const auto register_result = m_submission_slots.RegisterProducer(static_cast<uint32_t>(m_current_buffer),
		                                                                 reinterpret_cast<uint64_t>(dst_gpu_addr), 4, value);
		require_submission_success(register_result, "RegisterProducer", m_queue, static_cast<uint32_t>(m_current_buffer));
	} else if (event_write_source == 0x00000001 && eop_event_type == 0x0000002f && cache_action == 0x00000000 && event_index == 0x00000006)
	{
		GraphicsRenderWriteAtEndOfPipeGds32(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint32_t*>(dst_gpu_addr), value & 0xffffu,
		                                    value >> 16u);
	} else
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown event type (continuing)\n");
	}
}

void CommandProcessor::WriteAtEndOfPipe64(uint32_t cache_policy, uint32_t event_write_dest, uint32_t eop_event_type, uint32_t cache_action,
                                          uint32_t event_index, uint32_t event_write_source, void* dst_gpu_addr, uint64_t value,
                                          uint32_t interrupt_selector, uint32_t interrupt_context_id)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	if (Log::ShouldLog(Log::Level::Debug))
	{
		KYTY_LOG_DEBUG("CommandProcessor::WriteAtEndOfPipe64()\n");
		KYTY_LOG_DEBUG("\t cache_policy        = 0x%08" PRIx32 "\n", cache_policy);
		KYTY_LOG_DEBUG("\t event_write_dest    = 0x%08" PRIx32 "\n", event_write_dest);
		KYTY_LOG_DEBUG("\t eop_event_type      = 0x%08" PRIx32 "\n", eop_event_type);
		KYTY_LOG_DEBUG("\t cache_action        = 0x%08" PRIx32 "\n", cache_action);
		KYTY_LOG_DEBUG("\t event_index         = 0x%08" PRIx32 "\n", event_index);
		KYTY_LOG_DEBUG("\t event_write_source  = 0x%08" PRIx32 "\n", event_write_source);
		KYTY_LOG_DEBUG("\t interrupt_selector  = 0x%08" PRIx32 "\n", interrupt_selector);
		KYTY_LOG_DEBUG("\t interrupt_ctx_id    = 0x%08" PRIx32 "\n", interrupt_context_id);
		KYTY_LOG_DEBUG("\t dst_gpu_addr        = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(dst_gpu_addr));
		KYTY_LOG_DEBUG("\t value               = 0x%016" PRIx64 "\n", value);
	}

	if (cache_policy != 0x00000000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: cache_policy != 0x00000000 condition ignored (continuing)\n"); }
	if (event_write_dest != 0x00000000) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: event_write_dest != 0x00000000 condition ignored (continuing)\n"); }

	bool     with_interrupt = false;
	bool     source64       = (event_write_source == 0x02);
	bool     source32       = (event_write_source == 0x01);
	bool     source_counter = (event_write_source == 0x04);
	uint32_t producer_size  = 0;
	// A label store alone, or with a write-back and/or an interrupt published at completion.
	GpuProducerEffect producer_effects = GpuProducerEffect::GuestStore;

	switch (interrupt_selector)
	{
		case 0x00:
		case 0x03: with_interrupt = false; break;
		case 0x02: with_interrupt = true; break;
		default: KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown interrupt_selector (continuing)\n"); break;
	}

	if (dst_gpu_addr == nullptr)
	{
		if (eop_event_type == 0x14 && cache_action == 0x00 && event_index == 0x00 && source32 && !with_interrupt && value == 0)
		{
			// CACHE_FLUSH_AND_INV_TS without a destination has no guest memory
			// write to publish; preserve the ordering side effect only.
			GraphicsRenderMemoryBarrier(m_buffer[m_current_buffer]);
			return;
		}
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unsupported ReleaseMem null destination (continuing)\n");
	}

	if (eop_event_type == 0x04 && cache_action == 0x00 && event_index == 0x05 && source64 && !with_interrupt)
	{
		GraphicsRenderWriteAtEndOfPipe64(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint64_t*>(dst_gpu_addr), value);
		producer_size = 8;
	} else if (eop_event_type == 0x04 && cache_action == 0x00 && event_index == 0x05 && source32 && !with_interrupt)
	{
		GraphicsRenderWriteAtEndOfPipe32(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint32_t*>(dst_gpu_addr), value);
		producer_size = 4;
	} else if (((eop_event_type == 0x14 && event_index == 0x00) || (eop_event_type == 0x30 && event_index == 0x00) ||
	            (eop_event_type == 0x2f && event_index == 0x00)) &&
	           cache_action == 0x00 && source32 && !with_interrupt)
	{
		// ReleaseMem data_sel=1: 32-bit immediate label write.
		// Event type varies by flush/completion form; the write is driven by
		// data_sel. Observed: 0x14 (CACHE_FLUSH_AND_INV_TS), 0x30, 0x2f@0.
		GraphicsRenderWriteAtEndOfPipe32(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint32_t*>(dst_gpu_addr),
		                                 static_cast<uint32_t>(value));
		producer_size = 4;
	} else if (((eop_event_type == 0x04 && (event_index == 0x00 || event_index == 0x05)) ||
	            (eop_event_type == 0x28 && (event_index == 0x00 || event_index == 0x05)) ||
	            (eop_event_type == 0x2f && event_index == 0x06) || (eop_event_type == 0x14 && event_index == 0x00) ||
	            (eop_event_type == 0x30 && event_index == 0x00) || (eop_event_type == 0x2f && event_index == 0x00)) &&
	           cache_action == 0x38 && source64)
	{
		if (with_interrupt)
		{
			GraphicsRenderWriteAtEndOfPipeWithInterruptWriteBack64(m_sumbit_id, m_buffer[m_current_buffer],
			                                                       static_cast<uint64_t*>(dst_gpu_addr), value, interrupt_context_id);
			producer_effects = GpuProducerEffect::GuestStore | GpuProducerEffect::WriteBack | GpuProducerEffect::Notify;
		} else
		{
			GraphicsRenderWriteAtEndOfPipeWithWriteBack64(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint64_t*>(dst_gpu_addr),
			                                              value);
			producer_effects = GpuProducerEffect::GuestStore | GpuProducerEffect::WriteBack;
		}
		producer_size = 8;
	} else if (((eop_event_type == 0x04 && event_index == 0x05) || (eop_event_type == 0x28 && event_index == 0x00)) &&
	           cache_action == 0x00 && source_counter && !with_interrupt)
	{
		GraphicsRenderWriteAtEndOfPipeClockCounter(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint64_t*>(dst_gpu_addr));
	} else if ((eop_event_type == 0x04 && event_index == 0x05) && cache_action == 0x00 && source64 && with_interrupt)
	{
		GraphicsRenderWriteAtEndOfPipeWithInterrupt64(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint64_t*>(dst_gpu_addr), value,
		                                              interrupt_context_id);
		producer_effects = GpuProducerEffect::GuestStore | GpuProducerEffect::Notify;
		producer_size    = 8;
	} else if ((eop_event_type == 0x04 && event_index == 0x05) && cache_action == 0x00 && source32 && with_interrupt)
	{
		GraphicsRenderWriteAtEndOfPipeWithInterrupt32(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint32_t*>(dst_gpu_addr), value,
		                                              interrupt_context_id);
		producer_effects = GpuProducerEffect::GuestStore | GpuProducerEffect::Notify;
		producer_size    = 4;
	} else if ((eop_event_type == 0x04 && event_index == 0x05) && cache_action == 0x3b && source64 && with_interrupt)
	{
		GraphicsRenderWriteAtEndOfPipeWithInterruptWriteBack64(m_sumbit_id, m_buffer[m_current_buffer],
		                                                       static_cast<uint64_t*>(dst_gpu_addr), value, interrupt_context_id);
		producer_effects = GpuProducerEffect::GuestStore | GpuProducerEffect::WriteBack | GpuProducerEffect::Notify;
		producer_size    = 8;
	} else
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown event type (continuing)\n");
	}

	const bool valid_producer_destination =
		producer_size != 0 && dst_gpu_addr != nullptr &&
		GpuMemoryValidateAllocatedRange(reinterpret_cast<uint64_t>(dst_gpu_addr), producer_size) ==
			GpuMemoryRangeValidationStatus::Valid;
	if (valid_producer_destination)
	{
		const auto register_result = m_submission_slots.RegisterProducer(static_cast<uint32_t>(m_current_buffer),
		                                                                 reinterpret_cast<uint64_t>(dst_gpu_addr), producer_size, value,
		                                                                 producer_effects);
		require_submission_success(register_result, "RegisterProducer", m_queue, static_cast<uint32_t>(m_current_buffer));
	}
	if (with_interrupt)
	{
		m_completion_callback_sources |= kGraphicsCompletionEndOfPipeInterrupt;
	}
}

void CommandProcessor::MemoryBarrier(uint8_t producers)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	GraphicsRenderMemoryBarrier(m_buffer[m_current_buffer], producers);
}

void CommandProcessor::RenderTextureBarrier(uint64_t vaddr, uint64_t size)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	GraphicsRenderRenderTextureBarrier(m_buffer[m_current_buffer], vaddr, size);
}

void CommandProcessor::DepthStencilBarrier(uint64_t vaddr, uint64_t size)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	GraphicsRenderDepthStencilBarrier(m_buffer[m_current_buffer], vaddr, size);
}

void CommandProcessor::TriggerEvent(uint32_t event_type, uint32_t event_index, uint64_t event_address)
{
	Core::LockGuard lock(m_mutex);

	if (Log::ShouldLog(Log::Level::Debug))
	{
		KYTY_LOG_DEBUG("CommandProcessor::TriggerEvent()\n");
		KYTY_LOG_DEBUG("\t event_type  = 0x%08" PRIx32 "\n", event_type);
		KYTY_LOG_DEBUG("\t event_index = 0x%08" PRIx32 "\n", event_index);
		KYTY_LOG_DEBUG("\t address     = 0x%016" PRIx64 "\n", event_address);
	}

	if ((event_type == 0x00000016 || event_type == 0x00000031) && (event_index == 0x00000000 || event_index == 0x00000007))
	{
		// CacheFlushAndInvEvent
		// FlushAndInvalidateCbPixelData
		// Titles emit these with index 0 as well as 7; a full barrier covers the
		// flush either index requests.
		MemoryBarrier();
	} else if (event_type == 0x0000002a && event_index == 0x00000000)
	{
		// DB_CACHE_FLUSH_AND_INV
		MemoryBarrier(CommandBuffer::BarrierProducerGraphics);
	} else if (event_type == 0x0000002c && (event_index == 0x00000000 || event_index == 0x00000007))
	{
		// FLUSH_AND_INV_DB_META — index 7 was already accepted; post-Play also
		// emits index 0 on EVENT_WRITE.
		MemoryBarrier(CommandBuffer::BarrierProducerGraphics);
	} else if (event_type == 0x0000002e && (event_index == 0x00000000 || event_index == 0x00000007))
	{
		// FLUSH_AND_INV_CB_META — observed post-Play EVENT_WRITE (index 0).
		// Ensure color-target metadata/data are coherent for later samples.
		MemoryBarrier(CommandBuffer::BarrierProducerGraphics);
	} else if ((event_type == 0x00000010) && event_index == 0x00000000)
	{
		// PsPartialFlush
	} else if (event_type == 0x00000007 && event_index == 0x00000000)
	{
		// CS_PARTIAL_FLUSH — wait for outstanding compute work.
		MemoryBarrier(CommandBuffer::BarrierProducerCompute);
	} else if (event_type == 0x00000039 && event_index == 0x00000001)
	{
		// Until host occlusion queries are implemented, publish an always-visible
		// result. The guest layout is one interleaved begin/end pair per DB; bit
		// 63 marks each sampled counter ready.
		constexpr uint64_t ready_bit       = 1ull << 63u;
		constexpr uint64_t counter_mask    = ready_bit - 1u;
		constexpr uint64_t result_span     = 31u * sizeof(uint64_t);
		if ((event_address & 0x7u) != 0u ||
		    GpuMemoryValidateAllocatedRange(event_address, result_span) != GpuMemoryRangeValidationStatus::Valid)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: invalid occlusion result address (continuing)\n");
			return;
		}

		GpuMemoryNotifyHostWrite(event_address, result_span);
		auto*      results = reinterpret_cast<volatile uint64_t*>(event_address);
		const auto value   = ready_bit | m_synthetic_occlusion_counter;
		for (uint32_t db = 0; db < 16u; db++)
		{
			results[db * 2u] = value;
		}
		GraphicsRenderMemoryFlush(event_address, result_span);
		GpuWriteHistoryRecord(GpuWriteHistoryKind::EventWrite, event_address, result_span, m_sumbit_id, 0u, 0u);
		m_synthetic_occlusion_counter = (m_synthetic_occlusion_counter + 1u) & counter_mask;
	} else
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown event type (continuing)\n");
	}
}

void CommandProcessor::Flip(bool queued_at_submit)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	if (Log::ShouldLog(Log::Level::Debug))
	{
		KYTY_LOG_DEBUG("CommandProcessor::Flip()\n");
	}

	if (!queued_at_submit)
	{
		VideoOut::VideoOutQueueGpuFlip(m_flip.handle);
	}
	RecordFlipSubmissionLocked();
	GraphicsRenderWriteAtEndOfPipeOnlyFlip(m_sumbit_id, m_buffer[m_current_buffer], m_flip.handle, m_flip.index, m_flip.flip_mode,
	                                       m_flip.flip_arg);
	m_flip_issued                  = true;
	m_completion_callback_sources |= kGraphicsCompletionFlip;
}

void CommandProcessor::Flip(void* dst_gpu_addr, uint32_t value)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	if (Log::ShouldLog(Log::Level::Debug))
	{
		KYTY_LOG_DEBUG("CommandProcessor::Flip()\n");
		KYTY_LOG_DEBUG("\t dst_gpu_addr = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(dst_gpu_addr));
		KYTY_LOG_DEBUG("\t value        = 0x%08" PRIx32 "\n", value);
	}

	VideoOut::VideoOutQueueGpuFlip(m_flip.handle);
	RecordFlipSubmissionLocked();
	GraphicsRenderWriteAtEndOfPipeWithFlip32(m_sumbit_id, m_buffer[m_current_buffer], static_cast<uint32_t*>(dst_gpu_addr), value,
	                                         m_flip.handle, m_flip.index, m_flip.flip_mode, m_flip.flip_arg);
	m_flip_issued                  = true;
	m_completion_callback_sources |= kGraphicsCompletionFlip;
}

void CommandProcessor::FlipWithInterrupt(uint32_t eop_event_type, uint32_t cache_action, void* dst_gpu_addr, uint32_t value)
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	if (Log::ShouldLog(Log::Level::Debug))
	{
		KYTY_LOG_DEBUG("CommandProcessor::FlipWithInterrupt()\n");
		KYTY_LOG_DEBUG("\t eop_event_type      = 0x%08" PRIx32 "\n", eop_event_type);
		KYTY_LOG_DEBUG("\t cache_action        = 0x%08" PRIx32 "\n", cache_action);
		KYTY_LOG_DEBUG("\t dst_gpu_addr        = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(dst_gpu_addr));
		KYTY_LOG_DEBUG("\t value               = 0x%08" PRIx32 "\n", value);
	}

	if (eop_event_type == 0x00000004 && cache_action == 0x00000038)
	{
		VideoOut::VideoOutQueueGpuFlip(m_flip.handle);
		RecordFlipSubmissionLocked();
		GraphicsRenderWriteAtEndOfPipeWithInterruptWriteBackFlip32(m_sumbit_id, m_buffer[m_current_buffer],
		                                                           static_cast<uint32_t*>(dst_gpu_addr), value, m_flip.handle, m_flip.index,
		                                                           m_flip.flip_mode, m_flip.flip_arg);
		m_flip_issued                  = true;
		m_completion_callback_sources |= kGraphicsCompletionFlip | kGraphicsCompletionEndOfPipeInterrupt;
	} else
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unknown event type (continuing)\n");
	}
}

void CommandProcessor::QueueQueuedGraphicsInterrupt()
{
	Core::LockGuard lock(m_mutex);

	EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);

	GraphicsRenderQueueQueuedGraphicsInterrupt(m_buffer[m_current_buffer]);
	m_completion_callback_sources |= kGraphicsCompletionQueuedInterrupt;
}

bool CommandProcessor::ReadCurrentGuestBytes(uint64_t vaddr, void* dst, uint64_t size)
{
	// The same admission as a memory->GDS transfer: content this recording owns is written back by
	// submitting it, and content another queue owns is waited for. No lock is held while waiting.
	SubmissionId dependency;
	for (uint32_t attempt = 0; attempt < 64u; ++attempt)
	{
		GraphicsGuestReadResult result = GraphicsGuestReadResult::Unsupported;
		{
			Core::LockGuard lock(m_mutex);
			EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
			result = GraphicsRenderReadCurrentGuestBytes(m_buffer[m_current_buffer], vaddr, dst, size, &dependency);
		}
		switch (result)
		{
			case GraphicsGuestReadResult::Read: return true;
			case GraphicsGuestReadResult::ProcessorWriteBackRequired: WriteBack(); continue;
			case GraphicsGuestReadResult::SubmissionCompletionRequired:
				if (OwnsSubmissionQueue(dependency))
				{
					WaitSubmission(dependency);
				} else
				{
					EXIT_IF(g_gpu == nullptr);
					g_gpu->WaitSubmission(dependency);
				}
				continue;
			case GraphicsGuestReadResult::Unsupported: return false;
		}
	}
	EXIT("guest read did not stabilize: vaddr=0x%016" PRIx64 " queue=%u sequence=%" PRIu64 "\n", vaddr, dependency.queue.Value(),
	     dependency.sequence);
	return false;
}

void CommandProcessor::WriteBack()
{
	{
		Core::LockGuard lock(m_mutex);
		EXIT_IF(m_current_buffer < 0 || m_current_buffer >= VK_BUFFERS_NUM);
		GraphicsRenderPrepareWriteBack(m_buffer[m_current_buffer]);
	}

	// The completion-only label runs in the WriteBack phase before this
	// submission is published or its resources become retirement-eligible.
	BufferFlush();
	BufferWait();
}

// void CommandBuffer::CommandProcessorWait()
//{
//	EXIT_IF(m_parent == nullptr);
//
//	m_parent->BufferWait();
//}

void GraphicsRunSubmit(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer, uint32_t num_const_dw,
                       GraphicsSubmissionCompletion completion)
{
	EXIT_IF(cmd_draw_buffer == nullptr);
	EXIT_IF(num_draw_dw == 0);
	EXIT_IF(g_gpu == nullptr);

	g_gpu->Submit(cmd_draw_buffer, num_draw_dw, cmd_const_buffer, num_const_dw, completion);
}

bool GraphicsRunSubmitAgcAsync(uint32_t queue_handle, uint32_t* cmd_buffer, uint32_t num_dw)
{
	EXIT_IF(cmd_buffer == nullptr);
	EXIT_IF(num_dw == 0);
	EXIT_IF(g_gpu == nullptr);

	return g_gpu->SubmitAgcAsync(queue_handle, cmd_buffer, num_dw);
}

void GraphicsRunSubmitAndFlip(uint32_t* cmd_draw_buffer, uint32_t num_draw_dw, uint32_t* cmd_const_buffer, uint32_t num_const_dw,
                              int handle, int index, int flip_mode, int64_t flip_arg)
{
	EXIT_IF(cmd_draw_buffer == nullptr);
	EXIT_IF(num_draw_dw == 0);
	EXIT_IF(g_gpu == nullptr);

	g_gpu->SubmitAndFlip(cmd_draw_buffer, num_draw_dw, cmd_const_buffer, num_const_dw, handle, index, flip_mode, flip_arg);
}

void GraphicsRunDingDong(uint32_t ring_id, uint32_t offset_dw)
{
	EXIT_IF(g_gpu == nullptr);

	g_gpu->DingDong(ring_id, offset_dw);
}

uint32_t GraphicsRunMapComputeQueue(uint32_t pipe_id, uint32_t queue_id, uint32_t* ring_addr, uint32_t ring_size_dw,
                                    uint32_t* read_ptr_addr)
{
	EXIT_IF(g_gpu == nullptr);

	return g_gpu->MapComputeQueue(pipe_id, queue_id, ring_addr, ring_size_dw, read_ptr_addr);
}

void GraphicsRunUnmapComputeQueue(uint32_t id)
{
	EXIT_IF(g_gpu == nullptr);

	g_gpu->Unmap(id);
}

void GraphicsRunWait()
{
	EXIT_IF(g_gpu == nullptr);

	g_gpu->Wait();
}

void GraphicsRunDone()
{
	EXIT_IF(g_gpu == nullptr);

	g_gpu->Done();
}

bool GraphicsRunAreSubmitsAllowed()
{
	EXIT_IF(g_gpu == nullptr);

	return g_gpu->AreSubmitsAllowed();
}

uint64_t GraphicsRunTakeReleaseTicket()
{
	EXIT_IF(g_gpu == nullptr);

	return g_gpu->TakeReleaseTicket();
}

bool GraphicsRunIsReleaseTicketRetired(uint64_t ticket)
{
	EXIT_IF(g_gpu == nullptr);

	return g_gpu->IsReleaseTicketRetired(ticket);
}

void GraphicsRunWaitReleaseTicket(uint64_t ticket)
{
	EXIT_IF(g_gpu == nullptr);

	g_gpu->WaitReleaseTicket(ticket);
}

bool GraphicsRunWithQuiescedSubmissions(GraphicsRunQuiescedAction action, void* data)
{
	EXIT_IF(g_gpu == nullptr);
	EXIT_IF(action == nullptr);

	return g_gpu->RunQuiesced(action, data);
}

int GraphicsRunGetFrameNum()
{
	EXIT_IF(g_gpu == nullptr);

	return g_gpu->GetFrameNum();
}

void GraphicsRunCommandProcessorFlush(CommandProcessor* cp)
{
	EXIT_IF(cp == nullptr);

	cp->BufferFlush();
}

void GraphicsRunCommandProcessorWait(CommandProcessor* cp)
{
	EXIT_IF(cp == nullptr);

	cp->BufferWait();
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
