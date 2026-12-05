#include "Emulator/Graphics/Shader.h"

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"

#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Log.h"

#include "Emulator/Graphics/Objects/VulkanImageFormat.h"
#include "Emulator/Graphics/ShaderScalarLiveness.h"
#include "ShaderControlFlowGraph.h"
#include "ShaderNativeWaveInternal.h"
#include "ShaderStorageAnalysis.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <climits>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {
namespace {

// Host bound on table offsets (16 KiB): snapshots cover only the dwords a shader loads,
// and guest tables keep descriptors after their constants.
constexpr uint32_t kMaxSrtPointerTableDwords = 4096u;

} // namespace

int ShaderFindImageSampledTextureDescriptor(const ShaderInstruction& inst, const ShaderBindResources& bind,
	                                        int user_data_register_base)
{
	if (inst.src_num < 2 || inst.src[1].type != ShaderOperandType::Sgpr || inst.src[1].size != 8)
	{
		return -1;
	}
	const int texture_register = inst.src[1].register_id;
	// A mapped load replaces the initial descriptor in this SGPR home.
	// Its recorded consumer lifetime takes precedence over the initial binding.
	for (uint32_t mapping = 0; mapping < bind.dynamic_sloads.records.Size(); ++mapping)
	{
		const auto& record = bind.dynamic_sloads.records.At(mapping);
		if (record.kind != ShaderDynamicSLoadResourceKind::Texture || record.destination_register != texture_register ||
		    inst.pc <= record.instruction_pc || inst.pc > record.last_consumer_pc)
		{
			continue;
		}
		const int index = record.resource_index;
		if (index >= 0 && index < bind.textures2D.textures_num && bind.textures2D.desc[index].usage == ShaderTextureUsage::ReadOnly)
		{
			return index;
		}
	}
	for (int index = 0; index < bind.textures2D.textures_num; ++index)
	{
		const auto& descriptor = bind.textures2D.desc[index];
		if (descriptor.usage == ShaderTextureUsage::ReadOnly && !descriptor.dynamic_sload &&
		    descriptor.start_register + user_data_register_base == texture_register)
		{
			return index;
		}
	}
	for (const auto& copied: bind.copied_image_descriptors)
	{
		if (copied.consumer_pc == inst.pc && copied.texture_index >= 0)
		{
			return copied.texture_index;
		}
	}
	// Every record of a heap read binds a texture of one class; the first stands for all.
	for (const auto& heap: bind.heap_textures)
	{
		if (heap.consumer_pc == inst.pc)
		{
			return heap.texture_index;
		}
	}
	return -1;
}

int ShaderFindImageSamplerDescriptor(const ShaderInstruction& inst, const ShaderBindResources& bind,
	                                 int user_data_register_base)
{
	if (inst.src_num < 3 || inst.src[2].type != ShaderOperandType::Sgpr || inst.src[2].size != 4)
	{
		return -1;
	}
	const int sampler_register = inst.src[2].register_id;
	// A mapped load replaces the initial descriptor in this SGPR home.
	// Its recorded consumer lifetime takes precedence over the initial binding.
	for (uint32_t mapping = 0; mapping < bind.dynamic_sloads.records.Size(); ++mapping)
	{
		const auto& record = bind.dynamic_sloads.records.At(mapping);
		if (record.kind != ShaderDynamicSLoadResourceKind::Sampler || record.destination_register != sampler_register ||
		    inst.pc <= record.instruction_pc || inst.pc > record.last_consumer_pc)
		{
			continue;
		}
		const int index = record.resource_index;
		if (index >= 0 && index < bind.samplers.samplers_num)
		{
			return index;
		}
	}
	for (int index = 0; index < bind.samplers.samplers_num; ++index)
	{
		if (!bind.samplers.dynamic_sload[index] && bind.samplers.start_register[index] + user_data_register_base == sampler_register)
		{
			return index;
		}
	}
	for (const auto& copied: bind.copied_image_descriptors)
	{
		if (copied.consumer_pc == inst.pc && copied.sampler_index >= 0)
		{
			return copied.sampler_index;
		}
	}
	for (const auto& constant: bind.constant_samplers)
	{
		if (constant.consumer_pc == inst.pc)
		{
			return constant.sampler_index;
		}
	}
	return -1;
}

void ShaderAssociateSampledTextureSamplers(const ShaderCode& code, ShaderBindResources* bind, int user_data_register_base,
                                           const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr);
	ShaderCollectCopiedImageDescriptors(code, bind, user_data_register_base, memo);
	for (int index = 0; index < bind->textures2D.textures_num; ++index)
	{
		bind->textures2D.desc[index].sampler_indices_mask = 0u;
	}
	const ShaderInstructionIndices direct  = memo == nullptr ? ShaderIndexInstructions(code) : ShaderInstructionIndices {};
	const auto&                    indices = memo != nullptr ? memo->InstructionIndices(code) : direct;
	for (const uint32_t instruction: indices.image_samplers)
	{
		const auto& inst          = code.GetInstructions().At(instruction);
		const int texture_index = ShaderFindImageSampledTextureDescriptor(inst, *bind, user_data_register_base);
		const int sampler_index = ShaderFindImageSamplerDescriptor(inst, *bind, user_data_register_base);
		if (texture_index < 0 || sampler_index < 0 || sampler_index >= 16)
		{
			continue;
		}
		const auto sampler_bit = static_cast<uint16_t>(1u << sampler_index);
		bind->textures2D.desc[texture_index].sampler_indices_mask |= sampler_bit;
		// A heap read samples the texture of whichever record it reached.
		for (const auto& heap: bind->heap_textures)
		{
			if (heap.consumer_pc == inst.pc)
			{
				bind->textures2D.desc[heap.texture_index].sampler_indices_mask |= sampler_bit;
			}
		}
	}
}



bool Gen5HasEudPointer(const ShaderUserData* user_data)
{
	// An explicit EUD pointer can coexist with direct SRT data. The SRT size
	// describes a separate region; it does not turn this pointer into a V#.
	return user_data != nullptr && user_data->direct_resource_offset != nullptr && user_data->eud_size_dw != 0 &&
	       user_data->direct_resource_count > k_gen5_eud_direct_type && user_data->direct_resource_offset[k_gen5_eud_direct_type] != 0xffff;
}

void ShaderReportMissingGen5EudPointer(const ShaderUserData* user_data, int reg, int user_sgpr_num)
{
	static std::atomic_uint32_t reports {0};
	if (reports.fetch_add(1, std::memory_order_relaxed) >= 8u)
	{
		return;
	}
	KYTY_LOG_DEBUG( "KYTY_SHADER_EUD_NULL reg=%d user_sgpr=%d eud_dw=%u direct_count=%u\n", reg, user_sgpr_num,
	             user_data != nullptr ? user_data->eud_size_dw : 0u, user_data != nullptr ? user_data->direct_resource_count : 0u);
}

// The EUD sharp namespace begins at ABI slot 0x20. Wider user-SGPR windows can
// push that boundary forward, but a narrow window must not reinterpret
// S#@0x20 as an offset from slot 0x10 (14 → 16). Captured PS and CS layouts
// both map S#@0x20 to eud[0].
int ShaderGen5EudOffsetBase(int user_sgpr_num)
{
	if (user_sgpr_num <= 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: user_sgpr_num <= 0 condition ignored (continuing)\n"); }
	constexpr int abi_eud_offset_base = 0x20;
	const int     rounded_user_sgprs  = (user_sgpr_num + 3) & ~3;
	return (rounded_user_sgprs > abi_eud_offset_base ? rounded_user_sgprs : abi_eud_offset_base);
}

uint32_t ShaderResolveGen5UserSgprCount(uint32_t declared_count, uint32_t written_count, uint16_t eud_size_dw)
{
	// Some Gen5 compute packets leave USER_SGPR at zero while writing an EUD
	// pointer through COMPUTE_USER_DATA. EUD metadata is the evidence that the
	// written window is part of this shader's ABI; without it, zero remains zero.
	if (declared_count != 0 || eud_size_dw == 0)
	{
		return declared_count;
	}
	return written_count;
}

bool Gen5SharpNeedsEud(int offset_dw, int dwords, int user_sgpr_num)
{
	return offset_dw < 0 || offset_dw + dwords > user_sgpr_num;
}

// ShaderGet* extended path indexes extended_buffer[start - 16]. Remap a Gen5
// sharp offset so that eud[0] is addressed as start=16.
int Gen5EudApiIndex(int offset_dw, int user_sgpr_num)
{
	const int eud_base = ShaderGen5EudOffsetBase(user_sgpr_num);
	if (offset_dw < eud_base) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: offset_dw < eud_base condition ignored (continuing)\n"); }
	return 16 + (offset_dw - eud_base);
}

static uint32_t Gen5SharpUserSgprDword(int offset_dw, int user_sgpr_num, const HW::UserSgprInfo& user_sgpr, const uint32_t* extended_buffer)
{
	if (offset_dw < user_sgpr_num)
	{
		return user_sgpr.value[offset_dw];
	}
	if (extended_buffer == nullptr) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: extended_buffer == nullptr condition ignored (continuing)\n"); }
	const int eud_base = ShaderGen5EudOffsetBase(user_sgpr_num);
	if (offset_dw < eud_base) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: offset_dw < eud_base condition ignored (continuing)\n"); }
	return extended_buffer[offset_dw - eud_base];
}

// Gen5 texture type nibble: 8 = 1D, 9 = 2D, 10 = 3D, 12 = 1D array, 13 = 2D array. SizeFlag clear
// selects an 8-dword T#; other type values in this path are 4-dword V#.
static bool Gen5SharpIsImageDescriptor(int offset_dw, int user_sgpr_num, const HW::UserSgprInfo& user_sgpr, const uint32_t* extended_buffer)
{
	const uint32_t word3 = Gen5SharpUserSgprDword(offset_dw + 3, user_sgpr_num, user_sgpr, extended_buffer);
	const uint8_t  type  = static_cast<uint8_t>((word3 >> 28u) & 0xFu);
	return ShaderGen5TextureTypeIsImage(type);
}

bool Gen5SharpUseTextureDescriptor(bool size_flag, int offset_dw, int user_sgpr_num, const HW::UserSgprInfo& user_sgpr,
                                          const uint32_t* extended_buffer)
{
	return !size_flag && Gen5SharpIsImageDescriptor(offset_dw, user_sgpr_num, user_sgpr, extended_buffer);
}

bool Gen5CodeUnavailableDirectResourceLooksStorage(const HW::UserSgprInfo& user_sgpr, int reg)
{
	if (reg < 0 || reg + 3 >= HW::UserSgprInfo::SGPRS_MAX)
	{
		return false;
	}

	ShaderBufferResource resource;
	resource.fields[0] = user_sgpr.value[reg + 0];
	resource.fields[1] = user_sgpr.value[reg + 1];
	resource.fields[2] = user_sgpr.value[reg + 2];
	resource.fields[3] = user_sgpr.value[reg + 3];

	if (resource.Base48() == 0 && resource.NumRecords() == 0)
	{
		return false;
	}

	// Without instructions there is no evidence that this descriptor is a raw
	// byte-addressed resource. Keep that discovery path conservative so random
	// user SGPR data is not bound as a storage buffer.
	const bool conservative_raw = resource.Stride() != 0 && (resource.Stride() & 0x3u) == 0;
	return conservative_raw ||
	       ShaderGen5StorageDescriptorSupported(resource, ShaderStorageAccess::Typed);
}

bool ShaderInstructionIsScalarBufferLoad(const ShaderInstruction& inst)
{
	switch (inst.type)
	{
		case ShaderInstructionType::SBufferLoadDword:
		case ShaderInstructionType::SBufferLoadDwordx2:
		case ShaderInstructionType::SBufferLoadDwordx4:
		case ShaderInstructionType::SBufferLoadDwordx8:
		case ShaderInstructionType::SBufferLoadDwordx16: return true;
		default: return false;
	}
}

static bool ShaderTryGetDwordOffset(const ShaderOperand& operand, int* offset_dw)
{
	EXIT_IF(offset_dw == nullptr);
	if (operand.type != ShaderOperandType::IntegerInlineConstant && operand.type != ShaderOperandType::LiteralConstant)
	{
		return false;
	}
	if ((operand.constant.u & 3u) != 0u || operand.constant.u > static_cast<uint32_t>(INT_MAX))
	{
		return false;
	}
	*offset_dw = static_cast<int>(operand.constant.u >> 2u);
	return true;
}

static bool ShaderGetSmemConstantDwordOffset(const ShaderInstruction& instruction, int* offset_dw)
{
	int source_offset_dw = 0;
	if (offset_dw == nullptr || instruction.src_num < 2 || !ShaderTryGetDwordOffset(instruction.src[1], &source_offset_dw))
	{
		return false;
	}
	const int64_t byte_offset = static_cast<int64_t>(source_offset_dw) * static_cast<int64_t>(sizeof(uint32_t)) +
	                            static_cast<int64_t>(instruction.smem_imm_offset);
	if (byte_offset < 0 || (byte_offset & (sizeof(uint32_t) - 1)) != 0 ||
	    byte_offset / static_cast<int64_t>(sizeof(uint32_t)) > INT_MAX)
	{
		return false;
	}
	*offset_dw = static_cast<int>(byte_offset / static_cast<int64_t>(sizeof(uint32_t)));
	return true;
}

// Materialize the entry table only while both shader pointer words retain
// the API pair's entry values on every incoming path.
static bool ShaderMatchesEudPointer(const ShaderOperand& source, int pointer_register, int user_data_register_base,
                                    const std::bitset<kShaderScalarLivenessSgprs>& entry_values)
{
	return source.type == ShaderOperandType::Sgpr && source.size == 2 && pointer_register >= 0 &&
	       user_data_register_base >= 0 && source.register_id >= user_data_register_base &&
	       source.register_id < kShaderScalarLivenessSgprs - 1 &&
	       source.register_id - user_data_register_base == pointer_register &&
	       entry_values.test(static_cast<size_t>(source.register_id)) &&
	       entry_values.test(static_cast<size_t>(source.register_id + 1));
}

static bool ShaderGen5EudAddRequiredSpan(uint32_t offset_dw, uint32_t dwords, uint32_t* required_end_dw)
{
	if (required_end_dw == nullptr || dwords == 0u || dwords > SHADER_GEN5_EUD_MAX_DWORDS ||
	    offset_dw > SHADER_GEN5_EUD_MAX_DWORDS - dwords)
	{
		return false;
	}
	const uint32_t end_dw = offset_dw + dwords;
	*required_end_dw = std::max(*required_end_dw, end_dw);
	return true;
}

static bool ShaderGen5EudAddSharpSpan(int offset_dw, int dwords, int user_sgpr_num, int eud_base,
                                      uint32_t* required_end_dw)
{
	if (offset_dw < 0 || dwords <= 0)
	{
		return false;
	}
	if (offset_dw <= user_sgpr_num - dwords)
	{
		return true;
	}
	// A descriptor may live wholly in user SGPRs or wholly in EUD. No guest
	// contract establishes a descriptor that straddles those two windows.
	if (offset_dw < eud_base)
	{
		return false;
	}
	return ShaderGen5EudAddRequiredSpan(static_cast<uint32_t>(offset_dw - eud_base), static_cast<uint32_t>(dwords),
	                                    required_end_dw);
}

bool ShaderGen5EudRequiredEndDwords(const ShaderUserData* user_data, int user_sgpr_num, int eud_pointer_register, const ShaderCode* code,
                                    int user_data_register_base, uint32_t* required_end_dw, const ShaderScalarFlow* scalar_flow,
                                    const ShaderCodeResourceMemo* memo)
{
	if (user_data == nullptr || required_end_dw == nullptr || user_sgpr_num < 0 ||
	    user_sgpr_num > HW::UserSgprInfo::SGPRS_MAX || eud_pointer_register < 0 ||
	    eud_pointer_register > user_sgpr_num - 2 || user_data_register_base < 0 || user_data->eud_size_dw == 0u)
	{
		return false;
	}

	uint32_t required = user_data->eud_size_dw;
	const int eud_base = ShaderGen5EudOffsetBase(user_sgpr_num);
	for (uint32_t category = 0; category < 4u; ++category)
	{
		const uint16_t count = user_data->sharp_resource_count[category];
		if (count == 0u)
		{
			continue;
		}
		// API slots can be empty or share a descriptor. Their uint16_t count
		// is not a count of distinct four-dword allocations; bound actual spans.
		if (user_data->sharp_resource_offset[category] == nullptr)
		{
			return false;
		}
		for (uint16_t slot = 0; slot < count; ++slot)
		{
			const auto& sharp = user_data->sharp_resource_offset[category][slot];
			if (sharp.offset_dw != 0x7fffu &&
			    !ShaderGen5EudAddSharpSpan(sharp.offset_dw, 4, user_sgpr_num, eud_base, &required))
			{
				return false;
			}
		}
	}

	if (code != nullptr)
	{
		std::shared_ptr<const ShaderScalarFlow> computed_flow;
		if (scalar_flow == nullptr)
		{
			computed_flow = ShaderScalarFlowOf(*code);
		}
		const auto* flow = scalar_flow != nullptr ? scalar_flow : computed_flow.get();
		const auto& entry_values = flow->holding_entry_value;
		const ShaderInstructionIndices direct       = memo == nullptr ? ShaderIndexInstructions(*code) : ShaderInstructionIndices {};
		const auto&                    indices      = memo != nullptr ? memo->InstructionIndices(*code) : direct;
		for (const uint32_t index: indices.descriptor_loads)
		{
			if (index >= entry_values.size())
			{
				break;
			}
			const auto& inst = code->GetInstructions().At(index);
			const int   dwords = inst.type == ShaderInstructionType::SLoadDwordx4 ? 4 : 8;
			if (inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != dwords || inst.src_num < 2 ||
			    !ShaderMatchesEudPointer(inst.src[0], eud_pointer_register, user_data_register_base, entry_values[index]))
			{
				continue;
			}
			int source_offset_dw = 0;
			if (ShaderGetSmemConstantDwordOffset(inst, &source_offset_dw) &&
			    !ShaderGen5EudAddRequiredSpan(static_cast<uint32_t>(source_offset_dw), static_cast<uint32_t>(dwords), &required))
			{
				return false;
			}
		}
	}

	*required_end_dw = required;
	return true;
}

bool ShaderGen5EudExpandEndDwordsForSharpImages(const ShaderUserData* user_data, int user_sgpr_num,
                                                 const uint32_t* eud_snapshot, uint32_t snapshot_dwords,
                                                 uint32_t* required_end_dw)
{
	if (user_data == nullptr || eud_snapshot == nullptr || required_end_dw == nullptr || user_sgpr_num < 0 ||
	    user_sgpr_num > HW::UserSgprInfo::SGPRS_MAX || snapshot_dwords == 0u ||
	    snapshot_dwords > SHADER_GEN5_EUD_MAX_DWORDS || *required_end_dw > snapshot_dwords)
	{
		return false;
	}

	uint32_t required = *required_end_dw;
	const int eud_base = ShaderGen5EudOffsetBase(user_sgpr_num);
	for (uint32_t category = 0; category < 2u; ++category)
	{
		const uint16_t count = user_data->sharp_resource_count[category];
		if (count == 0u)
		{
			continue;
		}
		if (user_data->sharp_resource_offset[category] == nullptr)
		{
			return false;
		}
		for (uint16_t slot = 0; slot < count; ++slot)
		{
			const auto& sharp = user_data->sharp_resource_offset[category][slot];
			if (sharp.offset_dw == 0x7fffu || sharp.size != 0u || sharp.offset_dw <= user_sgpr_num - 4)
			{
				continue;
			}
			if (sharp.offset_dw < eud_base)
			{
				return false;
			}
			const uint32_t table_offset = static_cast<uint32_t>(sharp.offset_dw - eud_base);
			if (table_offset > snapshot_dwords || snapshot_dwords - table_offset < 4u)
			{
				return false;
			}
			const uint8_t type = static_cast<uint8_t>((eud_snapshot[table_offset + 3u] >> 28u) & 0xfu);
			const bool is_image = ShaderGen5TextureTypeIsImage(type);
			if (is_image && !ShaderGen5EudAddRequiredSpan(table_offset, 8u, &required))
			{
				return false;
			}
		}
	}

	*required_end_dw = required;
	return true;
}

static bool ShaderInstructionReadsSgprRange(const ShaderInstruction& inst, int start_register, int registers_num)
{
	for (int source = 0; source < inst.src_num; ++source)
	{
		if (ShaderOperandOverlapsSgprRange(inst.src[source], start_register, registers_num))
		{
			return true;
		}
	}
	for (int source = 0; source < inst.mimg_address_num; ++source)
	{
		if (ShaderOperandOverlapsSgprRange(inst.mimg_address[source], start_register, registers_num))
		{
			return true;
		}
	}
	return false;
}

static bool ShaderInstructionWritesSgprRange(const ShaderInstruction& inst, int start_register, int registers_num)
{
	return ShaderOperandOverlapsSgprRange(inst.dst, start_register, registers_num) ||
	       ShaderOperandOverlapsSgprRange(inst.dst2, start_register, registers_num);
}

// The mapping scan accepts only consumers between the load and its last
// consumer, so every reader of the destination range in that window is one.
bool ShaderDynamicSLoadScalarSpan(const ShaderCode& code, const ShaderDynamicSLoadMapping& mapping, uint64_t* required_bytes)
{
	EXIT_IF(required_bytes == nullptr);
	bool dynamic_offset = false;
	bool found          = false;
	for (const auto& inst: code.GetInstructions())
	{
		if (inst.pc <= mapping.instruction_pc || inst.pc > mapping.last_consumer_pc ||
		    !ShaderInstructionReadsSgprRange(inst, mapping.destination_register, mapping.dword_count))
		{
			continue;
		}
		const bool scalar_consumer = ShaderInstructionIsScalarBufferLoad(inst) && inst.src[0].type == ShaderOperandType::Sgpr &&
		                             inst.src[0].register_id == mapping.destination_register;
		if (!scalar_consumer)
		{
			return false;
		}
		found = true;
		ShaderAccumulateScalarBufferLoadSpan(inst, required_bytes, &dynamic_offset);
	}
	return found && !dynamic_offset;
}

ShaderDynamicSLoadSpan ShaderCodeResourceMemo::DynamicSLoadScalarSpan(const ShaderCode&                code,
                                                                     const ShaderDynamicSLoadMapping& mapping) const
{
	const auto key = std::make_tuple(mapping.instruction_pc, mapping.last_consumer_pc, mapping.destination_register, mapping.dword_count);
	{
		std::shared_lock<std::shared_mutex> lock(m_mutex);
		if (const auto it = m_dynamic_sload_spans.find(key); it != m_dynamic_sload_spans.end())
		{
			return it->second;
		}
	}
	ShaderDynamicSLoadSpan span {};
	span.exact = ShaderDynamicSLoadScalarSpan(code, mapping, &span.required_bytes);
	std::unique_lock<std::shared_mutex> lock(m_mutex);
	m_dynamic_sload_spans.emplace(key, span);
	return span;
}

ShaderDynamicSLoadSpan AnalyzeShaderDynamicSLoadSpan(const ShaderCode& code, const ShaderDynamicSLoadMapping& mapping,
                                                     const ShaderCodeResourceMemo* memo)
{
	if (memo != nullptr)
	{
		return memo->DynamicSLoadScalarSpan(code, mapping);
	}
	ShaderDynamicSLoadSpan span {};
	span.exact = ShaderDynamicSLoadScalarSpan(code, mapping, &span.required_bytes);
	return span;
}

static bool ShaderStorageResourcesEqual(const ShaderBufferResource& first, const ShaderBufferResource& second)
{
	for (int field = 0; field < 4; ++field)
	{
		if (first.fields[field] != second.fields[field])
		{
			return false;
		}
	}
	return true;
}

static bool ShaderTextureResourcesEqual(const ShaderTextureResource& first, const ShaderTextureResource& second)
{
	for (int field = 0; field < 8; ++field)
	{
		if (first.fields[field] != second.fields[field])
		{
			return false;
		}
	}
	return true;
}

// A loaded T# shares a resource only with one read from the same table words. Merging
// equal descriptors from different words would make the resource layout, and with it
// the shader identity, depend on the guest's data instead of its program.
static bool ShaderTextureBindingMatches(const ShaderTextureDescriptor& descriptor, ShaderTextureUsage usage,
                                        State::ImageSampleOperation operation, const ShaderTextureResource& resource)
{
	return descriptor.usage == usage && descriptor.sample_operation == operation && ShaderTextureResourcesEqual(descriptor.texture, resource);
}

static bool ShaderSamplerResourcesEqual(const ShaderSamplerResource& first, const ShaderSamplerResource& second)
{
	for (int field = 0; field < 4; ++field)
	{
		if (first.fields[field] != second.fields[field])
		{
			return false;
		}
	}
	return true;
}

static bool ShaderAddDynamicSLoadMapping(ShaderDynamicSLoadMappings* mappings, ShaderDynamicSLoadResourceKind kind, int resource_index,
                                         const ShaderInstruction& sload, int offset_dw, int dword_count, int resource_field_offset,
                                         uint32_t last_consumer_pc, bool raw_vmem_oob_guarded, uint32_t instruction_count)
{
	EXIT_IF(mappings == nullptr);
	if (sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != dword_count) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != dword_count condition ignored (continuing)\n"); }
	auto& records = mappings->records;
	for (uint32_t mapping = 0; mapping < records.Size(); ++mapping)
	{
		// One load can hold several descriptors: records of one PC must cover
		// disjoint dword ranges, and an equal record is the same mapping again.
		const auto& existing = records.At(mapping);
		if (existing.instruction_pc != sload.pc)
		{
			continue;
		}
		const bool disjoint = offset_dw + dword_count <= existing.offset_dw || existing.offset_dw + existing.dword_count <= offset_dw;
		if (disjoint)
		{
			continue;
		}
		const bool same = existing.kind == kind && existing.resource_index == resource_index && existing.offset_dw == offset_dw &&
		                  existing.dword_count == dword_count && existing.resource_field_offset == resource_field_offset &&
		                  existing.raw_vmem_oob_guarded == raw_vmem_oob_guarded;
		if (same && last_consumer_pc > existing.last_consumer_pc)
		{
			records[mapping].last_consumer_pc = last_consumer_pc;
		}
		return same;
	}
	if (records.Size() >= instruction_count)
	{
		return false;
	}

	ShaderDynamicSLoadMapping record {};
	record.kind                  = kind;
	record.resource_index        = resource_index;
	record.destination_register  = sload.dst.register_id;
	record.instruction_pc        = sload.pc;
	record.offset_dw             = offset_dw;
	record.dword_count           = dword_count;
	record.resource_field_offset = resource_field_offset;
	record.last_consumer_pc      = last_consumer_pc;
	record.raw_vmem_oob_guarded  = raw_vmem_oob_guarded;
	records.Add(record);
	return true;
}

static void ShaderCountStorageUsage(ShaderParsedUsage* info, ShaderStorageUsage usage, int delta)
{
	switch (usage)
	{
		case ShaderStorageUsage::Constant: info->storage_buffers_constant += delta; break;
		case ShaderStorageUsage::ReadOnly: info->storage_buffers_readonly += delta; break;
		case ShaderStorageUsage::ReadWrite: info->storage_buffers_readwrite += delta; break;
		default: break;
	}
}

static int ShaderAddDynamicStorageRow(ShaderBindResources* bind, ShaderParsedUsage* info, const ShaderBufferResource& resource,
                                      ShaderStorageUsage usage, int slot, int start_register, bool* added_resource);

static bool ShaderAddDynamicScalarStorageResource(ShaderBindResources* bind, ShaderParsedUsage* info,
	                                               const ShaderInstruction& sload, int offset_dw, ShaderStorageUsage usage,
	                                               uint32_t last_consumer_pc, bool raw_vmem_oob_guarded,
	                                               const uint32_t* extended_buffer, uint32_t instruction_count,
	                                               bool* added_resource)
{
	EXIT_IF(bind == nullptr || info == nullptr || extended_buffer == nullptr || added_resource == nullptr);
	if (sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != 4) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != 4 condition ignored (continuing)\n"); }
	*added_resource = false;

	ShaderBufferResource resource {};
	for (int field = 0; field < 4; ++field)
	{
		resource.fields[field] = extended_buffer[offset_dw + field];
	}
	// Null EUD slots are common (unused sharp left zeroed). Static metadata rejects
	// them and lowers S_BUFFER via zero_sbuffer. Dynamic S_LOAD consumers still need
	// a mapping so the S_LOAD rewrites and the later AlwaysOutOfBounds path register
	// zero_sbuffer for the destination; PrepareStorageBuffers binds an empty carrier.
	const int storage_index = ShaderAddDynamicStorageRow(bind, info, resource, usage, offset_dw, sload.dst.register_id, added_resource);
	if (storage_index < 0)
	{
		return false;
	}
	return ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::StorageBuffer, storage_index, sload,
	                                    offset_dw, 4, 0, last_consumer_pc, raw_vmem_oob_guarded, instruction_count);
}

// The storage row of a descriptor a dynamic S_LOAD materializes, added when no
// equal row exists; -1 when the table is full.
static int ShaderAddDynamicStorageRow(ShaderBindResources* bind, ShaderParsedUsage* info, const ShaderBufferResource& resource,
                                      ShaderStorageUsage usage, int slot, int start_register, bool* added_resource)
{
	auto& resources = bind->storage_buffers;
	int storage_index = -1;
	for (int index = 0; index < resources.buffers_num; ++index)
	{
		if (ShaderStorageResourcesEqual(resources.buffers[index], resource))
		{
			storage_index = index;
			break;
		}
	}
	if (storage_index < 0)
	{
		if (resources.buffers_num >= ShaderStorageResources::BUFFERS_MAX)
		{
			return -1;
		}
		storage_index                           = resources.buffers_num++;
		resources.buffers[storage_index]        = resource;
		resources.usages[storage_index]         = usage;
		resources.sources[storage_index]        = ShaderStorageBindingSource::DynamicScalarLoad;
		resources.slots[storage_index]          = slot;
		resources.start_register[storage_index] = start_register;
		resources.extended[storage_index]       = false;
		resources.dynamic_sload[storage_index]  = true;
		*added_resource                         = true;
		ShaderCountStorageUsage(info, usage, 1);
	} else if (usage == ShaderStorageUsage::ReadWrite && resources.usages[storage_index] != ShaderStorageUsage::ReadWrite)
	{
		// Equal descriptors can be loaded at several PCs. A later store must
		// retain writable backing even when the first consumer only read it.
		ShaderCountStorageUsage(info, resources.usages[storage_index], -1);
		resources.usages[storage_index] = ShaderStorageUsage::ReadWrite;
		ShaderCountStorageUsage(info, ShaderStorageUsage::ReadWrite, 1);
	}
	return storage_index;
}

static bool ShaderAddDynamicTextureResource(ShaderBindResources* bind, const ShaderInstruction& sload, int offset_dw,
	                                         uint32_t last_consumer_pc, ShaderTextureUsage usage,
	                                         State::ImageSampleOperation operation,
	                                         ShaderGen5SampledTextureShape sampled_shape, bool sampled_shape_known,
	                                         const HW::UserSgprInfo& user_sgpr, const uint32_t* extended_buffer,
	                                         uint32_t instruction_count, bool* added_resource)
{
	EXIT_IF(bind == nullptr || extended_buffer == nullptr || added_resource == nullptr);
	if (sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != 8 || usage == ShaderTextureUsage::Unknown) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != 8 || usage == ShaderTextureUsage::Unknown condition ignored (continuing)\n"); }
	*added_resource = false;

	ShaderTextureResource resource {};
	for (int field = 0; field < 8; ++field)
	{
		resource.fields[field] = extended_buffer[offset_dw + field];
	}
	// A loaded descriptor of buffer type binds no image; its reads return zero
	// like a user-data one (see CollectZeroImageResources).
	// The ISA defines an all-zero resource as unbound: its stores are discarded.
	const bool unbound_store = usage == ShaderTextureUsage::ReadWrite &&
	                           std::all_of(std::begin(resource.fields), std::end(resource.fields), [](uint32_t word) { return word == 0; });
	if ((usage == ShaderTextureUsage::ReadOnly && !ShaderGen5TextureTypeIsImage(resource.Type())) || unbound_store)
	{
		ShaderAddLoadedZeroImageResource(&bind->zero_image_resources, sload.dst.register_id, sload.pc, last_consumer_pc);
		ShaderAddZeroDescriptorLoad(&bind->zero_descriptor_loads, sload.pc, sload.dst.register_id, 8);
		return true;
	}
	operation = ShaderTextureSampleOperation(resource, operation);

	sampled_shape_known = sampled_shape_known && ShaderGen5InstructionShapeAppliesToType(resource.Type(), sampled_shape);
	int texture_index = -1;
	for (int index = 0; index < bind->textures2D.textures_num; ++index)
	{
		const auto& descriptor = bind->textures2D.desc[index];
		const bool  shape_matches = usage != ShaderTextureUsage::ReadOnly || !sampled_shape_known ||
		                            ShaderResolvedSampledTextureShape(descriptor) == sampled_shape;
		// Extended descriptors, static or loaded, name their EUD words by start register.
		const bool same_words = descriptor.extended && descriptor.start_register == offset_dw + 16;
		if (shape_matches && same_words && ShaderTextureBindingMatches(descriptor, usage, operation, resource))
		{
			texture_index = index;
			break;
		}
	}
	if (texture_index < 0)
	{
		if (bind->textures2D.textures_num >= ShaderTextureResources::RES_MAX)
		{
			return false;
		}
		texture_index = bind->textures2D.textures_num;
		ShaderGetTextureBuffer(&bind->textures2D, nullptr, offset_dw + 16, offset_dw, usage, user_sgpr, extended_buffer);
		bind->textures2D.desc[texture_index].sample_operation = operation;
		bind->textures2D.desc[texture_index].dynamic_sload = true;
		if (usage == ShaderTextureUsage::ReadOnly && sampled_shape_known)
		{
			ShaderSetSampledTextureInstructionShape(&bind->textures2D, texture_index, sampled_shape);
		}
		*added_resource = true;
	}

	return ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::Texture, texture_index, sload, offset_dw, 8,
	                                    0, last_consumer_pc, false, instruction_count);
}

