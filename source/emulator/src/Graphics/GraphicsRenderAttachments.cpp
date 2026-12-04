#include "Emulator/Graphics/GraphicsRender.h"

#include "GraphicsRenderInternal.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/ColorDccClear.h"
#include "Emulator/Graphics/ComputeColorFill.h"
#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/GuestDeviceAddress.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/RenderResolutionCoordinator.h"
#include "Emulator/Graphics/Objects/DepthMeta.h"
#include "Emulator/Graphics/Objects/DepthStencilBuffer.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/RenderTexture.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/Objects/VulkanImageBuilder.h"
#include "Emulator/Graphics/Pm4.h"
#include "Emulator/Graphics/RenderResolutionAlias.h"
#include "Emulator/Graphics/RenderResolutionDemotion.h"
#include "Emulator/Graphics/RenderResolutionImageCapability.h"
#include "Emulator/Graphics/RenderResolutionPlanner.h"
#include "Emulator/Graphics/RenderResolutionPolicy.h"
#include "Emulator/Graphics/SampleLocations.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/RenderResolutionShaderScale.h"
#include "Emulator/Graphics/Tile.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Kernel/Memory.h"
#include "Emulator/Log.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

static ComputeColorFillEvents g_compute_color_fills;
// Pending stores of one word at the head of every DCC block of a surface, keyed by the surface range.
static ComputeColorFillEvents g_color_block_heads;
// Pending DCC and CMASK metadata clears, keyed by the metadata range the guest filled.
static ComputeColorFillEvents g_color_meta_clears;

// The last uniform fill transfer of an in-place storage range. Its guest bytes live in
// host memory, which the device writes over the bus at a few tens of GB/s, so a
// render-target clear repeated every frame costs about a millisecond per 4K target.
// A repeat of the same word is a no-op while no writer has touched the bytes since:
// the storage object kept its identity and only the fill's own dispatch wrote it, no
// other storage bind or device-address publication covered the range, no writable
// image was bound, and the CPU did not write it.
struct InPlaceFill
{
	uint64_t                address            = 0;
	uint64_t                size               = 0;
	uint32_t                word               = 0;
	int                     queue              = -1;
	int                     heap_id            = -1;
	int                     object_id          = -1;
	uint64_t                logical_generation = 0;
	uint64_t                write_uses         = 0;
	const VulkanBuffer*     buffer             = nullptr;
	GpuDirtyReadObservation cpu_observation;
	// Storage binds over the range since the fill, and the serial of the latest one.
	uint32_t binds     = 0;
	uint64_t last_bind = 0;
};
static std::array<InPlaceFill, 64> g_in_place_fills;
// Slots are taken in order, so only [0, used) ever held a fill.
static uint32_t g_in_place_fills_used  = 0;
static uint32_t g_in_place_fill_next   = 0;
static uint64_t g_storage_bind_serial = 0;

static bool Overlaps(const InPlaceFill& fill, uint64_t address, uint64_t size)
{
	return fill.size != 0 && address < fill.address + fill.size && fill.address < address + size;
}

static void DiscardInPlaceFills(uint64_t address, uint64_t size)
{
	for (uint32_t i = 0; i < g_in_place_fills_used; ++i)
	{
		if (Overlaps(g_in_place_fills[i], address, size)) { g_in_place_fills[i] = {}; }
	}
}

// Records this fill and returns whether guest memory already holds it.
static bool RepeatsInPlaceFill(int queue, const GpuMemoryStorageWriteIdentity& identity, uint64_t address, uint64_t size, uint32_t word)
{
	InPlaceFill* last = nullptr;
	for (uint32_t i = 0; i < g_in_place_fills_used; ++i)
	{
		auto& fill = g_in_place_fills[i];
		if (fill.size != 0 && fill.address == address && fill.size == size) { last = &fill; }
	}
	// The fill's own dispatch is the latest storage bind and the only one since the last fill.
	// A writer of another queue recorded before the last fill is ordered by the guest, whose
	// labels complete with their submissions, as for in-place storage in the write-back scan.
	const bool repeats = last != nullptr && last->word == word && last->queue == queue && last->heap_id == identity.heap_id &&
	                     last->object_id == identity.object_id && last->logical_generation == identity.logical_generation &&
	                     last->buffer == identity.buffer && last->write_uses + 1u == identity.write_uses && last->binds == 1u &&
	                     last->last_bind == g_storage_bind_serial && last->cpu_observation.tracked &&
	                     GpuDirtyPageTracker::Instance().ReadObservationIsStable(address, size, last->cpu_observation);
	if (last == nullptr)
	{
		last                 = &g_in_place_fills[g_in_place_fill_next];
		g_in_place_fill_next  = (g_in_place_fill_next + 1u) % g_in_place_fills.size();
		g_in_place_fills_used = std::min<uint32_t>(g_in_place_fills_used + 1u, g_in_place_fills.size());
	}
	*last = {address,         size, word, queue, identity.heap_id, identity.object_id, identity.logical_generation, identity.write_uses,
	         identity.buffer, GpuDirtyPageTracker::Instance().BeginRead(address, size)};
	return repeats;
}

static void TransitionColorImage(VkCommandBuffer vk_buffer, VulkanImage* image, VkImageLayout new_layout, VkAccessFlags dst_access,
                                 VkPipelineStageFlags dst_stage);

static bool ComputeColorFillUsesGraphicsQueue(CommandBuffer* buffer)
{
	const int queue = buffer->GetQueueIndex();
	const auto* context = g_render_ctx->GetGraphicCtx();
	if (queue < 0 || queue >= GraphicContext::QUEUES_NUM) { return false; }
	const auto& recording = context->queues[queue];
	const auto& graphics = context->queues[GraphicContext::QUEUE_GFX];
	// A virtual compute queue is supported here only when it records onto the
	// very same physical graphics queue: depth and stencil clears need a
	// graphics queue, and no cross-queue dependency is inferred.
	return recording.vk_queue != nullptr && recording.vk_queue == graphics.vk_queue && recording.family == graphics.family;
}

// Which images sharing bytes with a filled range a resolved fill tolerates.
enum class ComputeFillAliases
{
	// Color metadata: any image other than an exact color alias refuses the clear,
	// except a sampled texture that only partly shares the bytes. It never writes
	// them, and the clear is applied only to a target whose metadata address it is.
	ExactOnly,
	// Uniform color fill: images that only partly share the bytes (transient
	// pool aliases) are left as they are. The dispatch already wrote the fill to
	// the storage buffer, so none of them held the guest bytes before either.
	SkipPartial,
};

static bool ResolveComputeColorFillIdentity(uint64_t address, uint64_t size, ComputeColorFillIdentity* identity,
                                           bool require_bound, ComputeFillAliases aliases)
{
	*identity = {address, size};
	GpuMemoryRangeProvenance provenance {};
	if (address == 0u || size == 0u || address > UINT64_MAX - size ||
	    !GpuMemoryQueryRangeProvenance(address, size, &provenance) || provenance.truncated)
	{
		return false;
	}
	const GpuMemoryRangeProvenanceEntry* storage = nullptr;
	for (uint32_t i = 0; i < provenance.entry_count; ++i)
	{
		const auto& entry = provenance.entries[i];
		// Exact color-image aliases (render targets, display buffers and sampled copies of the same bytes)
		// receive the fill; any other alias has no proven representation of it and refuses it, unless
		// the mode skips partial aliases. A uniform fill also reaches an exact storage image of the bytes,
		// which a buffer store alone never updates; color metadata has no representation in one.
		const bool image_alias = entry.type == GpuMemoryObjectType::RenderTexture || entry.type == GpuMemoryObjectType::VideoOutBuffer ||
		                         entry.type == GpuMemoryObjectType::Texture ||
		                         (aliases == ComputeFillAliases::SkipPartial && entry.type == GpuMemoryObjectType::StorageTexture);
		if (aliases == ComputeFillAliases::SkipPartial && entry.relation != GpuMemoryOverlapType::Equals &&
		    (image_alias || entry.type == GpuMemoryObjectType::StorageTexture || entry.type == GpuMemoryObjectType::DepthStencilBuffer))
		{
			continue;
		}
		if (aliases == ComputeFillAliases::ExactOnly && entry.type == GpuMemoryObjectType::Texture &&
		    entry.relation != GpuMemoryOverlapType::Equals)
		{
			continue;
		}
		if (entry.type != GpuMemoryObjectType::StorageBuffer && !image_alias)
		{
			return false;
		}
		// A partial buffer or read-only view of the filled bytes does not own
		// the range; the writable exact storage is the representation that
		// receives the fill. Refusing the whole fill on one of those aliases
		// left every frame's clear unpublished and the previous image visible
		// (moving-object trails).
		if (aliases == ComputeFillAliases::SkipPartial && entry.type == GpuMemoryObjectType::StorageBuffer &&
		    entry.relation != GpuMemoryOverlapType::Equals)
		{
			continue;
		}
		if (image_alias && entry.relation != GpuMemoryOverlapType::Equals)
		{
			return false;
		}
		if (entry.type != GpuMemoryObjectType::StorageBuffer) { continue; }
		if (entry.read_only) { return false; }
		if (storage != nullptr || entry.relation != GpuMemoryOverlapType::Equals) { return false; }
		storage = &entry;
	}
	if (storage == nullptr || !storage->write_back_capable || (require_bound && !storage->in_use) ||
	    storage->logical_generation == 0u || storage->backing_generation == 0u || storage->content_sequence == 0u)
	{
		return false;
	}
	identity->logical_generation = storage->logical_generation;
	identity->backing_generation = storage->backing_generation;
	identity->content_sequence = storage->content_sequence;
	return true;
}

// Every exact color-image alias of the filled range: render targets, display buffers and sampled texture copies.
static Vector<VulkanImage*> FindComputeColorFillImages(CommandBuffer* buffer, uint64_t address, uint64_t size)
{
	Vector<VulkanImage*> images;
	for (auto* image: FindRenderTexture(buffer, address, size, true)) { images.Add(image); }
	for (const auto& object: GpuMemoryFindObjectsForSubmission(buffer, address, size, GpuMemoryObjectType::VideoOutBuffer, true, false))
	{
		if (object.type == GpuMemoryObjectType::VideoOutBuffer) { images.Add(static_cast<VideoOutVulkanImage*>(object.obj)); }
	}
	for (const auto& object: GpuMemoryFindObjectsForSubmission(buffer, address, size, GpuMemoryObjectType::Texture, true, false))
	{
		if (object.type == GpuMemoryObjectType::Texture) { images.Add(static_cast<TextureVulkanImage*>(object.obj)); }
	}
	return images;
}

// Clears every exact color-image alias of [address, address + size) to the
// value decode gives for the image format.
template <typename Decode>
static bool ClearColorImageAliases(CommandBuffer* buffer, uint64_t address, uint64_t size, const Vector<VulkanImage*>& images,
                                   Decode decode)
{
	if (!ComputeColorFillUsesGraphicsQueue(buffer) || images.IsEmpty()) { return false; }
	// Validate the entire alias set before emitting anything. Partial success
	// would leave two host representations of the same guest fill inconsistent.
	std::vector<VkClearColorValue> clears(images.Size());
	for (uint32_t i = 0; i < images.Size(); ++i)
	{
		const auto* image = images[i];
		if (image == nullptr || image->image == nullptr || !decode(image->format, &clears[i]) || image->guest_size != size ||
		    image->samples != VK_SAMPLE_COUNT_1_BIT ||
		    (image->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0u)
		{
			return false;
		}
	}
	auto vk_buffer = buffer->RecordOutsideRenderPass();
	// Also order same-layout TRANSFER_DST WAW, for which the layout helper
	// deliberately emits no transition, and the preceding normal CS stores.
	VkMemoryBarrier write_barrier {};
	write_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	write_barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	write_barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
	                     1u, &write_barrier, 0u, nullptr, 0u, nullptr);
	for (uint32_t i = 0; i < images.Size(); ++i)
	{
		auto* image = images[i];
		bool duplicate = false;
		for (uint32_t j = 0; j < i; ++j) { duplicate = duplicate || images[j]->image == image->image; }
		if (duplicate) { continue; }
		const bool storage_image  = image->type == VulkanImageType::StorageTexture;
		const auto defined_layout = storage_image ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		const auto restore_layout = image->layout == VK_IMAGE_LAYOUT_UNDEFINED ? defined_layout : image->layout;
		TransitionColorImage(vk_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
		                     VK_PIPELINE_STAGE_TRANSFER_BIT);
		// A uniform fill gives every texel of every level and layer the same value.
		const VkImageSubresourceRange range {VK_IMAGE_ASPECT_COLOR_BIT, 0u, image->mip_levels, 0u, image->array_layers};
		vkCmdClearColorImage(vk_buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clears[i], 1u, &range);
		TransitionColorImage(vk_buffer, image, restore_layout, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
		                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
		if (storage_image)
		{
			MarkStorageTextureWritten(image);
		}
	}
	GpuMemoryResetHash(&address, &size, 1, GpuMemoryObjectType::RenderTexture);
	GpuMemoryResetHash(&address, &size, 1, GpuMemoryObjectType::VideoOutBuffer);
	GpuMemoryResetHash(&address, &size, 1, GpuMemoryObjectType::Texture);
	return true;
}

static bool ApplyComputeColorFillImages(CommandBuffer* buffer, const ComputeColorFillIdentity& identity,
                                        const std::array<uint32_t, 4>& words, const Vector<VulkanImage*>& images)
{
	return ClearColorImageAliases(buffer, identity.address, identity.size, images, [&](VkFormat format, VkClearColorValue* clear)
	                              { return DecodeGuestUniformFillTexel(words, format, clear); });
}

void InvalidateComputeColorFills(const ShaderBindResources& bind)
{
	g_storage_bind_serial++;
	for (int i = 0; i < bind.storage_buffers.buffers_num; ++i)
	{
		const auto&    resource = bind.storage_buffers.buffers[i];
		const uint64_t size     = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
		for (uint32_t f = 0; f < g_in_place_fills_used; ++f)
		{
			auto& fill = g_in_place_fills[f];
			// A range that cannot be bounded counts as covering every fill.
			if (resource.Base48() > UINT64_MAX - size || Overlaps(fill, resource.Base48(), size))
			{
				fill.binds++;
				fill.last_bind = g_storage_bind_serial;
			}
		}
	}
	for (int i = 0; i < bind.textures2D.textures_num; ++i)
	{
		if (bind.textures2D.desc[i].usage != ShaderTextureUsage::ReadOnly) { DiscardInPlaceFills(0u, UINT64_MAX); }
	}
	if (g_compute_color_fills.Empty() && g_color_meta_clears.Empty() && g_color_block_heads.Empty())
	{
		return;
	}
	for (int i = 0; i < bind.storage_buffers.buffers_num; ++i)
	{
		if (ShaderStorageUsageIsReadOnly(bind.storage_buffers.usages[i])) { continue; }
		const auto& resource = bind.storage_buffers.buffers[i];
		const uint64_t size = ShaderBufferByteSize(resource.Stride(), resource.NumRecords());
		if (resource.Base48() == 0u || size == 0u || resource.Base48() > UINT64_MAX - size)
		{
			g_compute_color_fills.DiscardAll();
			g_color_block_heads.DiscardAll();
			g_color_meta_clears.DiscardAll();
			return;
		}
		g_compute_color_fills.DiscardOverlaps(resource.Base48(), size);
		g_color_block_heads.DiscardOverlaps(resource.Base48(), size);
		g_color_meta_clears.DiscardOverlaps(resource.Base48(), size);
	}
	// A DCC clear survives writable image binds: its consumer re-resolves the
	// metadata range, which refuses a storage image over that range.
	for (int i = 0; i < bind.textures2D.textures_num; ++i)
	{
		if (bind.textures2D.desc[i].usage != ShaderTextureUsage::ReadOnly)
		{
			// No exact writable-image range proof is available at this seam.
			g_compute_color_fills.DiscardAll();
			g_color_block_heads.DiscardAll();
			return;
		}
	}
}

bool ResolveComputeUniformBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x, uint32_t group_y, uint32_t group_z,
                                     ComputeUniformBufferFill* fill, ComputeBlockHeadFill* heads)
{
	EXIT_IF(fill == nullptr || heads == nullptr);
	*heads = {};
	const auto& proof = input.uniform_buffer_fill;
	const auto& buffers = input.bind.storage_buffers;

	const bool loaded_value = proof.value_buffer_register >= 0;
	if (!proof.valid || buffers.buffers_num != (loaded_value ? 2 : 1) || input.bind.textures2D.textures_num != 0 ||
	    input.bind.samplers.samplers_num != 0 || ShaderGdsBufferBound(input.bind.gds_pointers) ||
	    proof.workgroup_shift > 10u || proof.workgroup_register != input.workgroup_register ||
	    input.threads_num[0] != (1u << proof.workgroup_shift) || input.threads_num[1] != 1u || input.threads_num[2] != 1u ||
	    !input.group_id[0] || input.group_id[1] || input.group_id[2] || input.thread_ids_num != 1 ||
	    group_x == 0u || group_y != 1u || group_z != 1u)
	{
		return false;
	}
	const auto binding_is_exact = [&](int index, bool read_only)
	{
		const auto& sharp = buffers.buffers[index];
		return (buffers.sources[index] == ShaderStorageBindingSource::DirectResource ||
		        buffers.sources[index] == ShaderStorageBindingSource::MetadataSharp) &&
		       buffers.code_available[index] && buffers.exact_matches[index] && !buffers.unbased_matches[index] &&
		       !buffers.decoded_unknown[index] && !buffers.indirect_descriptor_use[index] &&
		       ShaderStorageUsageIsReadOnly(buffers.usages[index]) == read_only && !sharp.SwizzleEnabled() &&
		       sharp.IndexStride() == 0u && !sharp.AddTid();
	};
	const int   destination_index = buffers.start_register[0] == proof.destination_start_register ? 0 : 1;
	const auto& destination       = buffers.buffers[destination_index];
	if (destination_index >= buffers.buffers_num || buffers.start_register[destination_index] != proof.destination_start_register ||
	    buffers.accesses[destination_index] != ShaderStorageAccess::Typed || !binding_is_exact(destination_index, false))
	{
		return false;
	}
	// The loaded value is read at record time from a source the CPU wrote; one
	// with GPU writes behind it has no stable value here. The bound read-only
	// view uploads these guest bytes even inside a stale surface of a reused
	// range, so the dispatch writes the value read here.
	// The 4-byte form loads one word, the 16-byte form one word per component.
	std::array<uint32_t, 4> loaded_words {};
	if (loaded_value)
	{
		const int      source_index = 1 - destination_index;
		const auto&    source       = buffers.buffers[source_index];
		const uint32_t loaded_bytes = proof.record_bytes == 16u ? 16u : 4u;
		if (buffers.start_register[source_index] != proof.value_buffer_register || !binding_is_exact(source_index, true) ||
		    source.Base48() == 0u || ShaderBufferByteSize(source.Stride(), source.NumRecords()) < loaded_bytes ||
		    !GpuMemoryCaptureSnapshotReadOnlyBuffer(source.Base48(), loaded_bytes, loaded_words.data(), nullptr, nullptr,
		                                            GpuMemorySnapshotAdmission::StorageView))
		{
			return false;
		}
	}
	// Each live scalar input is one unique user-data SGPR.
	const auto user_sgpr = [&](int reg, uint32_t* value)
	{
		if (reg < 0 || reg == proof.workgroup_register) { return false; }
		int found = -1;
		for (int i = 0; i < input.bind.direct_sgprs.sgprs_num; ++i)
		{
			if (input.bind.direct_sgprs.start_register[i] != reg) { continue; }
			if (found != -1) { return false; }
			found = i;
		}
		if (found < 0) { return false; }
		*value = input.bind.direct_sgprs.sgprs[found].field;
		return true;
	};
	const uint64_t invocations = static_cast<uint64_t>(group_x) * input.threads_num[0];
	std::array<uint32_t, 4> words {};
	if (proof.record_bytes == 16u)
	{
		// BUF_FMT_32_32_32_32_UINT, one record per invocation. A store-format through
		// BUF_FMT_32_UINT writes X alone; with a 256-byte stride it writes the first
		// element of every color DCC block.
		const bool quads       = destination.Stride() == 16u && destination.Format() == 75u && destination.DstSelXYZW() == 0xfacu;
		const bool block_heads = destination.Stride() == 256u && destination.Format() == 20u && (destination.DstSelXYZW() & 7u) == 4u;
		if (!(quads || block_heads) || invocations != destination.NumRecords())
		{
			return false;
		}
		for (uint32_t component = 0; component < words.size() && !loaded_value; ++component)
		{
			if (!user_sgpr(proof.value_registers[component], &words[component])) { return false; }
		}
		if (loaded_value) { words = loaded_words; }
		if (block_heads)
		{
			heads->address = destination.Base48();
			heads->size    = ShaderBufferByteSize(destination.Stride(), destination.NumRecords());
			heads->word    = words[0];
			return false;
		}
	} else if (proof.value_is_constant || loaded_value)
	{
		// BUF_FMT_32_UINT, one record per invocation; the store writes X only.
		// Whole 16-byte groups keep the fill a repeated word quad.
		if (proof.record_bytes != 4u || destination.Stride() != 4u || destination.Format() != 20u ||
		    (destination.DstSelXYZW() & 7u) != 4u || destination.NumRecords() == 0u || destination.NumRecords() % 4u != 0u ||
		    invocations != destination.NumRecords())
		{
			return false;
		}
		words.fill(loaded_value ? loaded_words[0] : proof.constant_value);
	} else
	{
		// BUF_FMT_32_UINT. A period of 1 repeats the first value; the count must
		// name every record and be whole 16-byte groups.
		uint32_t count  = 0;
		uint32_t period = 0;
		uint32_t value  = 0;
		// The store writes the X component only; it must land in X.
		if (proof.record_bytes != 4u || destination.Stride() != 4u || destination.Format() != 20u || (destination.DstSelXYZW() & 7u) != 4u ||
		    !user_sgpr(proof.count_register, &count) || !user_sgpr(proof.period_register, &period) ||
		    !user_sgpr(proof.value_registers[0], &value) || period != 1u || count == 0u || count % 4u != 0u ||
		    count != destination.NumRecords() || invocations < count)
		{
			return false;
		}
		words.fill(value);
	}
	fill->address = destination.Base48();
	fill->size    = ShaderBufferByteSize(destination.Stride(), destination.NumRecords());
	fill->words   = words;
	return true;
}

