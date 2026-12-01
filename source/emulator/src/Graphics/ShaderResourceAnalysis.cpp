#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderBufferFormat.h"

#include "Emulator/Graphics/HardwareContext.h"

#include "Kyty/Core/DbgAssert.h"

#include <algorithm>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

int ShaderStorageBufferBoundIndex(const ShaderBindResources& bind, const ShaderOperand& resource, int user_data_register_base)
{
	if (resource.type != ShaderOperandType::Sgpr || user_data_register_base < 0 ||
	    resource.register_id < user_data_register_base)
	{
		return -1;
	}
	const int api_register = resource.register_id - user_data_register_base;
	for (int i = 0; i < bind.storage_buffers.buffers_num; ++i)
	{
		if (bind.storage_buffers.dynamic_sload[i])
		{
			continue;
		}
		const int start = bind.storage_buffers.start_register[i];
		if (start >= 0 && start == api_register)
		{
			return i;
		}
	}
	return -1;
}

bool ShaderStorageBufferResourceIsBound(const ShaderBindResources& bind, const ShaderOperand& resource,
                                       int user_data_register_base)
{
	return ShaderStorageBufferBoundIndex(bind, resource, user_data_register_base) >= 0;
}

bool ShaderBufferConsumerRedefinesDescriptor(const ShaderBindResources& bind, const ShaderInstruction& inst)
{
	const auto& consumers = bind.redefined_descriptor_consumers;
	return std::find(consumers.begin(), consumers.end(), inst.pc) != consumers.end();
}

bool ShaderIsDynamicVectorStorageConsumer(const ShaderBindResources& bind, const ShaderInstruction& inst)
{
	if (inst.src_num < 2 || inst.src[1].type != ShaderOperandType::Sgpr)
	{
		return false;
	}
	for (uint32_t mapping = 0; mapping < bind.dynamic_sloads.records.Size(); ++mapping)
	{
		const auto& record = bind.dynamic_sloads.records.At(mapping);
		if (record.kind == ShaderDynamicSLoadResourceKind::StorageBuffer &&
		    record.destination_register == inst.src[1].register_id && inst.pc > record.instruction_pc &&
		    inst.pc <= record.last_consumer_pc)
		{
			return true;
		}
	}
	return false;
}

// The consumer's V# registers take an assembled resource's row right before it. Word 0 of that row is the
// resource's slot index, never a guest base, so the consumer reads through its bound slot.
static bool ShaderConsumerTakesAssembledDescriptor(const ShaderBindResources& bind, const ShaderInstruction& inst)
{
	return std::any_of(bind.assembled_descriptors.begin(), bind.assembled_descriptors.end(),
	                   [&](const auto& record)
	                   { return record.consumer_pc == inst.pc && record.register_id == inst.src[1].register_id; });
}

bool ShaderVectorBufferUsesRuntimeDescriptor(const ShaderBindResources& bind, const ShaderInstruction& inst,
                                             int user_data_register_base)
{
	if (inst.src_num < 2 || inst.src[1].type != ShaderOperandType::Sgpr || ShaderIsDynamicVectorStorageConsumer(bind, inst) ||
	    ShaderConsumerTakesAssembledDescriptor(bind, inst))
	{
		return false;
	}
	return ShaderBufferConsumerRedefinesDescriptor(bind, inst) ||
	       !ShaderStorageBufferResourceIsBound(bind, inst.src[1], user_data_register_base);
}

bool ShaderBufferStoreUsesGuestAddress(const ShaderBindResources& bind, const ShaderInstruction& inst)
{
	// A FLAT address outside the shared and private apertures is a guest memory address.
	if (inst.type == ShaderInstructionType::FlatStoreDword)
	{
		return true;
	}
	switch (inst.type)
	{
		case ShaderInstructionType::BufferStoreByte:
		case ShaderInstructionType::BufferStoreShort:
		case ShaderInstructionType::BufferStoreDword:
		case ShaderInstructionType::BufferStoreDwordx2:
		case ShaderInstructionType::BufferStoreDwordx3:
		case ShaderInstructionType::BufferStoreDwordx4:
		case ShaderInstructionType::BufferStoreFormatX:
		case ShaderInstructionType::BufferStoreFormatXy:
		case ShaderInstructionType::BufferStoreFormatXyzw:
		case ShaderInstructionType::BufferAtomicAdd:
		case ShaderInstructionType::BufferAtomicSub:
		case ShaderInstructionType::BufferAtomicSmin:
		case ShaderInstructionType::BufferAtomicUmin:
		case ShaderInstructionType::BufferAtomicSmax:
		case ShaderInstructionType::BufferAtomicUmax:
		case ShaderInstructionType::BufferAtomicAnd:
		case ShaderInstructionType::BufferAtomicOr:
		case ShaderInstructionType::BufferAtomicXor:
		case ShaderInstructionType::BufferAtomicSwap: break;
		default: return false;
	}
	return ShaderVectorBufferUsesRuntimeDescriptor(bind, inst, 0);
}