static bool ShaderAddDynamicSamplerResource(ShaderBindResources* bind, const ShaderInstruction& sload, int offset_dw,
	                                         uint32_t last_consumer_pc, State::ImageSampleOperation operation,
	                                         const HW::UserSgprInfo& user_sgpr,
	                                         const uint32_t* extended_buffer, uint32_t instruction_count,
	                                         bool* added_resource)
{
	EXIT_IF(bind == nullptr || extended_buffer == nullptr || added_resource == nullptr);
	if (sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != 4) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != 4 condition ignored (continuing)\n"); }
	*added_resource = false;

	ShaderSamplerResource resource {};
	for (int field = 0; field < 4; ++field)
	{
		resource.fields[field] = extended_buffer[offset_dw + field];
	}

	int sampler_index = -1;
	for (int index = 0; index < bind->samplers.samplers_num; ++index)
	{
		if (ShaderSamplerResourcesEqual(bind->samplers.samplers[index], resource) && bind->samplers.operations[index] == operation)
		{
			sampler_index = index;
			break;
		}
	}
	if (sampler_index < 0)
	{
		if (bind->samplers.samplers_num >= ShaderSamplerResources::RES_MAX)
		{
			return false;
		}
		sampler_index = bind->samplers.samplers_num;
		ShaderGetSampler(&bind->samplers, nullptr, offset_dw + 16, offset_dw, user_sgpr, extended_buffer);
		bind->samplers.operations[sampler_index]    = operation;
		bind->samplers.dynamic_sload[sampler_index] = true;
		*added_resource                             = true;
	}

	return ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::Sampler, sampler_index, sload, offset_dw, 4,
	                                    0, last_consumer_pc, false, instruction_count);
}

struct ShaderSplitTextureLoad
{
	const ShaderInstruction* instruction = nullptr;
	int                      offset_dw   = 0;
};

static bool ShaderTryGetExtendedLoadOffset(const ShaderInstruction& load, const ShaderBindResources& bind, int dword_count,
                                           uint16_t eud_size_dw, int user_data_register_base,
                                           const std::bitset<kShaderScalarLivenessSgprs>& entry_values, int* offset_dw)
{
	if (offset_dw == nullptr || load.dst.type != ShaderOperandType::Sgpr || load.dst.size != dword_count || load.src_num < 2)
	{
		return false;
	}
	if (!ShaderMatchesEudPointer(load.src[0], bind.extended.start_register, user_data_register_base, entry_values))
	{
		return false;
	}
	if (!ShaderGetSmemConstantDwordOffset(load, offset_dw) || *offset_dw < 0)
	{
		return false;
	}
	const uint32_t span_dw = static_cast<uint32_t>(dword_count);
	return span_dw <= SHADER_GEN5_EUD_MAX_DWORDS &&
	       static_cast<uint32_t>(*offset_dw) <= SHADER_GEN5_EUD_MAX_DWORDS - span_dw &&
	       ShaderGen5EudSpanAllowed(16 + *offset_dw, dword_count, eud_size_dw);
}

// Walks back from an image consumer to the two S_LOAD_DWORDX4 that write the
// halves of its T#. Any other writer of the T#, a second write of one half or
// a block boundary first means the descriptor is not a split EUD load.
static bool ShaderFindSplitTextureHalves(const ShaderCode& code, uint32_t consumer_index, ShaderSplitTextureCandidate* split)
{
	const auto& consumer = code.GetInstructions().At(consumer_index);
	if (consumer.src_num < 2 || consumer.src[1].type != ShaderOperandType::Sgpr || consumer.src[1].size != 8)
	{
		return false;
	}
	const int descriptor_register = consumer.src[1].register_id;
	bool      low_found           = false;
	bool      high_found          = false;
	const bool wave32 = code.UsesWave32Masks();
	for (uint32_t cursor = consumer_index; cursor-- > 0;)
	{
		const auto candidate = wave32 ? ShaderWave32LaneMasks(code.GetInstructions().At(cursor)) : code.GetInstructions().At(cursor);
		if (candidate.type == ShaderInstructionType::Unknown || candidate.type == ShaderInstructionType::SEndpgm ||
		    candidate.type == ShaderInstructionType::SSetpcB64 || ShaderInstructionHasStaticBranchTarget(candidate.type))
		{
			break;
		}
		if (!ShaderInstructionWritesSgprRange(candidate, descriptor_register, 8))
		{
			continue;
		}
		const bool low_half  = candidate.dst.register_id == descriptor_register;
		const bool high_half = candidate.dst.register_id == descriptor_register + 4;
		if (candidate.type != ShaderInstructionType::SLoadDwordx4 || (!low_half && !high_half) || (low_half && low_found) ||
		    (high_half && high_found))
		{
			return false;
		}
		(low_half ? split->low : split->high) = cursor;
		low_found                             = low_found || low_half;
		high_found                            = high_found || high_half;
		if (low_found && high_found)
		{
			split->consumer = consumer_index;
			return true;
		}
	}
	return false;
}

// One half of a split T#, read from the EUD table at draw time.
static bool ShaderTryGetSplitTextureHalf(const ShaderCode& code, uint32_t index, const ShaderBindResources& bind, uint16_t eud_size_dw,
                                         int user_data_register_base,
                                         const std::vector<std::bitset<kShaderScalarLivenessSgprs>>& entry_values,
                                         ShaderSplitTextureLoad* half)
{
	const auto& load = code.GetInstructions().At(index);
	if (index >= entry_values.size() ||
	    !ShaderTryGetExtendedLoadOffset(load, bind, 4, eud_size_dw, user_data_register_base, entry_values[index], &half->offset_dw))
	{
		return false;
	}
	half->instruction = &load;
	return true;
}

static int ShaderFindTextureResource(const ShaderBindResources& bind, const ShaderTextureResource& resource, int slot,
                                     ShaderTextureUsage usage, State::ImageSampleOperation operation, ShaderGen5SampledTextureShape shape,
                                     bool shape_known)
{
	for (int index = 0; index < bind.textures2D.textures_num; ++index)
	{
		const auto& descriptor = bind.textures2D.desc[index];
		const bool  shape_matches =
		    usage != ShaderTextureUsage::ReadOnly || !shape_known || ShaderResolvedSampledTextureShape(descriptor) == shape;
		const bool  same_words = descriptor.extended ? descriptor.start_register == slot + 16
		                                             : descriptor.dynamic_sload && descriptor.slot == slot;
		if (shape_matches && same_words && ShaderTextureBindingMatches(descriptor, usage, operation, resource))
		{
			return index;
		}
	}
	return -1;
}

static int ShaderAddSplitTextureResource(ShaderBindResources* bind, const ShaderTextureResource& resource, int destination_register,
                                         int slot, ShaderTextureUsage usage, State::ImageSampleOperation operation,
                                         ShaderGen5SampledTextureShape shape, bool shape_known, bool* added_resource)
{
	EXIT_IF(bind == nullptr);
	EXIT_IF(added_resource == nullptr);
	*added_resource    = false;
	operation          = ShaderTextureSampleOperation(resource, operation);
	const int existing = ShaderFindTextureResource(*bind, resource, slot, usage, operation, shape, shape_known);
	if (existing >= 0)
	{
		return existing;
	}
	if (bind->textures2D.textures_num >= ShaderTextureResources::RES_MAX)
	{
		return -1;
	}
	*added_resource                       = true;
	const int index                       = bind->textures2D.textures_num++;
	auto&     descriptor                  = bind->textures2D.desc[index];
	descriptor.texture                    = resource;
	descriptor.usage                      = usage;
	descriptor.sample_operation           = operation;
	descriptor.slot                       = slot;
	descriptor.start_register             = destination_register;
	descriptor.extended                   = false;
	descriptor.dynamic_sload              = true;
	descriptor.textures2d_without_sampler = usage == ShaderTextureUsage::ReadWrite;
	if (shape_known)
	{
		descriptor.sampled_shape                  = shape;
		descriptor.sampled_shape_from_instruction = true;
	}
	if (usage == ShaderTextureUsage::ReadWrite)
	{
		bind->textures2D.textures2d_storage_num++;
		return index;
	}
	switch (ShaderResolvedSampledTextureShape(descriptor))
	{
		case ShaderGen5SampledTextureShape::TwoDimensional: bind->textures2D.textures2d_sampled_num++; break;
		case ShaderGen5SampledTextureShape::TwoDimensionalArray: bind->textures2D.textures2d_array_sampled_num++; break;
		case ShaderGen5SampledTextureShape::ThreeDimensional: bind->textures2D.textures3d_sampled_num++; break;
	}
	return index;
}

static void ShaderCollectSplitTextureResources(const ShaderCode& code, ShaderBindResources* bind, ShaderParsedUsage* info,
                                               const uint32_t* extended_buffer, uint16_t eud_size_dw, int user_data_register_base,
                                               const std::vector<std::bitset<kShaderScalarLivenessSgprs>>& entry_values,
                                               const std::vector<ShaderSplitTextureCandidate>& splits)
{
	EXIT_IF(bind == nullptr || info == nullptr || extended_buffer == nullptr);
	const uint32_t instruction_count = code.GetInstructions().Size();
	for (const auto& split: splits)
	{
		const auto& consumer = code.GetInstructions().At(split.consumer);
		const bool  reads    = ShaderInstructionReadsImageResource(consumer.type);
		const bool  writes   = ShaderInstructionWritesImageResource(consumer.type);
		ShaderSplitTextureLoad low {};
		ShaderSplitTextureLoad high {};
		if (!ShaderTryGetSplitTextureHalf(code, split.low, *bind, eud_size_dw, user_data_register_base, entry_values, &low) ||
		    !ShaderTryGetSplitTextureHalf(code, split.high, *bind, eud_size_dw, user_data_register_base, entry_values, &high))
		{
			continue;
		}
		ShaderTextureResource resource {};
		for (int field = 0; field < 4; ++field)
		{
			resource.fields[field]     = extended_buffer[low.offset_dw + field];
			resource.fields[field + 4] = extended_buffer[high.offset_dw + field];
		}
		const auto usage     = writes ? ShaderTextureUsage::ReadWrite : ShaderTextureUsage::ReadOnly;
		const auto operation = ShaderInstructionUsesImageSampler(consumer.type) ? ShaderInstructionSamplerOperation(consumer.type)
		                                                                        : State::ImageSampleOperation::Regular;
		ShaderGen5SampledTextureShape shape {};
		const bool                    shape_known = reads && ShaderGen5SampledTextureShapeForMimgDimension(consumer.mimg_dimension, &shape) &&
		                                            ShaderGen5InstructionShapeAppliesToType(resource.Type(), shape);
		bool                          added_resource = false;
		const int resource_index = ShaderAddSplitTextureResource(bind, resource, consumer.src[1].register_id, low.offset_dw, usage,
		                                                         operation, shape, shape_known, &added_resource);
		if (resource_index < 0)
		{
			continue;
		}
		const bool low_added  = ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::Texture, resource_index,
		                                                     *low.instruction, low.offset_dw, 4, 0, consumer.pc, false,
		                                                     instruction_count);
		const bool high_added = ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::Texture, resource_index,
		                                                     *high.instruction, high.offset_dw, 4, 4, consumer.pc, false,
		                                                     instruction_count);
		if (!low_added || !high_added)
		{
			EXIT("unable to materialize split dynamic image descriptor: pc=0x%08" PRIx32 " dst=%d low=%d high=%d\n", consumer.pc,
			     consumer.src[1].register_id, low.offset_dw, high.offset_dw);
		}
		if (!added_resource)
		{
			continue;
		}
		if (usage == ShaderTextureUsage::ReadWrite)
		{
			info->textures2D_readwrite++;
		} else
		{
			info->textures2D_readonly++;
		}
	}
}

static bool ShaderDynamicSLoadOverlapsPiece(const ShaderBindResources& bind, const ShaderSplitPointerTexturePiece& piece)
{
	for (int word = 0; word < piece.block.dst.size; ++word)
	{
		if (ShaderScalarLoadWritesZero(bind, piece.block.pc, piece.block.dst.register_id + word))
		{
			return true;
		}
	}
	for (const auto& existing: bind.dynamic_sloads.records)
	{
		if (existing.instruction_pc != piece.block.pc)
		{
			continue;
		}
		const bool disjoint = piece.offset_dw + piece.block.dst.size <= existing.offset_dw ||
		                      existing.offset_dw + existing.dword_count <= piece.offset_dw;
		if (!disjoint)
		{
			return true;
		}
	}
	return false;
}

static void ShaderBindSplitPointerTexture(const ShaderCode& code, const ShaderSplitPointerTexture& split, const uint32_t* table,
                                          bool force_guest_load, ShaderBindResources* bind, ShaderParsedUsage* info,
                                          bool* used_guest_load = nullptr)
{
	const auto& consumer = code.GetInstructions().At(split.consumer);
	const bool  writes   = split.writes;
	const bool  reads    = !writes && ShaderInstructionReadsImageResource(consumer.type);
	ShaderTextureResource resource {};
	for (int field = 0; field < 8; ++field)
	{
		resource.fields[field] = table[split.offset_dw + field];
	}
	const bool all_zero = std::all_of(std::begin(resource.fields), std::end(resource.fields), [](uint32_t word) { return word == 0u; });
	if ((reads && !ShaderGen5TextureTypeIsImage(resource.Type())) || (writes && all_zero))
	{
		const uint32_t first_pc = split.first_consumer_pc > 0u ? split.first_consumer_pc - 1u : 0u;
		ShaderAddLoadedZeroImageResource(&bind->zero_image_resources, consumer.src[1].register_id, first_pc, split.last_consumer_pc);
		return;
	}
	const auto usage     = writes ? ShaderTextureUsage::ReadWrite : ShaderTextureUsage::ReadOnly;
	const auto operation = ShaderInstructionUsesImageSampler(consumer.type) ? ShaderInstructionSamplerOperation(consumer.type)
	                                                                        : State::ImageSampleOperation::Regular;
	ShaderGen5SampledTextureShape shape {};
	const bool shape_known = reads && ShaderGen5SampledTextureShapeForMimgDimension(consumer.mimg_dimension, &shape) &&
	                         ShaderGen5InstructionShapeAppliesToType(resource.Type(), shape);
	bool       added_resource = false;
	const int  resource_index = ShaderAddSplitTextureResource(bind, resource, consumer.src[1].register_id, split.offset_dw, usage,
	                                                          operation, shape, shape_known, &added_resource);
	bool       mapped         = resource_index >= 0;
	for (const auto& piece: split.pieces)
	{
		const uint32_t first_record = bind->dynamic_sloads.records.Size();
		mapped = mapped && ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::Texture, resource_index,
		                                                piece.block, piece.offset_dw, piece.block.dst.size, piece.field_offset,
		                                                split.last_consumer_pc, false, code.GetInstructions().Size());
		if (force_guest_load || piece.partial_load)
		{
			if (used_guest_load != nullptr)
			{
				*used_guest_load = true;
			}
			for (uint32_t mapping = first_record; mapping < bind->dynamic_sloads.records.Size(); ++mapping)
			{
				bind->dynamic_sloads.records[mapping].guest_load = true;
			}
		}
	}
	if (!mapped)
	{
		EXIT("unable to materialize split pointer image descriptor: pc=0x%08" PRIx32 " dst=%d offset_dw=%d textures=%d\n", consumer.pc,
		     consumer.src[1].register_id, split.offset_dw, bind->textures2D.textures_num);
	}
	if (added_resource)
	{
		(usage == ShaderTextureUsage::ReadWrite ? info->textures2D_readwrite : info->textures2D_readonly)++;
	}
}

static void ShaderCollectSplitEudTextures(const ShaderCode& code, ShaderBindResources* bind, ShaderParsedUsage* info,
                                          const uint32_t* extended_buffer, uint16_t eud_size_dw, int user_data_register_base,
                                          const std::vector<std::bitset<kShaderScalarLivenessSgprs>>& entry_values,
                                          const ShaderCodeResourceMemo* memo)
{
	const auto  direct = memo == nullptr ? ShaderFindSplitPointerTextures(code) : std::vector<ShaderSplitPointerTexture> {};
	const auto& splits = memo != nullptr ? memo->SplitPointerTextures(code) : direct;
	for (const auto& split: splits)
	{
		if (split.pieces.empty() || split.offset_dw < 0 || static_cast<uint32_t>(split.offset_dw) > SHADER_GEN5_EUD_MAX_DWORDS - 8u ||
		    !ShaderGen5EudSpanAllowed(16 + split.offset_dw, 8, eud_size_dw))
		{
			continue;
		}
		bool all_eud         = true;
		bool already_covered = false;
		for (const auto& piece: split.pieces)
		{
			if (piece.load_index >= entry_values.size() ||
			    !ShaderMatchesEudPointer(code.GetInstructions().At(piece.load_index).src[0], bind->extended.start_register,
			                             user_data_register_base, entry_values[piece.load_index]))
			{
				all_eud = false;
				break;
			}
			if (ShaderDynamicSLoadOverlapsPiece(*bind, piece))
			{
				already_covered = true;
				break;
			}
		}
		if (!all_eud || already_covered)
		{
			continue;
		}
		bool used_guest_load = false;
		ShaderBindSplitPointerTexture(code, split, extended_buffer, false, bind, info, &used_guest_load);
		if (used_guest_load)
		{
			bind->extended.read_at_runtime = true;
		}
	}
}

static bool ShaderInstructionWritesVectorBufferDescriptor(ShaderInstructionType type)
{
	switch (type)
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
		case ShaderInstructionType::BufferStoreFormatD16X:
		case ShaderInstructionType::BufferStoreFormatD16HiX:
		case ShaderInstructionType::BufferStoreFormatD16Xy:
		case ShaderInstructionType::BufferStoreFormatD16Xyz:
		case ShaderInstructionType::BufferStoreFormatD16Xyzw:
		case ShaderInstructionType::BufferAtomicAdd:
		case ShaderInstructionType::BufferAtomicAnd:
		case ShaderInstructionType::BufferAtomicOr:
		case ShaderInstructionType::BufferAtomicSmax:
		case ShaderInstructionType::BufferAtomicSmin:
		case ShaderInstructionType::BufferAtomicSub:
		case ShaderInstructionType::BufferAtomicUmax:
		case ShaderInstructionType::BufferAtomicUmin:
		case ShaderInstructionType::BufferAtomicFmin:
		case ShaderInstructionType::BufferAtomicFmax:
		case ShaderInstructionType::BufferAtomicXor:
		case ShaderInstructionType::BufferAtomicSwap:
		case ShaderInstructionType::BufferAtomicCmpswap:
		case ShaderInstructionType::BufferAtomicAndX2:
		case ShaderInstructionType::BufferAtomicOrX2:
		case ShaderInstructionType::BufferAtomicSwapX2:
		case ShaderInstructionType::BufferAtomicAddX2:
		case ShaderInstructionType::BufferAtomicSubX2:
		case ShaderInstructionType::BufferAtomicSminX2:
		case ShaderInstructionType::BufferAtomicUminX2:
		case ShaderInstructionType::BufferAtomicSmaxX2:
		case ShaderInstructionType::BufferAtomicUmaxX2:
		case ShaderInstructionType::BufferAtomicXorX2: return true;
		default: return false;
	}
}

static bool ShaderInstructionUsesVectorBufferDescriptor(ShaderInstructionType type)
{
	if (ShaderInstructionWritesVectorBufferDescriptor(type))
	{
		return true;
	}
	switch (type)
	{
		case ShaderInstructionType::BufferLoadUbyte:
		case ShaderInstructionType::BufferLoadUshort:
		case ShaderInstructionType::BufferLoadSbyte:
		case ShaderInstructionType::BufferLoadSshort:
		case ShaderInstructionType::BufferLoadDword:
		case ShaderInstructionType::BufferLoadDwordx2:
		case ShaderInstructionType::BufferLoadDwordx3:
		case ShaderInstructionType::BufferLoadDwordx4:
		case ShaderInstructionType::BufferLoadFormatX:
		case ShaderInstructionType::BufferLoadFormatXy:
		case ShaderInstructionType::BufferLoadFormatXyz:
		case ShaderInstructionType::BufferLoadFormatXyzw:
		case ShaderInstructionType::BufferLoadFormatD16X:
		case ShaderInstructionType::BufferLoadFormatD16HiX:
		case ShaderInstructionType::BufferLoadFormatD16Xy:
		case ShaderInstructionType::BufferLoadFormatD16Xyz:
		case ShaderInstructionType::BufferLoadFormatD16Xyzw:
		case ShaderInstructionType::TBufferLoadFormatX:
		case ShaderInstructionType::TBufferLoadFormatXy:
		case ShaderInstructionType::TBufferLoadFormatXyz:
		case ShaderInstructionType::TBufferLoadFormatXyzw: return true;
		default: return false;
	}
}

// True when an instruction reads only NUM_RECORDS (word 2) of the V# at
// destination, as a value (a guest bounds check). A V# bound by slot keeps that word.
static bool ShaderReadsOnlyVsharpNumRecords(const ShaderInstruction& inst, int destination)
{
	bool reads = false;
	for (int source = 0; source < inst.src_num; ++source)
	{
		const auto& operand = inst.src[source];
		if (!ShaderOperandOverlapsSgprRange(operand, destination, 4))
		{
			continue;
		}
		if (operand.type != ShaderOperandType::Sgpr || operand.register_id != destination + 2 || operand.size != 1)
		{
			return false;
		}
		reads = true;
	}
	return reads;
}

static bool ShaderDynamicSLoadMatchesConsumer(const ShaderInstruction& inst, const ShaderInstruction& sload,
	                                           ShaderDynamicSLoadUse* use)
{
	EXIT_IF(use == nullptr);
	const int destination = sload.dst.register_id;
	if (sload.dst.size == 4)
	{
		if (ShaderInstructionIsScalarBufferLoad(inst) && inst.src_num > 0 && inst.src[0].type == ShaderOperandType::Sgpr &&
		    inst.src[0].register_id == destination && inst.src[0].size == 4)
		{
			for (int source = 1; source < inst.src_num; ++source)
			{
				if (ShaderOperandOverlapsSgprRange(inst.src[source], destination, 4))
				{
					return false;
				}
			}
			use->kind             = ShaderDynamicSLoadResourceKind::StorageBuffer;
			use->texture_usage    = ShaderTextureUsage::Unknown;
			use->raw_smem_use     = true;
			use->raw_only         = true;
			use->dword_loads_only = true;
			return true;
		}
		if (ShaderInstructionUsesVectorBufferDescriptor(inst.type) && inst.src_num >= 2 &&
		    inst.src[1].type == ShaderOperandType::Sgpr && inst.src[1].register_id == destination && inst.src[1].size == 4)
		{
			for (int source = 0; source < inst.src_num; ++source)
			{
				if (source != 1 && ShaderOperandOverlapsSgprRange(inst.src[source], destination, 4))
				{
					return false;
				}
			}
			const bool is_dword_load =
			    inst.type == ShaderInstructionType::BufferLoadDword || inst.type == ShaderInstructionType::BufferLoadDwordx2 ||
			    inst.type == ShaderInstructionType::BufferLoadDwordx3 || inst.type == ShaderInstructionType::BufferLoadDwordx4;
			const bool is_raw =
			    is_dword_load || inst.type == ShaderInstructionType::BufferLoadUbyte ||
			    inst.type == ShaderInstructionType::BufferLoadUshort || inst.type == ShaderInstructionType::BufferLoadSbyte ||
			    inst.type == ShaderInstructionType::BufferLoadSshort ||
			    inst.type == ShaderInstructionType::BufferStoreByte || inst.type == ShaderInstructionType::BufferStoreShort ||
			    inst.type == ShaderInstructionType::BufferStoreDword || inst.type == ShaderInstructionType::BufferStoreDwordx2 ||
			    inst.type == ShaderInstructionType::BufferStoreDwordx3 || inst.type == ShaderInstructionType::BufferStoreDwordx4 ||
			    ShaderInstructionTypeStartsWith(inst.type, "BufferAtomic");
			use->kind                   = ShaderDynamicSLoadResourceKind::StorageBuffer;
			use->storage_usage = ShaderInstructionWritesVectorBufferDescriptor(inst.type) ? ShaderStorageUsage::ReadWrite
			                                                                              : ShaderStorageUsage::ReadOnly;
			use->texture_usage          = ShaderTextureUsage::Unknown;
			use->raw_vmem_oob_guarded = true;
			use->raw_only             = is_raw;
			use->dword_loads_only     = is_dword_load;
			return true;
		}
		if (ShaderInstructionUsesImageSampler(inst.type) && inst.src_num >= 3 && inst.src[2].type == ShaderOperandType::Sgpr &&
		    inst.src[2].register_id == destination && inst.src[2].size == 4)
		{
			use->kind              = ShaderDynamicSLoadResourceKind::Sampler;
			use->texture_usage     = ShaderTextureUsage::Unknown;
			use->sampler_operation = ShaderInstructionSamplerOperation(inst.type);
			return true;
		}
	}
	if (sload.dst.size == 8 && inst.src_num >= 2 && inst.src[1].type == ShaderOperandType::Sgpr &&
	    inst.src[1].register_id == destination && inst.src[1].size == 8)
	{
		if (ShaderInstructionReadsImageResource(inst.type))
		{
			use->kind = ShaderDynamicSLoadResourceKind::Texture;
			// A size query reads no texel and fits a sampled or a storage binding
			// (see ShaderMergeDynamicSLoadUse).
			use->texture_usage =
			    inst.type == ShaderInstructionType::ImageGetResinfo ? ShaderTextureUsage::Unknown : ShaderTextureUsage::ReadOnly;
			use->sampler_operation = ShaderInstructionUsesImageSampler(inst.type)
			                             ? ShaderInstructionSamplerOperation(inst.type)
			                             : State::ImageSampleOperation::Regular;
			use->sampled_shape_known =
			    ShaderGen5SampledTextureShapeForMimgDimension(inst.mimg_dimension, &use->sampled_shape);
			use->storage_readable = !ShaderInstructionUsesImageSampler(inst.type) && inst.type != ShaderInstructionType::ImageGetResinfo;
			return true;
		}
		if (ShaderInstructionWritesImageResource(inst.type))
		{
			use->kind          = ShaderDynamicSLoadResourceKind::Texture;
			use->texture_usage = ShaderTextureUsage::ReadWrite;
			return true;
		}
	}
	return false;
}

// Consumers of one descriptor S_LOAD destination up to its first clobber in
// program order. The use is invalid when any other read or a conflicting
// descriptor contract appears before that point. The scan stops at branches,
// or only at unconditional ones when follow_conditional_branches is set: the
// fall-through path is the next instructions, and a forward target lies in
// the same scanned range.
// Adds the consumer at consumer_pc to use; false when it conflicts with the
// consumers already merged.
static bool ShaderIsTextureSizeQuery(const ShaderDynamicSLoadUse& use)
{
	return use.kind == ShaderDynamicSLoadResourceKind::Texture && use.texture_usage == ShaderTextureUsage::Unknown;
}

// A T# whose only consumers are size queries binds as sampled.
static ShaderDynamicSLoadUse ShaderResolveTextureSizeQueries(ShaderDynamicSLoadUse use)
{
	if (use.found && ShaderIsTextureSizeQuery(use))
	{
		use.texture_usage = ShaderTextureUsage::ReadOnly;
	}
	return use;
}

static bool ShaderMergeDynamicSLoadUse(ShaderDynamicSLoadUse* use, const ShaderDynamicSLoadUse& next_use, uint32_t consumer_pc)
{
	// Size queries take the use of the other consumers of the T#.
	if (use->found && use->kind == ShaderDynamicSLoadResourceKind::Texture && ShaderIsTextureSizeQuery(next_use))
	{
		use->last_consumer_pc = std::max(use->last_consumer_pc, consumer_pc);
		return true;
	}
	if (use->found && ShaderIsTextureSizeQuery(*use) && next_use.kind == ShaderDynamicSLoadResourceKind::Texture)
	{
		const uint32_t query_pc = use->last_consumer_pc;
		*use                    = {};
		const bool merged       = ShaderMergeDynamicSLoadUse(use, next_use, consumer_pc);
		use->last_consumer_pc   = std::max(use->last_consumer_pc, query_pc);
		return merged;
	}
	// A texel read without a sampler joins a store to the same T# through its storage view.
	if (use->found && use->kind == ShaderDynamicSLoadResourceKind::Texture && next_use.kind == ShaderDynamicSLoadResourceKind::Texture &&
	    use->texture_usage != next_use.texture_usage)
	{
		const bool use_reads = use->texture_usage == ShaderTextureUsage::ReadOnly;
		if (!(use_reads ? use->storage_readable : next_use.storage_readable))
		{
			return false;
		}
		if (use_reads)
		{
			const uint32_t read_pc = use->last_consumer_pc;
			*use                   = next_use;
			use->last_consumer_pc  = read_pc;
			use->found             = true;
		}
		use->last_consumer_pc = std::max(use->last_consumer_pc, consumer_pc);
		return true;
	}
	if (use->found && (use->kind != next_use.kind || use->texture_usage != next_use.texture_usage))
	{
		return false;
	}
	if (use->found && use->sampled_shape_known && next_use.sampled_shape_known && use->sampled_shape != next_use.sampled_shape)
	{
		return false;
	}
	const bool operation_sensitive =
	    use->kind == ShaderDynamicSLoadResourceKind::Sampler ||
	    (use->kind == ShaderDynamicSLoadResourceKind::Texture && use->texture_usage == ShaderTextureUsage::ReadOnly);
	const auto sampler_operation = use->found && operation_sensitive && use->sampler_operation != next_use.sampler_operation
	                                   ? State::ImageSampleOperation::Mixed
	                                   : next_use.sampler_operation;
	use->kind = next_use.kind;
	if (next_use.storage_usage == ShaderStorageUsage::ReadWrite)
	{
		use->storage_usage = ShaderStorageUsage::ReadWrite;
	}
	use->texture_usage     = next_use.texture_usage;
	use->sampler_operation = sampler_operation;
	if (next_use.sampled_shape_known)
	{
		use->sampled_shape       = next_use.sampled_shape;
		use->sampled_shape_known = true;
	}
	use->last_consumer_pc     = std::max(use->last_consumer_pc, consumer_pc);
	use->raw_vmem_oob_guarded = use->raw_vmem_oob_guarded || next_use.raw_vmem_oob_guarded;
	use->raw_smem_use         = use->raw_smem_use || next_use.raw_smem_use;
	use->raw_only             = (!use->found || use->raw_only) && next_use.raw_only;
	use->dword_loads_only     = (!use->found || use->dword_loads_only) && next_use.dword_loads_only;
	use->storage_readable     = (!use->found || use->storage_readable) && next_use.storage_readable;
	use->found                = true;
	return true;
}

static ShaderDynamicSLoadUse ShaderFindDynamicSLoadUse(const ShaderCode& code, uint32_t index, const ShaderInstruction& sload)
{
	const int dword_count = sload.dst.size;
	const bool            wave32 = code.UsesWave32Masks();
	ShaderDynamicSLoadUse use {};
	for (uint32_t next_index = index + 1; next_index < code.GetInstructions().Size(); ++next_index)
	{
		const auto next = wave32 ? ShaderWave32LaneMasks(code.GetInstructions().At(next_index)) : code.GetInstructions().At(next_index);
		if (next.type == ShaderInstructionType::Unknown || next.type == ShaderInstructionType::SEndpgm ||
		    next.type == ShaderInstructionType::SSetpcB64 || ShaderInstructionHasStaticBranchTarget(next.type))
		{
			break;
		}

		ShaderDynamicSLoadUse next_use {};
		if (ShaderDynamicSLoadMatchesConsumer(next, sload, &next_use))
		{
			if (!ShaderMergeDynamicSLoadUse(&use, next_use, next.pc))
			{
				use.valid = false;
				break;
			}
		}
		else if (ShaderInstructionReadsSgprRange(next, sload.dst.register_id, dword_count))
		{
			use.valid = false;
			break;
		}

		if (ShaderInstructionWritesSgprRange(next, sload.dst.register_id, dword_count))
		{
			break;
		}
	}

	return ShaderResolveTextureSizeQueries(use);
}

// An S_LOAD whose destination is a whole T# (8 dwords), S# or V# (4 dwords)
// read through a 64-bit SGPR pointer; 0 for any other instruction.
static int ShaderDescriptorSLoadDwords(const ShaderInstruction& sload)
{
	const int dword_count = (sload.type == ShaderInstructionType::SLoadDwordx4 ? 4 :
	                         (sload.type == ShaderInstructionType::SLoadDwordx8 ? 8 : 0));
	if (dword_count == 0 || sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != dword_count || sload.src_num < 2 ||
	    sload.src[0].type != ShaderOperandType::Sgpr || sload.src[0].size != 2)
	{
		return 0;
	}
	return dword_count;
}

const std::vector<ShaderDynamicSLoadUse>& ShaderCodeResourceMemo::DescriptorSLoadUses(const ShaderCode& code) const
{
	std::call_once(m_descriptor_sload_uses_once,
	               [&]
	               {
		               const uint32_t instruction_count = code.GetInstructions().Size();
		               m_descriptor_sload_uses.resize(instruction_count);
		               for (uint32_t index = 0; index < instruction_count; ++index)
		               {
			               const auto& sload = code.GetInstructions().At(index);
			               if (ShaderDescriptorSLoadDwords(sload) != 0)
			               {
				               m_descriptor_sload_uses[index] = ShaderFindDynamicSLoadUse(code, index, sload);
			               }
		               }
	               });
	return m_descriptor_sload_uses;
}

static int ShaderScalarLoadDwords(ShaderInstructionType type);