bool PublishComputeUniformFillToGuestAddress(CommandBuffer* buffer, const ComputeUniformBufferFill& fill, bool already_ordered)
{
	// The fill rewrites every byte of the bound range, so the whole storage
	// object is the guest result; a wider object could hold older pending writes.
	GpuMemoryStorageWriteIdentity identity {};
	if (buffer == nullptr || !GpuMemoryFindExactWritableStorage(fill.address, fill.size, &identity))
	{
		return false;
	}
	// One repeated word is written in place; copying the storage object would
	// also read the whole range back. An object bound in place already holds
	// the fill in guest memory, so its publication only orders it.
	auto*       ctx       = g_render_ctx->GetGraphicCtx();
	auto*       cmd       = buffer->RecordOutsideRenderPass();
	const auto& words     = fill.words;
	const bool  one_word  = std::all_of(words.begin(), words.end(), [&](uint32_t word) { return word == words[0]; });
	const bool  fill_copy = one_word && !identity.buffer->guest_in_place;
	if (!identity.buffer->guest_in_place)
	{
		// Both calls below then write guest memory.
		DiscardInPlaceFills(fill.address, fill.size);
	}
	if (!(fill_copy && GuestDeviceAddressRecordFill(ctx, cmd, words[0], fill.address, fill.size)) &&
	    !GuestDeviceAddressRecordPublication(ctx, cmd, *identity.buffer, fill.address, fill.size, buffer->SupportsGraphics(),
	                                         already_ordered))
	{
		return false;
	}
	SubmissionId publication;
	EXIT_IF(!buffer->GetSubmissionId(&publication));
	return GpuMemoryMarkStorageGuestPublished(identity, publication, &fill.words);
}

bool RecordComputeUniformFillTransfer(CommandBuffer* buffer, const ComputeUniformBufferFill& fill)
{
	const auto& words = fill.words;
	if (buffer == nullptr || !std::all_of(words.begin(), words.end(), [&](uint32_t word) { return word == words[0]; }))
	{
		return false;
	}
	GpuMemoryStorageWriteIdentity identity {};
	if (!GpuMemoryFindExactWritableStorage(fill.address, fill.size, &identity) || identity.buffer->write_mask == nullptr)
	{
		return false;
	}
	auto*                      cmd    = buffer->RecordOutsideRenderPass();
	const bool                 gfx    = buffer->SupportsGraphics();
	const VkPipelineStageFlags rw_shader_stages =
	    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
	    (gfx ? (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) : 0u);
	const VkPipelineStageFlags consumer_stages =
	    rw_shader_stages | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | (gfx ? VK_PIPELINE_STAGE_VERTEX_INPUT_BIT : 0u);
	VkMemoryBarrier barrier {};
	barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	vkCmdPipelineBarrier(cmd, rw_shader_stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
	if (!(identity.buffer->guest_in_place && RepeatsInPlaceFill(buffer->GetQueueIndex(), identity, fill.address, fill.size, words[0])))
	{
		vkCmdFillBuffer(cmd, identity.buffer->buffer, identity.buffer->guest_offset, fill.size, words[0]);
	}
	// Flag every page as the dispatch's stores would, for the write-back.
	vkCmdFillBuffer(cmd, identity.buffer->write_mask->buffer, 0, VK_WHOLE_SIZE, 1u);
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT |
	                        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
	                        (gfx ? (VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT) : 0u);
	vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, consumer_stages, 0, 1, &barrier, 0, nullptr, 0, nullptr);
	return true;
}

bool PublishPendingStorageToGuestAddress(CommandBuffer* buffer, SubmissionId* dependency)
{
	EXIT_IF(buffer == nullptr || dependency == nullptr);
	const GpuQueueId                         consumer(static_cast<uint32_t>(buffer->GetQueueIndex()));
	std::vector<GpuMemoryStoragePublication> publishable;
	GuestDeviceAddressValidateOverlays(consumer);
	if (GuestDeviceAddressPendingWriteBack(consumer, buffer->DeviceAwaitedSubmissions(), &publishable, dependency))
	{
		return true;
	}
	SubmissionId recording;
	EXIT_IF(!buffer->GetSubmissionId(&recording));
	for (const auto& publication: publishable)
	{
		if (!publication.identity.buffer->guest_in_place)
		{
			// The publication copies the result over guest memory.
			DiscardInPlaceFills(publication.vaddr, publication.size);
		}
		const bool recorded = GuestDeviceAddressRecordPublication(
		    g_render_ctx->GetGraphicCtx(), buffer->RecordOutsideRenderPass(), *publication.identity.buffer, publication.vaddr,
		    publication.size, buffer->SupportsGraphics(), false);
		if (recorded && publication.identity.buffer->guest_in_place)
		{
			GpuMemoryMarkInPlaceStorageOrdered(publication.identity, consumer);
			continue;
		}
		if (recorded && GpuMemoryMarkStorageGuestPublished(publication.identity, recording, nullptr))
		{
			continue;
		}
		// The device may not write the result over guest memory: readers on this queue
		// observe it through an overlay until its write-back.
		if (!recorded)
		{
			if (GuestDeviceAddressRecordOverlay(g_render_ctx->GetGraphicCtx(), buffer->RecordOutsideRenderPass(), recording, publication))
			{
				continue;
			}
		}
		*dependency = publication.dependency;
		return true;
	}
	return false;
}

bool PropagateComputeUniformColorFill(CommandBuffer* buffer, const ComputeUniformBufferFill& fill)
{
	if (!ComputeColorFillUsesGraphicsQueue(buffer)) { return false; }
	const auto& words = fill.words;
	ComputeColorFillIdentity identity {};
	if (!ResolveComputeColorFillIdentity(fill.address, fill.size, &identity, true, ComputeFillAliases::SkipPartial)) { return false; }
	g_compute_color_fills.DiscardOverlaps(identity.address, identity.size);
	g_color_block_heads.DiscardOverlaps(identity.address, identity.size);
	auto images = FindComputeColorFillImages(buffer, identity.address, identity.size);
	for (const auto& object: GpuMemoryFindEqualObjectsForSubmission(buffer, identity.address, identity.size, GpuMemoryObjectType::StorageTexture))
	{
		images.Add(static_cast<StorageTextureVulkanImage*>(object.obj));
	}
	if (!images.IsEmpty()) { return ApplyComputeColorFillImages(buffer, identity, words, images); }
	SubmissionId submission;
	if (!buffer->GetSubmissionId(&submission)) { return false; }
	// content_sequence changes at materialization/writeback, not at every CPU
	// store. Retain an armed exact range observation to reject intervening host
	// writes even when there is no subsequent storage rebind or flush.
	const auto observation = GpuDirtyPageTracker::Instance().BeginRead(identity.address, identity.size);
	return observation.tracked && g_compute_color_fills.Publish(identity, submission, words, observation);
}

bool PublishComputeColorBlockHeads(CommandBuffer* buffer, const ComputeBlockHeadFill& heads)
{
	ComputeColorFillIdentity identity {};
	SubmissionId             submission;
	if (!ComputeColorFillUsesGraphicsQueue(buffer) ||
	    !ResolveComputeColorFillIdentity(heads.address, heads.size, &identity, true, ComputeFillAliases::SkipPartial) ||
	    !buffer->GetSubmissionId(&submission))
	{
		g_color_block_heads.DiscardOverlaps(heads.address, heads.size);
		return false;
	}
	const auto observation = GpuDirtyPageTracker::Instance().BeginRead(identity.address, identity.size);
	const std::array<uint32_t, 4> words {heads.word, heads.word, heads.word, heads.word};
	return observation.tracked && g_color_block_heads.Publish(identity, submission, words, observation);
}

// Moves every aspect of a depth-stencil image to new_layout after all earlier accesses.
static void TransitionDepthStencilImage(VkCommandBuffer vk_buffer, VulkanImage* image, VkImageLayout new_layout)
{
	VkImageMemoryBarrier barrier {};
	barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.srcAccessMask                   = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask                   = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.oldLayout                       = image->layout;
	barrier.newLayout                       = new_layout;
	barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.image                           = image->image;
	barrier.subresourceRange.aspectMask     = DepthFormatAspectMask(image->format);
	barrier.subresourceRange.baseMipLevel   = 0;
	barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;
	vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1,
	                     &barrier);
	image->layout = new_layout;
}