bool ShaderIsGen5FourComponent32BitBufferFormat(uint8_t format)
{
	// GFX10+ unified formats 75, 76 and 77 are 32_32_32_32 with UINT,
	// SINT and FLOAT number interpretation respectively.
	return format >= 75 && format <= 77;
}

bool ShaderIsGen5SingleComponent32BitBufferFormat(uint8_t format)
{
	// GFX10+ unified formats 20-22 (32_UINT, 32_SINT, 32_FLOAT) represent scalar 32-bit resource views.
	return format >= 20 && format <= 22;
}

static bool ShaderRawStorageSixteenBitFormat(uint32_t format)
{
	switch (format)
	{
		case 7u:  // R16_UNORM
		case 8u:  // R16_SNORM
		case 11u: // R16_UINT
		case 13u: // R16_SFLOAT
			return true;
		default: return false;
	}
}

bool ShaderRawStorageDescriptorSupported(const ShaderBufferResource& resource)
{
	// Raw BUFFER_* instructions use the descriptor stride as a byte count. The
	// address equation operates on bytes, so dword-aligned strides and the
	// byte-addressed stride 1 case are valid. A two-byte stride is a 16-bit
	// record, which the raw lowering can address for the R16 formats; wider
	// formats would read across records.
	return resource.Stride() != 0 &&
	       ((resource.Stride() & 3u) == 0u || resource.Stride() == 1u ||
	        (resource.Stride() == 2u && ShaderRawStorageSixteenBitFormat(resource.Format())));
}

bool ShaderGen5RawDescriptorAlwaysOutOfBounds(const ShaderBufferResource& resource)
{
	// An empty descriptor has no addressable raw transfer. The descriptor mode
	// can choose a bounds equation, but it cannot create a record.
	return resource.NumRecords() == 0u;
}

bool ShaderGen5SBufferDescriptorAlwaysOutOfBounds(const ShaderBufferResource& resource)
{
	// Scalar-buffer loads need at least one declared record or byte. An empty
	// descriptor therefore makes every scalar dword load out of range.
	return resource.NumRecords() == 0u;
}

bool ShaderGen5SampledTextureMetadataRequiresDcc(const ShaderTextureResource& resource)
{
	const bool compression_metadata = resource.MetaPipeAligned() || resource.WriteCompress() || resource.MetaCompress() ||
	                                  resource.DccAlphaPos() || resource.DccColorTransf();
	return resource.MetaAddr() != 0u && compression_metadata;
}

bool ShaderStorageDescriptorSwizzleAllowed(bool gen5, const ShaderBufferResource& resource)
{
	// The GFX10 buffer-address swizzle is defined only for a descriptor with a
	// non-zero record stride. ADD_TID is part of the same address equation; it
	// is not a reason to discard the descriptor.
	return gen5 && resource.SwizzleEnabled() && resource.Stride() != 0u;
}