bool ShaderEudDescriptorLoadIsUnmapped(const ShaderBindResources& bind, const ShaderInstruction& sload)
{
	const int dwords = ShaderScalarLoadDwords(sload.type);
	if (!bind.extended.used || dwords == 0 || sload.dst.type != ShaderOperandType::Sgpr || sload.dst.size != dwords ||
	    sload.src_num < 2 || sload.src[0].type != ShaderOperandType::Sgpr || sload.src[0].size != 2 ||
	    sload.src[0].register_id != bind.extended.start_register)
	{
		return false;
	}
	int offset_dw = 0;
	if (!ShaderGetSmemConstantDwordOffset(sload, &offset_dw) || offset_dw < 0)
	{
		return true;
	}
	const int words = sload.dst.size;
	if (words <= 0)
	{
		return false;
	}
	EXIT_IF(words > 32);
	// One pass over the static extended resources marks the loaded words they cover.
	const int first   = offset_dw + 16;
	uint32_t  covered = 0;
	const auto cover  = [&](int start, int dwords)
	{
		for (int reg = std::max(start, first); reg < std::min(start + dwords, first + words); ++reg)
		{
			covered |= 1u << static_cast<uint32_t>(reg - first);
		}
	};
	for (int i = 0; i < bind.storage_buffers.buffers_num; ++i)
	{
		if (bind.storage_buffers.extended[i] && !bind.storage_buffers.dynamic_sload[i])
		{
			cover(bind.storage_buffers.start_register[i], 4);
		}
	}
	for (int i = 0; i < bind.textures2D.textures_num; ++i)
	{
		const auto& texture = bind.textures2D.desc[i];
		if (texture.extended && !texture.dynamic_sload)
		{
			cover(texture.start_register, 8);
		}
	}
	for (int i = 0; i < bind.samplers.samplers_num; ++i)
	{
		if (bind.samplers.extended[i] && !bind.samplers.dynamic_sload[i])
		{
			cover(bind.samplers.start_register[i], 4);
		}
	}
	for (int i = 0; i < bind.gds_pointers.pointers_num; ++i)
	{
		if (bind.gds_pointers.extended[i])
		{
			cover(bind.gds_pointers.start_register[i], 1);
		}
	}
	const uint32_t all_words = words == 32 ? ~0u : (1u << static_cast<uint32_t>(words)) - 1u;
	return covered != all_words;
}

// Where one word of a loaded V# lives: an SGPR, a VGPR lane a static
// V_WRITELANE parked it in, or both (-1 when it is not there).
struct ShaderDescriptorWordPlace
{
	int sgpr = -1;
	int vgpr = -1;
	int lane = -1;
};
using ShaderDescriptorPlaces = std::array<ShaderDescriptorWordPlace, 4>;

static bool ShaderStaticLane(const ShaderOperand& operand, int* lane)
{
	if (operand.type != ShaderOperandType::IntegerInlineConstant || operand.constant.i < 0 || operand.constant.i > 63)
	{
		return false;
	}
	*lane = operand.constant.i;
	return true;
}

// V_WRITELANE of one SGPR into a constant lane, the scalar spill store.
static bool ShaderScalarSpillStore(const ShaderInstruction& inst, int* lane)
{
	return inst.type == ShaderInstructionType::VWritelaneB32 && inst.dst.type == ShaderOperandType::Vgpr && inst.src_num >= 2 &&
	       inst.src[0].type == ShaderOperandType::Sgpr && inst.src[0].size == 1 && ShaderStaticLane(inst.src[1], lane);
}

static bool ShaderOperandCoversVgpr(const ShaderOperand& operand, int reg)
{
	return operand.type == ShaderOperandType::Vgpr && reg >= operand.register_id && reg < operand.register_id + std::max(operand.size, 1);
}

static bool ShaderIsBufferFormatLoad(ShaderInstructionType type)
{
	return type == ShaderInstructionType::BufferLoadFormatX || type == ShaderInstructionType::BufferLoadFormatXy ||
	       type == ShaderInstructionType::BufferLoadFormatXyz || type == ShaderInstructionType::BufferLoadFormatXyzw ||
	       type == ShaderInstructionType::BufferLoadFormatD16X || type == ShaderInstructionType::BufferLoadFormatD16HiX || type == ShaderInstructionType::BufferLoadFormatD16Xy || type == ShaderInstructionType::BufferLoadFormatD16Xyz || type == ShaderInstructionType::BufferLoadFormatD16Xyzw;
}

static bool ShaderDescriptorPlacesLive(const ShaderDescriptorPlaces& places)
{
	return std::any_of(places.begin(), places.end(), [](const auto& place) { return place.sgpr >= 0 || place.vgpr >= 0; });
}

// False when inst reads a word of the V# other than as a whole-V# format load
// or as the SGPR of a spill store; sets *consumed for a format load.
static bool ShaderDescriptorReadIsFormatLoadOrSpill(const ShaderInstruction& inst, const ShaderDescriptorPlaces& places, bool* consumed)
{
	bool whole = true;
	for (int word = 0; word < 4; ++word)
	{
		whole = whole && places[0].sgpr >= 0 && places[word].sgpr == places[0].sgpr + word;
	}
	int        lane  = 0;
	const bool spill = ShaderScalarSpillStore(inst, &lane);
	auto reads_word = [&](const ShaderOperand& operand)
	{
		return std::any_of(places.begin(), places.end(),
		                   [&](const auto& place) { return place.sgpr >= 0 && ShaderOperandOverlapsSgprRange(operand, place.sgpr, 1); });
	};
	for (int source = 0; source < inst.src_num; ++source)
	{
		const auto& operand = inst.src[source];
		if (!reads_word(operand) || (spill && source == 0))
		{
			continue;
		}
		if (!whole || source != 1 || !ShaderIsBufferFormatLoad(inst.type) || operand.type != ShaderOperandType::Sgpr ||
		    operand.register_id != places[0].sgpr || operand.size != 4)
		{
			return false;
		}
		*consumed = true;
	}
	// A parked word leaves its lane only through a V_READLANE of that constant lane.
	int        read_lane   = 0;
	const bool static_read = inst.type == ShaderInstructionType::VReadlaneB32 && inst.src_num >= 2 && ShaderStaticLane(inst.src[1], &read_lane);
	auto reads_lane = [&](const ShaderOperand& operand)
	{
		return std::any_of(places.begin(), places.end(),
		                   [&](const auto& place) { return place.vgpr >= 0 && ShaderOperandCoversVgpr(operand, place.vgpr); });
	};
	for (int source = 0; source < inst.src_num; ++source)
	{
		if (reads_lane(inst.src[source]) && !(static_read && source == 0))
		{
			return false;
		}
	}
	for (int source = 0; source < inst.mimg_address_num; ++source)
	{
		if (reads_word(inst.mimg_address[source]) || reads_lane(inst.mimg_address[source]))
		{
			return false;
		}
	}
	return true;
}

// Applies inst to where the words live: SGPR writes drop them, a spill store
// parks them in a lane, a VGPR write drops the lanes, and a V_READLANE of a
// parked lane brings the word back into an SGPR. False when a word would live
// in two SGPRs or two lanes, which one place per word cannot follow.
static bool ShaderMoveDescriptorPlaces(const ShaderInstruction& inst, ShaderDescriptorPlaces* places)
{
	std::array<int, 4> restored {-1, -1, -1, -1};
	int                lane = 0;
	if (inst.type == ShaderInstructionType::VReadlaneB32 && inst.src_num >= 2 && inst.src[0].type == ShaderOperandType::Vgpr &&
	    inst.dst.type == ShaderOperandType::Sgpr && inst.dst.size == 1 && ShaderStaticLane(inst.src[1], &lane))
	{
		for (int word = 0; word < 4; ++word)
		{
			if ((*places)[word].vgpr == inst.src[0].register_id && (*places)[word].lane == lane)
			{
				restored[word] = inst.dst.register_id;
			}
		}
	}
	const bool spill = ShaderScalarSpillStore(inst, &lane);
	for (int word = 0; word < 4; ++word)
	{
		auto& place = (*places)[word];
		if (place.sgpr >= 0 && ShaderInstructionWritesSgprRange(inst, place.sgpr, 1))
		{
			place.sgpr = -1;
		}
		const bool lane_written = spill ? place.vgpr == inst.dst.register_id && place.lane == lane
		                                : place.vgpr >= 0 && (ShaderOperandCoversVgpr(inst.dst, place.vgpr) ||
		                                                      ShaderOperandCoversVgpr(inst.dst2, place.vgpr));
		if (lane_written)
		{
			place.vgpr = -1;
			place.lane = -1;
		}
		if (spill && place.sgpr == inst.src[0].register_id)
		{
			if (place.vgpr >= 0)
			{
				return false;
			}
			place.vgpr = inst.dst.register_id;
			place.lane = lane;
		}
		if (restored[word] >= 0)
		{
			if (place.sgpr >= 0 && place.sgpr != restored[word])
			{
				return false;
			}
			place.sgpr = restored[word];
		}
	}
	return true;
}

// Every reader of the V# the S_LOAD at index fills, followed through static
// lane spills, is a format load of the whole V#, and the V# is dead in SGPRs
// and lanes before any branch or the program ends.
static bool ShaderLoadedDescriptorReadOnlyByFormatLoads(const ShaderCode& code, uint32_t index)
{
	const auto&            instructions = code.GetInstructions();
	ShaderDescriptorPlaces places {};
	for (int word = 0; word < 4; ++word)
	{
		places[word].sgpr = instructions.At(index).dst.register_id + word;
	}
	bool consumed = false;
	for (uint32_t next = index + 1; next < instructions.Size() && ShaderDescriptorPlacesLive(places); ++next)
	{
		const auto& inst = instructions.At(next);
		if (inst.type == ShaderInstructionType::SEndpgm)
		{
			return consumed;
		}
		if (inst.type == ShaderInstructionType::Unknown || inst.type == ShaderInstructionType::SSetpcB64 ||
		    ShaderInstructionHasStaticBranchTarget(inst.type) || !ShaderDescriptorReadIsFormatLoadOrSpill(inst, places, &consumed) ||
		    !ShaderMoveDescriptorPlaces(inst, &places))
		{
			return false;
		}
	}
	return consumed && !ShaderDescriptorPlacesLive(places);
}

static bool ShaderIsScalarMemoryLoad(ShaderInstructionType type)
{
	return type == ShaderInstructionType::SLoadDword || type == ShaderInstructionType::SLoadDwordx2 ||
	       type == ShaderInstructionType::SLoadDwordx4 || type == ShaderInstructionType::SLoadDwordx8 ||
	       type == ShaderInstructionType::SLoadDwordx16;
}

bool ShaderEudDescriptorReadOnlyByFormatLoads(const ShaderCode& code, const ShaderBindResources& bind, int eud_offset_dw,
                                              int user_data_register_base, const ShaderScalarFlow& scalar_flow)
{
	const auto& instructions = code.GetInstructions();
	if (!bind.extended.used || bind.extended.read_at_runtime || eud_offset_dw < 0 ||
	    scalar_flow.holding_entry_value.size() != instructions.Size())
	{
		return false;
	}
	const int pointer = bind.extended.start_register + user_data_register_base;
	bool      found   = false;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst    = instructions.At(index);
		const auto& entry   = scalar_flow.holding_entry_value[index];
		const bool  holding = pointer >= 0 && pointer + 1 < kShaderScalarLivenessSgprs && entry.test(static_cast<size_t>(pointer)) &&
		                     entry.test(static_cast<size_t>(pointer + 1));
		if (!holding || !ShaderInstructionReadsSgprRange(inst, pointer, 2))
		{
			continue;
		}
		// Any other use of the pointer may read the V# where this scan cannot follow it.
		int offset_dw = 0;
		if (!ShaderIsScalarMemoryLoad(inst.type) ||
		    !ShaderMatchesEudPointer(inst.src[0], bind.extended.start_register, user_data_register_base, entry) ||
		    !ShaderGetSmemConstantDwordOffset(inst, &offset_dw) || inst.dst.type != ShaderOperandType::Sgpr)
		{
			return false;
		}
		if (offset_dw + inst.dst.size <= eud_offset_dw || offset_dw >= eud_offset_dw + 4)
		{
			continue;
		}
		if (offset_dw != eud_offset_dw || inst.type != ShaderInstructionType::SLoadDwordx4 || inst.dst.size != 4 ||
		    !ShaderLoadedDescriptorReadOnlyByFormatLoads(code, index))
		{
			return false;
		}
		found = true;
	}
	return found;
}

ShaderEudDescriptorLoads ShaderFindEudDescriptorLoads(const ShaderCode& code)
{
	ShaderEudDescriptorLoads loads;
	const uint32_t           instruction_count = code.GetInstructions().Size();
	for (uint32_t index = 0; index < instruction_count; ++index)
	{
		const auto& inst = code.GetInstructions().At(index);
		ShaderSplitTextureCandidate split {};
		if ((ShaderInstructionReadsImageResource(inst.type) || ShaderInstructionWritesImageResource(inst.type)) &&
		    ShaderFindSplitTextureHalves(code, index, &split))
		{
			loads.split_textures.push_back(split);
		}
		const int dwords    = ShaderDescriptorSLoadDwords(inst);
		int       offset_dw = 0;
		if (dwords != 0 && ShaderGetSmemConstantDwordOffset(inst, &offset_dw) && offset_dw >= 0)
		{
			loads.sloads.push_back({index, dwords, offset_dw});
		}
	}
	return loads;
}

ShaderInstructionIndices ShaderIndexInstructions(const ShaderCode& code)
{
	ShaderInstructionIndices indices;
	const auto&              instructions = code.GetInstructions();
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst = instructions.At(index);
		if (ShaderInstructionIsScalarBufferLoad(inst) || ShaderInstructionIsVectorBufferAccess(inst.type))
		{
			indices.buffer_accesses.push_back(index);
		}
		if (ShaderInstructionUsesImageSampler(inst.type))
		{
			indices.image_samplers.push_back(index);
		}
		if (ShaderImageReadReturnsDmaskComponents(inst.type))
		{
			indices.image_reads.push_back(index);
		}
		if (inst.type == ShaderInstructionType::SLoadDwordx4 || inst.type == ShaderInstructionType::SLoadDwordx8)
		{
			indices.descriptor_loads.push_back(index);
		}
		if (inst.format == ShaderInstructionFormat::VdstGds || inst.dst.type == ShaderOperandType::M0)
		{
			indices.gds_and_m0_writes.push_back(index);
		}
		indices.gds_memory      = indices.gds_memory || inst.format == ShaderInstructionFormat::VaddrVdataOffsetGds;
		indices.has_image_reads = indices.has_image_reads || ShaderInstructionReadsImageResource(inst.type);
	}
	return indices;
}

const ShaderInstructionIndices& ShaderCodeResourceMemo::InstructionIndices(const ShaderCode& code) const
{
	std::call_once(m_instruction_indices_once, [&] { m_instruction_indices = ShaderIndexInstructions(code); });
	return m_instruction_indices;
}

const ShaderEudDescriptorLoads& ShaderCodeResourceMemo::EudDescriptorLoads(const ShaderCode& code) const
{
	std::call_once(m_eud_descriptor_loads_once, [&] { m_eud_descriptor_loads = ShaderFindEudDescriptorLoads(code); });
	return m_eud_descriptor_loads;
}

const std::vector<ShaderNestedTableLoad>& ShaderCodeResourceMemo::NestedTableLoads(const ShaderCode& code) const
{
	std::call_once(m_nested_table_loads_once, [&] { m_nested_table_loads = ShaderFindNestedTableLoads(code); });
	return m_nested_table_loads;
}

enum class ShaderDescriptorLoadPass
{
	NonSampler,
	Sampler,
};

static bool ShaderDescriptorLoadInPass(const ShaderDynamicSLoadUse& use, ShaderDescriptorLoadPass pass)
{
	return (use.kind == ShaderDynamicSLoadResourceKind::Sampler) == (pass == ShaderDescriptorLoadPass::Sampler);
}

// True when every image instruction that samples through the S# loaded by
// sload, up to last_consumer_pc, reads a T# that binds nothing.
static bool ShaderSamplerFeedsOnlyZeroImages(const ShaderCode& code, const ShaderBindResources& bind, const ShaderInstruction& sload,
                                             uint32_t last_consumer_pc, const ShaderCodeResourceMemo* memo)
{
	const ShaderInstructionIndices direct   = memo == nullptr ? ShaderIndexInstructions(code) : ShaderInstructionIndices {};
	const auto&                    indices  = memo != nullptr ? memo->InstructionIndices(code) : direct;
	bool                           consumed = false;
	for (const uint32_t index: indices.image_samplers)
	{
		const auto& inst = code.GetInstructions().At(index);
		if (inst.pc <= sload.pc || inst.pc > last_consumer_pc || inst.src_num < 3 || inst.src[2].type != ShaderOperandType::Sgpr ||
		    inst.src[2].register_id != sload.dst.register_id)
		{
			continue;
		}
		if (!ShaderImageReadsZeroResource(bind, inst))
		{
			return false;
		}
		consumed = true;
	}
	return consumed;
}

// Registers the resource a descriptor S_LOAD materializes and its PC-keyed
// mapping. table holds the loaded words at offset_dw. Samplers are added after
// every T# (ShaderDescriptorLoadPass) so an S# that only feeds reads of a T#
// that binds nothing binds nothing either.
static bool ShaderAddDynamicScalarResource(const ShaderCode& code, ShaderBindResources* bind, ShaderParsedUsage* info,
                                           const ShaderInstruction& sload, int offset_dw, const ShaderDynamicSLoadUse& use,
                                           const HW::UserSgprInfo& user_sgpr, const uint32_t* table, uint32_t instruction_count,
                                           const ShaderCodeResourceMemo* memo)
{
	bool added_resource = false;
	bool added_mapping = false;
	switch (use.kind)
	{
		case ShaderDynamicSLoadResourceKind::StorageBuffer:
			added_mapping = ShaderAddDynamicScalarStorageResource(bind, info, sload, offset_dw, use.storage_usage, use.last_consumer_pc,
			                                                      use.raw_vmem_oob_guarded, table,
			                                                      instruction_count, &added_resource);
			break;
		case ShaderDynamicSLoadResourceKind::Texture:
			added_mapping = ShaderAddDynamicTextureResource(bind, sload, offset_dw, use.last_consumer_pc, use.texture_usage,
			                                                use.sampler_operation, use.sampled_shape, use.sampled_shape_known,
			                                                 user_sgpr, table, instruction_count, &added_resource);
			if (added_resource)
			{
				if (use.texture_usage == ShaderTextureUsage::ReadWrite)
				{
					info->textures2D_readwrite++;
				} else
				{
					info->textures2D_readonly++;
				}
			}
			break;
		case ShaderDynamicSLoadResourceKind::Sampler:
			if (ShaderSamplerFeedsOnlyZeroImages(code, *bind, sload, use.last_consumer_pc, memo))
			{
				ShaderAddZeroDescriptorLoad(&bind->zero_descriptor_loads, sload.pc, sload.dst.register_id, 4);
				return true;
			}
			added_mapping = ShaderAddDynamicSamplerResource(bind, sload, offset_dw, use.last_consumer_pc,
			                                                 use.sampler_operation, user_sgpr,
			                                                 table, instruction_count, &added_resource);
			if (added_resource)
			{
				info->samplers++;
			}
			break;
	}
	return added_mapping;
}

// A dynamic scalar descriptor is safe to materialize only when an
// extended-pointer S_LOAD has a constant in-range offset and every read before
// clobber is a descriptor consumer with the same contract. The mapping remains
// keyed by the S_LOAD PC because the destination registers can be reused.
void ShaderCollectDynamicScalarResources(const ShaderCode& code, ShaderBindResources* bind,
	                                             const HW::UserSgprInfo& user_sgpr, ShaderParsedUsage* info,
	                                             const uint32_t* extended_buffer, uint16_t eud_size_dw, int user_data_register_base,
	                                             const ShaderScalarFlow& scalar_flow, const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr || info == nullptr);
	if (!bind->extended.used || extended_buffer == nullptr)
	{
		return;
	}
	const auto* memo_uses = memo != nullptr ? &memo->DescriptorSLoadUses(code) : nullptr;
	const ShaderEudDescriptorLoads direct_loads = memo == nullptr ? ShaderFindEudDescriptorLoads(code) : ShaderEudDescriptorLoads {};
	const auto& loads = memo != nullptr ? memo->EudDescriptorLoads(code) : direct_loads;
	const uint32_t instruction_count = code.GetInstructions().Size();
	const auto& entry_values = scalar_flow.holding_entry_value;
	ShaderCollectSplitTextureResources(code, bind, info, extended_buffer, eud_size_dw, user_data_register_base, entry_values,
	                                   loads.split_textures);

	for (const auto pass: {ShaderDescriptorLoadPass::NonSampler, ShaderDescriptorLoadPass::Sampler})
	{
	for (const auto& candidate: loads.sloads)
	{
		const uint32_t index       = candidate.index;
		const auto&    sload       = code.GetInstructions().At(index);
		const int      dword_count = candidate.dwords;
		const int      offset_dw   = candidate.offset_dw;
		if (index >= entry_values.size() ||
		    !ShaderMatchesEudPointer(sload.src[0], bind->extended.start_register, user_data_register_base, entry_values[index]))
		{
			continue;
		}
		const auto use = memo_uses != nullptr ? (*memo_uses)[index] : ShaderFindDynamicSLoadUse(code, index, sload);
		// A V# the program also spills has registers no binding can track: the
		// program reads the table and the buffers through guest addresses.
		if ((!use.valid || !use.found) && ShaderEudDescriptorLoadIsUnmapped(*bind, sload))
		{
			bind->extended.read_at_runtime = true;
		}
		// offset_dw is the EUD table index (byte_offset/4). Metadata eud_size_dw is a
		// lower bound — same overrun policy as ShaderGen5EudSpanAllowed (api = 16+idx).
		const uint32_t span_dw = static_cast<uint32_t>(dword_count);
		if (span_dw > SHADER_GEN5_EUD_MAX_DWORDS ||
		    static_cast<uint32_t>(offset_dw) > SHADER_GEN5_EUD_MAX_DWORDS - span_dw ||
		    !ShaderGen5EudSpanAllowed(16 + offset_dw, dword_count, eud_size_dw))
		{
			continue;
		}

		if (!use.valid || !use.found || !ShaderDescriptorLoadInPass(use, pass))
		{
			continue;
		}

		if (!ShaderAddDynamicScalarResource(code, bind, info, sload, offset_dw, use, user_sgpr, extended_buffer, instruction_count, memo))
		{
			EXIT("unable to materialize dynamic descriptor: pc=0x%08" PRIx32 " offset_dw=%d dwords=%d kind=%u "
			     "storage=%d textures=%d samplers=%d mappings=%u eud_dw=%u\n",
			     sload.pc, offset_dw, dword_count, static_cast<unsigned>(use.kind), bind->storage_buffers.buffers_num,
			     bind->textures2D.textures_num, bind->samplers.samplers_num,
			     static_cast<unsigned>(bind->dynamic_sloads.records.Size()),
			     static_cast<unsigned>(eud_size_dw));
		}
	}
	if (pass == ShaderDescriptorLoadPass::NonSampler)
	{
		ShaderCollectSplitEudTextures(code, bind, info, extended_buffer, eud_size_dw, user_data_register_base, entry_values, memo);
		// Non-descriptor-width EUD loads (x1, x2, x16) and dynamic-offset EUD loads
		// that static metadata does not cover read the EUD table at run time.
		for (uint32_t index = 0; index < instruction_count && index < entry_values.size(); ++index)
		{
			const auto& sload = code.GetInstructions().At(index);
			if (ShaderScalarLoadDwords(sload.type) == 0 || ShaderDescriptorSLoadDwords(sload) != 0 ||
			    !ShaderMatchesEudPointer(sload.src[0], bind->extended.start_register, user_data_register_base, entry_values[index]))
			{
				continue;
			}
			if (ShaderEudDescriptorLoadIsUnmapped(*bind, sload))
			{
				bind->extended.read_at_runtime = true;
				break;
			}
		}
	}
	}
}

// ShaderDescriptorSLoadDwords, plus a 16-dword load of two 8-dword blocks.
static int ShaderTableSLoadDwords(const ShaderInstruction& sload)
{
	if (sload.type == ShaderInstructionType::SLoadDwordx16 && sload.dst.type == ShaderOperandType::Sgpr && sload.dst.size == 16 &&
	    sload.src_num >= 2 && sload.src[0].type == ShaderOperandType::Sgpr && sload.src[0].size == 2)
	{
		return 16;
	}
	return ShaderDescriptorSLoadDwords(sload);
}

// The pointer pair of a descriptor S_LOAD lies in the shader resource table
// (SRT) user SGPRs, is not the EUD pointer, and still holds its entry value.
static bool ShaderLoadsThroughSrtPointer(const ShaderInstruction& sload, const std::bitset<kShaderScalarLivenessSgprs>& entry_values,
                                         uint16_t srt_size_dw, int user_data_register_base, const ShaderBindResources& bind)
{
	const int reg      = sload.src[0].register_id;
	const int user_reg = reg - user_data_register_base;
	if (user_reg < 0 || user_reg + 1 >= static_cast<int>(srt_size_dw) || user_reg + 1 >= HW::UserSgprInfo::SGPRS_MAX ||
	    reg + 1 >= kShaderScalarLivenessSgprs)
	{
		return false;
	}
	if (bind.extended.used && user_reg == bind.extended.start_register)
	{
		return false;
	}
	return entry_values.test(static_cast<size_t>(reg)) && entry_values.test(static_cast<size_t>(reg + 1));
}

static ShaderDynamicSLoadUse ShaderFindReachingSLoadUse(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t load_index,
                                                        const ShaderInstruction& block);

// Splits the destination of a pointer-table load into descriptors with
// consumers: a block used as one T# or S# stays whole, an 8-dword block may
// also hold two S#, and a 16-dword load is two 8-dword halves. Each block is
// analysed as its own load of the same PC, over every CFG path.
static bool ShaderPartitionDescriptorLoad(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index,
                                          const ShaderInstruction& sload, int first_dword, int dwords,
                                          std::vector<ShaderDescriptorBlock>* blocks, bool* runtime_words)
{
	if (dwords == 16)
	{
		return ShaderPartitionDescriptorLoad(code, cfg, index, sload, first_dword, 8, blocks, runtime_words) &&
		       ShaderPartitionDescriptorLoad(code, cfg, index, sload, first_dword + 8, 8, blocks, runtime_words);
	}
	ShaderInstruction block = sload;
	block.type              = dwords == 4 ? ShaderInstructionType::SLoadDwordx4 : ShaderInstructionType::SLoadDwordx8;
	block.dst.register_id   = sload.dst.register_id + first_dword;
	block.dst.size          = dwords;
	const auto use          = ShaderFindReachingSLoadUse(code, cfg, index, block);
	// A V# that is only read stays a runtime descriptor read through guest
	// device addressing; a written one needs a binding, which that path lacks.
	const bool bound_kind = use.kind != ShaderDynamicSLoadResourceKind::StorageBuffer || use.storage_usage == ShaderStorageUsage::ReadWrite;
	if (use.valid && use.found && bound_kind)
	{
		blocks->push_back({block, first_dword, use});
		return true;
	}
	if (use.valid && use.found && dwords == 4)
	{
		*runtime_words = true;
		return true;
	}
	return dwords == 8 && ShaderPartitionDescriptorLoad(code, cfg, index, sload, first_dword, 4, blocks, runtime_words) &&
	       ShaderPartitionDescriptorLoad(code, cfg, index, sload, first_dword + 4, 4, blocks, runtime_words);
}

static std::vector<ShaderDescriptorBlock> ShaderPartitionTableLoad(const ShaderCode& code, const ShaderControlFlowGraph& cfg,
                                                                   uint32_t index)
{
	std::vector<ShaderDescriptorBlock> blocks;
	const auto&                        sload = code.GetInstructions().At(index);
	bool runtime_words = false;
	if (!cfg.Structurable() ||
	    !ShaderPartitionDescriptorLoad(code, cfg, index, sload, 0, ShaderTableSLoadDwords(sload), &blocks, &runtime_words))
	{
		blocks.clear();
	}
	for (auto& block: blocks)
	{
		block.guest_load = runtime_words;
	}
	return blocks;
}

const std::vector<ShaderDescriptorBlock>& ShaderCodeResourceMemo::TableLoadBlocks(const ShaderCode& code, uint32_t index) const
{
	std::shared_ptr<const ShaderControlFlowGraph> cfg;
	{
		std::shared_lock<std::shared_mutex> lock(m_mutex);
		const auto                          found = m_table_load_blocks.find(index);
		if (found != m_table_load_blocks.end())
		{
			return found->second;
		}
		cfg = m_cfg;
	}
	if (cfg == nullptr)
	{
		cfg = std::make_shared<const ShaderControlFlowGraph>(ShaderBuildControlFlowGraph(code));
	}
	auto                                blocks = ShaderPartitionTableLoad(code, *cfg, index);
	std::unique_lock<std::shared_mutex> lock(m_mutex);
	if (m_cfg == nullptr)
	{
		m_cfg = cfg;
	}
	return m_table_load_blocks.emplace(index, std::move(blocks)).first->second;
}

const std::vector<ShaderPointerTableLoadEntry>& ShaderCodeResourceMemo::PointerTableLoads(const ShaderCode& code) const
{
	std::call_once(
	    m_pointer_table_loads_once,
	    [&]
	    {
		    std::shared_ptr<const ShaderControlFlowGraph> cfg;
		    const auto&                                   instructions = code.GetInstructions();
		    for (uint32_t index = 0; index < instructions.Size(); ++index)
		    {
			    const auto& sload       = instructions.At(index);
			    const int   dword_count = ShaderTableSLoadDwords(sload);
			    int         offset_dw   = 0;
			    if (dword_count == 0 || !ShaderGetSmemConstantDwordOffset(sload, &offset_dw) || offset_dw < 0 ||
			        static_cast<uint32_t>(dword_count) > kMaxSrtPointerTableDwords ||
			        static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dword_count))
			    {
				    continue;
			    }
			    if (cfg == nullptr)
			    {
				    {
					    std::shared_lock<std::shared_mutex> lock(m_mutex);
					    cfg = m_cfg;
				    }
				    if (cfg == nullptr)
				    {
					    cfg = std::make_shared<const ShaderControlFlowGraph>(ShaderBuildControlFlowGraph(code));
					    std::unique_lock<std::shared_mutex> lock(m_mutex);
					    if (m_cfg == nullptr) { m_cfg = cfg; }
				    }
			    }
			    auto blocks = ShaderPartitionTableLoad(code, *cfg, index);
			    if (blocks.empty())
			    {
				    continue;
			    }
			    ShaderPointerTableLoadEntry entry;
			    entry.index     = index;
			    entry.dwords    = dword_count;
			    entry.offset_dw = offset_dw;
			    for (const auto& block: blocks)
			    {
				    entry.has_non_sampler = entry.has_non_sampler || ShaderDescriptorLoadInPass(block.use, ShaderDescriptorLoadPass::NonSampler);
				    entry.has_sampler     = entry.has_sampler || ShaderDescriptorLoadInPass(block.use, ShaderDescriptorLoadPass::Sampler);
			    }
			    entry.blocks = std::move(blocks);
			    m_pointer_table_loads.push_back(std::move(entry));
		    }
	    });
	return m_pointer_table_loads;
}

// The dwords of a nested table that its loads and copied T#s read, or with
// copied_buffers set, that its copied V#s read.
static uint32_t ShaderNestedTableDwords(const ShaderNestedTableLoad& load, bool copied_buffers)
{
	uint32_t table_dwords = 0;
	if (copied_buffers)
	{
		for (const auto& buffer: load.copied_buffers)
		{
			table_dwords = std::max(table_dwords, static_cast<uint32_t>(buffer.offset_dw + 4));
		}
		return table_dwords;
	}
	for (const auto& descriptor: load.loads)
	{
		table_dwords = std::max(table_dwords, static_cast<uint32_t>(descriptor.offset_dw + descriptor.block.dst.size));
	}
	for (const auto& texture: load.copied_textures)
	{
		table_dwords = std::max(table_dwords, static_cast<uint32_t>(texture.offset_dw + 8));
	}
	return table_dwords;
}

// The descriptor table each nested load reads at draw time (the part that
// ShaderNestedTableDwords selects); empty when its pointer load does not read
// through an SRT pointer or that part is empty.
static std::vector<std::vector<uint32_t>> ShaderSnapshotNestedTables(const ShaderCode& code, const std::vector<ShaderNestedTableLoad>& nested,
                                                                     const HW::UserSgprInfo& user_sgpr, uint16_t srt_size_dw,
                                                                     int user_data_register_base, const ShaderScalarFlow& scalar_flow,
                                                                     const ShaderBindResources& bind, bool copied_buffers)
{
	const auto&                        entry_values = scalar_flow.holding_entry_value;
	std::vector<std::vector<uint32_t>> tables(nested.size());
	for (size_t n = 0; n < nested.size(); ++n)
	{
		const auto&    load         = nested[n];
		const auto&    pointer      = code.GetInstructions().At(load.pointer_index);
		const uint32_t table_dwords = ShaderNestedTableDwords(load, copied_buffers);
		if (table_dwords == 0 || load.pointer_index >= entry_values.size() ||
		    !ShaderLoadsThroughSrtPointer(pointer, entry_values[load.pointer_index], srt_size_dw, user_data_register_base, bind))
		{
			continue;
		}
		const int      srt_register = pointer.src[0].register_id - user_data_register_base;
		const uint64_t srt_address  = ((static_cast<uint64_t>(user_sgpr.value[srt_register + 1]) & 0xffffu) << 32u) |
		                             user_sgpr.value[srt_register];
		const auto            pointer_dw = static_cast<uint32_t>(load.pointer_offset_dw);
		std::vector<uint32_t> srt_table(pointer_dw + 2u);
		if (!ShaderSnapshotGuestDescriptorTable(srt_address, pointer_dw + 2u, &srt_table))
		{
			EXIT("unreadable SRT pointer table: pc=0x%08" PRIx32 " sgpr=%d address=0x%016" PRIx64 " dwords=%u\n", pointer.pc,
			     srt_register, srt_address, pointer_dw + 2u);
		}
		const uint64_t table_address = ((static_cast<uint64_t>(srt_table[pointer_dw + 1u]) & 0xffffu) << 32u) | srt_table[pointer_dw];
		tables[n].resize(table_dwords);
		if (table_address == 0 || !ShaderSnapshotGuestDescriptorTable(table_address, table_dwords, &tables[n]))
		{
			EXIT("unreadable descriptor table behind a nested SRT pointer: pc=0x%08" PRIx32 " address=0x%016" PRIx64 " dwords=%u\n",
			     pointer.pc, table_address, table_dwords);
		}
	}
	return tables;
}

