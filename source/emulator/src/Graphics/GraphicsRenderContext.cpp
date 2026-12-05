#include "Emulator/Graphics/GraphicsRender.h"

#include "GraphicsRenderInternal.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/CommandProcessorSubmissionSlots.h"
#include "Emulator/Graphics/ComputePipelinePrecompile.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GdsRange.h"
#include "Emulator/Graphics/Tile.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/PipelineCacheStore.h"
#include "Emulator/Graphics/SpirvBinaryCacheStore.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Kernel/Errors.h"
#include "Emulator/Kernel/EventQueue.h"
#include "Emulator/Log.h"

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

// GraphicsRenderInit/CreateContext, RenderContext EOP, GdsBuffer, CommandPool

// The renderer itself has process-lifetime ownership, matching
// GraphicsRenderInit(). This records only the caller-owned binding installed
// by the private unit-test seam below.
static GraphicContext* g_test_bound_graphic_context = nullptr;

void GraphicsRenderInit()
{
	EXIT_IF(g_render_ctx != nullptr);

	g_render_ctx = new RenderContext;
}

bool GraphicsRenderBindContextForTesting(GraphicContext* ctx)
{
	if (ctx == nullptr || ctx->device == VK_NULL_HANDLE || ctx->queues[GraphicContext::QUEUE_UTIL].vk_queue == VK_NULL_HANDLE ||
	    ctx->queues[GraphicContext::QUEUE_UTIL].mutex == nullptr || ctx->queues[GraphicContext::QUEUE_UTIL].family == UINT32_MAX)
	{
		return false;
	}
	if (g_render_ctx == nullptr)
	{
		g_render_ctx = new RenderContext;
	}
	if (g_test_bound_graphic_context != nullptr && g_test_bound_graphic_context != ctx)
	{
		return false;
	}
	if (g_render_ctx->GetGraphicCtx() != nullptr && g_render_ctx->GetGraphicCtx() != ctx)
	{
		return false;
	}
	g_render_ctx->SetGraphicCtx(ctx);
	g_test_bound_graphic_context = ctx;
	return true;
}

bool GraphicsRenderUnbindContextForTesting(GraphicContext* ctx)
{
	if (ctx == nullptr || g_render_ctx == nullptr || g_test_bound_graphic_context != ctx || g_render_ctx->GetGraphicCtx() != ctx)
	{
		return false;
	}
	// Preflight the dedicated probe first. A false return means it is still
	// reserved, recording, or fence-pending, so leave every pool and the bound
	// context untouched for the caller to complete safely.
	if (!g_render_ctx->GetVertexClipProbeRenderer()->Done(ctx))
	{
		return false;
	}
	UtilCompleteImageFills();
	// The fixture waits for submitted work and releases its current recording first,
	// so cache-owned objects and descriptor references can now be destroyed safely.
	g_command_pool.DeleteAllForTesting();
	g_render_ctx->GetPipelineCache()->DeleteAllPipelines();
	g_render_ctx->GetDescriptorCache()->DeleteAllForTesting(ctx);
	g_render_ctx->GetBindlessHeapCache()->DeleteAllForTesting(ctx);
	// Keep each Vulkan buffer alive until descriptor sets that reference it are gone.
	g_render_ctx->GetGdsBuffer()->ReleaseForTesting(ctx);
	g_render_ctx->GetSamplerCache()->DeleteAllForTesting(ctx);
	g_render_ctx->SetGraphicCtx(nullptr);
	g_test_bound_graphic_context = nullptr;
	return true;
}