uint32_t ShaderRawBufferByteAddress(const ShaderBufferResource& resource, uint32_t index, uint32_t offset, uint32_t scalar_offset,
                                    uint32_t lane_index)
{
	uint32_t address_index = index;
	if (resource.AddTid())
	{
		// RDNA2 ADD_TID uses the lane in the executing wave. Keep the 6-bit
		// hardware width even when Vulkan exposes a larger subgroup.
		address_index += lane_index & 63u;
	}

	const uint32_t stride       = resource.Stride();
	uint32_t       byte_address = address_index * stride + offset;
	if (resource.SwizzleEnabled() && stride != 0u)
	{
		const uint32_t index_stride_log2 = resource.IndexStride();
		const uint32_t index_stride      = 8u << index_stride_log2;
		const uint32_t index_msb         = address_index >> (index_stride_log2 + 3u);
		const uint32_t index_lsb         = address_index & (index_stride - 1u);
		const uint32_t offset_msb        = offset & ~3u;
		const uint32_t offset_lsb        = offset & 3u;

		byte_address = ((index_msb * stride + offset_msb) * index_stride) + (index_lsb << 2u) + offset_lsb;
	}

	// S_OFFSET is outside the swizzled address portion (RDNA2 buffer address
	// equation), which is why it cannot be folded into the MUBUF immediate.
	return byte_address + scalar_offset;
}

bool ShaderGen5FormatLoadDescriptorSupported(const ShaderBufferResource& resource)
{
	return ShaderGen5BufferFormat(resource.Format()) != nullptr;
}

bool ShaderGen5StorageDescriptorSupported(const ShaderBufferResource& resource, ShaderStorageAccess access)
{
	if (access == ShaderStorageAccess::Raw)
	{
		return ShaderRawStorageDescriptorSupported(resource);
	}

	const bool four_component = resource.Stride() == 16 && resource.DstSelXYZW() == DstSel(4, 5, 6, 7) &&
	                            ShaderIsGen5FourComponent32BitBufferFormat(resource.Format());
	const bool one_component  = resource.Stride() == 4 &&
	                            (resource.DstSelXYZW() == DstSel(4, 0, 0, 1) || resource.DstSelXYZW() == DstSel(4, 0, 0, 0)) &&
	                            ShaderIsGen5SingleComponent32BitBufferFormat(resource.Format());
	return four_component || one_component;
}

ShaderStorageAccessEvidence ResolveShaderStorageAccessEvidence(bool code_available, ShaderStorageBindingSource source,
                                                               ShaderStorageAccess exact_match, ShaderStorageAccess unbased_match,
                                                               bool decoded_unknown, bool indirect_descriptor_use)
{
	if (!code_available)
	{
		return {ShaderStorageAccess::Unknown, ShaderStorageUnknownReason::CodeUnavailable, false, false, false};
	}
	if (exact_match != ShaderStorageAccess::Unknown)
	{
		return {exact_match, ShaderStorageUnknownReason::None, true, true, false};
	}
	if (unbased_match != ShaderStorageAccess::Unknown)
	{
		return {ShaderStorageAccess::Unknown, ShaderStorageUnknownReason::RegisterBaseMismatch, true, false, true};
	}
	const bool unreferenced_metadata = source == ShaderStorageBindingSource::MetadataSharp && !decoded_unknown &&
	                                   !indirect_descriptor_use;
	if (unreferenced_metadata)
	{
		return {ShaderStorageAccess::UnusedMetadata, ShaderStorageUnknownReason::None, true, false, false};
	}
	if (source == ShaderStorageBindingSource::MetadataSharp)
	{
		return {ShaderStorageAccess::Unknown, ShaderStorageUnknownReason::MetadataOnlyBinding, true, false, false};
	}
	return {ShaderStorageAccess::Unknown, ShaderStorageUnknownReason::NoMatchingInstruction, true, false, false};
}