// Binds a T# assembled by scalar moves: each piece maps its load's part to the
// T# fields it holds, and the image copy flow carries them to the consumer.
static void ShaderBindNestedCopiedTexture(const ShaderCode& code, const ShaderNestedCopiedTexture& copied, const std::vector<uint32_t>& table,
                                          ShaderBindResources* bind, ShaderParsedUsage* info)
{
	const auto& consumer = code.GetInstructions().At(copied.consumer);
	const bool  reads    = ShaderInstructionReadsImageResource(consumer.type);
	ShaderTextureResource resource {};
	for (int field = 0; field < 8; ++field)
	{
		resource.fields[field] = table[copied.offset_dw + field];
	}
	// A loaded descriptor of buffer type binds no image; its reads return zero.
	if (reads && !ShaderGen5TextureTypeIsImage(resource.Type()))
	{
		ShaderAddLoadedZeroImageResource(&bind->zero_image_resources, consumer.src[1].register_id, consumer.pc - 1u, consumer.pc);
		return;
	}
	const auto usage     = reads ? ShaderTextureUsage::ReadOnly : ShaderTextureUsage::ReadWrite;
	const auto operation = ShaderInstructionUsesImageSampler(consumer.type) ? ShaderInstructionSamplerOperation(consumer.type)
	                                                                        : State::ImageSampleOperation::Regular;
	ShaderGen5SampledTextureShape shape {};
	const bool shape_known = reads && ShaderGen5SampledTextureShapeForMimgDimension(consumer.mimg_dimension, &shape) &&
	                         ShaderGen5InstructionShapeAppliesToType(resource.Type(), shape);
	bool       added_resource = false;
	const int  resource_index = ShaderAddSplitTextureResource(bind, resource, consumer.src[1].register_id, copied.offset_dw, usage,
	                                                          operation, shape, shape_known, &added_resource);
	bool       mapped         = resource_index >= 0;
	for (const auto& piece: copied.pieces)
	{
		const uint32_t first_record = bind->dynamic_sloads.records.Size();
		mapped = mapped && ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::Texture, resource_index,
		                                                piece.block, piece.offset_dw, piece.block.dst.size, piece.field_offset,
		                                                consumer.pc, false, code.GetInstructions().Size());
		for (uint32_t mapping = first_record; mapping < bind->dynamic_sloads.records.Size(); ++mapping)
		{
			bind->dynamic_sloads.records[mapping].guest_load = true;
		}
	}
	if (!mapped)
	{
		EXIT("unable to materialize copied nested SRT image descriptor: pc=0x%08" PRIx32 " dst=%d offset_dw=%d textures=%d\n", consumer.pc,
		     consumer.src[1].register_id, copied.offset_dw, bind->textures2D.textures_num);
	}
	if (added_resource)
	{
		(usage == ShaderTextureUsage::ReadWrite ? info->textures2D_readwrite : info->textures2D_readonly)++;
	}
}

// Binds what nested loads read from their draw-time tables. Like GS user-data
// loads, they keep reading guest memory and their mappings only name the bound
// resources.
static void ShaderBindNestedTableDescriptors(const ShaderCode& code, const std::vector<ShaderNestedTableLoad>& nested,
                                             const std::vector<std::vector<uint32_t>>& tables, const HW::UserSgprInfo& user_sgpr,
                                             ShaderDescriptorLoadPass pass, ShaderBindResources* bind, ShaderParsedUsage* info,
                                             const ShaderCodeResourceMemo* memo)
{
	for (size_t n = 0; n < nested.size(); ++n)
	{
		for (const auto& texture: nested[n].copied_textures)
		{
			if (!tables[n].empty() && pass == ShaderDescriptorLoadPass::NonSampler)
			{
				ShaderBindNestedCopiedTexture(code, texture, tables[n], bind, info);
			}
		}
		for (const auto& load: nested[n].loads)
		{
			if (tables[n].empty() || !ShaderDescriptorLoadInPass(load.use, pass))
			{
				continue;
			}
			const uint32_t first_record = bind->dynamic_sloads.records.Size();
			if (!ShaderAddDynamicScalarResource(code, bind, info, load.block, load.offset_dw, load.use, user_sgpr, tables[n].data(),
			                                    code.GetInstructions().Size(), memo))
			{
				EXIT("unable to materialize nested SRT descriptor: pc=0x%08" PRIx32 " offset_dw=%d dwords=%d kind=%u textures=%d "
				     "samplers=%d\n",
				     load.block.pc, load.offset_dw, load.block.dst.size, static_cast<unsigned>(load.use.kind),
				     bind->textures2D.textures_num, bind->samplers.samplers_num);
			}
			for (uint32_t mapping = first_record; mapping < bind->dynamic_sloads.records.Size(); ++mapping)
			{
				bind->dynamic_sloads.records[mapping].guest_load = true;
			}
		}
	}
}

// An SRT can hold 64-bit pointers to descriptor tables. A T# or S# read through
// such a pointer at a constant offset comes from the table the pointer selects
// at draw time, so it is materialized like an EUD descriptor load; every
// descriptor of a multi-descriptor load must have consumers. Buffer
// descriptors keep their existing paths. images_only also leaves written
// table V# and nested tables to the stage's own buffer paths (the vertex front).
static bool ShaderEntryUserWord(const ShaderSgprEntrySources& sources, int reg, const HW::UserSgprInfo& user_sgpr, int user_sgpr_num,
                                int user_data_register_base, uint32_t* value);

// Word 0 is the first dword of an S_LOAD narrower than a V#: that load is mapped whole from the row. Any other word 0
// (an inner dword of a wider load, or a copy) takes only the slot, in the V# register itself.
static bool ShaderComposedWord0LoadMapsWhole(const ShaderInstruction& word0, int base)
{
	return ShaderInstructionIsScalarMemoryLoad(word0.type) && word0.dst.register_id == base && word0.dst.size < 4;
}

void ShaderCollectPointerTableResources(const ShaderCode& code, ShaderBindResources* bind, const HW::UserSgprInfo& user_sgpr,
                                        int user_sgpr_num, ShaderParsedUsage* info, uint16_t srt_size_dw, int user_data_register_base,
                                        const ShaderScalarFlow& scalar_flow, const ShaderCodeResourceMemo* memo, bool images_only)
{
	EXIT_IF(bind == nullptr || info == nullptr);
	if (srt_size_dw < 2u)
	{
		return;
	}
	const auto& entry_values = scalar_flow.holding_entry_value;
	const uint32_t instruction_count = code.GetInstructions().Size();
	const auto     direct_nested     = memo == nullptr ? ShaderFindNestedTableLoads(code) : std::vector<ShaderNestedTableLoad> {};
	const auto&    nested            = memo != nullptr ? memo->NestedTableLoads(code) : direct_nested;
	const auto     nested_tables =
	    ShaderSnapshotNestedTables(code, nested, user_sgpr, srt_size_dw, user_data_register_base, scalar_flow, *bind, false);

	const auto collect_split_srt_textures = [&]()
	{
		const auto  direct_splits  = memo == nullptr ? ShaderFindSplitPointerTextures(code) : std::vector<ShaderSplitPointerTexture> {};
		const auto& split_textures = memo != nullptr ? memo->SplitPointerTextures(code) : direct_splits;
		for (const auto& split: split_textures)
		{
			if (split.pieces.empty())
			{
				continue;
			}
			bool all_srt         = true;
			bool already_covered = false;
			for (const auto& piece: split.pieces)
			{
				if (piece.load_index >= entry_values.size() ||
				    !ShaderLoadsThroughSrtPointer(code.GetInstructions().At(piece.load_index), entry_values[piece.load_index], srt_size_dw,
				                                  user_data_register_base, *bind))
				{
					all_srt = false;
					break;
				}
				if (ShaderDynamicSLoadOverlapsPiece(*bind, piece))
				{
					already_covered = true;
					break;
				}
			}
			if (!all_srt || already_covered)
			{
				continue;
			}
			const auto&           first_load   = code.GetInstructions().At(split.pieces.front().load_index);
			const int             pointer      = first_load.src[0].register_id - user_data_register_base;
			const uint64_t        address      = ((static_cast<uint64_t>(user_sgpr.value[pointer + 1]) & 0xffffu) << 32u) | user_sgpr.value[pointer];
			const uint32_t        table_dwords = static_cast<uint32_t>(split.offset_dw) + 8u;
			std::vector<uint32_t> table(table_dwords);
			if (!ShaderSnapshotGuestDescriptorTable(address, table_dwords, table.data()))
			{
				EXIT("unreadable descriptor table behind an SRT pointer: pc=0x%08" PRIx32 " sgpr=%d address=0x%016" PRIx64 " dwords=%u\n",
				     first_load.pc, pointer, address, table_dwords);
			}
			ShaderBindSplitPointerTexture(code, split, table.data(), true, bind, info);
		}
	};

	// Written V#s the program composes from SRT table words: the fields are composed here from one snapshot,
	// and the load of word 0 is mapped to the row.
	const auto collect_composed_srt_buffers = [&]()
	{
		if (images_only)
		{
			return;
		}
		const auto  direct_composed  = memo == nullptr ? ShaderFindComposedPointerBuffers(code) : std::vector<ShaderComposedPointerBuffer> {};
		const auto& composed_buffers = memo != nullptr ? memo->ComposedPointerBuffers(code) : direct_composed;
		for (const auto& composed: composed_buffers)
		{
			const auto& word0       = code.GetInstructions().At(composed.word0_load);
			const bool  through_srt = std::all_of(composed.loads.begin(), composed.loads.end(),
			                                      [&](uint32_t load)
			                                      {
				                                      return load < entry_values.size() &&
				                                             ShaderLoadsThroughSrtPointer(code.GetInstructions().At(load), entry_values[load],
				                                                                          srt_size_dw, user_data_register_base, *bind);
			                                      });
			const int base   = composed.base_register;
			bool      mapped = false;
			for (const auto& record: bind->dynamic_sloads.records)
			{
				mapped = mapped || (record.instruction_pc == word0.pc && base >= record.destination_register &&
				                    base < record.destination_register + record.dword_count);
			}
			// A copied word is the user-data word its source SGPR holds at the copy.
			std::array<uint32_t, 4> copied {};
			bool                    copies_user_data = true;
			for (int word = 0; word < 4 && copies_user_data; ++word)
			{
				const uint32_t copy = composed.entry_copy[word];
				copies_user_data    = copy == UINT32_MAX ||
				                   (copy < scalar_flow.entry_sources.size() &&
				                    ShaderEntryUserWord(scalar_flow.entry_sources[copy], code.GetInstructions().At(copy).src[0].register_id,
				                                        user_sgpr, user_sgpr_num, user_data_register_base,
				                                        &copied[static_cast<size_t>(word)]));
			}
			if (!through_srt || mapped || !copies_user_data)
			{
				continue;
			}
			const int      pointer      = composed.pointer_register - user_data_register_base;
			const uint64_t address      = ((static_cast<uint64_t>(user_sgpr.value[pointer + 1]) & 0xffffu) << 32u) | user_sgpr.value[pointer];
			const uint32_t table_dwords = static_cast<uint32_t>(std::max(*std::max_element(composed.table_dw.begin(), composed.table_dw.end()),
			                                                             *std::max_element(composed.addend_dw.begin(), composed.addend_dw.end()))) +
			                              1u;
			std::vector<uint32_t> table(table_dwords);
			if (!ShaderSnapshotGuestDescriptorTable(address, table_dwords, table.data()))
			{
				EXIT("unreadable descriptor table behind an SRT pointer: pc=0x%08" PRIx32 " sgpr=%d address=0x%016" PRIx64 " dwords=%u\n",
				     word0.pc, pointer, address, table_dwords);
			}
			ShaderBufferResource resource {};
			for (int word = 0; word < 4; ++word)
			{
				const int  dw     = composed.table_dw[word];
				const bool copies = composed.entry_copy[word] != UINT32_MAX;
				if (!copies && dw < 0)
				{
					resource.fields[word] = composed.constant[word];
					continue;
				}
				const int      addend = composed.addend_dw[word];
				const uint32_t source = copies ? copied[static_cast<size_t>(word)] : table[dw] + (addend >= 0 ? table[addend] : 0u);
				resource.fields[word] = (source & composed.and_mask[word]) | composed.or_mask[word];
			}
			bool      added = false;
			const int row   = ShaderAddDynamicStorageRow(bind, info, resource, ShaderStorageUsage::ReadWrite, composed.table_dw[0], base, &added);
			// Otherwise word 0's write keeps its value and the V# register then takes the slot.
			const bool        maps_whole = ShaderComposedWord0LoadMapsWhole(word0, base);
			ShaderInstruction slot_write = word0;
			slot_write.dst.register_id   = base;
			slot_write.dst.size          = maps_whole ? word0.dst.size : 1;
			const uint32_t first_record  = bind->dynamic_sloads.records.Size();
			const bool     mapped_row    = row >= 0 && ShaderAddDynamicSLoadMapping(&bind->dynamic_sloads, ShaderDynamicSLoadResourceKind::StorageBuffer,
			                                                                     row, slot_write, composed.table_dw[0], slot_write.dst.size, 0,
			                                                                     composed.last_consumer_pc, false, instruction_count);
			for (uint32_t mapping = first_record; mapping < bind->dynamic_sloads.records.Size() && !maps_whole; ++mapping)
			{
				bind->dynamic_sloads.records[mapping].guest_load = true;
			}
			if (!mapped_row)
			{
				EXIT("unable to materialize a composed SRT buffer descriptor: pc=0x%08" PRIx32 " dst=%d offset_dw=%d buffers=%d\n", word0.pc,
				     word0.dst.register_id, composed.table_dw[0], bind->storage_buffers.buffers_num);
			}
		}
	};

	if (memo != nullptr)
	{
		const auto& entries = memo->PointerTableLoads(code);
		// Snapshot each active SRT pointer-table load once for both passes instead
		// of scanning the full instruction stream and re-snapshotting per pass.
		struct ActiveEntry
		{
			const ShaderPointerTableLoadEntry* entry = nullptr;
			std::vector<uint32_t>              table;
		};
		std::vector<ActiveEntry> active;
		if (!entries.empty())
		{
			active.reserve(entries.size());
			for (const auto& entry: entries)
			{
				if (entry.index >= entry_values.size())
				{
					continue;
				}
				const auto& sload = code.GetInstructions().At(entry.index);
				if (!ShaderLoadsThroughSrtPointer(sload, entry_values[entry.index], srt_size_dw, user_data_register_base, *bind))
				{
					continue;
				}
				const int      pointer = sload.src[0].register_id - user_data_register_base;
				const uint64_t address = ((static_cast<uint64_t>(user_sgpr.value[pointer + 1]) & 0xffffu) << 32u) | user_sgpr.value[pointer];
				const uint32_t table_dwords = static_cast<uint32_t>(entry.offset_dw) + static_cast<uint32_t>(entry.dwords);
				ActiveEntry item {&entry, std::vector<uint32_t>(table_dwords)};
				if (!ShaderSnapshotGuestDescriptorTable(address, table_dwords, item.table.data()))
				{
					EXIT("unreadable descriptor table behind an SRT pointer: pc=0x%08" PRIx32 " sgpr=%d address=0x%016" PRIx64
					     " dwords=%d\n",
					     sload.pc, pointer, address, entry.offset_dw + entry.dwords);
				}
				active.push_back(std::move(item));
			}
		}
		for (const auto pass: {ShaderDescriptorLoadPass::NonSampler, ShaderDescriptorLoadPass::Sampler})
		{
			if (!images_only)
			{
				ShaderBindNestedTableDescriptors(code, nested, nested_tables, user_sgpr, pass, bind, info, memo);
			}
			for (const auto& item: active)
			{
				const auto& entry = *item.entry;
				if (!(pass == ShaderDescriptorLoadPass::NonSampler ? entry.has_non_sampler : entry.has_sampler))
				{
					continue;
				}
				const auto& sload = code.GetInstructions().At(entry.index);
				for (const auto& block: entry.blocks)
				{
					if (!ShaderDescriptorLoadInPass(block.use, pass) ||
					    (images_only && block.use.kind == ShaderDynamicSLoadResourceKind::StorageBuffer))
					{
						continue;
					}
					const uint32_t first_record = bind->dynamic_sloads.records.Size();
					if (!ShaderAddDynamicScalarResource(code, bind, info, block.load, entry.offset_dw + block.first_dword, block.use,
					                                    user_sgpr, item.table.data(), instruction_count, memo))
					{
						EXIT("unable to materialize SRT pointer descriptor: pc=0x%08" PRIx32 " offset_dw=%d dwords=%d kind=%u textures=%d "
						     "samplers=%d\n",
						     sload.pc, entry.offset_dw + block.first_dword, block.load.dst.size, static_cast<unsigned>(block.use.kind),
						     bind->textures2D.textures_num, bind->samplers.samplers_num);
					}
					for (uint32_t mapping = first_record; block.guest_load && mapping < bind->dynamic_sloads.records.Size(); ++mapping)
					{
						bind->dynamic_sloads.records[mapping].guest_load = true;
					}
				}
			}
			if (pass == ShaderDescriptorLoadPass::NonSampler)
			{
				collect_split_srt_textures();
				collect_composed_srt_buffers();
			}
		}
		return;
	}

	for (const auto pass: {ShaderDescriptorLoadPass::NonSampler, ShaderDescriptorLoadPass::Sampler})
	{
	if (!images_only)
	{
		ShaderBindNestedTableDescriptors(code, nested, nested_tables, user_sgpr, pass, bind, info, memo);
	}
	for (uint32_t index = 0; index < instruction_count && index < entry_values.size(); ++index)
	{
		const auto& sload       = code.GetInstructions().At(index);
		const int   dword_count = ShaderTableSLoadDwords(sload);
		int         offset_dw   = 0;
		if (dword_count == 0 || !ShaderLoadsThroughSrtPointer(sload, entry_values[index], srt_size_dw, user_data_register_base, *bind) ||
		    !ShaderGetSmemConstantDwordOffset(sload, &offset_dw) || offset_dw < 0 ||
		    static_cast<uint32_t>(dword_count) > kMaxSrtPointerTableDwords ||
		    static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dword_count))
		{
			continue;
		}
		const auto blocks = ShaderPartitionTableLoad(code, ShaderBuildControlFlowGraph(code), index);
		if (blocks.empty())
		{
			continue;
		}

		const int      pointer = sload.src[0].register_id - user_data_register_base;
		const uint64_t address = ((static_cast<uint64_t>(user_sgpr.value[pointer + 1]) & 0xffffu) << 32u) | user_sgpr.value[pointer];
		const uint32_t table_dwords = static_cast<uint32_t>(offset_dw) + static_cast<uint32_t>(dword_count);
		std::vector<uint32_t> table(table_dwords);
		if (!ShaderSnapshotGuestDescriptorTable(address, table_dwords, &table))
		{
			EXIT("unreadable descriptor table behind an SRT pointer: pc=0x%08" PRIx32 " sgpr=%d address=0x%016" PRIx64
			     " dwords=%d\n",
			     sload.pc, pointer, address, offset_dw + dword_count);
		}
		for (const auto& block: blocks)
		{
			if (!ShaderDescriptorLoadInPass(block.use, pass) ||
			    (images_only && block.use.kind == ShaderDynamicSLoadResourceKind::StorageBuffer))
			{
				continue;
			}
			const uint32_t first_record = bind->dynamic_sloads.records.Size();
			if (!ShaderAddDynamicScalarResource(code, bind, info, block.load, offset_dw + block.first_dword, block.use, user_sgpr,
				                                table.data(), instruction_count, memo))
			{
				EXIT("unable to materialize SRT pointer descriptor: pc=0x%08" PRIx32 " offset_dw=%d dwords=%d kind=%u textures=%d "
				     "samplers=%d\n",
				     sload.pc, offset_dw + block.first_dword, block.load.dst.size, static_cast<unsigned>(block.use.kind),
				     bind->textures2D.textures_num, bind->samplers.samplers_num);
			}
			for (uint32_t mapping = first_record; block.guest_load && mapping < bind->dynamic_sloads.records.Size(); ++mapping)
			{
				bind->dynamic_sloads.records[mapping].guest_load = true;
			}
		}
	}
	if (pass == ShaderDescriptorLoadPass::NonSampler)
	{
		collect_split_srt_textures();
		collect_composed_srt_buffers();
	}
	}
}

// The value a scalar instruction writes into its single destination SGPR when
// every source is a constant.
static bool ShaderOperandIsPlainConstant(const ShaderOperand& operand)
{
	return (operand.type == ShaderOperandType::IntegerInlineConstant || operand.type == ShaderOperandType::LiteralConstant) &&
	       operand.multiplier == 1.0f && !operand.absolute && !operand.negate;
}

static bool ShaderConstantSgprWrite(const ShaderInstruction& inst, uint32_t* value)
{
	const auto constant = ShaderOperandIsPlainConstant;
	if (inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != 1)
	{
		return false;
	}
	if ((inst.type == ShaderInstructionType::SMovB32 || inst.type == ShaderInstructionType::SMovkI32) && inst.src_num == 1 &&
	    constant(inst.src[0]))
	{
		*value = inst.src[0].constant.u;
		return true;
	}
	if (inst.type == ShaderInstructionType::SBfmB32 && inst.src_num == 2 && constant(inst.src[0]) && constant(inst.src[1]))
	{
		// RDNA2 ISA: D.u = ((1 << S0.u[4:0]) - 1) << S1.u[4:0].
		*value = ((uint32_t {1} << (inst.src[0].constant.u & 31u)) - 1u) << (inst.src[1].constant.u & 31u);
		return true;
	}
	if (inst.type == ShaderInstructionType::SLshlB32 && inst.src_num == 2 && constant(inst.src[0]) && constant(inst.src[1]))
	{
		// RDNA2 ISA: D.u = S0.u << S1.u[4:0].
		*value = inst.src[0].constant.u << (inst.src[1].constant.u & 31u);
		return true;
	}
	if (inst.type == ShaderInstructionType::SBrevB32 && inst.src_num == 1 && constant(inst.src[0]))
	{
		// RDNA2 ISA: D.u[31:0] = S0.u[0:31].
		uint32_t source = inst.src[0].constant.u;
		*value          = 0;
		for (int bit = 0; bit < 32; ++bit, source >>= 1u)
		{
			*value = (*value << 1u) | (source & 1u);
		}
		return true;
	}
	return false;
}

// S_MOV_B64 of a constant whose sign bit is clear (the high word is zero either way), or S_BFM_B64.
static bool ShaderConstantSgprPairWrite(const ShaderInstruction& inst, uint64_t* value)
{
	const auto constant = ShaderOperandIsPlainConstant;
	if (inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != 2)
	{
		return false;
	}
	if (inst.type == ShaderInstructionType::SMovB64 && inst.src_num == 1 && constant(inst.src[0]) && (inst.src[0].constant.u >> 31u) == 0u)
	{
		*value = inst.src[0].constant.u;
		return true;
	}
	if (inst.type == ShaderInstructionType::SBfmB64 && inst.src_num == 2 && constant(inst.src[0]) && constant(inst.src[1]))
	{
		// RDNA2 ISA: D.u64 = ((1 << S0.u[5:0]) - 1) << S1.u[5:0].
		*value = ((uint64_t {1} << (inst.src[0].constant.u & 63u)) - 1u) << (inst.src[1].constant.u & 63u);
		return true;
	}
	return false;
}

struct ShaderConstantSgprState
{
	std::array<uint32_t, kShaderScalarLivenessSgprs> values {};
	std::bitset<kShaderScalarLivenessSgprs>          known;
	std::vector<uint32_t>                            spill_values;
	std::vector<uint8_t>                             spill_known;
	bool                                             reachable = false;
	bool                                             queued    = false;
};

using ShaderConstantWorklist = std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<uint32_t>>;

static void ShaderForgetSgprs(const ShaderOperand& operand, ShaderConstantSgprState* state)
{
	if (operand.type != ShaderOperandType::Sgpr)
	{
		return;
	}
	for (int reg = std::max(operand.register_id, 0); reg < operand.register_id + operand.size && reg < kShaderScalarLivenessSgprs; ++reg)
	{
		state->known.reset(static_cast<size_t>(reg));
	}
}

static void ShaderMergeConstantSgprs(uint32_t index, const ShaderConstantSgprState& outgoing, std::vector<ShaderConstantSgprState>* states,
                                     ShaderConstantWorklist* work)
{
	auto& state = (*states)[index];
	if (!state.reachable)
	{
		state.values       = outgoing.values;
		state.known        = outgoing.known;
		state.spill_values = outgoing.spill_values;
		state.spill_known  = outgoing.spill_known;
		state.reachable    = true;
		if (!state.queued)
		{
			state.queued = true;
			work->push(index);
		}
		return;
	}
	auto known = state.known & outgoing.known;
	for (int reg = 0; reg < kShaderScalarLivenessSgprs; ++reg)
	{
		if (known.test(static_cast<size_t>(reg)) && state.values[static_cast<size_t>(reg)] != outgoing.values[static_cast<size_t>(reg)])
		{
			known.reset(static_cast<size_t>(reg));
		}
	}
	bool changed = known != state.known;
	state.known  = known;
	for (size_t slot = 0; slot < state.spill_known.size(); ++slot)
	{
		const uint8_t merged =
		    (state.spill_known[slot] != 0u && outgoing.spill_known[slot] != 0u && state.spill_values[slot] == outgoing.spill_values[slot]) ? 1u
		                                                                                                                                   : 0u;
		if (merged != state.spill_known[slot])
		{
			state.spill_known[slot] = merged;
			changed                 = true;
		}
	}
	if (changed && !state.queued)
	{
		state.queued = true;
		work->push(index);
	}
}

static uint32_t ShaderUniqueReachingWrite(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index,
                                          const ShaderOperand& range);

// S# word 3 bits the sampler decode reads (ShaderSamplerResource): border color pointer [11:0], bit 28 and
// border color type [31:30]. The RDNA2 S# definition gives bits [27:12] no field.
constexpr uint32_t kShaderSamplerWord3DecodedBits = 0xD0000FFFu;

// An S# word 3 that S_LSHL_B32 shifts from the low dword of an S_QUADMASK_B64 result by a constant: zero
// wherever the sampler decode reads it when no bit the quad mask can set (D[15:0], RDNA2 ISA) lands there.
static bool ShaderMaskedSamplerWord3(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index, int reg, uint32_t* value)
{
	const auto&   instructions = code.GetInstructions();
	ShaderOperand word;
	word.type                  = ShaderOperandType::Sgpr;
	word.register_id           = reg;
	word.size                  = 1;
	const uint32_t shift_index = ShaderUniqueReachingWrite(code, cfg, index, word);
	if (shift_index == UINT32_MAX)
	{
		return false;
	}
	const auto& shift = instructions.At(shift_index);
	if (shift.type != ShaderInstructionType::SLshlB32 || shift.src_num != 2 || !ShaderOperandIsPlainConstant(shift.src[1]) ||
	    shift.src[0].size != 1 || (shift.src[0].type != ShaderOperandType::Sgpr && shift.src[0].type != ShaderOperandType::VccLo))
	{
		return false;
	}
	const uint32_t mask_index = ShaderUniqueReachingWrite(code, cfg, shift_index, shift.src[0]);
	if (mask_index == UINT32_MAX)
	{
		return false;
	}
	const auto& mask = instructions.At(mask_index);
	if ((mask.type != ShaderInstructionType::SQuadmaskB64 && mask.type != ShaderInstructionType::SQuadmaskB32) ||
	    mask.dst.type != shift.src[0].type || mask.dst.register_id != shift.src[0].register_id)
	{
		return false;
	}
	const uint32_t mask_bits = mask.type == ShaderInstructionType::SQuadmaskB32 ? 0xFFu : 0xFFFFu;
	const uint32_t reachable = mask_bits << (shift.src[1].constant.u & 31u);
	if ((reachable & kShaderSamplerWord3DecodedBits) != 0u)
	{
		return false;
	}
	*value = 0;
	return true;
}

struct ShaderConstantSpillTable
{
	std::unordered_map<uint32_t, uint32_t>            slot_by_key;
	std::unordered_map<int, std::vector<uint32_t>>    slots_by_vgpr;

	static uint32_t Key(int vgpr, int lane)
	{
		return (static_cast<uint32_t>(vgpr) << 6u) | static_cast<uint32_t>(lane & 63);
	}

	uint32_t FindSlot(int vgpr, int lane) const
	{
		const auto it = slot_by_key.find(Key(vgpr, lane));
		return it == slot_by_key.end() ? UINT32_MAX : it->second;
	}

	uint32_t Size() const { return static_cast<uint32_t>(slot_by_key.size()); }
};

static ShaderConstantSpillTable ShaderBuildConstantSpillTable(const ShaderCode& code)
{
	ShaderConstantSpillTable       table;
	std::unordered_set<uint32_t>   written;
	const auto&                    instructions = code.GetInstructions();
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst = instructions.At(index);
		int         lane = 0;
		if (inst.type == ShaderInstructionType::VWritelaneB32 && inst.dst.type == ShaderOperandType::Vgpr && inst.dst.register_id >= 0 &&
		    inst.src_num >= 2 && ShaderStaticLane(inst.src[1], &lane))
		{
			written.insert(ShaderConstantSpillTable::Key(inst.dst.register_id, lane));
		}
	}
	if (written.empty())
	{
		return table;
	}
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst = instructions.At(index);
		int         lane = 0;
		if (inst.type != ShaderInstructionType::VReadlaneB32 || inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != 1 ||
		    inst.src_num < 2 || inst.src[0].type != ShaderOperandType::Vgpr || inst.src[0].register_id < 0 ||
		    !ShaderStaticLane(inst.src[1], &lane))
		{
			continue;
		}
		const uint32_t key = ShaderConstantSpillTable::Key(inst.src[0].register_id, lane);
		if (written.count(key) == 0u || table.slot_by_key.count(key) != 0u)
		{
			continue;
		}
		const uint32_t slot = table.Size();
		table.slot_by_key.emplace(key, slot);
		table.slots_by_vgpr[inst.src[0].register_id].push_back(slot);
	}
	return table;
}

static void ShaderForgetSpillVgprRange(const ShaderOperand& operand, const ShaderConstantSpillTable& spills, ShaderConstantSgprState* state)
{
	if (operand.type != ShaderOperandType::Vgpr || spills.slots_by_vgpr.empty())
	{
		return;
	}
	const int count = std::max(operand.size, 1);
	for (int reg = operand.register_id; reg < operand.register_id + count; ++reg)
	{
		const auto it = spills.slots_by_vgpr.find(reg);
		if (it == spills.slots_by_vgpr.end())
		{
			continue;
		}
		for (const uint32_t slot: it->second)
		{
			state->spill_known[slot] = 0u;
		}
	}
}

static void ShaderTransferConstantSgprs(const ShaderInstruction& inst, const ShaderConstantSgprState& incoming,
                                        const ShaderConstantSpillTable& spills, ShaderConstantSgprState* outgoing)
{
	ShaderForgetSgprs(inst.dst, outgoing);
	ShaderForgetSgprs(inst.dst2, outgoing);

	uint32_t value = 0;
	if (ShaderConstantSgprWrite(inst, &value) && inst.dst.register_id >= 0 && inst.dst.register_id < kShaderScalarLivenessSgprs)
	{
		outgoing->values[static_cast<size_t>(inst.dst.register_id)] = value;
		outgoing->known.set(static_cast<size_t>(inst.dst.register_id));
	}
	uint64_t pair_value = 0;
	if (ShaderConstantSgprPairWrite(inst, &pair_value) && inst.dst.register_id >= 0 &&
	    inst.dst.register_id + 2 <= kShaderScalarLivenessSgprs)
	{
		const auto reg            = static_cast<size_t>(inst.dst.register_id);
		outgoing->values[reg]     = static_cast<uint32_t>(pair_value);
		outgoing->values[reg + 1] = static_cast<uint32_t>(pair_value >> 32u);
		outgoing->known.set(reg);
		outgoing->known.set(reg + 1);
	}
	// Propagate SGPR-to-SGPR copies of known constants.
	if (inst.type == ShaderInstructionType::SMovB32 && inst.dst.type == ShaderOperandType::Sgpr && inst.dst.size == 1 &&
	    inst.src_num == 1 && inst.src[0].type == ShaderOperandType::Sgpr && inst.src[0].size == 1 && inst.dst.register_id >= 0 &&
	    inst.dst.register_id < kShaderScalarLivenessSgprs && inst.src[0].register_id >= 0 &&
	    inst.src[0].register_id < kShaderScalarLivenessSgprs && incoming.known.test(static_cast<size_t>(inst.src[0].register_id)))
	{
		outgoing->values[static_cast<size_t>(inst.dst.register_id)] = incoming.values[static_cast<size_t>(inst.src[0].register_id)];
		outgoing->known.set(static_cast<size_t>(inst.dst.register_id));
	}
	if (inst.type == ShaderInstructionType::SMovB64 && inst.dst.type == ShaderOperandType::Sgpr && inst.dst.size == 2 &&
	    inst.src_num == 1 && inst.src[0].type == ShaderOperandType::Sgpr && inst.src[0].size == 2 && inst.dst.register_id >= 0 &&
	    inst.dst.register_id + 2 <= kShaderScalarLivenessSgprs && inst.src[0].register_id >= 0 &&
	    inst.src[0].register_id + 2 <= kShaderScalarLivenessSgprs)
	{
		for (int word = 0; word < 2; ++word)
		{
			const auto src_reg = static_cast<size_t>(inst.src[0].register_id + word);
			if (incoming.known.test(src_reg))
			{
				const auto dst_reg       = static_cast<size_t>(inst.dst.register_id + word);
				outgoing->values[dst_reg] = incoming.values[src_reg];
				outgoing->known.set(dst_reg);
			}
		}
	}
	if (spills.Size() == 0u)
	{
		return;
	}
	// Track SGPR constants spilled to static VGPR lanes (V_WRITELANE_B32 / V_READLANE_B32, which ignore EXEC).
	int lane = 0;
	if (inst.type == ShaderInstructionType::VWritelaneB32 && inst.dst.type == ShaderOperandType::Vgpr && inst.src_num >= 2)
	{
		if (!ShaderStaticLane(inst.src[1], &lane))
		{
			ShaderForgetSpillVgprRange(inst.dst, spills, outgoing);
			return;
		}
		const uint32_t slot = spills.FindSlot(inst.dst.register_id, lane);
		if (slot == UINT32_MAX)
		{
			return;
		}
		if (inst.src[0].type == ShaderOperandType::Sgpr && inst.src[0].size == 1 && inst.src[0].register_id >= 0 &&
		    inst.src[0].register_id < kShaderScalarLivenessSgprs && incoming.known.test(static_cast<size_t>(inst.src[0].register_id)))
		{
			outgoing->spill_values[slot] = incoming.values[static_cast<size_t>(inst.src[0].register_id)];
			outgoing->spill_known[slot]  = 1u;
		} else if (ShaderOperandIsPlainConstant(inst.src[0]))
		{
			outgoing->spill_values[slot] = inst.src[0].constant.u;
			outgoing->spill_known[slot]  = 1u;
		} else
		{
			outgoing->spill_known[slot] = 0u;
		}
		return;
	}
	ShaderForgetSpillVgprRange(inst.dst, spills, outgoing);
	ShaderForgetSpillVgprRange(inst.dst2, spills, outgoing);
	if (inst.type == ShaderInstructionType::VReadlaneB32 && inst.dst.type == ShaderOperandType::Sgpr && inst.dst.size == 1 &&
	    inst.dst.register_id >= 0 && inst.dst.register_id < kShaderScalarLivenessSgprs && inst.src_num >= 2 &&
	    inst.src[0].type == ShaderOperandType::Vgpr && ShaderStaticLane(inst.src[1], &lane))
	{
		const uint32_t slot = spills.FindSlot(inst.src[0].register_id, lane);
		if (slot != UINT32_MAX && incoming.spill_known[slot] != 0u)
		{
			outgoing->values[static_cast<size_t>(inst.dst.register_id)] = incoming.spill_values[slot];
			outgoing->known.set(static_cast<size_t>(inst.dst.register_id));
		}
	}
}