void GraphicsRenderCreateContext()
{
	EXIT_IF(g_render_ctx == nullptr);

	auto* ctx          = WindowGetGraphicContext();
	auto* previous_ctx = g_render_ctx->GetGraphicCtx();
	if (previous_ctx != nullptr && previous_ctx != ctx)
	{
		if (!g_render_ctx->GetVertexClipProbeRenderer()->Done(previous_ctx))
		{
			// A selected probe may still be tied to the old VkDevice. Preserve the
			// context until its exact command-buffer fence has completed.
			KYTY_LOG_LIMIT(Log::Level::Warn, 8,
			               "WARNING: deferring graphics context replacement while vertex clip probe work remains in flight\n");
			return;
		}
		if (!TileGpuDetileReleaseContext(previous_ctx))
		{
			// A diagnostic fence timeout must not free objects still in use or turn
			// into a process-wide exit. Keep the owned context installed; a later
			// lifecycle call can release it after its bounded wait succeeds.
			KYTY_LOG_LIMIT(Log::Level::Warn, 8,
			               "WARNING: deferring graphics context replacement while diagnostic detile work remains in flight\n");
			return;
		}
	}
	g_render_ctx->SetGraphicCtx(ctx);

	if (ctx != nullptr && ctx->device != nullptr && ctx->pipeline_cache == nullptr)
	{
		// The per-title directory follows the translator version, so its working set never names stale modules.
		if (const auto directory = Config::ShaderCacheEnabled() ? ComputePipelinePrecompileDirectory() : std::filesystem::path();
		    !directory.empty())
		{
			SpirvBinaryCacheDefaultStore().StartWorkingSet(directory / "spirv-working-set");
		}

		VkPhysicalDeviceProperties properties {};
		vkGetPhysicalDeviceProperties(ctx->physical_device, &properties);
		auto initial_data = PipelineCacheStoreLoad(properties);

		VkPipelineCacheCreateInfo cache_info {};
		cache_info.sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
		cache_info.pNext           = nullptr;
		cache_info.flags           = 0;
		cache_info.initialDataSize = initial_data.size();
		cache_info.pInitialData    = initial_data.empty() ? nullptr : initial_data.data();

		auto result = vkCreatePipelineCache(ctx->device, &cache_info, nullptr, &ctx->pipeline_cache);
		if (result != VK_SUCCESS && !initial_data.empty())
		{
			cache_info.initialDataSize = 0;
			cache_info.pInitialData    = nullptr;
			result                     = vkCreatePipelineCache(ctx->device, &cache_info, nullptr, &ctx->pipeline_cache);
		}

		if (result != VK_SUCCESS || ctx->pipeline_cache == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: result != VK_SUCCESS || ctx->pipeline_cache == nullptr condition ignored (continuing)\n"); }

		if (!initial_data.empty() && Config::GetPrintfDirection() != Log::Direction::Silent)
		{
			KYTY_LOG_DEBUG("Loaded Vulkan pipeline cache: %zu bytes\n", initial_data.size());
		}
	}
}

static bool EopTraceEnabled()
{
	static const bool enabled = (std::getenv("KYTY_EOP_TRACE") != nullptr);
	return enabled;
}

void* RenderContext::BeginEopEqRegistration(Kernel::EventQueue::KernelEqueueIdentity identity, int id)
{
	Core::LockGuard lock(m_eop_mutex);

	auto* registration     = new EopEqRegistration;
	registration->identity = identity;
	registration->id       = id;
	m_eop_eqs.Add(registration);

	if (EopTraceEnabled())
	{
		KYTY_LOG_DEBUG( "EOP_BEGIN eq=%p id=0x%x count=%u\n", static_cast<void*>(identity.eq), id,
		             static_cast<unsigned>(m_eop_eqs.Size()));
	}
	return registration;
}

void RenderContext::PublishEopEqRegistration(void* registration_ptr)
{
	auto*              registration = static_cast<EopEqRegistration*>(registration_ptr);
	EopEqRegistration* release      = nullptr;
	Core::LockGuard    lock(m_eop_mutex);
	const auto         index = m_eop_eqs.Find(registration);
	EXIT_IF(!m_eop_eqs.IndexValid(index) || registration->published);
	if (registration->deleted)
	{
		m_eop_eqs.RemoveAt(index);
		release = registration;
	} else
	{
		registration->published = true;
	}

	if (EopTraceEnabled())
	{
		KYTY_LOG_DEBUG( "EOP_PUBLISH eq=%p id=0x%x deleted=%d\n", static_cast<void*>(registration->identity.eq), registration->id,
		             registration->deleted ? 1 : 0);
	}
	delete release;
}

void RenderContext::CancelEopEqRegistration(void* registration_ptr)
{
	auto*           registration = static_cast<EopEqRegistration*>(registration_ptr);
	Core::LockGuard lock(m_eop_mutex);
	const auto      index = m_eop_eqs.Find(registration);
	EXIT_IF(!m_eop_eqs.IndexValid(index) || registration->published);
	m_eop_eqs.RemoveAt(index);
	delete registration;
}

void RenderContext::DeleteEopEqRegistration(void* registration_ptr, Kernel::EventQueue::KernelEqueue eq, int id)
{
	auto*              registration = static_cast<EopEqRegistration*>(registration_ptr);
	EopEqRegistration* release      = nullptr;
	{
		Core::LockGuard lock(m_eop_mutex);
		const auto      index = m_eop_eqs.Find(registration);
		EXIT_IF(!m_eop_eqs.IndexValid(index));
		EXIT_IF(registration->identity.eq != eq || registration->id != id || registration->deleted);
		registration->deleted = true;
		if (registration->published)
		{
			m_eop_eqs.RemoveAt(index);
			release = registration;
		}
	}

	if (EopTraceEnabled())
	{
		KYTY_LOG_DEBUG( "EOP_DEL eq=%p id=0x%x\n", static_cast<void*>(eq), id);
	}
	delete release;
}

void RenderContext::TriggerEopEvent(uint32_t interrupt_context_id)
{
	TriggerRegisteredEvents(CompletionSignal::EndOfPipe, interrupt_context_id);
}

void RenderContext::TriggerQueuedGraphicsInterrupt()
{
	// A driver submission completion has no ReleaseMem context id.
	TriggerRegisteredEvents(CompletionSignal::QueuedGraphicsInterrupt, 0);
}

void RenderContext::TriggerRegisteredEvents(CompletionSignal signal, uint32_t interrupt_context_id)
{
	struct PendingTrigger
	{
		Kernel::EventQueue::KernelEqueuePin pin;
		int                                    id = GRAPHICS_EVENT_EOP;
	};
	std::vector<PendingTrigger> triggers;
	{
		Core::LockGuard lock(m_eop_mutex);
		triggers.reserve(m_eop_eqs.Size());
		for (auto* entry: m_eop_eqs)
		{
			const bool selected = (signal == CompletionSignal::EndOfPipe ? IsGraphicsEopEventId(entry->id)
			                                                                    : entry->id == GRAPHICS_EVENT_QUEUED_GRAPHICS_INTERRUPT);
			if (selected && entry->published && !entry->deleted)
			{
				auto pin = Kernel::EventQueue::KernelAcquireEqueue(entry->identity);
				if (pin)
				{
					triggers.push_back(PendingTrigger {std::move(pin), entry->id});
				}
			}
		}
	}

	auto* trigger_data = reinterpret_cast<void*>(static_cast<uintptr_t>(interrupt_context_id));
	for (auto& trigger: triggers)
	{
		const auto result = Kernel::EventQueue::KernelTriggerEvent(trigger.pin, static_cast<uintptr_t>(trigger.id),
		                                                              Kernel::EventQueue::KERNEL_EVFILT_GRAPHICS,
		                                                              trigger_data);
		if (result != Kernel::OK && result != Kernel::KERNEL_ERROR_ENOENT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: result != Kernel::OK && result != Kernel::KERNEL_ERROR_ENOENT condition ignored (continuing)\n"); }
	}

	if (EopTraceEnabled())
	{
		static std::atomic<uint32_t> trigger_logs {0};
		const uint32_t               n = trigger_logs.fetch_add(1);
		if (n < 64u)
		{
			const char* signal_name = (signal == CompletionSignal::EndOfPipe ? "EOP_TRIGGER" : "QUEUED_GRAPHICS_INTERRUPT");
			KYTY_LOG_DEBUG( "%s live=%u\n", signal_name, static_cast<unsigned>(triggers.size()));
		}
	}
}

void GdsBuffer::Init(GraphicContext* ctx, CommandBuffer* buffer)
{
	EXIT_IF(ctx == nullptr || buffer == nullptr);
	// The buffer is created with concurrent sharing across every used family,
	// so the first queue that needs it does not own it exclusively.
	if (m_buffer == nullptr)
	{
		m_buffer = new VulkanBuffer;

		m_buffer->usage           = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		m_buffer->memory.property = static_cast<uint32_t>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
		                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
		m_buffer->buffer          = nullptr;

		VulkanCreateBuffer(ctx, kGraphicsGdsDwords * 4, m_buffer);
		if (m_buffer->buffer == nullptr)
		{
			EXIT("GDS buffer allocation failed\n");
		}
	}
}

// GDS is only accessed through recorded commands, so the host never maps it while submitted work
// may still use it. The handle ends an open render pass first, so these transfers stay outside one.
static VkCommandBuffer GdsCommandBuffer(CommandBuffer* buffer)
{
	return buffer->RecordOutsideRenderPass();
}

static void GdsRangeBarrier(VkCommandBuffer cmd, VkBuffer target, uint64_t offset, uint64_t size, VkPipelineStageFlags src_stage,
                            VkAccessFlags src_access, VkPipelineStageFlags dst_stage, VkAccessFlags dst_access)
{
	VkBufferMemoryBarrier barrier {};
	barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
	barrier.srcAccessMask       = src_access;
	barrier.dstAccessMask       = dst_access;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer              = target;
	barrier.offset              = offset;
	barrier.size                = size;
	vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 1, &barrier, 0, nullptr);
}

constexpr VkAccessFlags kGdsAnyAccess =
    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

// Earlier shader or transfer access to the span completes, and its writes are visible, before a
// transfer reads or writes it.
static void GdsBeforeTransfer(VkCommandBuffer cmd, VkBuffer target, uint64_t offset, uint64_t size)
{
	GdsRangeBarrier(cmd, target, offset, size, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kGdsAnyAccess, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
}

// A transfer write to the span is visible to every later access.
static void GdsAfterTransferWrite(VkCommandBuffer cmd, VkBuffer target, uint64_t offset, uint64_t size)
{
	GdsRangeBarrier(cmd, target, offset, size, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kGdsAnyAccess);
}

// Later writes to the span wait for the transfer that read it (write-after-read needs only an
// execution dependency).
static void GdsAfterTransferRead(VkCommandBuffer cmd, VkBuffer target, uint64_t offset, uint64_t size)
{
	GdsRangeBarrier(cmd, target, offset, size, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0);
}

bool GdsBuffer::RecordFill(CommandBuffer* buffer, GraphicContext* ctx, uint64_t dw_offset, uint64_t dw_count, uint32_t value)
{
	EXIT_IF(buffer == nullptr);
	if (!GraphicsGdsDwordRangeValid(dw_offset, dw_count))
	{
		return false;
	}
	if (dw_count == 0)
	{
		return true;
	}

	Core::LockGuard lock(m_mutex);

	Init(ctx, buffer);

	const VkCommandBuffer cmd    = GdsCommandBuffer(buffer);
	const uint64_t        offset = dw_offset * 4u;
	const uint64_t        size   = dw_count * 4u;
	GdsBeforeTransfer(cmd, m_buffer->buffer, offset, size);
	vkCmdFillBuffer(cmd, m_buffer->buffer, offset, size, value);
	GdsAfterTransferWrite(cmd, m_buffer->buffer, offset, size);
	return true;
}

bool GdsBuffer::RecordUpdate(CommandBuffer* buffer, GraphicContext* ctx, uint64_t dw_offset, const uint32_t* src, uint64_t dw_count)
{
	EXIT_IF(buffer == nullptr);
	if (!GraphicsGdsDwordRangeValid(dw_offset, dw_count) || (dw_count != 0 && src == nullptr))
	{
		return false;
	}
	if (dw_count == 0)
	{
		return true;
	}

	Core::LockGuard lock(m_mutex);

	Init(ctx, buffer);

	// vkCmdUpdateBuffer copies its inline data at record time, so src only has to stay valid for this call.
	// The whole window is within the 64 KiB inline-data limit of that command.
	static_assert(kGraphicsGdsDwords * 4u <= 65536u, "vkCmdUpdateBuffer inline data limit");
	const VkCommandBuffer cmd    = GdsCommandBuffer(buffer);
	const uint64_t        offset = dw_offset * 4u;
	const uint64_t        size   = dw_count * 4u;
	GdsBeforeTransfer(cmd, m_buffer->buffer, offset, size);
	vkCmdUpdateBuffer(cmd, m_buffer->buffer, offset, size, src);
	GdsAfterTransferWrite(cmd, m_buffer->buffer, offset, size);
	return true;
}

bool GdsBuffer::RecordCopyFromBuffer(CommandBuffer* buffer, GraphicContext* ctx, const VulkanBuffer* src, uint64_t src_offset,
                                     uint64_t dw_offset, uint64_t dw_count)
{
	EXIT_IF(buffer == nullptr);
	EXIT_IF(src == nullptr || src->buffer == nullptr);
	if (!GraphicsGdsDwordRangeValid(dw_offset, dw_count) || (src_offset & 3u) != 0u)
	{
		return false;
	}
	if (dw_count == 0)
	{
		return true;
	}

	Core::LockGuard lock(m_mutex);

	Init(ctx, buffer);

	const VkCommandBuffer cmd  = GdsCommandBuffer(buffer);
	const uint64_t        size = dw_count * 4u;
	src_offset += src->guest_offset;
	VkBufferCopy          region {};
	region.srcOffset = src_offset;
	region.dstOffset = dw_offset * 4u;
	region.size      = size;

	// The producer's shader or transfer writes to the source span are visible to the copy.
	GdsRangeBarrier(cmd, src->buffer, src_offset, size, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
	                VK_ACCESS_TRANSFER_READ_BIT);
	GdsBeforeTransfer(cmd, m_buffer->buffer, region.dstOffset, size);
	vkCmdCopyBuffer(cmd, src->buffer, m_buffer->buffer, 1, &region);
	GdsAfterTransferRead(cmd, src->buffer, src_offset, size);
	GdsAfterTransferWrite(cmd, m_buffer->buffer, region.dstOffset, size);
	return true;
}

bool GdsBuffer::RecordCopy(CommandBuffer* buffer, GraphicContext* ctx, uint64_t src_dw_offset, uint64_t dst_dw_offset, uint64_t dw_count)
{
	EXIT_IF(buffer == nullptr);
	// A same-buffer copy requires non-overlapping regions. Overlap is refused, not clamped.
	if (!GraphicsGdsDwordRangeValid(src_dw_offset, dw_count) || !GraphicsGdsDwordRangeValid(dst_dw_offset, dw_count) ||
	    GraphicsGdsDwordRangesOverlap(src_dw_offset, dst_dw_offset, dw_count))
	{
		return false;
	}
	if (dw_count == 0)
	{
		return true;
	}

	Core::LockGuard lock(m_mutex);

	Init(ctx, buffer);

	const VkCommandBuffer cmd  = GdsCommandBuffer(buffer);
	const uint64_t        size = dw_count * 4u;
	VkBufferCopy          region {};
	region.srcOffset = src_dw_offset * 4u;
	region.dstOffset = dst_dw_offset * 4u;
	region.size      = size;

	GdsBeforeTransfer(cmd, m_buffer->buffer, region.srcOffset, size);
	GdsBeforeTransfer(cmd, m_buffer->buffer, region.dstOffset, size);
	vkCmdCopyBuffer(cmd, m_buffer->buffer, m_buffer->buffer, 1, &region);
	GdsAfterTransferRead(cmd, m_buffer->buffer, region.srcOffset, size);
	GdsAfterTransferWrite(cmd, m_buffer->buffer, region.dstOffset, size);
	return true;
}

bool GdsBuffer::RecordCopyToHost(CommandBuffer* buffer, GraphicContext* ctx, uint64_t dw_offset, const VulkanBuffer* dst, uint64_t dw_count)
{
	EXIT_IF(buffer == nullptr);
	EXIT_IF(dst == nullptr || dst->buffer == nullptr);
	if (!GraphicsGdsDwordRangeValid(dw_offset, dw_count))
	{
		return false;
	}
	if (dw_count == 0)
	{
		return true;
	}

	Core::LockGuard lock(m_mutex);

	Init(ctx, buffer);

	const VkCommandBuffer cmd  = GdsCommandBuffer(buffer);
	const uint64_t        size = dw_count * 4u;
	VkBufferCopy          region {};
	region.srcOffset = dw_offset * 4u;
	region.dstOffset = 0;
	region.size      = size;

	GdsBeforeTransfer(cmd, m_buffer->buffer, region.srcOffset, size);
	vkCmdCopyBuffer(cmd, m_buffer->buffer, dst->buffer, 1, &region);
	// Shader writes recorded after this read cannot reach the snapshot.
	GdsAfterTransferRead(cmd, m_buffer->buffer, region.srcOffset, size);
	// Fence completion alone does not make device writes available to host reads.
	GdsRangeBarrier(cmd, dst->buffer, 0, size, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
	                VK_ACCESS_HOST_READ_BIT);
	return true;
}

bool GdsBuffer::TryReserveStaging(uint64_t bytes)
{
	Core::LockGuard lock(m_mutex);
	if (m_staging_records >= kStagingRecordsMax || bytes > kStagingBytesMax - m_staging_bytes)
	{
		return false;
	}
	m_staging_records++;
	m_staging_bytes += bytes;
	return true;
}

void GdsBuffer::ReleaseStaging(uint64_t bytes)
{
	Core::LockGuard lock(m_mutex);
	EXIT_IF(m_staging_records == 0 || m_staging_bytes < bytes);
	m_staging_records--;
	m_staging_bytes -= bytes;
}

uint64_t GdsBuffer::PendingPublications()
{
	Core::LockGuard lock(m_mutex);
	return m_staging_records;
}

VulkanBuffer* GdsBuffer::GetBuffer(GraphicContext* ctx, CommandBuffer* buffer)
{
	Core::LockGuard lock(m_mutex);

	Init(ctx, buffer);

	return m_buffer;
}

void GdsBuffer::ReleaseForTesting(GraphicContext* ctx)
{
	Core::LockGuard lock(m_mutex);
	if (m_staging_records != 0)
	{
		EXIT("GDS release with %" PRIu64 " publications still pending\n", m_staging_records);
	}
	if (m_buffer != nullptr)
	{
		VulkanDeleteBuffer(ctx, m_buffer);
		delete m_buffer;
		m_buffer = nullptr;
	}
}

void CommandPool::Create(int id)
{
	auto* ctx = g_render_ctx->GetGraphicCtx();

	EXIT_IF(id < 0 || id >= GraphicContext::QUEUES_NUM);
	EXIT_IF(m_pool[id] != nullptr);

	m_pool[id] = new VulkanCommandPool;

	EXIT_IF(ctx == nullptr);
	EXIT_IF(ctx->device == nullptr);
	EXIT_IF(ctx->queues[id].family == static_cast<uint32_t>(-1));
	EXIT_IF(m_pool[id]->pool != nullptr);
	EXIT_IF(m_pool[id]->buffers != nullptr);
	EXIT_IF(m_pool[id]->fences != nullptr);
	EXIT_IF(m_pool[id]->semaphores != nullptr);
	EXIT_IF(m_pool[id]->buffers_count != 0);

	VkCommandPoolCreateInfo pool_info {};
	pool_info.sType            = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	pool_info.pNext            = nullptr;
	pool_info.queueFamilyIndex = ctx->queues[id].family;
	pool_info.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

	vkCreateCommandPool(ctx->device, &pool_info, nullptr, &m_pool[id]->pool);

	if (m_pool[id]->pool == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: m_pool[id]->pool == nullptr condition ignored (continuing)\n"); }

	m_pool[id]->buffers_count = CommandProcessorSubmissionSlots::SlotCount;
	m_pool[id]->buffers       = new VkCommandBuffer[m_pool[id]->buffers_count];
	m_pool[id]->fences        = new VkFence[m_pool[id]->buffers_count];
	m_pool[id]->semaphores    = new VkSemaphore[m_pool[id]->buffers_count];
	m_pool[id]->busy          = new bool[m_pool[id]->buffers_count];

	VkCommandBufferAllocateInfo alloc_info {};
	alloc_info.sType              = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	alloc_info.commandPool        = m_pool[id]->pool;
	alloc_info.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	alloc_info.commandBufferCount = m_pool[id]->buffers_count;

	if (vkAllocateCommandBuffers(ctx->device, &alloc_info, m_pool[id]->buffers) != VK_SUCCESS)
	{
		EXIT("Can't allocate command buffers");
	}

	alloc_info.commandBufferCount = m_pool[id]->buffers_count * VulkanCommandPool::CHUNKS_PER_SLOT;
	m_pool[id]->chunks            = new VkCommandBuffer[alloc_info.commandBufferCount];
	if (vkAllocateCommandBuffers(ctx->device, &alloc_info, m_pool[id]->chunks) != VK_SUCCESS)
	{
		EXIT("Can't allocate command buffers");
	}

	for (uint32_t i = 0; i < m_pool[id]->buffers_count; i++)
	{
		m_pool[id]->busy[i] = false;

		VkFenceCreateInfo fence_info {};
		fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		fence_info.pNext = nullptr;
		fence_info.flags = 0;

		if (vkCreateFence(ctx->device, &fence_info, nullptr, &m_pool[id]->fences[i]) != VK_SUCCESS)
		{
			EXIT("Can't create fence");
		}

		VkSemaphoreCreateInfo semaphore_info {};
		semaphore_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		semaphore_info.pNext = nullptr;
		semaphore_info.flags = 0;

		if (vkCreateSemaphore(ctx->device, &semaphore_info, nullptr, &m_pool[id]->semaphores[i]) != VK_SUCCESS)
		{
			EXIT("Can't create semaphore");
		}

		EXIT_IF(m_pool[id]->buffers[i] == nullptr);
		EXIT_IF(m_pool[id]->fences[i] == nullptr);
		EXIT_IF(m_pool[id]->semaphores[i] == nullptr);
	}
}

void CommandPool::DeleteAll()
{
	auto* ctx = g_render_ctx->GetGraphicCtx();

	for (auto& pool: m_pool)
	{
		if (pool != nullptr)
		{
			EXIT_IF(ctx == nullptr);
			EXIT_IF(ctx->device == nullptr);

			for (uint32_t i = 0; i < pool->buffers_count; i++)
			{
				vkDestroySemaphore(ctx->device, pool->semaphores[i], nullptr);
				vkDestroyFence(ctx->device, pool->fences[i], nullptr);
			}

			delete pool->replay;
			pool->replay = nullptr;
			vkFreeCommandBuffers(ctx->device, pool->pool, pool->buffers_count, pool->buffers);
			vkFreeCommandBuffers(ctx->device, pool->pool, pool->buffers_count * VulkanCommandPool::CHUNKS_PER_SLOT, pool->chunks);

			vkDestroyCommandPool(ctx->device, pool->pool, nullptr);

			TransientSnapshotPoolDestroy(ctx, pool);
			if (pool->transport_storage != nullptr)
			{
				VulkanDeleteBuffer(ctx, pool->transport_storage);
				delete pool->transport_storage;
			}
			pool->retired_geometry_outputs.push_back(pool->geometry_output);
			for (auto* output: pool->retired_geometry_outputs)
			{
				if (output != nullptr)
				{
					VulkanDeleteBuffer(ctx, output);
					delete output;
				}
			}

			delete[] pool->semaphores;
			delete[] pool->fences;
			delete[] pool->buffers;
			delete[] pool->chunks;
			delete[] pool->busy;

			delete pool;
			pool = nullptr;
		}
	}
}


} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