void ExcludeUnusedMetadataStorage(ShaderStorageResources* resources, ShaderDynamicSLoadMappings* dynamic_sloads)
{
	EXIT_IF(resources == nullptr);

	int active_indices[ShaderStorageResources::BUFFERS_MAX] = {};
	for (int& index: active_indices)
	{
		index = -1;
	}
	int active_count = 0;
	for (int source = 0; source < resources->buffers_num; ++source)
	{
		if (resources->accesses[source] == ShaderStorageAccess::UnusedMetadata)
		{
			continue;
		}
		active_indices[source] = active_count;
		if (active_count != source)
		{
			resources->buffers[active_count]                 = resources->buffers[source];
			resources->usages[active_count]                  = resources->usages[source];
			resources->accesses[active_count]                = resources->accesses[source];
			resources->sources[active_count]                 = resources->sources[source];
			resources->unknown_reasons[active_count]         = resources->unknown_reasons[source];
			resources->code_available[active_count]          = resources->code_available[source];
			resources->exact_matches[active_count]           = resources->exact_matches[source];
			resources->unbased_matches[active_count]         = resources->unbased_matches[source];
			resources->decoded_unknown[active_count]          = resources->decoded_unknown[source];
			resources->indirect_descriptor_use[active_count] = resources->indirect_descriptor_use[source];
			resources->raw_vmem_oob_guarded[active_count]    = resources->raw_vmem_oob_guarded[source];
			resources->raw_smem_use[active_count]             = resources->raw_smem_use[source];
			resources->raw_tbuffer_use[active_count]          = resources->raw_tbuffer_use[source];
			resources->dword_loads_only[active_count]         = resources->dword_loads_only[source];
			resources->format_loads_only[active_count]        = resources->format_loads_only[source];
			resources->raw_smem_required_bytes[active_count]  = resources->raw_smem_required_bytes[source];
			resources->raw_smem_dynamic_offset[active_count]  = resources->raw_smem_dynamic_offset[source];
			resources->dynamic_sload[active_count]            = resources->dynamic_sload[source];
			resources->slots[active_count]                   = resources->slots[source];
			resources->start_register[active_count]           = resources->start_register[source];
			resources->extended[active_count]                 = resources->extended[source];
		}
		++active_count;
	}
	resources->buffers_num = active_count;
	if (dynamic_sloads == nullptr)
	{
		return;
	}
	// Scalar loads name their storage descriptor by list index, so they follow the compaction.
	for (auto& record: dynamic_sloads->records)
	{
		if (record.kind != ShaderDynamicSLoadResourceKind::StorageBuffer)
		{
			continue;
		}
		EXIT_IF(record.resource_index < 0 || record.resource_index >= ShaderStorageResources::BUFFERS_MAX ||
		        active_indices[record.resource_index] < 0);
		record.resource_index = active_indices[record.resource_index];
	}
}

bool ShaderIsNullMrtDoneFormat(ShaderInstructionFormat::Format format)
{
	switch (format)
	{
		case ShaderInstructionFormat::Mrt0OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt1OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt2OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt3OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt4OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt5OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt6OffOffComprVmDone:
		case ShaderInstructionFormat::Mrt7OffOffComprVmDone: return true;
		default: return false;
	}
}

uint32_t ShaderColorExportSourceComponent(uint32_t channel_order, uint32_t output_component)
{
	if (channel_order > HW::kColorExportOrderOneChannelAlpha) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: channel_order > 5 condition ignored (continuing)\n"); }
	if (output_component > 3) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: output_component > 3 condition ignored (continuing)\n"); }

	// The attachment VkFormat and image view own physical component order.
	// Shader exports remain logical RGBA; applying COMP_SWAP here as well would
	// swap the same components twice in render-to-texture feedback passes.
	// Only the two-channel ALT and one-channel ALT_REV swaps have no host format:
	// their second, respectively only, channel holds W.
	if (channel_order == HW::kColorExportOrderTwoChannelAlt && output_component == 1u)
	{
		return 3u;
	}
	if (channel_order == HW::kColorExportOrderOneChannelAlpha && output_component == 0u)
	{
		return 3u;
	}
	return output_component;
}