// A forward flow of the SGPR words constant scalar writes leave; joins keep a
// word only when every incoming path agrees on it.
std::vector<ShaderConstantSamplerRead> ShaderFindConstantSamplerReads(const ShaderCode& code)
{
	std::vector<ShaderConstantSamplerRead> reads;
	const auto&                            instructions = code.GetInstructions();
	const auto                             indices      = ShaderIndexInstructions(code);
	if (indices.image_samplers.empty() || instructions.Size() == 0)
	{
		return reads;
	}
	std::unordered_map<uint32_t, uint32_t> by_pc;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		by_pc.emplace(instructions.At(index).pc, index);
	}
	const auto                           spills = ShaderBuildConstantSpillTable(code);
	std::vector<ShaderConstantSgprState> states(instructions.Size());
	ShaderConstantWorklist               work;
	ShaderConstantSgprState              entry;
	entry.spill_values.assign(spills.Size(), 0u);
	entry.spill_known.assign(spills.Size(), 0u);
	ShaderMergeConstantSgprs(0, entry, &states, &work);
	while (!work.empty())
	{
		const uint32_t index = work.top();
		work.pop();
		states[index].queued = false;
		const auto& inst     = instructions.At(index);
		// Calls and computed jumps leave the static flow: no word is proven.
		if (inst.type == ShaderInstructionType::SSetpcB64 || inst.type == ShaderInstructionType::SSwappcB64)
		{
			return {};
		}
		auto outgoing = states[index];
		ShaderTransferConstantSgprs(inst, states[index], spills, &outgoing);
		if (ShaderInstructionHasStaticBranchTarget(inst.type))
		{
			const auto target = by_pc.find(ShaderLabel(inst).GetDst());
			if (target == by_pc.end())
			{
				return {};
			}
			ShaderMergeConstantSgprs(target->second, outgoing, &states, &work);
			if (inst.type == ShaderInstructionType::SBranch)
			{
				continue;
			}
		}
		if (inst.type != ShaderInstructionType::SEndpgm && index + 1u < instructions.Size())
		{
			ShaderMergeConstantSgprs(index + 1u, outgoing, &states, &work);
		}
	}
	std::optional<ShaderControlFlowGraph> cfg;
	for (const uint32_t index: indices.image_samplers)
	{
		const auto& inst  = instructions.At(index);
		const auto& state = states[index];
		const int   first = inst.src[2].register_id;
		if (!state.reachable || inst.src_num < 3 || inst.src[2].type != ShaderOperandType::Sgpr || inst.src[2].size != 4 || first < 0 ||
		    first + 4 > kShaderScalarLivenessSgprs)
		{
			continue;
		}
		ShaderConstantSamplerRead read {index, {}};
		bool                      known = true;
		for (int field = 0; field < 4 && known; ++field)
		{
			known                     = state.known.test(static_cast<size_t>(first + field));
			read.resource.fields[field] = state.values[static_cast<size_t>(first + field)];
			if (!known && field == 3)
			{
				if (!cfg.has_value())
				{
					cfg.emplace(ShaderBuildControlFlowGraph(code));
				}
				known = ShaderMaskedSamplerWord3(code, *cfg, index, first + 3, &read.resource.fields[3]);
			}
		}
		if (known)
		{
			reads.push_back(read);
		}
	}
	return reads;
}

const std::vector<ShaderConstantSamplerRead>& ShaderCodeResourceMemo::ConstantSamplerReads(const ShaderCode& code) const
{
	std::call_once(m_constant_sampler_reads_once, [&] { m_constant_sampler_reads = ShaderFindConstantSamplerReads(code); });
	return m_constant_sampler_reads;
}

// Binds an S# whose words are fixed for the draw to the image read inst, reusing
// an equal sampler: the words are not in user data, so they bind like a loaded
// S#, from the recorded fields.
static void ShaderBindFixedSampler(ShaderBindResources* bind, ShaderParsedUsage* info, const ShaderInstruction& inst,
                                   const ShaderSamplerResource& resource, int user_data_register_base)
{
	const auto operation     = ShaderInstructionSamplerOperation(inst.type);
	int        sampler_index = -1;
	for (int index = 0; index < bind->samplers.samplers_num; ++index)
	{
		if (bind->samplers.dynamic_sload[index] && ShaderSamplerResourcesEqual(bind->samplers.samplers[index], resource) &&
		    bind->samplers.operations[index] == operation)
		{
			sampler_index = index;
			break;
		}
	}
	if (sampler_index < 0)
	{
		if (bind->samplers.samplers_num >= ShaderSamplerResources::RES_MAX)
		{
			EXIT("shader sampler resource capacity exceeded by a fixed sampler: pc=0x%08" PRIx32 "\n", inst.pc);
		}
		sampler_index                                = bind->samplers.samplers_num++;
		bind->samplers.samplers[sampler_index]       = resource;
		bind->samplers.operations[sampler_index]     = operation;
		bind->samplers.slots[sampler_index]          = -1;
		bind->samplers.start_register[sampler_index] = inst.src[2].register_id - user_data_register_base;
		bind->samplers.extended[sampler_index]       = false;
		bind->samplers.dynamic_sload[sampler_index]  = true;
		info->samplers++;
	}
	bind->constant_samplers.Add(ShaderConstantSampler {inst.pc, sampler_index});
}

void ShaderCollectConstantSamplers(const ShaderCode& code, ShaderBindResources* bind, ShaderParsedUsage* info,
                                   int user_data_register_base, const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr || info == nullptr);
	bind->constant_samplers.Clear();
	const auto  direct = memo == nullptr ? ShaderFindConstantSamplerReads(code) : std::vector<ShaderConstantSamplerRead> {};
	const auto& reads  = memo != nullptr ? memo->ConstantSamplerReads(code) : direct;
	for (const auto& read: reads)
	{
		const auto& inst     = code.GetInstructions().At(read.instruction);
		const auto& resource = read.resource;
		if (ShaderFindImageSamplerDescriptor(inst, *bind, user_data_register_base) >= 0)
		{
			continue;
		}
		ShaderBindFixedSampler(bind, info, inst, resource, user_data_register_base);
	}
}

// Writes of the base a scalar load reads through or of a destination range:
// SGPRs, or the VCC pair.
static bool ShaderInstructionWritesLoadBase(const ShaderInstruction& inst, const ShaderOperand& base, bool wave32_masks)
{
	if (wave32_masks)
	{
		return ShaderInstructionWritesLoadBase(ShaderWave32LaneMasks(inst), base, false);
	}
	if (base.type == ShaderOperandType::Sgpr)
	{
		return ShaderInstructionWritesSgprRange(inst, base.register_id, base.size);
	}
	// The VCC halves are separate registers; a VccLo operand of two dwords is both.
	const auto halves = [](const ShaderOperand& operand) -> uint32_t
	{
		if (operand.type == ShaderOperandType::VccLo)
		{
			return operand.size >= 2 ? 3u : 1u;
		}
		return operand.type == ShaderOperandType::VccHi ? 2u : 0u;
	};
	return (halves(base) & (halves(inst.dst) | halves(inst.dst2))) != 0u;
}

constexpr uint8_t kShaderReachLoad  = 1u;
constexpr uint8_t kShaderReachOther = 2u;

static uint8_t ShaderReachTransfer(const ShaderCode& code, uint32_t index, uint32_t load_index, const ShaderOperand& range, uint8_t holds)
{
	if (index == load_index)
	{
		return kShaderReachLoad;
	}
	return ShaderInstructionWritesLoadBase(code.GetInstructions().At(index), range, code.UsesWave32Masks()) ? kShaderReachOther : holds;
}

static uint32_t ShaderCfgBlockFirstIndex(const ShaderControlFlowGraph& cfg, uint32_t block)
{
	return block == 0 ? 0u : cfg.blocks[block - 1].last + 1u;
}

// What range holds at each CFG block entry: the value the instruction at
// load_index writes, another value, both, or nothing on an unreached block.
static std::vector<uint8_t> ShaderReachingWriteEntries(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t load_index,
                                                       const ShaderOperand& range)
{
	const auto&           blocks = cfg.blocks;
	std::vector<uint8_t>  entry(blocks.size(), 0u);
	// Per-block transfer summary computed lazily on first visit:
	// 0xff = uncomputed, 0 = transparent (passes entry unchanged),
	// otherwise kills entry and emits kShaderReachLoad or kShaderReachOther.
	constexpr uint8_t     kUncomputed = 0xffu;
	std::vector<uint8_t>  summary(blocks.size(), kUncomputed);
	std::vector<uint32_t> work {0u};
	entry[0] = kShaderReachOther;
	while (!work.empty())
	{
		const uint32_t b = work.back();
		work.pop_back();
		uint8_t gen = summary[b];
		if (gen == kUncomputed)
		{
			gen = 0u;
			for (uint32_t index = ShaderCfgBlockFirstIndex(cfg, b); index <= blocks[b].last; ++index)
			{
				gen = ShaderReachTransfer(code, index, load_index, range, gen);
			}
			summary[b] = gen;
		}
		const uint8_t holds = gen != 0u ? gen : entry[b];
		for (const uint32_t succ: blocks[b].succ)
		{
			if (succ != kShaderCfgNone && (entry[succ] | holds) != entry[succ])
			{
				entry[succ] |= holds;
				work.push_back(succ);
			}
		}
	}
	return entry;
}

// The consumers of the descriptor block a table load fills, over every CFG
// path: a read of the block consumes the load only when the load is its last
// write on every path. Sampled T#, S# and V# consumers are later matched by PC
// range, so a read in that range that may see another value makes those uses
// invalid. Storage T# consumers resolve by descriptor origin over the CFG
// (ShaderFindImageStorageTextureDescriptor), which such reads do not confuse.
static ShaderDynamicSLoadUse ShaderFindReachingSLoadUse(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t load_index,
                                                        const ShaderInstruction& block)
{
	const auto& instructions = code.GetInstructions();
	const auto& blocks       = cfg.blocks;
	const auto  entry        = ShaderReachingWriteEntries(code, cfg, load_index, block.dst);

	const bool            wave32 = code.UsesWave32Masks();
	ShaderDynamicSLoadUse use {};
	uint32_t              first_foreign_read = UINT32_MAX;
	bool                  num_records_read   = false;
	for (uint32_t b = 0; b < blocks.size() && use.valid; ++b)
	{
		uint8_t holds = entry[b];
		if (holds == 0u)
		{
			continue;
		}
		for (uint32_t index = ShaderCfgBlockFirstIndex(cfg, b); index <= blocks[b].last && use.valid; ++index)
		{
			const auto            inst     = wave32 ? ShaderWave32LaneMasks(instructions.At(index)) : instructions.At(index);
			ShaderDynamicSLoadUse next_use {};
			if (index == load_index || !ShaderInstructionReadsSgprRange(inst, block.dst.register_id, block.dst.size))
			{
				holds = ShaderReachTransfer(code, index, load_index, block.dst, holds);
				continue;
			}
			if (holds == kShaderReachOther)
			{
				first_foreign_read = std::min(first_foreign_read, inst.pc);
			} else if (holds == kShaderReachLoad && block.dst.size == 4 && ShaderReadsOnlyVsharpNumRecords(inst, block.dst.register_id))
			{
				num_records_read = true;
			} else
			{
				use.valid = holds == kShaderReachLoad && inst.pc > block.pc && ShaderDynamicSLoadMatchesConsumer(inst, block, &next_use) &&
				            ShaderMergeDynamicSLoadUse(&use, next_use, inst.pc);
			}
			holds = ShaderReachTransfer(code, index, load_index, block.dst, holds);
		}
	}
	const bool range_matched = use.kind != ShaderDynamicSLoadResourceKind::Texture || use.texture_usage != ShaderTextureUsage::ReadWrite;
	if (use.found && range_matched && first_foreign_read > block.pc && first_foreign_read <= use.last_consumer_pc)
	{
		use.valid = false;
	}
	// A by-address row holds the backed bytes in word 2, so such a V# keeps the slot.
	if (num_records_read)
	{
		use.dword_loads_only = false;
	}
	return ShaderResolveTextureSizeQueries(use);
}

enum class ShaderGsUserDataBufferPolicy
{
	None,
	ReadOnlyDword,
	All,
};

// Keeps the T# and S# blocks of a GS user-data load, and V# blocks permitted by
// buffer_policy, analysed as loads of their own; the other words stay plain guest data.
static void ShaderPartitionGsUserDataLoad(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index,
                                          const ShaderInstruction& sload, int table_offset_dw, int first_dword, int dwords,
                                          ShaderGsUserDataBufferPolicy buffer_policy, std::vector<ShaderGsUserDataDescriptorLoad>* loads)
{
	if (dwords == 16)
	{
		ShaderPartitionGsUserDataLoad(code, cfg, index, sload, table_offset_dw, first_dword, 8, buffer_policy, loads);
		ShaderPartitionGsUserDataLoad(code, cfg, index, sload, table_offset_dw, first_dword + 8, 8, buffer_policy, loads);
		return;
	}
	ShaderInstruction block = sload;
	block.type              = dwords == 4 ? ShaderInstructionType::SLoadDwordx4 : ShaderInstructionType::SLoadDwordx8;
	block.dst.register_id   = sload.dst.register_id + first_dword;
	block.dst.size          = dwords;
	const auto use          = ShaderFindReachingSLoadUse(code, cfg, index, block);
	bool       keep_buffer  = false;
	if (dwords == 4)
	{
		if (buffer_policy == ShaderGsUserDataBufferPolicy::All)
		{
			keep_buffer = true;
		} else if (buffer_policy == ShaderGsUserDataBufferPolicy::ReadOnlyDword)
		{
			keep_buffer = use.storage_usage == ShaderStorageUsage::ReadOnly && use.raw_only && use.dword_loads_only &&
			              (use.raw_vmem_oob_guarded || use.raw_smem_use);
		}
	}
	const bool kept_kind = use.kind != ShaderDynamicSLoadResourceKind::StorageBuffer || keep_buffer;
	if (use.valid && use.found && kept_kind)
	{
		loads->push_back({block, table_offset_dw + first_dword, use});
		return;
	}
	if (dwords == 8)
	{
		ShaderPartitionGsUserDataLoad(code, cfg, index, sload, table_offset_dw, first_dword, 4, buffer_policy, loads);
		ShaderPartitionGsUserDataLoad(code, cfg, index, sload, table_offset_dw, first_dword + 4, 4, buffer_policy, loads);
	}
}

std::vector<ShaderGsUserDataDescriptorLoad> ShaderFindGsUserDataDescriptorLoads(const ShaderCode& code)
{
	std::vector<ShaderGsUserDataDescriptorLoad> loads;
	const auto                                  cfg = ShaderBuildControlFlowGraph(code);
	if (!cfg.Structurable())
	{
		return loads;
	}
	const auto      flow         = ShaderScalarFlowOf(code);
	const auto&     entry_values = flow->holding_entry_value;
	const uint32_t  count        = code.GetInstructions().Size();
	for (uint32_t index = 0; index < count && index < entry_values.size(); ++index)
	{
		const auto& sload       = code.GetInstructions().At(index);
		const int   dword_count = ShaderTableSLoadDwords(sload);
		int         offset_dw   = 0;
		if (dword_count == 0 || sload.src[0].register_id != 0 || !entry_values[index].test(0) || !entry_values[index].test(1) ||
		    !ShaderGetSmemConstantDwordOffset(sload, &offset_dw) || offset_dw < 0 ||
		    static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dword_count))
		{
			continue;
		}
		ShaderPartitionGsUserDataLoad(code, cfg, index, sload, offset_dw, 0, dword_count,
		                              ShaderGsUserDataBufferPolicy::ReadOnlyDword, &loads);
	}
	return loads;
}

// Dwords an S_LOAD_DWORD* writes, or 0 for any other instruction.
static int ShaderScalarLoadDwords(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::SLoadDwordx2: return 2;
		case ShaderInstructionType::SLoadDwordx4: return 4;
		case ShaderInstructionType::SLoadDwordx8: return 8;
		case ShaderInstructionType::SLoadDwordx16: return 16;
		default: return 0;
	}
}

// The scalar load at a constant offset whose destination holds the base pair
// of the table load at index and that is the only write of that base reaching
// it, or UINT32_MAX. The pointer is read from its load's dwords at the pair.
static uint32_t ShaderFindTablePointerLoad(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index,
                                           int* pointer_offset_dw)
{
	const auto&    instructions = code.GetInstructions();
	const auto&    base         = instructions.At(index).src[0];
	const uint32_t block        = cfg.BlockAt(instructions.At(index).pc);
	if (block == kShaderCfgNone || base.size != 2)
	{
		return UINT32_MAX;
	}
	for (uint32_t candidate = 0; candidate < instructions.Size(); ++candidate)
	{
		const auto& inst      = instructions.At(candidate);
		const int   dwords    = ShaderScalarLoadDwords(inst.type);
		const int   pair_word = base.type == ShaderOperandType::Sgpr ? base.register_id - inst.dst.register_id : 0;
		int         load_dw   = 0;
		if (candidate == index || dwords == 0 || inst.dst.type != base.type || inst.dst.size != dwords || pair_word < 0 ||
		    pair_word > dwords - 2 || inst.src_num < 2 || inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 2 ||
		    !ShaderGetSmemConstantDwordOffset(inst, &load_dw) || load_dw < 0 ||
		    static_cast<uint32_t>(load_dw + pair_word) > kMaxSrtPointerTableDwords - 2u)
		{
			continue;
		}
		*pointer_offset_dw = load_dw + pair_word;
		uint8_t holds = ShaderReachingWriteEntries(code, cfg, candidate, base)[block];
		for (uint32_t at = ShaderCfgBlockFirstIndex(cfg, block); at < index; ++at)
		{
			holds = ShaderReachTransfer(code, at, candidate, base, holds);
		}
		if (holds == kShaderReachLoad)
		{
			return candidate;
		}
	}
	return UINT32_MAX;
}

// Follows a scalar move of one SGPR back to the SGPR it copies.
static bool ShaderTraceScalarMove(const ShaderInstruction& inst, int* reg)
{
	const auto& src  = inst.src[0];
	const int   size = inst.type == ShaderInstructionType::SMovB32 ? 1 : inst.type == ShaderInstructionType::SMovB64 ? 2 : 0;
	if (size == 0 || inst.src_num != 1 || inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != size ||
	    src.type != ShaderOperandType::Sgpr || src.size != size)
	{
		return false;
	}
	*reg = src.register_id + (*reg - inst.dst.register_id);
	return true;
}

// Walks back, within the CFG block of an image consumer, through scalar moves
// to the loads that write each dword of its T#. They must read eight
// consecutive dwords of one table through one pointer load; a T# one load
// writes in place is left to the load partition.
static bool ShaderFindCopiedNestedTexture(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t consumer_index,
                                          ShaderNestedTableLoad* found)
{
	const auto&    instructions = code.GetInstructions();
	const auto&    consumer     = instructions.At(consumer_index);
	const uint32_t block        = cfg.BlockAt(consumer.pc);
	if (block == kShaderCfgNone || consumer.src_num < 2 || consumer.src[1].type != ShaderOperandType::Sgpr || consumer.src[1].size != 8)
	{
		return false;
	}
	std::array<int, 8>      reg {};
	std::array<uint32_t, 8> load {};
	std::array<int, 8>      load_word {};
	std::array<int, 8>      table_dw {};
	for (int word = 0; word < 8; ++word)
	{
		reg[word] = consumer.src[1].register_id + word;
	}
	int  open   = 8;
	bool copied = false;
	for (uint32_t cursor = consumer_index; open > 0 && cursor-- > ShaderCfgBlockFirstIndex(cfg, block);)
	{
		const auto& inst = instructions.At(cursor);
		for (int word = 0; word < 8; ++word)
		{
			if (reg[word] < 0 || !ShaderInstructionWritesSgprRange(inst, reg[word], 1))
			{
				continue;
			}
			if (ShaderTraceScalarMove(inst, &reg[word]))
			{
				copied = true;
				continue;
			}
			const int dwords    = ShaderScalarLoadDwords(inst.type);
			int       offset_dw = 0;
			if (dwords == 0 || inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != dwords || inst.src_num < 2 ||
			    !ShaderGetSmemConstantDwordOffset(inst, &offset_dw) || offset_dw < 0 ||
			    static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dwords))
			{
				return false;
			}
			load[word]      = cursor;
			load_word[word] = reg[word] - inst.dst.register_id;
			table_dw[word]  = offset_dw + load_word[word];
			reg[word]      = -1;
			open--;
		}
	}
	if (open != 0 || (!copied && std::all_of(load.begin(), load.end(), [&](uint32_t index) { return index == load[0]; })))
	{
		return false;
	}
	int      pointer_offset_dw = 0;
	uint32_t pointer_index     = UINT32_MAX;
	ShaderNestedCopiedTexture texture {consumer_index, table_dw[0], {}};
	for (int word = 0; word < 8; ++word)
	{
		if (table_dw[word] != table_dw[0] + word)
		{
			return false;
		}
		if (word > 0 && load[word] == load[word - 1])
		{
			texture.pieces.back().block.dst.size++;
			continue;
		}
		int piece_pointer_offset_dw = 0;
		const uint32_t piece_pointer = ShaderFindTablePointerLoad(code, cfg, load[word], &piece_pointer_offset_dw);
		if (piece_pointer == UINT32_MAX || (word > 0 && (piece_pointer != pointer_index || piece_pointer_offset_dw != pointer_offset_dw)))
		{
			return false;
		}
		pointer_index     = piece_pointer;
		pointer_offset_dw = piece_pointer_offset_dw;
		ShaderNestedTexturePiece piece {instructions.At(load[word]), table_dw[word], word};
		piece.block.dst.register_id += load_word[word];
		piece.block.dst.size = 1;
		texture.pieces.push_back(piece);
	}
	found->pointer_index     = pointer_index;
	found->pointer_offset_dw = pointer_offset_dw;
	found->copied_textures   = {texture};
	return true;
}

// The V# operand of a MUBUF/MTBUF access, or nullptr.
static const ShaderOperand* ShaderVectorBufferDescriptor(const ShaderInstruction& inst)
{
	if (!ShaderInstructionIsVectorBufferAccess(inst.type) || inst.src_num < 2 ||
	    inst.src[1].type != ShaderOperandType::Sgpr || inst.src[1].size != 4)
	{
		return nullptr;
	}
	return &inst.src[1];
}

// The only write of an SGPR range or of VCC that reaches the instruction at
// index on every path, or UINT32_MAX.
static uint32_t ShaderUniqueReachingWrite(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index,
                                          const ShaderOperand& range)
{
	const auto&    instructions = code.GetInstructions();
	const uint32_t block        = cfg.BlockAt(instructions.At(index).pc);
	if (block == kShaderCfgNone)
	{
		return UINT32_MAX;
	}
	const bool     wave32      = code.UsesWave32Masks();
	const uint32_t block_first = ShaderCfgBlockFirstIndex(cfg, block);
	// Fast path: a write earlier in the same basic block is the unique reaching
	// write on every path into `index`, avoiding a full-program CFG pass.
	for (uint32_t at = index; at > block_first;)
	{
		--at;
		if (ShaderInstructionWritesLoadBase(instructions.At(at), range, wave32))
		{
			return at;
		}
	}
	// One forward pass for every writer at once: a block entry holds the writer
	// all paths into it agree on, kUnreached, or kMixed when paths disagree or
	// one carries the value the program started with.
	constexpr uint32_t    kUnreached   = UINT32_MAX;
	constexpr uint32_t    kMixed       = UINT32_MAX - 1u;
	constexpr uint32_t    kUncomputed  = UINT32_MAX;
	constexpr uint32_t    kTransparent = UINT32_MAX - 1u;
	const auto&           blocks       = cfg.blocks;
	std::vector<uint32_t> entry(blocks.size(), kUnreached);
	std::vector<uint32_t> summary(blocks.size(), kUncomputed);
	std::vector<uint32_t> work {0u};
	entry[0] = kMixed;
	while (!work.empty())
	{
		const uint32_t b = work.back();
		work.pop_back();
		uint32_t gen = summary[b];
		if (gen == kUncomputed)
		{
			gen = kTransparent;
			const uint32_t first = ShaderCfgBlockFirstIndex(cfg, b);
			for (uint32_t at = blocks[b].last + 1u; at > first;)
			{
				--at;
				if (ShaderInstructionWritesLoadBase(instructions.At(at), range, wave32))
				{
					gen = at;
					break;
				}
			}
			summary[b] = gen;
		}
		const uint32_t holds = gen != kTransparent ? gen : entry[b];
		for (const uint32_t succ: blocks[b].succ)
		{
			if (succ == kShaderCfgNone || entry[succ] == holds || entry[succ] == kMixed)
			{
				continue;
			}
			entry[succ] = entry[succ] == kUnreached ? holds : kMixed;
			work.push_back(succ);
		}
	}
	const uint32_t holds = entry[block];
	return holds == kMixed || holds == kUnreached ? UINT32_MAX : holds;
}

// The VCC halves follow the SGPRs in scalar operand numbering (RDNA2 ISA SSRC 106 and 107).
constexpr int kShaderSgprVccLo = kShaderScalarLivenessSgprs;
constexpr int kShaderSgprVccHi = kShaderScalarLivenessSgprs + 1;

// reg is an SGPR or a VCC half.
static uint32_t ShaderUniqueReachingSgprWrite(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index, int reg)
{
	ShaderOperand range;
	range.type        = reg == kShaderSgprVccLo   ? ShaderOperandType::VccLo
	                    : reg == kShaderSgprVccHi ? ShaderOperandType::VccHi
	                                              : ShaderOperandType::Sgpr;
	range.register_id = reg;
	range.size        = 1;
	return ShaderUniqueReachingWrite(code, cfg, index, range);
}

bool ShaderCodeResourceMemo::SgprWrittenOnEveryPath(const ShaderCode& code, uint32_t index, int reg) const
{
	return UniqueSgprWrite(code, index, reg) != UINT32_MAX;
}

uint32_t ShaderCodeResourceMemo::UniqueSgprWrite(const ShaderCode& code, uint32_t index, int reg) const
{
	std::shared_ptr<const ShaderControlFlowGraph> cfg;
	{
		std::shared_lock<std::shared_mutex> lock(m_mutex);
		const auto                          found = m_unique_sgpr_write.find({index, reg});
		if (found != m_unique_sgpr_write.end())
		{
			return found->second;
		}
		cfg = m_cfg;
	}
	if (cfg == nullptr)
	{
		cfg = std::make_shared<const ShaderControlFlowGraph>(ShaderBuildControlFlowGraph(code));
	}
	const uint32_t                      write = ShaderUniqueReachingSgprWrite(code, *cfg, index, reg);
	std::unique_lock<std::shared_mutex> lock(m_mutex);
	if (m_cfg == nullptr)
	{
		m_cfg = cfg;
	}
	return m_unique_sgpr_write.emplace(std::make_pair(index, reg), write).first->second;
}

// The one instruction whose write of every SGPR in [first, first + count)
// reaches index on every path, or UINT32_MAX.
static uint32_t ShaderUniqueReachingRangeWrite(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index, int first,
                                               int count)
{
	uint32_t writer = UINT32_MAX;
	for (int reg = first; reg < first + count; ++reg)
	{
		const uint32_t write = ShaderUniqueReachingSgprWrite(code, cfg, index, reg);
		if (write == UINT32_MAX || (reg != first && write != writer))
		{
			return UINT32_MAX;
		}
		writer = write;
	}
	return writer;
}

static bool ShaderFindSplitPointerTexture(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t consumer_index,
                                          ShaderSplitPointerTexture* out)
{
	const auto& instructions = code.GetInstructions();
	const auto& consumer     = instructions.At(consumer_index);
	if (consumer.src_num < 2 || consumer.src[1].type != ShaderOperandType::Sgpr || consumer.src[1].size != 8)
	{
		return false;
	}
	std::array<uint32_t, 8> load {};
	std::array<int, 8>      load_reg {};
	std::array<int, 8>      table_dw {};
	std::array<int, 8>      base_reg {};
	bool                    copied = false;
	for (int word = 0; word < 8; ++word)
	{
		uint32_t cur_index = consumer_index;
		int      cur_reg   = consumer.src[1].register_id + word;
		uint32_t found     = UINT32_MAX;
		for (int hop = 0; hop < 8; ++hop)
		{
			const uint32_t write = ShaderUniqueReachingSgprWrite(code, cfg, cur_index, cur_reg);
			if (write == UINT32_MAX)
			{
				return false;
			}
			const auto& inst = instructions.At(write);
			if (ShaderTraceScalarMove(inst, &cur_reg))
			{
				cur_index = write;
				copied    = true;
				continue;
			}
			found = write;
			break;
		}
		if (found == UINT32_MAX)
		{
			return false;
		}
		const auto& inst      = instructions.At(found);
		const int   dwords    = ShaderScalarLoadDwords(inst.type);
		int         offset_dw = 0;
		if (dwords == 0 || inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != dwords || inst.src_num < 2 ||
		    inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 2 ||
		    !ShaderGetSmemConstantDwordOffset(inst, &offset_dw) || offset_dw < 0 ||
		    static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dwords))
		{
			return false;
		}
		const int word_in_load = cur_reg - inst.dst.register_id;
		if (word_in_load < 0 || word_in_load >= dwords)
		{
			return false;
		}
		load[word]     = found;
		load_reg[word] = cur_reg;
		table_dw[word] = offset_dw + word_in_load;
		base_reg[word] = inst.src[0].register_id;
	}
	for (int word = 1; word < 8; ++word)
	{
		if (table_dw[word] != table_dw[0] + word || base_reg[word] != base_reg[0])
		{
			return false;
		}
	}
	const bool all_same_load = std::all_of(load.begin(), load.end(), [&](uint32_t idx) { return idx == load[0]; });
	if (!copied && all_same_load && instructions.At(load[0]).dst.size == 8)
	{
		return false;
	}
	*out                  = {};
	out->consumer         = consumer_index;
	out->first_consumer_pc = consumer.pc;
	out->last_consumer_pc = consumer.pc;
	out->offset_dw        = table_dw[0];
	out->writes           = ShaderInstructionWritesImageResource(consumer.type);
	for (int word = 0; word < 8; ++word)
	{
		if (word > 0 && load[word] == load[word - 1] && load_reg[word] == load_reg[word - 1] + 1)
		{
			out->pieces.back().block.dst.size++;
			out->pieces.back().partial_load = out->pieces.back().block.dst.size != instructions.At(load[word]).dst.size;
			continue;
		}
		ShaderSplitPointerTexturePiece piece {};
		piece.load_index            = load[word];
		piece.block                 = instructions.At(load[word]);
		piece.block.dst.register_id = load_reg[word];
		piece.block.dst.size        = 1;
		piece.offset_dw             = table_dw[word];
		piece.field_offset          = word;
		piece.partial_load          = instructions.At(load[word]).dst.size != 1;
		out->pieces.push_back(piece);
	}
	return true;
}