bool PropagateComputeUniformStencilFill(CommandBuffer* buffer, const ComputeUniformBufferFill& fill)
{
	// Every byte of the plane receives the same 8-bit stencil value.
	const uint32_t value = fill.words[0] & 0xffu;
	const bool uniform_bytes = std::all_of(fill.words.begin(), fill.words.end(), [&](uint32_t word) { return word == value * 0x01010101u; });
	if (!uniform_bytes || !ComputeColorFillUsesGraphicsQueue(buffer))
	{
		return false;
	}
	bool cleared = false;
	for (const auto& object:
	     GpuMemoryFindObjectsWithRangeForSubmission(buffer, fill.address, fill.size, GpuMemoryObjectType::DepthStencilBuffer))
	{
		auto* image = static_cast<DepthStencilVulkanImage*>(object.obj);
		// A first use keeps its undefined-contents clear; custom sample
		// locations would have to accompany every layout transition.
		if (image == nullptr || image->image == nullptr || image->stencil_vaddr != fill.address ||
		    image->layout == VK_IMAGE_LAYOUT_UNDEFINED || image->sample_locations_compatible)
		{
			continue;
		}
		auto       vk_buffer      = buffer->RecordOutsideRenderPass();
		const auto restore_layout = image->layout;
		TransitionDepthStencilImage(vk_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		const VkClearDepthStencilValue clear {0.0f, value};
		const VkImageSubresourceRange  range {VK_IMAGE_ASPECT_STENCIL_BIT, 0u, image->mip_levels, 0u, image->array_layers};
		vkCmdClearDepthStencilImage(vk_buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1u, &range);
		TransitionDepthStencilImage(vk_buffer, image, restore_layout);
		cleared = true;
	}
	if (cleared) { GpuMemoryResetPlaneHash(fill.address, fill.size, GpuMemoryObjectType::DepthStencilBuffer); }
	return cleared;
}

bool PropagateComputeUniformDepthFill(CommandBuffer* buffer, const ComputeUniformBufferFill& fill)
{
	// Every 32-bit texel of the plane receives the same float depth. A clear
	// stores only values in [0, 1]; any other value keeps the guest-memory path.
	float value = 0.0f;
	std::memcpy(&value, fill.words.data(), sizeof(value));
	const bool uniform_texels = std::all_of(fill.words.begin(), fill.words.end(), [&](uint32_t word) { return word == fill.words[0]; });
	if (!uniform_texels || !(value >= 0.0f && value <= 1.0f) || !ComputeColorFillUsesGraphicsQueue(buffer))
	{
		return false;
	}
	bool cleared = false;
	for (const auto& object:
	     GpuMemoryFindObjectsWithRangeForSubmission(buffer, fill.address, fill.size, GpuMemoryObjectType::DepthStencilBuffer))
	{
		auto* image = static_cast<DepthStencilVulkanImage*>(object.obj);
		// The same first-use and sample-location limits as the stencil plane.
		if (image == nullptr || image->image == nullptr || image->depth_vaddr != fill.address ||
		    (image->format != VK_FORMAT_D32_SFLOAT && image->format != VK_FORMAT_D32_SFLOAT_S8_UINT) ||
		    image->layout == VK_IMAGE_LAYOUT_UNDEFINED || image->sample_locations_compatible)
		{
			continue;
		}
		auto       vk_buffer      = buffer->RecordOutsideRenderPass();
		const auto restore_layout = image->layout;
		TransitionDepthStencilImage(vk_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		const VkClearDepthStencilValue clear {value, 0u};
		const VkImageSubresourceRange  range {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, image->mip_levels, 0u, image->array_layers};
		vkCmdClearDepthStencilImage(vk_buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1u, &range);
		TransitionDepthStencilImage(vk_buffer, image, restore_layout);
		image->content_stamp = VulkanImageNextStamp();
		cleared = true;
	}
	if (cleared) { GpuMemoryResetPlaneHash(fill.address, fill.size, GpuMemoryObjectType::DepthStencilBuffer); }
	return cleared;
}

// The stamp of a slice array layer read from guest memory instead of copied from a slice image.
static constexpr uint64_t kSliceArrayGuestLayer = UINT64_MAX;

// Classifies who holds the current bytes of a depth layer that no slice image renders, under the contract the
// guest-memory depth sample path applies to a whole surface: physically mapped, and every overlapping object
// still holds the guest bytes.
static GpuMemoryDepthD16Source GuestDepthLayerSource(uint64_t addr, uint64_t size)
{
	Kernel::Memory::KernelMappedRange mapped {};
	if (!Kernel::Memory::KernelQueryMappedRange(addr, size, &mapped) || mapped.kind != Kernel::Memory::KernelMappedRangeKind::Physical)
	{
		return GpuMemoryDepthD16Source::Unsupported;
	}
	uint64_t                 query_addr = addr;
	uint64_t                 query_size = size;
	GpuMemoryOverlapSnapshot overlaps {};
	if (!GpuMemoryQueryOverlaps(&query_addr, &query_size, 1, &overlaps))
	{
		return GpuMemoryDepthD16Source::Unsupported;
	}
	bool has_texture_parent = false;
	for (uint32_t entry = 0; entry < overlaps.entry_count; entry++)
	{
		has_texture_parent |= overlaps.entries[entry].type == GpuMemoryObjectType::Texture;
	}
	GpuMemoryRangeProvenance provenance {};
	if (has_texture_parent && !GpuMemoryQueryRangeProvenance(addr, size, &provenance))
	{
		return GpuMemoryDepthD16Source::Unsupported;
	}
	return GpuMemoryClassifyDepthD16Source(overlaps, has_texture_parent ? &provenance : nullptr);
}

// Records the detiled guest bytes of depth layer `layer` (at addr) into the array, which is in TRANSFER_DST_OPTIMAL.
// The first read registers the range with the dirty-page tracker, as GPU memory objects do, so the layer is read
// again only after a CPU write; a read the tracker cannot vouch for is repeated at the next bind.
static void UploadGuestDepthLayer(CommandBuffer* buffer, VkCommandBuffer vk_buffer, DepthSliceArray* slice_array, uint32_t layer,
                                  uint64_t addr, uint64_t size, uint32_t fmt, uint32_t pitch)
{
	auto*          array   = slice_array->image;
	const uint32_t width   = array->extent.width;
	const uint32_t height  = array->extent.height;
	const uint32_t bytes   = State::Gen5DepthSampleBytesPerElement(fmt);
	const bool     depth16 = array->format == VK_FORMAT_D16_UNORM || array->format == VK_FORMAT_D16_UNORM_S8_UINT;
	if (bytes != (depth16 ? 2u : 4u) || State::Gen5DepthSampleLayerBytes(fmt, pitch, height) != size)
	{
		EXIT("depth array layer %u at 0x%012" PRIx64 " cannot be read from guest memory: format=%u/%u pitch=%u size=0x%" PRIx64
		     " extent=%ux%u\n",
		     layer, addr, fmt, static_cast<uint32_t>(array->format), pitch, size, width, height);
	}
	auto& state   = slice_array->layers[layer];
	auto& tracker = GpuDirtyPageTracker::Instance();
	EXIT_IF(state.guest_size != 0u && (state.guest_addr != addr || state.guest_size != size));
	if (state.guest_size == 0u && tracker.RegisterRange(addr, size))
	{
		state.guest_addr = addr;
		state.guest_size = size;
	}
	const auto           observation = tracker.BeginRead(addr, size);
	std::vector<uint8_t> linear(static_cast<size_t>(width) * height * bytes);
	TileConvertDepth64KBToLinear(linear.data(), reinterpret_cast<const void*>(addr), width, height, pitch, bytes, layer);
	auto*             upload = buffer->UploadRecordingBuffer(linear.data(), linear.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
	VkBufferImageCopy region {};
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, layer, 1u};
	region.imageExtent      = {width, height, 1u};
	vkCmdCopyBufferToImage(vk_buffer, upload->buffer, array->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
	state.guest_generation = observation.generation;
	state.stamp            = observation.tracked && tracker.ReadObservationIsStable(addr, size, observation) ? kSliceArrayGuestLayer : 0u;
}

// The copies that rebuild a depth layer from the depth images whose planes hold its bytes, and a digest of what
// those images held when planned. `guest_blocks` is set when some blocks lie in no image's plane: those hold
// what guest memory holds.
struct DepthLayerBlockCopies
{
	std::vector<std::pair<DepthStencilVulkanImage*, std::vector<VkImageCopy>>> sources;
	uint64_t                                                                   digest       = 0;
	std::vector<std::pair<uint64_t, uint64_t>>                                 guest_blocks; // merged [addr, end) ranges
};

static uint64_t MixDepthLayerDigest(uint64_t digest, uint64_t value)
{
	value ^= value >> 33u;
	value *= 0xff51afd7ed558ccdull;
	value ^= value >> 33u;
	return (digest ^ value) * 0x9e3779b97f4a7c15ull + 1u;
}

// Plans depth layer `layer` (at addr, size bytes, pitch in elements) of a 64 KiB tiled view as the memory the
// guest reads there: each 64 KiB block of the layer is a block of one image's depth plane, the bytes that image's
// slice wrote, so the layer's samples are that block's samples translated by the XOR of the two slice patterns.
// A block the view reads that lies in no image's plane is left to the guest bytes (`guest_blocks`).
// Plans the copies only when the layer's sources changed since `stamp`; otherwise returns the digest alone.
static DepthLayerBlockCopies PlanDepthLayerFromImages(const DepthStencilVulkanImage* array, uint32_t layer, uint64_t addr, uint64_t size,
                                                      uint32_t pitch, uint32_t bytes, const Vector<DepthStencilVulkanImage*>& images,
                                                      uint64_t stamp)
{
	static constexpr uint32_t k_block_bytes  = 65536u;
	static constexpr uint32_t k_block_height = 128u;
	const uint32_t            block_width    = k_block_bytes / bytes / k_block_height;
	const uint32_t            width          = array->extent.width;
	const uint32_t            height         = array->extent.height;
	if ((addr % k_block_bytes) != 0u || (size % k_block_bytes) != 0u || pitch == 0u || (pitch % block_width) != 0u)
	{
		EXIT("depth array layer %u at 0x%012" PRIx64 " is not whole 64 KiB blocks: size=0x%" PRIx64 " pitch=%u\n", layer, addr, size, pitch);
	}
	struct BlockSource
	{
		uint32_t                 dst_x;
		uint32_t                 dst_y;
		DepthStencilVulkanImage* source;
		uint32_t                 source_x;
		uint32_t                 source_y;
	};
	std::vector<BlockSource> blocks;
	DepthLayerBlockCopies    plan;
	const uint32_t           blocks_x = pitch / block_width;
	for (uint64_t block = 0; block < size / k_block_bytes; block++)
	{
		const uint32_t dst_x = static_cast<uint32_t>(block % blocks_x) * block_width;
		const uint32_t dst_y = static_cast<uint32_t>(block / blocks_x) * k_block_height;
		if (dst_x >= width || dst_y >= height)
		{
			continue;
		}
		const uint64_t block_addr = addr + block * k_block_bytes;
		DepthStencilVulkanImage* source   = nullptr;
		uint32_t                 source_x = 0;
		uint32_t                 source_y = 0;
		for (auto* image: images)
		{
			const auto     guest        = image->GetGuestExtent();
			const uint32_t image_pitch  = TileAlign64KBPitch(guest.width, bytes);
			const uint64_t image_blocks = static_cast<uint64_t>(image_pitch / block_width) * ((guest.height + k_block_height - 1u) / k_block_height);
			if (image->depth_vaddr == 0u || (image->depth_vaddr % k_block_bytes) != 0u || block_addr < image->depth_vaddr ||
			    block_addr >= image->depth_vaddr + image_blocks * k_block_bytes)
			{
				continue;
			}
			if (source != nullptr && source != image)
			{
				EXIT("depth array layer %u at 0x%012" PRIx64 " has multiple depth images for block 0x%012" PRIx64 "\n", layer, addr,
				     block_addr);
			}
			const uint64_t index = (block_addr - image->depth_vaddr) / k_block_bytes;
			source               = image;
			source_x             = static_cast<uint32_t>(index % (image_pitch / block_width)) * block_width;
			source_y             = static_cast<uint32_t>(index / (image_pitch / block_width)) * k_block_height;
		}
		if (source == nullptr)
		{
			if (!plan.guest_blocks.empty() && plan.guest_blocks.back().second == block_addr)
			{
				plan.guest_blocks.back().second += k_block_bytes;
			} else
			{
				plan.guest_blocks.emplace_back(block_addr, block_addr + k_block_bytes);
			}
			continue;
		}
		const auto source_extent = source->GetGuestExtent();
		if (source->format != array->format || source->samples != VK_SAMPLE_COUNT_1_BIT || source->layout == VK_IMAGE_LAYOUT_UNDEFINED ||
		    source->extent.width != source_extent.width || source->extent.height != source_extent.height)
		{
			EXIT("depth array layer %u at 0x%012" PRIx64 " cannot be read from a %ux%u depth image: format=%u/%u samples=%u layout=%u\n",
			     layer, addr, source->extent.width, source->extent.height, static_cast<uint32_t>(source->format),
			     static_cast<uint32_t>(array->format), static_cast<uint32_t>(source->samples), static_cast<uint32_t>(source->layout));
		}
		auto entry = std::find_if(plan.sources.begin(), plan.sources.end(), [source](const auto& e) { return e.first == source; });
		if (entry == plan.sources.end())
		{
			plan.digest = MixDepthLayerDigest(MixDepthLayerDigest(MixDepthLayerDigest(plan.digest, reinterpret_cast<uintptr_t>(source)),
			                                                      source->content_stamp),
			                                  source->depth_slice);
			plan.sources.emplace_back(source, std::vector<VkImageCopy> {});
		}
		blocks.push_back({dst_x, dst_y, source, source_x, source_y});
	}
	// Zero and the guest-layer marker never name assembled content.
	if (plan.digest == 0u || plan.digest == kSliceArrayGuestLayer)
	{
		plan.digest = 1u;
	}
	if (plan.digest == stamp)
	{
		return plan;
	}
	for (const auto& [dst_x, dst_y, source, source_x, source_y]: blocks)
	{
		const auto source_extent = source->GetGuestExtent();
		auto       entry = std::find_if(plan.sources.begin(), plan.sources.end(), [source = source](const auto& e) { return e.first == source; });
		auto*      copies = &entry->second;
		uint32_t dx = 0;
		uint32_t dy = 0;
		TileGetDepth64KBSliceShift(bytes, source->depth_slice, layer, &dx, &dy);
		// XOR by dx keeps runs aligned to its lowest set bit contiguous, so each run is one copy.
		const uint32_t run_width  = dx == 0u ? block_width : (dx & (~dx + 1u));
		const uint32_t run_height = dy == 0u ? k_block_height : (dy & (~dy + 1u));
		for (uint32_t y = 0; y < k_block_height; y += run_height)
		{
			for (uint32_t x = 0; x < block_width; x += run_width)
			{
				const uint32_t from_x = source_x + (x ^ dx);
				const uint32_t from_y = source_y + (y ^ dy);
				if (dst_x + x >= width || dst_y + y >= height || from_x >= source_extent.width || from_y >= source_extent.height)
				{
					continue;
				}
				VkImageCopy region {};
				region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
				region.srcOffset      = {static_cast<int32_t>(from_x), static_cast<int32_t>(from_y), 0};
				region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, layer, 1u};
				region.dstOffset      = {static_cast<int32_t>(dst_x + x), static_cast<int32_t>(dst_y + y), 0};
				region.extent         = {std::min({run_width, width - dst_x - x, source_extent.width - from_x}),
				                         std::min({run_height, height - dst_y - y, source_extent.height - from_y}), 1u};
				copies->push_back(region);
			}
		}
	}
	return plan;
}

static bool DepthSliceArrayReadHolds(const DepthSliceArray& slice_array, uint64_t addr, uint64_t slice_size, uint32_t fmt, uint32_t pitch,
                                     bool plain_guest_depth, const SubmissionId& submission, uint64_t graph_generation, uint64_t frame)
{
	const auto& read = slice_array.last_read;
	if (!read.valid || read.addr != addr || read.slice_size != slice_size || read.fmt != fmt || read.pitch != pitch ||
	    read.plain_guest_depth != plain_guest_depth || read.submission != submission || read.graph_generation != graph_generation ||
	    read.frame != frame || read.layer_stamps.size() != slice_array.layers.size())
	{
		return false;
	}
	for (size_t layer = 0; layer < read.layer_stamps.size(); layer++)
	{
		if (read.layer_stamps[layer] != slice_array.layers[layer].stamp)
		{
			return false;
		}
	}
	return std::all_of(read.sources.begin(), read.sources.end(), [](const DepthSliceArrayRead::Source& source)
	                   { return source.image->content_stamp == source.content_stamp && source.image->depth_slice == source.depth_slice; });
}

VulkanImage* GraphicsRenderDepthSliceArray(CommandBuffer* buffer, DepthStencilVulkanImage* first, uint64_t addr, uint64_t slice_size,
                                           uint32_t width, uint32_t height, uint32_t layers, uint32_t fmt, uint32_t pitch,
                                           bool plain_guest_depth)
{
	EXIT_IF(buffer == nullptr || first == nullptr || slice_size == 0u);
	auto* slice_array = DepthStencilBufferGetSliceArray(g_render_ctx->GetGraphicCtx(), first, width, height, slice_size, layers);
	auto* array       = slice_array->image;
	if (slice_array->store_pending)
	{
		EXIT("a draw samples the depth slices its own layered pass renders: addr=0x%012" PRIx64 " layers=%u\n", addr, layers);
	}
	const uint64_t graph_generation = GpuMemoryObjectGraphGeneration();
	const uint64_t frame            = GpuMemoryCurrentFrame();
	SubmissionId   submission;
	const bool     has_submission = buffer->GetSubmissionId(&submission);
	auto&          last_read      = slice_array->last_read;
	if (has_submission &&
	    DepthSliceArrayReadHolds(*slice_array, addr, slice_size, fmt, pitch, plain_guest_depth, submission, graph_generation, frame))
	{
		return array;
	}
	last_read.valid = false;
	last_read.sources.clear();
	// A layer read from guest memory depends on page state the read does not cover.
	bool            from_images = has_submission;
	VkCommandBuffer vk_buffer = nullptr;
	const auto      record    = [&]()
	{
		if (vk_buffer == nullptr)
		{
			vk_buffer = buffer->RecordOutsideRenderPass();
			TransitionDepthStencilImage(vk_buffer, array, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		}
	};
	const auto copy_from = [&](DepthStencilVulkanImage* source, const VkImageCopy* regions, uint32_t count)
	{
		const auto source_layout = source->layout;
		TransitionDepthStencilImage(vk_buffer, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		vkCmdCopyImage(vk_buffer, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, array->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		               count, regions);
		TransitionDepthStencilImage(vk_buffer, source, source_layout);
	};
	for (uint32_t layer = 0; layer < layers; layer++)
	{
		const uint64_t slice_addr = addr + layer * slice_size;
		const auto     found      = FindDepthStencil(buffer, slice_addr, slice_size, true);
		auto*          slice      = found.IsEmpty() ? nullptr : found.At(0);
		auto&          state      = slice_array->layers[layer];
		if (slice != nullptr && slice->layout == VK_IMAGE_LAYOUT_UNDEFINED)
		{
			EXIT("depth array layer %u at 0x%012" PRIx64 " has an unrendered depth slice\n", layer, slice_addr);
		}
		if (slice == nullptr)
		{
			// The layer's memory holds what the depth images over it wrote there; when none lies over it, it holds
			// what guest memory holds, as an unrendered depth surface sampled alone does.
			auto images = FindDepthStencil(buffer, slice_addr, slice_size, false);
			if (images.IsEmpty() && plain_guest_depth)
			{
				// This lookup records uses of objects of every type, which the read record does not cover.
				from_images = false;
				EXIT_IF(!has_submission);
				const auto objects = GpuMemoryFindIntersectingObjectsForSubmission(submission, slice_addr, slice_size);
				bool depth_only = !objects.IsEmpty();
				for (const auto& object: objects)
				{
					depth_only = depth_only && object.type == GpuMemoryObjectType::DepthStencilBuffer && object.obj != nullptr;
				}
				if (depth_only)
				{
					for (const auto& object: objects)
					{
						images.Add(static_cast<DepthStencilVulkanImage*>(object.obj));
					}
				}
			}
			if (!images.IsEmpty())
			{
				if (!plain_guest_depth)
				{
					EXIT("depth array layer %u at 0x%012" PRIx64 " lies in another depth image but the view is not plain 64 KiB depth\n",
					     layer, slice_addr);
				}
				const uint32_t bytes = State::Gen5DepthSampleBytesPerElement(fmt);
				auto plan = PlanDepthLayerFromImages(array, layer, slice_addr, slice_size, pitch, bytes, images, state.stamp);
				// The layer lookup takes images inside or around the layer; one that crosses the layer's edge also wrote
				// the blocks it overlaps, so the images over the blocks left to guest memory join the sources.
				bool crossing = false;
				for (const auto& [begin, end]: plan.guest_blocks)
				{
					for (auto* image: FindDepthStencil(buffer, begin, end - begin, false))
					{
						if (images.IndexValid(images.Find(image))) { continue; }
						images.Add(image);
						crossing = true;
					}
				}
				if (crossing)
				{
					plan = PlanDepthLayerFromImages(array, layer, slice_addr, slice_size, pitch, bytes, images, state.stamp);
				}
				from_images = from_images && plan.guest_blocks.empty();
				for (const auto& [source, regions]: plan.sources)
				{
					last_read.sources.push_back({source, source->content_stamp, source->depth_slice});
				}
				// The blocks outside every image hold guest memory, so only they must be guest-owned.
				for (const auto& [begin, end]: plan.guest_blocks)
				{
					const auto source = GuestDepthLayerSource(begin, end - begin);
					if (source != GpuMemoryDepthD16Source::Guest)
					{
						EXIT("depth array layer %u at 0x%012" PRIx64 " lies partly outside depth images and blocks 0x%012" PRIx64
						     "-0x%012" PRIx64 " have no guest bytes: source=%u\n",
						     layer, slice_addr, begin, end, static_cast<uint32_t>(source));
					}
				}
				// The digest covers the images; blocks outside them also need the guest bytes unchanged since the read.
				if (state.stamp == plan.digest &&
				    (plan.guest_blocks.empty() || GpuDirtyPageTracker::Instance().ReadObservationIsStable(
				                                      slice_addr, slice_size, GpuDirtyReadObservation {state.guest_generation, true})))
				{
					continue;
				}
				record();
				bool guest_read_stable = true;
				if (!plan.guest_blocks.empty())
				{
					// Upload the layer's guest bytes, then copy the images' blocks over them.
					UploadGuestDepthLayer(buffer, vk_buffer, slice_array, layer, slice_addr, slice_size, fmt, pitch);
					guest_read_stable = state.stamp == kSliceArrayGuestLayer;
					VkMemoryBarrier barrier {};
					barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
					barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					vkCmdPipelineBarrier(vk_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0,
					                     nullptr);
				}
				for (const auto& [source, regions]: plan.sources)
				{
					if (!regions.empty())
					{
						copy_from(source, regions.data(), static_cast<uint32_t>(regions.size()));
					}
				}
				state.stamp = guest_read_stable ? plan.digest : 0u;
				continue;
			}
			from_images       = false;
			const auto source = plain_guest_depth ? GuestDepthLayerSource(slice_addr, slice_size) : GpuMemoryDepthD16Source::Unsupported;
			if (source != GpuMemoryDepthD16Source::Guest)
			{
				EXIT("depth array layer %u at 0x%012" PRIx64 " has no depth slice and no guest bytes: plain=%u source=%u\n", layer,
				     slice_addr, plain_guest_depth ? 1u : 0u, static_cast<uint32_t>(source));
			}
			const GpuDirtyReadObservation last_read {state.guest_generation, true};
			if (state.stamp == kSliceArrayGuestLayer &&
			    GpuDirtyPageTracker::Instance().ReadObservationIsStable(slice_addr, slice_size, last_read))
			{
				continue;
			}
			record();
			UploadGuestDepthLayer(buffer, vk_buffer, slice_array, layer, slice_addr, slice_size, fmt, pitch);
			continue;
		}
		if (slice->format != array->format || slice->extent.width != array->extent.width || slice->extent.height != array->extent.height ||
		    slice->samples != VK_SAMPLE_COUNT_1_BIT || slice->sample_locations_compatible)
		{
			EXIT("depth array layer %u at 0x%012" PRIx64 " does not match layer 0: format=%u/%u extent=%ux%u/%ux%u samples=%u\n", layer,
			     slice_addr, static_cast<uint32_t>(slice->format), static_cast<uint32_t>(array->format), slice->extent.width,
			     slice->extent.height, array->extent.width, array->extent.height, static_cast<uint32_t>(slice->samples));
		}
		last_read.sources.push_back({slice, slice->content_stamp, slice->depth_slice});
		if (state.stamp == slice->content_stamp)
		{
			continue;
		}
		record();
		VkImageCopy region {};
		region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
		region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, layer, 1u};
		region.extent         = {array->extent.width, array->extent.height, 1u};
		copy_from(slice, &region, 1u);
		state.stamp = slice->content_stamp;
	}
	if (vk_buffer != nullptr)
	{
		TransitionDepthStencilImage(vk_buffer, array, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
	}
	if (from_images)
	{
		last_read.addr              = addr;
		last_read.slice_size        = slice_size;
		last_read.fmt               = fmt;
		last_read.pitch             = pitch;
		last_read.plain_guest_depth = plain_guest_depth;
		last_read.submission        = submission;
		last_read.graph_generation  = graph_generation;
		last_read.frame             = frame;
		last_read.layer_stamps.clear();
		for (const auto& state: slice_array->layers)
		{
			last_read.layer_stamps.push_back(state.stamp);
		}
		last_read.valid = true;
	}
	return array;
}

void GraphicsRenderStoreLayeredDepth(VkCommandBuffer vk_buffer, DepthSliceArray* slice_array,
                                     const std::vector<DepthStencilVulkanImage*>& slices)
{
	EXIT_IF(vk_buffer == nullptr || slice_array == nullptr || slices.size() != slice_array->layers.size());
	auto* array = slice_array->image;
	TransitionDepthStencilImage(vk_buffer, array, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
	for (uint32_t layer = 0; layer < slices.size(); layer++)
	{
		auto*      slice  = slices[layer];
		const auto layout = slice->layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : slice->layout;
		TransitionDepthStencilImage(vk_buffer, slice, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VkImageCopy region {};
		region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, layer, 1u};
		region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
		region.extent         = {array->extent.width, array->extent.height, 1u};
		vkCmdCopyImage(vk_buffer, array->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slice->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u,
		               &region);
		TransitionDepthStencilImage(vk_buffer, slice, layout);
		slice->content_stamp               = VulkanImageNextStamp();
		slice_array->layers[layer].stamp = slice->content_stamp;
	}
	// Samplers of the array expect this layout, and its layers now match the slices.
	TransitionDepthStencilImage(vk_buffer, array, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
	slice_array->store_pending = false;
}

// A draw that exports a render-target index renders the slices of its depth view in one pass, through the slice
// array of its first slice: the slices' contents go into the array before the pass and come back when it ends, so the
// slice images stay what every other bind and sampler reads. Draws that continue the pass render into the array as is.
static void BindLayeredDepth(uint64_t submit_id, CommandBuffer* buffer, RenderDepthInfo* r, const DepthStencilBufferObject& info)
{
	auto* ctx = g_render_ctx->GetGraphicCtx();
	EXIT_IF(r->vulkan_buffer == nullptr || r->vaddr_num != 1);
	std::vector<DepthStencilVulkanImage*> slices(r->layers);
	for (uint32_t layer = 0; layer < r->layers; layer++)
	{
		uint64_t vaddr = r->depth_buffer_vaddr + layer * r->depth_buffer_size;
		uint64_t size  = r->depth_buffer_size;
		auto*    slice = layer == 0u ? r->vulkan_buffer
		                             : static_cast<DepthStencilVulkanImage*>(GpuMemoryCreateObject(submit_id, ctx, buffer, &vaddr, &size, 1, info));
		if (slice == nullptr || slice->format != r->vulkan_buffer->format || slice->extent.width != r->vulkan_buffer->extent.width ||
		    slice->extent.height != r->vulkan_buffer->extent.height)
		{
			EXIT("layered depth slice %u at 0x%012" PRIx64 " has no image matching slice 0\n", layer, vaddr);
		}
		slice->depth_slice   = r->slice_start + layer;
		slice->depth_vaddr   = vaddr;
		slice->stencil_vaddr = 0u;
		slices[layer]        = slice;
	}
	auto* slice_array = DepthStencilBufferGetSliceArray(ctx, slices[0], slices[0]->extent.width, slices[0]->extent.height,
	                                                    r->depth_buffer_size, r->layers);
	auto* array       = slice_array->image;
	r->vulkan_buffer  = array;
	if (slice_array->store_pending)
	{
		return;
	}
	// Closes any other open pass first, so the store below runs at the end of this one.
	auto* vk_buffer = buffer->RecordOutsideRenderPass();
	TransitionDepthStencilImage(vk_buffer, array, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	for (uint32_t layer = 0; layer < r->layers; layer++)
	{
		auto* slice = slices[layer];
		auto& state = slice_array->layers[layer];
		if (slice->layout == VK_IMAGE_LAYOUT_UNDEFINED)
		{
			// An unused depth image starts cleared to DB_DEPTH_CLEAR (ResolveDepthAttachmentLoadOps).
			const VkClearDepthStencilValue clear {r->depth_clear_value, 0u};
			const VkImageSubresourceRange  range {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, layer, 1u};
			vkCmdClearDepthStencilImage(vk_buffer, array->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1u, &range);
			continue;
		}
		if (state.stamp == slice->content_stamp)
		{
			continue;
		}
		const auto source_layout = slice->layout;
		TransitionDepthStencilImage(vk_buffer, slice, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		VkImageCopy region {};
		region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 0u, 1u};
		region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, layer, 1u};
		region.extent         = {array->extent.width, array->extent.height, 1u};
		vkCmdCopyImage(vk_buffer, slice->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, array->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u,
		               &region);
		TransitionDepthStencilImage(vk_buffer, slice, source_layout);
		state.stamp = slice->content_stamp;
	}
	TransitionDepthStencilImage(vk_buffer, array, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
	slice_array->store_pending = true;
	buffer->DeferLayeredDepthStore(slice_array, std::move(slices));
}

void InitializeReadOnlyDepthFirstUse(CommandBuffer* buffer, const RenderDepthInfo& depth)
{
	auto* image = depth.vulkan_buffer;
	if (image == nullptr || image->image == nullptr || image->layout != VK_IMAGE_LAYOUT_UNDEFINED)
	{
		return;
	}
	// Custom sample locations would have to accompany every layout transition.
	if (image->sample_locations_compatible)
	{
		EXIT("read-only first use of a depth image with custom sample locations\n");
	}
	// The same contents a writable first use gets from its CLEAR load op.
	auto vk_buffer = buffer->RecordOutsideRenderPass();
	TransitionDepthStencilImage(vk_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	const VkClearDepthStencilValue clear {depth.depth_clear_value, depth.stencil_clear_value};
	const VkImageSubresourceRange  range {DepthFormatAspectMask(image->format), 0u, image->mip_levels, 0u, image->array_layers};
	vkCmdClearDepthStencilImage(vk_buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1u, &range);
	TransitionDepthStencilImage(vk_buffer, image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
}

bool PublishComputeColorMetaClear(CommandBuffer* buffer, const ComputeUniformBufferFill& fill)
{
	// Any other fill of the metadata, including the uncompressed key, ends a pending clear.
	g_color_meta_clears.DiscardOverlaps(fill.address, fill.size);
	ColorDccClearCode code {};
	ComputeColorFillIdentity identity {};
	SubmissionId submission;
	if (!ColorDccClearCodeFromFill(fill.words, &code) || !ComputeColorFillUsesGraphicsQueue(buffer) ||
	    !ResolveComputeColorFillIdentity(fill.address, fill.size, &identity, true, ComputeFillAliases::ExactOnly) ||
	    !buffer->GetSubmissionId(&submission))
	{
		return false;
	}
	const auto observation = GpuDirtyPageTracker::Instance().BeginRead(identity.address, identity.size);
	return observation.tracked && g_color_meta_clears.Publish(identity, submission, fill.words, observation);
}

// Removes the pending fill that starts at meta_address and returns it when the
// same storage incarnation still holds it unchanged.
static bool TakeColorMetaClear(CommandBuffer* buffer, uint64_t meta_address, ComputeColorFillIdentity* identity,
                               ComputeColorFillEvent* event)
{
	const auto* pending = g_color_meta_clears.FindAt(meta_address);
	if (pending == nullptr) { return false; }
	const uint64_t address = pending->identity.address;
	const uint64_t size    = pending->identity.size;
	SubmissionId submission;
	if (!ResolveComputeColorFillIdentity(address, size, identity, false, ComputeFillAliases::ExactOnly) ||
	    !buffer->GetSubmissionId(&submission))
	{
		g_color_meta_clears.DiscardOverlaps(address, size);
		return false;
	}
	return g_color_meta_clears.Consume(*identity, submission, event) &&
	       GpuDirtyPageTracker::Instance().ReadObservationIsStable(address, size, event->cpu_observation);
}

// The pending clear of the metadata plane at dcc_address when it rewrote every
// key of the width x height surface.
static bool TakeColorDccClear(CommandBuffer* buffer, uint64_t dcc_address, uint32_t width, uint32_t height, uint32_t bytes_per_element,
                              ColorDccClearCode* code)
{
	ComputeColorFillIdentity identity {};
	ComputeColorFillEvent    event {};
	return TakeColorMetaClear(buffer, dcc_address, &identity, &event) &&
	       ColorDccFillCoversSurface(identity.address, identity.size, dcc_address, width, height, bytes_per_element) &&
	       ColorDccClearCodeFromFill(event.words, code);
}

// Channel count of the host formats whose DCC clear values are decoded.
static uint32_t ColorDccClearChannels(VkFormat format)
{
	switch (format)
	{
		case VK_FORMAT_R8_UNORM: return 1u;
		case VK_FORMAT_R8G8_UNORM: return 2u;
		case VK_FORMAT_R16_UNORM: return 1u;
		case VK_FORMAT_R16G16_UNORM: return 2u;
		case VK_FORMAT_R16G16B16A16_UNORM: return 4u;
		case VK_FORMAT_R16_SFLOAT: return 1u;
		case VK_FORMAT_R16G16_SFLOAT: return 2u;
		case VK_FORMAT_R16G16B16A16_SFLOAT: return 4u;
		case VK_FORMAT_R32_SFLOAT: return 1u;
		case VK_FORMAT_R32G32_SFLOAT: return 2u;
		case VK_FORMAT_R32G32B32A32_SFLOAT: return 4u;
		case VK_FORMAT_R5G6B5_UNORM_PACK16:
		case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
		case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
		case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
		case VK_FORMAT_R8G8B8A8_UNORM:
		case VK_FORMAT_R8G8B8A8_SRGB:
		case VK_FORMAT_B8G8R8A8_UNORM:
		case VK_FORMAT_B8G8R8A8_SRGB: return 4u;
		default: return 0u;
	}
}

static bool DecodeColorDccClear(ColorDccClearCode code, bool alpha_on_msb, VkFormat format, VkClearColorValue* clear)
{
	std::array<float, 4> rgba {};
	if (!ColorDccClearValue(code, alpha_on_msb, ColorDccClearChannels(format), &rgba)) { return false; }
	*clear = {};
	for (uint32_t channel = 0; channel < 4u; ++channel) { clear->float32[channel] = rgba[channel]; }
	return true;
}

// The target's clear words become its contents in the images of its own format.
static void ClearColorAttachmentToWords(CommandBuffer* buffer, const RenderColorAttachmentInfo& attachment)
{
	const auto target_format = static_cast<VkFormat>(VulkanResolveRenderTextureFormat(attachment.render_texture_format));
	(void)ClearColorImageAliases(buffer, attachment.base_addr, attachment.size,
	                             FindComputeColorFillImages(buffer, attachment.base_addr, attachment.size),
	                             [&](VkFormat format, VkClearColorValue* clear)
	                             {
		                             if (format != target_format || ColorDccClearChannels(format) == 0u)
		                             {
			                             return false;
		                             }
		                             *clear = DecodeGuestColorClearWords(attachment.clear_word0, attachment.clear_word1, format);
		                             return true;
	                             });
}

// Under the single-element key every 256-byte block reads as its first element.
// When one word was stored at every block head of a 4-byte-element target, that
// word is every texel.
static void ConsumeColorBlockHeads(CommandBuffer* buffer, const RenderColorAttachmentInfo& attachment)
{
	ComputeColorFillIdentity identity {};
	ComputeColorFillEvent    event {};
	SubmissionId             submission;
	if (g_color_block_heads.Empty() || attachment.bytes_per_element != 4u ||
	    !ResolveComputeColorFillIdentity(attachment.base_addr, attachment.size, &identity, false, ComputeFillAliases::SkipPartial) ||
	    !buffer->GetSubmissionId(&submission) || !g_color_block_heads.Consume(identity, submission, &event) ||
	    !GpuDirtyPageTracker::Instance().ReadObservationIsStable(identity.address, identity.size, event.cpu_observation))
	{
		return;
	}
	(void)ClearColorImageAliases(buffer, identity.address, identity.size,
	                             FindComputeColorFillImages(buffer, identity.address, identity.size),
	                             [&](VkFormat format, VkClearColorValue* clear)
	                             { return GuestUniformFillTexelBytes(format) == 4u && DecodeGuestUniformFillTexel(event.words, format, clear); });
}

// A render target bound with DCC reads its pending metadata clear: the clear
// key, or for the register key the target's clear words, becomes its contents.
static void ConsumeColorDccClear(CommandBuffer* buffer, const RenderColorAttachmentInfo& attachment)
{
	ColorDccClearCode code {};
	if (g_color_meta_clears.Empty() || attachment.dcc_addr == 0u ||
	    !TakeColorDccClear(buffer, attachment.dcc_addr, attachment.width, attachment.height, attachment.bytes_per_element, &code))
	{
		return;
	}
	if (code == ColorDccClearCode::Register)
	{
		ClearColorAttachmentToWords(buffer, attachment);
		return;
	}
	if (code == ColorDccClearCode::Single)
	{
		ConsumeColorBlockHeads(buffer, attachment);
		return;
	}
	(void)ClearColorImageAliases(
	    buffer, attachment.base_addr, attachment.size, FindComputeColorFillImages(buffer, attachment.base_addr, attachment.size),
	    [&](VkFormat format, VkClearColorValue* clear) { return DecodeColorDccClear(code, attachment.dcc_alpha_on_msb, format, clear); });
}

// A fast-clear target bound with a pending CMASK clear reads its clear words
// in every tile, so they become its contents.
static void ConsumeColorCmaskClear(CommandBuffer* buffer, const RenderColorAttachmentInfo& attachment)
{
	ComputeColorFillIdentity identity {};
	ComputeColorFillEvent    event {};
	if (g_color_meta_clears.Empty() || attachment.cmask_addr == 0u ||
	    !TakeColorMetaClear(buffer, attachment.cmask_addr, &identity, &event) ||
	    !ColorCmaskFillClearsSurface(event.words, identity.address, identity.size, attachment.cmask_addr, attachment.width,
	                                 attachment.height))
	{
		return;
	}
	ClearColorAttachmentToWords(buffer, attachment);
}

// The first shader access to an image, read or write, follows its pending
// metadata clear, so the clear becomes the image contents before the access.
// A clear the image cannot represent is dropped so it never lands over later writes.
void ConsumeImageColorDccClear(CommandBuffer* buffer, const ColorDccImage& image)
{
	ColorDccClearCode code {};
	// The texture unit decodes the clear keys but not the register key.
	if (g_color_meta_clears.Empty() || image.dcc_addr == 0u ||
	    !TakeColorDccClear(buffer, image.dcc_addr, image.width, image.height, image.bytes_per_element, &code) || !image.single_surface ||
	    code == ColorDccClearCode::Register)
	{
		return;
	}
	(void)ClearColorImageAliases(buffer, image.address, image.size, FindComputeColorFillImages(buffer, image.address, image.size),
	                             [&](VkFormat format, VkClearColorValue* clear)
	                             { return DecodeColorDccClear(code, image.alpha_on_msb, format, clear); });
}

static void ConsumeComputeColorFill(CommandBuffer* buffer, uint64_t address, uint64_t size)
{
	if (g_compute_color_fills.Empty()) { return; }
	ComputeColorFillIdentity identity {};
	SubmissionId submission;
	if (!ResolveComputeColorFillIdentity(address, size, &identity, false, ComputeFillAliases::SkipPartial) ||
	    !buffer->GetSubmissionId(&submission))
	{
		g_compute_color_fills.DiscardOverlaps(address, size);
		g_color_block_heads.DiscardOverlaps(address, size);
		return;
	}
	ComputeColorFillEvent event {};
	if (g_compute_color_fills.Consume(identity, submission, &event) &&
	    GpuDirtyPageTracker::Instance().ReadObservationIsStable(address, size, event.cpu_observation))
	{
		(void)ApplyComputeColorFillImages(buffer, identity, event.words, FindComputeColorFillImages(buffer, address, size));
	}
}


// barriers, describe/materialize color/depth, resolution cohort

static bool ResolveDepthMetaStorageIdentity(uint64_t submit_id, const RenderDepthInfo& depth,
                                            DepthMetaStorageIdentity* identity)
{
	if (identity == nullptr || depth.htile_buffer_vaddr == 0u || depth.htile_buffer_size == 0u)
	{
		return false;
	}
	*identity = {};
	GpuMemoryRangeProvenance provenance {};
	if (!GpuMemoryQueryRangeProvenance(depth.htile_buffer_vaddr, depth.htile_buffer_size, &provenance) ||
	    provenance.truncated)
	{
		return false;
	}

	const GpuMemoryRangeProvenanceEntry* selected = nullptr;
	for (uint32_t i = 0; i < provenance.entry_count; ++i)
	{
		const auto& entry = provenance.entries[i];
		if (entry.type != GpuMemoryObjectType::StorageBuffer || entry.relation != GpuMemoryOverlapType::Equals ||
		    entry.read_only)
		{
			continue;
		}
		if (selected != nullptr)
		{
			return false;
		}
		selected = &entry;
	}
	if (selected == nullptr)
	{
		return false;
	}

	identity->address                     = depth.htile_buffer_vaddr;
	identity->size                        = depth.htile_buffer_size;
	identity->logical_generation          = selected->logical_generation;
	identity->backing_generation          = selected->backing_generation;
	identity->producer_or_consumer_submit = submit_id;
	return true;
}

// An HTILE word with a zero ZMask marks every sample of its 8x8 tile cleared
// to DB_DEPTH_CLEAR, and the attachment clear covers every sample, so
// multisampled targets qualify. The word's Z range must hold that clear value.
// 0xfffffff0 has a maximum Z of 1.0 in both layouts: [1, 1] without stencil
// tiling, and base 1.0 with SMem 3 (expanded) with it, so the stencil plane
// keeps its contents and the pass loads it. A zero word encodes [0, 0] and,
// with stencil tiling, SMem 0: the stencil of the tile reads DB_STENCIL_CLEAR
// whatever the draw's clear bits say, so the fill clears both planes.
static bool DepthMetaComputeFillTranslatable(const RenderDepthInfo& depth, const DepthMetaClearEvent& pending)
{
	if (pending.pattern.kind == DepthMetaPatternKind::RecognizedClear)
	{
		return depth.depth_clear_value == 1.0f;
	}
	if (pending.pattern.kind != DepthMetaPatternKind::UniformZero || pending.pattern.first_word != 0u)
	{
		return false;
	}
	if (depth.depth_clear_value != 0.0f || std::signbit(depth.depth_clear_value))
	{
		return false;
	}
	return !depth.htile_stencil || depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// A zero HTILE word over a target whose stencil is tiled in HTILE clears the
// stencil plane too.
static bool DepthMetaClearCoversStencil(const RenderDepthInfo& depth, const DepthMetaClearEvent& event)
{
	return depth.htile_stencil && event.pattern.kind == DepthMetaPatternKind::UniformZero;
}

static bool ConsumeDepthMetaClear(uint64_t submit_id, const RenderDepthInfo& depth, DepthMetaClearEvent* event)
{
	DepthMetaTraceSnapshot snapshot {};
	if (!DepthMetaQueryTraceState(depth.htile_buffer_vaddr, &snapshot) || !snapshot.pending)
	{
		return false;
	}
	if (snapshot.pending_event.source != DepthMetaClearSource::ComputeMetadataFill)
	{
		return DepthMetaConsumeClear(depth.htile_buffer_vaddr, event);
	}

	DepthMetaStorageIdentity identity {};
	if (!ResolveDepthMetaStorageIdentity(submit_id, depth, &identity))
	{
		return false;
	}
	if (!DepthMetaComputeFillTranslatable(depth, snapshot.pending_event))
	{
		(void)DepthMetaDiscardComputeFill(identity, snapshot.pending_event.sequence);
		return false;
	}

	if (!DepthMetaConsumeClear(identity, event))
	{
		return false;
	}
	return event != nullptr;
}

void GraphicsRenderMemoryBarrier(CommandBuffer* buffer, uint8_t producers)
{
	EXIT_IF(buffer == nullptr);
	EXIT_IF(buffer->IsInvalid());

	Core::LockGuard lock(g_render_ctx->GetMutex());

	buffer->MemoryBarrier(producers);
}

void GraphicsRenderRenderTextureBarrier(CommandBuffer* buffer, VulkanImage* image)
{
	EXIT_IF(image == nullptr);

	// Sample bind may alias a live color RT or a storage image written by
	// compute; both need SHADER_READ_ONLY before the draw samples them.
	if (image->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || image->layout == VK_IMAGE_LAYOUT_GENERAL ||
	    image->layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL || image->layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
	{
		VkImageMemoryBarrier image_memory_barrier {};
		image_memory_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		image_memory_barrier.pNext = nullptr;
		image_memory_barrier.srcAccessMask =
		    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
		image_memory_barrier.dstAccessMask                   = VK_ACCESS_SHADER_READ_BIT;
		image_memory_barrier.oldLayout                       = image->layout;
		image_memory_barrier.newLayout                       = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		image_memory_barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.image                           = image->image;
		image_memory_barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
		image_memory_barrier.subresourceRange.baseMipLevel   = 0;
		image_memory_barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
		image_memory_barrier.subresourceRange.baseArrayLayer = 0;
		image_memory_barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

		const VkPipelineStageFlags src_stage =
		    VulkanQueueBarrierScope(buffer,
			                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
			                            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                        &image_memory_barrier.srcAccessMask);
		const VkPipelineStageFlags dst_stage = VulkanQueueBarrierScope(
		    buffer, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		    &image_memory_barrier.dstAccessMask);
		auto*          vk_cmd = buffer->RecordOutsideRenderPassSync();
		vkCmdPipelineBarrier(vk_cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &image_memory_barrier);

		image->layout = image_memory_barrier.newLayout;
	}
}

void GraphicsRenderDepthStencilBarrier(CommandBuffer* buffer, VulkanImage* image)
{
	EXIT_IF(image == nullptr);

	if (image->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
	{
		auto* depth_image = static_cast<DepthStencilVulkanImage*>(image);
		const bool custom_sample_locations = depth_image->sample_locations_compatible;
		VkSampleLocationEXT sample_location_values[kVulkanSampleLocationMaxCount] = {};
		VkSampleLocationsInfoEXT sample_location_info {};
		if (custom_sample_locations)
		{
			if (!VulkanSampleLocationsEnabled(depth_image->last_sample_locations)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !VulkanSampleLocationsEnabled(depth_image->last_sample_locations) condition ignored (continuing)\n"); }
			if (
			    !VulkanSampleLocationsPopulateInfo(depth_image->last_sample_locations, sample_location_values, &sample_location_info)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !VulkanSampleLocationsPopulateInfo(depth_image->last_sample_locations, sample_lo condition ignored (continuing)\n"); }
		}

		VkImageMemoryBarrier image_memory_barrier {};
		image_memory_barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		image_memory_barrier.pNext                           = (custom_sample_locations ? &sample_location_info : nullptr);
		image_memory_barrier.srcAccessMask                   = VK_ACCESS_MEMORY_WRITE_BIT;
		image_memory_barrier.dstAccessMask                   = VK_ACCESS_MEMORY_READ_BIT;
		image_memory_barrier.oldLayout                       = image->layout;
		image_memory_barrier.newLayout                       = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
		image_memory_barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.image                           = image->image;
		image_memory_barrier.subresourceRange.aspectMask     = DepthFormatAspectMask(image->format);
		image_memory_barrier.subresourceRange.baseMipLevel   = 0;
		image_memory_barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
		image_memory_barrier.subresourceRange.baseArrayLayer = 0;
		image_memory_barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

		constexpr VkPipelineStageFlags stages    = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
		const VkPipelineStageFlags     src_stage = VulkanQueueBarrierScope(buffer, stages, &image_memory_barrier.srcAccessMask);
		const VkPipelineStageFlags     dst_stage = VulkanQueueBarrierScope(buffer, stages, &image_memory_barrier.dstAccessMask);
		vkCmdPipelineBarrier(buffer->RecordOutsideRenderPassSync(), src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &image_memory_barrier);

		image->layout = image_memory_barrier.newLayout;
	}
}

void GraphicsRenderStorageImageBarrier(CommandBuffer* buffer, VulkanImage* image)
{
	EXIT_IF(image == nullptr);

	VkPipelineStageFlags src_stage  = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	VkAccessFlags        src_access = 0;
	switch (image->layout)
	{
		case VK_IMAGE_LAYOUT_UNDEFINED: break;
		case VK_IMAGE_LAYOUT_PREINITIALIZED:
			src_stage  = VK_PIPELINE_STAGE_HOST_BIT;
			src_access = VK_ACCESS_HOST_WRITE_BIT;
			break;
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			src_stage  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			src_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			break;
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			src_stage  = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
			             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
			src_access = VK_ACCESS_SHADER_READ_BIT;
			break;
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
			src_stage  = VK_PIPELINE_STAGE_TRANSFER_BIT;
			src_access = VK_ACCESS_TRANSFER_READ_BIT;
			break;
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
			src_stage  = VK_PIPELINE_STAGE_TRANSFER_BIT;
			src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
			break;
		case VK_IMAGE_LAYOUT_GENERAL:
			src_stage  = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
			             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
			src_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
			break;
		default:
			src_stage  = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			src_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
			break;
	}

	VkImageMemoryBarrier image_memory_barrier {};
	image_memory_barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	image_memory_barrier.pNext                           = nullptr;
	image_memory_barrier.srcAccessMask                   = src_access;
	image_memory_barrier.dstAccessMask                   = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	image_memory_barrier.oldLayout                       = image->layout;
	image_memory_barrier.newLayout                       = VK_IMAGE_LAYOUT_GENERAL;
	image_memory_barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	image_memory_barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	image_memory_barrier.image                           = image->image;
	image_memory_barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
	image_memory_barrier.subresourceRange.baseMipLevel   = 0;
	image_memory_barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	image_memory_barrier.subresourceRange.baseArrayLayer = 0;
	image_memory_barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

	const VkPipelineStageFlags dst_stage =
	    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	vkCmdPipelineBarrier(buffer->RecordOutsideRenderPassSync(), VulkanQueueBarrierScope(buffer, src_stage, &image_memory_barrier.srcAccessMask),
	                     VulkanQueueBarrierScope(buffer, dst_stage, &image_memory_barrier.dstAccessMask), 0, 0, nullptr, 0, nullptr, 1,
	                     &image_memory_barrier);
	image->layout = image_memory_barrier.newLayout;
}

void GraphicsRenderRenderTextureBarrier(CommandBuffer* buffer, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(buffer == nullptr);
	EXIT_IF(buffer->IsInvalid());

	Core::LockGuard lock(g_render_ctx->GetMutex());

	auto images = FindRenderTexture(buffer, vaddr, size, false);

	for (auto* image: images)
	{
		GraphicsRenderRenderTextureBarrier(buffer, image);
	}
}

void GraphicsRenderDepthStencilBarrier(CommandBuffer* buffer, uint64_t vaddr, uint64_t size)
{
	EXIT_IF(buffer == nullptr);
	EXIT_IF(buffer->IsInvalid());

	Core::LockGuard lock(g_render_ctx->GetMutex());

	auto images = FindDepthStencil(buffer, vaddr, size, false);

	for (auto* image: images)
	{
		GraphicsRenderDepthStencilBarrier(buffer, image);
	}
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)

void DescribeRenderDepthInfo(const HW::Context& hw, RenderDepthInfo* r)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(r == nullptr);

	const auto  z  = State::ResolveDepthStencilBasePairs(hw.GetDepthRenderTarget());
	const auto& rc = hw.GetRenderControl();
	const auto& dc = hw.GetDepthControl();
	const auto& sc = hw.GetStencilControl();
	const auto& sm = hw.GetStencilMask();
	const auto& cc = hw.GetColorControl();

	TileSizeAlign stencil_size {};
	TileSizeAlign htile_size {};
	TileSizeAlign depth_size {};

	bool           neo               = Config::IsNeo();
	bool           ps5               = Config::IsNextGen();
	bool           htile             = z.z_info.tile_surface_enable;
	bool           decompress        = htile && (rc.depth_compress_disable || rc.stencil_compress_disable);
	const auto     usage             = State::ResolveDepthStencilUsage(z, rc, dc);
	const uint32_t effective_stencil = State::ResolveEffectiveStencilFormat(z);
	const auto     depth_extent      = State::ResolveDepthTargetExtent(z, ps5);

	// DB_DEPTH_SIZE_XY and z_enable may remain programmed after planes are
	// unbound. A zero size encoding is the legal 1x1 value; do not invent an
	// attachment from enables alone when no plane base is bound. Also reject
	// the degenerate 1x1 extent that comes from an unset SIZE_XY paired with a
	// still-programmed format (collapses full-screen color FBs on host GPUs).
	const bool depth_plane_bound =
	    z.z_read_base_addr != 0 || z.z_write_base_addr != 0 || z.stencil_read_base_addr != 0 || z.stencil_write_base_addr != 0 ||
	    z.htile_data_base_addr != 0;
	const bool depth_format_declared = z.z_info.format != 0 || effective_stencil != 0;
	const bool depth_extent_usable =
	    depth_extent.valid && depth_extent.width > 1u && depth_extent.height > 1u;

	if (usage.target_active && depth_plane_bound && depth_format_declared && (!ps5 || depth_extent_usable))
	{
		switch (z.z_info.format * 2 + effective_stencil)
		{
			case 0: r->format = VK_FORMAT_UNDEFINED; break;
			case 1:
				KYTY_LOG_DEBUG("WARNING: VK_FORMAT_S8_UINT not supported, using D32_SFLOAT\n");
				r->format = VK_FORMAT_D32_SFLOAT;
				break;
			case 2: r->format = VK_FORMAT_D16_UNORM; break;
			case 3: r->format = VK_FORMAT_D24_UNORM_S8_UINT; break;
			case 6: r->format = VK_FORMAT_D32_SFLOAT; break;
			case 7: r->format = VK_FORMAT_D32_SFLOAT_S8_UINT; break;
			default:
				KYTY_LOG_DEBUG("WARNING: unknown z/stencil format, using D32_SFLOAT\n");
				r->format = VK_FORMAT_D32_SFLOAT;
				break;
		}
	}

	if (r->format != VK_FORMAT_UNDEFINED)
	{
		r->samples = decode_guest_sample_count(z.z_info.num_samples);
		if (ps5)
		{
			if (!depth_extent.valid) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !depth_extent.valid condition ignored (continuing)\n"); }
			bool size_found = TileGetDepthSize(depth_extent.width, depth_extent.height, 0, z.z_info.format, effective_stencil, htile, true, true,
			                                   &stencil_size, &htile_size, &depth_size);
			if (!size_found) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !size_found condition ignored (continuing)\n"); }
		} else
		{
			uint32_t size  = 0;
			uint32_t pitch = (z.pitch_div8_minus1 + 1) * 8;

			if (z.z_info.format == 3)
			{
				size = (z.slice_div64_minus1 + 1) * 64 * 4;
			} else if (z.z_info.format == 1)
			{
				size = (z.slice_div64_minus1 + 1) * 64 * 2;
			}

			if (!TileGetDepthSize(z.width, z.height, pitch, z.z_info.format, effective_stencil, htile, neo, false, &stencil_size,
			                      &htile_size, &depth_size))
			{
				depth_size.size  = size;
				depth_size.align = neo ? 65536 : 32768;
			} else
			{
				if (depth_size.size != size) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: depth_size.size != size condition ignored (continuing)\n"); }
			}
		}
	}

	auto stencil_addr_mask = static_cast<uint64_t>(stencil_size.align) - 1;
	auto depth_addr_mask   = static_cast<uint64_t>(depth_size.align) - 1;
	auto htile_addr_mask   = static_cast<uint64_t>(htile_size.align) - 1;

	// DB_DEPTH_VIEW selects the slices a draw renders; the depth, stencil and HTILE bases stay at slice 0 and each
	// plane's slices follow one another at its single-level slice size. Without
	// PA_CL_VS_OUT_CNTL.USE_VTX_RENDER_TARGET_INDX the render target index is zero, so a draw renders only SLICE_START,
	// whatever SLICE_MAX.
	const uint64_t slice = z.depth_view.slice_start;
	const bool     layer_export =
	    (hw.GetShaderRegisters().m_paClVsOutCntl & (1u << Pm4::PA_CL_VS_OUT_CNTL_USE_VTX_RENDER_TARGET_INDX_SHIFT)) != 0u;
	if (r->format != VK_FORMAT_UNDEFINED && (slice != 0u || z.depth_view.slice_max != 0u))
	{
		if (layer_export && z.depth_view.slice_max != z.depth_view.slice_start)
		{
			// Only the shape seen so far: whether the exported index counts from SLICE_START is unverified.
			if (htile || effective_stencil != 0u || z.z_info.num_samples != 0u || z.depth_view.slice_start != 0u ||
			    z.depth_view.slice_max < z.depth_view.slice_start)
			{
				EXIT("layered depth rendering is not implemented: slices %u..%u htile=%u stencil=%u samples=%u\n",
				     z.depth_view.slice_start, z.depth_view.slice_max, htile ? 1u : 0u, effective_stencil,
				     static_cast<uint32_t>(z.z_info.num_samples));
			}
			r->layers = z.depth_view.slice_max - z.depth_view.slice_start + 1u;
		}
		if (!ps5 || z.z_info.num_mip_levels != 0u)
		{
			EXIT("depth slice %u is not addressed: ps5=%u mip_levels=%u\n", z.depth_view.slice_start, ps5 ? 1u : 0u,
			     static_cast<uint32_t>(z.z_info.num_mip_levels));
		}
	}

	r->htile                = htile;
	r->neo                  = neo;
	r->depth_buffer_size    = depth_size.size;
	r->depth_buffer_vaddr   = (z.z_read_base_addr & ~depth_addr_mask) + slice * depth_size.size;
	r->depth_tile_swizzle   = z.z_read_base_addr & depth_addr_mask;
	r->stencil_buffer_size  = stencil_size.size;
	r->stencil_buffer_vaddr = (z.stencil_read_base_addr & ~stencil_addr_mask) + slice * stencil_size.size;
	r->stencil_tile_swizzle = z.stencil_read_base_addr & stencil_addr_mask;
	r->htile_buffer_size    = htile_size.size;
	r->htile_buffer_vaddr   = (z.htile_data_base_addr & ~htile_addr_mask) + slice * htile_size.size;
	r->htile_tile_swizzle   = z.htile_data_base_addr & htile_addr_mask;
	r->width                = (ps5 ? depth_extent.width : z.width);
	r->height               = (ps5 ? depth_extent.height : z.height);
	r->slice_start          = z.depth_view.slice_start;
	r->slice_max            = z.depth_view.slice_max;
	r->depth_clear_enable   = rc.depth_clear_enable;
	r->suppress_depth_write = rc.depth_clear_enable;
	r->depth_clear_value    = hw.GetDepthClearValue();
	r->depth_test_enable    = dc.z_enable;
	r->depth_write_enable   = usage.depth_write_enable;
	r->depth_compare_op     = static_cast<VkCompareOp>(dc.zfunc);

	r->depth_bounds_test_enable = dc.depth_bounds_enable;
	r->depth_min_bounds         = 0.0f;
	r->depth_max_bounds         = 0.0f;
	if (r->depth_bounds_test_enable) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->depth_bounds_test_enable condition ignored (continuing)\n"); }

	r->stencil_clear_enable = rc.stencil_clear_enable;
	r->stencil_clear_value  = hw.GetStencilClearValue();
	r->stencil_plane        = effective_stencil != 0;
	r->htile_stencil        = r->stencil_plane && !z.stencil_info.tile_stencil_disable;
	// EXIT_NOT_IMPLEMENTED(r->stencil_clear_enable);

	r->stencil_test_enable = dc.stencil_enable;

	// No attachment ⇒ no depth/stencil side effects, even if guest left enables set.
	if (r->format == VK_FORMAT_UNDEFINED)
	{
		r->depth_test_enable    = false;
		r->depth_write_enable   = false;
		r->depth_clear_enable   = false;
		r->suppress_depth_write = false;
		r->stencil_test_enable  = false;
		r->stencil_clear_enable = false;
		r->stencil_plane        = false;
		r->htile_stencil        = false;
		r->width                = 0;
		r->height               = 0;
	}
	if (r->stencil_test_enable)
	{
		get_stencil_state(&r->stencil_static_front, &r->stencil_dynamic_front, dc.stencilfunc, sc.stencil_fail, sc.stencil_zpass,
		                  sc.stencil_zfail, sm.stencil_testval, sm.stencil_mask, sm.stencil_writemask, sm.stencil_opval);
		if (dc.backface_enable)
		{
			get_stencil_state(&r->stencil_static_back, &r->stencil_dynamic_back, dc.stencilfunc_bf, sc.stencil_fail_bf, sc.stencil_zpass_bf,
			                  sc.stencil_zfail_bf, sm.stencil_testval_bf, sm.stencil_mask_bf, sm.stencil_writemask_bf, sm.stencil_opval_bf);
		} else
		{
			r->stencil_static_back  = r->stencil_static_front;
			r->stencil_dynamic_back = r->stencil_dynamic_front;
		}
	} else
	{
		r->stencil_static_front  = {};
		r->stencil_static_back   = {};
		r->stencil_dynamic_front = {};
		r->stencil_dynamic_back  = {};
	}
	// EXIT_NOT_IMPLEMENTED(r->stencil_test_enable);

	if (r->format != VK_FORMAT_UNDEFINED)
	{
		// Depth/stencil objects keep a sampled representation from their first
		// materialization. Later fixed-function expansion and shader sampling
		// must observe the same image allocation and its accumulated contents.
		r->sampled = true;

		if (z.z_info.tile_mode_index != 0 && r->depth_tile_swizzle != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: z.z_info.tile_mode_index != 0 && r->depth_tile_swizzle != 0 condition ignored (continuing)\n"); }
		if (r->stencil_tile_swizzle != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->stencil_tile_swizzle != 0 condition ignored (continuing)\n"); }
		if (r->htile_tile_swizzle != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->htile_tile_swizzle != 0 condition ignored (continuing)\n"); }

		r->vaddr_num = 0;

		if (r->depth_buffer_size > 0)
		{
			r->vaddr[r->vaddr_num] = r->depth_buffer_vaddr;
			r->size[r->vaddr_num]  = r->depth_buffer_size;
			r->vaddr_num++;
		}

		if (r->stencil_buffer_size > 0)
		{
			r->vaddr[r->vaddr_num] = r->stencil_buffer_vaddr;
			r->size[r->vaddr_num]  = r->stencil_buffer_size;
			r->vaddr_num++;
		}

		if (r->htile_buffer_size > 0)
		{
			r->vaddr[r->vaddr_num] = r->htile_buffer_vaddr;
			r->size[r->vaddr_num]  = r->htile_buffer_size;
			r->vaddr_num++;
		}

		if (r->vaddr_num == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->vaddr_num == 0 condition ignored (continuing)\n"); }
		r->update_compression_state = ((cc.mode == 0 && cc.op == 0xCC) || (dc.z_enable || dc.z_write_enable));
		r->compressed_after_draw    = htile && !decompress;
	}
}

// The scope selects what Fixed applies to; at Native it changes nothing.
static bool RenderTargetResolutionScopeEnabled()
{
	return Config::GetRenderResolutionMode() == Config::RenderResolutionMode::Fixed &&
	       Config::GetRenderResolutionScope() == Config::RenderResolutionScope::RenderTargets;
}

// A depth image keeps the extent it was created with. A pass that asks for
// another extent would replace it and lose its contents.
static void RequireCommittedDepthExtent(CommandBuffer* buffer, const RenderDepthInfo& depth, uint32_t host_width, uint32_t host_height)
{
	if (!RenderTargetResolutionScopeEnabled())
	{
		return;
	}
	for (const auto& object: GpuMemoryFindObjectsForSubmission(buffer, depth.vaddr, depth.size, depth.vaddr_num,
	                                                           GpuMemoryObjectType::DepthStencilBuffer, true, false))
	{
		const auto* image = static_cast<const DepthStencilVulkanImage*>(object.obj);
		if (image != nullptr && image->IsResolutionScaled() && (image->extent.width != host_width || image->extent.height != host_height))
		{
			EXIT("depth pass cannot address a resolution-scaled depth image: guest=%ux%u host=%ux%u requested=%ux%u\n",
			     image->GetGuestExtent().width, image->GetGuestExtent().height, image->extent.width, image->extent.height, host_width, host_height);
		}
	}
}

// An HTILE clear covers the whole surface, while an attachment clear covers
// only the render area of the pass that consumes it, which can be smaller than
// the depth image. Clear the whole image instead: the depth plane, and the
// stencil plane when the HTILE word clears it too.
static bool ClearDepthMetaWholeImage(CommandBuffer* buffer, const RenderDepthInfo& depth, bool clear_stencil)
{
	auto* image = depth.vulkan_buffer;
	// Custom sample locations would have to accompany every layout transition.
	if (image == nullptr || image->image == nullptr || image->sample_locations_compatible)
	{
		return false;
	}
	// A first use defines every plane, as its CLEAR load op would.
	const bool first_use      = image->layout == VK_IMAGE_LAYOUT_UNDEFINED;
	const auto restore_layout = first_use ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : image->layout;
	const auto aspects        = (first_use || clear_stencil) ? DepthFormatAspectMask(image->format) : VkImageAspectFlags {VK_IMAGE_ASPECT_DEPTH_BIT};
	auto*      vk_buffer      = buffer->RecordOutsideRenderPass();
	TransitionDepthStencilImage(vk_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	const VkClearDepthStencilValue clear {depth.depth_clear_value, depth.stencil_clear_value};
	const VkImageSubresourceRange  range {aspects, 0u, image->mip_levels, 0u, image->array_layers};
	vkCmdClearDepthStencilImage(vk_buffer, image->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1u, &range);
	TransitionDepthStencilImage(vk_buffer, image, restore_layout);
	return true;
}

void MaterializeRenderDepthInfo(uint64_t submit_id, CommandBuffer* buffer, RenderDepthInfo* r, uint32_t host_width,
                                       uint32_t host_height,
                                       const VulkanSampleLocationState* sample_locations)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(r == nullptr);

	if (r->format == VK_FORMAT_UNDEFINED)
	{
		return;
	}
	host_width  = host_width == 0 ? r->width : host_width;
	host_height = host_height == 0 ? r->height : host_height;
	RequireCommittedDepthExtent(buffer, *r, host_width, host_height);
	const bool sample_locations_compatible =
	    (sample_locations != nullptr && VulkanSampleLocationsEnabled(*sample_locations));
	DepthStencilBufferObject vulkan_buffer_info(r->format, r->width, r->height, host_width, host_height, r->htile, r->neo, r->sampled,
	                                            r->htile_buffer_vaddr, r->htile_buffer_size, static_cast<uint32_t>(r->samples),
	                                            sample_locations_compatible);
	r->vulkan_buffer = static_cast<DepthStencilVulkanImage*>(
	    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, r->vaddr, r->size, r->vaddr_num, vulkan_buffer_info));
	if (r->vulkan_buffer == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->vulkan_buffer == nullptr condition ignored (continuing)\n"); }
	if (r->layers > 1u)
	{
		BindLayeredDepth(submit_id, buffer, r, vulkan_buffer_info);
		return;
	}
	// Every bind may write the image (draws, clears); sampled copies of it compare this stamp.
	r->vulkan_buffer->content_stamp = VulkanImageNextStamp();
	r->vulkan_buffer->depth_slice   = r->slice_start;
	const bool stencil_plane        = r->stencil_buffer_size > 0 && DepthFormatHasStencil(r->format);
	r->vulkan_buffer->depth_vaddr   = r->depth_buffer_size > 0 ? r->depth_buffer_vaddr : 0u;
	r->vulkan_buffer->stencil_vaddr = stencil_plane ? r->stencil_buffer_vaddr : 0u;
	if (sample_locations_compatible && !r->vulkan_buffer->sample_locations_compatible)
	{
		KYTY_LOG_DEBUG( "KYTY_GRAPHICS: depth image was created without custom sample-location compatibility\n");
		if (!r->vulkan_buffer->sample_locations_compatible) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !r->vulkan_buffer->sample_locations_compatible condition ignored (continuing)\n"); }
	}

	if (r->htile && r->vaddr_num > 0)
	{
		GpuMemoryLinkDepthMetaStorage(r->vaddr[0], r->size[0], r->htile_buffer_vaddr, r->htile_buffer_size);
	}
	DepthMetaClearEvent meta_clear_event {};
	if (r->htile && ConsumeDepthMetaClear(submit_id, *r, &meta_clear_event) &&
	    !ClearDepthMetaWholeImage(buffer, *r, DepthMetaClearCoversStencil(*r, meta_clear_event)))
	{
		const auto clear_actions = State::ResolveDepthClearActions(r->depth_clear_enable, true);
		r->depth_clear_enable    = clear_actions.vulkan_clear;
		r->suppress_depth_write  = clear_actions.suppress_depth_write;
		r->stencil_clear_enable  = r->stencil_clear_enable || DepthMetaClearCoversStencil(*r, meta_clear_event);
	}
	if (r->update_compression_state)
	{
		r->vulkan_buffer->compressed = r->compressed_after_draw;
	}
}

DepthStencilAttachmentAccess ResolveDepthStencilAttachmentAccess(const RenderDepthInfo& depth, bool sampled_in_same_draw,
                                                                 bool load_store_op_none_supported)
{
	if (depth.format == VK_FORMAT_UNDEFINED || !sampled_in_same_draw)
	{
		return DepthStencilAttachmentAccess::Writable;
	}

	const bool depth_writes = depth.depth_write_enable && !depth.suppress_depth_write;
	const auto stencil_face_writes = [](const PipelineStencilStaticState& face, const PipelineStencilDynamicState& dynamic)
	{
		return dynamic.writeMask != 0u &&
		       (face.failOp != VK_STENCIL_OP_KEEP || face.passOp != VK_STENCIL_OP_KEEP || face.depthFailOp != VK_STENCIL_OP_KEEP);
	};
	const bool stencil_writes = depth.stencil_test_enable &&
	                            (stencil_face_writes(depth.stencil_static_front, depth.stencil_dynamic_front) ||
	                             stencil_face_writes(depth.stencil_static_back, depth.stencil_dynamic_back));

	if (depth.depth_clear_enable || depth.stencil_clear_enable || depth_writes || !load_store_op_none_supported)
	{
		return DepthStencilAttachmentAccess::Unsupported;
	}
	// Sampling reads the depth plane; stencil writes keep the stencil plane an attachment.
	const bool has_stencil = (DepthFormatAspectMask(depth.format) & VK_IMAGE_ASPECT_STENCIL_BIT) != 0u;
	return stencil_writes && has_stencil ? DepthStencilAttachmentAccess::DepthReadOnly : DepthStencilAttachmentAccess::ReadOnly;
}

// MAX_MIP and MIP_LEVEL select one level of a tiled chain. Every slice holds
// its whole chain, so the chain size is the slice pitch of a layered target
// (the pitch a sampled array view of the same surface uses).
static uint64_t DescribeRenderColorMipChain(const HW::RenderTarget& rt, uint32_t bytes_per_element, RenderColorAttachmentInfo* attachment)
{
	const uint32_t       levels = rt.attrib2.num_mip_levels + 1u;
	Gen5TextureMipLayout layout {};
	if (!Gen5GetRenderTarget64KBMipLayout(bytes_per_element, attachment->width, attachment->height, attachment->pitch, levels, &layout) ||
	    rt.view.current_mip_level >= levels)
	{
		EXIT("unsupported render-target mip chain: %ux%u pitch=%u bpe=%u levels=%u mip=%u\n", attachment->width, attachment->height,
		     attachment->pitch, bytes_per_element, levels, rt.view.current_mip_level);
	}
	attachment->mip_levels = levels;
	attachment->mip_level  = rt.view.current_mip_level;
	return layout.tiled.size;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static bool DescribeRenderColorSlotInfo(CommandBuffer* buffer, const HW::RenderTarget& rt, RenderColorInfo* r)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(buffer == nullptr || r == nullptr);

	*r = {};

	if (rt.base.addr == 0)
	{
		return false;
	}
	r->targets_num = 1;
	auto& attachment = r->attachment[0];
	attachment.samples = decode_guest_sample_count(rt.attrib.num_samples);
	const auto render_format = ResolveRenderTextureFormat(rt.info.format, rt.info.channel_type, rt.info.channel_order);
	if (render_format.format == RenderTextureFormat::Unknown || render_format.bytes_per_element == 0)
	{
		EXIT("unsupported render-target format: format=0x%" PRIx32 " type=0x%" PRIx32 " order=0x%" PRIx32
		     " samples=%u\n",
		     rt.info.format, rt.info.channel_type, rt.info.channel_order, static_cast<unsigned>(attachment.samples));
	}

	bool ps5 = Config::IsNextGen();

	if (ps5)
	{
		switch (rt.attrib3.tile_mode)
		{
			case 0x1b:
				attachment.tile       = true;
				attachment.write_back = false;
				break;
			case 0x0:
				attachment.tile       = false;
				attachment.write_back = false;
				if (attachment.samples != VK_SAMPLE_COUNT_1_BIT)
				{
					EXIT("linear render target cannot be multisampled: samples=%u\n", static_cast<unsigned>(attachment.samples));
				}
				break;
			default: EXIT("unsupported render-target tile mode: %u\n", rt.attrib3.tile_mode);
		}

		attachment.width  = rt.attrib2.width + 1;
		attachment.height = rt.attrib2.height + 1;

		const uint32_t rt_bpp = render_format.bytes_per_element;

		// Element pitch: hardware PITCH when programmed, otherwise align width
		// to the 64 KiB block width for this BPE (same rule as sample tile 27),
		// or to 256-byte rows for a linear target (same rule as sample tile 0).
		if (rt.pitch.pitch_div8_minus1 != 0)
		{
			attachment.pitch = (rt.pitch.pitch_div8_minus1 + 1u) << 3u;
		} else
		{
			attachment.pitch = attachment.tile ? TileAlign64KBPitch(attachment.width, rt_bpp) : TileAlignLinearPitch(attachment.width, rt_bpp);
			if (attachment.pitch == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: attachment.pitch == 0u condition ignored (continuing)\n"); }
		}

		Graphics::TileSizeAlign size32 {};
		Graphics::TileGetRenderTargetSize(attachment.width, attachment.height, attachment.pitch, rt.attrib3.tile_mode, rt_bpp, &size32);

		const uint64_t slice_size = attachment.tile && rt.attrib2.num_mip_levels != 0u
		                                ? DescribeRenderColorMipChain(rt, rt_bpp, &attachment)
		                                : size32.size;
		// CB_COLOR_ATTRIB3.RESOURCE_TYPE 2 is a 3D target. Its 64 KiB R_X slices
		// are stored like array layers; only the host image type differs.
		attachment.volume = rt.attrib3.dimension == 2u;
		RenderTextureArrayView array_view {};
		const bool             view_valid =
		    attachment.volume ? ResolveRenderTextureVolumeView(slice_size, rt.attrib3.depth + 1u, rt.view.base_array_slice_index,
		                                                       rt.view.last_array_slice_index, &array_view)
		                      : ResolveRenderTextureArrayView(slice_size, rt.view.base_array_slice_index, rt.view.last_array_slice_index,
		                                                      &array_view);
		if (!view_valid)
		{
			EXIT("invalid layered render-target layout: width=%" PRIu32 " height=%" PRIu32 " pitch=%" PRIu32
			     " tile=%u layer=%" PRIu32 "..%" PRIu32 "\n",
			     attachment.width, attachment.height, attachment.pitch, rt.attrib3.tile_mode, rt.view.base_array_slice_index,
			     rt.view.last_array_slice_index);
		}
		attachment.size             = array_view.full_backing_size;
		attachment.image_layers     = array_view.image_layers;
		attachment.base_array_layer = array_view.base_layer;
		attachment.layer_count      = array_view.layer_count;
		// A layered target reads and writes its whole backing; the guest may map it in adjacent pieces.
		const uint64_t mapped = attachment.image_layers > 1u ? GpuMemoryGetMappedRangePrefix(rt.base.addr, attachment.size)
		                                                     : attachment.size;
		if (mapped != attachment.size)
		{
			EXIT("layered render-target backing is not fully mapped: addr=0x%012" PRIx64 " size=%" PRIu64 " mapped=%" PRIu64
			     " layers=%" PRIu32 " layer=%" PRIu32 "..%" PRIu32 " %" PRIu32 "x%" PRIu32 " pitch=%" PRIu32 " bpp=%" PRIu32
			     " tile=%u mips=%" PRIu32 " mip=%" PRIu32 "\n",
			     static_cast<uint64_t>(rt.base.addr), attachment.size, mapped, attachment.image_layers, rt.view.base_array_slice_index,
			     rt.view.last_array_slice_index, attachment.width, attachment.height, attachment.pitch, rt_bpp, rt.attrib3.tile_mode,
			     rt.attrib2.num_mip_levels + 1u, rt.view.current_mip_level);
		}
	} else
	{
		if (attachment.image_layers != 1u || attachment.base_array_layer != 0u || attachment.layer_count != 1u)
		{
			EXIT("display buffer cannot use an array-slice view\n");
		}
		switch (rt.attrib.tile_mode)
		{
			case 0x8:
				attachment.tile       = false;
				attachment.write_back = false;
				break;

			case 0x1f:
				attachment.tile       = false;
				attachment.write_back = true;
				break;

			case 0xa:
			case 0xd:
			case 0xe:
				attachment.tile       = true;
				attachment.write_back = false;
				break;

			default: EXIT("unsupported render-target tile mode: %u\n", rt.attrib.tile_mode);
		}

		attachment.width  = rt.size.width;
		attachment.height = rt.size.height;
		attachment.pitch  = (rt.pitch.pitch_div8_minus1 + 1) * 8;
		attachment.size   = (rt.slice.slice_div64_minus1 + 1) * 64 * 4;
	}
	attachment.neo = rt.info.neo_mode;

	auto video_image       = VideoOut::VideoOutGetImageMetadataForSubmission(rt.base.addr, buffer);
	bool render_to_texture = (video_image.image == nullptr);

	attachment.render_texture_format = render_format.format;
	if (render_to_texture)
	{
		attachment.type                  = RenderColorType::RenderTexture;
		attachment.base_addr             = rt.base.addr;
	} else
	{
		// Display buffers can also be HDR 16:16:16:16 float (0xC, UE4 titles).
		if (!((rt.info.format == 0xa && (rt.info.channel_type == 0x6 || rt.info.channel_type == 0x0) &&
		                        (rt.info.channel_order == 0x0 || rt.info.channel_order == 0x1)) ||
		                       (rt.info.format == 0xc && rt.info.channel_type == 0x7 &&
		                        (rt.info.channel_order == 0x0 || rt.info.channel_order == 0x1 || rt.info.channel_order == 0x2)))) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !((rt.info.format == 0xa && (rt.info.channel_type == 0x6 || rt.info.channel_type condition ignored (continuing)\n"); }

		// Display buffer (single swapchain target only).
		if (r->targets_num != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->targets_num != 1 condition ignored (continuing)\n"); }
		if (attachment.samples != VK_SAMPLE_COUNT_1_BIT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: attachment.samples != VK_SAMPLE_COUNT_1_BIT condition ignored (continuing)\n"); }
		// HDR display: the render-target tiling (tile 0x1b) and the display
		// tiling (doubled 4bpp table) sizes legitimately differ; the display
		// buffer is the authoritative backing, so only the pitch must match.
		const bool hdr_display = (render_format.format == RenderTextureFormat::R16G16B16A16Sfloat);
		if (!hdr_display && video_image.buffer_size != attachment.size) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !hdr_display && video_image.buffer_size != attachment.size condition ignored (continuing)\n"); }
		if (video_image.buffer_pitch != attachment.pitch) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: video_image.buffer_pitch != attachment.pitch condition ignored (continuing)\n"); }
		attachment.type                 = RenderColorType::DisplayBuffer;
		attachment.base_addr            = rt.base.addr;
		attachment.existing_video_image = video_image.image;
	}

	// DCC and CMASK clears are decoded for single-level, single-slice, single-sample targets only.
	const bool single_surface = rt.attrib2.num_mip_levels == 0u && rt.view.current_mip_level == 0u && attachment.image_layers == 1u &&
	                            attachment.samples == VK_SAMPLE_COUNT_1_BIT;
	if (rt.info.dcc_compression_enable && single_surface)
	{
		attachment.dcc_addr          = rt.dcc_addr.addr;
		attachment.dcc_alpha_on_msb  = ColorDccAlphaOnMsb(rt.info.channel_order);
		attachment.bytes_per_element = render_format.bytes_per_element;
	}
	if (rt.info.cmask_fast_clear_enable && single_surface)
	{
		attachment.cmask_addr = rt.cmask.addr;
	}
	attachment.cmask_fast_clear_enable = rt.info.cmask_fast_clear_enable;
	attachment.clear_word0             = rt.clear_word0.word0;
	attachment.clear_word1             = rt.clear_word1.word1;
	return true;
}

static void CopyRenderColorSlot(RenderColorInfo* dst, uint32_t dst_slot, const RenderColorInfo& src)
{
	EXIT_IF(dst == nullptr);
	if (dst_slot >= RenderColorInfo::TARGETS_MAX) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_slot >= RenderColorInfo::TARGETS_MAX condition ignored (continuing)\n"); }
	if (!RenderColorSlotConfigured(src, 0)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !RenderColorSlotConfigured(src, 0) condition ignored (continuing)\n"); }

	dst->attachment[dst_slot] = src.attachment[0];
	dst->targets_num          = std::max(dst->targets_num, dst_slot + 1);
}

void NormalizeRenderColorArrayBackings(RenderColorInfo* color)
{
	EXIT_IF(color == nullptr);
	for (uint32_t first = 0; first < color->targets_num; first++)
	{
		auto& a = color->attachment[first];
		if (a.type != RenderColorType::RenderTexture || a.image_layers == 0u || a.size % a.image_layers != 0u)
		{
			continue;
		}
		const uint64_t bytes_per_layer = a.size / a.image_layers;
		for (uint32_t second = first + 1u; second < color->targets_num; second++)
		{
			auto& b = color->attachment[second];
			const bool compatible = b.type == RenderColorType::RenderTexture && a.base_addr == b.base_addr &&
			                        a.render_texture_format == b.render_texture_format && a.width == b.width && a.height == b.height &&
			                        a.samples == b.samples && a.pitch == b.pitch && a.tile == b.tile && a.neo == b.neo &&
			                        a.write_back == b.write_back;
			if (!compatible)
			{
				continue;
			}
			if (b.image_layers == 0u || b.size % b.image_layers != 0u || b.size / b.image_layers != bytes_per_layer)
			{
				EXIT("incompatible layered render-target backing sizes\n");
			}
			const uint32_t shared_layers = std::max(a.image_layers, b.image_layers);
			if (bytes_per_layer > UINT64_MAX / shared_layers)
			{
				EXIT("layered render-target backing size overflow\n");
			}
			a.image_layers = shared_layers;
			b.image_layers = shared_layers;
			a.size         = bytes_per_layer * shared_layers;
			b.size         = a.size;
		}
	}
}

void DescribeRenderColorInfo(CommandBuffer* buffer, const HW::Context& hw, RenderColorInfo* r)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(buffer == nullptr || r == nullptr);

	auto mask = hw.GetRenderTargetMask();
	*r        = {};

	if (mask == 0)
	{
		// No color output
		return;
	}

	for (uint32_t slot = 0; slot < RenderColorInfo::TARGETS_MAX; slot++)
	{
		const auto slot_mask = (mask >> (slot * 4u)) & 0xfu;
		if (slot_mask == 0)
		{
			continue;
		}

		RenderColorInfo current {};
		if (!DescribeRenderColorSlotInfo(buffer, hw.GetRenderTarget(slot), &current))
		{
			continue;
		}
		if (current.attachment[0].type == RenderColorType::DisplayBuffer)
		{
			if (RenderColorHasActiveTarget(*r) || slot != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: RenderColorHasActiveTarget(*r) || slot != 0 condition ignored (continuing)\n"); }
		} else
		{
			if (current.attachment[0].type != RenderColorType::RenderTexture) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: current.attachment[0].type != RenderColorType::RenderTexture condition ignored (continuing)\n"); }
		}
		CopyRenderColorSlot(r, slot, current);
	}
	NormalizeRenderColorArrayBackings(r);

	if (r->attachment[0].type == RenderColorType::DisplayBuffer)
	{
		if (r->targets_num != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: r->targets_num != 1 condition ignored (continuing)\n"); }
	}
}

static bool VulkanSupportsResolutionAttachment(VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                                               ResolutionExtent extent, VkFormatFeatureFlags format_features = 0)
{
	VulkanResolutionAttachmentRequest request;
	request.extent          = extent;
	request.format          = format;
	request.sample_count    = samples;
	request.usage           = usage;
	request.format_features = format_features;
	const auto capability = EvaluateVulkanResolutionAttachment(g_render_ctx->GetGraphicCtx(), request);
	return capability.status == VulkanRenderResolutionCapabilityStatus::Success &&
	       capability.decision.status == RenderResolutionImageCapabilityStatus::Supported;
}

// A new offscreen color target scales only under the RenderTargets scope, at
// the registered guest display extent, as a GPU-owned single-sample target that
// no other object aliases and that was never demoted. The choice depends on the
// attachment alone, so every pass over the same target selects the same Vulkan
// extent. A scaled target must be blittable, so any later use that needs guest
// texels can resample it back to the guest extent.
static ResolutionExtent RenderTextureCandidateHostExtent(const RenderColorAttachmentInfo& attachment)
{
	const ResolutionExtent guest {attachment.width, attachment.height};
	const auto             snapshot = RenderResolutionGetSnapshot();
	if (!snapshot.guest_registered || guest != snapshot.guest_display_extent ||
	    RenderResolutionRangeDemoted(attachment.base_addr, attachment.size))
	{
		return guest;
	}
	ResolutionResourceInfo resource;
	resource.kind            = ResolutionResourceKind::ColorAttachment;
	resource.sample_count    = static_cast<uint32_t>(attachment.samples);
	resource.mip_levels      = attachment.mip_levels;
	resource.cpu_transfer    = RenderTextureMayCpuUploadOnUpdate(attachment.tile, attachment.write_back);
	resource.ambiguous_alias = !RenderResolutionAliasAllowsRanges(&attachment.base_addr, &attachment.size, 1,
	                                                              GpuMemoryObjectType::RenderTexture, true);
	const auto decision      = RenderResolutionEvaluate(guest, resource);
	if (decision.classification != ResolutionClassification::Scaled)
	{
		return guest;
	}
	const auto format = static_cast<VkFormat>(VulkanResolveRenderTextureFormat(attachment.render_texture_format));
	const auto usage  = static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
	                                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
	const auto blit   = static_cast<VkFormatFeatureFlags>(VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT);
	return VulkanSupportsResolutionAttachment(format, attachment.samples, usage, decision.host_extent, blit) ? decision.host_extent
	                                                                                                       : guest;
}

// A live image at the same range keeps the extent it was created with; a
// Vulkan image cannot change extent in place.
static bool FindCommittedRenderTextureExtent(CommandBuffer* buffer, const RenderColorAttachmentInfo& attachment,
                                             ResolutionExtent* host)
{
	if (!RenderTargetResolutionScopeEnabled())
	{
		return false;
	}
	for (const auto* image: FindRenderTexture(buffer, attachment.base_addr, attachment.size, true))
	{
		if (image->MatchesGuestExtent(attachment.width, attachment.height))
		{
			*host = {image->extent.width, image->extent.height};
			return true;
		}
	}
	return false;
}

// Only a render-target cohort, which also maps the viewport, may create a
// scaled target. Other passes keep a committed extent or stay native.
static ResolutionExtent RenderTextureMaterializationExtent(CommandBuffer* buffer, const RenderColorAttachmentInfo& attachment)
{
	if (attachment.host_width != 0)
	{
		return {attachment.host_width, attachment.host_height};
	}
	ResolutionExtent host {attachment.width, attachment.height};
	(void)FindCommittedRenderTextureExtent(buffer, attachment, &host);
	return host;
}

RenderTextureVulkanImage* DemoteScaledRenderTexture(uint64_t submit_id, CommandBuffer* buffer, RenderTextureVulkanImage* image,
                                                    uint64_t vaddr, uint64_t size, const RenderColorInfo* pass_color)
{
	EXIT_IF(buffer == nullptr || image == nullptr || !image->IsResolutionScaled());
	for (uint32_t slot = 0; pass_color != nullptr && slot < pass_color->targets_num && slot < RenderColorInfo::TARGETS_MAX; slot++)
	{
		if (pass_color->attachment[slot].vulkan_buffer == image)
		{
			EXIT("a pass reads guest texels of its own resolution-scaled color attachment: slot=%u\n", slot);
		}
	}
	GpuMemoryObjectDescription object;
	if (!GpuMemoryDescribeObject(vaddr, size, image, &object) || object.type != GpuMemoryObjectType::RenderTexture)
	{
		EXIT("resolution-scaled render texture has no single guest range: vaddr=0x%016" PRIx64 " size=0x%" PRIx64 "\n", vaddr, size);
	}
	RenderResolutionDemoteRange(object.vaddr, object.size);
	const auto*         params = object.params;
	RenderTextureObject native(static_cast<RenderTextureFormat>(params[RenderTextureObject::PARAM_FORMAT]),
	                           static_cast<uint32_t>(params[RenderTextureObject::PARAM_WIDTH]),
	                           static_cast<uint32_t>(params[RenderTextureObject::PARAM_HEIGHT]),
	                           params[RenderTextureObject::PARAM_TILED] != 0, params[RenderTextureObject::PARAM_NEO] != 0,
	                           static_cast<uint32_t>(params[RenderTextureObject::PARAM_PITCH]),
	                           params[RenderTextureObject::PARAM_WRITE_BACK] != 0,
	                           static_cast<uint32_t>(params[RenderTextureObject::PARAM_SAMPLES]),
	                           static_cast<uint32_t>(params[RenderTextureObject::PARAM_ARRAY_LAYERS]), 0, 0,
	                           static_cast<uint32_t>(params[RenderTextureObject::PARAM_MIP_LEVELS]),
	                           params[RenderTextureObject::PARAM_VOLUME] != 0);
	auto* demoted = static_cast<RenderTextureVulkanImage*>(
	    GpuMemoryCreateObject(submit_id, g_render_ctx->GetGraphicCtx(), buffer, object.vaddr, object.size, native));
	EXIT_IF(demoted == nullptr || demoted == image || demoted->IsResolutionScaled());
	return demoted;
}

void MaterializeRenderColorInfo(uint64_t submit_id, CommandBuffer* buffer, RenderColorInfo* r)
{
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(r == nullptr);

	if (r->targets_num == 0)
	{
		return;
	}
	for (uint32_t slot = 0; slot < r->targets_num; slot++)
	{
		if (!RenderColorSlotConfigured(*r, slot))
		{
			continue;
		}
		auto& attachment = r->attachment[slot];
		if (attachment.type == RenderColorType::DisplayBuffer)
		{
			g_compute_color_fills.DiscardOverlaps(attachment.base_addr, attachment.size);
			g_color_block_heads.DiscardOverlaps(attachment.base_addr, attachment.size);
			const auto video_image = VideoOut::VideoOutGetImageForSubmission(attachment.base_addr, buffer);
			if (video_image.image != attachment.existing_video_image) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: video_image.image != attachment.existing_video_image condition ignored (continuing)\n"); }
			attachment.vulkan_buffer = video_image.image;
			if (attachment.vulkan_buffer == nullptr || attachment.vulkan_buffer->samples != attachment.samples) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: attachment.vulkan_buffer == nullptr || attachment.vulkan_buffer->samples != attachment.samples condition ignored (continuing)\n"); }
			attachment.attachment_format =
			    static_cast<VkFormat>(VulkanResolveRenderTextureFormat(attachment.render_texture_format));
			attachment.attachment_view = VulkanResolveColorAttachmentView(attachment.vulkan_buffer->format, attachment.attachment_format);
			if (attachment.attachment_view < 0 || attachment.attachment_view >= VulkanImage::VIEW_MAX ||
			    attachment.vulkan_buffer->image_view[attachment.attachment_view] == nullptr)
			{
				EXIT("display-buffer attachment view unavailable: image_format=%u attachment_format=%u view=%d\n",
				     static_cast<uint32_t>(attachment.vulkan_buffer->format), static_cast<uint32_t>(attachment.attachment_format),
				     attachment.attachment_view);
			}
			continue;
		}

		if (attachment.type != RenderColorType::RenderTexture) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: attachment.type != RenderColorType::RenderTexture condition ignored (continuing)\n"); }
		const auto host = RenderTextureMaterializationExtent(buffer, attachment);
		RenderTextureObject vulkan_buffer_info(attachment.render_texture_format, attachment.width, attachment.height, attachment.tile,
		                                      attachment.neo, attachment.pitch, attachment.write_back,
		                                      static_cast<uint32_t>(attachment.samples), attachment.image_layers, host.width,
		                                      host.height, attachment.mip_levels, attachment.volume);
		auto* buffer_vulkan = static_cast<Graphics::RenderTextureVulkanImage*>(Graphics::GpuMemoryCreateObject(
		    submit_id, g_render_ctx->GetGraphicCtx(), buffer, attachment.base_addr, attachment.size, vulkan_buffer_info));
		if (buffer_vulkan == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: buffer_vulkan == nullptr condition ignored (continuing)\n"); }
		if (buffer_vulkan->extent.width != host.width || buffer_vulkan->extent.height != host.height)
		{
			EXIT("render texture materialized at an unexpected extent: guest=%ux%u expected=%ux%u actual=%ux%u\n", attachment.width,
			     attachment.height, host.width, host.height, buffer_vulkan->extent.width, buffer_vulkan->extent.height);
		}
		// Every bind may write the image (draws, clears); overlapping storage views compare this stamp.
		buffer_vulkan->content_stamp = VulkanImageNextStamp();
		attachment.vulkan_buffer     = buffer_vulkan;
		attachment.attachment_format = buffer_vulkan->format;
		attachment.attachment_view   = VulkanImage::VIEW_DEFAULT;
		ConsumeComputeColorFill(buffer, attachment.base_addr, attachment.size);
		ConsumeColorDccClear(buffer, attachment);
		ConsumeColorCmaskClear(buffer, attachment);
		// Block heads stand for the contents only together with the keys this bind consumed.
		g_color_block_heads.DiscardOverlaps(attachment.base_addr, attachment.size);
	}
}

void InvalidateMemoryObject(const RenderColorInfo& r);

static void TransitionColorImage(VkCommandBuffer vk_buffer, VulkanImage* image, VkImageLayout new_layout, VkAccessFlags dst_access,
                                 VkPipelineStageFlags dst_stage)
{
	EXIT_IF(image == nullptr);

	if (image->layout == new_layout)
	{
		return;
	}

	VkAccessFlags        src_access = 0;
	VkPipelineStageFlags src_stage  = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	if (image->layout != VK_IMAGE_LAYOUT_UNDEFINED)
	{
		src_access = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT |
		             VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
		            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
	}

	VkImageMemoryBarrier image_memory_barrier {};
	image_memory_barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	image_memory_barrier.pNext                           = nullptr;
	image_memory_barrier.srcAccessMask                   = src_access;
	image_memory_barrier.dstAccessMask                   = dst_access;
	image_memory_barrier.oldLayout                       = image->layout;
	image_memory_barrier.newLayout                       = new_layout;
	image_memory_barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	image_memory_barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	image_memory_barrier.image                           = image->image;
	image_memory_barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
	image_memory_barrier.subresourceRange.baseMipLevel   = 0;
	image_memory_barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	image_memory_barrier.subresourceRange.baseArrayLayer = 0;
	image_memory_barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

	vkCmdPipelineBarrier(vk_buffer, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &image_memory_barrier);
	image->layout = new_layout;
}

static void PreserveExpandedDccAttachment(CommandBuffer* buffer, const HW::RenderTarget& rt)
{
	if (rt.base.addr == 0u || rt.dcc_addr.addr == 0u ||
	    rt.info.cmask_fast_clear_enable || rt.dcc.dcc_clear_key_enable || rt.attrib.num_samples != 0u ||
	    rt.attrib.num_fragments != 0u || rt.view.current_mip_level != 0u || rt.view.base_array_slice_index != 0u ||
	    rt.view.last_array_slice_index != 0u || rt.attrib3.dimension != 1u || rt.attrib3.depth != 0u)
	{
		EXIT("unsupported color DCC decompression state: dcc=%u cmask_clear=%u dcc_clear=%u "
		     "samples=%u fragments=%u mip=%u layers=%u..%u dimension=%u depth=%u\n",
		     rt.info.dcc_compression_enable, rt.info.cmask_fast_clear_enable,
		     rt.dcc.dcc_clear_key_enable, rt.attrib.num_samples, rt.attrib.num_fragments, rt.view.current_mip_level,
		     rt.view.base_array_slice_index, rt.view.last_array_slice_index, rt.attrib3.dimension, rt.attrib3.depth);
	}

	RenderColorInfo color {};
	EXIT_IF(!DescribeRenderColorSlotInfo(buffer, rt, &color));
	const auto& attachment = color.attachment[0];
	if (attachment.type == RenderColorType::DisplayBuffer)
	{
		// The host display image is rendered with expanded color as well; only
		// its registered backing has to exist.
		EXIT_IF(attachment.existing_video_image == nullptr);
		return;
	}
	if (attachment.type != RenderColorType::RenderTexture)
	{
		EXIT("DCC decompression requires an existing render texture\n");
	}
	const auto format   = static_cast<VkFormat>(VulkanResolveRenderTextureFormat(attachment.render_texture_format));
	const auto images = FindRenderTexture(buffer, attachment.base_addr, attachment.size, true);
	if (images.IsEmpty())
	{
		// No render texture is this surface (others of a recycled range may
		// overlap it): the color lives expanded in guest memory or in the
		// storage view a dispatch wrote, never compressed.
		return;
	}
	const auto overlaps = FindRenderTexture(buffer, attachment.base_addr, attachment.size, false);
	const RenderTextureVulkanImage* image = nullptr;
	uint32_t matches = 0;
	for (const auto* candidate: images)
	{
		if (candidate->MatchesGuestExtent(attachment.width, attachment.height) && candidate->format == format)
		{
			image = candidate;
			matches++;
		}
	}
	if (matches != 1u)
	{
		String overlapping;
		for (const auto* candidate: overlaps)
		{
			overlapping += String::FromPrintf(" %ux%u/%d", candidate->GetGuestExtent().width, candidate->GetGuestExtent().height,
			                                  static_cast<int>(candidate->format));
		}
		EXIT("DCC decompression has no unique expanded backing: addr=0x%012" PRIx64 " extent=%ux%u format=%d size=%" PRIu64
		     " aliases=%u matches=%u overlapping:%s\n",
		     attachment.base_addr, attachment.width, attachment.height, static_cast<int>(format), attachment.size, images.Size(), matches,
		     overlapping.C_Str());
	}
	if (image->image == nullptr || image->layout == VK_IMAGE_LAYOUT_UNDEFINED || image->samples != VK_SAMPLE_COUNT_1_BIT ||
	    image->array_layers != 1u || image->mip_levels != 1u)
	{
		EXIT("DCC decompression backing is not an initialized matching single-sample image\n");
	}
	// The host render texture already stores expanded color. Retain its exact
	// backing and submission use; rasterizing the metadata shader would replace
	// those pixels with an export used only to drive the guest color block.
}

// CB_COLOR_CONTROL.MODE=ELIMINATE_FAST_CLEAR writes the clear words into the
// fast-cleared tiles of each bound target and discards the pixel shader's
// color. A host target holds expanded color once it consumes its pending
// metadata clear, so binding each fast-clear or DCC target is the whole pass.
bool GraphicsRenderColorEliminateFastClear(uint64_t submit_id, CommandBuffer* buffer, const HW::Context& hw)
{
	if (hw.GetColorControl().mode != 2u)
	{
		return false;
	}
	EXIT_IF(buffer == nullptr || buffer->IsInvalid());
	if (hw.GetColorControl().op != 0xccu)
	{
		EXIT("unsupported fast-clear eliminate control: op=0x%x\n", hw.GetColorControl().op);
	}
	const auto& z = hw.GetDepthRenderTarget();
	if (hw.GetDepthControl().z_enable && hw.GetDepthControl().z_write_enable && z.z_info.format != 0 && z.z_write_base_addr != 0)
	{
		EXIT("fast-clear eliminate with depth writes is not supported\n");
	}
	const auto mask = hw.GetRenderTargetMask() & hw.GetShaderRegisters().m_cbShaderMask;
	for (uint32_t slot = 0; slot < RenderColorInfo::TARGETS_MAX; ++slot)
	{
		const auto& rt = hw.GetRenderTarget(slot);
		if (((mask >> (slot * 4u)) & 0xfu) == 0u || (!rt.info.cmask_fast_clear_enable && !rt.info.dcc_compression_enable))
		{
			continue;
		}
		RenderColorInfo color {};
		if (!DescribeRenderColorSlotInfo(buffer, rt, &color))
		{
			EXIT("fast-clear eliminate target is not describable: base=0x%" PRIx64 "\n", rt.base.addr);
		}
		MaterializeRenderColorInfo(submit_id, buffer, &color);
	}
	return true;
}

bool GraphicsRenderColorDecompress(CommandBuffer* buffer, const HW::Context& hw)
{
	if (hw.GetColorControl().mode != 6u)
	{
		return false;
	}
	EXIT_IF(buffer == nullptr || buffer->IsInvalid());
	if (!Config::IsNextGen() || hw.GetColorControl().op != 0xccu)
	{
		EXIT("unsupported color DCC decompression control: op=0x%x\n", hw.GetColorControl().op);
	}
	const auto mask = hw.GetRenderTargetMask() & hw.GetShaderRegisters().m_cbShaderMask;
	for (uint32_t slot = 0; slot < RenderColorInfo::TARGETS_MAX; ++slot)
	{
		const auto& rt = hw.GetRenderTarget(slot);
		if (((mask >> (slot * 4u)) & 0xfu) == 0u || !rt.info.dcc_compression_enable)
		{
			continue;
		}
		PreserveExpandedDccAttachment(buffer, rt);
	}
	return true;
}

bool GraphicsRenderColorResolve(uint64_t submit_id, CommandBuffer* buffer, const HW::Context& hw)
{
	if (hw.GetColorControl().mode != 3)
	{
		return false;
	}

	EXIT_IF(buffer == nullptr || buffer->IsInvalid());
	if (hw.GetColorControl().op != 0xCC) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: hw.GetColorControl().op != 0xCC condition ignored (continuing)\n"); }

	RenderColorInfo source {};
	RenderColorInfo destination {};
	const auto& source_rt      = hw.GetRenderTarget(0);
	const auto& destination_rt = hw.GetRenderTarget(1);
	// MODE=RESOLVE is a fixed-function color0->color1 operation. The guest can
	// leave one side unbound while reusing the same control state for a later
	// pass; hardware treats that packet as having no color work. Do not turn the
	// missing destination into a host-fatal assertion before the normal draw
	// stream has a chance to continue.
	if (source_rt.base.addr == 0 || destination_rt.base.addr == 0)
	{
		if (static const char* env = std::getenv("KYTY_DUMP_COLOR_RESOLVE"); env != nullptr)
		{
			static uint32_t skipped_logs = 0;
			if (skipped_logs < 32u)
			{
				++skipped_logs;
				KYTY_LOG_DEBUG(
				             "KYTY_COLOR_RESOLVE_SKIP source=0x%012" PRIx64 " destination=0x%012" PRIx64
				             " mode=%u op=0x%x\n",
				             source_rt.base.addr, destination_rt.base.addr, static_cast<uint32_t>(hw.GetColorControl().mode),
				             hw.GetColorControl().op);
			}
		}
		return true;
	}
	if (!DescribeRenderColorSlotInfo(buffer, source_rt, &source)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !DescribeRenderColorSlotInfo(buffer, source_rt, &source) condition ignored (continuing)\n"); }
	if (!DescribeRenderColorSlotInfo(buffer, destination_rt, &destination)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !DescribeRenderColorSlotInfo(buffer, destination_rt, &destination) condition ignored (continuing)\n"); }
	if (static const char* env = std::getenv("KYTY_DUMP_COLOR_RESOLVE"); env != nullptr)
	{
		static uint32_t describe_logs = 0;
		if (describe_logs < 32u)
		{
			++describe_logs;
			const auto& src = source.attachment[0];
			const auto& dst = destination.attachment[0];
			KYTY_LOG_DEBUG(
			             "KYTY_COLOR_RESOLVE_DESC src_type=%u src=0x%012" PRIx64 ":%ux%u:p%u:s%u:f%u "
			             "dst_type=%u dst=0x%012" PRIx64 ":%ux%u:p%u:s%u:f%u\n",
			             static_cast<uint32_t>(src.type), src.base_addr, src.width, src.height, src.pitch,
			             static_cast<uint32_t>(src.samples), static_cast<uint32_t>(src.render_texture_format),
			             static_cast<uint32_t>(dst.type), dst.base_addr, dst.width, dst.height, dst.pitch,
			             static_cast<uint32_t>(dst.samples), static_cast<uint32_t>(dst.render_texture_format));
		}
	}
	if (source.attachment[0].type != RenderColorType::RenderTexture ||
	                     destination.attachment[0].type != RenderColorType::RenderTexture) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: source.attachment[0].type != RenderColorType::RenderTexture || condition ignored (continuing)\n"); }

	MaterializeRenderColorInfo(submit_id, buffer, &source);
	MaterializeRenderColorInfo(submit_id, buffer, &destination);

	auto* src = source.attachment[0].vulkan_buffer;
	auto* dst = destination.attachment[0].vulkan_buffer;
	if (src == nullptr || dst == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src == nullptr || dst == nullptr condition ignored (continuing)\n"); }
	if (static const char* env = std::getenv("KYTY_DUMP_DRAW"); env != nullptr)
	{
		static uint32_t logs = 0;
		if (logs < 32u)
		{
			++logs;
			KYTY_LOG_DEBUG(
			             "KYTY_DUMP_COLOR_RESOLVE src_id=%" PRIu64 " dst_id=%" PRIu64
			             " src=0x%012" PRIx64 ":%ux%u/%ux%u:s%u:f%u dst=0x%012" PRIx64 ":%ux%u/%ux%u:s%u:f%u op=0x%x\n",
			             src->memory.unique_id, dst->memory.unique_id, source.attachment[0].base_addr, src->GetGuestExtent().width,
			             src->GetGuestExtent().height, src->extent.width, src->extent.height, static_cast<uint32_t>(src->samples),
			             static_cast<uint32_t>(src->format), destination.attachment[0].base_addr, dst->GetGuestExtent().width,
			             dst->GetGuestExtent().height, dst->extent.width, dst->extent.height, static_cast<uint32_t>(dst->samples),
			             static_cast<uint32_t>(dst->format), hw.GetColorControl().op);
		}
	}
	if (src->memory.unique_id == dst->memory.unique_id)
	{
		return true;
	}

	if (src->samples == VK_SAMPLE_COUNT_1_BIT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src->samples == VK_SAMPLE_COUNT_1_BIT condition ignored (continuing)\n"); }
	if (dst->samples != VK_SAMPLE_COUNT_1_BIT) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst->samples != VK_SAMPLE_COUNT_1_BIT condition ignored (continuing)\n"); }
	if (src->format != dst->format) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src->format != dst->format condition ignored (continuing)\n"); }
	if (source.attachment[0].layer_count != destination.attachment[0].layer_count)
	{
		EXIT("color resolve layer-count mismatch: source=%" PRIu32 " destination=%" PRIu32 "\n",
		     source.attachment[0].layer_count, destination.attachment[0].layer_count);
	}
	if (src->GetGuestExtent().width != dst->GetGuestExtent().width ||
	                     src->GetGuestExtent().height != dst->GetGuestExtent().height) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src->GetGuestExtent().width != dst->GetGuestExtent().width || condition ignored (continuing)\n"); }
	if (src->extent.width != dst->extent.width || src->extent.height != dst->extent.height) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src->extent.width != dst->extent.width || src->extent.height != dst->extent.height condition ignored (continuing)\n"); }
	if ((src->IsResolutionScaled() || dst->IsResolutionScaled()) &&
	    (src->extent.width != dst->extent.width || src->extent.height != dst->extent.height))
	{
		EXIT("color resolve across render resolutions: source=%ux%u destination=%ux%u\n", src->extent.width, src->extent.height,
		     dst->extent.width, dst->extent.height);
	}

	auto* vk_buffer = buffer->RecordOutsideRenderPass();
	TransitionColorImage(vk_buffer, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
	                     VK_PIPELINE_STAGE_TRANSFER_BIT);
	TransitionColorImage(vk_buffer, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
	                     VK_PIPELINE_STAGE_TRANSFER_BIT);

	VkImageResolve region {};
	region.srcSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.mipLevel       = 0;
	region.srcSubresource.baseArrayLayer = source.attachment[0].base_array_layer;
	region.srcSubresource.layerCount     = source.attachment[0].layer_count;
	region.dstSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
	region.dstSubresource.mipLevel       = 0;
	region.dstSubresource.baseArrayLayer = destination.attachment[0].base_array_layer;
	region.dstSubresource.layerCount     = destination.attachment[0].layer_count;
	region.srcOffset                     = {0, 0, 0};
	region.dstOffset                     = {0, 0, 0};
	region.extent                        = {src->extent.width, src->extent.height, 1};

	TraceRenderTargetLifetimeResolve(submit_id, source, destination);
	vkCmdResolveImage(vk_buffer, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image,
	                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	MaybeDumpColorTargets(g_render_ctx->GetGraphicCtx(), destination);
	InvalidateMemoryObject(destination);
	return true;
}

RenderResolutionPlan PrepareDepthOnlyDisplayResolutionCohort(CommandBuffer* buffer, const RenderColorInfo& color,
                                                                        const RenderDepthInfo& depth)
{
	EXIT_IF(buffer == nullptr);
	RenderResolutionPlan native;
	native.classification   = ResolutionClassification::Native;
	native.reason           = RenderResolutionPlanReason::None;
	native.guest_extent     = {depth.width, depth.height};
	native.host_extent      = native.guest_extent;
	native.attachment_count = depth.format == VK_FORMAT_UNDEFINED ? 0u : 1u;
	if (RenderColorHasActiveTarget(color) || depth.format == VK_FORMAT_UNDEFINED)
	{
		return native;
	}
	const auto             snapshot = RenderResolutionGetSnapshot();
	const ResolutionExtent depth_extent {depth.width, depth.height};
	if (!snapshot.guest_registered || depth_extent != snapshot.guest_display_extent)
	{
		return native;
	}

	RenderResolutionAttachment attachment;
	attachment.guest_extent        = depth_extent;
	attachment.resource.kind       = ResolutionResourceKind::DepthStencilAttachment;
	attachment.resource.compressed = depth.htile;
	GpuMemoryOverlapSnapshot overlap {};
	const bool               overlap_available = GpuMemoryQueryOverlaps(depth.vaddr, depth.size, depth.vaddr_num, &overlap);
	const bool               alias_safe =
	    overlap_available && RenderResolutionAliasAllowsSnapshot(overlap, GpuMemoryObjectType::DepthStencilBuffer, true);
	attachment.resource.ambiguous_alias = !alias_safe;
	RenderResolutionPlanInput input;
	input.attachments      = &attachment;
	input.attachment_count = 1;
	input.expected_count   = 1;
	const auto candidate   = RenderResolutionEvaluatePlan(input);
	const auto requested   = candidate.classification == ResolutionClassification::Scaled ? candidate.host_extent : depth_extent;

	uint32_t   registered_width  = 0;
	uint32_t   registered_height = 0;
	const auto registered_status =
	    VideoOut::VideoOutGetRegisteredHostExtent(buffer, depth_extent.width, depth_extent.height, &registered_width, &registered_height);
	const bool             registered_selected = registered_status == VideoOut::VideoOutRegisteredHostExtentStatus::Uniform;
	const bool             registered_pending  = registered_status == VideoOut::VideoOutRegisteredHostExtentStatus::Unselected;
	const ResolutionExtent registered_extent {registered_selected ? registered_width : requested.width,
	                                          registered_selected ? registered_height : requested.height};
	if (!registered_selected && !registered_pending)
	{
		native.classification = ResolutionClassification::Unsupported;
		native.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
		return native;
	}
	// A display already selected native keeps the depth-only pass native too.
	if (registered_selected && registered_extent != requested && registered_extent != depth_extent)
	{
		native.classification = ResolutionClassification::Unsupported;
		native.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
		native.host_extent    = registered_extent;
		return native;
	}

	auto       decision    = EvaluateDepthOnlyRenderExtentCompatibility(depth_extent, registered_extent, candidate);
	if (decision.classification != ResolutionClassification::Scaled)
	{
		const auto video_selection =
		    VideoOut::VideoOutSelectRegisteredHostExtent(buffer, depth_extent.width, depth_extent.height, depth_extent.width,
		                                                 depth_extent.height);
		if (video_selection != VideoOut::VideoOutRegisteredHostExtentStatus::Uniform)
		{
			native.classification = ResolutionClassification::Unsupported;
			native.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
			return native;
		}
		return native;
	}
	if (decision.classification == ResolutionClassification::Scaled)
	{
		VulkanResolutionAttachmentRequest request;
		request.extent = decision.host_extent;
		request.format = depth.format;
		request.sample_count = depth.samples;
		request.usage  = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
		                 (depth.sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
		const auto capability = EvaluateVulkanResolutionAttachment(g_render_ctx->GetGraphicCtx(), request);
		if (capability.status != VulkanRenderResolutionCapabilityStatus::Success ||
		    capability.decision.status != RenderResolutionImageCapabilityStatus::Supported)
		{
			decision.classification = ResolutionClassification::Unsupported;
			decision.reason         = RenderResolutionPlanReason::DepthCapabilityUnsupported;
			return decision;
		}
	}

	ResolutionExtent selected      = requested;
	const auto*      authorization = decision.classification == ResolutionClassification::Scaled ? &decision : nullptr;
	const auto       status = RenderResolutionSelectDisplayHostExtent(depth_extent, requested, authorization, &selected);
	if (status != RenderDisplaySelectionStatus::Selected)
	{
		decision.classification = ResolutionClassification::Unsupported;
		decision.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
		decision.host_extent    = selected;
		return decision;
	}
	const auto video_selection =
	    VideoOut::VideoOutSelectRegisteredHostExtent(buffer, depth_extent.width, depth_extent.height, selected.width, selected.height);
	if (video_selection != VideoOut::VideoOutRegisteredHostExtentStatus::Uniform)
	{
		decision.classification = ResolutionClassification::Unsupported;
		decision.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
		decision.host_extent    = selected;
		return decision;
	}

	const auto existing_depth = GpuMemoryFindObjectsForSubmission(buffer, depth.vaddr, depth.size, depth.vaddr_num,
	                                                              GpuMemoryObjectType::DepthStencilBuffer, true, false);
	if (existing_depth.Size() > 1)
	{
		KYTY_LOG_DEBUG( "Depth-only display selection found %u exact depth objects\n", existing_depth.Size());
		decision.classification = ResolutionClassification::Unsupported;
		decision.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
		return decision;
	}
	if (!existing_depth.IsEmpty())
	{
		const auto* image = static_cast<const DepthStencilVulkanImage*>(existing_depth[0].obj);
		if (image != nullptr)
		{
			selected.width       = image->extent.width;
			selected.height      = image->extent.height;
			decision.host_extent = selected;
		}
	}
	return decision;
}

RenderResolutionPlan PrepareDisplayResolutionCohort(CommandBuffer* buffer, RenderColorInfo* color, const RenderDepthInfo& depth,
                                                           ShaderPixelInputInfo* ps)
{
	EXIT_IF(buffer == nullptr);
	RenderResolutionPlan native;
	native.classification = ResolutionClassification::Native;
	const auto* first_attachment = color != nullptr ? RenderColorFirstConfiguredAttachment(*color) : nullptr;
	native.guest_extent   = {first_attachment != nullptr ? first_attachment->width : 0,
	                       first_attachment != nullptr ? first_attachment->height : 0};
	native.host_extent    = native.guest_extent;
	if (color == nullptr || ps == nullptr || color->targets_num != 1 || color->attachment[0].type != RenderColorType::DisplayBuffer ||
	    color->attachment[0].existing_video_image == nullptr)
	{
		return native;
	}

	const auto&            display_attachment = color->attachment[0];
	const ResolutionExtent guest {display_attachment.width, display_attachment.height};
	const bool             has_depth = depth.format != VK_FORMAT_UNDEFINED;

	const bool color_alias_safe =
	    RenderResolutionAliasAllowsRanges(&display_attachment.base_addr, &display_attachment.size, 1, GpuMemoryObjectType::VideoOutBuffer, false);
	const bool depth_alias_safe = !has_depth || RenderResolutionAliasAllowsRanges(depth.vaddr, depth.size, depth.vaddr_num,
	                                                                              GpuMemoryObjectType::DepthStencilBuffer, true);

	RenderResolutionAttachment attachments[2];
	attachments[0].guest_extent             = guest;
	attachments[0].resource.kind            = ResolutionResourceKind::ColorAttachment;
	attachments[0].resource.cpu_transfer    = !display_attachment.tile;
	attachments[0].resource.ambiguous_alias = !color_alias_safe;
	uint32_t attachment_count               = 1;
	if (has_depth)
	{
		attachments[1].guest_extent             = {depth.width, depth.height};
		attachments[1].resource.kind            = ResolutionResourceKind::DepthStencilAttachment;
		attachments[1].resource.compressed      = depth.htile;
		attachments[1].resource.ambiguous_alias = !depth_alias_safe;
		attachment_count                        = 2;
	}

	RenderResolutionPlanInput input;
	input.attachments                            = attachments;
	input.attachment_count                       = attachment_count;
	input.expected_count                         = attachment_count;
	input.shader_usage.fragment_coordinates      = ps->ps_position;
	input.shader_usage.integer_image_coordinates = ps->integer_image_coordinates;
	input.shader_usage.image_size_query          = ps->image_size_query;

	const auto             snapshot = RenderResolutionGetSnapshot();
	RenderHostToGuestScale scale;
	input.shader_usage.fragment_coordinates_supported =
	    BuildRenderHostToGuestScale({guest.width, guest.height}, {snapshot.target_extent.width, snapshot.target_extent.height}, &scale) ==
	    RenderResolutionShaderScaleStatus::Success;
	auto decision = RenderResolutionEvaluatePlan(input);
	VideoOutHostExtentState existing_image_state {};
	EXIT_IF(!VideoOutBufferGetHostExtentState(display_attachment.existing_video_image, &existing_image_state));
	if (existing_image_state.selected)
	{
		decision = ReconcileCommittedRenderExtent(decision, {existing_image_state.width, existing_image_state.height});
	}

	if (decision.classification == ResolutionClassification::Scaled)
	{
		VulkanResolutionAttachmentRequest color_request;
		color_request.extent = decision.host_extent;
		color_request.format = display_attachment.existing_video_image->format;
		color_request.sample_count = display_attachment.existing_video_image->samples;
		color_request.usage  = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
		                       VK_IMAGE_USAGE_SAMPLED_BIT;
		const auto color_capability = EvaluateVulkanResolutionAttachment(g_render_ctx->GetGraphicCtx(), color_request);
		const bool color_supported  = color_capability.status == VulkanRenderResolutionCapabilityStatus::Success &&
		                              color_capability.decision.status == RenderResolutionImageCapabilityStatus::Supported;
		bool       supported        = color_supported;
		bool       depth_supported  = true;
		if (has_depth)
		{
			VulkanResolutionAttachmentRequest depth_request;
			depth_request.extent        = decision.host_extent;
			depth_request.format        = depth.format;
			depth_request.sample_count  = depth.samples;
			depth_request.usage         = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
			                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (depth.sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
			const auto depth_capability = EvaluateVulkanResolutionAttachment(g_render_ctx->GetGraphicCtx(), depth_request);
			depth_supported             = depth_capability.status == VulkanRenderResolutionCapabilityStatus::Success &&
			                              depth_capability.decision.status == RenderResolutionImageCapabilityStatus::Supported;
			supported                   = supported && depth_supported;
		}
		if (!supported)
		{
			decision.classification = ResolutionClassification::Unsupported;
			decision.reason         = color_supported ? RenderResolutionPlanReason::DepthCapabilityUnsupported
			                                          : RenderResolutionPlanReason::ColorCapabilityUnsupported;
			decision.attachment_count          = attachment_count;
			decision.blocking_attachment_index = color_supported ? 1u : 0u;
		}
	}

	const ResolutionExtent requested   = decision.classification == ResolutionClassification::Scaled ? decision.host_extent : guest;
	auto                   unsupported = [&decision, guest](ResolutionExtent selected)
	{
		decision.classification = ResolutionClassification::Unsupported;
		if (decision.reason == RenderResolutionPlanReason::None)
		{
			decision.reason = RenderResolutionPlanReason::MismatchedHostExtent;
		}
		decision.guest_extent = guest;
		decision.host_extent  = selected;
		return decision;
	};

	uint32_t   registered_width  = 0;
	uint32_t   registered_height = 0;
	const auto registered_status =
	    VideoOut::VideoOutGetRegisteredHostExtent(buffer, guest.width, guest.height, &registered_width, &registered_height);
	const bool             registered_selected = registered_status == VideoOut::VideoOutRegisteredHostExtentStatus::Uniform;
	const bool             registered_pending  = registered_status == VideoOut::VideoOutRegisteredHostExtentStatus::Unselected;
	const ResolutionExtent registered {registered_selected ? registered_width : requested.width,
	                                   registered_selected ? registered_height : requested.height};
	if (!registered_selected && !registered_pending)
	{
		return unsupported(registered);
	}
	if (registered_selected && registered != requested)
	{
		return unsupported(registered);
	}

	ResolutionExtent selected      = registered;
	const auto*      authorization = requested != guest ? &decision : nullptr;
	const auto       selection     = RenderResolutionSelectDisplayHostExtent(guest, requested, authorization, &selected);
	if (selection != RenderDisplaySelectionStatus::Selected)
	{
		return unsupported(selected);
	}
	if (selected != requested)
	{
		return unsupported(selected);
	}
	const auto video_selection =
	    VideoOut::VideoOutSelectRegisteredHostExtent(buffer, guest.width, guest.height, selected.width, selected.height);
	if (video_selection != VideoOut::VideoOutRegisteredHostExtentStatus::Uniform)
	{
		return unsupported(selected);
	}
	// A mixed guest-extent cohort is intentionally native. Its color and depth
	// images retain their respective native extents, so only a scalable or
	// equal-extent plan may require a pre-existing depth image to match color.
	const bool attachments_share_guest_extent = decision.reason != RenderResolutionPlanReason::MismatchedGuestExtent;
	if (has_depth && attachments_share_guest_extent)
	{
		const auto existing_depth = GpuMemoryFindObjectsForSubmission(buffer, depth.vaddr, depth.size, depth.vaddr_num,
		                                                              GpuMemoryObjectType::DepthStencilBuffer, true, false);
		if (existing_depth.Size() > 1)
		{
			return unsupported(selected);
		}
		if (!existing_depth.IsEmpty())
		{
			const auto* image = static_cast<const DepthStencilVulkanImage*>(existing_depth[0].obj);
			if (image == nullptr || image->extent.width != selected.width || image->extent.height != selected.height)
			{
				return unsupported(selected);
			}
		}
	}

	VideoOutHostExtentState image_state {};
	if (!VideoOutBufferGetHostExtentState(display_attachment.existing_video_image, &image_state) || !image_state.selected ||
	    image_state.width != selected.width || image_state.height != selected.height)
	{
		return unsupported({image_state.width, image_state.height});
	}
	if (decision.classification == ResolutionClassification::Scaled)
	{
		if (BuildRenderHostToGuestScale({guest.width, guest.height}, {selected.width, selected.height}, &ps->host_to_guest_scale) !=
		    RenderResolutionShaderScaleStatus::Success)
		{
			decision.reason = RenderResolutionPlanReason::ShaderCoordinateAccess;
			return unsupported(selected);
		}
	}
	return decision;
}

namespace {

// A new depth target follows the same rule as a new color target, with the
// depth-specific native reasons (HTILE metadata, samples, aliases).
ResolutionExtent DepthCandidateHostExtent(const RenderDepthInfo& depth)
{
	const ResolutionExtent guest {depth.width, depth.height};
	const auto             snapshot = RenderResolutionGetSnapshot();
	if (!snapshot.guest_registered || guest != snapshot.guest_display_extent)
	{
		return guest;
	}
	ResolutionResourceInfo resource;
	resource.kind            = ResolutionResourceKind::DepthStencilAttachment;
	resource.compressed      = depth.htile;
	resource.sample_count    = static_cast<uint32_t>(depth.samples);
	GpuMemoryOverlapSnapshot overlaps;
	resource.ambiguous_alias = !GpuMemoryQueryOverlaps(depth.vaddr, depth.size, depth.vaddr_num, &overlaps) ||
	                           !RenderResolutionAliasAllowsDepthTargetSnapshot(overlaps);
	const auto decision      = RenderResolutionEvaluate(guest, resource);
	if (decision.classification != ResolutionClassification::Scaled)
	{
		return guest;
	}
	const auto usage = static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
	                                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (depth.sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0));
	return VulkanSupportsResolutionAttachment(depth.format, depth.samples, usage, decision.host_extent) ? decision.host_extent : guest;
}

// A cohort that cannot keep its scaled members returns to the guest extent:
// committed scaled color targets are demoted (their content is resampled when
// they materialize) and new members stay native. A committed scaled depth
// target cannot be demoted and keeps the cohort unsupported.
void DemoteRenderTargetCohort(const RenderColorInfo& color, const uint32_t* member_slots, uint32_t color_count,
                              RenderResolutionCohortMember* members, uint32_t count)
{
	for (uint32_t index = 0; index < count; index++)
	{
		auto& member = members[index];
		if (!member.committed)
		{
			member.host = member.guest;
			continue;
		}
		if (index >= color_count || member.host == member.guest)
		{
			continue;
		}
		const auto& attachment = color.attachment[member_slots[index]];
		RenderResolutionDemoteRange(attachment.base_addr, attachment.size);
		member.host      = member.guest;
		member.committed = false;
	}
}

bool DescribeDepthCohortMember(CommandBuffer* buffer, const RenderDepthInfo& depth, RenderResolutionCohortMember* member)
{
	member->guest     = {depth.width, depth.height};
	const auto images = GpuMemoryFindObjectsForSubmission(buffer, depth.vaddr, depth.size, depth.vaddr_num,
	                                                      GpuMemoryObjectType::DepthStencilBuffer, true, false);
	if (images.Size() > 1)
	{
		return false;
	}
	if (images.IsEmpty())
	{
		member->host      = DepthCandidateHostExtent(depth);
		member->committed = false;
		return true;
	}
	const auto* image = static_cast<const DepthStencilVulkanImage*>(images[0].obj);
	if (image == nullptr)
	{
		return false;
	}
	member->host      = {image->extent.width, image->extent.height};
	member->committed = true;
	return true;
}

} // namespace

// Offscreen color targets and their depth rasterize through one viewport, so
// the whole cohort shares one guest and one host extent. Shader reads of a
// scaled target are checked where the target is bound.
RenderResolutionPlan PrepareRenderTargetResolutionCohort(CommandBuffer* buffer, RenderColorInfo* color, const RenderDepthInfo& depth,
                                                         ShaderPixelInputInfo* ps)
{
	EXIT_IF(buffer == nullptr || color == nullptr || ps == nullptr);
	RenderResolutionPlan native;
	native.classification = ResolutionClassification::Native;
	native.reason         = RenderResolutionPlanReason::None;
	if (!RenderTargetResolutionScopeEnabled() || !RenderColorHasActiveTarget(*color))
	{
		return native;
	}

	RenderResolutionCohortMember members[RenderColorInfo::TARGETS_MAX + 1];
	uint32_t                     member_slots[RenderColorInfo::TARGETS_MAX] {};
	uint32_t                     count         = 0;
	bool                         other_targets = false;
	for (uint32_t slot = 0; slot < color->targets_num && slot < RenderColorInfo::TARGETS_MAX; slot++)
	{
		if (!RenderColorSlotConfigured(*color, slot))
		{
			continue;
		}
		const auto& attachment = color->attachment[slot];
		if (attachment.type != RenderColorType::RenderTexture)
		{
			other_targets = true;
			continue;
		}
		member_slots[count] = slot;
		auto& member        = members[count++];
		member.guest        = {attachment.width, attachment.height};
		member.committed = FindCommittedRenderTextureExtent(buffer, attachment, &member.host);
		member.host      = member.committed ? member.host : RenderTextureCandidateHostExtent(attachment);
	}
	if (count == 0)
	{
		return native;
	}
	const uint32_t color_count = count;
	// A display buffer beside render textures belongs to the display cohort,
	// so the render textures stay native next to it.
	if (other_targets)
	{
		for (uint32_t index = 0; index < count; index++)
		{
			members[index].host = members[index].committed ? members[index].host : members[index].guest;
		}
	}
	if (depth.format != VK_FORMAT_UNDEFINED && !DescribeDepthCohortMember(buffer, depth, &members[count++]))
	{
		RenderResolutionPlan ambiguous;
		ambiguous.classification            = ResolutionClassification::Unsupported;
		ambiguous.reason                    = RenderResolutionPlanReason::MismatchedHostExtent;
		ambiguous.guest_extent              = members[0].guest;
		ambiguous.host_extent               = members[0].host;
		ambiguous.attachment_count          = count;
		ambiguous.blocking_attachment_index = count - 1;
		return ambiguous;
	}

	auto plan = EvaluateRenderTargetCohort(members, count);
	if (other_targets && plan.classification == ResolutionClassification::Scaled)
	{
		plan.classification = ResolutionClassification::Unsupported;
		plan.reason         = RenderResolutionPlanReason::MismatchedHostExtent;
	}
	if (plan.classification == ResolutionClassification::Scaled &&
	    BuildRenderHostToGuestScale({plan.guest_extent.width, plan.guest_extent.height}, {plan.host_extent.width, plan.host_extent.height},
	                                &ps->host_to_guest_scale) != RenderResolutionShaderScaleStatus::Success)
	{
		plan.classification = ResolutionClassification::Unsupported;
		plan.reason         = RenderResolutionPlanReason::ShaderCoordinateAccess;
	}
	if (plan.classification == ResolutionClassification::Unsupported)
	{
		DemoteRenderTargetCohort(*color, member_slots, color_count, members, count);
		plan = EvaluateRenderTargetCohort(members, count);
	}
	if (plan.classification == ResolutionClassification::Unsupported)
	{
		return plan;
	}
	for (uint32_t slot = 0; slot < color->targets_num && slot < RenderColorInfo::TARGETS_MAX; slot++)
	{
		if (!RenderColorSlotConfigured(*color, slot))
		{
			continue;
		}
		auto& attachment       = color->attachment[slot];
		attachment.host_width  = plan.classification == ResolutionClassification::Scaled ? plan.host_extent.width : attachment.width;
		attachment.host_height = plan.classification == ResolutionClassification::Scaled ? plan.host_extent.height : attachment.height;
	}
	return plan;
}

void RequireSupportedRenderResolutionPlan(const RenderResolutionPlan& decision)
{
	if (decision.classification != ResolutionClassification::Unsupported)
	{
		return;
	}

	EXIT("Render resolution plan unsupported: guest=%ux%u selected=%ux%u reason=%s(%u) attachment_reason=%s(%u) "
	     "attachment_index=%u\n",
	     decision.guest_extent.width, decision.guest_extent.height, decision.host_extent.width, decision.host_extent.height,
	     RenderResolutionPlanReasonName(decision.reason), static_cast<unsigned>(decision.reason),
	     ResolutionNativeReasonName(decision.attachment_native_reason), static_cast<unsigned>(decision.attachment_native_reason),
	     decision.blocking_attachment_index);
}

void CommitMaterializedRenderResolutionPlan(const RenderResolutionPlan& decision, const RenderColorInfo& color,
                                                   const RenderDepthInfo& depth)
{
	RequireSupportedRenderResolutionPlan(decision);
	if (decision.classification != ResolutionClassification::Scaled)
	{
		return;
	}

	if (RenderColorHasActiveTarget(color))
	{
		auto* image = RenderColorFirstActiveImage(color);
		if (image == nullptr || image->extent.width != decision.host_extent.width || image->extent.height != decision.host_extent.height)
		{
			EXIT("Render resolution color materialization mismatch: expected=%ux%u actual=%ux%u\n", decision.host_extent.width,
			     decision.host_extent.height, image != nullptr ? image->extent.width : 0, image != nullptr ? image->extent.height : 0);
		}
	}
	if (depth.vulkan_buffer != nullptr &&
	    (depth.vulkan_buffer->extent.width != decision.host_extent.width || depth.vulkan_buffer->extent.height != decision.host_extent.height))
	{
		EXIT("Render resolution depth materialization mismatch: expected=%ux%u actual=%ux%u\n", decision.host_extent.width,
		     decision.host_extent.height, depth.vulkan_buffer->extent.width, depth.vulkan_buffer->extent.height);
	}
	EXIT_IF(!RenderResolutionMarkScalingApplied(decision));
}


void InvalidateMemoryObject(const RenderColorInfo& r)
{
	for (uint32_t slot = 0; slot < r.targets_num; slot++)
	{
		if (!RenderColorSlotActive(r, slot))
		{
			continue;
		}
		const auto& attachment = r.attachment[slot];
		g_compute_color_fills.DiscardOverlaps(attachment.base_addr, attachment.size);
		g_color_block_heads.DiscardOverlaps(attachment.base_addr, attachment.size);
		if (attachment.type == RenderColorType::RenderTexture)
		{
			GpuMemoryResetHash(&attachment.base_addr, &attachment.size, 1, GpuMemoryObjectType::RenderTexture);
		} else if (attachment.type == RenderColorType::DisplayBuffer)
		{
			GpuMemoryResetHash(&attachment.base_addr, &attachment.size, 1, GpuMemoryObjectType::VideoOutBuffer);
		}
	}
}

void InvalidateMemoryObject(const RenderDepthInfo& r)
{
	bool with_depth = (r.format != VK_FORMAT_UNDEFINED && r.vulkan_buffer != nullptr);

	if (with_depth)
	{
		for (int i = 0; i < r.vaddr_num; ++i)
		{
			g_compute_color_fills.DiscardOverlaps(r.vaddr[i], r.size[i]);
			g_color_block_heads.DiscardOverlaps(r.vaddr[i], r.size[i]);
		}
		GpuMemoryResetHash(r.vaddr, r.size, r.vaddr_num, GpuMemoryObjectType::DepthStencilBuffer);
	}
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