uint32_t ShaderGen5TextureBytesPerElement(uint32_t format)
{
	// Gen5 sampled image element size. Block-compressed formats use bytes per
	// compressed block after dimensions are converted to block elements.
	switch (format)
	{
		case 1: return 1;    // UFMT_8_UNORM
		case 5: return 1;    // UFMT_8_UINT
		case 7: return 2;    // UFMT_16_UNORM
		case 20: return 4;   // UFMT_32_UINT
		case 22: return 4;   // UFMT_32_FLOAT
		case 23: return 4;   // UFMT_16_16_UNORM
		case 27: return 4;   // UFMT_16_16_UINT
		case 29: return 4;   // UFMT_16_16_FLOAT
		case 11: return 2;   // UFMT_16_UINT
		case 13: return 2;   // UFMT_16_FLOAT
		case 14: return 2;   // UFMT_8_8_UNORM
		case 18: return 2;   // UFMT_8_8_UINT
		case 36: return 4;   // UFMT_10_11_11_FLOAT
		case 50: return 4;   // UFMT_2_10_10_10_UNORM
		case 56: return 4;   // UFMT_8_8_8_8_UNORM
		case 57: return 4;   // UFMT_8_8_8_8_SNORM
		case 60: return 4;   // UFMT_8_8_8_8_UINT
		case 62: return 8;   // UFMT_32_32_UINT
		case 64: return 8;   // UFMT_32_32_FLOAT
		case 65:             // UFMT_16_16_16_16_UNORM
		case 66:             // UFMT_16_16_16_16_SNORM
		case 67:             // UFMT_16_16_16_16_USCALED
		case 68:             // UFMT_16_16_16_16_SSCALED
		case 69:             // UFMT_16_16_16_16_UINT
		case 70:             // UFMT_16_16_16_16_SINT
		case 71: return 8;   // UFMT_16_16_16_16_FLOAT
		case 75:             // UFMT_32_32_32_32_UINT
		case 77: return 16;  // UFMT_32_32_32_32_FLOAT
		case 128: return 1;  // UFMT_8_SRGB
		case 129: return 2;  // UFMT_8_8_SRGB
		case 130: return 4;  // UFMT_8_8_8_8_SRGB
		case 132: return 4;  // UFMT_9_9_9_5_FLOAT, shared exponent
		case 133: return 2;  // UFMT_5_6_5_UNORM (raw T#, not historical catalog BC1)
		case 134: return 2;  // UFMT_1_5_5_5_UNORM
		case 169: return 8;  // UFMT_BC1_UNORM, 4x4 texels per block
		case 170: return 8;  // UFMT_BC1_SRGB, 4x4 texels per block
		case 171: return 16; // UFMT_BC2_UNORM, 4x4 texels per block
		case 172: return 16; // UFMT_BC2_SRGB, 4x4 texels per block
		case 173: return 16; // UFMT_BC3_UNORM, 4x4 texels per block
		case 174: return 16; // UFMT_BC3_SRGB, 4x4 texels per block
		case 175: return 8;  // UFMT_BC4_UNORM, 4x4 texels per block
		case 176: return 8;  // UFMT_BC4_SNORM, 4x4 texels per block
		case 177: return 16; // UFMT_BC5_UNORM, 4x4 texels per block
		case 178: return 16; // UFMT_BC5_SNORM, 4x4 texels per block
		case 179: return 16; // UFMT_BC6H_UFLOAT, 4x4 texels per block
		case 180: return 16; // UFMT_BC6H_SFLOAT, 4x4 texels per block
		case 181: return 16; // UFMT_BC7_UNORM, 4x4 texels per block
		case 182: return 16; // UFMT_BC7_SRGB, 4x4 texels per block
		default: return 0;
	}
}

bool ShaderGen5TextureIsBlockCompressed(uint32_t format)
{
	return format >= 169u && format <= 182u;
}

uint32_t ShaderGen5LinearTexturePitch(uint32_t width, uint32_t format)
{
	// GFX linear surfaces align each row of elements to 256 bytes. A block
	// compressed element is one 4x4 block, so the alignment applies to block
	// columns; the returned pitch is in texels.
	const uint32_t bpp = ShaderGen5TextureBytesPerElement(format);
	EXIT_IF(bpp == 0);
	const uint32_t align_elements = 256u / bpp;
	EXIT_IF(align_elements == 0);
	const uint32_t texels_per_element = ShaderGen5TextureIsBlockCompressed(format) ? 4u : 1u;
	const uint32_t elements           = std::max((width + texels_per_element - 1u) / texels_per_element, 1u);
	return ((elements + align_elements - 1u) / align_elements) * align_elements * texels_per_element;
}

uint32_t ShaderGen5ResolveLinearPitch(uint32_t width, uint32_t format, uint8_t type, uint32_t word4)
{
	// Provenance: RDNA2 SQ_IMG_RSRC 256-bit 1D/2D/2D-MSAA word4[13:0] = pitch-1.
	// Zero word4 denotes a 128-bit resource with implicit pitch = width.
	uint32_t pitch = width;
	if ((type == 8u || type == 9u || type == 14u) && word4 != 0u)
	{
		pitch = (word4 & 0x3FFFu) + 1u;
	}
	if (pitch < width)
	{
		pitch = width;
	}
	return ShaderGen5LinearTexturePitch(pitch, format);
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