std::vector<ShaderSplitPointerTexture> ShaderFindSplitPointerTextures(const ShaderCode& code)
{
	std::vector<ShaderSplitPointerTexture> result;
	const auto&                            instructions = code.GetInstructions();
	bool                                   has_image    = false;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto type = instructions.At(index).type;
		if (ShaderInstructionReadsImageResource(type) || ShaderInstructionWritesImageResource(type))
		{
			has_image = true;
			break;
		}
	}
	if (!has_image)
	{
		return result;
	}
	const auto cfg = ShaderBuildControlFlowGraph(code);
	if (!cfg.Structurable())
	{
		return result;
	}
	auto same_pieces = [](const ShaderSplitPointerTexture& a, const ShaderSplitPointerTexture& b)
	{
		if (a.offset_dw != b.offset_dw || a.pieces.size() != b.pieces.size())
		{
			return false;
		}
		for (size_t i = 0; i < a.pieces.size(); ++i)
		{
			if (a.pieces[i].load_index != b.pieces[i].load_index ||
			    a.pieces[i].block.dst.register_id != b.pieces[i].block.dst.register_id ||
			    a.pieces[i].block.dst.size != b.pieces[i].block.dst.size || a.pieces[i].offset_dw != b.pieces[i].offset_dw ||
			    a.pieces[i].field_offset != b.pieces[i].field_offset)
			{
				return false;
			}
		}
		return true;
	};
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto type = instructions.At(index).type;
		if (!ShaderInstructionReadsImageResource(type) && !ShaderInstructionWritesImageResource(type))
		{
			continue;
		}
		ShaderSplitPointerTexture candidate {};
		if (!ShaderFindSplitPointerTexture(code, cfg, index, &candidate))
		{
			continue;
		}
		bool merged = false;
		for (auto& existing: result)
		{
			if (same_pieces(existing, candidate))
			{
				existing.first_consumer_pc = std::min(existing.first_consumer_pc, candidate.first_consumer_pc);
				existing.last_consumer_pc  = std::max(existing.last_consumer_pc, candidate.last_consumer_pc);
				existing.writes            = existing.writes || candidate.writes;
				merged                     = true;
				break;
			}
		}
		if (!merged)
		{
			result.push_back(std::move(candidate));
		}
	}
	return result;
}

const std::vector<ShaderSplitPointerTexture>& ShaderCodeResourceMemo::SplitPointerTextures(const ShaderCode& code) const
{
	std::call_once(m_split_pointer_textures_once, [&] { m_split_pointer_textures = ShaderFindSplitPointerTextures(code); });
	return m_split_pointer_textures;
}

// Table dword that reg holds after write: a dword of an S_LOAD through the V#'s table pointer at a constant offset.
static bool ShaderComposedLoadDword(const ShaderInstruction& inst, uint32_t write, int reg, ShaderComposedPointerBuffer* out, int* table_dw)
{
	const int dwords    = inst.type == ShaderInstructionType::SLoadDword ? 1 : ShaderScalarLoadDwords(inst.type);
	int       offset_dw = 0;
	if (dwords == 0 || dwords > 8 || inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != dwords || inst.src_num < 2 ||
	    inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 2 || !ShaderGetSmemConstantDwordOffset(inst, &offset_dw) ||
	    offset_dw < 0 || static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dwords))
	{
		return false;
	}
	const int in_load = reg - inst.dst.register_id;
	if (in_load < 0 || in_load >= dwords || (!out->loads.empty() && inst.src[0].register_id != out->pointer_register))
	{
		return false;
	}
	out->pointer_register = inst.src[0].register_id;
	*table_dw             = offset_dw + in_load;
	if (std::find(out->loads.begin(), out->loads.end(), write) == out->loads.end())
	{
		out->loads.push_back(write);
	}
	return true;
}

// The two table dwords an S_ADD_I32/U32 at write sums (a V# word the program adds from two fields).
static bool ShaderComposedSumDwords(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t write, ShaderComposedPointerBuffer* out,
                                    std::vector<uint32_t>* chain, std::array<int, 2>* table_dw)
{
	const auto& inst = code.GetInstructions().At(write);
	if (inst.src_num != 2)
	{
		return false;
	}
	for (int operand = 0; operand < 2; ++operand)
	{
		const auto&    source = inst.src[operand];
		const uint32_t load   = source.type == ShaderOperandType::Sgpr && source.size == 1
		                            ? ShaderUniqueReachingSgprWrite(code, cfg, write, source.register_id)
		                            : UINT32_MAX;
		if (load == UINT32_MAX ||
		    !ShaderComposedLoadDword(code.GetInstructions().At(load), load, source.register_id, out, &(*table_dw)[static_cast<size_t>(operand)]))
		{
			return false;
		}
		chain->push_back(load);
	}
	return true;
}

// Traces V# word `word` back from index, through constant S_BITSET0/1 of the
// same SGPR, to a constant write or a table S_LOAD at a constant offset.
// Records every definition on the way in chain.
static bool ShaderTraceComposedBufferWord(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index, int reg, int word,
                                          ShaderComposedPointerBuffer* out, std::vector<uint32_t>* chain)
{
	const auto& instructions = code.GetInstructions();
	// The word is (source & and_mask) | or_mask; an earlier operation applies under the later ones.
	uint32_t and_mask = ~0u;
	uint32_t or_mask  = 0u;
	for (int hop = 0; hop < 8; ++hop)
	{
		const uint32_t write = ShaderUniqueReachingSgprWrite(code, cfg, index, reg);
		if (write == UINT32_MAX)
		{
			return false;
		}
		chain->push_back(write);
		const auto& inst  = instructions.At(write);
		uint32_t    value = 0;
		if (ShaderConstantSgprWrite(inst, &value))
		{
			out->table_dw[word] = -1;
			out->constant[word] = (value & and_mask) | or_mask;
			return true;
		}
		if (inst.type == ShaderInstructionType::SMovB32 && inst.src_num == 1 && inst.src[0].type == ShaderOperandType::Sgpr &&
		    inst.src[0].size == 1)
		{
			// A copy of a word the program wrote is traced to that write; only an entry value stays a copy.
			if (ShaderUniqueReachingSgprWrite(code, cfg, write, inst.src[0].register_id) != UINT32_MAX)
			{
				reg   = inst.src[0].register_id;
				index = write;
				continue;
			}
			out->table_dw[word]   = -1;
			out->entry_copy[word] = write;
			out->and_mask[word]   = and_mask;
			out->or_mask[word]    = or_mask;
			return true;
		}
		// A field OR'd in by S_OR_B32 with a constant (a stride or format field).
		if (inst.type == ShaderInstructionType::SOrB32 && inst.src_num == 2 &&
		    (ShaderOperandIsPlainConstant(inst.src[0]) || ShaderOperandIsPlainConstant(inst.src[1])))
		{
			const int   constant = ShaderOperandIsPlainConstant(inst.src[1]) ? 1 : 0;
			const auto& source   = inst.src[1 - constant];
			if (source.type != ShaderOperandType::Sgpr || source.size != 1)
			{
				return false;
			}
			or_mask |= inst.src[constant].constant.u & and_mask;
			reg   = source.register_id;
			index = write;
			continue;
		}
		const bool set   = inst.type == ShaderInstructionType::SBitset1B32;
		const bool clear = inst.type == ShaderInstructionType::SBitset0B32;
		if (set || clear)
		{
			if (inst.src_num != 2 || !ShaderOperandIsPlainConstant(inst.src[0]) || inst.src[1].type != ShaderOperandType::Sgpr ||
			    inst.src[1].register_id != reg || inst.src[1].size != 1)
			{
				return false;
			}
			// RDNA2 ISA: D.u[S0.u[4:0]] = 1 (S_BITSET1_B32) or 0 (S_BITSET0_B32).
			const uint32_t bit = 1u << (inst.src[0].constant.u & 31u);
			or_mask            = set ? (or_mask | (bit & and_mask)) : or_mask;
			and_mask           = clear ? (and_mask & ~bit) : and_mask;
			index              = write;
			continue;
		}
		out->and_mask[word] = and_mask;
		out->or_mask[word]  = or_mask;
		if (inst.type == ShaderInstructionType::SAddI32 || inst.type == ShaderInstructionType::SAddU32)
		{
			std::array<int, 2> sum {};
			if (!ShaderComposedSumDwords(code, cfg, write, out, chain, &sum))
			{
				return false;
			}
			out->table_dw[word]  = sum[0];
			out->addend_dw[word] = sum[1];
			return true;
		}
		return ShaderComposedLoadDword(inst, write, reg, out, &out->table_dw[word]);
	}
	return false;
}

static bool ShaderFindComposedPointerBuffer(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t consumer_index,
                                            ShaderComposedPointerBuffer* out, std::vector<uint32_t>* chain)
{
	const auto& instructions = code.GetInstructions();
	const auto* descriptor   = ShaderVectorBufferDescriptor(instructions.At(consumer_index));
	if (descriptor == nullptr || descriptor->register_id < 0 || descriptor->register_id + 4 > kShaderScalarLivenessSgprs)
	{
		return false;
	}
	const int      base  = descriptor->register_id;
	const uint32_t word0 = ShaderUniqueReachingSgprWrite(code, cfg, consumer_index, base);
	if (word0 == UINT32_MAX || instructions.At(word0).dst.type != ShaderOperandType::Sgpr)
	{
		return false;
	}
	*out = {};
	for (int word = 0; word < 4; ++word)
	{
		if (!ShaderTraceComposedBufferWord(code, cfg, consumer_index, base + word, word, out, chain))
		{
			return false;
		}
	}
	// A whole V# load belongs to the table-load paths.
	bool whole_load = true;
	for (int word = 1; word < 4 && whole_load; ++word)
	{
		whole_load = ShaderUniqueReachingSgprWrite(code, cfg, consumer_index, base + word) == word0;
	}
	out->word0_load       = word0;
	out->base_register    = base;
	out->last_consumer_pc = instructions.At(consumer_index).pc;
	// Word 0 is the S_LOAD dword itself or a copy of it: the slot is written where the V# register gets it.
	return !whole_load && out->table_dw[0] >= 0 && out->and_mask[0] == ~0u && out->or_mask[0] == 0u;
}

std::vector<ShaderComposedPointerBuffer> ShaderFindComposedPointerBuffers(const ShaderCode& code)
{
	std::vector<ShaderComposedPointerBuffer> result;
	const auto&                              instructions = code.GetInstructions();
	bool                                     writes       = false;
	for (uint32_t index = 0; index < instructions.Size() && !writes; ++index)
	{
		writes = ShaderVectorBufferDescriptor(instructions.At(index)) != nullptr &&
		         ShaderInstructionWritesVectorBufferDescriptor(instructions.At(index).type);
	}
	if (!writes)
	{
		return result;
	}
	const auto cfg = ShaderBuildControlFlowGraph(code);
	if (!cfg.Structurable())
	{
		return result;
	}
	struct Group
	{
		ShaderComposedPointerBuffer composed;
		std::vector<uint32_t>       consumers;
		std::vector<uint32_t>       chain;
		bool                        writes = false;
		bool                        valid  = true;
	};
	const auto same = [](const ShaderComposedPointerBuffer& a, const ShaderComposedPointerBuffer& b)
	{
		return a.pointer_register == b.pointer_register && a.table_dw == b.table_dw && a.constant == b.constant &&
		       a.and_mask == b.and_mask && a.or_mask == b.or_mask && a.entry_copy == b.entry_copy &&
		       a.addend_dw == b.addend_dw;
	};
	// A read of a V# register's entry value is not a read of the rewritten slot.
	const auto         flow          = ShaderScalarFlowOf(code);
	const auto&        holding_entry = flow->holding_entry_value;
	std::vector<Group> groups;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		ShaderComposedPointerBuffer candidate {};
		std::vector<uint32_t>       chain;
		if (ShaderVectorBufferDescriptor(instructions.At(index)) == nullptr ||
		    !ShaderFindComposedPointerBuffer(code, cfg, index, &candidate, &chain))
		{
			continue;
		}
		auto group = std::find_if(groups.begin(), groups.end(), [&](const Group& g)
		                          { return g.composed.word0_load == candidate.word0_load && g.composed.base_register == candidate.base_register; });
		if (group == groups.end())
		{
			groups.push_back({candidate, {}, {}, false, true});
			group = std::prev(groups.end());
		}
		group->valid = group->valid && same(group->composed, candidate);
		group->composed.last_consumer_pc = std::max(group->composed.last_consumer_pc, candidate.last_consumer_pc);
		group->writes = group->writes || ShaderInstructionWritesVectorBufferDescriptor(instructions.At(index).type);
		group->consumers.push_back(index);
		group->chain.insert(group->chain.end(), chain.begin(), chain.end());
	}
	for (auto& group: groups)
	{
		// A V# that is only read stays a runtime descriptor.
		if (!group.valid || !group.writes)
		{
			continue;
		}
		const auto&    word0       = instructions.At(group.composed.word0_load);
		const int      base        = group.composed.base_register;
		const uint32_t first_pc    = word0.pc;
		const bool     maps_whole  = ShaderComposedWord0LoadMapsWhole(word0, base);
		bool           alone       = true;
		for (uint32_t index = 0; index < instructions.Size() && alone; ++index)
		{
			const auto& inst     = instructions.At(index);
			const bool  consumer = std::find(group.consumers.begin(), group.consumers.end(), index) != group.consumers.end();
			// An add is not idempotent: a chain S_ADD must read guest dwords, never what the mapping rewrites.
			const bool sum = inst.type == ShaderInstructionType::SAddI32 || inst.type == ShaderInstructionType::SAddU32;
			if (consumer || (!sum && std::find(group.chain.begin(), group.chain.end(), index) != group.chain.end()))
			{
				continue;
			}
			// The mapping redirects every MUBUF/MTBUF access of this V# register in its PC range.
			const auto* descriptor = ShaderVectorBufferDescriptor(inst);
			if (descriptor != nullptr && descriptor->register_id == base && inst.pc > first_pc && inst.pc <= group.composed.last_consumer_pc)
			{
				alone = false;
				break;
			}
			// The mapping rewrites word 0's load (the slot and the row's words) or, otherwise, word 0's register
			// alone: nothing else may read what it rewrites.
			for (int reg = base; reg < base + (maps_whole ? word0.dst.size : 1) && alone; ++reg)
			{
				if (!ShaderInstructionReadsSgprRange(inst, reg, 1))
				{
					continue;
				}
				if (index < holding_entry.size() && holding_entry[index].test(static_cast<size_t>(reg)))
				{
					continue;
				}
				const uint32_t write = ShaderUniqueReachingSgprWrite(code, cfg, index, reg);
				alone                = write != UINT32_MAX && (maps_whole ? std::find(group.chain.begin(), group.chain.end(), write) == group.chain.end()
				                                                          : write != group.composed.word0_load);
			}
		}
		if (alone)
		{
			result.push_back(group.composed);
		}
	}
	return result;
}

const std::vector<ShaderComposedPointerBuffer>& ShaderCodeResourceMemo::ComposedPointerBuffers(const ShaderCode& code) const
{
	std::call_once(m_composed_pointer_buffers_once, [&] { m_composed_pointer_buffers = ShaderFindComposedPointerBuffers(code); });
	return m_composed_pointer_buffers;
}

static bool ShaderIsScalarOffsetRegister(const ShaderOperand& operand)
{
	return (operand.type == ShaderOperandType::Sgpr && operand.size == 1) || operand.type == ShaderOperandType::VccLo;
}

static bool ShaderTableSamplerOffsetShift(const ShaderInstruction& shift, const ShaderOperand& offset)
{
	return shift.type == ShaderInstructionType::SLshlB32 && shift.src_num == 2 && shift.dst.type == offset.type &&
	       (offset.type != ShaderOperandType::Sgpr || (shift.dst.register_id == offset.register_id && shift.dst.size == 1)) &&
	       shift.src[0].type == ShaderOperandType::Sgpr && shift.src[0].size == 1 && ShaderOperandIsPlainConstant(shift.src[1]) &&
	       shift.src[1].constant.u < 32u;
}

std::vector<ShaderTableSamplerRead> ShaderFindTableSamplerReads(const ShaderCode& code)
{
	std::vector<ShaderTableSamplerRead> reads;
	const auto&                         instructions = code.GetInstructions();
	const auto                          indices      = ShaderIndexInstructions(code);
	if (indices.image_samplers.empty())
	{
		return reads;
	}
	const auto cfg = ShaderBuildControlFlowGraph(code);
	for (const uint32_t index: indices.image_samplers)
	{
		const auto& inst = instructions.At(index);
		if (inst.src_num < 3 || inst.src[2].type != ShaderOperandType::Sgpr || inst.src[2].size != 4)
		{
			continue;
		}
		const uint32_t record_load = ShaderUniqueReachingRangeWrite(code, cfg, index, inst.src[2].register_id, 4);
		if (record_load == UINT32_MAX)
		{
			continue;
		}
		const auto& load = instructions.At(record_load);
		if (load.type != ShaderInstructionType::SBufferLoadDwordx4 || load.dst.type != ShaderOperandType::Sgpr ||
		    load.dst.register_id != inst.src[2].register_id || load.src_num < 2 || load.src[0].type != ShaderOperandType::Sgpr ||
		    load.src[0].size != 4 || !ShaderIsScalarOffsetRegister(load.src[1]))
		{
			continue;
		}
		const uint32_t table_load = ShaderUniqueReachingRangeWrite(code, cfg, record_load, load.src[0].register_id, 4);
		const uint32_t shift      = ShaderUniqueReachingWrite(code, cfg, record_load, load.src[1]);
		if (table_load == UINT32_MAX || shift == UINT32_MAX || !ShaderTableSamplerOffsetShift(instructions.At(shift), load.src[1]))
		{
			continue;
		}
		const auto& vsharp       = instructions.At(table_load);
		const int   vsharp_dword = load.src[0].register_id - vsharp.dst.register_id;
		int         offset_dw    = 0;
		if (ShaderTableSLoadDwords(vsharp) == 0 || vsharp_dword < 0 || vsharp_dword + 4 > vsharp.dst.size ||
		    !ShaderGetSmemConstantDwordOffset(vsharp, &offset_dw) || offset_dw < 0)
		{
			continue;
		}
		reads.push_back(ShaderTableSamplerRead {index, record_load, table_load, vsharp_dword, shift});
	}
	return reads;
}

const std::vector<ShaderTableSamplerRead>& ShaderCodeResourceMemo::TableSamplerReads(const ShaderCode& code) const
{
	std::call_once(m_table_sampler_reads_once, [&] { m_table_sampler_reads = ShaderFindTableSamplerReads(code); });
	return m_table_sampler_reads;
}

// The S# record a table sampler read takes for this draw. The record offset is
// OFFSET + SOFFSET in bytes, dword-aligned, and must lie inside the V#.
static ShaderSamplerResource ShaderReadTableSampler(const ShaderCode& code, const ShaderTableSamplerRead& read,
                                                    const HW::UserSgprInfo& user_sgpr, int user_data_register_base)
{
	const auto& instructions = code.GetInstructions();
	const auto& table_load   = instructions.At(read.table_load);
	const auto& record_load  = instructions.At(read.record_load);
	const auto& shift        = instructions.At(read.offset_shift);
	int         offset_dw    = 0;
	EXIT_IF(!ShaderGetSmemConstantDwordOffset(table_load, &offset_dw));
	const int      pointer = table_load.src[0].register_id - user_data_register_base;
	const uint64_t table   = ((static_cast<uint64_t>(user_sgpr.value[pointer + 1]) & 0xffffu) << 32u) | user_sgpr.value[pointer];
	const uint64_t vsharp_address =
	    table + (static_cast<uint64_t>(offset_dw) + static_cast<uint64_t>(read.vsharp_dword)) * sizeof(uint32_t);
	ShaderBufferResource vsharp {};
	if (!ShaderSnapshotGuestDescriptorTable(vsharp_address, 4, vsharp.fields))
	{
		EXIT("unreadable sampler-table V#: pc=0x%08" PRIx32 " address=0x%016" PRIx64 "\n", table_load.pc, vsharp_address);
	}
	const uint32_t index  = user_sgpr.value[shift.src[0].register_id - user_data_register_base];
	const int64_t  offset = static_cast<int64_t>(index << shift.src[1].constant.u) + record_load.smem_imm_offset;
	const uint64_t bytes  = ShaderBufferByteSize(vsharp.Stride(), vsharp.NumRecords());
	if (offset < 0 || static_cast<uint64_t>(offset) + sizeof(ShaderSamplerResource::fields) > bytes)
	{
		EXIT("sampler-table record outside its V#: pc=0x%08" PRIx32 " offset=%" PRId64 " bytes=%" PRIu64 "\n", record_load.pc, offset,
		     bytes);
	}
	const uint64_t        address = (vsharp.Base48() + static_cast<uint64_t>(offset)) & ~uint64_t {3};
	ShaderSamplerResource resource {};
	if (!ShaderSnapshotGuestDescriptorTable(address, 4, resource.fields))
	{
		EXIT("unreadable sampler-table record: pc=0x%08" PRIx32 " address=0x%016" PRIx64 "\n", record_load.pc, address);
	}
	return resource;
}

void ShaderCollectTableSamplers(const ShaderCode& code, ShaderBindResources* bind, ShaderParsedUsage* info, const HW::UserSgprInfo& user_sgpr,
                                uint16_t srt_size_dw, int user_data_register_base, const ShaderScalarFlow& scalar_flow,
                                const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr || info == nullptr);
	const auto  direct       = memo == nullptr ? ShaderFindTableSamplerReads(code) : std::vector<ShaderTableSamplerRead> {};
	const auto& reads        = memo != nullptr ? memo->TableSamplerReads(code) : direct;
	const auto& entry_values = scalar_flow.holding_entry_value;
	const auto& instructions = code.GetInstructions();
	for (const auto& read: reads)
	{
		const auto& inst        = instructions.At(read.instruction);
		const auto& shift       = instructions.At(read.offset_shift);
		const int   index_sgpr  = shift.src[0].register_id - user_data_register_base;
		const bool  entry_known = read.table_load < entry_values.size() && read.offset_shift < entry_values.size();
		// The pointer and the index must be the draw's user data where they are read.
		if (!entry_known || ShaderFindImageSamplerDescriptor(inst, *bind, user_data_register_base) >= 0 ||
		    !ShaderLoadsThroughSrtPointer(instructions.At(read.table_load), entry_values[read.table_load], srt_size_dw,
		                                  user_data_register_base, *bind) ||
		    index_sgpr < 0 || index_sgpr >= static_cast<int>(srt_size_dw) || index_sgpr >= HW::UserSgprInfo::SGPRS_MAX ||
		    !entry_values[read.offset_shift].test(static_cast<size_t>(shift.src[0].register_id)))
		{
			continue;
		}
		ShaderBindFixedSampler(bind, info, inst, ShaderReadTableSampler(code, read, user_sgpr, user_data_register_base),
		                       user_data_register_base);
	}
}

// Descriptor heap reads (ShaderHeapDescriptorRead).

constexpr int      kShaderScalarChainDepth = 12;
constexpr uint32_t kShaderHeapRecordsMax   = 32;

// The dword of dst that holds the one-dword operand, or -1.
static int ShaderDestinationWord(const ShaderOperand& dst, const ShaderOperand& operand)
{
	if (dst.type == ShaderOperandType::Sgpr)
	{
		const int word = operand.register_id - dst.register_id;
		return operand.type == ShaderOperandType::Sgpr && word >= 0 && word < dst.size ? word : -1;
	}
	if (dst.type == operand.type && (dst.type == ShaderOperandType::VccLo || dst.type == ShaderOperandType::VccHi))
	{
		return 0;
	}
	return dst.type == ShaderOperandType::VccLo && dst.size == 2 && operand.type == ShaderOperandType::VccHi ? 1 : -1;
}

// Dwords an S_LOAD or S_BUFFER_LOAD writes, or 0; buffer tells which of the two it is.
static int ShaderScalarMemoryLoadDwords(ShaderInstructionType type, bool* buffer)
{
	*buffer = false;
	switch (type)
	{
		case ShaderInstructionType::SLoadDword: return 1;
		case ShaderInstructionType::SLoadDwordx2: return 2;
		case ShaderInstructionType::SLoadDwordx4: return 4;
		case ShaderInstructionType::SLoadDwordx8: return 8;
		case ShaderInstructionType::SLoadDwordx16: return 16;
		default: break;
	}
	*buffer = true;
	switch (type)
	{
		case ShaderInstructionType::SBufferLoadDword: return 1;
		case ShaderInstructionType::SBufferLoadDwordx2: return 2;
		case ShaderInstructionType::SBufferLoadDwordx4: return 4;
		case ShaderInstructionType::SBufferLoadDwordx8: return 8;
		case ShaderInstructionType::SBufferLoadDwordx16: return 16;
		default: return 0;
	}
}

static bool ShaderIsOneDwordScalarRegister(const ShaderOperand& operand)
{
	return operand.size == 1 && (operand.type == ShaderOperandType::Sgpr || operand.type == ShaderOperandType::VccLo ||
	                             operand.type == ShaderOperandType::VccHi);
}

// Follows a scalar value back through the only write reaching each read of it,
// into the nodes ShaderEvalScalarChain evaluates for a draw.
class ShaderScalarChainBuilder
{
public:
	ShaderScalarChainBuilder(const ShaderCode& code, const ShaderControlFlowGraph& cfg): m_code(code), m_cfg(cfg) {}

	// Dwords [word, word + count) of what the S_LOAD or S_BUFFER_LOAD at index writes.
	int MemoryLoad(uint32_t index, int word, int count, int depth)
	{
		const auto& inst   = m_code.GetInstructions().At(index);
		bool        buffer = false;
		const int   dwords = ShaderScalarMemoryLoadDwords(inst.type, &buffer);
		if (depth > kShaderScalarChainDepth || dwords == 0 || inst.dst.size != dwords || word < 0 || word + count > dwords ||
		    inst.src_num < 2 || inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != (buffer ? 4 : 2))
		{
			return -1;
		}
		if (!buffer)
		{
			int       offset_dw = 0;
			const int pointer   = Words(index, inst.src[0].register_id, 2, depth + 1);
			if (pointer < 0 || !ShaderGetSmemConstantDwordOffset(inst, &offset_dw))
			{
				return -1;
			}
			return Add({.op = ShaderScalarChainOp::Load, .source = pointer, .imm = (offset_dw + word) * 4, .dwords = count});
		}
		const int vsharp = Words(index, inst.src[0].register_id, 4, depth + 1);
		const int offset = BufferOffset(index, inst.src[1], depth + 1);
		if (vsharp < 0 || offset < 0)
		{
			return -1;
		}
		const int node = Add({.op     = ShaderScalarChainOp::BufferLoad,
		                      .source = vsharp,
		                      .offset = offset,
		                      .imm    = inst.smem_imm_offset + word * 4,
		                      .dwords = count});
		if (nodes[offset].op == ShaderScalarChainOp::RecordIndex && domain < 0)
		{
			domain = node;
		}
		return node;
	}

	std::vector<ShaderScalarChainNode> nodes;
	uint32_t                           slot   = UINT32_MAX;
	int                                domain = -1;

	// SGPRs [first, first + count) where the instruction at index reads them.
	int Words(uint32_t index, int first, int count, int depth)
	{
		if (depth > kShaderScalarChainDepth || first < 0 || first + count > kShaderScalarLivenessSgprs)
		{
			return -1;
		}
		const uint32_t writer = ShaderUniqueReachingRangeWrite(m_code, m_cfg, index, first, count);
		if (writer == UINT32_MAX)
		{
			return Add({.op = ShaderScalarChainOp::UserData, .value = static_cast<uint32_t>(first), .at = index, .dwords = count});
		}
		const auto& inst = m_code.GetInstructions().At(writer);
		return inst.dst.type == ShaderOperandType::Sgpr ? MemoryLoad(writer, first - inst.dst.register_id, count, depth + 1) : -1;
	}

private:
	int Add(const ShaderScalarChainNode& node)
	{
		nodes.push_back(node);
		return static_cast<int>(nodes.size()) - 1;
	}

	// The value of a one-dword operand where the instruction at index reads it.
	int Value(uint32_t index, const ShaderOperand& operand, int depth)
	{
		if (ShaderOperandIsPlainConstant(operand))
		{
			return Add({.op = ShaderScalarChainOp::Constant, .value = operand.constant.u});
		}
		if (depth > kShaderScalarChainDepth || !ShaderIsOneDwordScalarRegister(operand))
		{
			return -1;
		}
		const uint32_t writer = ShaderUniqueReachingWrite(m_code, m_cfg, index, operand);
		if (writer == UINT32_MAX)
		{
			return operand.type == ShaderOperandType::Sgpr
			           ? Add({.op = ShaderScalarChainOp::UserData, .value = static_cast<uint32_t>(operand.register_id), .at = index})
			           : -1;
		}
		const auto& inst = m_code.GetInstructions().At(writer);
		const int   word = ShaderDestinationWord(inst.dst, operand);
		if (word < 0)
		{
			return -1;
		}
		if (inst.type == ShaderInstructionType::SMovB32 && inst.src_num == 1)
		{
			return Value(writer, inst.src[0], depth + 1);
		}
		if (inst.type == ShaderInstructionType::SLshlB32 && inst.src_num == 2 && ShaderOperandIsPlainConstant(inst.src[1]) &&
		    inst.src[1].constant.u < 32u)
		{
			const int source = Value(writer, inst.src[0], depth + 1);
			return source < 0 ? -1 : Add({.op = ShaderScalarChainOp::ShiftLeft, .value = inst.src[1].constant.u, .source = source});
		}
		return MemoryLoad(writer, word, 1, depth + 1);
	}

	// The SOFFSET of an S_BUFFER_LOAD. An S_MUL_I32 of an SGPR by a constant
	// stride makes it the record index the read walks; one read walks one index.
	int BufferOffset(uint32_t index, const ShaderOperand& operand, int depth)
	{
		const uint32_t writer =
		    ShaderIsOneDwordScalarRegister(operand) ? ShaderUniqueReachingWrite(m_code, m_cfg, index, operand) : UINT32_MAX;
		if (writer == UINT32_MAX || m_code.GetInstructions().At(writer).type != ShaderInstructionType::SMulI32)
		{
			return Value(index, operand, depth);
		}
		const auto& mul    = m_code.GetInstructions().At(writer);
		const int   stride = mul.src_num != 2 ? -1 : (ShaderOperandIsPlainConstant(mul.src[1]) ? 1 : (ShaderOperandIsPlainConstant(mul.src[0]) ? 0 : -1));
		if (stride < 0 || mul.src[stride].constant.u == 0 || !ShaderIsOneDwordScalarRegister(mul.src[1 - stride]) ||
		    ShaderDestinationWord(mul.dst, operand) != 0 || (slot != UINT32_MAX && slot != writer))
		{
			return -1;
		}
		slot = writer;
		return Add({.op = ShaderScalarChainOp::RecordIndex, .value = mul.src[stride].constant.u});
	}

	const ShaderCode&             m_code;
	const ShaderControlFlowGraph& m_cfg;
};

bool ShaderEvalScalarChain(const std::vector<ShaderScalarChainNode>& nodes, int node, uint32_t record, const HW::UserSgprInfo& user_sgpr,
                           uint16_t srt_size_dw, int user_data_register_base, const std::vector<std::bitset<106>>& entry_values,
                           uint32_t* words)
{
	EXIT_IF(node < 0 || node >= static_cast<int>(nodes.size()) || words == nullptr);
	const auto& n    = nodes[node];
	const auto  eval = [&](int child, uint32_t* out)
	{ return ShaderEvalScalarChain(nodes, child, record, user_sgpr, srt_size_dw, user_data_register_base, entry_values, out); };
	switch (n.op)
	{
		case ShaderScalarChainOp::Constant: words[0] = n.value; return true;
		case ShaderScalarChainOp::RecordIndex: words[0] = record * n.value; return true;
		case ShaderScalarChainOp::ShiftLeft:
			if (!eval(n.source, words))
			{
				return false;
			}
			words[0] <<= n.value;
			return true;
		case ShaderScalarChainOp::UserData:
			for (int word = 0; word < n.dwords; ++word)
			{
				const int reg  = static_cast<int>(n.value) + word;
				const int user = reg - user_data_register_base;
				if (n.at >= entry_values.size() || reg >= kShaderScalarLivenessSgprs || !entry_values[n.at].test(static_cast<size_t>(reg)) ||
				    user < 0 || user >= static_cast<int>(srt_size_dw) || user >= HW::UserSgprInfo::SGPRS_MAX)
				{
					return false;
				}
				words[word] = user_sgpr.value[user];
			}
			return true;
		case ShaderScalarChainOp::Load:
		{
			uint32_t pointer[2] = {};
			if (!eval(n.source, pointer))
			{
				return false;
			}
			const uint64_t base = ((static_cast<uint64_t>(pointer[1]) & 0xffffu) << 32u) | pointer[0];
			return ShaderSnapshotGuestDescriptorTable((base + static_cast<int64_t>(n.imm)) & ~uint64_t {3}, n.dwords, words);
		}
		case ShaderScalarChainOp::BufferLoad:
		{
			// Out of range the load writes nothing (the register keeps its value): no value for this draw.
			ShaderBufferResource vsharp {};
			uint32_t             offset = 0;
			if (!eval(n.source, vsharp.fields) || !eval(n.offset, &offset))
			{
				return false;
			}
			const int64_t  start = static_cast<int64_t>(offset) + n.imm;
			const uint64_t bytes = ShaderBufferByteSize(vsharp.Stride(), vsharp.NumRecords());
			if (start < 0 || static_cast<uint64_t>(start) + static_cast<uint64_t>(n.dwords) * sizeof(uint32_t) > bytes)
			{
				return false;
			}
			return ShaderSnapshotGuestDescriptorTable((vsharp.Base48() + static_cast<uint64_t>(start)) & ~uint64_t {3}, n.dwords, words);
		}
	}
	return false;
}

static void ShaderAddHeapDescriptorRead(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t index, bool sampler,
                                        std::vector<ShaderHeapDescriptorRead>* reads)
{
	const auto& inst   = code.GetInstructions().At(index);
	const int   src    = sampler ? 2 : 1;
	const int   dwords = sampler ? 4 : 8;
	if (inst.src_num <= src || inst.src[src].type != ShaderOperandType::Sgpr || inst.src[src].size != dwords)
	{
		return;
	}
	const uint32_t load = ShaderUniqueReachingRangeWrite(code, cfg, index, inst.src[src].register_id, dwords);
	if (load == UINT32_MAX)
	{
		return;
	}
	const auto& sload = code.GetInstructions().At(load);
	const auto  type  = sampler ? ShaderInstructionType::SBufferLoadDwordx4 : ShaderInstructionType::SBufferLoadDwordx8;
	if (sload.type != type || sload.dst.type != ShaderOperandType::Sgpr || sload.dst.register_id != inst.src[src].register_id)
	{
		return;
	}
	ShaderScalarChainBuilder builder(code, cfg);
	if (builder.MemoryLoad(load, 0, dwords, 0) < 0)
	{
		return;
	}
	reads->push_back(ShaderHeapDescriptorRead {index, load, sampler, builder.slot, builder.domain, std::move(builder.nodes)});
}

std::vector<ShaderHeapDescriptorRead> ShaderFindHeapDescriptorReads(const ShaderCode& code)
{
	std::vector<ShaderHeapDescriptorRead> reads;
	const auto&                           instructions = code.GetInstructions();
	if (!ShaderIndexInstructions(code).has_image_reads)
	{
		return reads;
	}
	const auto cfg = ShaderBuildControlFlowGraph(code);
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto type = instructions.At(index).type;
		if (!ShaderInstructionReadsImageResource(type))
		{
			continue;
		}
		ShaderAddHeapDescriptorRead(code, cfg, index, false, &reads);
		if (ShaderInstructionUsesImageSampler(type))
		{
			ShaderAddHeapDescriptorRead(code, cfg, index, true, &reads);
		}
	}
	return reads;
}

const std::vector<ShaderHeapDescriptorRead>& ShaderCodeResourceMemo::HeapDescriptorReads(const ShaderCode& code) const
{
	std::call_once(m_heap_descriptor_reads_once, [&] { m_heap_descriptor_reads = ShaderFindHeapDescriptorReads(code); });
	return m_heap_descriptor_reads;
}

// Records a heap read walks for this draw: the indexes whose stride multiple
// keeps its domain load inside the V#; 1 without a slot, 0 when unknown.
static uint32_t ShaderHeapRecordCount(const ShaderHeapDescriptorRead& read, const HW::UserSgprInfo& user_sgpr, uint16_t srt_size_dw,
                                      int user_data_register_base, const std::vector<std::bitset<106>>& entry_values)
{
	if (read.slot == UINT32_MAX)
	{
		return 1;
	}
	const auto&          load = read.nodes[read.domain];
	ShaderBufferResource vsharp {};
	if (!ShaderEvalScalarChain(read.nodes, load.source, 0, user_sgpr, srt_size_dw, user_data_register_base, entry_values, vsharp.fields))
	{
		return 0;
	}
	const uint64_t bytes  = ShaderBufferByteSize(vsharp.Stride(), vsharp.NumRecords());
	const uint64_t stride = read.nodes[load.offset].value;
	const int64_t  first  = static_cast<int64_t>(load.imm) + static_cast<int64_t>(load.dwords) * 4;
	if (load.imm < 0 || bytes < static_cast<uint64_t>(first))
	{
		return 0;
	}
	return static_cast<uint32_t>(std::min<uint64_t>((bytes - static_cast<uint64_t>(first)) / stride + 1u, UINT32_MAX));
}

// The S# of a heap read: the emitter bakes sampler state, so every record the
// read can reach must load the same words; false otherwise.
static bool ShaderHeapSampler(const ShaderHeapDescriptorRead& read, uint32_t count, const HW::UserSgprInfo& user_sgpr,
                              uint16_t srt_size_dw, int user_data_register_base, const std::vector<std::bitset<106>>& entry_values,
                              ShaderSamplerResource* sampler)
{
	const int root = static_cast<int>(read.nodes.size()) - 1;
	for (uint32_t record = 0; record < count; ++record)
	{
		std::array<uint32_t, 8> words {};
		if (!ShaderEvalScalarChain(read.nodes, root, record, user_sgpr, srt_size_dw, user_data_register_base, entry_values, words.data()))
		{
			return false;
		}
		ShaderSamplerResource resource {};
		std::copy_n(words.begin(), 4, resource.fields);
		if (record > 0 && !ShaderSamplerResourcesEqual(resource, *sampler))
		{
			return false;
		}
		*sampler = resource;
	}
	return true;
}

static State::ImageSampleOperation ShaderHeapSampleOperation(const ShaderInstruction& inst)
{
	return ShaderInstructionUsesImageSampler(inst.type) ? ShaderInstructionSamplerOperation(inst.type) : State::ImageSampleOperation::Regular;
}

// The T#s of a heap read, one per record. The image emitter bakes the shape,
// numeric class and sample operation of the one descriptor it resolves, so
// every record must agree with record 0 on them; false otherwise, or when a
// record holds no image.
static bool ShaderHeapTextures(const ShaderInstruction& inst, const ShaderHeapDescriptorRead& read, uint32_t count,
                               const HW::UserSgprInfo& user_sgpr, uint16_t srt_size_dw, int user_data_register_base,
                               const std::vector<std::bitset<106>>& entry_values, std::vector<ShaderTextureResource>* textures)
{
	ShaderGen5SampledTextureShape instruction_shape {};
	const bool shape_known   = ShaderGen5SampledTextureShapeForMimgDimension(inst.mimg_dimension, &instruction_shape);
	const auto texture_class = [&](const ShaderTextureResource& texture)
	{
		return std::tuple(shape_known ? instruction_shape : ShaderGen5SampledTextureShapeForType(texture.Type()),
		                  ShaderTextureSampleOperation(texture, ShaderHeapSampleOperation(inst)),
		                  VulkanGen5ImageNumericType(texture.Format()));
	};
	const int root = static_cast<int>(read.nodes.size()) - 1;
	for (uint32_t record = 0; record < count; ++record)
	{
		ShaderTextureResource texture {};
		if (!ShaderEvalScalarChain(read.nodes, root, record, user_sgpr, srt_size_dw, user_data_register_base, entry_values, texture.fields) ||
		    !ShaderGen5TextureTypeIsImage(texture.Type()) ||
		    (shape_known && !ShaderGen5InstructionShapeAppliesToType(texture.Type(), instruction_shape)) ||
		    (record > 0 && texture_class(texture) != texture_class(textures->front())))
		{
			return false;
		}
		textures->push_back(texture);
	}
	return true;
}

// One texture per record, never shared between records that load the same
// words: the module then depends on the record count, not on the draw's data.
static void ShaderBindHeapTextures(const ShaderCode& code, const ShaderHeapDescriptorRead& read,
                                   const std::vector<ShaderTextureResource>& textures, ShaderBindResources* bind, ShaderParsedUsage* info,
                                   const HW::UserSgprInfo& user_sgpr)
{
	const auto&       instructions = code.GetInstructions();
	const auto&       inst         = instructions.At(read.instruction);
	ShaderHeapTexture heap {.consumer_pc = inst.pc, .load_pc = instructions.At(read.load).pc};
	if (read.slot != UINT32_MAX)
	{
		// The record index is the S_MUL_I32 source that is not the stride.
		const auto& mul = instructions.At(read.slot);
		heap.slot_pc    = mul.pc;
		heap.slot_index = ShaderOperandIsPlainConstant(mul.src[1]) ? mul.src[0] : mul.src[1];
	}
	ShaderGen5SampledTextureShape shape {};
	const bool                    shape_known = ShaderGen5SampledTextureShapeForMimgDimension(inst.mimg_dimension, &shape);
	for (uint32_t record = 0; record < textures.size(); ++record)
	{
		const int index = bind->textures2D.textures_num;
		ShaderGetTextureBuffer(&bind->textures2D, nullptr, 16, 0, ShaderTextureUsage::ReadOnly, user_sgpr, textures[record].fields);
		bind->textures2D.desc[index].sample_operation = ShaderTextureSampleOperation(textures[record], ShaderHeapSampleOperation(inst));
		bind->textures2D.desc[index].dynamic_sload    = true;
		if (shape_known)
		{
			ShaderSetSampledTextureInstructionShape(&bind->textures2D, index, shape);
		}
		info->textures2D_readonly++;
		heap.record        = record;
		heap.texture_index = index;
		bind->heap_textures.Add(heap);
	}
}

void ShaderCollectHeapDescriptors(const ShaderCode& code, ShaderBindResources* bind, ShaderParsedUsage* info,
                                  const HW::UserSgprInfo& user_sgpr, uint16_t srt_size_dw, int user_data_register_base,
                                  const ShaderScalarFlow& scalar_flow, const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr || info == nullptr);
	bind->heap_textures.Clear();
	const auto  direct       = memo == nullptr ? ShaderFindHeapDescriptorReads(code) : std::vector<ShaderHeapDescriptorRead> {};
	const auto& reads        = memo != nullptr ? memo->HeapDescriptorReads(code) : direct;
	const auto& instructions = code.GetInstructions();
	const auto& entry_values = scalar_flow.holding_entry_value;
	for (const auto& read: reads)
	{
		const auto& inst = instructions.At(read.instruction);
		if ((read.sampler ? ShaderFindImageSamplerDescriptor(inst, *bind, user_data_register_base)
		                  : ShaderFindImageSampledTextureDescriptor(inst, *bind, user_data_register_base)) >= 0)
		{
			continue;
		}
		const uint32_t                     count = ShaderHeapRecordCount(read, user_sgpr, srt_size_dw, user_data_register_base, entry_values);
		ShaderSamplerResource              sampler {};
		std::vector<ShaderTextureResource> textures;
		const bool                         bound =
		    count > 0 && count <= kShaderHeapRecordsMax &&
		    (read.sampler ? ShaderHeapSampler(read, count, user_sgpr, srt_size_dw, user_data_register_base, entry_values, &sampler)
		                  : ShaderHeapTextures(inst, read, count, user_sgpr, srt_size_dw, user_data_register_base, entry_values, &textures) &&
		                        bind->textures2D.textures_num + static_cast<int>(count) <= ShaderTextureResources::RES_MAX);
		if (!bound)
		{
			// The image emitter then stops on the unresolved descriptor.
			KYTY_LOG_LIMIT(Log::Level::Warn, 8,
			               "WARNING: heap descriptor read not bound: crc=%08" PRIx32 " pc=0x%08" PRIx32 " sampler=%d records=%u\n",
			               code.GetCrc32(), inst.pc, read.sampler ? 1 : 0, count);
			continue;
		}
		if (read.sampler)
		{
			ShaderBindFixedSampler(bind, info, inst, sampler, user_data_register_base);
		} else
		{
			ShaderBindHeapTextures(code, read, textures, bind, info, user_sgpr);
		}
	}
}

namespace {

// Collects every reaching write to SGPRs [reg, reg + dwords) across CFG paths.
// Returns false if any path reaches function entry or hits a write that does
// not cover the entire range [reg, reg + dwords) with one allowed heap load.
bool ShaderCollectReachingBindlessLoads(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t use_index, int reg, int dwords,
                                        bool sampler, std::vector<uint32_t>* out_loads)
{
	out_loads->clear();
	const auto& instructions = code.GetInstructions();
	const auto  is_heap_load = [reg, dwords, sampler](const ShaderInstruction& inst)
	{
		const bool ok_type = sampler ? (inst.type == ShaderInstructionType::SBufferLoadDwordx4 || inst.type == ShaderInstructionType::SLoadDwordx4)
		                             : (inst.type == ShaderInstructionType::SBufferLoadDwordx8 || inst.type == ShaderInstructionType::SLoadDwordx8);
		return ok_type && inst.dst.type == ShaderOperandType::Sgpr && inst.dst.register_id == reg && inst.dst.size == dwords && inst.src_num >= 2;
	};
	const auto range_overlaps_write = [reg, dwords](const ShaderInstruction& inst)
	{
		return ShaderOperandOverlapsSgprRange(inst.dst, reg, dwords) || ShaderOperandOverlapsSgprRange(inst.dst2, reg, dwords);
	};

	const uint32_t unique = ShaderUniqueReachingRangeWrite(code, cfg, use_index, reg, dwords);
	if (unique != UINT32_MAX)
	{
		if (!is_heap_load(instructions.At(unique)))
		{
			return false;
		}
		out_loads->push_back(unique);
		return true;
	}

	// Multi-path fallback: walk backward through CFG blocks to collect all reaching writers.
	const auto block_first = [&cfg](uint32_t b) -> uint32_t { return b == 0u ? 0u : cfg.blocks[b - 1u].last + 1u; };
	const uint32_t start_block = cfg.BlockAt(instructions.At(use_index).pc);
	if (start_block == kShaderCfgNone || start_block >= cfg.blocks.size())
	{
		return false;
	}
	// Scan backward inside the consumer's own block first.
	for (uint32_t idx = use_index; idx > block_first(start_block);)
	{
		--idx;
		const auto& inst = instructions.At(idx);
		if (!range_overlaps_write(inst))
		{
			continue;
		}
		if (!is_heap_load(inst))
		{
			return false;
		}
		out_loads->push_back(idx);
		return true;
	}
	std::vector<uint32_t> worklist;
	std::vector<bool>     visited(cfg.blocks.size(), false);
	for (const uint32_t pred: cfg.blocks[start_block].preds)
	{
		if (pred < cfg.blocks.size() && !visited[pred])
		{
			visited[pred] = true;
			worklist.push_back(pred);
		}
	}
	if (worklist.empty())
	{
		return false;
	}
	while (!worklist.empty())
	{
		const uint32_t b = worklist.back();
		worklist.pop_back();
		bool found_writer = false;
		for (uint32_t idx = cfg.blocks[b].last + 1u; idx > block_first(b);)
		{
			--idx;
			const auto& inst = instructions.At(idx);
			if (!range_overlaps_write(inst))
			{
				continue;
			}
			if (!is_heap_load(inst))
			{
				return false;
			}
			if (std::find(out_loads->begin(), out_loads->end(), idx) == out_loads->end())
			{
				out_loads->push_back(idx);
			}
			found_writer = true;
			break;
		}
		if (found_writer)
		{
			continue;
		}
		if (cfg.blocks[b].preds.empty())
		{
			// Reached function entry without a heap load.
			return false;
		}
		for (const uint32_t pred: cfg.blocks[b].preds)
		{
			if (pred < cfg.blocks.size() && !visited[pred])
			{
				visited[pred] = true;
				worklist.push_back(pred);
			}
		}
	}
	return !out_loads->empty();
}

// Evaluates the guest heap (base, bytes) of a bindless S_BUFFER_LOAD or S_LOAD.
bool ShaderResolveBindlessLoadHeap(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t load_index, bool sampler,
                                   const HW::UserSgprInfo& user_sgpr, uint16_t user_sgpr_count, int user_data_register_base,
                                   const std::vector<std::bitset<106>>& entry_values, uint64_t* base_out, uint64_t* bytes_out)
{
	const auto& sload  = code.GetInstructions().At(load_index);
	const int   dwords = sampler ? 4 : 8;
	const bool  buffer = (sload.type == ShaderInstructionType::SBufferLoadDwordx8 || sload.type == ShaderInstructionType::SBufferLoadDwordx4);
	if (sload.src_num < 2 || sload.src[0].type != ShaderOperandType::Sgpr || sload.src[0].size != (buffer ? 4 : 2))
	{
		return false;
	}
	// A heap is indexed at run time; a constant offset names one descriptor of a table, which the
	// static descriptor paths bind.
	if (int fixed_dw = 0; ShaderGetSmemConstantDwordOffset(sload, &fixed_dw))
	{
		return false;
	}
	ShaderScalarChainBuilder builder(code, cfg);
	const int                root = builder.Words(load_index, sload.src[0].register_id, buffer ? 4 : 2, 0);
	if (root < 0)
	{
		return false;
	}
	if (buffer)
	{
		ShaderBufferResource vsharp {};
		if (!ShaderEvalScalarChain(builder.nodes, root, 0, user_sgpr, user_sgpr_count, user_data_register_base, entry_values,
		                           vsharp.fields))
		{
			return false;
		}
		const uint64_t bytes = ShaderBufferByteSize(vsharp.Stride(), vsharp.NumRecords());
		if (vsharp.Base48() == 0u || bytes < static_cast<uint64_t>(dwords) * 4u)
		{
			return false;
		}
		*base_out  = vsharp.Base48();
		*bytes_out = bytes;
		return true;
	}
	uint32_t ptr[2] = {};
	if (!ShaderEvalScalarChain(builder.nodes, root, 0, user_sgpr, user_sgpr_count, user_data_register_base, entry_values, ptr))
	{
		return false;
	}
	const uint64_t base = ((static_cast<uint64_t>(ptr[1]) & 0xffffu) << 32u) | ptr[0];
	if (base == 0u)
	{
		return false;
	}
	*base_out  = base;
	*bytes_out = 0u;
	return true;
}

// True when any non-consumer instruction reads [dst_reg, dst_reg + dwords) while reached by load_index.
bool ShaderBindlessLoadHasNonConsumerReader(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t load_index, int dst_reg,
                                            int dwords, const std::unordered_set<uint32_t>& consumer_indices)
{
	const auto& instructions = code.GetInstructions();
	const auto  block_first  = [&cfg](uint32_t b) -> uint32_t { return b == 0u ? 0u : cfg.blocks[b - 1u].last + 1u; };
	const auto  reads_range  = [dst_reg, dwords](const ShaderInstruction& inst)
	{
		for (int s = 0; s < inst.src_num; ++s)
		{
			if (ShaderOperandOverlapsSgprRange(inst.src[s], dst_reg, dwords))
			{
				return true;
			}
		}
		return false;
	};
	const auto overwrites_whole_range = [dst_reg, dwords](const ShaderInstruction& inst)
	{
		return inst.dst.type == ShaderOperandType::Sgpr && inst.dst.register_id <= dst_reg &&
		       inst.dst.register_id + inst.dst.size >= dst_reg + dwords;
	};

	const uint32_t start_block = cfg.BlockAt(instructions.At(load_index).pc);
	if (start_block == kShaderCfgNone || start_block >= cfg.blocks.size())
	{
		return true;
	}
	// Scan remainder of start_block first.
	for (uint32_t idx = load_index + 1u; idx <= cfg.blocks[start_block].last; ++idx)
	{
		const auto& inst = instructions.At(idx);
		if (reads_range(inst) && consumer_indices.find(idx) == consumer_indices.end())
		{
			return true;
		}
		if (overwrites_whole_range(inst))
		{
			return false;
		}
	}
	std::vector<uint32_t> worklist;
	std::vector<bool>     visited(cfg.blocks.size(), false);
	for (const uint32_t succ: cfg.blocks[start_block].succ)
	{
		if (succ != kShaderCfgNone && succ < cfg.blocks.size() && !visited[succ])
		{
			visited[succ] = true;
			worklist.push_back(succ);
		}
	}
	while (!worklist.empty())
	{
		const uint32_t b = worklist.back();
		worklist.pop_back();
		bool killed = false;
		for (uint32_t idx = block_first(b); idx <= cfg.blocks[b].last; ++idx)
		{
			const auto& inst = instructions.At(idx);
			if (reads_range(inst) && consumer_indices.find(idx) == consumer_indices.end())
			{
				return true;
			}
			if (overwrites_whole_range(inst))
			{
				killed = true;
				break;
			}
		}
		if (killed)
		{
			continue;
		}
		for (const uint32_t succ: cfg.blocks[b].succ)
		{
			if (succ != kShaderCfgNone && succ < cfg.blocks.size() && !visited[succ])
			{
				visited[succ] = true;
				worklist.push_back(succ);
			}
		}
	}
	return false;
}

} // namespace

std::shared_ptr<const ShaderControlFlowGraph> ShaderCodeResourceMemo::ControlFlowGraph(const ShaderCode& code) const
{
	{
		std::shared_lock<std::shared_mutex> lock(m_mutex);
		if (m_cfg != nullptr)
		{
			return m_cfg;
		}
	}
	auto                                cfg = std::make_shared<const ShaderControlFlowGraph>(ShaderBuildControlFlowGraph(code));
	std::unique_lock<std::shared_mutex> lock(m_mutex);
	if (m_cfg == nullptr)
	{
		m_cfg = std::move(cfg);
	}
	return m_cfg;
}

const ShaderReachingBindlessLoads& ShaderCodeResourceMemo::ReachingBindlessLoads(const ShaderCode& code, uint32_t index, int reg,
                                                                                 int dwords, bool sampler) const
{
	const auto key = std::make_tuple(index, reg, dwords, sampler);
	{
		std::shared_lock<std::shared_mutex> lock(m_mutex);
		if (const auto found = m_reaching_bindless_loads.find(key); found != m_reaching_bindless_loads.end())
		{
			return found->second;
		}
	}
	const auto                  cfg = ControlFlowGraph(code);
	ShaderReachingBindlessLoads reaching;
	reaching.found = ShaderCollectReachingBindlessLoads(code, *cfg, index, reg, dwords, sampler, &reaching.loads);
	std::unique_lock<std::shared_mutex> lock(m_mutex);
	return m_reaching_bindless_loads.emplace(key, std::move(reaching)).first->second;
}

void ShaderCollectBindlessHeapResources(const ShaderCode& code, ShaderBindResources* bind, const HW::UserSgprInfo& user_sgpr,
                                        uint16_t user_sgpr_count, int user_data_register_base, const ShaderScalarFlow& scalar_flow,
                                        const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr);
	bind->bindless_heap = {};
	const bool has_image_reads =
	    memo != nullptr ? memo->InstructionIndices(code).has_image_reads : ShaderIndexInstructions(code).has_image_reads;
	if (!has_image_reads)
	{
		return;
	}
	const auto& instructions = code.GetInstructions();
	const auto& entry_values = scalar_flow.holding_entry_value;

	// Every draw of a program repeats the code-only analyses below; the memo keeps them.
	std::shared_ptr<const std::vector<int32_t>> storage_origins;
	const auto                                  storage_descriptor = [&](uint32_t index)
	{
		if (memo == nullptr)
		{
			return ShaderFindImageStorageTextureDescriptor(code, index, *bind, user_data_register_base);
		}
		if (storage_origins == nullptr)
		{
			storage_origins = memo->ImageStorageOrigins(code, *bind, user_data_register_base);
		}
		return ShaderImageStorageDescriptorWithUsage((*storage_origins)[index], *bind);
	};

	// Quick pre-check: see if any image-read instruction has an unresolved T# or S#.
	bool any_unresolved = false;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst = instructions.At(index);
		if (!ShaderInstructionReadsImageResource(inst.type) && inst.type != ShaderInstructionType::ImageStore)
		{
			continue;
		}
		const bool tex_resolved =
		    ShaderFindImageSampledTextureDescriptor(inst, *bind, user_data_register_base) >= 0 ||
		    storage_descriptor(index) >= 0 ||
		    ShaderImageReadsZeroResource(*bind, inst) ||
		    ShaderImageWriteTargetsZeroResource(*bind, inst);
		const bool needs_sampler = ShaderInstructionUsesImageSampler(inst.type);
		const bool samp_resolved = !needs_sampler || ShaderFindImageSamplerDescriptor(inst, *bind, user_data_register_base) >= 0;
		if (!tex_resolved || !samp_resolved)
		{
			any_unresolved = true;
			break;
		}
	}
	if (!any_unresolved)
	{
		return;
	}

	const auto cfg = memo != nullptr ? memo->ControlFlowGraph(code)
	                                 : std::make_shared<const ShaderControlFlowGraph>(ShaderBuildControlFlowGraph(code));
	if (!cfg->Structurable())
	{
		return;
	}
	const auto reaching_loads = [&](uint32_t index, int reg, int dwords, bool sampler, std::vector<uint32_t>* out)
	{
		if (memo == nullptr)
		{
			return ShaderCollectReachingBindlessLoads(code, *cfg, index, reg, dwords, sampler, out);
		}
		const auto& reaching = memo->ReachingBindlessLoads(code, index, reg, dwords, sampler);
		*out                 = reaching.loads;
		return reaching.found;
	};

	uint64_t tex_heap_base   = 0;
	uint64_t tex_heap_bytes  = 0;
	bool     has_tex_heap    = false;
	uint64_t samp_heap_base  = 0;
	uint64_t samp_heap_bytes = 0;
	bool     has_samp_heap   = false;

	struct PendingLoad
	{
		uint32_t index        = 0;
		uint32_t pc           = 0;
		int      dst_register = -1;
		bool     sampler      = false;
	};
	std::vector<PendingLoad>                loads;
	std::vector<ShaderBindlessHeapConsumer> consumers;
	std::unordered_set<uint32_t>            consumer_indices;

	const auto add_load = [&](uint32_t load_index, int dst_reg, bool sampler)
	{
		const uint32_t pc = instructions.At(load_index).pc;
		for (const auto& existing: loads)
		{
			if (existing.pc == pc)
			{
				return;
			}
		}
		loads.push_back({load_index, pc, dst_reg, sampler});
	};

	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& inst = instructions.At(index);
		if (!ShaderInstructionReadsImageResource(inst.type) && inst.type != ShaderInstructionType::ImageStore)
		{
			continue;
		}
		const bool tex_resolved =
		    ShaderFindImageSampledTextureDescriptor(inst, *bind, user_data_register_base) >= 0 ||
		    storage_descriptor(index) >= 0 ||
		    ShaderImageReadsZeroResource(*bind, inst) ||
		    ShaderImageWriteTargetsZeroResource(*bind, inst);
		const bool needs_sampler = ShaderInstructionUsesImageSampler(inst.type);
		const bool samp_resolved = !needs_sampler || ShaderFindImageSamplerDescriptor(inst, *bind, user_data_register_base) >= 0;
		if (tex_resolved && samp_resolved)
		{
			continue;
		}

		std::vector<uint32_t> tex_writers;
		bool                  bindless_tex = false;
		// A heap S# is sampled through the heap texture path, so its T# must come from a heap too.
		if (!tex_resolved || !samp_resolved)
		{
			if (inst.src_num < 2 || inst.src[1].type != ShaderOperandType::Sgpr || inst.src[1].size != 8)
			{
				continue;
			}
			if (!reaching_loads(index, inst.src[1].register_id, 8, false, &tex_writers))
			{
				continue;
			}
			bool all_match = true;
			for (const uint32_t w: tex_writers)
			{
				uint64_t b = 0;
				uint64_t n = 0;
				if (!ShaderResolveBindlessLoadHeap(code, *cfg, w, false, user_sgpr, user_sgpr_count, user_data_register_base, entry_values,
				                                   &b, &n))
				{
					all_match = false;
					break;
				}
				if (has_tex_heap && (b != tex_heap_base || n != tex_heap_bytes))
				{
					all_match = false;
					break;
				}
				tex_heap_base  = b;
				tex_heap_bytes = n;
				has_tex_heap   = true;
			}
			if (!all_match)
			{
				continue;
			}
			bindless_tex = true;
		}

		std::vector<uint32_t> samp_writers;
		bool                  bindless_samp = false;
		if (!samp_resolved)
		{
			if (inst.src_num < 3 || inst.src[2].type != ShaderOperandType::Sgpr || inst.src[2].size != 4)
			{
				continue;
			}
			if (!reaching_loads(index, inst.src[2].register_id, 4, true, &samp_writers))
			{
				continue;
			}
			bool all_match = true;
			for (const uint32_t w: samp_writers)
			{
				uint64_t b = 0;
				uint64_t n = 0;
				if (!ShaderResolveBindlessLoadHeap(code, *cfg, w, true, user_sgpr, user_sgpr_count, user_data_register_base, entry_values,
				                                   &b, &n))
				{
					all_match = false;
					break;
				}
				if (has_samp_heap && (b != samp_heap_base || n != samp_heap_bytes))
				{
					all_match = false;
					break;
				}
				samp_heap_base  = b;
				samp_heap_bytes = n;
				has_samp_heap   = true;
			}
			if (!all_match)
			{
				continue;
			}
			bindless_samp = true;
		}

		if (consumers.size() >= ShaderBindlessHeapResources::MAX_CONSUMERS)
		{
			continue;
		}
		for (const uint32_t w: tex_writers)
		{
			add_load(w, inst.src[1].register_id, false);
		}
		for (const uint32_t w: samp_writers)
		{
			add_load(w, inst.src[2].register_id, true);
		}
		consumers.push_back({inst.pc, bindless_tex, bindless_samp});
		consumer_indices.insert(index);
	}

	if (consumers.empty() || loads.empty() || loads.size() > ShaderBindlessHeapResources::MAX_LOADS)
	{
		return;
	}

	bind->bindless_heap.used                = true;
	bind->bindless_heap.descriptor_set_slot = code.GetType() == ShaderType::Compute ? 1u : 3u;
	bind->bindless_heap.texture_heap_base   = tex_heap_base;
	bind->bindless_heap.texture_heap_bytes  = tex_heap_bytes;
	bind->bindless_heap.sampler_heap_base   = samp_heap_base;
	bind->bindless_heap.sampler_heap_bytes  = samp_heap_bytes;
	bind->bindless_heap.uses_texture_heap   = has_tex_heap;
	bind->bindless_heap.uses_sampler_heap   = has_samp_heap;
	bool has_storage_write                  = false;
	for (const uint32_t idx: consumer_indices)
	{
		if (instructions.At(idx).type == ShaderInstructionType::ImageStore)
		{
			has_storage_write = true;
			break;
		}
	}
	bind->bindless_heap.uses_storage_write  = has_storage_write;
	for (const auto& l: loads)
	{
		const int  dwords        = l.sampler ? 4 : 8;
		const bool skip_raw_load = !ShaderBindlessLoadHasNonConsumerReader(code, *cfg, l.index, l.dst_register, dwords, consumer_indices);
		bind->bindless_heap.loads.Add({l.pc, l.dst_register, l.sampler, skip_raw_load});
	}
	for (const auto& c: consumers)
	{
		bind->bindless_heap.consumers.Add(c);
	}
}

// Follows each V# dword of a buffer consumer back, through the only write
// reaching it on every path, across scalar moves to the load that writes it.
// The dwords must be four consecutive dwords of one table read through one
// pointer load; a V# one load writes in place is left to the load partition.
static bool ShaderFindCopiedNestedBuffer(const ShaderCode& code, const ShaderControlFlowGraph& cfg, uint32_t consumer_index,
                                         ShaderNestedTableLoad* found)
{
	constexpr int kMaxMoves    = 8;
	const auto&   instructions = code.GetInstructions();
	const auto*   descriptor   = ShaderVectorBufferDescriptor(instructions.At(consumer_index));
	if (descriptor == nullptr)
	{
		return false;
	}
	std::array<uint32_t, 4> load {};
	std::array<int, 4>      table_dw {};
	bool                    copied = false;
	for (int word = 0; word < 4; ++word)
	{
		int      reg   = descriptor->register_id + word;
		uint32_t at    = consumer_index;
		int      moves = 0;
		for (;;)
		{
			const uint32_t write = ShaderUniqueReachingSgprWrite(code, cfg, at, reg);
			if (write == UINT32_MAX || moves > kMaxMoves)
			{
				return false;
			}
			const auto& inst = instructions.At(write);
			if (ShaderTraceScalarMove(inst, &reg))
			{
				copied = true;
				at     = write;
				moves++;
				continue;
			}
			const int dwords    = ShaderScalarLoadDwords(inst.type);
			int       offset_dw = 0;
			if (dwords == 0 || inst.dst.type != ShaderOperandType::Sgpr || inst.dst.size != dwords || inst.src_num < 2 ||
			    !ShaderGetSmemConstantDwordOffset(inst, &offset_dw) || offset_dw < 0 ||
			    static_cast<uint32_t>(offset_dw) > kMaxSrtPointerTableDwords - static_cast<uint32_t>(dwords))
			{
				return false;
			}
			load[word]     = write;
			table_dw[word] = offset_dw + reg - inst.dst.register_id;
			break;
		}
	}
	if (!copied)
	{
		return false;
	}
	int      pointer_offset_dw = 0;
	uint32_t pointer_index     = UINT32_MAX;
	for (int word = 0; word < 4; ++word)
	{
		int            piece_pointer_offset_dw = 0;
		const uint32_t piece_pointer           = ShaderFindTablePointerLoad(code, cfg, load[word], &piece_pointer_offset_dw);
		if (table_dw[word] != table_dw[0] + word || piece_pointer == UINT32_MAX ||
		    (word > 0 && (piece_pointer != pointer_index || piece_pointer_offset_dw != pointer_offset_dw)))
		{
			return false;
		}
		pointer_index     = piece_pointer;
		pointer_offset_dw = piece_pointer_offset_dw;
	}
	found->pointer_index     = pointer_index;
	found->pointer_offset_dw = pointer_offset_dw;
	found->copied_buffers    = {{consumer_index, table_dw[0]}};
	return true;
}

std::vector<ShaderNestedTableLoad> ShaderFindNestedTableLoads(const ShaderCode& code)
{
	const auto&           instructions = code.GetInstructions();
	struct Candidate
	{
		uint32_t index;
		int      dwords;
		int      offset_dw;
	};
	std::vector<Candidate> candidates;
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto& sload = instructions.At(index);
		auto        shape = sload;
		if (shape.src_num >= 1 && shape.src[0].type == ShaderOperandType::VccLo)
		{
			shape.src[0].type = ShaderOperandType::Sgpr;
		}
		const int dword_count = ShaderTableSLoadDwords(shape);
		int       offset_dw   = 0;
		if (dword_count != 0 && ShaderGetSmemConstantDwordOffset(sload, &offset_dw) && offset_dw >= 0 &&
		    static_cast<uint32_t>(offset_dw) <= kMaxSrtPointerTableDwords - static_cast<uint32_t>(dword_count))
		{
			candidates.push_back({index, dword_count, offset_dw});
		}
	}
	std::vector<ShaderNestedTableLoad> nested;
	if (candidates.empty())
	{
		return nested;
	}
	const auto cfg = ShaderBuildControlFlowGraph(code);
	if (!cfg.Structurable())
	{
		return nested;
	}
	for (const auto& candidate: candidates)
	{
		ShaderNestedTableLoad load;
		load.pointer_index = ShaderFindTablePointerLoad(code, cfg, candidate.index, &load.pointer_offset_dw);
		if (load.pointer_index == UINT32_MAX)
		{
			continue;
		}
		ShaderPartitionGsUserDataLoad(code, cfg, candidate.index, instructions.At(candidate.index), candidate.offset_dw, 0,
		                              candidate.dwords, ShaderGsUserDataBufferPolicy::All, &load.loads);
		if (!load.loads.empty())
		{
			nested.push_back(std::move(load));
		}
	}
	for (uint32_t index = 0; index < instructions.Size(); ++index)
	{
		const auto&           inst = instructions.At(index);
		ShaderNestedTableLoad copied;
		if ((ShaderInstructionReadsImageResource(inst.type) || ShaderInstructionWritesImageResource(inst.type)) &&
		    ShaderFindCopiedNestedTexture(code, cfg, index, &copied))
		{
			nested.push_back(std::move(copied));
		}
		if (ShaderInstructionIsVectorBufferAccess(inst.type) && ShaderFindCopiedNestedBuffer(code, cfg, index, &copied))
		{
			nested.push_back(std::move(copied));
		}
	}
	return nested;
}

void ShaderBindGsUserDataDescriptors(const ShaderCode& code, const std::vector<ShaderGsUserDataDescriptorLoad>& loads,
                                     uint64_t table_address, const HW::UserSgprInfo& user_sgpr, ShaderBindResources* bind,
                                     ShaderParsedUsage* info, const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr || info == nullptr);
	if (loads.empty())
	{
		return;
	}
	uint32_t table_dwords = 0;
	for (const auto& load: loads)
	{
		table_dwords = std::max(table_dwords, static_cast<uint32_t>(load.offset_dw + load.block.dst.size));
	}
	std::array<uint32_t, 64> stack_table {};
	std::vector<uint32_t>    heap_table;
	uint32_t*                table_words = stack_table.data();
	if (table_dwords > stack_table.size())
	{
		heap_table.resize(table_dwords);
		table_words = heap_table.data();
	}
	if (table_address == 0 || !ShaderSnapshotGuestDescriptorTable(table_address, table_dwords, table_words))
	{
		EXIT("unreadable GS user-data table: address=0x%016" PRIx64 " dwords=%u\n", table_address, table_dwords);
	}
	const uint32_t first_record = bind->dynamic_sloads.records.Size();
	for (const auto pass: {ShaderDescriptorLoadPass::NonSampler, ShaderDescriptorLoadPass::Sampler})
	{
		for (const auto& load: loads)
		{
			if (!ShaderDescriptorLoadInPass(load.use, pass))
			{
				continue;
			}
			const bool is_storage       = load.use.kind == ShaderDynamicSLoadResourceKind::StorageBuffer;
			const int  prev_buffers_num = bind->storage_buffers.buffers_num;
			if (!ShaderAddDynamicScalarResource(code, bind, info, load.block, load.offset_dw, load.use, user_sgpr, table_words,
			                                    code.GetInstructions().Size(), memo))
			{
				if (is_storage)
				{
					// Leave overflow storage descriptors on the runtime guest-address path.
					continue;
				}
				EXIT("unable to materialize GS user-data descriptor: pc=0x%08" PRIx32 " offset_dw=%d dwords=%d kind=%u textures=%d "
				     "samplers=%d\n",
				     load.block.pc, load.offset_dw, load.block.dst.size, static_cast<unsigned>(load.use.kind),
				     bind->textures2D.textures_num, bind->samplers.samplers_num);
			}
			if (!is_storage)
			{
				continue;
			}
			int storage_index = -1;
			for (uint32_t mapping = bind->dynamic_sloads.records.Size(); mapping-- > first_record;)
			{
				const auto& rec = bind->dynamic_sloads.records.At(mapping);
				if (rec.kind == ShaderDynamicSLoadResourceKind::StorageBuffer && rec.instruction_pc == load.block.pc &&
				    rec.offset_dw == load.offset_dw)
				{
					storage_index = rec.resource_index;
					break;
				}
			}
			if (storage_index < 0 || storage_index >= bind->storage_buffers.buffers_num)
			{
				continue;
			}
			auto& s = bind->storage_buffers;
			if (bind->storage_buffers.buffers_num != prev_buffers_num && storage_index == prev_buffers_num)
			{
				s.accesses[storage_index]                = ShaderStorageAccess::Raw;
				s.unknown_reasons[storage_index]         = ShaderStorageUnknownReason::None;
				s.code_available[storage_index]          = true;
				s.exact_matches[storage_index]           = true;
				s.decoded_unknown[storage_index]         = false;
				s.indirect_descriptor_use[storage_index] = false;
				s.raw_vmem_oob_guarded[storage_index]    = load.use.raw_vmem_oob_guarded;
				s.raw_smem_use[storage_index]            = load.use.raw_smem_use;
				s.raw_smem_dynamic_offset[storage_index] = load.use.raw_smem_use;
				s.raw_tbuffer_use[storage_index]         = false;
				s.dword_loads_only[storage_index]        = load.use.dword_loads_only;
				s.format_loads_only[storage_index]       = false;
			} else
			{
				if (s.accesses[storage_index] == ShaderStorageAccess::Unknown)
				{
					s.accesses[storage_index] = ShaderStorageAccess::Raw;
				} else if (s.accesses[storage_index] == ShaderStorageAccess::Typed)
				{
					s.accesses[storage_index] = ShaderStorageAccess::Mixed;
				}
				s.raw_vmem_oob_guarded[storage_index]    = s.raw_vmem_oob_guarded[storage_index] || load.use.raw_vmem_oob_guarded;
				s.raw_smem_use[storage_index]            = s.raw_smem_use[storage_index] || load.use.raw_smem_use;
				s.raw_smem_dynamic_offset[storage_index] = s.raw_smem_dynamic_offset[storage_index] || load.use.raw_smem_use;
				s.dword_loads_only[storage_index]        = s.dword_loads_only[storage_index] && load.use.dword_loads_only;
				s.format_loads_only[storage_index]       = false;
			}
		}
	}
	for (uint32_t mapping = first_record; mapping < bind->dynamic_sloads.records.Size(); ++mapping)
	{
		bind->dynamic_sloads.records[mapping].guest_load = true;
	}
}

// A descriptor bound by metadata or as a direct resource at its own user-data
// position (dynamic bindings are placed per consumer and do not count).
static bool ShaderStorageBufferStaticallyBound(const ShaderStorageResources& resources, int api_register)
{
	for (int i = 0; i < resources.buffers_num; ++i)
	{
		if (!resources.dynamic_sload[i] && resources.start_register[i] == api_register)
		{
			return true;
		}
	}
	return false;
}

// The user-data dword an SGPR holds at an instruction through entry copies.
static bool ShaderEntryUserWord(const ShaderSgprEntrySources& sources, int reg, const HW::UserSgprInfo& user_sgpr, int user_sgpr_num,
                                int user_data_register_base, uint32_t* value)
{
	if (reg < 0 || reg >= kShaderScalarLivenessSgprs)
	{
		return false;
	}
	const int source    = sources[static_cast<size_t>(reg)];
	const int user_word = source - user_data_register_base;
	if (source == kShaderSgprNoEntrySource || user_word < 0 || user_word >= user_sgpr_num || user_word >= HW::UserSgprInfo::SGPRS_MAX)
	{
		return false;
	}
	*value = user_sgpr.value[user_word];
	return true;
}

// What a bind-time scalar value is computed from: the program, its reaching
// writes and the draw's user data.
struct ShaderBindScalarScope
{
	const ShaderCode&                          code;
	const ShaderCodeResourceMemo*              memo;
	std::optional<ShaderControlFlowGraph>*     cfg;
	const std::vector<ShaderSgprEntrySources>& sources;
	const HW::UserSgprInfo&                    user_sgpr;
	int                                        user_sgpr_num;
	int                                        user_data_register_base;
};

// A V# word's chain is a few instructions long; a longer one is refused rather than walked.
constexpr int kShaderBindScalarDepthMax = 16;

static bool ShaderBindScalarValue(const ShaderBindScalarScope& scope, uint32_t index, int reg, int depth, uint32_t* value);

// The scalar register number of an operand's first dword: SGPRs, then the VCC halves.
static int ShaderBindScalarRegister(const ShaderOperand& operand)
{
	switch (operand.type)
	{
		case ShaderOperandType::Sgpr: return operand.register_id;
		case ShaderOperandType::VccLo: return kShaderSgprVccLo;
		case ShaderOperandType::VccHi: return kShaderSgprVccHi;
		default: return -1;
	}
}

static bool ShaderBindScalarOperand(const ShaderBindScalarScope& scope, uint32_t index, const ShaderOperand& operand, int depth,
                                    uint32_t* value)
{
	if (ShaderOperandIsPlainConstant(operand))
	{
		*value = operand.constant.u;
		return true;
	}
	const int reg = ShaderBindScalarRegister(operand);
	return reg >= 0 && operand.size == 1 && ShaderBindScalarValue(scope, index, reg, depth + 1, value);
}


// The dword `part` of an S_LOAD's result, read from guest memory as the draw
// binds. RDNA2 ISA scalar memory addressing: base + inst_offset + the SGPR or
// constant offset, all in bytes, with the two LSBs ignored.
static bool ShaderBindScalarLoad(const ShaderBindScalarScope& scope, uint32_t write, int part, int depth, uint32_t* value)
{
	const auto& inst    = scope.code.GetInstructions().At(write);
	uint32_t    base_lo = 0;
	uint32_t    base_hi = 0;
	uint32_t    offset  = 0;
	if (inst.src_num < 2 || inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 2 ||
	    !ShaderBindScalarValue(scope, write, inst.src[0].register_id, depth + 1, &base_lo) ||
	    !ShaderBindScalarValue(scope, write, inst.src[0].register_id + 1, depth + 1, &base_hi) ||
	    !ShaderBindScalarOperand(scope, write, inst.src[1], depth, &offset))
	{
		return false;
	}
	const uint64_t table       = ((static_cast<uint64_t>(base_hi) & 0xffffu) << 32u) | base_lo;
	const int64_t  byte_offset = static_cast<int64_t>(offset) + inst.smem_imm_offset;
	if (table == 0 || byte_offset < 0)
	{
		return false;
	}
	const uint64_t address = ((table + static_cast<uint64_t>(byte_offset)) & ~uint64_t {3}) + static_cast<uint64_t>(part) * 4u;
	return ShaderSnapshotGuestDescriptorTable(address, 1, value);
}

// RDNA2 ISA: VALU, memory instructions, waits, prefetches and moves never write SCC.
static bool ShaderInstructionLeavesScc(ShaderInstructionType type)
{
	return ShaderInstructionTypeStartsWith(type, "V") || ShaderInstructionTypeStartsWith(type, "Buffer") ||
	       ShaderInstructionTypeStartsWith(type, "TBuffer") || ShaderInstructionTypeStartsWith(type, "Image") ||
	       ShaderInstructionTypeStartsWith(type, "Ds") || ShaderInstructionTypeStartsWith(type, "SLoad") ||
	       ShaderInstructionTypeStartsWith(type, "SBufferLoad") || type == ShaderInstructionType::SWaitcnt ||
	       type == ShaderInstructionType::SInstPrefetch ||
	       type == ShaderInstructionType::SMovB32 || type == ShaderInstructionType::SMovB64 ||
	       type == ShaderInstructionType::SMovkI32 || type == ShaderInstructionType::SBitset1B32;
}

// The SCC an S_ADDC_U32 reads: the carry of the nearest S_ADD_U32 before it,
// with no branch target and only SCC-preserving instructions in between.
static bool ShaderBindScalarCarry(const ShaderBindScalarScope& scope, uint32_t addc, int depth, uint32_t* carry)
{
	const auto& instructions = scope.code.GetInstructions();
	const auto& labels       = scope.code.GetLabels();
	for (uint32_t at = addc; at-- > 0;)
	{
		const uint32_t entered = instructions.At(at + 1u).pc;
		if (std::any_of(labels.begin(), labels.end(), [&](const ShaderLabel& label) { return !label.IsDisabled() && label.GetDst() == entered; }))
		{
			return false;
		}
		const auto& inst = instructions.At(at);
		if (inst.type == ShaderInstructionType::SAddU32)
		{
			uint32_t a = 0;
			uint32_t b = 0;
			if (inst.src_num != 2 || !ShaderBindScalarOperand(scope, at, inst.src[0], depth, &a) ||
			    !ShaderBindScalarOperand(scope, at, inst.src[1], depth, &b))
			{
				return false;
			}
			*carry = static_cast<uint32_t>((static_cast<uint64_t>(a) + b) >> 32u);
			return true;
		}
		if (!ShaderInstructionLeavesScc(inst.type))
		{
			return false;
		}
	}
	return false;
}

// The dword `reg` holds after the instruction at `write`, for the scalar ALU
// operations and loads that build V# words (RDNA2 ISA SOP1, SOP2, SMEM).
static bool ShaderBindScalarResult(const ShaderBindScalarScope& scope, uint32_t write, int reg, int depth, uint32_t* value)
{
	const auto& inst   = scope.code.GetInstructions().At(write);
	const int   first  = ShaderBindScalarRegister(inst.dst);
	const int   part   = reg - first;
	const int   dwords = inst.type == ShaderInstructionType::SLoadDword ? 1 : ShaderScalarLoadDwords(inst.type);
	if (first < 0 || part < 0)
	{
		return false;
	}
	if (dwords != 0)
	{
		return part < dwords && ShaderBindScalarLoad(scope, write, part, depth, value);
	}
	uint32_t a = 0;
	uint32_t b = 0;
	if (part != 0 || inst.dst.size != 1 || inst.src_num < 1 || inst.src_num > 2 || !ShaderBindScalarOperand(scope, write, inst.src[0], depth, &a) ||
	    (inst.src_num == 2 && !ShaderBindScalarOperand(scope, write, inst.src[1], depth, &b)))
	{
		return false;
	}
	const bool unary = inst.src_num == 1;
	uint32_t   carry = 0;
	switch (inst.type)
	{
		case ShaderInstructionType::SMovB32:
		case ShaderInstructionType::SMovkI32: *value = a; return unary;
		case ShaderInstructionType::SAndB32: *value = a & b; return !unary;
		case ShaderInstructionType::SOrB32: *value = a | b; return !unary;
		case ShaderInstructionType::SAndn2B32: *value = a & ~b; return !unary;
		case ShaderInstructionType::SLshlB32: *value = a << (b & 31u); return !unary;
		case ShaderInstructionType::SLshrB32: *value = a >> (b & 31u); return !unary;
		case ShaderInstructionType::SAddU32:
		case ShaderInstructionType::SAddI32: *value = a + b; return !unary;
		case ShaderInstructionType::SSubU32:
		case ShaderInstructionType::SSubI32: *value = a - b; return !unary;
		case ShaderInstructionType::SLshl1AddU32: *value = (a << 1u) + b; return !unary;
		case ShaderInstructionType::SLshl2AddU32: *value = (a << 2u) + b; return !unary;
		case ShaderInstructionType::SLshl3AddU32: *value = (a << 3u) + b; return !unary;
		case ShaderInstructionType::SLshl4AddU32: *value = (a << 4u) + b; return !unary;
		// D.u = ((1 << S0.u[4:0]) - 1) << S1.u[4:0].
		case ShaderInstructionType::SBfmB32: *value = ((uint32_t {1} << (a & 31u)) - 1u) << (b & 31u); return !unary;
		// D.u[S0.u[4:0]] = 1; the decoder passes D's previous value as S1.
		case ShaderInstructionType::SBitset1B32: *value = b | (uint32_t {1} << (a & 31u)); return !unary;
		case ShaderInstructionType::SAddcU32:
			if (unary || !ShaderBindScalarCarry(scope, write, depth, &carry))
			{
				return false;
			}
			*value = a + b + carry;
			return true;
		default: return false;
	}
}

// The value scalar register `reg` holds at `index` on every path: an entry
// user-data word, or what the one write reaching it computes from user data,
// constants and parameter-table dwords read as the draw binds.
static bool ShaderBindScalarValue(const ShaderBindScalarScope& scope, uint32_t index, int reg, int depth, uint32_t* value)
{
	if (depth > kShaderBindScalarDepthMax || index >= scope.sources.size() || reg < 0 || reg > kShaderSgprVccHi)
	{
		return false;
	}
	if (ShaderEntryUserWord(scope.sources[index], reg, scope.user_sgpr, scope.user_sgpr_num, scope.user_data_register_base, value))
	{
		return true;
	}
	if (scope.memo == nullptr && !scope.cfg->has_value())
	{
		scope.cfg->emplace(ShaderBuildControlFlowGraph(scope.code));
	}
	const uint32_t write = scope.memo != nullptr ? scope.memo->UniqueSgprWrite(scope.code, index, reg)
	                                             : ShaderUniqueReachingSgprWrite(scope.code, **scope.cfg, index, reg);
	return write != UINT32_MAX && write < scope.sources.size() && ShaderBindScalarResult(scope, write, reg, depth, value);
}

// The four words of a V# whose SGPRs each hold, on every path to the
// consumer, a value known as the draw binds (ShaderBindScalarValue); identity
// tells whether they are the user data at the V#'s own registers.
static bool ShaderAssembledDescriptorWords(const ShaderBindScalarScope& scope, uint32_t index, const ShaderOperand& descriptor,
                                           std::array<uint32_t, 4>* words, bool* identity_out)
{
	bool identity = true;
	for (int word = 0; word < 4; ++word)
	{
		const int reg   = descriptor.register_id + word;
		auto*     value = &(*words)[static_cast<size_t>(word)];
		if (ShaderEntryUserWord(scope.sources[index], reg, scope.user_sgpr, scope.user_sgpr_num, scope.user_data_register_base, value))
		{
			identity = identity && scope.sources[index][static_cast<size_t>(reg)] == reg;
			continue;
		}
		if (!ShaderBindScalarValue(scope, index, reg, 0, value))
		{
			return false;
		}
		identity = false;
	}
	*identity_out = identity;
	return true;
}

// One storage resource per distinct 4-word V# descriptor; assembled consumers
// materialize metadata by resource index, so the same V# loaded into different
// SGPRs shares one binding. A store or atomic through any consumer makes it writable.
static int ShaderAddAssembledStorageResource(ShaderStorageResources* resources, const std::array<uint32_t, 4>& words, int api_register,
                                             bool writes, bool typed)
{
	ShaderBufferResource resource {};
	for (int field = 0; field < 4; ++field)
	{
		resource.fields[field] = words[static_cast<size_t>(field)];
	}
	const auto access = typed ? ShaderStorageAccess::Typed : ShaderStorageAccess::Raw;
	for (int i = 0; i < resources->buffers_num; ++i)
	{
		if (ShaderStorageResourcesEqual(resources->buffers[i], resource))
		{
			if (writes)
			{
				resources->usages[i] = ShaderStorageUsage::ReadWrite;
			}
			if (resources->accesses[i] != access)
			{
				resources->accesses[i] = ShaderStorageAccess::Mixed;
			}
			return i;
		}
	}
	if (resources->buffers_num >= ShaderStorageResources::BUFFERS_MAX)
	{
		return -1;
	}
	const int index                   = resources->buffers_num++;
	resources->buffers[index]         = resource;
	resources->usages[index]          = writes ? ShaderStorageUsage::ReadWrite : ShaderStorageUsage::ReadOnly;
	resources->accesses[index]        = access;
	resources->sources[index]         = ShaderStorageBindingSource::DirectResource;
	resources->code_available[index]  = true;
	resources->exact_matches[index]   = true;
	resources->slots[index]           = api_register;
	resources->start_register[index]  = api_register;
	resources->extended[index]        = false;
	resources->dynamic_sload[index]   = true;
	// Every buffer consumer range-checks its V# in SPIR-V, so a descriptor with no
	// records binds the empty carrier instead of a guest range.
	resources->raw_vmem_oob_guarded[index] = true;
	return index;
}

// Binds the storage resource a consumer's V# words select and records that
// its V# registers take that resource's metadata right before it.
static void ShaderAddAssembledDescriptor(ShaderBindResources* bind, const ShaderInstruction& inst, const ShaderOperand& descriptor,
                                         const std::array<uint32_t, 4>& words, int user_data_register_base)
{
	const auto type   = inst.type;
	const bool writes = ShaderInstructionTypeStartsWith(type, "BufferStore") || ShaderInstructionTypeStartsWith(type, "TBufferStore") ||
	                    ShaderInstructionTypeStartsWith(type, "BufferAtomic");
	const bool typed  = ShaderInstructionTypeStartsWith(type, "TBuffer") ||
	                    ShaderInstructionTypeName(type).find("Format") != std::string_view::npos;
	const int  resource = ShaderAddAssembledStorageResource(&bind->storage_buffers, words,
	                                                        descriptor.register_id - user_data_register_base, writes, typed);
	if (resource < 0)
	{
		EXIT("assembled buffer descriptors exceed the storage binding capacity: pc=0x%08" PRIx32 " register=%d\n", inst.pc,
		     descriptor.register_id);
	}
	bind->assembled_descriptors.Add({inst.pc, descriptor.register_id, resource});
}

// A compiler can move a V# out of its user-data position or build several
// descriptors that share words (one at s1..s4 and one from s0 plus s2..s4).
// Such a descriptor is still known at draw time from the user data alone:
// each consumer gets the storage resource its words select, and the V#
// registers are written with that resource's metadata right before it.
void ShaderCollectAssembledBufferDescriptors(const ShaderCode& code, ShaderBindResources* bind, const HW::UserSgprInfo& user_sgpr,
                                             int user_sgpr_num, int user_data_register_base, const ShaderScalarFlow& scalar_flow,
                                             const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr);
	const auto& sources      = scalar_flow.entry_sources;
	const auto& instructions = code.GetInstructions();
	const ShaderInstructionIndices direct       = memo == nullptr ? ShaderIndexInstructions(code) : ShaderInstructionIndices {};
	const auto&                    indices      = memo != nullptr ? memo->InstructionIndices(code) : direct;
	std::optional<ShaderControlFlowGraph> cfg;
	const ShaderBindScalarScope           scope {code, memo, &cfg, sources, user_sgpr, user_sgpr_num, user_data_register_base};
	for (const uint32_t index: indices.buffer_accesses)
	{
		if (index >= sources.size())
		{
			break;
		}
		const auto& inst       = instructions.At(index);
		const auto* descriptor = ShaderVectorBufferDescriptor(inst);
		std::array<uint32_t, 4> words {};
		bool                    identity = false;
		// A statically bound V# register the program rebuilds from other words no longer holds that binding's
		// descriptor; only the user data at its own registers is that binding. User data no static binding
		// describes is bound here either way.
		if (descriptor == nullptr || !ShaderAssembledDescriptorWords(scope, index, *descriptor, &words, &identity) ||
		    (identity && ShaderStorageBufferStaticallyBound(bind->storage_buffers, descriptor->register_id - user_data_register_base)))
		{
			continue;
		}
		ShaderAddAssembledDescriptor(bind, inst, *descriptor, words, user_data_register_base);
	}
}

void ShaderCollectNestedCopiedBufferDescriptors(const ShaderCode& code, ShaderBindResources* bind, const HW::UserSgprInfo& user_sgpr,
                                                uint16_t srt_size_dw, int user_data_register_base, const ShaderScalarFlow& scalar_flow,
                                                const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(bind == nullptr);
	if (srt_size_dw < 2u)
	{
		return;
	}
	const auto  direct_nested = memo == nullptr ? ShaderFindNestedTableLoads(code) : std::vector<ShaderNestedTableLoad> {};
	const auto& nested        = memo != nullptr ? memo->NestedTableLoads(code) : direct_nested;
	const auto  tables = ShaderSnapshotNestedTables(code, nested, user_sgpr, srt_size_dw, user_data_register_base, scalar_flow, *bind, true);
	for (size_t n = 0; n < nested.size(); ++n)
	{
		for (const auto& buffer: nested[n].copied_buffers)
		{
			const auto& inst       = code.GetInstructions().At(buffer.consumer);
			const auto* descriptor = ShaderVectorBufferDescriptor(inst);
			if (tables[n].empty() || descriptor == nullptr ||
			    ShaderStorageBufferStaticallyBound(bind->storage_buffers, descriptor->register_id - user_data_register_base))
			{
				continue;
			}
			std::array<uint32_t, 4> words {};
			std::copy_n(tables[n].begin() + buffer.offset_dw, 4, words.begin());
			ShaderAddAssembledDescriptor(bind, inst, *descriptor, words, user_data_register_base);
		}
	}
}

// A V# register a bound descriptor names: the start register of a storage
// buffer (or, for scalar loads, of a proven-empty buffer).
static bool ShaderBufferRegisterNamesBinding(const ShaderBindResources& bind, const ShaderInstruction& inst,
                                             int user_data_register_base)
{
	if (ShaderInstructionIsScalarBufferLoad(inst))
	{
		const int reg = inst.src[0].register_id;
		for (int i = 0; i < bind.zero_sbuffer_resources.buffers_num; ++i)
		{
			if (bind.zero_sbuffer_resources.start_register[i] == reg) { return true; }
		}
		return ShaderStorageBufferResourceIsBound(bind, inst.src[0], user_data_register_base);
	}
	return ShaderStorageBufferResourceIsBound(bind, inst.src[1], user_data_register_base);
}

void ShaderCollectRedefinedBufferDescriptors(const ShaderCode& code, ShaderBindResources* bind, int user_data_register_base,
                                             const ShaderScalarFlow& scalar_flow, const ShaderCodeResourceMemo* memo,
                                             bool record_consumers)
{
	EXIT_IF(bind == nullptr);
	const auto& holding      = scalar_flow.holding_entry_value;
	const auto& instructions = code.GetInstructions();
	// An unresolved CFG reports no entry value anywhere and proves nothing.
	if (holding.empty() || holding.front().none())
	{
		return;
	}
	bind->descriptor_flow_proven = true;
	const ShaderInstructionIndices direct  = memo == nullptr ? ShaderIndexInstructions(code) : ShaderInstructionIndices {};
	const auto&                    indices = memo != nullptr ? memo->InstructionIndices(code) : direct;
	for (const uint32_t index: indices.buffer_accesses)
	{
		if (index >= holding.size())
		{
			break;
		}
		const auto& inst   = instructions.At(index);
		const bool  scalar = ShaderInstructionIsScalarBufferLoad(inst) && inst.src_num >= 1 &&
		                    inst.src[0].type == ShaderOperandType::Sgpr && inst.src[0].size == 4;
		const auto* vector = ShaderVectorBufferDescriptor(inst);
		if ((!scalar && vector == nullptr) || ShaderIsDynamicScalarStorageConsumer(*bind, inst) ||
		    ShaderIsDynamicVectorStorageConsumer(*bind, inst))
		{
			continue;
		}
		// The binding replaces the base dword with the descriptor slot; only a
		// base still holding it addresses the bound buffer.
		const int base = scalar ? inst.src[0].register_id : vector->register_id;
		if (base < 0 || base >= kShaderScalarLivenessSgprs)
		{
			continue;
		}
		if (!ShaderBufferRegisterNamesBinding(*bind, inst, user_data_register_base))
		{
			// A V# the program wrote on every path, over registers that name no binding, is a descriptor it built.
			if (record_consumers && !holding[index].test(static_cast<size_t>(base)) &&
			    (memo != nullptr ? memo->SgprWrittenOnEveryPath(code, index, base)
			                     : ShaderUniqueReachingSgprWrite(code, ShaderBuildControlFlowGraph(code), index, base) != UINT32_MAX))
			{
				bind->redefined_descriptor_consumers.Add(inst.pc);
			}
			continue;
		}
		if (!holding[index].test(static_cast<size_t>(base)) && record_consumers)
		{
			bind->redefined_descriptor_consumers.Add(inst.pc);
			continue;
		}
		if (!holding[index].test(static_cast<size_t>(base)))
		{
			// A slot-only consumer must never see the bound row, which may hold a
			// device address: a path that keeps it refuses the buffer instead.
			const bool written = memo != nullptr
			                         ? memo->SgprWrittenOnEveryPath(code, index, base)
			                         : ShaderUniqueReachingSgprWrite(code, ShaderBuildControlFlowGraph(code), index, base) != UINT32_MAX;
			const int  bound   = ShaderStorageBufferBoundIndex(*bind, scalar ? inst.src[0] : *vector, user_data_register_base);
			if (written)
			{
				bind->slot_only_consumers.Add(inst.pc);
			} else if (bound >= 0)
			{
				bind->storage_buffers.row_redefined[bound] = true;
			}
			continue;
		}
		// A read by address also takes words 1 (high address) and 2 (size) from the row.
		const int bound = ShaderStorageBufferBoundIndex(*bind, scalar ? inst.src[0] : *vector, user_data_register_base);
		if (bound >= 0 && (base + 2 >= kShaderScalarLivenessSgprs || !holding[index].test(static_cast<size_t>(base + 1)) ||
		                   !holding[index].test(static_cast<size_t>(base + 2))))
		{
			bind->storage_buffers.row_redefined[bound] = true;
		}
	}
}

bool ShaderIsDynamicScalarStorageConsumer(const ShaderBindResources& bind, const ShaderInstruction& inst)
{
	if (!ShaderInstructionIsScalarBufferLoad(inst) || inst.src_num == 0 || inst.src[0].type != ShaderOperandType::Sgpr ||
	    inst.src[0].size != 4)
	{
		return false;
	}
	for (uint32_t mapping = 0; mapping < bind.dynamic_sloads.records.Size(); ++mapping)
	{
		const auto& record = bind.dynamic_sloads.records.At(mapping);
		if (record.kind == ShaderDynamicSLoadResourceKind::StorageBuffer &&
		    record.destination_register == inst.src[0].register_id && inst.pc > record.instruction_pc &&
		    inst.pc <= record.last_consumer_pc)
		{
			return true;
		}
	}
	return false;
}

bool ShaderScalarBufferUsesRuntimeDescriptor(const ShaderBindResources& bind, const ShaderInstruction& inst, int user_data_register_base)
{
	if (!ShaderInstructionIsScalarBufferLoad(inst) || inst.src_num < 1 || inst.src[0].type != ShaderOperandType::Sgpr ||
	    inst.src[0].size != 4 || ShaderIsDynamicScalarStorageConsumer(bind, inst))
	{
		return false;
	}
	if (const auto* bindless = ShaderFindBindlessHeapLoad(bind, inst.pc); bindless != nullptr && bindless->skip_raw_load)
	{
		return false;
	}
	if (ShaderBufferConsumerRedefinesDescriptor(bind, inst))
	{
		return true;
	}
	if (ShaderStorageBufferResourceIsBound(bind, inst.src[0], user_data_register_base))
	{
		return false;
	}
	const int reg = inst.src[0].register_id;
	for (int i = 0; i < bind.zero_sbuffer_resources.buffers_num; ++i)
	{
		if (bind.zero_sbuffer_resources.start_register[i] == reg) { return false; }
	}
	return true;
}

bool ShaderStorageResourceHasDynamicSLoad(const ShaderBindResources& bind, int storage_index)
{
	for (uint32_t mapping = 0; mapping < bind.dynamic_sloads.records.Size(); ++mapping)
	{
		if (const auto& record = bind.dynamic_sloads.records.At(mapping);
		    record.kind == ShaderDynamicSLoadResourceKind::StorageBuffer && record.resource_index == storage_index)
		{
			return true;
		}
	}
	return false;
}

// Metadata-only V# entries are not physical resources. Pruning those before
// dynamic discovery preserves the fixed descriptor-table budget for proven
// S_LOAD consumers without relaxing any unknown or indirect descriptor use.
void ShaderPruneUnusedMetadataStorage(const ShaderCode& code, ShaderStorageResources* resources, int user_sgpr_num,
                                              int user_data_register_base, const ShaderCodeResourceMemo* memo)
{
	EXIT_IF(resources == nullptr);
	for (int index = 0; index < resources->buffers_num; ++index)
	{
		if (resources->sources[index] != ShaderStorageBindingSource::MetadataSharp)
		{
			continue;
		}
		const int binding_register = resources->extended[index]
		                                 ? ShaderGen5EudOffsetBase(user_sgpr_num) + (resources->start_register[index] - 16)
		                                 : resources->start_register[index];
		const auto exact = AnalyzeShaderStorageUse(code, binding_register + user_data_register_base, memo);
		ShaderStorageUseEvidence unbased {};
		if (user_data_register_base != 0)
		{
			unbased = AnalyzeShaderStorageUse(code, binding_register, memo);
		}
		resources->accesses[index] = ResolveShaderStorageAccessEvidence(true, resources->sources[index], exact.access, unbased.access,
		                                                                 exact.decoded_unknown, exact.indirect_descriptor_use)
		                                 .access;
	}
	ExcludeUnusedMetadataStorage(resources);
}

void ShaderAppendVertexStreamStorage(ShaderVertexInputInfo* info, bool streams_read)
{
	if (info == nullptr || !info->fetch_embedded || info->buffers_num <= 0)
	{
		return;
	}

	auto& storage = info->bind.storage_buffers;
	for (int i = 0; i < info->buffers_num; i++)
	{
		auto& stream = info->buffers[i];
		stream.storage_slot = -1;
		if (stream.addr == 0 || stream.stride == 0 || stream.num_records == 0)
		{
			continue;
		}
		bool already = false;
		for (int existing = 0; existing < storage.buffers_num; existing++)
		{
			// Reuse only a stream-style SSBO. Regular storage rewrites word0
			// to the slot index, so its vsharp base is no longer the guest V#.
			if (storage.buffers[existing].Base48() == stream.addr && storage.start_register[existing] < 0)
			{
				stream.storage_slot = existing;
				already             = true;
				break;
			}
		}
		if (already || storage.buffers_num >= ShaderStorageResources::BUFFERS_MAX)
		{
			continue;
		}

		const int index = storage.buffers_num;
		ShaderBufferResource resource {};
		resource.UpdateAddress48(stream.addr);
		resource.fields[1] = (resource.fields[1] & 0x0000ffffu) | (static_cast<uint32_t>(stream.stride & 0x3fffu) << 16u);
		resource.fields[2] = stream.num_records;

		storage.buffers[index]          = resource;
		storage.usages[index]           = ShaderStorageUsage::ReadOnly;
		storage.accesses[index]         = ShaderStorageAccess::Raw;
		storage.sources[index]          = ShaderStorageBindingSource::DirectResource;
		storage.raw_tbuffer_use[index]  = true;
		storage.slots[index]            = index;
		storage.start_register[index]   = -1;
		storage.unread_stream[index]    = !streams_read;
		storage.buffers_num++;
		stream.storage_slot = index;
	}
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
