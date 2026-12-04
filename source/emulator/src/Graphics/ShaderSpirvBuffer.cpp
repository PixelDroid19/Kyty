#include "ShaderSpirvInternal.h"

#include "ShaderSpirvEmitters.h"
#include "ShaderNativeWaveInternal.h"
#include "ShaderSpirvLds.h"
#include "ShaderSpirvTemplates.h"
#include "ShaderStorageAnalysis.h"
#include "ShaderLaneFlow.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/GdsRange.h"
#include "Emulator/Graphics/ShaderBufferFormat.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"
#include "Emulator/Graphics/ShaderComputeWaveAnalysis.h"
#include "Emulator/Graphics/ShaderComputeWaveLds.h"

#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {


static String8 GetBufferOffsetIntConstant(Spirv* spirv, ShaderOperand op)
{
	if (!operand_is_constant(op)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(op) condition ignored (continuing)\n"); }
	int value = 0;
	if (op.type == ShaderOperandType::IntegerInlineConstant)
	{
		value = op.constant.i;
	} else if (op.type == ShaderOperandType::LiteralConstant)
	{
		value = static_cast<int>(op.constant.u);
	} else if (op.type == ShaderOperandType::FloatInlineConstant)
	{
		// Rare: treat bit pattern as unsigned immediate.
		value = static_cast<int>(op.constant.u);
	} else
	{
		if (true) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: true condition ignored (continuing)\n"); }
	}
	String8 id = spirv->GetConstantInt(value);
	if (id == "unknown_int_constant") { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: id == unknown_int_constant condition ignored (continuing)\n"); }
	return id;
}

enum class BufferAddressRangeCheck
{
	None,
	// The V#'s OOB_SELECT bounds: out-of-range reads return zero and writes are dropped.
	GuestBounds,
};

static constexpr uint32_t SPIRV_SCOPE_DEVICE             = 1;
static constexpr uint32_t SPIRV_SCOPE_WORKGROUP          = 2;
static constexpr uint32_t SPIRV_ACQUIRE_RELEASE          = 0x8;
static constexpr uint32_t SPIRV_UNIFORM_MEMORY           = 0x40;
static constexpr uint32_t SPIRV_WORKGROUP_MEMORY         = 0x100;
static constexpr uint32_t SPIRV_IMAGE_MEMORY             = 0x800;
const uint32_t SPIRV_DEVICE_MEMORY_ACQ_REL    = SPIRV_ACQUIRE_RELEASE | SPIRV_UNIFORM_MEMORY;
const uint32_t SPIRV_WORKGROUP_MEMORY_ACQ_REL = SPIRV_ACQUIRE_RELEASE | SPIRV_WORKGROUP_MEMORY;
// Workgroup barrier that also orders the storage buffer and image writes the workgroup shares.
const uint32_t SPIRV_WORKGROUP_STORE_BARRIER_MEMORY =
    SPIRV_ACQUIRE_RELEASE | SPIRV_UNIFORM_MEMORY | SPIRV_WORKGROUP_MEMORY | SPIRV_IMAGE_MEMORY;

struct BufferAddressSetup
{
	String8 source;
	String8 access_enabled;
	String8 buffer_index;
	String8 byte_offset;
};

// True when the instruction's V# row holds a device address and the bytes it
// backs (ShaderStorageResources::by_address) instead of a binding slot.
static bool buffer_reads_by_address(const Spirv* spirv, const ShaderInstruction& inst, int resource_operand = 1)
{
	const auto* bind   = spirv->GetBindInfo();
	const auto* vertex = spirv->GetVsInputInfo();
	if (bind == nullptr || !bind->storage_address_used)
	{
		return false;
	}
	if (inst.src_num > resource_operand && inst.src[resource_operand].type == ShaderOperandType::Sgpr)
	{
		for (const auto& record: bind->dynamic_sloads.records)
		{
			if (record.kind == ShaderDynamicSLoadResourceKind::StorageBuffer &&
			    record.destination_register == inst.src[resource_operand].register_id && inst.pc > record.instruction_pc &&
			    inst.pc <= record.last_consumer_pc)
			{
				return record.resource_index >= 0 && record.resource_index < bind->storage_buffers.buffers_num &&
				       bind->storage_buffers.by_address[record.resource_index];
			}
		}
	}
	// A consumer whose register no longer holds the bound V# reads its own V#.
	if (ShaderBufferConsumerRedefinesDescriptor(*bind, inst) ||
	    std::find(bind->slot_only_consumers.begin(), bind->slot_only_consumers.end(), inst.pc) != bind->slot_only_consumers.end() ||
	    ShaderIsDynamicVectorStorageConsumer(*bind, inst) || ShaderIsDynamicScalarStorageConsumer(*bind, inst))
	{
		return false;
	}
	const int bound =
	    ShaderStorageBufferBoundIndex(*bind, inst.src[resource_operand], vertex != nullptr && vertex->gs_prolog ? 8 : 0);
	return bound >= 0 && bind->storage_buffers.by_address[bound];
}

// Materialize a descriptor-driven byte address into the legacy buffer helper
// scratch arguments. All MUBUF/MTBUF users share this so index/offset ordering
// and the Gen5 swizzle equation cannot drift between loads and stores.
static bool buffer_descriptor_is_runtime(const Spirv* spirv, const ShaderInstruction& inst);

static bool emit_buffer_address_setup(Spirv* spirv, const ShaderInstruction& inst, int instruction_index,
                                      uint32_t component_byte_offset, uint32_t access_size_bytes,
                                      BufferAddressRangeCheck range_check, BufferAddressSetup* setup,
                                      bool dynamic_format_width = false, bool resolve_streams = true)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(setup == nullptr);

	if (inst.src_num < 3 || inst.src[1].size < 4 || access_size_bytes == 0)
	{
		return false;
	}
	// Only the by-address raw load reads such a row; any other lowering would
	// index the slot array with a device address.
	if (resolve_streams && buffer_reads_by_address(spirv, inst))
	{
		EXIT("instruction %d (type %d) reads a V# row that holds a device address\n", instruction_index,
		     static_cast<int>(inst.type));
	}
	// Word 0 of a V# that no binding describes is a guest base, an out-of-range slot index; only the vertex
	// stream resolve below handles one.
	const auto* stream_input = spirv->GetVsInputInfo();
	if (!(resolve_streams && stream_input != nullptr && stream_input->fetch_embedded) && buffer_descriptor_is_runtime(spirv, inst))
	{
		return false;
	}

	const auto descriptor0 = operand_variable_to_str(inst.src[1], 0);
	const auto descriptor1 = operand_variable_to_str(inst.src[1], 1);
	const auto descriptor3 = operand_variable_to_str(inst.src[1], 3);
	if (descriptor0.type != SpirvType::Uint || descriptor1.type != SpirvType::Uint || descriptor3.type != SpirvType::Uint)
	{
		return false;
	}

	const auto tag = String8::FromPrintf("%u_%u", instruction_index, component_byte_offset);
	const auto make_name = [&tag](const char* prefix) { return String8::FromPrintf("%s_%s", prefix, tag.c_str()); };
	const auto make_id = [](const String8& name) { return String8::FromPrintf("%%%s", name.c_str()); };

	const auto descriptor2 = operand_variable_to_str(inst.src[1], 2);
	if (range_check == BufferAddressRangeCheck::GuestBounds && descriptor2.type != SpirvType::Uint)
	{
		return false;
	}

	String8 index_load;
	String8 index_id = "%uint_0";
	if (inst.buffer_idxen)
	{
		const auto index_name = make_name("buf_addr_index");
		// With IDXEN+OFFEN, VADDR is [element index, byte offset].
		const int  index_part = inst.buffer_offen ? 0 : -1;
		if (!operand_load_uint(spirv, inst.src[0], index_name, tag, &index_load, index_part))
		{
			return false;
		}
		index_id = make_id(index_name);
	}

	String8 vector_offset_load;
	String8 vector_offset_id;
	if (inst.buffer_offen)
	{
		const auto offset_name = make_name("buf_addr_voffset");
		const int  offset_part = inst.buffer_idxen ? 1 : 0;
		if (!operand_load_uint(spirv, inst.src[0], offset_name, tag, &vector_offset_load, offset_part))
		{
			return false;
		}
		vector_offset_id = make_id(offset_name);
	}

	const auto scalar_offset_name = make_name("buf_addr_soffset");
	String8    scalar_offset_load;
	if (!operand_load_uint(spirv, inst.src[2], scalar_offset_name, tag, &scalar_offset_load))
	{
		return false;
	}

	const auto immediate_id = spirv->GetConstantUint(inst.buffer_imm_offset);
	if (immediate_id == "unknown_uint_constant")
	{
		return false;
	}
	String8 offset_setup;
	String8 offset_id = make_id(immediate_id);
	if (component_byte_offset != 0)
	{
		const auto component_name = make_name("buf_addr_imm");
		const auto component_id   = spirv->GetConstantUint(component_byte_offset);
		if (component_id == "unknown_uint_constant")
		{
			return false;
		}
		offset_setup += String8("%<name> = OpIAdd %uint <offset> <component>\n")
		                    .ReplaceStr("<name>", component_name)
		                    .ReplaceStr("<offset>", offset_id)
		                    .ReplaceStr("<component>", make_id(component_id));
		offset_id = make_id(component_name);
	}
	if (inst.buffer_offen)
	{
		const auto offset_name = make_name("buf_addr_offset");
		offset_setup += String8("%<name> = OpIAdd %uint <offset> <voffset>\n")
		                    .ReplaceStr("<name>", offset_name)
		                    .ReplaceStr("<offset>", offset_id)
		                    .ReplaceStr("<voffset>", vector_offset_id);
		offset_id = make_id(offset_name);
	}

	// Only a V# the host rewrote to a bound slot carries in word 1's address bits the bytes its binding
	// starts below the guest base. A live V# keeps the guest base there, and a by-address row the
	// device address: neither may move the offset.
	String8    slot_sub_offset;
	const auto field_mask = spirv->GetConstantUint(0xffff0000u);
	if (field_mask == "unknown_uint_constant")
	{
		return false;
	}
	const auto* slot_bind = spirv->GetBindInfo();
	if (slot_bind != nullptr && slot_bind->storage_buffers.buffers_num > 0 && !buffer_reads_by_address(spirv, inst))
	{
		const auto bound_id = spirv->GetConstantUint(static_cast<uint32_t>(slot_bind->storage_buffers.buffers_num));
		if (bound_id == "unknown_uint_constant")
		{
			return false;
		}
		slot_sub_offset = String8(R"(
        %buf_addr_bound_slot_<tag> = OpULessThan %bool %buf_addr_desc0_<tag> %<bound>
        %buf_addr_desc1_fields_<tag> = OpBitwiseAnd %uint %buf_addr_desc1_<tag> %<field_mask>
        %buf_addr_desc1_sub_<tag> = OpSelect %uint %buf_addr_bound_slot_<tag> %buf_addr_desc1_<tag> %buf_addr_desc1_fields_<tag>
)")
		                      .ReplaceStr("<tag>", tag)
		                      .ReplaceStr("<bound>", bound_id)
		                      .ReplaceStr("<field_mask>", field_mask);
	} else
	{
		slot_sub_offset = String8("        %buf_addr_desc1_sub_<tag> = OpBitwiseAnd %uint %buf_addr_desc1_<tag> %<field_mask>\n")
		                      .ReplaceStr("<tag>", tag)
		                      .ReplaceStr("<field_mask>", field_mask);
	}

	String8 range_guard;
	setup->access_enabled = "";
	if (range_check == BufferAddressRangeCheck::GuestBounds)
	{
		const auto access_size_id = spirv->GetConstantUint(access_size_bytes);
		const auto select_shift   = spirv->GetConstantUint(28);
		if (access_size_id == "unknown_uint_constant" || select_shift == "unknown_uint_constant")
		{
			return false;
		}
		setup->access_enabled = make_id(make_name("buf_addr_access_enabled"));
		// RDNA2 ISA table 35, OOB_SELECT in word 3 bits 28-29: 0 index >= NUM_RECORDS or offset >= stride,
		// 1 index >= NUM_RECORDS, 2 NUM_RECORDS == 0, 3 index >= NUM_RECORDS or offset + payload > stride
		// when swizzled, else the byte range past NUM_RECORDS less the scalar offset. The index includes
		// ADD_TID like the address does; the offset excludes the scalar offset.
		range_guard = String8(R"(
        %buf_addr_desc2_<tag> = OpLoad %uint %<desc2>
        %buf_addr_oob_sh_<tag> = OpShiftRightLogical %uint %buf_addr_desc3_<tag> %<shift28>
        %buf_addr_oob_sel_<tag> = OpBitwiseAnd %uint %buf_addr_oob_sh_<tag> %uint_3
        %buf_addr_chk_stride_sh_<tag> = OpShiftRightLogical %uint %buf_addr_desc1_<tag> %uint_16
        %buf_addr_chk_stride_<tag> = OpBitwiseAnd %uint %buf_addr_chk_stride_sh_<tag> %uint_0x00003fff
        %buf_addr_chk_tid_f_<tag> = OpBitwiseAnd %uint %buf_addr_desc3_<tag> %uint_0x00800000
        %buf_addr_chk_tid_<tag> = OpINotEqual %bool %buf_addr_chk_tid_f_<tag> %uint_0
        %buf_addr_chk_lane_<tag> = OpLoad %uint %gl_SubgroupInvocationID
        %buf_addr_chk_lane_m_<tag> = OpBitwiseAnd %uint %buf_addr_chk_lane_<tag> %uint_63
        %buf_addr_chk_index_tid_<tag> = OpIAdd %uint <index> %buf_addr_chk_lane_m_<tag>
        %buf_addr_chk_index_<tag> = OpSelect %uint %buf_addr_chk_tid_<tag> %buf_addr_chk_index_tid_<tag> <index>
        %buf_addr_index_out_<tag> = OpUGreaterThanEqual %bool %buf_addr_chk_index_<tag> %buf_addr_desc2_<tag>
        %buf_addr_offset_out_<tag> = OpUGreaterThanEqual %bool <offset> %buf_addr_chk_stride_<tag>
        %buf_addr_out0_<tag> = OpLogicalOr %bool %buf_addr_index_out_<tag> %buf_addr_offset_out_<tag>
        %buf_addr_out2_<tag> = OpIEqual %bool %buf_addr_desc2_<tag> %uint_0
        %buf_addr_end_<tag> = OpIAdd %uint <offset> %<size>
        %buf_addr_past_stride_<tag> = OpUGreaterThan %bool %buf_addr_end_<tag> %buf_addr_chk_stride_<tag>
        %buf_addr_out3_swz_<tag> = OpLogicalOr %bool %buf_addr_index_out_<tag> %buf_addr_past_stride_<tag>
        %buf_addr_lin_i_<tag> = OpIMul %uint %buf_addr_chk_index_<tag> %buf_addr_chk_stride_<tag>
        %buf_addr_lin_<tag> = OpIAdd %uint %buf_addr_lin_i_<tag> <offset>
        %buf_addr_lin_end_<tag> = OpIAdd %uint %buf_addr_lin_<tag> %<size>
        %buf_addr_lin_wrap_<tag> = OpULessThan %bool %buf_addr_lin_end_<tag> %buf_addr_lin_<tag>
        %buf_addr_soff_out_<tag> = OpUGreaterThan %bool <soffset> %buf_addr_desc2_<tag>
        %buf_addr_room_<tag> = OpISub %uint %buf_addr_desc2_<tag> <soffset>
        %buf_addr_past_room_<tag> = OpUGreaterThan %bool %buf_addr_lin_end_<tag> %buf_addr_room_<tag>
        %buf_addr_out3_raw_a_<tag> = OpLogicalOr %bool %buf_addr_soff_out_<tag> %buf_addr_past_room_<tag>
        %buf_addr_out3_raw_<tag> = OpLogicalOr %bool %buf_addr_out3_raw_a_<tag> %buf_addr_lin_wrap_<tag>
        %buf_addr_swz_f_<tag> = OpBitwiseAnd %uint %buf_addr_desc1_<tag> %uint_0x80000000
        %buf_addr_swz_on_<tag> = OpINotEqual %bool %buf_addr_swz_f_<tag> %uint_0
        %buf_addr_stride_nz_<tag> = OpINotEqual %bool %buf_addr_chk_stride_<tag> %uint_0
        %buf_addr_swz_<tag> = OpLogicalAnd %bool %buf_addr_swz_on_<tag> %buf_addr_stride_nz_<tag>
        %buf_addr_out3_<tag> = OpSelect %bool %buf_addr_swz_<tag> %buf_addr_out3_swz_<tag> %buf_addr_out3_raw_<tag>
        %buf_addr_sel0_<tag> = OpIEqual %bool %buf_addr_oob_sel_<tag> %uint_0
        %buf_addr_sel1_<tag> = OpIEqual %bool %buf_addr_oob_sel_<tag> %uint_1
        %buf_addr_sel2_<tag> = OpIEqual %bool %buf_addr_oob_sel_<tag> %uint_2
        %buf_addr_out23_<tag> = OpSelect %bool %buf_addr_sel2_<tag> %buf_addr_out2_<tag> %buf_addr_out3_<tag>
        %buf_addr_out123_<tag> = OpSelect %bool %buf_addr_sel1_<tag> %buf_addr_index_out_<tag> %buf_addr_out23_<tag>
        %buf_addr_out_<tag> = OpSelect %bool %buf_addr_sel0_<tag> %buf_addr_out0_<tag> %buf_addr_out123_<tag>
        %buf_addr_access_enabled_<tag> = OpLogicalNot %bool %buf_addr_out_<tag>
)")
		                  .ReplaceStr("<tag>", tag)
		                  .ReplaceStr("<desc2>", descriptor2.value)
		                  .ReplaceStr("<shift28>", select_shift)
		                  .ReplaceStr("<size>", access_size_id)
		                  .ReplaceStr("<index>", index_id)
		                  .ReplaceStr("<offset>", offset_id)
		                  .ReplaceStr("<soffset>", make_id(scalar_offset_name));
	}

	// desc0 is a rewritten slot only when it is strictly less than the bound
	// SSBO count. A live V# keeps the 48-bit guest base in that word; using
	// it as buf[i] is an OOB index and loses the device. Start from the slot
	// path or zero, overlay a stream span, then clamp again.
	String8     live_resolve;
	String8     live_access_guard;
	String8     access_size_setup;
	String8     resolver_probe;
	String8     resolved_access_width = spirv->GetConstantUint(access_size_bytes);
	String8     addr_value = String8::FromPrintf("%%buf_addr_%s", tag.c_str());
	String8     slot_value = String8::FromPrintf("%%buf_addr_desc0_%s", tag.c_str());
	const auto* vs_input   = spirv->GetVsInputInfo();
	const auto* bind_info  = spirv->GetBindInfo();
	if (resolve_streams && vs_input != nullptr && vs_input->fetch_embedded && bind_info != nullptr &&
	    bind_info->storage_buffers.buffers_num > 0)
	{
		const auto bound_id = spirv->GetConstantUint(static_cast<uint32_t>(bind_info->storage_buffers.buffers_num));
		const auto access_size_id = spirv->GetConstantUint(access_size_bytes);
		if (bound_id != "unknown_uint_constant" && access_size_id != "unknown_uint_constant")
		{
			String8 access_size_value = access_size_id;
			if (dynamic_format_width)
			{
				// BUFFER_LOAD_FORMAT reads one element of the V#'s format; a
				// format that does not decode keeps the instruction's width.
				access_size_setup = String8(R"(
		%buf_addr_format_u_<tag> = OpShiftRightLogical %uint %buf_addr_desc3_<tag> %uint_12
		%buf_addr_format_<tag> = OpBitwiseAnd %uint %buf_addr_format_u_<tag> %uint_127
		%buf_addr_format_bytes_<tag> = OpFunctionCall %uint %gen5_buffer_format_bytes %buf_addr_format_<tag>
		%buf_addr_format_known_<tag> = OpINotEqual %bool %buf_addr_format_bytes_<tag> %uint_0
		%buf_addr_access_size_<tag> = OpSelect %uint %buf_addr_format_known_<tag> %buf_addr_format_bytes_<tag> %<instruction_size>
)")
				                        .ReplaceStr("<tag>", tag)
				                        .ReplaceStr("<instruction_size>", access_size_id);
				access_size_value     = String8::FromPrintf("buf_addr_access_size_%s", tag.c_str());
				resolved_access_width = access_size_value;
			}
			const char* vsharp_ptr = bind_info->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint";
			live_resolve           = String8(R"(
        %buf_addr_is_slot_<tag> = OpULessThan %bool %buf_addr_desc0_<tag> %<bound>
        %buf_addr_slot_0_<tag> = OpSelect %uint %buf_addr_is_slot_<tag> %buf_addr_desc0_<tag> %uint_0
        %buf_addr_off_0_<tag> = OpSelect %uint %buf_addr_is_slot_<tag> %buf_addr_<tag> %uint_0
)")
			                  .ReplaceStr("<tag>", tag)
			                  .ReplaceStr("<bound>", bound_id);
				String8 slot_name = String8::FromPrintf("buf_addr_slot_0_%s", tag.c_str());
				String8 off_name  = String8::FromPrintf("buf_addr_off_0_%s", tag.c_str());
				String8 valid_name = String8::FromPrintf("buf_addr_is_slot_%s", tag.c_str());
				int     span_i    = 0;
			for (int i = 0; i < vs_input->buffers_num; i++)
			{
				const auto& stream = vs_input->buffers[i];
				if (stream.storage_slot < 0)
				{
					continue;
				}
				const auto slot_const = spirv->GetConstantInt(stream.storage_slot);
				const auto slot_u     = spirv->GetConstantUint(static_cast<uint32_t>(stream.storage_slot));
				if (slot_const == "unknown_int_constant" || slot_u == "unknown_uint_constant")
				{
					continue;
				}
					const auto next_slot = String8::FromPrintf("buf_addr_slot_%d_%s", span_i + 1, tag.c_str());
					const auto next_off  = String8::FromPrintf("buf_addr_off_%d_%s", span_i + 1, tag.c_str());
					const auto span = String8::FromPrintf("%d", span_i);
				live_resolve += String8(R"(
        %buf_addr_bptr_<tag>_<span> = OpAccessChain %<vsharp_ptr> %vsharp %int_0 %<slot_idx> %int_0
        %buf_addr_base_<tag>_<span> = OpLoad %uint %buf_addr_bptr_<tag>_<span>
        %buf_addr_sptr_<tag>_<span> = OpAccessChain %<vsharp_ptr> %vsharp %int_0 %<slot_idx> %int_1
        %buf_addr_w1_<tag>_<span> = OpLoad %uint %buf_addr_sptr_<tag>_<span>
        %buf_addr_sh_<tag>_<span> = OpShiftRightLogical %uint %buf_addr_w1_<tag>_<span> %uint_16
        %buf_addr_stride_<tag>_<span> = OpBitwiseAnd %uint %buf_addr_sh_<tag>_<span> %uint_0x00003fff
        %buf_addr_rptr_<tag>_<span> = OpAccessChain %<vsharp_ptr> %vsharp %int_0 %<slot_idx> %int_2
        %buf_addr_recs_<tag>_<span> = OpLoad %uint %buf_addr_rptr_<tag>_<span>
        %buf_addr_bytes_<tag>_<span> = OpIMul %uint %buf_addr_stride_<tag>_<span> %buf_addr_recs_<tag>_<span>
        %buf_addr_rel_<tag>_<span> = OpISub %uint %buf_addr_desc0_<tag> %buf_addr_base_<tag>_<span>
        %buf_addr_sum_<tag>_<span> = OpIAdd %uint %buf_addr_rel_<tag>_<span> %buf_addr_<tag>
		%buf_addr_bytes_enough_<tag>_<span> = OpUGreaterThanEqual %bool %buf_addr_bytes_<tag>_<span> %<access_size>
		%buf_addr_last_<tag>_<span> = OpISub %uint %buf_addr_bytes_<tag>_<span> %<access_size>
		%buf_addr_fits_<tag>_<span> = OpULessThanEqual %bool %buf_addr_sum_<tag>_<span> %buf_addr_last_<tag>_<span>
		%buf_addr_in_<tag>_<span> = OpLogicalAnd %bool %buf_addr_bytes_enough_<tag>_<span> %buf_addr_fits_<tag>_<span>
		%buf_addr_no_wrap_<tag>_<span> = OpUGreaterThanEqual %bool %buf_addr_sum_<tag>_<span> %buf_addr_rel_<tag>_<span>
        %buf_addr_ge_<tag>_<span> = OpUGreaterThanEqual %bool %buf_addr_desc0_<tag> %buf_addr_base_<tag>_<span>
        %buf_addr_hi_<tag>_<span> = OpBitwiseAnd %uint %buf_addr_desc1_<tag> %uint_0x0000ffff
        %buf_addr_vhi_<tag>_<span> = OpBitwiseAnd %uint %buf_addr_w1_<tag>_<span> %uint_0x0000ffff
		%buf_addr_same_hi_<tag>_<span> = OpIEqual %bool %buf_addr_hi_<tag>_<span> %buf_addr_vhi_<tag>_<span>
		%buf_addr_same_page_forward_<tag>_<span> = OpLogicalAnd %bool %buf_addr_same_hi_<tag>_<span> %buf_addr_ge_<tag>_<span>
		%buf_addr_next_vhi_<tag>_<span> = OpIAdd %uint %buf_addr_vhi_<tag>_<span> %uint_1
		%buf_addr_vhi_can_advance_<tag>_<span> = OpULessThan %bool %buf_addr_vhi_<tag>_<span> %uint_0x0000ffff
		%buf_addr_next_hi_match_<tag>_<span> = OpIEqual %bool %buf_addr_hi_<tag>_<span> %buf_addr_next_vhi_<tag>_<span>
		%buf_addr_next_hi_valid_<tag>_<span> = OpLogicalAnd %bool %buf_addr_vhi_can_advance_<tag>_<span> %buf_addr_next_hi_match_<tag>_<span>
		%buf_addr_low_wrapped_<tag>_<span> = OpULessThan %bool %buf_addr_desc0_<tag> %buf_addr_base_<tag>_<span>
		%buf_addr_next_page_forward_<tag>_<span> = OpLogicalAnd %bool %buf_addr_next_hi_valid_<tag>_<span> %buf_addr_low_wrapped_<tag>_<span>
		%buf_addr_contiguous_<tag>_<span> = OpLogicalOr %bool %buf_addr_same_page_forward_<tag>_<span> %buf_addr_next_page_forward_<tag>_<span>
		%buf_addr_range_<tag>_<span> = OpLogicalAnd %bool %buf_addr_in_<tag>_<span> %buf_addr_no_wrap_<tag>_<span>
		%buf_addr_live_<tag>_<span> = OpLogicalAnd %bool %buf_addr_range_<tag>_<span> %buf_addr_contiguous_<tag>_<span>
	        %<next_slot> = OpSelect %uint %buf_addr_live_<tag>_<span> %<slot_u> %<prev_slot>
	        %<next_off> = OpSelect %uint %buf_addr_live_<tag>_<span> %buf_addr_sum_<tag>_<span> %<prev_off>
			%<next_valid> = OpLogicalOr %bool %<prev_valid> %buf_addr_live_<tag>_<span>
)")
				                    .ReplaceStr("<tag>", tag)
				                    .ReplaceStr("<span>", span)
				                    .ReplaceStr("<vsharp_ptr>", vsharp_ptr)
				                    .ReplaceStr("<slot_idx>", slot_const)
				                    .ReplaceStr("<slot_u>", slot_u)
				                    .ReplaceStr("<access_size>", access_size_value)
					                    .ReplaceStr("<next_slot>", next_slot)
					                    .ReplaceStr("<next_off>", next_off)
					                    .ReplaceStr("<next_valid>", String8::FromPrintf("buf_addr_valid_%d_%s", span_i + 1, tag.c_str()))
					                    .ReplaceStr("<prev_slot>", slot_name)
					                    .ReplaceStr("<prev_off>", off_name)
					                    .ReplaceStr("<prev_valid>", valid_name);
					slot_name = next_slot;
					off_name  = next_off;
					valid_name = String8::FromPrintf("buf_addr_valid_%d_%s", span_i + 1, tag.c_str());
				++span_i;
			}
			live_resolve += String8(R"(
		%buf_addr_clamp_<tag> = OpULessThan %bool %<prev_slot> %<bound>
			%buf_addr_valid_c_<tag> = OpLogicalAnd %bool %<prev_valid> %buf_addr_clamp_<tag>
			%buf_addr_slot_c_<tag> = OpSelect %uint %buf_addr_valid_c_<tag> %<prev_slot> %uint_0
			%buf_addr_off_c_<tag> = OpSelect %uint %buf_addr_valid_c_<tag> %<prev_off> %uint_0
)")
			                    .ReplaceStr("<tag>", tag)
			                    .ReplaceStr("<bound>", bound_id)
					                    .ReplaceStr("<prev_slot>", slot_name)
					                    .ReplaceStr("<prev_off>", off_name)
					                    .ReplaceStr("<prev_valid>", valid_name);
				addr_value = String8::FromPrintf("%%buf_addr_off_c_%s", tag.c_str());
				slot_value = String8::FromPrintf("%%buf_addr_slot_c_%s", tag.c_str());
			const auto live_valid = String8::FromPrintf("%%buf_addr_valid_c_%s", tag.c_str());
			if (setup->access_enabled.IsEmpty())
			{
				setup->access_enabled = live_valid;
			} else
			{
				const auto final_name = make_name("buf_addr_access_final");
				live_access_guard = String8("        %<final> = OpLogicalAnd %bool <range_valid> <live_valid>\n")
				                        .ReplaceStr("<final>", final_name)
				                        .ReplaceStr("<range_valid>", setup->access_enabled)
				                        .ReplaceStr("<live_valid>", live_valid);
				setup->access_enabled = make_id(final_name);
			}
		}
	}
	if (spirv->UsesVertexClipProbe() && !setup->access_enabled.IsEmpty())
	{
		const auto instruction_pc = spirv->GetConstantUint(inst.pc);
		if (instruction_pc == "unknown_uint_constant" || resolved_access_width == "unknown_uint_constant")
		{
			return false;
		}
		resolver_probe = String8(R"(
%vertex_resolver_claim_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_22
%vertex_resolver_claim_prior_<tag> = OpAtomicCompareExchange %uint %vertex_resolver_claim_ptr_<tag> %uint_1 %uint_72 %uint_0 %uint_1 %uint_0
%vertex_resolver_claim_won_<tag> = OpIEqual %bool %vertex_resolver_claim_prior_<tag> %uint_0
               OpSelectionMerge %vertex_resolver_claim_merge_<tag> None
               OpBranchConditional %vertex_resolver_claim_won_<tag> %vertex_resolver_claim_store_<tag> %vertex_resolver_claim_merge_<tag>
%vertex_resolver_claim_store_<tag> = OpLabel
%vertex_resolver_pc_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_23
               OpStore %vertex_resolver_pc_ptr_<tag> %<instruction_pc>
%vertex_resolver_width_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_24
               OpStore %vertex_resolver_width_ptr_<tag> %<access_width>
%vertex_resolver_desc0_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_25
               OpStore %vertex_resolver_desc0_ptr_<tag> %buf_addr_desc0_<tag>
%vertex_resolver_desc1_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_26
               OpStore %vertex_resolver_desc1_ptr_<tag> %buf_addr_desc1_<tag>
%vertex_resolver_raw_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_27
               OpStore %vertex_resolver_raw_ptr_<tag> %buf_addr_<tag>
%vertex_resolver_valid_u_<tag> = OpSelect %uint <final_valid> %uint_1 %uint_0
%vertex_resolver_valid_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_28
               OpStore %vertex_resolver_valid_ptr_<tag> %vertex_resolver_valid_u_<tag>
%vertex_resolver_slot_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_29
               OpStore %vertex_resolver_slot_ptr_<tag> <final_slot>
%vertex_resolver_offset_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %vertex_clip_probe %int_30
               OpStore %vertex_resolver_offset_ptr_<tag> <final_offset>
               OpBranch %vertex_resolver_claim_merge_<tag>
%vertex_resolver_claim_merge_<tag> = OpLabel
)")
		                     .ReplaceStr("<tag>", tag)
		                     .ReplaceStr("<instruction_pc>", instruction_pc)
		                     .ReplaceStr("<access_width>", resolved_access_width)
		                     .ReplaceStr("<final_valid>", setup->access_enabled)
		                     .ReplaceStr("<final_slot>", slot_value)
		                     .ReplaceStr("<final_offset>", addr_value);
	}

	static const char* text = R"(
        %buf_addr_desc0_<tag> = OpLoad %uint %<desc0>
        %buf_addr_desc1_<tag> = OpLoad %uint %<desc1>
        %buf_addr_desc3_<tag> = OpLoad %uint %<desc3>
<slot_sub_offset>
<range_guard>
        %buf_addr_<tag> = OpFunctionCall %uint %buffer_raw_address <index_value> <offset_value> <soffset_value> %buf_addr_desc1_sub_<tag> %buf_addr_desc3_<tag>
<access_size_setup>
<live_resolve>
<live_access_guard>
<resolver_probe>
        %buf_addr_i_<tag> = OpBitcast %int <addr_value>
        %buf_addr_buffer_i_<tag> = OpBitcast %int <slot_value>
               OpStore %temp_int_1 %int_0
               OpStore %temp_int_2 %buf_addr_i_<tag>
               OpStore %temp_int_3 %int_0
               OpStore %temp_int_4 %buf_addr_buffer_i_<tag>
)";

	setup->source = index_load;
	if (!setup->source.IsEmpty())
	{
		setup->source += '\n';
	}
	setup->source += vector_offset_load;
	if (!setup->source.IsEmpty() && !scalar_offset_load.IsEmpty())
	{
		setup->source += '\n';
	}
	setup->source += scalar_offset_load;
	if (!setup->source.IsEmpty() && !offset_setup.IsEmpty())
	{
		setup->source += '\n';
	}
	setup->source += offset_setup;
	if (!setup->source.IsEmpty())
	{
		setup->source += '\n';
	}
	setup->source += String8(text)
	                     .ReplaceStr("<tag>", tag)
	                     .ReplaceStr("<desc0>", descriptor0.value)
	                     .ReplaceStr("<desc1>", descriptor1.value)
	                     .ReplaceStr("<desc3>", descriptor3.value)
	                     .ReplaceStr("<slot_sub_offset>", slot_sub_offset)
	                     .ReplaceStr("<range_guard>", range_guard)
	                     .ReplaceStr("<access_size_setup>", access_size_setup)
	                     .ReplaceStr("<live_resolve>", live_resolve)
	                     .ReplaceStr("<live_access_guard>", live_access_guard)
	                     .ReplaceStr("<resolver_probe>", resolver_probe)
	                     .ReplaceStr("<addr_value>", addr_value)
	                     .ReplaceStr("<slot_value>", slot_value)
	                     .ReplaceStr("<index_value>", index_id)
	                     .ReplaceStr("<offset_value>", offset_id)
	                     .ReplaceStr("<soffset_value>", make_id(scalar_offset_name));
	setup->buffer_index = slot_value;
	setup->byte_offset  = addr_value;

	return true;
}

// Loads `dwords` words at the device address `base` (ulong) plus the dword
// aligned byte offset `off` (uint) into the instruction's destination. `bytes`
// (uint, V# word 2 of a by-address row) is how many bytes back the address; a
// word not wholly inside them reads zero, as a robust slot access would.
static bool emit_address_words(Spirv* spirv, const ShaderInstruction& inst, const String8& tag, const String8& base,
                               const String8& off, const String8& bytes, uint32_t dwords, SpirvType type, String8* body)
{
	const auto all  = spirv->GetConstantUint(dwords * 4u);
	const auto zero = type == SpirvType::Float ? spirv->GetConstantFloat(0.0f) : spirv->GetConstantUint(0u);
	const auto u0   = spirv->GetConstantUint(0u);
	const auto u1   = spirv->GetConstantUint(1u);
	const auto u2   = spirv->GetConstantUint(2u);
	const auto u4   = spirv->GetConstantUint(4u);
	const auto u8   = spirv->GetConstantUint(8u);
	const auto u12  = spirv->GetConstantUint(12u);
	if (dwords == 0u || dwords > 16u || all == "unknown_uint_constant" || zero == "unknown_float_constant" ||
	    zero == "unknown_uint_constant" || u0 == "unknown_uint_constant" || u1 == "unknown_uint_constant" ||
	    u2 == "unknown_uint_constant" || u4 == "unknown_uint_constant" || u8 == "unknown_uint_constant" ||
	    u12 == "unknown_uint_constant")
	{
		return false;
	}
	const char* value_type = type == SpirvType::Float ? "float" : "uint";
	const auto  t          = tag.c_str();
	SpirvValue  dsts[16];
	for (uint32_t word = 0; word < dwords; word++)
	{
		dsts[word] = operand_variable_to_str(inst.dst, static_cast<int>(word));
		if (dsts[word].type != type)
		{
			return false;
		}
	}
	*body += String8(R"(
%<t>_off64 = OpUConvert %ulong <off>
%<t>_addr = OpIAdd %ulong <base> %<t>_off64
%<t>_room = OpUGreaterThanEqual %bool <bytes> %<all>
%<t>_last = OpISub %uint <bytes> %<all>
%<t>_fits = OpULessThanEqual %bool <off> %<t>_last
%<t>_in = OpLogicalAnd %bool %<t>_room %<t>_fits
OpSelectionMerge %<t>_merge None
OpBranchConditional %<t>_in %<t>_whole %<t>_part
%<t>_whole = OpLabel
)")
	             .ReplaceStr("<t>", tag)
	             .ReplaceStr("<base>", base)
	             .ReplaceStr("<off>", off)
	             .ReplaceStr("<bytes>", bytes)
	             .ReplaceStr("<all>", all);
	for (uint32_t word = 0; word < dwords; word++)
	{
		*body += String8(R"(%<t>_a<w> = OpIAdd %ulong %<t>_addr %gda_u64_<bytes>
%<t>_p<w> = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_a<w>
%<t>_w<w> = OpLoad %uint %<t>_p<w> Aligned 4
%<t>_v<w> = OpBitcast %<type> %<t>_w<w>
OpStore %<dst> %<t>_v<w>
)")
		             .ReplaceStr("<t>", tag)
		             .ReplaceStr("<w>", String8::FromPrintf("%u", word))
		             .ReplaceStr("<bytes>", String8::FromPrintf("%u", word * 4u))
		             .ReplaceStr("<type>", value_type)
		             .ReplaceStr("<dst>", dsts[word].value);
	}
	String8 part;
	for (uint32_t word = 0; word < dwords; word++)
	{
		part += String8::FromPrintf("OpStore %%%s %%%s\n", dsts[word].value.c_str(), zero.c_str());
	}
	if (dwords >= 2u && dwords <= 4u)
	{
		// In the partial branch at most dwords - 1 leading words fit (4 <= bytes - off < dwords * 4).
		// Emit a straight-line cascade instead of a loop so drivers avoid loop setup and extra spills.
		String8 tail;
		if (dwords == 3u)
		{
			tail = String8(R"(%<t>_prem = OpISub %uint <bytes> <off>
%<t>_pin1 = OpUGreaterThanEqual %bool %<t>_prem %<u8>
OpSelectionMerge %<t>_pm1 None
OpBranchConditional %<t>_pin1 %<t>_pl1 %<t>_pm1
%<t>_pl1 = OpLabel
%<t>_pa1 = OpIAdd %ulong %<t>_addr %gda_u64_4
%<t>_pp1 = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_pa1
%<t>_pw1 = OpLoad %uint %<t>_pp1 Aligned 4
%<t>_pv1 = OpBitcast %<type> %<t>_pw1
OpStore %<dst1> %<t>_pv1
OpBranch %<t>_pm1
%<t>_pm1 = OpLabel
)")
			           .ReplaceStr("<t>", tag)
			           .ReplaceStr("<bytes>", bytes)
			           .ReplaceStr("<off>", off)
			           .ReplaceStr("<u8>", u8)
			           .ReplaceStr("<type>", value_type)
			           .ReplaceStr("<dst1>", dsts[1].value);
		} else if (dwords == 4u)
		{
			tail = String8(R"(%<t>_prem = OpISub %uint <bytes> <off>
%<t>_pin1 = OpUGreaterThanEqual %bool %<t>_prem %<u8>
OpSelectionMerge %<t>_pm1 None
OpBranchConditional %<t>_pin1 %<t>_pl1 %<t>_pm1
%<t>_pl1 = OpLabel
%<t>_pa1 = OpIAdd %ulong %<t>_addr %gda_u64_4
%<t>_pp1 = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_pa1
%<t>_pw1 = OpLoad %uint %<t>_pp1 Aligned 4
%<t>_pv1 = OpBitcast %<type> %<t>_pw1
OpStore %<dst1> %<t>_pv1
%<t>_pin2 = OpUGreaterThanEqual %bool %<t>_prem %<u12>
OpSelectionMerge %<t>_pm2 None
OpBranchConditional %<t>_pin2 %<t>_pl2 %<t>_pm2
%<t>_pl2 = OpLabel
%<t>_pa2 = OpIAdd %ulong %<t>_addr %gda_u64_8
%<t>_pp2 = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_pa2
%<t>_pw2 = OpLoad %uint %<t>_pp2 Aligned 4
%<t>_pv2 = OpBitcast %<type> %<t>_pw2
OpStore %<dst2> %<t>_pv2
OpBranch %<t>_pm2
%<t>_pm2 = OpLabel
OpBranch %<t>_pm1
%<t>_pm1 = OpLabel
)")
			           .ReplaceStr("<t>", tag)
			           .ReplaceStr("<bytes>", bytes)
			           .ReplaceStr("<off>", off)
			           .ReplaceStr("<u8>", u8)
			           .ReplaceStr("<u12>", u12)
			           .ReplaceStr("<type>", value_type)
			           .ReplaceStr("<dst1>", dsts[1].value)
			           .ReplaceStr("<dst2>", dsts[2].value);
		}
		part += String8(R"(%<t>_room0 = OpUGreaterThanEqual %bool <bytes> %<u4>
%<t>_last0 = OpISub %uint <bytes> %<u4>
%<t>_fits0 = OpULessThanEqual %bool <off> %<t>_last0
%<t>_in0 = OpLogicalAnd %bool %<t>_room0 %<t>_fits0
OpSelectionMerge %<t>_pmerge0 None
OpBranchConditional %<t>_in0 %<t>_pload0 %<t>_pmerge0
%<t>_pload0 = OpLabel
%<t>_pp0 = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_addr
%<t>_pw0 = OpLoad %uint %<t>_pp0 Aligned 4
%<t>_pv0 = OpBitcast %<type> %<t>_pw0
OpStore %<dst0> %<t>_pv0
<tail>OpBranch %<t>_pmerge0
%<t>_pmerge0 = OpLabel
)")
		            .ReplaceStr("<t>", tag)
		            .ReplaceStr("<bytes>", bytes)
		            .ReplaceStr("<off>", off)
		            .ReplaceStr("<u4>", u4)
		            .ReplaceStr("<type>", value_type)
		            .ReplaceStr("<dst0>", dsts[0].value)
		            .ReplaceStr("<tail>", tail);
	} else if (dwords > 4u)
	{
		// Keep partial-OOB handling in a non-unrolled loop (one load instead of dwords unrolled branches).
		// Because the whole-range check failed, backed leading words satisfy 1 <= ((bytes - off) >> 2) < dwords.
		String8 sw_cases;
		String8 sw_blocks;
		for (uint32_t word = 0; word + 1u < dwords; word++)
		{
			sw_cases += String8::FromPrintf(" %u %%%s_sw%u", word, t, word);
			sw_blocks += String8::FromPrintf("%%%s_sw%u = OpLabel\nOpStore %%%s %%%s_pv\nOpBranch %%%s_psend\n", t, word,
			                                 dsts[word].value.c_str(), t, t);
		}
		part += String8(R"(%<t>_proom = OpUGreaterThanEqual %bool <bytes> %<u4>
%<t>_plast = OpISub %uint <bytes> %<u4>
%<t>_pfits = OpULessThanEqual %bool <off> %<t>_plast
%<t>_pany = OpLogicalAnd %bool %<t>_proom %<t>_pfits
OpSelectionMerge %<t>_pfin None
OpBranchConditional %<t>_pany %<t>_plpre %<t>_pfin
%<t>_plpre = OpLabel
%<t>_prem = OpISub %uint <bytes> <off>
%<t>_pnw = OpShiftRightLogical %uint %<t>_prem %<u2>
OpBranch %<t>_ploop
%<t>_ploop = OpLabel
%<t>_pw = OpPhi %uint %<u0> %<t>_plpre %<t>_pwnext %<t>_pcont
OpLoopMerge %<t>_pexit %<t>_pcont DontUnroll
OpBranch %<t>_pbody
%<t>_pbody = OpLabel
%<t>_pwsh = OpShiftLeftLogical %uint %<t>_pw %<u2>
%<t>_pw64 = OpUConvert %ulong %<t>_pwsh
%<t>_pwa = OpIAdd %ulong %<t>_addr %<t>_pw64
%<t>_pwp = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_pwa
%<t>_pwv = OpLoad %uint %<t>_pwp Aligned 4
%<t>_pv = OpBitcast %<type> %<t>_pwv
OpSelectionMerge %<t>_psend None
OpSwitch %<t>_pw %<t>_psend<sw_cases>
<sw_blocks>%<t>_psend = OpLabel
OpBranch %<t>_pcont
%<t>_pcont = OpLabel
%<t>_pwnext = OpIAdd %uint %<t>_pw %<u1>
%<t>_pmore = OpULessThan %bool %<t>_pwnext %<t>_pnw
OpBranchConditional %<t>_pmore %<t>_ploop %<t>_pexit
%<t>_pexit = OpLabel
OpBranch %<t>_pfin
%<t>_pfin = OpLabel
)")
		            .ReplaceStr("<t>", tag)
		            .ReplaceStr("<bytes>", bytes)
		            .ReplaceStr("<off>", off)
		            .ReplaceStr("<u0>", u0)
		            .ReplaceStr("<u1>", u1)
		            .ReplaceStr("<u2>", u2)
		            .ReplaceStr("<u4>", u4)
		            .ReplaceStr("<type>", value_type)
		            .ReplaceStr("<sw_cases>", sw_cases)
		            .ReplaceStr("<sw_blocks>", sw_blocks);
	}
	*body += String8::FromPrintf("OpBranch %%%s_merge\n%%%s_part = OpLabel\n%sOpBranch %%%s_merge\n%%%s_merge = OpLabel\n", t, t,
	                             part.c_str(), t, t);
	return true;
}

// Raw dword loads through a by-address row: the address is V# words 0-1.
static bool emit_buffer_address_words(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t dwords,
                                      const String8& address_tag, const String8& byte_offset, String8* body)
{
	const auto mask16  = spirv->GetConstantUint(0xffffu);
	const auto align4  = spirv->GetConstantUint(0xfffffffcu);
	const auto shift32 = spirv->GetConstantUint(32u);
	const auto shift16 = spirv->GetConstantUint(16u);
	if (mask16 == "unknown_uint_constant" || align4 == "unknown_uint_constant" || shift32 == "unknown_uint_constant" ||
	    shift16 == "unknown_uint_constant")
	{
		return false;
	}
	const auto tag = String8::FromPrintf("gra_%d", instruction_index);
	*body += String8(R"(
%<t>_off = OpBitwiseAnd %uint <byte_offset> %<align4>
%<t>_hi = OpBitwiseAnd %uint %buf_addr_desc1_<a> %<mask16>
%<t>_lo64 = OpUConvert %ulong %buf_addr_desc0_<a>
%<t>_hi64 = OpUConvert %ulong %<t>_hi
%<t>_his = OpShiftLeftLogical %ulong %<t>_hi64 %<shift32>
%<t>_b48 = OpBitwiseOr %ulong %<t>_his %<t>_lo64
%<t>_bsh = OpShiftLeftLogical %ulong %<t>_b48 %<shift16>
%<t>_base = OpShiftRightArithmetic %ulong %<t>_bsh %<shift16>
)")
	             .ReplaceStr("<t>", tag)
	             .ReplaceStr("<a>", address_tag)
	             .ReplaceStr("<byte_offset>", byte_offset)
	             .ReplaceStr("<align4>", align4)
	             .ReplaceStr("<mask16>", mask16)
	             .ReplaceStr("<shift32>", shift32)
	             .ReplaceStr("<shift16>", shift16);
	return emit_address_words(spirv, inst, tag, "%" + tag + "_base", "%" + tag + "_off",
	                          String8::FromPrintf("%%buf_addr_desc2_%s", address_tag.c_str()), dwords, SpirvType::Float, body);
}

static bool emit_gen5_raw_buffer_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index,
                                      uint32_t dwords, String8* dst_source)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(dst_source == nullptr);

	const auto zero_float_id = spirv->GetConstantFloat(0.0f);
	if (zero_float_id == "unknown_float_constant")
	{
		return false;
	}
	if (dwords == 0 || dwords > 4u)
	{
		return false;
	}

	SpirvValue values[4];
	String8    body;
	String8    zero_body;
	for (uint32_t component = 0; component < dwords; component++)
	{
		values[component] = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (values[component].type != SpirvType::Float)
		{
			return false;
		}
		if (component != 0)
		{
			const auto component_id = spirv->GetConstantUint(component * 4u);
			if (component_id == "unknown_uint_constant")
			{
				return false;
			}
			body += String8(R"(
		%gen5_raw_load_off_<index>_<component> = OpIAdd %uint <byte_offset> %<component_offset>
		%gen5_raw_load_off_i_<index>_<component> = OpBitcast %int %gen5_raw_load_off_<index>_<component>
		       OpStore %temp_int_2 %gen5_raw_load_off_i_<index>_<component>
)")
			            .ReplaceStr("<index>", String8::FromPrintf("%u", instruction_index))
			            .ReplaceStr("<component>", String8::FromPrintf("%u", component))
			            .ReplaceStr("<byte_offset>", "<byte_offset>")
			            .ReplaceStr("<component_offset>", component_id);
		}
		body += String8::FromPrintf("%%gen5_raw_load_%u_%u = OpFunctionCall %%void %%buffer_load_float1 %%%s %%temp_int_1 %%temp_int_2 %%temp_int_3 %%temp_int_4\n",
		                            instruction_index, component, values[component].value.c_str());
		zero_body += String8::FromPrintf("               OpStore %%%s %%%s\n", values[component].value.c_str(), zero_float_id.c_str());
	}

	const bool         by_address = buffer_reads_by_address(spirv, inst);
	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, instruction_index, 0, dwords * 4u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup, false, !by_address) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}
	const auto tag = String8::FromPrintf("%u_0", instruction_index);
	if (by_address)
	{
		body = "";
		if (!emit_buffer_address_words(spirv, inst, instruction_index, dwords, tag, address_setup.byte_offset, &body))
		{
			return false;
		}
	}
	body = body.ReplaceStr("<byte_offset>", address_setup.byte_offset);
	*dst_source += String8(R"(
<address_setup>
               OpSelectionMerge %gen5_raw_load_merge_<tag> None
               OpBranchConditional <access_enabled> %gen5_raw_load_then_<tag> %gen5_raw_load_oob_<tag>
        %gen5_raw_load_then_<tag> = OpLabel
<body>
               OpBranch %gen5_raw_load_merge_<tag>
        %gen5_raw_load_oob_<tag> = OpLabel
<zero_body>
               OpBranch %gen5_raw_load_merge_<tag>
        %gen5_raw_load_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<body>", body)
	                   .ReplaceStr("<zero_body>", zero_body)
	                   .ReplaceStr("<tag>", tag);
	return true;
}

// True when no discovered resource describes the instruction's V#; such a V#
// is built at run time (for example from s_getpc) and holds a guest base.
static bool buffer_descriptor_is_runtime(const Spirv* spirv, const ShaderInstruction& inst)
{
	const auto* bind = spirv->GetBindInfo();
	const auto* vertex = spirv->GetVsInputInfo();
	const int user_data_base = vertex != nullptr && vertex->gs_prolog ? 8 : 0;
	return bind != nullptr && ShaderVectorBufferUsesRuntimeDescriptor(*bind, inst, user_data_base);
}

// Address of a MUBUF access through a V# that no binding describes: the
// descriptor's 48-bit base plus the RDNA2 buffer offset (index * stride +
// voffset + soffset + imm) in %<tag>_lo/%<tag>_hi, and %<tag>_in when the
// access of `size` bytes (the name of an SSA uint, without '%') is in range: structured (stride != 0
// with IDXEN) checks the index against NUM_RECORDS, raw checks the byte range.
// Ends inside the in-range branch; the caller closes it with
// emit_guest_buffer_access_end.
static bool emit_guest_buffer_access_begin(Spirv* spirv, const ShaderInstruction& inst, const String8& tag, const String8& size,
                                           String8* source)
{
	if (inst.src_num < 3 || inst.src[1].size < 4)
	{
		return false;
	}
	String8 loads;
	if (inst.buffer_idxen && !operand_load_uint(spirv, inst.src[0], tag + "_idx", tag, &loads, inst.buffer_offen ? 0 : -1))
	{
		return false;
	}
	String8 voffset;
	if (inst.buffer_offen && !operand_load_uint(spirv, inst.src[0], tag + "_voff", tag, &voffset, inst.buffer_idxen ? 1 : 0))
	{
		return false;
	}
	String8 soffset;
	if (!operand_load_uint(spirv, inst.src[2], tag + "_soff", tag, &soffset))
	{
		return false;
	}
	*source += loads + "\n" + voffset + "\n" + soffset + "\n";
	*source += String8(R"(%<t>_d0 = OpLoad %uint %<desc0>
%<t>_d1 = OpLoad %uint %<desc1>
%<t>_d2 = OpLoad %uint %<desc2>
%<t>_d3 = OpLoad %uint %<desc3>
%<t>_stride_raw = OpShiftRightLogical %uint %<t>_d1 %uint_16
%<t>_stride = OpBitwiseAnd %uint %<t>_stride_raw %uint_0x00003fff
%<t>_base_hi = OpBitwiseAnd %uint %<t>_d1 %<mask16>
%<t>_elem = OpIMul %uint <index> %<t>_stride
%<t>_o0 = OpIAdd %uint %<t>_elem %<t>_soff
%<t>_o1 = OpIAdd %uint %<t>_o0 %<imm>
%<t>_off = OpIAdd %uint %<t>_o1 <voffset>
%<t>_structured_s = OpINotEqual %bool %<t>_stride %uint_0
%<t>_structured = OpLogicalAnd %bool %<t>_structured_s %<idxen>
%<t>_in_index = OpULessThan %bool <index> %<t>_d2
%<t>_room = OpUGreaterThanEqual %bool %<t>_d2 %<size>
%<t>_last = OpISub %uint %<t>_d2 %<size>
%<t>_fits = OpULessThanEqual %bool %<t>_off %<t>_last
%<t>_in_raw = OpLogicalAnd %bool %<t>_room %<t>_fits
%<t>_in = OpSelect %bool %<t>_structured %<t>_in_index %<t>_in_raw
%<t>_lo = OpIAdd %uint %<t>_d0 %<t>_off
%<t>_carry_b = OpULessThan %bool %<t>_lo %<t>_d0
%<t>_carry = OpSelect %uint %<t>_carry_b %uint_1 %uint_0
%<t>_hi = OpIAdd %uint %<t>_base_hi %<t>_carry
OpSelectionMerge %<t>_merge None
OpBranchConditional %<t>_in %<t>_then %<t>_oob
%<t>_then = OpLabel
)")
	               .ReplaceStr("<t>", tag)
	               .ReplaceStr("<desc0>", operand_variable_to_str(inst.src[1], 0).value)
	               .ReplaceStr("<desc1>", operand_variable_to_str(inst.src[1], 1).value)
	               .ReplaceStr("<desc2>", operand_variable_to_str(inst.src[1], 2).value)
	               .ReplaceStr("<desc3>", operand_variable_to_str(inst.src[1], 3).value)
	               .ReplaceStr("<mask16>", spirv->GetConstantUint(0xffffu))
	               .ReplaceStr("<index>", inst.buffer_idxen ? "%" + tag + "_idx" : String8("%uint_0"))
	               .ReplaceStr("<voffset>", inst.buffer_offen ? "%" + tag + "_voff" : String8("%uint_0"))
	               .ReplaceStr("<imm>", spirv->GetConstantUint(inst.buffer_imm_offset))
	               .ReplaceStr("<idxen>", inst.buffer_idxen ? "true" : "false")
	               .ReplaceStr("<size>", size);
	return true;
}

// Stores zero to every destination component out of range and merges.
static bool emit_guest_buffer_access_end(Spirv* spirv, const ShaderInstruction& inst, const String8& tag, uint32_t components,
                                         String8* source)
{
	const auto zero = spirv->GetConstantFloat(0.0f);
	String8    zeros;
	for (uint32_t component = 0; component < components; component++)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		zeros += String8::FromPrintf("OpStore %%%s %%%s\n", dst.value.c_str(), zero.c_str());
	}
	*source += String8::FromPrintf("OpBranch %%%s_merge\n%%%s_oob = OpLabel\n%sOpBranch %%%s_merge\n%%%s_merge = OpLabel\n", tag.c_str(),
	                               tag.c_str(), zeros.c_str(), tag.c_str(), tag.c_str());
	return true;
}

// Stores loaded dwords %<prefix>_d<i> as the instruction's float results.
static bool emit_guest_store_words(const ShaderInstruction& inst, const String8& prefix, uint32_t components, String8* source)
{
	for (uint32_t component = 0; component < components; component++)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		*source += String8::FromPrintf("%%%s_f%u = OpBitcast %%float %%%s_d%u\nOpStore %%%s %%%s_f%u\n", prefix.c_str(), component,
		                               prefix.c_str(), component, dst.value.c_str(), prefix.c_str(), component);
	}
	return true;
}

// GLC (MUBUF keeps it in buffer_return_old_value) or DLC on a buffer load: the load misses the per-CU caches
// and rereads L2 (RDNA2 ISA 8.1.10), so it observes stores from other workgroups.
static bool buffer_load_is_coherent(const ShaderInstruction& inst)
{
	return inst.buffer_return_old_value || (inst.buffer_flags & 0x08u) != 0u;
}

// Buffer load of `dwords` unconverted dwords through a V# that no binding
// describes, read through guest device addressing; an access of
// `access_bytes` out of range reads zero.
static bool emit_guest_buffer_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t dwords,
                                   uint32_t access_bytes, String8* dst_source)
{
	if (!spirv->UsesGuestDeviceAddress() || dwords == 0 || dwords > 4u || access_bytes < dwords * 4u)
	{
		return false;
	}
	const auto tag = String8::FromPrintf("gbl_%d", instruction_index);
	String8    source;
	if (!emit_guest_buffer_access_begin(spirv, inst, tag, spirv->GetConstantUint(access_bytes), &source) ||
	    !spirv->EmitGuestLoad(tag + "_lo", tag + "_hi", static_cast<int>(dwords), tag + "_g", &source, buffer_load_is_coherent(inst)) ||
	    !emit_guest_store_words(inst, tag + "_g", dwords, &source) || !emit_guest_buffer_access_end(spirv, inst, tag, dwords, &source))
	{
		return false;
	}
	*dst_source += source;
	return true;
}

// A MUBUF store that writes through guest device addressing
// (ShaderBufferStoreUsesGuestAddress) in a stage that reports its stores.
static bool buffer_store_is_guest_addressed(const Spirv* spirv, const ShaderInstruction& inst)
{
	const auto* bind = spirv->GetBindInfo();
	return spirv->UsesGuestDeviceStore() && bind != nullptr && ShaderBufferStoreUsesGuestAddress(*bind, inst);
}


// MUBUF store through a V# that no binding describes, written through guest
// device addressing (guest_device_store): the low `value_bytes` (1, 2 or 4) of
// each of the first `components` values, or with value_bytes 0 the element the
// V#'s format encodes from them. An inactive lane, an access out of range (RDNA2 ISA
// 8.1.5, as for a bound V#) or a store no writable guest import holds writes nothing.
static bool emit_guest_buffer_store(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t components,
                                    uint32_t value_bytes, String8* dst_source)
{
	if (components == 0 || components > 4u || inst.src_num < 3 || inst.src[1].size < 4)
	{
		return false;
	}
	const auto tag    = String8::FromPrintf("gbs_%d", instruction_index);
	const bool format = value_bytes == 0;
	String8    source;
	String8    value_ids;
	for (uint32_t component = 0; component < 4; component++)
	{
		if (component >= components)
		{
			value_ids += " %" + spirv->GetConstantUint(0u);
			continue;
		}
		const auto value = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (value.type != SpirvType::Float)
		{
			return false;
		}
		source += String8::FromPrintf("%%%s_f%u = OpLoad %%float %%%s\n%%%s_u%u = OpBitcast %%uint %%%s_f%u\n", tag.c_str(), component,
		                              value.value.c_str(), tag.c_str(), component, tag.c_str(), component);
		value_ids += String8::FromPrintf(" %%%s_u%u", tag.c_str(), component);
	}
	source += String8(R"(%<t>_exec = OpLoad %uint %exec_lo
%<t>_active = OpINotEqual %bool %<t>_exec %uint_0
OpSelectionMerge %<t>_done None
OpBranchConditional %<t>_active %<t>_live %<t>_done
%<t>_live = OpLabel
)")
	              .ReplaceStr("<t>", tag);
	String8 size = spirv->GetConstantUint(value_bytes * components);
	if (format)
	{
		source += String8(R"(%<t>_fd3 = OpLoad %uint %<desc3>
%<t>_fmt_u = OpShiftRightLogical %uint %<t>_fd3 %<u12>
%<t>_fmt = OpBitwiseAnd %uint %<t>_fmt_u %<u127>
%<t>_bytes = OpFunctionCall %uint %gen5_buffer_format_bytes %<t>_fmt
)")
		              .ReplaceStr("<t>", tag)
		              .ReplaceStr("<desc3>", operand_variable_to_str(inst.src[1], 3).value)
		              .ReplaceStr("<u12>", spirv->GetConstantUint(12u))
		              .ReplaceStr("<u127>", spirv->GetConstantUint(127u));
		size = tag + "_bytes";
	}
	if (!emit_guest_buffer_access_begin(spirv, inst, tag, size, &source))
	{
		return false;
	}
	// An undecodable format has no bytes and, as on the bound path, writes
	// nothing; it never reaches the table (the guest's null V# is one).
	const String8 sized_begin = format ? R"(%<t>_sized = OpINotEqual %bool %<size> %uint_0
OpSelectionMerge %<t>_written None
OpBranchConditional %<t>_sized %<t>_write %<t>_written
%<t>_write = OpLabel
)"
	                                   : "";
	const String8 sized_end = format ? "OpBranch %<t>_written\n%<t>_written = OpLabel\n" : "";
	source += (String8(R"(%<t>_values = OpCompositeConstruct %v4uint<values>
<encode>)") + sized_begin + R"(%<t>_glo = OpUConvert %ulong %<t>_lo
%<t>_ghi = OpUConvert %ulong %<t>_hi
%<t>_ghs = OpShiftLeftLogical %ulong %<t>_ghi %uint_32
%<t>_guest = OpBitwiseOr %ulong %<t>_ghs %<t>_glo
%<t>_bytes64 = OpUConvert %ulong %<size>
%<t>_device = OpFunctionCall %ulong %guest_device_store %<t>_guest %<t>_bytes64
%<t>_hit = OpINotEqual %bool %<t>_device %gda_u64_0
OpSelectionMerge %<t>_stored None
OpBranchConditional %<t>_hit %<t>_store %<t>_miss
%<t>_store = OpLabel
%<t>_call = OpFunctionCall %void %gen5_guest_store_words %<t>_device %<size> %<t>_<words>
OpBranch %<t>_stored
%<t>_miss = OpLabel
OpBranch %<t>_stored
%<t>_stored = OpLabel
)" + sized_end)
	              .ReplaceStr("<encode>", format ? "%<t>_words = OpFunctionCall %v4uint %gen5_buffer_format_encode %<t>_values %<t>_fmt %<t>_fd3\n"
	                                             : "")
	              .ReplaceStr("<words>", format ? "words" : "values")
	              .ReplaceStr("<values>", value_ids)
	              .ReplaceStr("<size>", size)
	              .ReplaceStr("<t>", tag);
	// Nothing to zero: a store has no destination.
	if (!emit_guest_buffer_access_end(spirv, inst, tag, 0, &source))
	{
		return false;
	}
	source += String8::FromPrintf("OpBranch %%%s_done\n%%%s_done = OpLabel\n", tag.c_str(), tag.c_str());
	*dst_source += source;
	return true;
}

// BUFFER_LOAD_USHORT through a V# that no binding describes: the dword holding
// the short, and the next one when the short straddles them, read through guest
// device addressing; an access out of range reads zero.
// %<prefix>_result_<tag>: the loaded byte or short (zero-extended in %<prefix>_value_<tag>), sign-extended from
// `bits` for buffer_load_sbyte / buffer_load_sshort (RDNA2 ISA 12.14).
static String8 buffer_load_sign_extend(const ShaderInstruction& inst, const char* prefix, uint32_t bits)
{
	const bool sign_extend = inst.type == ShaderInstructionType::BufferLoadSbyte || inst.type == ShaderInstructionType::BufferLoadSshort;
	if (!sign_extend)
	{
		return String8::FromPrintf("%%%s_result_<tag> = OpCopyObject %%uint %%%s_value_<tag>", prefix, prefix);
	}
	return String8::FromPrintf("%%%s_result_<tag> = OpBitFieldSExtract %%uint %%%s_value_<tag> %%uint_0 %%uint_%u", prefix, prefix, bits);
}

static bool emit_guest_buffer_load_ushort(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, String8* dst_source)
{
	const auto dst = operand_variable_to_str(inst.dst);
	if (!spirv->UsesGuestDeviceAddress() || dst.type != SpirvType::Float)
	{
		return false;
	}
	static constexpr const char* kNames[]  = {"<c0>", "<c3>", "<c4>", "<c8>", "<c16>", "<c24>", "<mask>"};
	static constexpr uint32_t    kValues[] = {0u, 3u, 4u, 8u, 16u, 24u, 0xffffu};
	const auto tag = String8::FromPrintf("gus_%d", instruction_index);
	String8    source;
	if (!emit_guest_buffer_access_begin(spirv, inst, tag, spirv->GetConstantUint(2u), &source))
	{
		return false;
	}
	String8 text = R"(%<t>_sb = OpBitwiseAnd %uint %<t>_lo %<c3>
%<t>_alo = OpISub %uint %<t>_lo %<t>_sb
%<t>_sh = OpShiftLeftLogical %uint %<t>_sb %<c3>
)";
	String8 cross = R"(%<t>_v0 = OpShiftRightLogical %uint %<t>_w_d0 %<t>_sh
OpStore %temp_uint_0 %<t>_v0
%<t>_cross = OpIEqual %bool %<t>_sh %<c24>
OpSelectionMerge %<t>_xmerge None
OpBranchConditional %<t>_cross %<t>_x %<t>_xmerge
%<t>_x = OpLabel
%<t>_nlo = OpIAdd %uint %<t>_alo %<c4>
%<t>_nc_b = OpULessThan %bool %<t>_nlo %<t>_alo
%<t>_nc = OpSelect %uint %<t>_nc_b %uint_1 %uint_0
%<t>_nhi = OpIAdd %uint %<t>_hi %<t>_nc
)";
	String8 join = R"(%<t>_nsh = OpShiftLeftLogical %uint %<t>_n_d0 %<c8>
%<t>_vx = OpBitwiseOr %uint %<t>_v0 %<t>_nsh
OpStore %temp_uint_0 %<t>_vx
OpBranch %<t>_xmerge
%<t>_xmerge = OpLabel
%<t>_v = OpLoad %uint %temp_uint_0
%<t>_m = OpBitwiseAnd %uint %<t>_v %<mask>
%<t>_f = OpBitcast %float %<t>_m
OpStore %<dst> %<t>_f
)";
	if (inst.type == ShaderInstructionType::BufferLoadSshort)
	{
		join = join.ReplaceStr("OpBitwiseAnd %uint %<t>_v %<mask>", "OpBitFieldSExtract %uint %<t>_v %<c0> %<c16>");
	}
	for (size_t c = 0; c < std::size(kNames); ++c)
	{
		const auto id = spirv->GetConstantUint(kValues[c]);
		if (id == "unknown_uint_constant")
		{
			return false;
		}
		text  = text.ReplaceStr(kNames[c], id);
		cross = cross.ReplaceStr(kNames[c], id);
		join  = join.ReplaceStr(kNames[c], id);
	}
	source += text.ReplaceStr("<t>", tag);
	if (!spirv->EmitGuestLoad(tag + "_alo", tag + "_hi", 1, tag + "_w", &source, buffer_load_is_coherent(inst)))
	{
		return false;
	}
	source += cross.ReplaceStr("<t>", tag);
	if (!spirv->EmitGuestLoad(tag + "_nlo", tag + "_nhi", 1, tag + "_n", &source, buffer_load_is_coherent(inst)))
	{
		return false;
	}
	source += join.ReplaceStr("<t>", tag).ReplaceStr("<dst>", dst.value);
	if (!emit_guest_buffer_access_end(spirv, inst, tag, 1, &source))
	{
		return false;
	}
	*dst_source += source;
	return true;
}

// BUFFER_LOAD_UBYTE / SBYTE through a V# that no binding describes: the byte of
// the dword holding it, read through guest device addressing; an access out of
// range reads zero.
static bool emit_guest_buffer_load_ubyte(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, String8* dst_source)
{
	const auto dst = operand_variable_to_str(inst.dst);
	if (!spirv->UsesGuestDeviceAddress() || dst.type != SpirvType::Float)
	{
		return false;
	}
	static constexpr const char* kNames[]  = {"<c0>", "<c3>", "<c8>", "<mask>"};
	static constexpr uint32_t    kValues[] = {0u, 3u, 8u, 0xffu};
	const auto tag = String8::FromPrintf("gub_%d", instruction_index);
	String8    source;
	if (!emit_guest_buffer_access_begin(spirv, inst, tag, spirv->GetConstantUint(1u), &source))
	{
		return false;
	}
	String8 text = R"(%<t>_sb = OpBitwiseAnd %uint %<t>_lo %<c3>
%<t>_alo = OpISub %uint %<t>_lo %<t>_sb
%<t>_sh = OpShiftLeftLogical %uint %<t>_sb %<c3>
)";
	String8 value = inst.type == ShaderInstructionType::BufferLoadSbyte ? R"(%<t>_v = OpShiftRightLogical %uint %<t>_w_d0 %<t>_sh
%<t>_m = OpBitFieldSExtract %uint %<t>_v %<c0> %<c8>
%<t>_f = OpBitcast %float %<t>_m
OpStore %<dst> %<t>_f
)"
	                                                                    : R"(%<t>_v = OpShiftRightLogical %uint %<t>_w_d0 %<t>_sh
%<t>_m = OpBitwiseAnd %uint %<t>_v %<mask>
%<t>_f = OpBitcast %float %<t>_m
OpStore %<dst> %<t>_f
)";
	for (size_t c = 0; c < std::size(kNames); ++c)
	{
		const auto id = spirv->GetConstantUint(kValues[c]);
		if (id == "unknown_uint_constant")
		{
			return false;
		}
		text  = text.ReplaceStr(kNames[c], id);
		value = value.ReplaceStr(kNames[c], id);
	}
	source += text.ReplaceStr("<t>", tag);
	if (!spirv->EmitGuestLoad(tag + "_alo", tag + "_hi", 1, tag + "_w", &source, buffer_load_is_coherent(inst)))
	{
		return false;
	}
	source += value.ReplaceStr("<t>", tag).ReplaceStr("<dst>", dst.value);
	if (!emit_guest_buffer_access_end(spirv, inst, tag, 1, &source))
	{
		return false;
	}
	*dst_source += source;
	return true;
}

// BUFFER_LOAD_FORMAT_D16: the four decoded components packed by pairs into the two destination VGPRs, low
// half first (x, y then z, w). An integer format keeps each component's low 16 bits; every other format
// converts its float result to binary16. BUFFER_LOAD_FORMAT_D16_HI_X writes x to the high half and keeps the
// low half (RDNA2 ISA 12.14).
static bool emit_gen5_d16_load_pack(Spirv* spirv, const ShaderInstruction& inst, uint32_t components, const String8& value,
                                    const String8& format, const String8& tag, String8* source)
{
	*source += String8(R"(%<t>_d16n = OpFunctionCall %uint %gen5_buffer_format_number <format>
%<t>_d16u = OpIEqual %bool %<t>_d16n %<uint>
%<t>_d16s = OpIEqual %bool %<t>_d16n %<sint>
%<t>_d16i = OpLogicalOr %bool %<t>_d16u %<t>_d16s
)")
	               .ReplaceStr("<t>", tag)
	               .ReplaceStr("<format>", format)
	               .ReplaceStr("<uint>", spirv->GetConstantUint(static_cast<uint32_t>(ShaderBufferNumber::Uint)))
	               .ReplaceStr("<sint>", spirv->GetConstantUint(static_cast<uint32_t>(ShaderBufferNumber::Sint)));
	for (uint32_t reg = 0; reg * 2u < components; reg++)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(reg));
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		// An odd count leaves the high half of the last VGPR zero, as the D16 image reads do.
		const String8 high = reg * 2u + 1u < components
		                         ? String8::FromPrintf("OpCompositeExtract %%uint %s %u", value.c_str(), reg * 2u + 1u)
		                         : "OpCopyObject %uint %" + spirv->GetConstantUint(0u);
		*source += String8(R"(%<t>_d16a<r> = OpCompositeExtract %uint <value> <lo>
%<t>_d16b<r> = <high>
%<t>_d16bits<r> = OpBitFieldInsert %uint %<t>_d16a<r> %<t>_d16b<r> %<c16> %<c16>
%<t>_d16fa<r> = OpBitcast %float %<t>_d16a<r>
%<t>_d16fb<r> = OpBitcast %float %<t>_d16b<r>
%<t>_d16v<r> = OpCompositeConstruct %v2float %<t>_d16fa<r> %<t>_d16fb<r>
%<t>_d16h<r> = OpExtInst %uint %GLSL_std_450 PackHalf2x16 %<t>_d16v<r>
%<t>_d16w<r> = OpSelect %uint %<t>_d16i %<t>_d16bits<r> %<t>_d16h<r>
)")
		               .ReplaceStr("<high>", high)
		               .ReplaceStr("<t>", tag)
		               .ReplaceStr("<r>", String8::FromPrintf("%u", reg))
		               .ReplaceStr("<value>", value)
		               .ReplaceStr("<lo>", String8::FromPrintf("%u", reg * 2u))
		               .ReplaceStr("<c16>", spirv->GetConstantUint(16u));
		String8 store = inst.type == ShaderInstructionType::BufferLoadFormatD16HiX ? R"(%<t>_d16old<r> = OpLoad %float %<dst>
%<t>_d16oldb<r> = OpBitcast %uint %<t>_d16old<r>
%<t>_d16hi<r> = OpBitFieldInsert %uint %<t>_d16oldb<r> %<t>_d16w<r> %<c16> %<c16>
%<t>_d16f<r> = OpBitcast %float %<t>_d16hi<r>
)"
		                                                                           : "%<t>_d16f<r> = OpBitcast %float %<t>_d16w<r>\n";
		store += "OpStore %<dst> %<t>_d16f<r>\n";
		*source += store.ReplaceStr("<t>", tag)
		               .ReplaceStr("<r>", String8::FromPrintf("%u", reg))
		               .ReplaceStr("<c16>", spirv->GetConstantUint(16u))
		               .ReplaceStr("<dst>", dst.value);
	}
	return true;
}

// BUFFER_LOAD_FORMAT through a V# that no binding describes: the element's
// dwords through guest device addressing, decoded by the V#'s format with its
// DST_SEL (a TBUFFER load: the instruction's format, identity DST_SEL). Only
// the dwords the element covers are read; an out-of-range access decodes a
// zero element.
static bool emit_guest_typed_buffer_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t components,
                                         String8* dst_source, bool d16 = false)
{
	if (!spirv->UsesGuestDeviceAddress() || components == 0 || components > 4u)
	{
		return false;
	}
	const auto tag    = String8::FromPrintf("gtl_%d", instruction_index);
	const auto t      = tag.c_str();
	const auto zero   = spirv->GetConstantUint(0u);
	const bool tbuffer = inst.mtbuf_components != 0u;
	String8    source  = (String8(tbuffer ? R"(%<t>_fd3 = OpCopyObject %uint %<identity>
%<t>_fmt = OpCopyObject %uint %<format>
)"
	                                     : R"(%<t>_fd3 = OpLoad %uint %<desc3>
%<t>_fmt_s = OpShiftRightLogical %uint %<t>_fd3 %uint_12
%<t>_fmt = OpBitwiseAnd %uint %<t>_fmt_s %uint_127
)") + R"(%<t>_bytes = OpFunctionCall %uint %gen5_buffer_format_bytes %<t>_fmt
%<t>_known = OpINotEqual %bool %<t>_bytes %<zero>
%<t>_size = OpSelect %uint %<t>_known %<t>_bytes %<words>
)")
	                        .ReplaceStr("<t>", tag)
	                        .ReplaceStr("<desc3>", operand_variable_to_str(inst.src[1], 3).value)
	                        .ReplaceStr("<identity>", spirv->GetConstantUint(kSpirvIdentityDstSel))
	                        .ReplaceStr("<format>", spirv->GetConstantUint(inst.mtbuf_format))
	                        .ReplaceStr("<zero>", zero)
	                        .ReplaceStr("<words>", spirv->GetConstantUint(components * 4u));
	if (!emit_guest_buffer_access_begin(spirv, inst, tag, tag + "_size", &source))
	{
		return false;
	}
	// The covered dword count, at most four: an element of 32-bit channels is
	// dword aligned. All four dwords load with one translation (a second only
	// across a page, whose chunk is mapped whole), and the uncovered ones read
	// zero. One load per covered count multiplied the inlined translations.
	source += String8(R"(%<t>_lead = OpBitwiseAnd %uint %<t>_lo %<three>
%<t>_alo = OpBitwiseAnd %uint %<t>_lo %<align>
%<t>_span = OpIAdd %uint %<t>_lead %<t>_size
%<t>_span_up = OpIAdd %uint %<t>_span %<three>
%<t>_count = OpShiftRightLogical %uint %<t>_span_up %<two>
)")
	              .ReplaceStr("<t>", tag)
	              .ReplaceStr("<three>", spirv->GetConstantUint(3u))
	              .ReplaceStr("<two>", spirv->GetConstantUint(2u))
	              .ReplaceStr("<align>", spirv->GetConstantUint(0xfffffffcu));
	if (!spirv->EmitGuestLoad(tag + "_alo", tag + "_hi", 4, tag + "_r", &source, buffer_load_is_coherent(inst)))
	{
		return false;
	}
	for (uint32_t word = 0; word < 4; word++)
	{
		source += String8::FromPrintf("%%%s_covers%u = OpULessThan %%bool %%%s %%%s_count\n"
		                              "%%%s_raw%u = OpSelect %%uint %%%s_covers%u %%%s_r_d%u %%%s\n",
		                              t, word, spirv->GetConstantUint(word).c_str(), t, t, word, t, word, t, word, zero.c_str());
	}
	source += String8(R"(%<t>_raw = OpCompositeConstruct %v4uint %<t>_raw0 %<t>_raw1 %<t>_raw2 %<t>_raw3
%<t>_words = OpFunctionCall %v4uint %gen5_buffer_align_words %<t>_raw %<zero> %<t>_lead
OpBranch %<t>_then_end
%<t>_then_end = OpLabel
OpBranch %<t>_merge
%<t>_oob = OpLabel
%<t>_zero = OpCompositeConstruct %v4uint %<zero> %<zero> %<zero> %<zero>
OpBranch %<t>_merge
%<t>_merge = OpLabel
%<t>_element = OpPhi %v4uint %<t>_words %<t>_then_end %<t>_zero %<t>_oob
%<t>_value = OpFunctionCall %v4uint %gen5_buffer_format_decode %<t>_element %<t>_fmt %<t>_fd3
)")
	              .ReplaceStr("<t>", tag)
	              .ReplaceStr("<zero>", zero);
	if (d16)
	{
		if (!emit_gen5_d16_load_pack(spirv, inst, components, "%" + tag + "_value", "%" + tag + "_fmt", tag, &source))
		{
			return false;
		}
		*dst_source += source;
		return true;
	}
	for (uint32_t component = 0; component < components; component++)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		source += String8::FromPrintf("%%%s_c%u = OpCompositeExtract %%uint %%%s_value %u\n%%%s_f%u = OpBitcast %%float %%%s_c%u\n"
		                              "OpStore %%%s %%%s_f%u\n",
		                              t, component, t, component, t, component, t, component, dst.value.c_str(), t, component);
	}
	*dst_source += source;
	return true;
}

// GLOBAL address: each lane reads at its own 64-bit address, a VGPR pair or a
// 64-bit SGPR base plus a 32-bit VGPR offset, plus the signed immediate, through
// guest device addressing. The address is left in %<tag>_lo and %<tag>_hi for
// the guest load that the caller emits (dword or D16_HI).
bool EmitGlobalLoadAddress(Spirv* spirv, const ShaderInstruction& inst, const String8& tag, String8* source)
{
	if (!spirv->UsesGuestDeviceAddress() || inst.src_num < 1 || inst.src_num > 2)
	{
		return false;
	}
	const bool scalar_base = inst.src_num == 2;
	String8    part;
	if (!operand_load_uint(spirv, inst.src[0], tag + "_v0", tag, &part, scalar_base ? -1 : 0))
	{
		return false;
	}
	*source += part + "\n";
	const ShaderOperand& high_source = scalar_base ? inst.src[1] : inst.src[0];
	if (scalar_base)
	{
		part = String8();
		if (!operand_load_uint(spirv, inst.src[1], tag + "_b0", tag, &part, 0))
		{
			return false;
		}
		*source += part + "\n";
	}
	part = String8();
	if (!operand_load_uint(spirv, high_source, tag + "_b1", tag, &part, 1))
	{
		return false;
	}
	*source += part + "\n";

	const auto imm    = static_cast<int32_t>(inst.flat_offset);
	const auto imm_lo = static_cast<uint32_t>(imm);
	const auto imm_hi = imm < 0 ? 0xffffffffu : 0u;
	// 64-bit additions in 32-bit halves: the base (SGPR base plus the VGPR
	// offset, or the VGPR pair), then the sign-extended immediate.
	const char* base_text = scalar_base ? R"(%<t>_a_lo = OpIAdd %uint %<t>_b0 %<t>_v0
%<t>_a_c = OpULessThan %bool %<t>_a_lo %<t>_b0
%<t>_a_ci = OpSelect %uint %<t>_a_c %uint_1 %uint_0
%<t>_a_hi = OpIAdd %uint %<t>_b1 %<t>_a_ci
)"
	                                    : R"(%<t>_a_lo = OpCopyObject %uint %<t>_v0
%<t>_a_hi = OpCopyObject %uint %<t>_b1
)";
	*source += String8(base_text).ReplaceStr("<t>", tag);
	*source += String8(R"(%<t>_lo = OpIAdd %uint %<t>_a_lo %<imm_lo>
%<t>_i_c = OpULessThan %bool %<t>_lo %<t>_a_lo
%<t>_i_ci = OpSelect %uint %<t>_i_c %uint_1 %uint_0
%<t>_hi_s = OpIAdd %uint %<t>_a_hi %<imm_hi>
%<t>_hi = OpIAdd %uint %<t>_hi_s %<t>_i_ci
)")
	               .ReplaceStr("<imm_lo>", spirv->GetConstantUint(imm_lo))
	               .ReplaceStr("<imm_hi>", spirv->GetConstantUint(imm_hi))
	               .ReplaceStr("<t>", tag);
	return true;
}

// GLOBAL dword load: each loaded dword is bit-cast into the destination VGPR.
static bool emit_global_load(Spirv* spirv, const ShaderInstruction& inst, uint32_t instruction_index, String8* dst_source)
{
	const int dwords = inst.dst.size;
	if (dwords < 1 || dwords > 4)
	{
		return false;
	}
	const auto tag = String8::FromPrintf("glb_%u", instruction_index);
	String8    source;
	if (!EmitGlobalLoadAddress(spirv, inst, tag, &source) ||
	    !spirv->EmitGuestLoad(tag + "_lo", tag + "_hi", dwords, tag + "_g", &source))
	{
		return false;
	}
	for (int component = 0; component < dwords; component++)
	{
		const auto dst = operand_variable_to_str(inst.dst, component);
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		source += String8::FromPrintf("%%%s_f%d = OpBitcast %%float %%%s_g_d%d\nOpStore %%%s %%%s_f%d\n", tag.c_str(), component, tag.c_str(),
		                              component, dst.value.c_str(), tag.c_str(), component);
	}
	*dst_source += source;
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_GlobalLoad)
{
	return emit_global_load(spirv, code.GetInstructions().At(index), index, dst_source);
}

static bool emit_gen5_raw_buffer_store(Spirv* spirv, const ShaderInstruction& inst, int instruction_index,
                                       uint32_t dwords, String8* dst_source)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(dst_source == nullptr);

	SpirvValue values[4];
	if (dwords == 0 || dwords > 4u)
	{
		return false;
	}
	for (uint32_t component = 0; component < dwords; component++)
	{
		values[component] = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (values[component].type != SpirvType::Float)
		{
			return false;
		}
	}

	BufferAddressSetup first_address_setup;
	if (!emit_buffer_address_setup(spirv, inst, instruction_index, 0, dwords * 4u, BufferAddressRangeCheck::GuestBounds,
	                               &first_address_setup) ||
	    first_address_setup.access_enabled.IsEmpty())
	{
		return false;
	}

	String8 body = String8::FromPrintf("%%gen5_raw_store_%u_0 = OpFunctionCall %%void %%buffer_store_float1 %%%s %%temp_int_1 %%temp_int_2 %%temp_int_3 %%temp_int_4\n",
	                                  instruction_index, values[0].value.c_str());
	for (uint32_t component = 1; component < dwords; component++)
	{
		const auto component_id = spirv->GetConstantUint(component * 4u);
		if (component_id == "unknown_uint_constant")
		{
			return false;
		}
		body += String8(R"(
		%gen5_raw_store_off_<index>_<component> = OpIAdd %uint <byte_offset> %<component_offset>
		%gen5_raw_store_off_i_<index>_<component> = OpBitcast %int %gen5_raw_store_off_<index>_<component>
		       OpStore %temp_int_2 %gen5_raw_store_off_i_<index>_<component>
)")
		            .ReplaceStr("<index>", String8::FromPrintf("%u", instruction_index))
		            .ReplaceStr("<component>", String8::FromPrintf("%u", component))
		            .ReplaceStr("<byte_offset>", first_address_setup.byte_offset)
		            .ReplaceStr("<component_offset>", component_id);
		body += String8::FromPrintf("%%gen5_raw_store_%u_%u = OpFunctionCall %%void %%buffer_store_float1 %%%s %%temp_int_1 %%temp_int_2 %%temp_int_3 %%temp_int_4\n",
		                             instruction_index, component, values[component].value.c_str());
	}

	static const char* text = R"(
<address_setup>
        %gen5_raw_store_exec_<index> = OpLoad %uint %exec_lo
        %gen5_raw_store_active_<index> = OpINotEqual %bool %gen5_raw_store_exec_<index> %uint_0
        %gen5_raw_store_enabled_<index> = OpLogicalAnd %bool %gen5_raw_store_active_<index> <access_enabled>
               OpSelectionMerge %gen5_raw_store_merge_<index> None
               OpBranchConditional %gen5_raw_store_enabled_<index> %gen5_raw_store_then_<index> %gen5_raw_store_merge_<index>
        %gen5_raw_store_then_<index> = OpLabel
<body>
               OpBranch %gen5_raw_store_merge_<index>
        %gen5_raw_store_merge_<index> = OpLabel
)";

	*dst_source += String8(text)
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", instruction_index))
	                   .ReplaceStr("<address_setup>", first_address_setup.source)
	                   .ReplaceStr("<access_enabled>", first_address_setup.access_enabled)
	                   .ReplaceStr("<body>", body);
	return true;
}

// A 32-bit integer MUBUF atomic (`op`, e.g. OpAtomicIAdd) through a V# that no
// binding describes, on the dword holding its address (the low two bits are
// dropped, as on the bound path) through guest device addressing
// (guest_device_store). GLC returns the prior value; an inactive lane or an
// access out of range changes nothing.
static bool emit_guest_buffer_atomic(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, const char* op,
                                     String8* dst_source)
{
	const auto value     = operand_variable_to_str(inst.dst);
	const auto scope     = spirv->GetConstantUint(SPIRV_SCOPE_DEVICE);
	const auto semantics = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	const auto word_mask = spirv->GetConstantUint(0xfffffffcu);
	if (value.type != SpirvType::Float || scope == "unknown_uint_constant" || semantics == "unknown_uint_constant" ||
	    word_mask == "unknown_uint_constant")
	{
		return false;
	}
	const auto tag = String8::FromPrintf("gba_%d", instruction_index);
	String8    source = String8(R"(%<t>_exec = OpLoad %uint %exec_lo
%<t>_active = OpINotEqual %bool %<t>_exec %uint_0
OpSelectionMerge %<t>_done None
OpBranchConditional %<t>_active %<t>_live %<t>_done
%<t>_live = OpLabel
)")
	                        .ReplaceStr("<t>", tag);
	if (!emit_guest_buffer_access_begin(spirv, inst, tag, spirv->GetConstantUint(4u), &source))
	{
		return false;
	}
	const String8 prior = inst.buffer_return_old_value ? "%<t>_prior_f = OpBitcast %float %<t>_prior\nOpStore %<value> %<t>_prior_f\n" : "";
	source += (String8(R"(%<t>_alo = OpBitwiseAnd %uint %<t>_lo %<mask>
%<t>_glo = OpUConvert %ulong %<t>_alo
%<t>_ghi = OpUConvert %ulong %<t>_hi
%<t>_ghs = OpShiftLeftLogical %ulong %<t>_ghi %uint_32
%<t>_guest = OpBitwiseOr %ulong %<t>_ghs %<t>_glo
%<t>_device = OpFunctionCall %ulong %guest_device_store %<t>_guest %gda_u64_4
%<t>_hit = OpINotEqual %bool %<t>_device %gda_u64_0
OpSelectionMerge %<t>_stored None
OpBranchConditional %<t>_hit %<t>_store %<t>_stored
%<t>_store = OpLabel
%<t>_ptr = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %<t>_device
%<t>_value_f = OpLoad %float %<value>
%<t>_value = OpBitcast %uint %<t>_value_f
%<t>_prior = <op> %uint %<t>_ptr %<scope> %uint_0 %<t>_value
OpMemoryBarrier %<scope> %<semantics>
)") + prior + R"(OpBranch %<t>_stored
%<t>_stored = OpLabel
)")
	              .ReplaceStr("<op>", op)
	              .ReplaceStr("<mask>", word_mask)
	              .ReplaceStr("<scope>", scope)
	              .ReplaceStr("<semantics>", semantics)
	              .ReplaceStr("<value>", value.value)
	              .ReplaceStr("<t>", tag);
	// Only a returning atomic owns its data VGPR.
	if (!emit_guest_buffer_access_end(spirv, inst, tag, inst.buffer_return_old_value ? 1u : 0u, &source))
	{
		return false;
	}
	source += String8::FromPrintf("OpBranch %%%s_done\n%%%s_done = OpLabel\n", tag.c_str(), tag.c_str());
	*dst_source += source;
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferAtomicAdd_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_atomic(spirv, inst, static_cast<int>(index), "OpAtomicIAdd", dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (!Config::IsNextGen() || bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}

	const auto value = operand_variable_to_str(inst.dst);
	if (value.type != SpirvType::Float)
	{
		return false;
	}

	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 4u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}

	const auto tag        = String8::FromPrintf("%u_0", index);
	const auto scope      = spirv->GetConstantUint(SPIRV_SCOPE_DEVICE);
	const auto semantics  = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant")
	{
		return false;
	}

	String8 return_value;
	if (inst.buffer_return_old_value)
	{
		return_value = String8(R"(
        %gen5_atomic_prior_f_<tag> = OpBitcast %float %gen5_atomic_prior_<tag>
               OpStore %<value> %gen5_atomic_prior_f_<tag>
)")
		                   .ReplaceStr("<tag>", tag)
		                   .ReplaceStr("<value>", value.value);
	}

	*dst_source += String8(R"(
<address_setup>
        %gen5_atomic_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_atomic_active_<tag> = OpINotEqual %bool %gen5_atomic_exec_<tag> %uint_0
        %gen5_atomic_enabled_<tag> = OpLogicalAnd %bool %gen5_atomic_active_<tag> <access_enabled>
               OpSelectionMerge %gen5_atomic_merge_<tag> None
               OpBranchConditional %gen5_atomic_enabled_<tag> %gen5_atomic_then_<tag> %gen5_atomic_merge_<tag>
        %gen5_atomic_then_<tag> = OpLabel
		%gen5_atomic_word_<tag> = OpShiftRightLogical %uint <byte_offset> %uint_2
		%gen5_atomic_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint <buffer_index> %int_0 %gen5_atomic_word_<tag>
        %gen5_atomic_value_f_<tag> = OpLoad %float %<value>
        %gen5_atomic_value_<tag> = OpBitcast %uint %gen5_atomic_value_f_<tag>
        %gen5_atomic_prior_<tag> = OpAtomicIAdd %uint %gen5_atomic_ptr_<tag> %<scope> %uint_0 %gen5_atomic_value_<tag>
               OpMemoryBarrier %<scope> %<semantics>
<return_value>               OpBranch %gen5_atomic_merge_<tag>
        %gen5_atomic_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<buffer_index>", address_setup.buffer_index)
	                   .ReplaceStr("<byte_offset>", address_setup.byte_offset)
	                   .ReplaceStr("<tag>", tag)
	                   .ReplaceStr("<scope>", scope)
	                   .ReplaceStr("<semantics>", semantics)
	                   .ReplaceStr("<value>", value.value)
	                   .ReplaceStr("<return_value>", return_value);
	return true;
}

/* Generalized Gen5 buffer atomic with a single data operand
 * (sub/smin/umin/smax/umax/and/or/xor). param[0] selects the SPIR-V atomic
 * opcode. Modeled on buffer_atomic_add. */
KYTY_RECOMPILER_FUNC(Recompile_BufferAtomic_XXX_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	// Fmin and fmax are not guest-addressed (ShaderBufferStoreUsesGuestAddress).
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_atomic(spirv, inst, static_cast<int>(index), param[0], dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (!Config::IsNextGen() || bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}

	const auto value = operand_variable_to_str(inst.dst);
	if (value.type != SpirvType::Float)
	{
		return false;
	}

	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 4u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}

	const auto tag        = String8::FromPrintf("%u_0", index);
	const auto scope      = spirv->GetConstantUint(SPIRV_SCOPE_DEVICE);
	const auto semantics  = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant")
	{
		return false;
	}

	// Float min/max: MEM = (DATA < MEM) ? DATA : MEM (max: >), an ordered compare
	// that keeps memory on NaN. No portable SPIR-V atomic, so a compare-exchange loop.
	const bool float_minmax =
	    inst.type == ShaderInstructionType::BufferAtomicFmin || inst.type == ShaderInstructionType::BufferAtomicFmax;
	const String8 atomic_update = float_minmax ? String8(R"(
        %gen5_atomic_first_<tag> = OpLoad %uint %gen5_atomic_ptr_<tag>
               OpBranch %gen5_atomic_loop_<tag>
        %gen5_atomic_loop_<tag> = OpLabel
        %gen5_atomic_old_<tag> = OpPhi %uint %gen5_atomic_first_<tag> %gen5_atomic_then_<tag> %gen5_atomic_prior_<tag> %gen5_atomic_cont_<tag>
               OpLoopMerge %gen5_atomic_exit_<tag> %gen5_atomic_cont_<tag> None
               OpBranch %gen5_atomic_body_<tag>
        %gen5_atomic_body_<tag> = OpLabel
        %gen5_atomic_old_f_<tag> = OpBitcast %float %gen5_atomic_old_<tag>
        %gen5_atomic_pick_<tag> = <atomic_op> %bool %gen5_atomic_value_f_<tag> %gen5_atomic_old_f_<tag>
        %gen5_atomic_new_f_<tag> = OpSelect %float %gen5_atomic_pick_<tag> %gen5_atomic_value_f_<tag> %gen5_atomic_old_f_<tag>
        %gen5_atomic_new_<tag> = OpBitcast %uint %gen5_atomic_new_f_<tag>
        %gen5_atomic_prior_<tag> = OpAtomicCompareExchange %uint %gen5_atomic_ptr_<tag> %<scope> %uint_0 %uint_0 %gen5_atomic_new_<tag> %gen5_atomic_old_<tag>
        %gen5_atomic_done_<tag> = OpIEqual %bool %gen5_atomic_prior_<tag> %gen5_atomic_old_<tag>
               OpBranch %gen5_atomic_cont_<tag>
        %gen5_atomic_cont_<tag> = OpLabel
               OpBranchConditional %gen5_atomic_done_<tag> %gen5_atomic_exit_<tag> %gen5_atomic_loop_<tag>
        %gen5_atomic_exit_<tag> = OpLabel)")
	                                             : String8(R"(
        %gen5_atomic_prior_<tag> = <atomic_op> %uint %gen5_atomic_ptr_<tag> %<scope> %uint_0 %gen5_atomic_value_<tag>)");

	String8 return_value;
	if (inst.buffer_return_old_value)
	{
		return_value = String8(R"(
        %gen5_atomic_prior_f_<tag> = OpBitcast %float %gen5_atomic_prior_<tag>
               OpStore %<value> %gen5_atomic_prior_f_<tag>
)")
		                   .ReplaceStr("<tag>", tag)
		                   .ReplaceStr("<value>", value.value);
	}

	*dst_source += String8(R"(
<address_setup>
        %gen5_atomic_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_atomic_active_<tag> = OpINotEqual %bool %gen5_atomic_exec_<tag> %uint_0
        %gen5_atomic_enabled_<tag> = OpLogicalAnd %bool %gen5_atomic_active_<tag> <access_enabled>
               OpSelectionMerge %gen5_atomic_merge_<tag> None
               OpBranchConditional %gen5_atomic_enabled_<tag> %gen5_atomic_then_<tag> %gen5_atomic_merge_<tag>
        %gen5_atomic_then_<tag> = OpLabel
		%gen5_atomic_word_<tag> = OpShiftRightLogical %uint <byte_offset> %uint_2
		%gen5_atomic_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint <buffer_index> %int_0 %gen5_atomic_word_<tag>
        %gen5_atomic_value_f_<tag> = OpLoad %float %<value>
        %gen5_atomic_value_<tag> = OpBitcast %uint %gen5_atomic_value_f_<tag>
<atomic_update>
               OpMemoryBarrier %<scope> %<semantics>
<return_value>               OpBranch %gen5_atomic_merge_<tag>
        %gen5_atomic_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<buffer_index>", address_setup.buffer_index)
	                   .ReplaceStr("<byte_offset>", address_setup.byte_offset)
	                   .ReplaceStr("<atomic_update>", atomic_update)
	                   .ReplaceStr("<tag>", tag)
	                   .ReplaceStr("<scope>", scope)
	                   .ReplaceStr("<semantics>", semantics)
	                   .ReplaceStr("<value>", value.value)
	                   .ReplaceStr("<return_value>", return_value)
	                   .ReplaceStr("<atomic_op>", param[0]);
	return true;
}

// Gen5 32-bit MUBUF atomic compare-and-swap (opcode 0x31).
// RDNA2/GCN ABI: vdata[0] holds src (value to write on match) and receives the
// prior memory value when glc=1; vdata[1] holds cmp (comparator).
KYTY_RECOMPILER_FUNC(Recompile_BufferAtomicCmpswap_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (!Config::IsNextGen() || bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}

	const auto src_val = operand_variable_to_str(inst.dst, 0);
	const auto cmp_val = operand_variable_to_str(inst.dst, 1);
	if (src_val.type != SpirvType::Float || cmp_val.type != SpirvType::Float)
	{
		return false;
	}

	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 4u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}

	const auto tag       = String8::FromPrintf("%u_0", index);
	const auto scope     = spirv->GetConstantUint(SPIRV_SCOPE_DEVICE);
	const auto semantics = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant")
	{
		return false;
	}

	String8 return_value;
	if (inst.buffer_return_old_value)
	{
		return_value = String8(R"(
        %gen5_atomic_prior_f_<tag> = OpBitcast %float %gen5_atomic_prior_<tag>
               OpStore %<src_val> %gen5_atomic_prior_f_<tag>
)")
		                   .ReplaceStr("<tag>", tag)
		                   .ReplaceStr("<src_val>", src_val.value);
	}

	*dst_source += String8(R"(
<address_setup>
        %gen5_atomic_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_atomic_active_<tag> = OpINotEqual %bool %gen5_atomic_exec_<tag> %uint_0
        %gen5_atomic_enabled_<tag> = OpLogicalAnd %bool %gen5_atomic_active_<tag> <access_enabled>
               OpSelectionMerge %gen5_atomic_merge_<tag> None
               OpBranchConditional %gen5_atomic_enabled_<tag> %gen5_atomic_then_<tag> %gen5_atomic_merge_<tag>
        %gen5_atomic_then_<tag> = OpLabel
		%gen5_atomic_word_<tag> = OpShiftRightLogical %uint <byte_offset> %uint_2
		%gen5_atomic_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint <buffer_index> %int_0 %gen5_atomic_word_<tag>
        %gen5_atomic_src_f_<tag> = OpLoad %float %<src_val>
        %gen5_atomic_src_<tag> = OpBitcast %uint %gen5_atomic_src_f_<tag>
        %gen5_atomic_cmp_f_<tag> = OpLoad %float %<cmp_val>
        %gen5_atomic_cmp_<tag> = OpBitcast %uint %gen5_atomic_cmp_f_<tag>
        %gen5_atomic_prior_<tag> = OpAtomicCompareExchange %uint %gen5_atomic_ptr_<tag> %<scope> %uint_0 %uint_0 %gen5_atomic_src_<tag> %gen5_atomic_cmp_<tag>
               OpMemoryBarrier %<scope> %<semantics>
<return_value>               OpBranch %gen5_atomic_merge_<tag>
        %gen5_atomic_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<buffer_index>", address_setup.buffer_index)
	                   .ReplaceStr("<byte_offset>", address_setup.byte_offset)
	                   .ReplaceStr("<tag>", tag)
	                   .ReplaceStr("<scope>", scope)
	                   .ReplaceStr("<semantics>", semantics)
	                   .ReplaceStr("<src_val>", src_val.value)
	                   .ReplaceStr("<cmp_val>", cmp_val.value)
	                   .ReplaceStr("<return_value>", return_value);
	return true;
}

// Gen5 64-bit MUBUF AND/OR/XOR (opcodes 0x59..0x5B). A bitwise operation acts
// on each bit alone, so one 32-bit atomic per dword leaves memory exactly as the
// 64-bit atomic does; a concurrent reader may see one dword updated before the
// other, and each returned dword is the prior value of that dword.
KYTY_RECOMPILER_FUNC(Recompile_BufferAtomicBitwiseX2_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (!Config::IsNextGen() || bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}

	const auto lo_val = operand_variable_to_str(inst.dst, 0);
	const auto hi_val = operand_variable_to_str(inst.dst, 1);
	if (lo_val.type != SpirvType::Float || hi_val.type != SpirvType::Float)
	{
		return false;
	}

	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 8u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}

	const auto tag       = String8::FromPrintf("%u_0", index);
	const auto scope     = spirv->GetConstantUint(SPIRV_SCOPE_DEVICE);
	const auto semantics = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant")
	{
		return false;
	}

	String8 return_value;
	if (inst.buffer_return_old_value)
	{
		return_value = String8(R"(
        %gen5_atomic_prior_lo_f_<tag> = OpBitcast %float %gen5_atomic_prior_lo_<tag>
               OpStore %<lo_val> %gen5_atomic_prior_lo_f_<tag>
        %gen5_atomic_prior_hi_f_<tag> = OpBitcast %float %gen5_atomic_prior_hi_<tag>
               OpStore %<hi_val> %gen5_atomic_prior_hi_f_<tag>
)")
		                   .ReplaceStr("<tag>", tag)
		                   .ReplaceStr("<lo_val>", lo_val.value)
		                   .ReplaceStr("<hi_val>", hi_val.value);
	}

	*dst_source += String8(R"(
<address_setup>
        %gen5_atomic_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_atomic_active_<tag> = OpINotEqual %bool %gen5_atomic_exec_<tag> %uint_0
        %gen5_atomic_enabled_<tag> = OpLogicalAnd %bool %gen5_atomic_active_<tag> <access_enabled>
               OpSelectionMerge %gen5_atomic_merge_<tag> None
               OpBranchConditional %gen5_atomic_enabled_<tag> %gen5_atomic_then_<tag> %gen5_atomic_merge_<tag>
        %gen5_atomic_then_<tag> = OpLabel
		%gen5_atomic_word_<tag> = OpShiftRightLogical %uint <byte_offset> %uint_2
		%gen5_atomic_word_hi_<tag> = OpIAdd %uint %gen5_atomic_word_<tag> %uint_1
		%gen5_atomic_ptr_lo_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint <buffer_index> %int_0 %gen5_atomic_word_<tag>
		%gen5_atomic_ptr_hi_<tag> = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint <buffer_index> %int_0 %gen5_atomic_word_hi_<tag>
        %gen5_atomic_lo_f_<tag> = OpLoad %float %<lo_val>
        %gen5_atomic_lo_<tag> = OpBitcast %uint %gen5_atomic_lo_f_<tag>
        %gen5_atomic_hi_f_<tag> = OpLoad %float %<hi_val>
        %gen5_atomic_hi_<tag> = OpBitcast %uint %gen5_atomic_hi_f_<tag>
        %gen5_atomic_prior_lo_<tag> = <atomic_op> %uint %gen5_atomic_ptr_lo_<tag> %<scope> %uint_0 %gen5_atomic_lo_<tag>
        %gen5_atomic_prior_hi_<tag> = <atomic_op> %uint %gen5_atomic_ptr_hi_<tag> %<scope> %uint_0 %gen5_atomic_hi_<tag>
               OpMemoryBarrier %<scope> %<semantics>
<return_value>               OpBranch %gen5_atomic_merge_<tag>
        %gen5_atomic_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<buffer_index>", address_setup.buffer_index)
	                   .ReplaceStr("<byte_offset>", address_setup.byte_offset)
	                   .ReplaceStr("<tag>", tag)
	                   .ReplaceStr("<scope>", scope)
	                   .ReplaceStr("<semantics>", semantics)
	                   .ReplaceStr("<lo_val>", lo_val.value)
	                   .ReplaceStr("<hi_val>", hi_val.value)
	                   .ReplaceStr("<return_value>", return_value)
	                   .ReplaceStr("<atomic_op>", param[0]);
	return true;
}

// Gen5 64-bit MUBUF swap and arithmetic atomics (opcodes 0x50, 0x52, 0x53,
// 0x55..0x58): one 64-bit atomic on the qword at the 8-byte-aligned offset,
// through the 64-bit view of the binding (vdata[0] is the low dword). The view
// indexes from the binding start, so it assumes an 8-byte-aligned V# base.
KYTY_RECOMPILER_FUNC(Recompile_BufferAtomic64_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (!Config::IsNextGen() || bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}

	const auto lo_val = operand_variable_to_str(inst.dst, 0);
	const auto hi_val = operand_variable_to_str(inst.dst, 1);
	if (lo_val.type != SpirvType::Float || hi_val.type != SpirvType::Float)
	{
		return false;
	}

	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 8u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}

	const auto tag       = String8::FromPrintf("%u_0", index);
	const auto scope     = spirv->GetConstantUint(SPIRV_SCOPE_DEVICE);
	const auto semantics   = spirv->GetConstantUint(SPIRV_DEVICE_MEMORY_ACQ_REL);
	const auto qword_shift = spirv->GetConstantUint(3u);
	if (scope == "unknown_uint_constant" || semantics == "unknown_uint_constant" || qword_shift == "unknown_uint_constant")
	{
		return false;
	}

	String8 return_value;
	if (inst.buffer_return_old_value)
	{
		return_value = String8(R"(
        %gen5_atomic_prior_pair_<tag> = OpBitcast %v2uint %gen5_atomic_prior_<tag>
        %gen5_atomic_prior_lo_<tag> = OpCompositeExtract %uint %gen5_atomic_prior_pair_<tag> 0
        %gen5_atomic_prior_hi_<tag> = OpCompositeExtract %uint %gen5_atomic_prior_pair_<tag> 1
        %gen5_atomic_prior_lo_f_<tag> = OpBitcast %float %gen5_atomic_prior_lo_<tag>
               OpStore %<lo_val> %gen5_atomic_prior_lo_f_<tag>
        %gen5_atomic_prior_hi_f_<tag> = OpBitcast %float %gen5_atomic_prior_hi_<tag>
               OpStore %<hi_val> %gen5_atomic_prior_hi_f_<tag>
)")
		                   .ReplaceStr("<tag>", tag)
		                   .ReplaceStr("<lo_val>", lo_val.value)
		                   .ReplaceStr("<hi_val>", hi_val.value);
	}

	*dst_source += String8(R"(
<address_setup>
        %gen5_atomic_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_atomic_active_<tag> = OpINotEqual %bool %gen5_atomic_exec_<tag> %uint_0
        %gen5_atomic_enabled_<tag> = OpLogicalAnd %bool %gen5_atomic_active_<tag> <access_enabled>
               OpSelectionMerge %gen5_atomic_merge_<tag> None
               OpBranchConditional %gen5_atomic_enabled_<tag> %gen5_atomic_then_<tag> %gen5_atomic_merge_<tag>
        %gen5_atomic_then_<tag> = OpLabel
		%gen5_atomic_qword_<tag> = OpShiftRightLogical %uint <byte_offset> %<qword_shift>
		%gen5_atomic_ptr_<tag> = OpAccessChain %_ptr_StorageBuffer_ulong %buf_ulong <buffer_index> %int_0 %gen5_atomic_qword_<tag>
        %gen5_atomic_lo_f_<tag> = OpLoad %float %<lo_val>
        %gen5_atomic_lo_<tag> = OpBitcast %uint %gen5_atomic_lo_f_<tag>
        %gen5_atomic_hi_f_<tag> = OpLoad %float %<hi_val>
        %gen5_atomic_hi_<tag> = OpBitcast %uint %gen5_atomic_hi_f_<tag>
        %gen5_atomic_pair_<tag> = OpCompositeConstruct %v2uint %gen5_atomic_lo_<tag> %gen5_atomic_hi_<tag>
        %gen5_atomic_value_<tag> = OpBitcast %ulong %gen5_atomic_pair_<tag>
        %gen5_atomic_prior_<tag> = <atomic_op> %ulong %gen5_atomic_ptr_<tag> %<scope> %uint_0 %gen5_atomic_value_<tag>
               OpMemoryBarrier %<scope> %<semantics>
<return_value>               OpBranch %gen5_atomic_merge_<tag>
        %gen5_atomic_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<buffer_index>", address_setup.buffer_index)
	                   .ReplaceStr("<byte_offset>", address_setup.byte_offset)
	                   .ReplaceStr("<tag>", tag)
	                   .ReplaceStr("<scope>", scope)
	                   .ReplaceStr("<semantics>", semantics)
	                   .ReplaceStr("<qword_shift>", qword_shift)
	                   .ReplaceStr("<lo_val>", lo_val.value)
	                   .ReplaceStr("<hi_val>", hi_val.value)
	                   .ReplaceStr("<return_value>", return_value)
	                   .ReplaceStr("<atomic_op>", param[0]);
	return true;
}

static bool emit_gen5_tbuffer_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index,
	                                  const char* function_name, int format, uint32_t components, String8* dst_source)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(dst_source == nullptr);

	const auto zero_float_id = spirv->GetConstantFloat(0.0f);
	if (zero_float_id == "unknown_float_constant")
	{
		return false;
	}
	String8 outputs;
	String8 zero_outputs;
	for (uint32_t component = 0; component < components; component++)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		outputs += String8::FromPrintf(" %%%s", dst.value.c_str());
		zero_outputs += String8::FromPrintf("               OpStore %%%s %%%s\n", dst.value.c_str(), zero_float_id.c_str());
	}

	BufferAddressSetup address_setup;
	uint32_t access_size = ShaderGen5TextureBytesPerElement(static_cast<uint32_t>(format));
	if (access_size == 0)
	{
		access_size = components * 4u;
	}
	if (!emit_buffer_address_setup(spirv, inst, instruction_index, 0, access_size, BufferAddressRangeCheck::None,
	                               &address_setup))
	{
		return false;
	}
	const auto format_id = spirv->GetConstantInt(format);
	if (format_id == "unknown_int_constant")
	{
		return false;
	}

	String8 body = String8(R"(
<address_setup>
               OpStore %temp_int_5 <format>
%gen5_tbuffer_load_<index> = OpFunctionCall %void %<function><outputs> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<format>", String8::FromPrintf("%%%s", format_id.c_str()))
	                   .ReplaceStr("<function>", function_name)
	                   .ReplaceStr("<outputs>", outputs)
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", instruction_index));
	if (!address_setup.access_enabled.IsEmpty())
	{
		const auto tag = String8::FromPrintf("%u_0", instruction_index);
		body = String8(R"(
<address_setup>
               OpSelectionMerge %gen5_tbuffer_load_merge_<tag> None
               OpBranchConditional <access_enabled> %gen5_tbuffer_load_then_<tag> %gen5_tbuffer_load_oob_<tag>
        %gen5_tbuffer_load_then_<tag> = OpLabel
               OpStore %temp_int_5 <format>
%gen5_tbuffer_load_<tag> = OpFunctionCall %void %<function><outputs> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
               OpBranch %gen5_tbuffer_load_merge_<tag>
        %gen5_tbuffer_load_oob_<tag> = OpLabel
<zero_outputs>               OpBranch %gen5_tbuffer_load_merge_<tag>
        %gen5_tbuffer_load_merge_<tag> = OpLabel
)")
		           .ReplaceStr("<address_setup>", address_setup.source)
		           .ReplaceStr("<access_enabled>", address_setup.access_enabled)
		           .ReplaceStr("<format>", String8::FromPrintf("%%%s", format_id.c_str()))
		           .ReplaceStr("<function>", function_name)
		           .ReplaceStr("<outputs>", outputs)
		           .ReplaceStr("<zero_outputs>", zero_outputs)
		           .ReplaceStr("<tag>", tag);
	}
	*dst_source += body;
	return true;
}

// BUFFER_LOAD_FORMAT through a bound V#: the element's dwords, decoded by
// the V#'s format with its DST_SEL. An out-of-range access decodes a zero
// element, so DST_SEL still supplies its constant ones. A TBUFFER load decodes
// one element of the instruction's format with identity DST_SEL.
static bool emit_gen5_mubuf_format_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t components,
                                        String8* dst_source, bool d16 = false)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(dst_source == nullptr);

	const auto*        tbuffer_format = inst.mtbuf_components != 0u ? ShaderGen5BufferFormat(inst.mtbuf_format) : nullptr;
	BufferAddressSetup address_setup;
	if ((inst.mtbuf_components != 0u && tbuffer_format == nullptr) ||
	    !emit_buffer_address_setup(spirv, inst, instruction_index, 0, tbuffer_format != nullptr ? tbuffer_format->bytes : components * 4u,
	                               BufferAddressRangeCheck::None, &address_setup, tbuffer_format == nullptr))
	{
		return false;
	}
	const auto tag = String8::FromPrintf("%u_0", instruction_index);
	String8    stores;
	if (d16 && !emit_gen5_d16_load_pack(spirv, inst, components, "%gen5_mubuf_value_" + tag, "%gen5_mubuf_format_" + tag,
	                                    "gen5_mubuf_" + tag, &stores))
	{
		return false;
	}
	for (uint32_t component = 0; !d16 && component < components; component++)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (dst.type != SpirvType::Float)
		{
			return false;
		}
		stores += String8::FromPrintf("%%gen5_mubuf_c%u_%s = OpCompositeExtract %%uint %%gen5_mubuf_value_%s %u\n"
		                              "%%gen5_mubuf_f%u_%s = OpBitcast %%float %%gen5_mubuf_c%u_%s\nOpStore %%%s %%gen5_mubuf_f%u_%s\n",
		                              component, tag.c_str(), tag.c_str(), component, component, tag.c_str(), component, tag.c_str(),
		                              dst.value.c_str(), component, tag.c_str());
	}

	String8 read = R"(
        %gen5_mubuf_index_<tag> = OpLoad %int %temp_int_1
        %gen5_mubuf_offset_<tag> = OpLoad %int %temp_int_2
        %gen5_mubuf_stride_<tag> = OpLoad %int %temp_int_3
        %gen5_mubuf_buffer_i_<tag> = OpLoad %int %temp_int_4
        %gen5_mubuf_record_<tag> = OpIMul %int %gen5_mubuf_index_<tag> %gen5_mubuf_stride_<tag>
        %gen5_mubuf_address_i_<tag> = OpIAdd %int %gen5_mubuf_offset_<tag> %gen5_mubuf_record_<tag>
        %gen5_mubuf_address_<tag> = OpBitcast %uint %gen5_mubuf_address_i_<tag>
        %gen5_mubuf_buffer_<tag> = OpBitcast %uint %gen5_mubuf_buffer_i_<tag>
        %gen5_mubuf_bytes_<tag> = OpFunctionCall %uint %gen5_buffer_format_bytes %gen5_mubuf_format_<tag>
        %gen5_mubuf_words_<tag> = OpFunctionCall %v4uint %gen5_buffer_load_words %gen5_mubuf_buffer_<tag> %gen5_mubuf_address_<tag> %gen5_mubuf_bytes_<tag>
)";
	String8 element = "%gen5_mubuf_words_<tag>";
	if (!address_setup.access_enabled.IsEmpty())
	{
		read = R"(
               OpSelectionMerge %gen5_mubuf_load_merge_<tag> None
               OpBranchConditional <access_enabled> %gen5_mubuf_load_then_<tag> %gen5_mubuf_load_oob_<tag>
        %gen5_mubuf_load_then_<tag> = OpLabel)" +
		       read + R"(
               OpBranch %gen5_mubuf_load_merge_<tag>
        %gen5_mubuf_load_oob_<tag> = OpLabel
        %gen5_mubuf_zero_<tag> = OpCompositeConstruct %v4uint %<zero> %<zero> %<zero> %<zero>
               OpBranch %gen5_mubuf_load_merge_<tag>
        %gen5_mubuf_load_merge_<tag> = OpLabel
        %gen5_mubuf_element_<tag> = OpPhi %v4uint %gen5_mubuf_words_<tag> %gen5_mubuf_load_then_<tag> %gen5_mubuf_zero_<tag> %gen5_mubuf_load_oob_<tag>
)";
		element = "%gen5_mubuf_element_<tag>";
	}
	const char* format = tbuffer_format != nullptr ? R"(
        %gen5_mubuf_format_<tag> = OpCopyObject %uint %<format>
)"
	                                               : R"(
        %gen5_mubuf_format_u_<tag> = OpShiftRightLogical %uint %buf_addr_desc3_<tag> %uint_12
        %gen5_mubuf_format_<tag> = OpBitwiseAnd %uint %gen5_mubuf_format_u_<tag> %uint_127
)";
	*dst_source += (String8("\n<address_setup>") + format + read + R"(
        %gen5_mubuf_value_<tag> = OpFunctionCall %v4uint %gen5_buffer_format_decode <element> %gen5_mubuf_format_<tag> <dst_sel>
)" + stores)
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<format>", spirv->GetConstantUint(inst.mtbuf_format))
	                   .ReplaceStr("<dst_sel>", tbuffer_format != nullptr ? "%" + spirv->GetConstantUint(kSpirvIdentityDstSel)
	                                                                      : String8("%buf_addr_desc3_<tag>"))
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<element>", element)
	                   .ReplaceStr("<zero>", spirv->GetConstantUint(0u))
	                   .ReplaceStr("<tag>", tag);
	return true;
}

// BUFFER_STORE_FORMAT through a bound V#: the data, encoded in the V#'s
// format, written as one element of that format's size.
// One D16 store component widened to the 32-bit value the format encoder takes: the
// 16-bit integer for UINT/SINT formats, the half widened to float for every other.
// `half` selects the VGPR half that holds it (1 = bits 31:16).
static String8 emit_gen5_d16_store_component(Spirv* spirv, const String8& vgpr, uint32_t component, uint32_t half, const String8& tag)
{
	String8 source;
	if (component == 0u)
	{
		source = String8(R"(%gen5_d16_number_<tag> = OpFunctionCall %uint %gen5_buffer_format_number %gen5_mubuf_store_format_<tag>
%gen5_d16_uint_<tag> = OpIEqual %bool %gen5_d16_number_<tag> %<uint_number>
%gen5_d16_sint_<tag> = OpIEqual %bool %gen5_d16_number_<tag> %<sint_number>
)");
	}
	source += R"(%gen5_d16_f<c>_<tag> = OpLoad %float %<vgpr>
%gen5_d16_b<c>_<tag> = OpBitcast %uint %gen5_d16_f<c>_<tag>
%gen5_d16_zx<c>_<tag> = OpBitFieldUExtract %uint %gen5_d16_b<c>_<tag> %<half_offset> %<half_bits>
%gen5_d16_sx<c>_<tag> = OpBitFieldSExtract %uint %gen5_d16_b<c>_<tag> %<half_offset> %<half_bits>
%gen5_d16_h<c>_<tag> = OpExtInst %v2float %GLSL_std_450 UnpackHalf2x16 %gen5_d16_b<c>_<tag>
%gen5_d16_hf<c>_<tag> = OpCompositeExtract %float %gen5_d16_h<c>_<tag> <half>
%gen5_d16_hb<c>_<tag> = OpBitcast %uint %gen5_d16_hf<c>_<tag>
%gen5_d16_si<c>_<tag> = OpSelect %uint %gen5_d16_sint_<tag> %gen5_d16_sx<c>_<tag> %gen5_d16_hb<c>_<tag>
%gen5_mubuf_store_u<c>_<tag> = OpSelect %uint %gen5_d16_uint_<tag> %gen5_d16_zx<c>_<tag> %gen5_d16_si<c>_<tag>
)";
	return source.ReplaceStr("<uint_number>", spirv->GetConstantUint(static_cast<uint32_t>(ShaderBufferNumber::Uint)))
	    .ReplaceStr("<sint_number>", spirv->GetConstantUint(static_cast<uint32_t>(ShaderBufferNumber::Sint)))
	    .ReplaceStr("<half_offset>", spirv->GetConstantUint(half * 16u))
	    .ReplaceStr("<half_bits>", spirv->GetConstantUint(16u))
	    .ReplaceStr("<half>", String8::FromPrintf("%u", half))
	    .ReplaceStr("<vgpr>", vgpr)
	    .ReplaceStr("<c>", String8::FromPrintf("%u", component))
	    .ReplaceStr("<tag>", tag);
}

static bool emit_gen5_mubuf_format_store(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t components,
                                         String8* dst_source, bool d16 = false)
{
	EXIT_IF(spirv == nullptr);
	EXIT_IF(dst_source == nullptr);

	const auto tag = String8::FromPrintf("%u_0", instruction_index);
	String8    values;
	String8    value_ids;
	for (uint32_t component = 0; component < 4; component++)
	{
		if (component >= components)
		{
			value_ids += " %" + spirv->GetConstantUint(0u);
			continue;
		}
		const auto value = operand_variable_to_str(inst.dst, static_cast<int>(d16 ? component / 2u : component));
		if (value.type != SpirvType::Float)
		{
			return false;
		}
		if (d16)
		{
			// BUFFER_STORE_FORMAT_D16_HI_X stores x from the high half (RDNA2 ISA 12.14).
			const uint32_t half = inst.type == ShaderInstructionType::BufferStoreFormatD16HiX ? 1u : component & 1u;
			values += emit_gen5_d16_store_component(spirv, value.value, component, half, tag);
			value_ids += String8::FromPrintf(" %%gen5_mubuf_store_u%u_%s", component, tag.c_str());
			continue;
		}
		values += String8::FromPrintf("%%gen5_mubuf_store_f%u_%s = OpLoad %%float %%%s\n"
		                              "%%gen5_mubuf_store_u%u_%s = OpBitcast %%uint %%gen5_mubuf_store_f%u_%s\n",
		                              component, tag.c_str(), value.value.c_str(), component, tag.c_str(), component, tag.c_str());
		value_ids += String8::FromPrintf(" %%gen5_mubuf_store_u%u_%s", component, tag.c_str());
	}

	BufferAddressSetup address_setup;
	// A V# without records writes nothing (RDNA2 ISA 8.1.5).
	if (!emit_buffer_address_setup(spirv, inst, instruction_index, 0, components * 4u, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup, true))
	{
		return false;
	}
	String8 enable_source;
	String8 enable_condition = String8::FromPrintf("%%gen5_mubuf_store_active_%s", tag.c_str());
	if (!address_setup.access_enabled.IsEmpty())
	{
		enable_source = String8("        %gen5_mubuf_store_enabled_<tag> = OpLogicalAnd %bool %gen5_mubuf_store_active_<tag> <access_enabled>\n")
		                    .ReplaceStr("<tag>", tag)
		                    .ReplaceStr("<access_enabled>", address_setup.access_enabled);
		enable_condition = String8::FromPrintf("%%gen5_mubuf_store_enabled_%s", tag.c_str());
	}

	*dst_source += String8(R"(
<address_setup>
        %gen5_mubuf_store_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_mubuf_store_active_<tag> = OpINotEqual %bool %gen5_mubuf_store_exec_<tag> %uint_0
<enable_source>
               OpSelectionMerge %gen5_mubuf_store_merge_<tag> None
               OpBranchConditional <enable_condition> %gen5_mubuf_store_then_<tag> %gen5_mubuf_store_merge_<tag>
        %gen5_mubuf_store_then_<tag> = OpLabel
        %gen5_mubuf_store_format_u_<tag> = OpShiftRightLogical %uint %buf_addr_desc3_<tag> %uint_12
        %gen5_mubuf_store_format_<tag> = OpBitwiseAnd %uint %gen5_mubuf_store_format_u_<tag> %uint_127
        %gen5_mubuf_store_index_<tag> = OpLoad %int %temp_int_1
        %gen5_mubuf_store_offset_<tag> = OpLoad %int %temp_int_2
        %gen5_mubuf_store_stride_<tag> = OpLoad %int %temp_int_3
        %gen5_mubuf_store_buffer_i_<tag> = OpLoad %int %temp_int_4
        %gen5_mubuf_store_record_<tag> = OpIMul %int %gen5_mubuf_store_index_<tag> %gen5_mubuf_store_stride_<tag>
        %gen5_mubuf_store_address_i_<tag> = OpIAdd %int %gen5_mubuf_store_offset_<tag> %gen5_mubuf_store_record_<tag>
        %gen5_mubuf_store_address_<tag> = OpBitcast %uint %gen5_mubuf_store_address_i_<tag>
        %gen5_mubuf_store_buffer_<tag> = OpBitcast %uint %gen5_mubuf_store_buffer_i_<tag>
<values>        %gen5_mubuf_store_values_<tag> = OpCompositeConstruct %v4uint<value_ids>
        %gen5_mubuf_store_words_<tag> = OpFunctionCall %v4uint %gen5_buffer_format_encode %gen5_mubuf_store_values_<tag> %gen5_mubuf_store_format_<tag> %buf_addr_desc3_<tag>
        %gen5_mubuf_store_bytes_<tag> = OpFunctionCall %uint %gen5_buffer_format_bytes %gen5_mubuf_store_format_<tag>
        %gen5_mubuf_store_<tag> = OpFunctionCall %void %gen5_buffer_store_words %gen5_mubuf_store_buffer_<tag> %gen5_mubuf_store_address_<tag> %gen5_mubuf_store_bytes_<tag> %gen5_mubuf_store_words_<tag>
               OpBranch %gen5_mubuf_store_merge_<tag>
        %gen5_mubuf_store_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<enable_source>", enable_source)
	                   .ReplaceStr("<enable_condition>", enable_condition)
	                   .ReplaceStr("<values>", values)
	                   .ReplaceStr("<value_ids>", value_ids)
	                   .ReplaceStr("<tag>", tag);
	return true;
}

// BUFFER_LOAD_USHORT: the zero-extended halfword at the raw buffer address;
// an access outside the record reads zero, as for the byte load.
KYTY_RECOMPILER_FUNC(Recompile_BufferLoadUshort_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_buffer_load_ushort(spirv, inst, static_cast<int>(index), dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0 || !Config::IsNextGen())
	{
		return false;
	}
	const auto dst           = operand_variable_to_str(inst.dst);
	const auto zero_float_id = spirv->GetConstantFloat(0.0f);
	if (dst.type != SpirvType::Float || zero_float_id == "unknown_float_constant")
	{
		return false;
	}
	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 2u, BufferAddressRangeCheck::GuestBounds, &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}
	*dst_source += String8(R"(
<address_setup>
               OpSelectionMerge %gen5_raw_ushort_merge_<tag> None
               OpBranchConditional <access_enabled> %gen5_raw_ushort_then_<tag> %gen5_raw_ushort_oob_<tag>
        %gen5_raw_ushort_then_<tag> = OpLabel
%gen5_raw_ushort_<tag> = OpFunctionCall %void %buffer_load_ushort %temp_uint_0 %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
%gen5_raw_ushort_value_<tag> = OpLoad %uint %temp_uint_0
<extend>
%gen5_raw_ushort_float_<tag> = OpBitcast %float %gen5_raw_ushort_result_<tag>
               OpStore %<dst> %gen5_raw_ushort_float_<tag>
               OpBranch %gen5_raw_ushort_merge_<tag>
        %gen5_raw_ushort_oob_<tag> = OpLabel
               OpStore %<dst> %<zero>
               OpBranch %gen5_raw_ushort_merge_<tag>
        %gen5_raw_ushort_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<extend>", buffer_load_sign_extend(inst, "gen5_raw_ushort", 16u))
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<tag>", String8::FromPrintf("%u_0", index))
	                   .ReplaceStr("<zero>", zero_float_id)
	                   .ReplaceStr("<dst>", dst.value);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferLoadUbyte_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_buffer_load_ubyte(spirv, inst, static_cast<int>(index), dst_source);
	}
	// Only the Gen5 path below sign-extends.
	if (inst.type == ShaderInstructionType::BufferLoadSbyte && !Config::IsNextGen()) { return false; }
	const auto* bind_info = spirv->GetBindInfo();

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			const auto dst = operand_variable_to_str(inst.dst);
			if (dst.type != SpirvType::Float)
			{
				return false;
			}
			const auto zero_float_id = spirv->GetConstantFloat(0.0f);
			if (zero_float_id == "unknown_float_constant")
			{
				return false;
			}
			const auto zero_float = String8::FromPrintf("%%%s", zero_float_id.c_str());
			BufferAddressSetup address_setup;
			if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, 1u, BufferAddressRangeCheck::GuestBounds,
			                               &address_setup) ||
			    address_setup.access_enabled.IsEmpty())
			{
				return false;
			}
			const auto tag = String8::FromPrintf("%u_0", index);
			*dst_source += String8(R"(
<address_setup>
               OpSelectionMerge %gen5_raw_ubyte_merge_<tag> None
               OpBranchConditional <access_enabled> %gen5_raw_ubyte_then_<tag> %gen5_raw_ubyte_oob_<tag>
        %gen5_raw_ubyte_then_<tag> = OpLabel
%gen5_raw_ubyte_<tag> = OpFunctionCall %void %buffer_load_ubyte %temp_uint_0 %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
%gen5_raw_ubyte_value_<tag> = OpLoad %uint %temp_uint_0
<extend>
%gen5_raw_ubyte_float_<tag> = OpBitcast %float %gen5_raw_ubyte_result_<tag>
               OpStore %<dst> %gen5_raw_ubyte_float_<tag>
               OpBranch %gen5_raw_ubyte_merge_<tag>
        %gen5_raw_ubyte_oob_<tag> = OpLabel
               OpStore %<dst> <zero>
               OpBranch %gen5_raw_ubyte_merge_<tag>
        %gen5_raw_ubyte_merge_<tag> = OpLabel
)")
			                   .ReplaceStr("<extend>", buffer_load_sign_extend(inst, "gen5_raw_ubyte", 8u))
			                   .ReplaceStr("<address_setup>", address_setup.source)
			                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
			                   .ReplaceStr("<tag>", tag)
			                   .ReplaceStr("<zero>", zero_float)
			                   .ReplaceStr("<dst>", dst.value);
			return true;
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value   = operand_variable_to_str(inst.dst);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_load_ubyte %temp_uint_0 %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
        %t111_<index> = OpLoad %uint %temp_uint_0
        %t112_<index> = OpBitcast %float %t111_<index>
               OpStore %<dst> %t112_<index>
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<dst>", dst_value.value);

		return true;
	}

	return false;
}

static bool emit_gen5_buffer_load_lds(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, String8* dst_source);

KYTY_RECOMPILER_FUNC(Recompile_BufferLoadDword)
{
	const auto& inst      = code.GetInstructions().At(index);
	if ((inst.buffer_flags & 1u) != 0)
	{
		return emit_gen5_buffer_load_lds(spirv, inst, static_cast<int>(index), dst_source);
	}
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();

	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_buffer_load(spirv, inst, static_cast<int>(index), 1, 4u, dst_source);
	}
	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_load(spirv, inst, static_cast<int>(index), 1, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		const bool has_vgpr_offset = inst.format == ShaderInstructionFormat::Vdata1Vaddr2SvSoffsOffenIdxen;
		if (!has_vgpr_offset && inst.format != ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !has_vgpr_offset && inst.format != ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen condition ignored (continuing)\n"); }

		auto dst_value   = operand_variable_to_str(inst.dst);
		auto src0_index  = buffer_index_variable_to_str(inst);
		auto src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto src1_value1 = operand_variable_to_str(inst.src[1], 1);
		// auto   src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset    = GetBufferOffsetIntConstant(spirv, inst.src[2]);
		String8 index_str = String8::FromPrintf("%u", index);

		if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_index.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_index.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		// EXIT_NOT_IMPLEMENTED(src1_value3.type != SpirvType::Uint);

		String8 load_offset = R"(
               OpStore %temp_int_2 %<offset>
)";
		if (has_vgpr_offset)
		{
			auto src0_offset = operand_variable_to_str(inst.src[0], 0);
			if (src0_offset.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_offset.type != SpirvType::Float condition ignored (continuing)\n"); }
			load_offset = R"(
       %to100_<index> = OpLoad %float %<src0_offset>
       %to101_<index> = OpBitcast %int %to100_<index>
       %to102_<index> = OpIAdd %int %to101_<index> %<offset>
               OpStore %temp_int_2 %to102_<index>
)";
			load_offset = load_offset.ReplaceStr("<src0_offset>", src0_offset.value);
		}
		load_offset = load_offset.ReplaceStr("<offset>", offset).ReplaceStr("<index>", index_str);

		// TODO() check VSKIP
		// TODO() check EXEC

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0_index>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
        <load_offset>
		;%t206_<index> = OpLoad %uint %<src1_value3>
        ;%t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        ;%t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        ;%t211_<index> = OpBitcast %int %t210_<index>
        ;       OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %buffer_load_float1 %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", index_str)
		                   .ReplaceStr("<src0_index>", src0_index.value)
		                   .ReplaceStr("<load_offset>", load_offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   //.ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value.value);

		return true;
	}

	return false;
}

// buffer_load_dwordx2: two raw dwords at consecutive addresses (offset, offset+4).
KYTY_RECOMPILER_FUNC(Recompile_BufferLoadDwordx2_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();

	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_buffer_load(spirv, inst, static_cast<int>(index), 2, 8u, dst_source);
	}
	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_load(spirv, inst, static_cast<int>(index), 2, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (dst_value1.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value1.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_load_float1 %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
        %t200_<index> = OpLoad %int %temp_int_2
        %t201_<index> = OpIAdd %int %t200_<index> %int_4
               OpStore %temp_int_2 %t201_<index>
        %t210_<index> = OpFunctionCall %void %buffer_load_float1 %<p1> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value);

		return true;
	}

	return false;
}

// buffer_load_dwordx4: four raw dwords via existing buffer_load_float4 helper.
KYTY_RECOMPILER_FUNC(Recompile_BufferLoadDwordx4_Vdata4VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();

	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_buffer_load(spirv, inst, static_cast<int>(index), 4, 16u, dst_source);
	}
	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_load(spirv, inst, static_cast<int>(index), 4, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_load_float4 %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value);

		return true;
	}

	return false;
}

// buffer_load_dwordx3: three consecutive raw dwords via three float1 loads.
KYTY_RECOMPILER_FUNC(Recompile_BufferLoadDwordx3_Vdata3VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();

	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_buffer_load(spirv, inst, static_cast<int>(index), 3, 12u, dst_source);
	}
	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_load(spirv, inst, static_cast<int>(index), 3, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_load_float1 %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
        %t200_<index> = OpLoad %int %temp_int_2
        %t201_<index> = OpIAdd %int %t200_<index> %int_4
               OpStore %temp_int_2 %t201_<index>
        %t210_<index> = OpFunctionCall %void %buffer_load_float1 %<p1> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
        %t220_<index> = OpLoad %int %temp_int_2
        %t221_<index> = OpIAdd %int %t220_<index> %int_4
               OpStore %temp_int_2 %t221_<index>
        %t230_<index> = OpFunctionCall %void %buffer_load_float1 %<p2> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferLoadFormatX_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_typed_buffer_load(spirv, inst, static_cast<int>(index), 1u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_mubuf_format_load(spirv, inst, static_cast<int>(index), 1, dst_source);
		}

		// EXIT_NOT_IMPLEMENTED(!operand_is_variable(inst.src[0]));
		// EXIT_NOT_IMPLEMENTED(!operand_is_variable(inst.dst));
		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value   = operand_variable_to_str(inst.dst);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		auto    src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value3.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value3.type != SpirvType::Uint condition ignored (continuing)\n"); }

		// TODO() check VSKIP
		// TODO() check EXEC

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
		%t206_<index> = OpLoad %uint %<src1_value3>
        %t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        %t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        %t211_<index> = OpBitcast %int %t210_<index>
               OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %tbuffer_load_format_x %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferLoadFormatXy_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_typed_buffer_load(spirv, inst, static_cast<int>(index), 2u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num <= 0 || !Config::IsNextGen())
	{
		return false;
	}
	return emit_gen5_mubuf_format_load(spirv, inst, static_cast<int>(index), 2, dst_source);
}

// buffer_load_format_xyz: Gen5 unified format 74 is R32G32B32_SFLOAT. The
// xyzw helper rejects 74 (it only allows 75-77 / 119), so RGB32F vertex
// streams that are not remapped to Fetch must use this 3-component path.
KYTY_RECOMPILER_FUNC(Recompile_BufferLoadFormatXyz_Vdata3VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_typed_buffer_load(spirv, inst, static_cast<int>(index), 3u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num <= 0 || !Config::IsNextGen())
	{
		return false;
	}
	return emit_gen5_mubuf_format_load(spirv, inst, static_cast<int>(index), 3, dst_source);
}

// buffer_load_format_xyzw v[0:3], v4, s[0:3], 0, idxen — same addressing as
// BufferLoadFormatX but four-component destination (captured post-menu load).
// Components of a BUFFER_LOAD_FORMAT_D16 or BUFFER_STORE_FORMAT_D16 instruction.
static uint32_t buffer_format_d16_components(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::BufferLoadFormatD16X:
		case ShaderInstructionType::BufferLoadFormatD16HiX:
		case ShaderInstructionType::BufferStoreFormatD16X:
		case ShaderInstructionType::BufferStoreFormatD16HiX: return 1;
		case ShaderInstructionType::BufferLoadFormatD16Xy:
		case ShaderInstructionType::BufferStoreFormatD16Xy: return 2;
		case ShaderInstructionType::BufferLoadFormatD16Xyz:
		case ShaderInstructionType::BufferStoreFormatD16Xyz: return 3;
		default: return 4;
	}
}

KYTY_RECOMPILER_FUNC(Recompile_BufferLoadFormatD16_VdataVaddrSvSoffsIdxen)
{
	const auto&    inst       = code.GetInstructions().At(index);
	const uint32_t components = buffer_format_d16_components(inst.type);
	if (!ShaderInstructionLoweringPreconditions(inst) || !Config::IsNextGen())
	{
		return false;
	}
	if (buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_typed_buffer_load(spirv, inst, static_cast<int>(index), components, dst_source, true);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num <= 0)
	{
		return false;
	}
	return emit_gen5_mubuf_format_load(spirv, inst, static_cast<int>(index), components, dst_source, true);
}

KYTY_RECOMPILER_FUNC(Recompile_BufferLoadFormatXyzw_Vdata4VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	if (Config::IsNextGen() && buffer_descriptor_is_runtime(spirv, inst) && spirv->UsesGuestDeviceAddress())
	{
		return emit_guest_typed_buffer_load(spirv, inst, static_cast<int>(index), 4u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_mubuf_format_load(spirv, inst, static_cast<int>(index), 4, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		auto    src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value3.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value3.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t206_<index> = OpLoad %uint %<src1_value3>
        %t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        %t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        %t211_<index> = OpBitcast %int %t210_<index>
               OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %tbuffer_load_format_xyzw %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value);

		return true;
	}

	return false;
}

// BUFFER_STORE_BYTE / BUFFER_STORE_SHORT store VDATA[7:0] / VDATA[15:0] at the
// raw buffer address (RDNA2 ISA 12.14). Lanes may write neighbouring bytes of one
// dword, so the store goes through the word helper that merges partial dwords
// with atomics. A V# without records writes nothing.
KYTY_RECOMPILER_FUNC(Recompile_BufferStoreByte_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		const uint32_t bytes = inst.type == ShaderInstructionType::BufferStoreShort ? 2u : 1u;
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 1, bytes, dst_source);
	}
	if (!Config::IsNextGen() || bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}
	const auto value = operand_variable_to_str(inst.dst);
	if (value.type != SpirvType::Float)
	{
		return false;
	}
	const uint32_t bytes = inst.type == ShaderInstructionType::BufferStoreShort ? 2u : 1u;
	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, static_cast<int>(index), 0, bytes, BufferAddressRangeCheck::GuestBounds,
	                               &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}
	const auto bytes_id = spirv->GetConstantUint(bytes);
	if (bytes_id == "unknown_uint_constant")
	{
		return false;
	}
	*dst_source += String8(R"(
<address_setup>
        %gen5_narrow_store_exec_<tag> = OpLoad %uint %exec_lo
        %gen5_narrow_store_active_<tag> = OpINotEqual %bool %gen5_narrow_store_exec_<tag> %uint_0
        %gen5_narrow_store_enabled_<tag> = OpLogicalAnd %bool %gen5_narrow_store_active_<tag> <access_enabled>
               OpSelectionMerge %gen5_narrow_store_merge_<tag> None
               OpBranchConditional %gen5_narrow_store_enabled_<tag> %gen5_narrow_store_then_<tag> %gen5_narrow_store_merge_<tag>
        %gen5_narrow_store_then_<tag> = OpLabel
        %gen5_narrow_store_f_<tag> = OpLoad %float %<value>
        %gen5_narrow_store_u_<tag> = OpBitcast %uint %gen5_narrow_store_f_<tag>
        %gen5_narrow_store_words_<tag> = OpCompositeConstruct %v4uint %gen5_narrow_store_u_<tag> %uint_0 %uint_0 %uint_0
        %gen5_narrow_store_<tag> = OpFunctionCall %void %gen5_buffer_store_words <buffer_index> <byte_offset> %<bytes> %gen5_narrow_store_words_<tag>
               OpBranch %gen5_narrow_store_merge_<tag>
        %gen5_narrow_store_merge_<tag> = OpLabel
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<buffer_index>", address_setup.buffer_index)
	                   .ReplaceStr("<byte_offset>", address_setup.byte_offset)
	                   .ReplaceStr("<bytes>", bytes_id)
	                   .ReplaceStr("<value>", value.value)
	                   .ReplaceStr("<tag>", String8::FromPrintf("%u_0", index));
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferStoreDword_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 1, 4u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_store(spirv, inst, static_cast<int>(index), 1, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		const bool has_vgpr_offset = inst.format == ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen;
		if (!has_vgpr_offset && inst.format != ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !has_vgpr_offset && inst.format != ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen condition ignored (continuing)\n"); }

		auto dst_value   = operand_variable_to_str(inst.dst);
		auto src0_value  = operand_variable_to_str(inst.src[0]);
		auto src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto src1_value1 = operand_variable_to_str(inst.src[1], 1);
		// auto   src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		// EXIT_NOT_IMPLEMENTED(src1_value3.type != SpirvType::Uint);

		// TODO() check VSKIP

		String8 address_setup = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
               OpStore %temp_int_2 %<offset>
)";
		if (has_vgpr_offset)
		{
			address_setup = R"(
               OpStore %temp_int_1 %int_0
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
        %t102_<index> = OpIAdd %int %t101_<index> %<offset>
               OpStore %temp_int_2 %t102_<index>
)";
		}

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel

        <address_setup>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
		;%t206_<index> = OpLoad %uint %<src1_value3>
        ;%t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        ;%t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        ;%t211_<index> = OpBitcast %int %t210_<index>
        ;       OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %buffer_store_float1 %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4

               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<address_setup>", address_setup)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   //.ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value.value);

		return true;
	}

	return false;
}

// buffer_store_dwordx2: two raw dwords via buffer_store_float2.
KYTY_RECOMPILER_FUNC(Recompile_BufferStoreDwordx2_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 2, 4u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_store(spirv, inst, static_cast<int>(index), 2, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_store_float2 %<p0> %<p1> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value);

		return true;
	}

	return false;
}

// buffer_store_dwordx4: four raw dwords via buffer_store_float4.
KYTY_RECOMPILER_FUNC(Recompile_BufferStoreDwordx4_Vdata4VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 4, 4u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_store(spirv, inst, static_cast<int>(index), 4, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_store_float4 %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value);

		return true;
	}

	return false;
}

// buffer_store_dwordx3: three consecutive raw dwords via three float1 stores.
KYTY_RECOMPILER_FUNC(Recompile_BufferStoreDwordx3_Vdata3VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 3, 4u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_raw_buffer_store(spirv, inst, static_cast<int>(index), 3, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
        %t110_<index> = OpFunctionCall %void %buffer_store_float1 %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
        %t200_<index> = OpLoad %int %temp_int_2
        %t201_<index> = OpIAdd %int %t200_<index> %int_4
               OpStore %temp_int_2 %t201_<index>
        %t210_<index> = OpFunctionCall %void %buffer_store_float1 %<p1> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
        %t220_<index> = OpLoad %int %temp_int_2
        %t221_<index> = OpIAdd %int %t220_<index> %int_4
               OpStore %temp_int_2 %t221_<index>
        %t230_<index> = OpFunctionCall %void %buffer_store_float1 %<p2> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferStoreFormatX_Vdata1VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 1, 0u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_mubuf_format_store(spirv, inst, static_cast<int>(index), 1, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value   = operand_variable_to_str(inst.dst);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		auto    src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value3.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value3.type != SpirvType::Uint condition ignored (continuing)\n"); }

		// TODO() check VSKIP

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel

        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
		%t206_<index> = OpLoad %uint %<src1_value3>
        %t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        %t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        %t211_<index> = OpBitcast %int %t210_<index>
               OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %tbuffer_store_format_x %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5

               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferStoreFormatXy_Vdata2VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 2, 0u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_mubuf_format_store(spirv, inst, static_cast<int>(index), 2, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		auto    src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value3.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value3.type != SpirvType::Uint condition ignored (continuing)\n"); }

		// TODO() check VSKIP

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel

        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
		%t206_<index> = OpLoad %uint %<src1_value3>
        %t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        %t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        %t211_<index> = OpBitcast %int %t210_<index>
               OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %tbuffer_store_format_xy %<p0> %<p1> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5

               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_BufferStoreFormatD16_VdataVaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (!ShaderInstructionLoweringPreconditions(inst) || !Config::IsNextGen() || bind_info == nullptr ||
	    bind_info->storage_buffers.buffers_num <= 0)
	{
		return false;
	}
	return emit_gen5_mubuf_format_store(spirv, inst, static_cast<int>(index), buffer_format_d16_components(inst.type), dst_source, true);
}

KYTY_RECOMPILER_FUNC(Recompile_BufferStoreFormatXyzw_Vdata4VaddrSvSoffsIdxen)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!ShaderInstructionLoweringPreconditions(inst)) { return false; }
	const auto* bind_info = spirv->GetBindInfo();
	if (buffer_store_is_guest_addressed(spirv, inst))
	{
		return emit_guest_buffer_store(spirv, inst, static_cast<int>(index), 4, 0u, dst_source);
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_mubuf_format_store(spirv, inst, static_cast<int>(index), 4, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		auto    src1_value3 = operand_variable_to_str(inst.src[1], 3);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (dst_value1.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value1.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (dst_value2.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value2.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (dst_value3.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value3.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value3.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value3.type != SpirvType::Uint condition ignored (continuing)\n"); }

		static const char* text = R"(
        %exec_lo_u_<index> = OpLoad %uint %exec_lo
        %exec_hi_u_<index> = OpLoad %uint %exec_hi ; unused
        %exec_lo_b_<index> = OpINotEqual %bool %exec_lo_u_<index> %uint_0
               OpSelectionMerge %t278_<index> None
               OpBranchConditional %exec_lo_b_<index> %t277_<index> %t278_<index>
		%t277_<index> = OpLabel

        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
		%t206_<index> = OpLoad %uint %<src1_value3>
        %t208_<index> = OpShiftRightLogical %uint %t206_<index> %int_12
        %t210_<index> = OpBitwiseAnd %uint %t208_<index> %uint_127
        %t211_<index> = OpBitcast %int %t210_<index>
               OpStore %temp_int_5 %t211_<index>
        %t110_<index> = OpFunctionCall %void %tbuffer_store_format_xyzw %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5

               OpBranch %t278_<index>
        %t278_<index> = OpLabel
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<src1_value3>", src1_value3.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value);

		return true;
	}

	return false;
}

String8 Spirv::EmitGdsCounterPointer(uint16_t byte_offset, const String8& prefix) const
{
	// M0[31:16] and the instruction offset are bytes; the storage array holds dwords.
	const char* p = prefix.c_str();
	return String8::FromPrintf("%%%s_m0 = OpLoad %%uint %%m0\n"
	                           "%%%s_base = OpShiftRightLogical %%uint %%%s_m0 %%%s\n"
	                           "%%%s_byte = OpIAdd %%uint %%%s_base %%%s\n"
	                           "%%%s_index = OpShiftRightLogical %%uint %%%s_byte %%%s\n"
	                           "%%%s_ptr = OpAccessChain %%_ptr_StorageBuffer_uint %%gds %%int_0 %%%s_index\n",
	                           p, p, p, GetConstantUint(16u).c_str(), p, p, GetConstantUint(byte_offset).c_str(), p, p,
	                           GetConstantUint(2u).c_str(), p, p);
}

static bool EmitOrdinaryNativeGdsAppend(const ShaderInstruction& inst, uint32_t index, Spirv* spirv, String8* dst_source)
{
	const auto* bind_info = spirv == nullptr ? nullptr : spirv->GetBindInfo();
	if (spirv == nullptr || dst_source == nullptr || bind_info == nullptr || bind_info->gds_pointers.pointers_num <= 0 ||
	    bind_info->gds_pointers.binding_index < 0 || !spirv->NativeComputeWaveLayoutIsValid() ||
	    (inst.type != ShaderInstructionType::DsAppend && inst.type != ShaderInstructionType::DsConsume) ||
	    inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1)
	{
		return false;
	}

	const auto destination = operand_variable_to_str(inst.dst);
	if (destination.type != SpirvType::Float || destination.value.IsEmpty())
	{
		return false;
	}

	const auto zero           = spirv->GetConstantUint(0u);
	const auto device_scope   = spirv->GetConstantUint(1u);
	const auto subgroup_scope = spirv->GetConstantUint(3u);
	if (zero.IsEmpty() || device_scope.IsEmpty() || subgroup_scope.IsEmpty() || zero == "unknown_uint_constant" ||
	    device_scope == "unknown_uint_constant" || subgroup_scope == "unknown_uint_constant")
	{
		return false;
	}

	const auto tag    = String8::FromPrintf("gds_exec_%u", index);
	const auto atomic = inst.type == ShaderInstructionType::DsAppend ? "OpAtomicIAdd" : "OpAtomicISub";
	const auto id     = [](const String8& name) { return String8::FromPrintf("%%%s", name.c_str()); };
	String8    source;
	// EXEC is wave-uniform here; count both words to obtain the wave's single counter delta.
	source += String8::FromPrintf("%%%s_lo = OpLoad %%uint %%packed_exec_lo\n", tag.c_str());
	source += String8::FromPrintf("%%%s_hi = OpLoad %%uint %%packed_exec_hi\n", tag.c_str());
	source += String8::FromPrintf("%%%s_count_lo = OpBitCount %%uint %%%s_lo\n", tag.c_str(), tag.c_str());
	source += String8::FromPrintf("%%%s_count_hi = OpBitCount %%uint %%%s_hi\n", tag.c_str(), tag.c_str());
	source += String8::FromPrintf("%%%s_count = OpIAdd %%uint %%%s_count_lo %%%s_count_hi\n", tag.c_str(), tag.c_str(), tag.c_str());
	// A split wave's lower half performs the wave's single update.
	source += spirv->UsesSplitComputeWave()
	              ? String8::FromPrintf("%%%s_elected = OpFunctionCall %%bool %%split_leader\n", tag.c_str())
	              : String8::FromPrintf("%%%s_elected = OpGroupNonUniformElect %%bool %%%s\n", tag.c_str(), subgroup_scope.c_str());
	source += String8::FromPrintf("%%%s_has_active = OpINotEqual %%bool %%%s_count %s\n", tag.c_str(), tag.c_str(), id(zero).c_str());
	source +=
	    String8::FromPrintf("%%%s_do_atomic = OpLogicalAnd %%bool %%%s_elected %%%s_has_active\n", tag.c_str(), tag.c_str(), tag.c_str());
	// Keep pointer construction and the RMW inside the elected, nonempty arm so empty EXEC has no GDS access.
	source += String8::FromPrintf("               OpSelectionMerge %%%s_atomic_merge None\n"
	                              "               OpBranchConditional %%%s_do_atomic %%%s_atomic_do %%%s_atomic_skip\n"
	                              "%%%s_atomic_do = OpLabel\n",
	                              tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str());
	source += spirv->EmitGdsCounterPointer(inst.ds_offset, tag);
	source += String8::FromPrintf("%%%s_old_leader = %s %%uint %%%s_ptr %%%s %%%s %%%s_count\n", tag.c_str(), atomic, tag.c_str(),
	                              device_scope.c_str(), zero.c_str(), tag.c_str());
	source += String8::FromPrintf("               OpBranch %%%s_atomic_merge\n", tag.c_str());
	source += String8::FromPrintf("%%%s_atomic_skip = OpLabel\n", tag.c_str());
	source += String8::FromPrintf("               OpBranch %%%s_atomic_merge\n", tag.c_str());
	source += String8::FromPrintf("%%%s_atomic_merge = OpLabel\n", tag.c_str());
	source += String8::FromPrintf("%%%s_old = OpPhi %%uint %%%s_old_leader %%%s_atomic_do %%%s %%%s_atomic_skip\n", tag.c_str(),
	                              tag.c_str(), tag.c_str(), zero.c_str(), tag.c_str());
	// Reconverge before broadcasting the old counter, then preserve inactive destination VGPRs.
	source += spirv->UsesSplitComputeWave()
	              ? String8::FromPrintf("%%%s_broadcast = OpFunctionCall %%uint %%split_first %%%s_old\n", tag.c_str(), tag.c_str())
	              : String8::FromPrintf("%%%s_broadcast = OpGroupNonUniformBroadcastFirst %%uint %%%s %%%s_old\n", tag.c_str(),
	                                    subgroup_scope.c_str(), tag.c_str());
	source += "               OpMemoryBarrier %uint_1 %uint_72\n";
	source += String8::FromPrintf("%%%s_exec_lane = OpLoad %%uint %%exec_lane_lo\n", tag.c_str());
	source += String8::FromPrintf("%%%s_active = OpINotEqual %%bool %%%s_exec_lane %s\n", tag.c_str(), tag.c_str(), id(zero).c_str());
	source += String8::FromPrintf("%%%s_previous = OpLoad %%float %%%s\n", tag.c_str(), destination.value.c_str());
	source += String8::FromPrintf("%%%s_previous_bits = OpBitcast %%uint %%%s_previous\n", tag.c_str(), tag.c_str());
	source += String8::FromPrintf("%%%s_selected = OpSelect %%uint %%%s_active %%%s_broadcast %%%s_previous_bits\n", tag.c_str(),
	                              tag.c_str(), tag.c_str(), tag.c_str());
	source += String8::FromPrintf("%%%s_result = OpBitcast %%float %%%s_selected\n", tag.c_str(), tag.c_str());
	source += String8::FromPrintf("               OpStore %%%s %%%s_result\n", destination.value.c_str(), tag.c_str());
	*dst_source += source;
	return true;
}

// A pixel ds_append/ds_consume under the launch EXEC of a partially populated wave: the subgroup's valid
// pixels are the wave's active lanes, so one of them updates the counter by their count and every valid
// pixel receives its previous value. A helper's atomic has no effect, so the leader is a valid pixel.
static bool EmitFragmentGdsAppend(const ShaderCode& code, const ShaderInstruction& inst, uint32_t index, Spirv* spirv,
                                  String8* dst_source)
{
	const auto* bind_info = spirv->GetBindInfo();
	if (dst_source == nullptr || bind_info == nullptr || bind_info->gds_pointers.binding_index < 0 ||
	    !spirv->UsesFragmentPartialWave() || index >= ShaderLaunchExecEnd(code) || inst.dst.type != ShaderOperandType::Vgpr ||
	    inst.dst.size != 1)
	{
		return false;
	}
	const auto destination = operand_variable_to_str(inst.dst);
	if (destination.type != SpirvType::Float || destination.value.IsEmpty()) { return false; }

	const auto tag = String8::FromPrintf("gds_pixel_%u", index);
	// The leader's lane is the same in every invocation, so the shuffle reads one value.
	static const char* text = R"(
%<t>_count = OpGroupNonUniformBallotBitCount %uint %uint_3 Reduce %<t>_ballot
%<t>_leader = OpGroupNonUniformBallotFindLSB %uint %uint_3 %<t>_ballot
%<t>_lane = OpLoad %uint %gl_SubgroupInvocationID
%<t>_is_leader = OpIEqual %bool %<t>_lane %<t>_leader
%<t>_do_atomic = OpLogicalAnd %bool %<t>_is_leader %<t>_ballot_valid
OpSelectionMerge %<t>_atomic_merge None
OpBranchConditional %<t>_do_atomic %<t>_atomic_do %<t>_atomic_skip
%<t>_atomic_do = OpLabel
<pointer>
%<t>_old_leader = <atomic> %uint %<t>_ptr %uint_1 %uint_0 %<t>_count
OpBranch %<t>_atomic_merge
%<t>_atomic_skip = OpLabel
OpBranch %<t>_atomic_merge
%<t>_atomic_merge = OpLabel
%<t>_old = OpPhi %uint %<t>_old_leader %<t>_atomic_do %uint_0 %<t>_atomic_skip
%<t>_broadcast = OpGroupNonUniformShuffle %uint %uint_3 %<t>_old %<t>_leader
%<t>_previous = OpLoad %float %<dst>
%<t>_previous_bits = OpBitcast %uint %<t>_previous
%<t>_selected = OpSelect %uint %<t>_ballot_valid %<t>_broadcast %<t>_previous_bits
%<t>_result = OpBitcast %float %<t>_selected
OpStore %<dst> %<t>_result
)";
	*dst_source += spirv->NativeValidPixelBallot(tag + "_ballot") +
	               String8(text)
	                   .ReplaceStr("<pointer>", spirv->EmitGdsCounterPointer(inst.ds_offset, tag))
	                   .ReplaceStr("<atomic>", inst.type == ShaderInstructionType::DsAppend ? "OpAtomicIAdd" : "OpAtomicISub")
	                   .ReplaceStr("<dst>", destination.value)
	                   .ReplaceStr("<t>", tag);
	return true;
}

static bool EmitGdsAppend(const ShaderCode& code, uint32_t index, Spirv* spirv, String8* dst_source)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->gds_pointers.pointers_num <= 0) { return false; }
	// The fragment transport runs the pixel program as a split guest wave with an architectural EXEC.
	return code.GetType() == ShaderType::Pixel && !spirv->UsesFragmentCompute()
	           ? EmitFragmentGdsAppend(code, inst, index, spirv, dst_source)
	           : EmitOrdinaryNativeGdsAppend(inst, index, spirv, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_DsAppend_VdstGds)
{
	return EmitGdsAppend(code, index, spirv, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_DsConsume_VdstGds)
{
	return EmitGdsAppend(code, index, spirv, dst_source);
}

// One compute invocation is one guest lane. The store lands at M0.base + ADDR +
// offset in bytes (M0 = {base[31:16], size[15:0]}). ADDR + offset beyond
// M0.size, a misaligned address or one outside the host GDS window is a memory
// violation on hardware; the store is dropped so the host buffer stays in bounds.
KYTY_RECOMPILER_FUNC(Recompile_DsWriteB32_VaddrVdataOffsetGds)
{
	const auto& inst = code.GetInstructions().At(index);
	const auto* bind = spirv->GetBindInfo();
	if (spirv->GetCsInputInfo() == nullptr || bind == nullptr || !bind->gds_pointers.memory_used ||
	    !ShaderComputeWaveGdsWriteSupported(inst))
	{
		return false;
	}
	const auto offset = spirv->GetConstantUint(inst.ds_offset);
	const auto mask   = spirv->GetConstantUint(0xffffu);
	const auto shift  = spirv->GetConstantUint(16u);
	const auto window = spirv->GetConstantUint(static_cast<uint32_t>(kGraphicsGdsDwords));
	for (const auto* constant: {&offset, &mask, &shift, &window})
	{
		if (*constant == "unknown_uint_constant")
		{
			return false;
		}
	}

	const auto tag  = String8::FromPrintf("gds_write_%u", index);
	const auto body = String8(R"(
%<t>_m0 = OpLoad %uint %m0
%<t>_base = OpShiftRightLogical %uint %<t>_m0 %<shift>
%<t>_size = OpBitwiseAnd %uint %<t>_m0 %<mask>
%<t>_address_f = OpLoad %float %<address>
%<t>_address = OpBitcast %uint %<t>_address_f
%<t>_relative = OpIAdd %uint %<t>_address %<offset>
%<t>_address_in = OpULessThan %bool %<t>_address %<t>_size
%<t>_relative_in = OpULessThan %bool %<t>_relative %<t>_size
%<t>_byte = OpIAdd %uint %<t>_base %<t>_relative
%<t>_low_bits = OpBitwiseAnd %uint %<t>_byte %uint_3
%<t>_aligned = OpIEqual %bool %<t>_low_bits %uint_0
%<t>_index = OpShiftRightLogical %uint %<t>_byte %uint_2
%<t>_in_window = OpULessThan %bool %<t>_index %<window>
%<t>_in_m0 = OpLogicalAnd %bool %<t>_address_in %<t>_relative_in
%<t>_in_host = OpLogicalAnd %bool %<t>_aligned %<t>_in_window
%<t>_valid = OpLogicalAnd %bool %<t>_in_m0 %<t>_in_host
               OpSelectionMerge %<t>_merge None
               OpBranchConditional %<t>_valid %<t>_store %<t>_merge
%<t>_store = OpLabel
%<t>_data_f = OpLoad %float %<data>
%<t>_data = OpBitcast %uint %<t>_data_f
%<t>_ptr = OpAccessChain %_ptr_StorageBuffer_uint %gds %int_0 %<t>_index
               OpStore %<t>_ptr %<t>_data
               OpBranch %<t>_merge
%<t>_merge = OpLabel
)")
	                      .ReplaceStr("<address>", operand_variable_to_str(inst.src[0]).value)
	                      .ReplaceStr("<data>", operand_variable_to_str(inst.src[1]).value)
	                      .ReplaceStr("<offset>", offset)
	                      .ReplaceStr("<mask>", mask)
	                      .ReplaceStr("<shift>", shift)
	                      .ReplaceStr("<window>", window)
	                      .ReplaceStr("<t>", tag);
	*dst_source += GateLdsByExec(body, tag);
	return true;
}

namespace {

String8 LdsAddressSnapshot(const String8& address, const String8& tag)
{
	return String8(R"(
%lds_addr_f_<tag> = OpLoad %float %<address>
%lds_addr_u_<tag> = OpBitcast %uint %lds_addr_f_<tag>
)").ReplaceStr("<address>", address).ReplaceStr("<tag>", tag);
}

// Return zero on the out-of-range arm, with both pointer and load dominated by
// the valid-span branch. Explicit else/merge blocks also prevent generic bank
// if-conversion from speculating a Workgroup load.
String8 LdsReadSpan(Spirv* spirv, const ShaderOperand& destination, int first, int count, const String8& tag)
{
	String8 loads;
	String8 results;
	for (int word = 0; word < count; ++word)
	{
		const auto id = String8::FromPrintf("%s_%d", tag.c_str(), word);
		loads += EmitLdsWordPointer(spirv, word, tag);
		loads += String8::FromPrintf("%%lds_data_u_%s = OpLoad %%uint %%lds_ptr_%s\n", id.c_str(), id.c_str());
		results += String8::FromPrintf(
		    "%%lds_result_%s = OpPhi %%uint %%lds_data_u_%s %%lds_read_then_%s %%uint_0 %%lds_read_else_%s\n",
		    id.c_str(), id.c_str(), tag.c_str(), tag.c_str());
	}
	// All Phi instructions must precede the ordinary instructions in the merge.
	for (int word = 0; word < count; ++word)
	{
		const auto id = String8::FromPrintf("%s_%d", tag.c_str(), word);
		const auto dst = operand_variable_to_str(destination, first + word);
		results += String8::FromPrintf("%%lds_data_f_%s = OpBitcast %%float %%lds_result_%s\nOpStore %%%s %%lds_data_f_%s\n",
		                               id.c_str(), id.c_str(), dst.value.c_str(), id.c_str());
	}
	return String8(R"(
               OpSelectionMerge %lds_read_merge_<tag> None
               OpBranchConditional %lds_valid_<tag> %lds_read_then_<tag> %lds_read_else_<tag>
%lds_read_then_<tag> = OpLabel
<loads>
               OpBranch %lds_read_merge_<tag>
%lds_read_else_<tag> = OpLabel
               OpBranch %lds_read_merge_<tag>
%lds_read_merge_<tag> = OpLabel
<results>
)").ReplaceStr("<tag>", tag).ReplaceStr("<loads>", loads).ReplaceStr("<results>", results);
}

} // namespace

KYTY_RECOMPILER_FUNC(Recompile_DsWriteB32_VaddrVdataOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();
	const int   dwords     = inst.src[1].size;
	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto address   = operand_variable_to_str(inst.src[0]);
	const auto index_str = String8::FromPrintf("%u", index);
	String8    body;
	for (int word = 0; word < dwords; word++)
	{
		const auto data = dwords == 1 ? operand_variable_to_str(inst.src[1]) : operand_variable_to_str(inst.src[1], word);
		const auto id   = String8::FromPrintf("%s_%d", index_str.c_str(), word);
		body += EmitLdsWordPointer(spirv, word, index_str);
		body += String8::FromPrintf("        %%lds_data_f_%s = OpLoad %%float %%%s\n"
		                            "        %%lds_data_u_%s = OpBitcast %%uint %%lds_data_f_%s\n"
		                            "               OpStore %%lds_ptr_%s %%lds_data_u_%s\n",
		                            id.c_str(), data.value.c_str(), id.c_str(), id.c_str(), id.c_str(), id.c_str());
	}
	const auto checked = LdsAddressSnapshot(address.value, index_str) +
	                     EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, dwords, index_str) +
	                     GateLdsByBounds(body, index_str);
	*dst_source += GateLdsByExec(checked, index_str);
	return true;
}

// ds_bpermute_b32: the backward lane permute of the gfx10 ISA. Every lane
// gathers the value of the lane its index names, so the result is one
// subgroup shuffle with a per-lane source lane. The index is a byte address
// with the instruction offset added to it and only its bits [6:2] select a
// lane of the same half wave. A source lane that is disabled reads zero.
KYTY_RECOMPILER_FUNC(Recompile_DsBpermuteB32_VdstVsrc0Vsrc1)
{
	const auto& inst = code.GetInstructions().At(index);
	if (inst.src_num != 2 || inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 ||
	    inst.src[0].type != ShaderOperandType::Vgpr || inst.src[1].type != ShaderOperandType::Vgpr ||
	    inst.src[0].dpp || inst.src[1].dpp)
	{
		return false;
	}
	const auto destination = operand_variable_to_str(inst.dst);
	if (destination.type != SpirvType::Float || destination.value.IsEmpty())
	{
		return false;
	}
	const auto index_str = String8::FromPrintf("%u", index);
	const auto tag       = String8("bpermute_") + index_str;
	String8             source;
	if (!operand_load_uint(spirv, inst.src[0], tag + "_index", index_str, &source))
	{
		return false;
	}
	String8 value;
	if (!operand_load_uint(spirv, inst.src[1], tag + "_value", index_str, &value))
	{
		return false;
	}
	// Split compute spreads one guest wave over several host subgroups, so only
	// %split_lane_read reaches another lane per invocation. In wave64 the permute addresses
	// 32 lanes of the current half (ISA 10.4.4), so the guest lane supplies the
	// half and the index only its five low lane bits.
	const bool split = spirv->UsesSplitComputeWave();
	String8     lane;
	if (split)
	{
		lane = String8(R"(
%<t>_lane_bits = OpBitwiseAnd %uint %<t>_shift %uint_31
%<t>_guest = OpLoad %uint %gl_SubgroupInvocationID
%<t>_half = OpBitwiseAnd %uint %<t>_guest %uint_32
%<t>_lane = OpBitwiseOr %uint %<t>_half %<t>_lane_bits
)").ReplaceStr("<t>", tag);
	} else
	{
		lane = String8("%<t>_lane = OpBitwiseAnd %uint %<t>_shift %uint_31\n").ReplaceStr("<t>", tag);
	}
	const auto exchange =
	    split ? String8(R"(
%<t>_own = OpLoad %uint %exec_lane_lo
%<t>_active = OpINotEqual %bool %<t>_own %uint_0
%<t>_published = OpSelect %uint %<t>_active %<t>_value %uint_0
%<t>_result = OpFunctionCall %uint %split_lane_read %<t>_published %<t>_lane
)").ReplaceStr("<t>", tag)
	          : String8(R"(
%<t>_own = OpLoad %uint %exec_lane_lo
%<t>_active = OpINotEqual %bool %<t>_own %uint_0
%<t>_fetch = OpGroupNonUniformShuffle %uint %uint_3 %<t>_value %<t>_lane
%<t>_live = OpGroupNonUniformShuffle %uint %uint_3 %<t>_own %<t>_lane
%<t>_live_bit = OpINotEqual %bool %<t>_live %uint_0
%<t>_result = OpSelect %uint %<t>_live_bit %<t>_fetch %uint_0
)").ReplaceStr("<t>", tag);
	const auto text = String8(R"(
%<t>_offset = OpIAdd %uint %<t>_index %<offset>
%<t>_shift = OpShiftRightLogical %uint %<t>_offset %uint_2
<lane>
<exchange>
%<t>_old_typed = OpLoad %float %<dst>
%<t>_old = OpBitcast %uint %<t>_old_typed
%<t>_stored = OpSelect %uint %<t>_active %<t>_result %<t>_old
%<t>_stored_typed = OpBitcast %float %<t>_stored
OpStore %<dst> %<t>_stored_typed
)")
	                 .ReplaceStr("<t>", tag)
	                 .ReplaceStr("<offset>", spirv->GetConstantUint(inst.ds_offset))
	                 .ReplaceStr("<lane>", lane)
	                 .ReplaceStr("<exchange>", exchange)
	                 .ReplaceStr("<dst>", destination.value);
	*dst_source += source + value + text;
	return true;
}

namespace {

// The source-lane formula of ds_swizzle_b32 (ISA 12.13.1), applied to each half wave. The
// rotate mode wraps inside the 32 lanes, as the ISA's examples show.
enum class DsSwizzleMode
{
	Fft,
	Rotate,
	Quad,
	Bitmask,
};

DsSwizzleMode DsSwizzleModeOf(uint16_t offset)
{
	if (offset >= 0xe000u)
	{
		return DsSwizzleMode::Fft;
	}
	if (offset >= 0xc000u)
	{
		return DsSwizzleMode::Rotate;
	}
	return (offset & 0x8000u) != 0u ? DsSwizzleMode::Quad : DsSwizzleMode::Bitmask;
}

uint32_t DsSwizzleRotation(uint16_t offset)
{
	const uint32_t rotate = (offset >> 5u) & 31u;
	return (offset & 0x400u) != 0u ? (32u - rotate) & 31u : rotate;
}

} // namespace

std::array<uint32_t, 8> ShaderDsSwizzleConstants(uint16_t offset)
{
	const uint32_t mask = offset & 31u;
	switch (DsSwizzleModeOf(offset))
	{
		case DsSwizzleMode::Fft:
			return {27u, static_cast<uint32_t>(__builtin_popcount(mask)), mask, 31u, 32u, 32u, 32u, 32u};
		case DsSwizzleMode::Rotate: return {mask, ~mask, DsSwizzleRotation(offset), 31u, 32u, 32u, 32u, 32u};
		case DsSwizzleMode::Quad: return {0xfffffffcu, 3u, 1u, offset & 0xffu, 32u, 32u, 32u, 32u};
		case DsSwizzleMode::Bitmask: return {mask, (offset >> 5u) & 31u, (offset >> 10u) & 31u, 31u, 32u, 32u, 32u, 32u};
	}
	return {};
}

static String8 DsSwizzleSourceLane(const Spirv* spirv, uint16_t offset)
{
	const auto c    = ShaderDsSwizzleConstants(offset);
	const auto name = [spirv, &c](int slot) { return spirv->GetConstantUint(c[slot]); };
	String8    text;
	switch (DsSwizzleModeOf(offset))
	{
		case DsSwizzleMode::Fft:
			text = R"(
%<t>_reversed = OpBitReverse %uint %<t>_guest
%<t>_reversed5 = OpShiftRightLogical %uint %<t>_reversed %<c0>
%<t>_spread = OpShiftRightLogical %uint %<t>_reversed5 %<c1>
%<t>_kept = OpBitwiseAnd %uint %<t>_guest %<c2>
%<t>_low = OpBitwiseOr %uint %<t>_spread %<t>_kept
)";
			break;
		case DsSwizzleMode::Rotate:
			text = R"(
%<t>_kept = OpBitwiseAnd %uint %<t>_guest %<c0>
%<t>_moved = OpIAdd %uint %<t>_guest %<c2>
%<t>_moved_bits = OpBitwiseAnd %uint %<t>_moved %<c1>
%<t>_joined = OpBitwiseOr %uint %<t>_kept %<t>_moved_bits
%<t>_low = OpBitwiseAnd %uint %<t>_joined %<c3>
)";
			break;
		case DsSwizzleMode::Quad:
			text = R"(
%<t>_quad = OpBitwiseAnd %uint %<t>_guest %<c0>
%<t>_member = OpBitwiseAnd %uint %<t>_guest %<c1>
%<t>_select_shift = OpShiftLeftLogical %uint %<t>_member %<c2>
%<t>_selects = OpShiftRightLogical %uint %<c3> %<t>_select_shift
%<t>_select = OpBitwiseAnd %uint %<t>_selects %<c1>
%<t>_lane = OpBitwiseOr %uint %<t>_quad %<t>_select
)";
			break;
		case DsSwizzleMode::Bitmask:
			text = R"(
%<t>_kept = OpBitwiseAnd %uint %<t>_guest %<c0>
%<t>_set = OpBitwiseOr %uint %<t>_kept %<c1>
%<t>_low = OpBitwiseXor %uint %<t>_set %<c2>
)";
			break;
	}
	if (DsSwizzleModeOf(offset) != DsSwizzleMode::Quad)
	{
		text += R"(%<t>_half = OpBitwiseAnd %uint %<t>_guest %<c4>
%<t>_lane = OpBitwiseOr %uint %<t>_half %<t>_low
)";
	}
	return text.ReplaceStr("<c0>", name(0))
	    .ReplaceStr("<c1>", name(1))
	    .ReplaceStr("<c2>", name(2))
	    .ReplaceStr("<c3>", name(3))
	    .ReplaceStr("<c4>", name(4));
}

// ds_swizzle_b32 gathers ADDR from the lane its offset selects, as ds_bpermute_b32 does from a
// lane a register names, so it lowers to the same subgroup shuffle or split-wave read.
KYTY_RECOMPILER_FUNC(Recompile_DsSwizzleB32_VdstVsrc0)
{
	const auto& inst = code.GetInstructions().At(index);
	if (inst.src_num != 1 || inst.dst.type != ShaderOperandType::Vgpr || inst.dst.size != 1 ||
	    inst.src[0].type != ShaderOperandType::Vgpr || inst.src[0].dpp)
	{
		return false;
	}
	const auto destination = operand_variable_to_str(inst.dst);
	if (destination.type != SpirvType::Float || destination.value.IsEmpty())
	{
		return false;
	}
	const auto index_str = String8::FromPrintf("%u", index);
	const auto tag       = String8("swizzle_") + index_str;
	String8    value;
	if (!operand_load_uint(spirv, inst.src[0], tag + "_value", index_str, &value))
	{
		return false;
	}
	const auto exchange = spirv->UsesSplitComputeWave() ? String8(R"(
%<t>_own = OpLoad %uint %exec_lane_lo
%<t>_active = OpINotEqual %bool %<t>_own %uint_0
%<t>_published = OpSelect %uint %<t>_active %<t>_value %uint_0
%<t>_result = OpFunctionCall %uint %split_lane_read %<t>_published %<t>_lane
)")
	                                                    : String8(R"(
%<t>_own = OpLoad %uint %exec_lane_lo
%<t>_active = OpINotEqual %bool %<t>_own %uint_0
%<t>_fetch = OpGroupNonUniformShuffle %uint %uint_3 %<t>_value %<t>_lane
%<t>_live = OpGroupNonUniformShuffle %uint %uint_3 %<t>_own %<t>_lane
%<t>_live_bit = OpINotEqual %bool %<t>_live %uint_0
%<t>_result = OpSelect %uint %<t>_live_bit %<t>_fetch %uint_0
)");
	const auto text = String8(R"(
%<t>_guest = OpLoad %uint %gl_SubgroupInvocationID
<lane>
<exchange>
%<t>_old_typed = OpLoad %float %<dst>
%<t>_old = OpBitcast %uint %<t>_old_typed
%<t>_stored = OpSelect %uint %<t>_active %<t>_result %<t>_old
%<t>_stored_typed = OpBitcast %float %<t>_stored
OpStore %<dst> %<t>_stored_typed
)")
	                      .ReplaceStr("<lane>", DsSwizzleSourceLane(spirv, inst.ds_offset))
	                      .ReplaceStr("<exchange>", exchange)
	                      .ReplaceStr("<t>", tag)
	                      .ReplaceStr("<dst>", destination.value);
	*dst_source += value + text;
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_DsAddU32_VaddrVdataOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();

	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	auto address = operand_variable_to_str(inst.src[0]);
	auto data    = operand_variable_to_str(inst.src[1]);

	const auto index_str  = String8::FromPrintf("%u", index);
	const auto scope_str  = spirv->GetConstantUint(2u);
	const auto semantics  = spirv->GetConstantUint(0x108u);

	static const char* text = R"(
        %lds_ptr_<index> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<index>
        %lds_data_f_<index> = OpLoad %float %<data>
        %lds_data_u_<index> = OpBitcast %uint %lds_data_f_<index>
        %lds_prior_<index> = OpAtomicIAdd %uint %lds_ptr_<index> %<scope> %<semantics> %lds_data_u_<index>
)";
	const auto body = String8(text)
	                   .ReplaceStr("<index>", index_str)
	                   .ReplaceStr("<data>", data.value)
	                   .ReplaceStr("<scope>", scope_str)
	                   .ReplaceStr("<semantics>", semantics);
	*dst_source += GateLdsByExec(LdsAddressSnapshot(address.value, index_str) +
	                           EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, 1, index_str) +
	                           GateLdsByBounds(body, index_str), index_str);
	return true;
}

/* Generalized LDS atomic with a data operand (sub/min/max/and/or/xor).
 * param[0] selects the SPIR-V atomic opcode. */
KYTY_RECOMPILER_FUNC(Recompile_DsAtomic_XXX_VaddrVdataOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();

	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst) ||
	    param == nullptr || param[0] == nullptr)
	{
		return false;
	}

	auto address = operand_variable_to_str(inst.src[0]);
	auto data    = operand_variable_to_str(inst.src[1]);

	const auto index_str  = String8::FromPrintf("%u", index);
	const auto scope_str  = spirv->GetConstantUint(2u);
	const auto semantics  = spirv->GetConstantUint(0x108u);

	static const char* text = R"(
        %lds_ptr_<index> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<index>
        %lds_data_f_<index> = OpLoad %float %<data>
        %lds_data_u_<index> = OpBitcast %uint %lds_data_f_<index>
        %lds_prior_<index> = <atomic_op> %uint %lds_ptr_<index> %<scope> %<semantics> %lds_data_u_<index>
)";
	const auto body = String8(text)
	                   .ReplaceStr("<index>", index_str)
	                   .ReplaceStr("<data>", data.value)
	                   .ReplaceStr("<scope>", scope_str)
	                   .ReplaceStr("<semantics>", semantics)
	                   .ReplaceStr("<atomic_op>", param[0]);
	*dst_source += GateLdsByExec(LdsAddressSnapshot(address.value, index_str) +
	                           EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, 1, index_str) +
	                           GateLdsByBounds(body, index_str), index_str);
	return true;
}

// ds_min_f32 / ds_max_f32: MEM = NMin/NMax(MEM, DATA) (param[0]), the IEEE minNum/maxNum
// that keeps the non-NaN operand. SPIR-V has no core float atomic min/max, so a
// compare-exchange loop retries until no other lane changed the dword in between.
KYTY_RECOMPILER_FUNC(Recompile_DsAtomicFloat_VaddrVdataOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();
	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst) || param == nullptr ||
	    param[0] == nullptr)
	{
		return false;
	}
	const auto address   = operand_variable_to_str(inst.src[0]);
	const auto data      = operand_variable_to_str(inst.src[1]);
	const auto index_str = String8::FromPrintf("%u", index);
	static const char* text = R"(
%ldsf_ptr_<index> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<index>
%ldsf_data_<index> = OpLoad %float %<data>
               OpBranch %ldsf_pre_<index>
%ldsf_pre_<index> = OpLabel
%ldsf_first_<index> = OpLoad %uint %ldsf_ptr_<index>
               OpBranch %ldsf_loop_<index>
%ldsf_loop_<index> = OpLabel
%ldsf_old_<index> = OpPhi %uint %ldsf_first_<index> %ldsf_pre_<index> %ldsf_seen_<index> %ldsf_cont_<index>
               OpLoopMerge %ldsf_exit_<index> %ldsf_cont_<index> None
               OpBranch %ldsf_body_<index>
%ldsf_body_<index> = OpLabel
%ldsf_old_f_<index> = OpBitcast %float %ldsf_old_<index>
%ldsf_new_f_<index> = OpExtInst %float %GLSL_std_450 <op> %ldsf_old_f_<index> %ldsf_data_<index>
%ldsf_new_<index> = OpBitcast %uint %ldsf_new_f_<index>
%ldsf_seen_<index> = OpAtomicCompareExchange %uint %ldsf_ptr_<index> %<scope> %<semantics> %<relaxed> %ldsf_new_<index> %ldsf_old_<index>
%ldsf_done_<index> = OpIEqual %bool %ldsf_seen_<index> %ldsf_old_<index>
               OpBranch %ldsf_cont_<index>
%ldsf_cont_<index> = OpLabel
               OpBranchConditional %ldsf_done_<index> %ldsf_exit_<index> %ldsf_loop_<index>
%ldsf_exit_<index> = OpLabel
)";
	const auto body = String8(text)
	                      .ReplaceStr("<index>", index_str)
	                      .ReplaceStr("<data>", data.value)
	                      .ReplaceStr("<op>", param[0])
	                      .ReplaceStr("<scope>", spirv->GetConstantUint(2u))
	                      .ReplaceStr("<semantics>", spirv->GetConstantUint(0x108u))
	                      .ReplaceStr("<relaxed>", spirv->GetConstantUint(0u));
	*dst_source += GateLdsByExec(LdsAddressSnapshot(address.value, index_str) +
	                                 EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, 1, index_str) +
	                                 GateLdsByBounds(body, index_str),
	                             index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_DsReadB32_VdstVaddrOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();
	const int   dwords     = inst.dst.size;
	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto address   = operand_variable_to_str(inst.src[0]);
	const auto index_str = String8::FromPrintf("%u", index);
	const auto body = LdsAddressSnapshot(address.value, index_str) +
	                  EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, dwords, index_str) +
	                  LdsReadSpan(spirv, inst.dst, 0, dwords, index_str);
	*dst_source += GateLdsByExec(body, index_str);
	return true;
}

// Field width in bits of an 8/16-bit DS access (RDNA2 ISA 12.9).
static uint32_t DsNarrowBits(ShaderInstructionType type)
{
	switch (type)
	{
		case ShaderInstructionType::DsReadI8:
		case ShaderInstructionType::DsReadU8:
		case ShaderInstructionType::DsWriteB8: return 8u;
		default: return 16u;
	}
}

// DS_READ_{I8,U8,I16,U16}: the byte or halfword at ADDR + offset, sign- or zero-extended
// to 32 bits. An address outside LDS reads zero; a halfword address that is not
// 2-byte aligned is treated like the dword forms treat a misaligned address.
KYTY_RECOMPILER_FUNC(Recompile_DsReadNarrow_VdstVaddrOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();
	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}
	const uint32_t bits        = DsNarrowBits(inst.type);
	const bool     sign_extend = inst.type == ShaderInstructionType::DsReadI8 || inst.type == ShaderInstructionType::DsReadI16;
	const bool     d16_lo      = inst.type == ShaderInstructionType::DsReadU16D16;
	const bool     d16_hi      = inst.type == ShaderInstructionType::DsReadU16D16Hi;
	const auto     address     = operand_variable_to_str(inst.src[0]);
	const auto     dst         = operand_variable_to_str(inst.dst);
	const auto     index_str   = String8::FromPrintf("%u", index);
	String8        store_expr;
	if (d16_lo)
	{
		store_expr = String8(R"(%lds_prev_f_<tag> = OpLoad %float %<dst>
%lds_prev_u_<tag> = OpBitcast %uint %lds_prev_f_<tag>
%lds_prev_hi_<tag> = OpBitwiseAnd %uint %lds_prev_u_<tag> %<hi_mask>
%lds_merged_<tag> = OpBitwiseOr %uint %lds_prev_hi_<tag> %lds_result_<tag>
%lds_data_f_<tag> = OpBitcast %float %lds_merged_<tag>
               OpStore %<dst> %lds_data_f_<tag>
)")
		                 .ReplaceStr("<hi_mask>", spirv->GetConstantUint(0xffff0000u));
	} else if (d16_hi)
	{
		store_expr = String8(R"(%lds_prev_f_<tag> = OpLoad %float %<dst>
%lds_prev_u_<tag> = OpBitcast %uint %lds_prev_f_<tag>
%lds_prev_lo_<tag> = OpBitwiseAnd %uint %lds_prev_u_<tag> %<lo_mask>
%lds_shifted_<tag> = OpShiftLeftLogical %uint %lds_result_<tag> %<c16>
%lds_merged_<tag> = OpBitwiseOr %uint %lds_prev_lo_<tag> %lds_shifted_<tag>
%lds_data_f_<tag> = OpBitcast %float %lds_merged_<tag>
               OpStore %<dst> %lds_data_f_<tag>
)")
		                 .ReplaceStr("<lo_mask>", spirv->GetConstantUint(0xffffu))
		                 .ReplaceStr("<c16>", spirv->GetConstantUint(16u));
	} else
	{
		store_expr = R"(%lds_data_f_<tag> = OpBitcast %float %lds_result_<tag>
               OpStore %<dst> %lds_data_f_<tag>
)";
	}
	const auto read = (String8(R"(
               OpSelectionMerge %lds_read_merge_<tag> None
               OpBranchConditional %lds_valid_<tag> %lds_read_then_<tag> %lds_read_else_<tag>
%lds_read_then_<tag> = OpLabel
%lds_ptr_<tag> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<tag>
%lds_word_u_<tag> = OpLoad %uint %lds_ptr_<tag>
%lds_byte_<tag> = OpBitwiseAnd %uint %lds_byte_addr_<tag> %uint_3
%lds_shift_<tag> = OpShiftLeftLogical %uint %lds_byte_<tag> %uint_3
%lds_field_<tag> = <extract> %uint %lds_word_u_<tag> %lds_shift_<tag> %<bits>
               OpBranch %lds_read_merge_<tag>
%lds_read_else_<tag> = OpLabel
               OpBranch %lds_read_merge_<tag>
%lds_read_merge_<tag> = OpLabel
%lds_result_<tag> = OpPhi %uint %lds_field_<tag> %lds_read_then_<tag> %uint_0 %lds_read_else_<tag>
)") + store_expr)
	                      .ReplaceStr("<extract>", sign_extend ? "OpBitFieldSExtract" : "OpBitFieldUExtract")
	                      .ReplaceStr("<bits>", spirv->GetConstantUint(bits))
	                      .ReplaceStr("<dst>", dst.value)
	                      .ReplaceStr("<tag>", index_str);
	const auto body = LdsAddressSnapshot(address.value, index_str) +
	                  EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, 1, index_str, bits / 8u - 1u) + read;
	*dst_source += GateLdsByExec(body, index_str);
	return true;
}

// DS_WRITE_B8 / DS_WRITE_B16 store DATA0[7:0] / DATA0[15:0] at ADDR + offset. Lanes may
// write neighbouring bytes of one dword, so the field is merged into its dword by a
// compare-exchange loop: a separate clear and set would leave the OR of two lanes that
// write the same byte, a value neither lane stored.
KYTY_RECOMPILER_FUNC(Recompile_DsWriteNarrow_VaddrVdataOffset)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();
	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}
	const uint32_t bits      = DsNarrowBits(inst.type);
	const bool     d16_hi    = inst.type == ShaderInstructionType::DsWriteB16D16Hi;
	const auto     address   = operand_variable_to_str(inst.src[0]);
	const auto     data      = operand_variable_to_str(inst.src[1]);
	const auto     index_str = String8::FromPrintf("%u", index);
	const String8  data_expr = d16_hi
	                               ? String8("%lds_data_raw_<tag> = OpBitcast %uint %lds_data_f_<tag>\n"
	                                         "%lds_data_u_<tag> = OpShiftRightLogical %uint %lds_data_raw_<tag> %<c16>")
	                                     .ReplaceStr("<c16>", spirv->GetConstantUint(16u))
	                               : String8("%lds_data_u_<tag> = OpBitcast %uint %lds_data_f_<tag>");
	const auto     write     = String8(R"(
%lds_ptr_<tag> = OpAccessChain %_ptr_Workgroup_uint %lds %lds_index_<tag>
%lds_byte_<tag> = OpBitwiseAnd %uint %lds_byte_addr_<tag> %uint_3
%lds_shift_<tag> = OpShiftLeftLogical %uint %lds_byte_<tag> %uint_3
%lds_mask_<tag> = OpShiftLeftLogical %uint %<field_mask> %lds_shift_<tag>
%lds_keep_<tag> = OpNot %uint %lds_mask_<tag>
%lds_data_f_<tag> = OpLoad %float %<data>
<data_expr>
%lds_data_s_<tag> = OpShiftLeftLogical %uint %lds_data_u_<tag> %lds_shift_<tag>
%lds_data_m_<tag> = OpBitwiseAnd %uint %lds_data_s_<tag> %lds_mask_<tag>
               OpBranch %lds_pre_<tag>
%lds_pre_<tag> = OpLabel
%lds_first_<tag> = OpLoad %uint %lds_ptr_<tag>
               OpBranch %lds_loop_<tag>
%lds_loop_<tag> = OpLabel
%lds_old_<tag> = OpPhi %uint %lds_first_<tag> %lds_pre_<tag> %lds_seen_<tag> %lds_cont_<tag>
               OpLoopMerge %lds_exit_<tag> %lds_cont_<tag> None
               OpBranch %lds_body_<tag>
%lds_body_<tag> = OpLabel
%lds_kept_<tag> = OpBitwiseAnd %uint %lds_old_<tag> %lds_keep_<tag>
%lds_new_<tag> = OpBitwiseOr %uint %lds_kept_<tag> %lds_data_m_<tag>
%lds_seen_<tag> = OpAtomicCompareExchange %uint %lds_ptr_<tag> %<scope> %<semantics> %<relaxed> %lds_new_<tag> %lds_old_<tag>
%lds_done_<tag> = OpIEqual %bool %lds_seen_<tag> %lds_old_<tag>
               OpBranch %lds_cont_<tag>
%lds_cont_<tag> = OpLabel
               OpBranchConditional %lds_done_<tag> %lds_exit_<tag> %lds_loop_<tag>
%lds_exit_<tag> = OpLabel
)")
	                             .ReplaceStr("<data_expr>", data_expr)
	                             .ReplaceStr("<field_mask>", spirv->GetConstantUint(bits == 8u ? 0xffu : 0xffffu))
	                             .ReplaceStr("<scope>", spirv->GetConstantUint(2u))
	                             .ReplaceStr("<semantics>", spirv->GetConstantUint(0x108u))
	                             .ReplaceStr("<relaxed>", spirv->GetConstantUint(0u))
	                             .ReplaceStr("<data>", data.value)
	                             .ReplaceStr("<tag>", index_str);
	const auto checked = LdsAddressSnapshot(address.value, index_str) +
	                     EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, inst.ds_offset, 1, index_str, bits / 8u - 1u) +
	                     GateLdsByBounds(write, index_str);
	*dst_source += GateLdsByExec(checked, index_str);
	return true;
}

// ds_read2[st64]_b32 / ds_write2[st64]_b32 carry two independent dword offsets, each scaled by
// 4 bytes (times 64 for the st64 forms, param[0] == "64").
static uint32_t Ds2OffsetBytes(const ShaderInstruction& inst, uint32_t word, const char* const* param)
{
	const uint32_t stride = (param != nullptr && param[0] != nullptr && param[0][0] == '6') ? 64u : 1u;
	return ((inst.ds_offset >> (word * 8u)) & 0xffu) * 4u * stride;
}

// ds_write2[st64]_b64 carries two independent qword offsets, each scaled by
// 8 bytes (times 64 for the st64 forms), and word selects the dword inside
// the qword.
static uint32_t Ds2OffsetBytes64(const ShaderInstruction& inst, uint32_t operand, uint32_t word, const char* const* param)
{
	const uint32_t stride = (param != nullptr && param[0] != nullptr && param[0][0] == '6') ? 64u : 1u;
	return ((inst.ds_offset >> (operand * 8u)) & 0xffu) * 8u * stride + word * 4u;
}

KYTY_RECOMPILER_FUNC(Recompile_DsRead2B32_Vdst2VaddrOffset01)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();

	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto address = operand_variable_to_str(inst.src[0]);
	const auto index_str = String8::FromPrintf("%u", index);
	String8 body = LdsAddressSnapshot(address.value, index_str);
	for (int word = 0; word < 2; ++word)
	{
		// These are independent addresses, not a contiguous two-dword span.
		const auto tag = String8::FromPrintf("%u_read2_%d", index, word);
		body += EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, Ds2OffsetBytes(inst, static_cast<uint32_t>(word), param), 1, tag);
		body += LdsReadSpan(spirv, inst.dst, word, 1, tag);
	}
	*dst_source += GateLdsByExec(body, index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_DsWrite2B32_VaddrVdata2Offset01)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();

	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto address   = operand_variable_to_str(inst.src[0]);
	const auto index_str = String8::FromPrintf("%u", index);
	String8    body      = LdsAddressSnapshot(address.value, index_str);
	// Both data words are read before either store; the two stores target independent addresses.
	for (int word = 0; word < 2; ++word)
	{
		const auto tag  = String8::FromPrintf("%u_write2_%d", index, word);
		const auto data = operand_variable_to_str(inst.src[1 + word]);
		String8    store = EmitLdsWordPointer(spirv, 0, tag);
		store += String8::FromPrintf("        %%lds_data_f_%s = OpLoad %%float %%%s\n"
		                             "        %%lds_data_u_%s = OpBitcast %%uint %%lds_data_f_%s\n"
		                             "               OpStore %%lds_ptr_%s_0 %%lds_data_u_%s\n",
		                             tag.c_str(), data.value.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str());
		body += EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, Ds2OffsetBytes(inst, static_cast<uint32_t>(word), param), 1, tag);
		body += GateLdsByBounds(store, tag);
	}
	*dst_source += GateLdsByExec(body, index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_DsWrite2B64_VaddrVdata2Offset01)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();

	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto address   = operand_variable_to_str(inst.src[0]);
	const auto index_str = String8::FromPrintf("%u", index);
	String8    body      = LdsAddressSnapshot(address.value, index_str);
	// DATA0 and DATA1 each contribute two dwords; the stores target independent
	// qword addresses.
	for (int operand = 0; operand < 2; ++operand)
	{
		for (int word = 0; word < 2; ++word)
		{
			const auto tag  = String8::FromPrintf("%u_write2b64_%d_%d", index, operand, word);
			const auto data = operand_variable_to_str(inst.src[1 + operand], word);
			String8    store = EmitLdsWordPointer(spirv, 0, tag);
			store += String8::FromPrintf("        %%lds_data_f_%s = OpLoad %%float %%%s\n"
			                             "        %%lds_data_u_%s = OpBitcast %%uint %%lds_data_f_%s\n"
			                             "               OpStore %%lds_ptr_%s_0 %%lds_data_u_%s\n",
			                             tag.c_str(), data.value.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str());
			body += EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str,
			                            Ds2OffsetBytes64(inst, static_cast<uint32_t>(operand), static_cast<uint32_t>(word), param), 1, tag);
			body += GateLdsByBounds(store, tag);
		}
	}
	*dst_source += GateLdsByExec(body, index_str);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_DsRead2B64_Vdst2VaddrOffset01)
{
	const auto& inst       = code.GetInstructions().At(index);
	const auto* input_info = spirv->GetCsInputInfo();

	if (input_info == nullptr || input_info->lds_dwords == 0 || !ShaderLdsMemoryInstructionSupported(inst))
	{
		return false;
	}

	const auto address   = operand_variable_to_str(inst.src[0]);
	const auto index_str = String8::FromPrintf("%u", index);
	String8    body      = LdsAddressSnapshot(address.value, index_str);
	for (uint32_t operand = 0; operand < 2u; ++operand)
	{
		// Each qword is an independent address and lands in two destination dwords.
		const auto tag = String8::FromPrintf("%u_read2b64_%u", index, operand);
		body += EmitLdsAddressCheck(spirv, "lds_addr_u_" + index_str, Ds2OffsetBytes64(inst, operand, 0, param), 2, tag);
		body += LdsReadSpan(spirv, inst.dst, static_cast<int>(operand * 2u), 2, tag);
	}
	*dst_source += GateLdsByExec(body, index_str);
	return true;
}

namespace {

// Byte address for ds_*_addtid_b32: M0[15:0] + ds_offset (+ TID*4 on the
// shared-LDS compute path, where `tid` is the lane index inside the wave).
// `active` names a %bool lane-execution predicate; the caller computes it
// (EXEC load, or a banked mask bit). Produces %addtid_idx_<tag> (word index),
// %addtid_inb_<tag> (bounds check against `bound` dwords) and
// %addtid_gate_<tag> (in-bounds AND exec-active).
String8 DsAddtidIndex(Spirv* spirv, uint16_t offset, const String8& bound, const String8& tid, const String8& active,
                      const String8& tag)
{
	String8 text = String8::FromPrintf(
	    "         %%addtid_m0_%s = OpLoad %%uint %%m0\n"
	    "       %%addtid_base_%s = OpBitwiseAnd %%uint %%addtid_m0_%s %%%s\n",
	    tag.c_str(), tag.c_str(), tag.c_str(), spirv->GetConstantUint(0xffffu).c_str());
	if (!tid.IsEmpty())
	{
		text += String8::FromPrintf(
		    "       %%addtid_tidw_%s = OpShiftLeftLogical %%uint %%%s %%uint_2\n"
		    "      %%addtid_bytet_%s = OpIAdd %%uint %%addtid_base_%s %%addtid_tidw_%s\n",
		    tag.c_str(), tid.c_str(), tag.c_str(), tag.c_str(), tag.c_str());
	}
	text += String8::FromPrintf(
	    "       %%addtid_byte_%s = OpIAdd %%uint %%addtid_%s_%s %%%s\n"
	    "        %%addtid_idx_%s = OpShiftRightLogical %%uint %%addtid_byte_%s %%uint_2\n"
	    "        %%addtid_inb_%s = OpULessThan %%bool %%addtid_idx_%s %%%s\n"
	    "      %%addtid_gate_%s = OpLogicalAnd %%bool %%%s %%addtid_inb_%s\n",
	    tag.c_str(), tid.IsEmpty() ? "base" : "bytet", tag.c_str(), spirv->GetConstantUint(offset).c_str(), tag.c_str(),
	    tag.c_str(), tag.c_str(), tag.c_str(), bound.c_str(), tag.c_str(), active.c_str(), tag.c_str());
	return text;
}

// Lane-execution predicate for the addtid paths: a plain EXEC word test.
void EmitDsAddtidActive(const String8& tag, String8* dst_source, String8* active_id)
{
	*active_id = "addtid_active_" + tag;
	*dst_source += String8::FromPrintf(
	    "       %%addtid_exec_%s = OpLoad %%uint %%exec_lo\n"
	    "    %%addtid_active_%s = OpINotEqual %%bool %%addtid_exec_%s %%uint_0\n",
	    tag.c_str(), tag.c_str(), tag.c_str());
}

} // namespace

// ds_write_addtid_b32 / ds_read_addtid_b32: a per-lane LDS slot at
// M0[15:0] + ds_offset + TID*4 (RDNA2 ISA 10.4). Compute with an LDS allocation
// lowers it onto shared %lds. The existing zero-LDS/graphics route retains its
// function-local spill array and capacity; these are lowering policy, not proof
// of an architectural LDS allocation or general cross-lane spill equivalence.
static bool EmitDsAddtidLdsStore(const SpirvValue& data, const String8& active, const String8& tag,
                                 const String8& bound, const String8& tid, Spirv* spirv, uint16_t offset,
                                 String8* dst_source)
{
	*dst_source += DsAddtidIndex(spirv, offset, bound, tid, active, tag);
	*dst_source += String8::FromPrintf(
	    "               OpSelectionMerge %%addtid_merge_%s None\n"
	    "               OpBranchConditional %%addtid_gate_%s %%addtid_then_%s %%addtid_merge_%s\n"
	    "        %%addtid_then_%s = OpLabel\n"
	    "         %%addtid_ptr_%s = OpAccessChain %%_ptr_Workgroup_uint %%lds %%addtid_idx_%s\n"
	    "        %%addtid_dataf_%s = OpLoad %%float %%%s\n"
	    "         %%addtid_data_%s = OpBitcast %%uint %%addtid_dataf_%s\n"
	    "               OpStore %%addtid_ptr_%s %%addtid_data_%s\n"
	    "               OpBranch %%addtid_merge_%s\n"
	    "       %%addtid_merge_%s = OpLabel\n",
	    tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(),
	    data.value.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str(), tag.c_str());
	return true;
}

// buffer_load_dword with LDS=1 writes the loaded dword to LDS at
// M0[15:0] + OFFSET + TIDinWave*4 and leaves VDATA untouched (RDNA2 ISA 8.1.9).
// Out-of-range buffer reads store zero, as a plain load would return.
static bool emit_gen5_buffer_load_lds(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, String8* dst_source)
{
	const auto* bind_info = spirv->GetBindInfo();
	const auto* cs_info   = spirv->GetCsInputInfo();
	if (!Config::IsNextGen() || !ShaderInstructionLoweringPreconditions(inst) ||
	    spirv->GetCode().GetType() != ShaderType::Compute || cs_info == nullptr || cs_info->lds_dwords == 0 ||
	    bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0 || buffer_descriptor_is_runtime(spirv, inst))
	{
		return false;
	}
	const auto bound      = spirv->GetConstantUint(cs_info->lds_dwords);
	const auto zero_float = spirv->GetConstantFloat(0.0f);
	if (bound == "unknown_uint_constant" || zero_float == "unknown_float_constant")
	{
		return false;
	}
	BufferAddressSetup address_setup;
	if (!emit_buffer_address_setup(spirv, inst, instruction_index, 0, 4u, BufferAddressRangeCheck::GuestBounds, &address_setup) ||
	    address_setup.access_enabled.IsEmpty())
	{
		return false;
	}
	const auto tag = String8::FromPrintf("bll%d", instruction_index);
	*dst_source += String8(R"(
<address_setup>
               OpStore %temp_float %<zero>
               OpSelectionMerge %<tag>_load_merge None
               OpBranchConditional <access_enabled> %<tag>_load %<tag>_load_merge
         %<tag>_load = OpLabel
         %<tag>_call = OpFunctionCall %void %buffer_load_float1 %temp_float %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4
               OpBranch %<tag>_load_merge
   %<tag>_load_merge = OpLabel
         %<tag>_lane = OpLoad %uint %gl_SubgroupInvocationID
          %<tag>_tid = OpBitwiseAnd %uint %<tag>_lane %uint_63
)")
	                   .ReplaceStr("<address_setup>", address_setup.source)
	                   .ReplaceStr("<access_enabled>", address_setup.access_enabled)
	                   .ReplaceStr("<zero>", zero_float)
	                   .ReplaceStr("<tag>", tag);
	String8 active;
	EmitDsAddtidActive(tag, dst_source, &active);
	SpirvValue data;
	data.type  = SpirvType::Float;
	data.value = "temp_float";
	return EmitDsAddtidLdsStore(data, active, tag, bound, tag + "_tid", spirv, inst.buffer_imm_offset, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_DsWriteAddtidB32_VdataOffset)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!spirv->UsesDsAddtid())
	{
		return false;
	}
	const auto index_str = String8::FromPrintf("%u", index);

	if (spirv->UsesDsAddtidLds())
	{
		const auto bound = spirv->GetConstantUint(spirv->GetCsInputInfo()->lds_dwords);
		if (bound == "unknown_uint_constant")
		{
			return false;
		}
		String8 active;
		EmitDsAddtidActive(index_str, dst_source, &active);
		*dst_source += String8::FromPrintf("        %%addtid_tidl_%s = OpLoad %%uint %%gl_LocalInvocationIndex\n"
		                                   "         %%addtid_tid_%s = OpBitwiseAnd %%uint %%addtid_tidl_%s %%uint_63\n",
		                                   index_str.c_str(), index_str.c_str(), index_str.c_str());
		const auto data = operand_variable_to_str(inst.src[0]);
		if (data.value.IsEmpty())
		{
			return false;
		}
		return EmitDsAddtidLdsStore(data, active, index_str, bound, "addtid_tid_" + index_str, spirv, inst.ds_offset, dst_source);
	}

	// Private spill array: compute without an LDS allocation or any graphics
	// stage. The storage is per-invocation instead of the shared %lds array.
	const auto bound = spirv->GetConstantUint(kDsAddtidSpillDwords);
	if (bound == "unknown_uint_constant")
	{
		return false;
	}
	const auto data = operand_variable_to_str(inst.src[0]);
	if (data.value.IsEmpty())
	{
		return false;
	}
	String8 active;
	EmitDsAddtidActive(index_str, dst_source, &active);
	*dst_source += DsAddtidIndex(spirv, inst.ds_offset, bound, String8(), active, index_str);
	*dst_source += String8::FromPrintf(
	    "               OpSelectionMerge %%addtid_merge_%s None\n"
	    "               OpBranchConditional %%addtid_gate_%s %%addtid_then_%s %%addtid_merge_%s\n"
	    "        %%addtid_then_%s = OpLabel\n"
	    "         %%addtid_ptr_%s = OpAccessChain %%_ptr_Function_float %%lds_addtid %%addtid_idx_%s\n"
	    "        %%addtid_dataf_%s = OpLoad %%float %%%s\n"
	    "               OpStore %%addtid_ptr_%s %%addtid_dataf_%s\n"
	    "               OpBranch %%addtid_merge_%s\n"
	    "       %%addtid_merge_%s = OpLabel\n",
	    index_str.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(),
	    index_str.c_str(), index_str.c_str(), data.value.c_str(), index_str.c_str(), index_str.c_str(), index_str.c_str(),
	    index_str.c_str());
	return true;
}

static bool EmitDsAddtidLoad(const SpirvValue& dst, const String8& active, const String8& tag,
                             const String8& bound, const String8& tid, Spirv* spirv, const ShaderInstruction& inst,
                             String8* dst_source)
{
	*dst_source += DsAddtidIndex(spirv, inst.ds_offset, bound, tid, active, tag);
	// EXEC and bounds have different result contracts: inactive preserves the
	// VGPR; active OOB produces zero. Both must branch before evaluating memory.
	String8 body = R"(
OpSelectionMerge %addtid_merge_<t> None
OpBranchConditional %<active> %addtid_active_body_<t> %addtid_merge_<t>
%addtid_active_body_<t> = OpLabel
OpSelectionMerge %addtid_read_merge_<t> None
OpBranchConditional %addtid_inb_<t> %addtid_read_<t> %addtid_oob_<t>
%addtid_read_<t> = OpLabel
)";
	if (spirv->UsesDsAddtidLds())
	{
		body += R"(
%addtid_ptr_<t> = OpAccessChain %_ptr_Workgroup_uint %lds %addtid_idx_<t>
%addtid_val_<t> = OpLoad %uint %addtid_ptr_<t>
%addtid_valf_<t> = OpBitcast %float %addtid_val_<t>
)";
	} else
	{
		body += R"(
%addtid_ptr_<t> = OpAccessChain %_ptr_Function_float %lds_addtid %addtid_idx_<t>
%addtid_valf_<t> = OpLoad %float %addtid_ptr_<t>
)";
	}
	body += R"(
OpBranch %addtid_read_merge_<t>
%addtid_oob_<t> = OpLabel
%addtid_zero_<t> = OpBitcast %float %uint_0
OpBranch %addtid_read_merge_<t>
%addtid_read_merge_<t> = OpLabel
%addtid_res_<t> = OpPhi %float %addtid_valf_<t> %addtid_read_<t> %addtid_zero_<t> %addtid_oob_<t>
OpStore %<dst> %addtid_res_<t>
OpBranch %addtid_merge_<t>
%addtid_merge_<t> = OpLabel
)";
	*dst_source += body.ReplaceStr("<t>", tag).ReplaceStr("<active>", active).ReplaceStr("<dst>", dst.value);
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_DsReadAddtidB32_VdstOffset)
{
	const auto& inst = code.GetInstructions().At(index);
	if (!spirv->UsesDsAddtid())
	{
		return false;
	}
	const auto index_str = String8::FromPrintf("%u", index);

	if (spirv->UsesDsAddtidLds())
	{
		const auto bound = spirv->GetConstantUint(spirv->GetCsInputInfo()->lds_dwords);
		if (bound == "unknown_uint_constant")
		{
			return false;
		}
		String8 active;
		EmitDsAddtidActive(index_str, dst_source, &active);
		*dst_source += String8::FromPrintf("        %%addtid_tidl_%s = OpLoad %%uint %%gl_LocalInvocationIndex\n"
		                                   "         %%addtid_tid_%s = OpBitwiseAnd %%uint %%addtid_tidl_%s %%uint_63\n",
		                                   index_str.c_str(), index_str.c_str(), index_str.c_str());
		const auto dst = operand_variable_to_str(inst.dst);
		if (dst.value.IsEmpty())
		{
			return false;
		}
		return EmitDsAddtidLoad(dst, active, index_str, bound, "addtid_tid_" + index_str, spirv, inst, dst_source);
	}

	// Private spill array (compute without LDS or a graphics stage): the bank
	// loop and TID*4 term are kept so the two emulated lanes stay distinct.
	const auto bound = spirv->GetConstantUint(kDsAddtidSpillDwords);
	if (bound == "unknown_uint_constant")
	{
		return false;
	}
	const auto dst = operand_variable_to_str(inst.dst);
	if (dst.value.IsEmpty())
	{
		return false;
	}
	String8 active;
	EmitDsAddtidActive(index_str, dst_source, &active);
	return EmitDsAddtidLoad(dst, active, index_str, bound, String8(), spirv, inst, dst_source);
}

// S_BARRIER only makes waves wait for each other (RDNA2 ISA 4.3), and stores from one wave are
// not kept in order (ISA 4.4). A workgroup that writes storage therefore needs the barrier to
// order UniformMemory and ImageMemory as well as workgroup (LDS) memory.
bool ShaderCodeWritesStorage(const ShaderCode& code)
{
	for (const auto& inst: code.GetInstructions())
	{
		if (ShaderInstructionWritesStorage(inst.type))
		{
			return true;
		}
	}
	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_SBarrier_Empty)
{
	if (spirv->GetCsInputInfo() == nullptr)
	{
		// A fused NGG front made lane local from exact wave state passed the front proof, which
		// models one guest wave per host subgroup and admits a barrier only outside any memory
		// access (ShaderNggPassthroughProof.cpp): the barrier has nothing to wait for or order.
		const auto* vs = spirv->GetVsInputInfo();
		return vs != nullptr && vs->gs_prolog && vs->native_wave.proof == ShaderNativeWaveProof::LaneLocal &&
		       ShaderUsesNativeWaveState(spirv->GetCode());
	}

	const auto execution_scope = spirv->GetConstantUint(SPIRV_SCOPE_WORKGROUP);
	const auto memory_scope    = spirv->GetConstantUint(SPIRV_SCOPE_WORKGROUP);
	const auto barrier_memory  = ShaderCodeWritesStorage(spirv->GetCode()) ? SPIRV_WORKGROUP_STORE_BARRIER_MEMORY
	                                                                       : SPIRV_WORKGROUP_MEMORY_ACQ_REL;
	const auto semantics       = spirv->GetConstantUint(barrier_memory);

	*dst_source += String8::FromPrintf("               OpControlBarrier %%%s %%%s %%%s\n", execution_scope.c_str(),
	                                  memory_scope.c_str(), semantics.c_str());
	return true;
}


static String8 GuestScalarBufferAddress(Spirv* spirv, const ShaderInstruction& inst, const String8& tag, const String8& offset)
{
	// SMEM ignores format and selectors. Stride changes the byte extent only;
	// the scalar offset already contains any element-index multiplication.
	return String8(R"(
%<t>_base_raw = OpLoad %uint %<base_lo>
%<t>_descriptor_hi = OpLoad %uint %<base_hi>
%<t>_records = OpLoad %uint %<records>
%<t>_base_lo = OpBitwiseAnd %uint %<t>_base_raw %<align>
%<t>_base_hi = OpBitwiseAnd %uint %<t>_descriptor_hi %<mask16>
%<t>_base_lo64 = OpUConvert %ulong %<t>_base_lo
%<t>_base_hi64 = OpUConvert %ulong %<t>_base_hi
%<t>_base_shift = OpShiftLeftLogical %ulong %<t>_base_hi64 %uint_32
%<t>_base = OpBitwiseOr %ulong %<t>_base_shift %<t>_base_lo64
%<t>_stride_raw = OpShiftRightLogical %uint %<t>_descriptor_hi %uint_16
%<t>_stride = OpBitwiseAnd %uint %<t>_stride_raw %<stride_mask>
%<t>_raw = OpIEqual %bool %<t>_stride %uint_0
%<t>_scale = OpSelect %uint %<t>_raw %uint_1 %<t>_stride
%<t>_scale64 = OpUConvert %ulong %<t>_scale
%<t>_records64 = OpUConvert %ulong %<t>_records
%<t>_bytes = OpIMul %ulong %<t>_scale64 %<t>_records64
%<t>_offset_aligned = OpBitwiseAnd %uint %<offset> %<align>
%<t>_offset64 = OpUConvert %ulong %<t>_offset_aligned
)")
	    .ReplaceStr("<t>", tag).ReplaceStr("<offset>", offset)
	    .ReplaceStr("<base_lo>", operand_variable_to_str(inst.src[0], 0).value)
	    .ReplaceStr("<base_hi>", operand_variable_to_str(inst.src[0], 1).value)
	    .ReplaceStr("<records>", operand_variable_to_str(inst.src[0], 2).value)
	    .ReplaceStr("<align>", spirv->GetConstantUint(0xfffffffcu))
	    .ReplaceStr("<mask16>", spirv->GetConstantUint(0xffffu))
	    .ReplaceStr("<stride_mask>", spirv->GetConstantUint(0x3fffu));
}

// Loads every word with one translation (EmitGuestLoad resolves a page
// crossing separately); a word at or past the descriptor's byte extent reads 0.
static bool EmitGuestScalarBufferWords(Spirv* spirv, const String8& tag, uint32_t components, uint32_t index, String8* source)
{
	*source += String8(R"(
%<t>_address = OpIAdd %ulong %<t>_base %<t>_offset64
%<t>_lo = OpUConvert %uint %<t>_address
%<t>_shift = OpShiftRightLogical %ulong %<t>_address %uint_32
%<t>_hi = OpUConvert %uint %<t>_shift
)").ReplaceStr("<t>", tag);
	if (!spirv->EmitGuestLoad(tag + "_lo", tag + "_hi", static_cast<int>(components), tag + "_load", source, false, index)) { return false; }
	for (uint32_t word = 0; word < components; ++word)
	{
		*source += String8(R"(
%<p>_offset = OpIAdd %ulong %<t>_offset64 %gda_u64_<byte>
%<p>_inside = OpULessThan %bool %<p>_offset %<t>_bytes
%<p>_value = OpSelect %uint %<p>_inside %<t>_load_d<word> %uint_0
)")
		               .ReplaceStr("<p>", tag + String8::FromPrintf("_%u", word))
		               .ReplaceStr("<t>", tag)
		               .ReplaceStr("<byte>", String8::FromPrintf("%u", word * 4u))
		               .ReplaceStr("<word>", String8::FromPrintf("%u", word));
	}
	return true;
}

// The nearest instruction before `index` on its unique-predecessor chain that writes `unit`.
static bool LastScalarUnitWriter(const ShaderCode& code, uint32_t index, int unit, uint32_t* writer)
{
	uint32_t i    = index;
	uint32_t next = index;
	for (; ScalarUniquePredecessor(code, next, &i); next = i)
	{
		const auto& inst = code.GetInstructions().At(i);
		if (inst.type == ShaderInstructionType::SSwappcB64 || inst.type == ShaderInstructionType::SSetpcB64 ||
		    ScalarOperandWritesUnit(inst.dst2, unit))
		{
			return false;
		}
		if (ScalarOperandWritesUnit(inst.dst, unit))
		{
			*writer = i;
			return true;
		}
	}
	return false;
}

static bool IsPlainScalarConstant(const ShaderOperand& op)
{
	return (op.type == ShaderOperandType::LiteralConstant || op.type == ShaderOperandType::IntegerInlineConstant) && !op.negate &&
	       !op.absolute && !op.dpp && op.multiplier == 1.0f;
}

static bool IsPlainSgpr(const ShaderOperand& op, int register_id)
{
	return op.type == ShaderOperandType::Sgpr && op.register_id == register_id && op.size <= 1 && !op.negate && !op.absolute &&
	       !op.dpp && op.swizzle == 6u;
}

// s_add_u32 / s_addc_u32 s[r], C, s[r] in either source order.
static bool AddsConstantInPlace(const ShaderInstruction& inst, ShaderInstructionType type, int register_id, uint32_t* constant)
{
	if (inst.type != type || inst.src_num != 2 || !IsPlainSgpr(inst.dst, register_id))
	{
		return false;
	}
	const int c = IsPlainScalarConstant(inst.src[0]) ? 0 : 1;
	if (!IsPlainScalarConstant(inst.src[c]) || !IsPlainSgpr(inst.src[1 - c], register_id))
	{
		return false;
	}
	*constant = inst.src[c].constant.u;
	return true;
}

bool ShaderProgramRelativeScalarDescriptor(const ShaderCode& code, uint32_t index, ProgramRelativeScalarDescriptor* out)
{
	const auto& insts = code.GetInstructions();
	const auto& load  = insts.At(index);
	const int   base  = load.src[0].register_id;
	if (!ShaderInstructionIsScalarBufferLoad(load) || load.src_num != 2 || load.src[0].type != ShaderOperandType::Sgpr || load.src[0].size != 4 || base < 0 || base > 100 ||
	    (base % 4) != 0 || load.dst.size < 1 || load.dst.size > 16)
	{
		return false;
	}
	uint32_t records_at = 0;
	uint32_t hi_at      = 0;
	uint32_t lo_at      = 0;
	uint32_t add_at     = 0;
	uint32_t getpc_at   = 0;
	uint32_t carry      = 0;
	uint32_t delta      = 0;
	if (!LastScalarUnitWriter(code, index, base + 2, &records_at) || !LastScalarUnitWriter(code, index, base + 1, &hi_at) ||
	    !LastScalarUnitWriter(code, index, base, &lo_at))
	{
		return false;
	}
	const auto& records = insts.At(records_at);
	if (records.type != ShaderInstructionType::SMovB32 || records.src_num != 1 || !IsPlainSgpr(records.dst, base + 2) ||
	    !IsPlainScalarConstant(records.src[0]))
	{
		return false;
	}
	// The carry is the add's only when the add runs right before the addc on every path.
	if (!AddsConstantInPlace(insts.At(hi_at), ShaderInstructionType::SAddcU32, base + 1, &carry) || carry != 0u ||
	    !ScalarUniquePredecessor(code, hi_at, &add_at) || add_at != lo_at ||
	    !AddsConstantInPlace(insts.At(lo_at), ShaderInstructionType::SAddU32, base, &delta) ||
	    !ScalarUniquePredecessor(code, lo_at, &getpc_at))
	{
		return false;
	}
	const auto& getpc = insts.At(getpc_at);
	if (getpc.type != ShaderInstructionType::SGetpcB64 || getpc.dst.type != ShaderOperandType::Sgpr || getpc.dst.register_id != base ||
	    getpc.dst.size != 2 || getpc.pc >= code.GetContinuationPc() || getpc.pc > UINT32_MAX - 4u)
	{
		return false;
	}
	// D.u64 = PC + 4 (RDNA2 ISA, S_GETPC_B64). The program base is 256-byte
	// aligned (PGM_LO << 8), so clearing the low two bits of the 64-bit base
	// clears them in the offset alone.
	const uint64_t offset = (static_cast<uint64_t>(getpc.pc) + 4u + delta) & ~uint64_t {3};
	// Room for the widest load, 16 dwords, past the offset.
	if (offset > UINT32_MAX - 64u)
	{
		return false;
	}
	out->offset  = static_cast<uint32_t>(offset);
	out->records = records.src[0].constant.u;
	return true;
}

uint64_t ShaderProgramWindowRequiredBytes(const ShaderCode& code)
{
	uint64_t    required = 0;
	const auto& insts    = code.GetInstructions();
	for (uint32_t index = 0; index < insts.Size(); ++index)
	{
		ProgramRelativeScalarDescriptor descriptor;
		if (!ShaderProgramRelativeScalarDescriptor(code, index, &descriptor) || descriptor.records == 0u)
		{
			continue;
		}
		const uint32_t components = static_cast<uint32_t>(insts.At(index).dst.size);
		const uint32_t max_off    = (descriptor.records - 1u) & ~3u;
		const uint64_t end        = static_cast<uint64_t>(descriptor.offset) + max_off + 4ull * components;
		if (end > required)
		{
			required = end;
		}
	}
	return required;
}

// A program-relative load that lies in the program-base window (see
// GuestDeviceAddressWindow) reads its device bytes directly; a load outside
// the window takes the `table` path. An offset at or past `records` yields
// zero without reading memory, so when the pipeline specializes
// `%gda_pw_covers` to true (program_window_bytes >= ShaderProgramWindowRequiredBytes)
// every in-bounds load is guaranteed inside the window and the driver can
// eliminate the cold `table` fallback. A window hit lies in mapped guest memory
// inside the 48-bit address space (RDNA2: PC[47:0], V# base[47:0]), so the
// descriptor's stride field is zero and N records are N bytes. Leaves %<tag>_<w>_word.
static bool EmitProgramWindowScalarBufferLoad(const Spirv* spirv, const ProgramRelativeScalarDescriptor& descriptor, const String8& tag,
                                              uint32_t components, const String8& table, String8* source)
{
	const auto* bind = spirv->GetBindInfo();
	if (bind == nullptr || !bind->program_base_used)
	{
		return false;
	}
	if (descriptor.records == 0u)
	{
		for (uint32_t word = 0; word < components; ++word)
		{
			*source += String8::FromPrintf("%%%s_%u_word = OpCopyObject %%uint %%uint_0\n", tag.c_str(), word);
		}
		return true;
	}
	const auto start   = spirv->GetConstantUint(descriptor.offset);
	const auto extent  = spirv->GetConstantUint(descriptor.offset + 4u * components);
	const auto records = spirv->GetConstantUint(descriptor.records);
	if (start == "unknown_uint_constant" || extent == "unknown_uint_constant" || records == "unknown_uint_constant")
	{
		return false;
	}
	const bool vectors = components >= 4u;
	String8    text    = String8(R"(
%<t>_off = OpBitwiseAnd %uint %<t>_offset %<align>
%<t>_in_rec = OpULessThan %bool %<t>_off %<records>
OpSelectionMerge %<t>_rec_end None
OpBranchConditional %<t>_in_rec %<t>_rec_live %<t>_rec_oob
%<t>_rec_oob = OpLabel
OpBranch %<t>_rec_end
%<t>_rec_live = OpLabel
%<t>_pw_p = OpAccessChain %<ptr> %vsharp %int_0 %<table block> %int_3
%<t>_pw = OpLoad %uint %<t>_pw_p
%<t>_room = OpISub %uint %<t>_pw %<extent>
%<t>_fits = OpUGreaterThanEqual %bool %<t>_pw %<extent>
%<t>_below = OpULessThanEqual %bool %<t>_off %<t>_room
%<t>_hit = OpLogicalAnd %bool %<t>_fits %<t>_below
%<t>_direct = OpLogicalOr %bool %gda_pw_covers %<t>_hit
OpSelectionMerge %<t>_end None
OpBranchConditional %<t>_direct %<t>_window %<t>_table
%<t>_window = OpLabel
%<t>_pd_lo_p = OpAccessChain %<ptr> %vsharp %int_0 %<program block> %int_2
%<t>_pd_hi_p = OpAccessChain %<ptr> %vsharp %int_0 %<program block> %int_3
%<t>_pd_lo = OpLoad %uint %<t>_pd_lo_p
%<t>_pd_hi = OpLoad %uint %<t>_pd_hi_p
%<t>_pd_lo64 = OpUConvert %ulong %<t>_pd_lo
%<t>_pd_hi64 = OpUConvert %ulong %<t>_pd_hi
%<t>_pd_his = OpShiftLeftLogical %ulong %<t>_pd_hi64 %uint_32
%<t>_pdev = OpBitwiseOr %ulong %<t>_pd_his %<t>_pd_lo64
%<t>_rel = OpIAdd %uint %<t>_off %<start>
%<t>_rel64 = OpUConvert %ulong %<t>_rel
%<t>_dev = OpIAdd %ulong %<t>_pdev %<t>_rel64
)");
	for (uint32_t word = 0; word < components; ++word)
	{
		const auto w = String8::FromPrintf("%u", word);
		if (vectors && word % 4u == 0u)
		{
			text += String8::FromPrintf("%%<t>_v%u_a = OpIAdd %%ulong %%<t>_dev %%gda_u64_%u\n"
			                            "%%<t>_v%u_p = OpConvertUToPtr %%_ptr_PhysicalStorageBuffer_v4uint %%<t>_v%u_a\n"
			                            "%%<t>_v%u = OpLoad %%v4uint %%<t>_v%u_p Aligned 4\n",
			                            word / 4u, word * 4u, word / 4u, word / 4u, word / 4u, word / 4u);
		}
		if (vectors)
		{
			text += String8::FromPrintf("%%<t>_%u_direct = OpCompositeExtract %%uint %%<t>_v%u %u\n", word, word / 4u, word % 4u);
		} else
		{
			text += String8::FromPrintf("%%<t>_%u_a = OpIAdd %%ulong %%<t>_dev %%gda_u64_%u\n"
			                            "%%<t>_%u_p = OpConvertUToPtr %%_ptr_PhysicalStorageBuffer_uint %%<t>_%u_a\n"
			                            "%%<t>_%u_direct = OpLoad %%uint %%<t>_%u_p Aligned 4\n",
			                            word, word * 4u, word, word, word, word);
		}
		// A word at or past the N-byte extent reads 0, as on the table path.
		if (descriptor.records <= 4u * word)
		{
			text += String8("%<t>_<w>_window_value = OpCopyObject %uint %uint_0\n").ReplaceStr("<w>", w);
			continue;
		}
		const auto limit = spirv->GetConstantUint(descriptor.records - 4u * word);
		if (limit == "unknown_uint_constant")
		{
			return false;
		}
		text += String8(R"(%<t>_<w>_inside_window = OpULessThan %bool %<t>_off %<limit>
%<t>_<w>_window_value = OpSelect %uint %<t>_<w>_inside_window %<t>_<w>_direct %uint_0
)")
		            .ReplaceStr("<w>", w)
		            .ReplaceStr("<limit>", limit);
	}
	text += "OpBranch %<t>_end\n%<t>_table = OpLabel\n";
	text += table;
	text += "OpBranch %<t>_table_end\n%<t>_table_end = OpLabel\nOpBranch %<t>_end\n%<t>_end = OpLabel\n";
	for (uint32_t word = 0; word < components; ++word)
	{
		text += String8::FromPrintf("%%<t>_%u_live = OpPhi %%uint %%<t>_%u_window_value %%<t>_window %%<t>_%u_value %%<t>_table_end\n", word,
		                            word, word);
	}
	text += "OpBranch %<t>_rec_end\n%<t>_rec_end = OpLabel\n";
	for (uint32_t word = 0; word < components; ++word)
	{
		text += String8::FromPrintf("%%<t>_%u_word = OpPhi %%uint %%<t>_%u_live %%<t>_end %%uint_0 %%<t>_rec_oob\n", word, word);
	}
	*source += text.ReplaceStr("<t>", tag)
	               .ReplaceStr("<align>", spirv->GetConstantUint(0xfffffffcu))
	               .ReplaceStr("<ptr>", bind->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint")
	               .ReplaceStr("<table block>", spirv->GetConstantInt(static_cast<int>(bind->device_address_offset_dw / 4u)))
	               .ReplaceStr("<program block>", spirv->GetConstantInt(static_cast<int>(bind->program_base_offset_dw / 4u)))
	               .ReplaceStr("<extent>", extent)
	               .ReplaceStr("<start>", start)
	               .ReplaceStr("<records>", records);
	return true;
}

static bool EmitGuestScalarBufferLoad(const ShaderCode& code, Spirv* spirv, const ShaderInstruction& inst, uint32_t index,
                                      uint32_t components, String8* dst_source)
{
	const uint32_t alignment = components == 1u ? 1u : (components == 2u ? 2u : 4u);
	const bool     sgpr_dst  = inst.dst.type == ShaderOperandType::Sgpr && inst.dst.size == components && inst.dst.register_id >= 0 &&
	                      inst.dst.register_id + components <= 106u && (inst.dst.register_id % alignment) == 0u;
	const bool     vcc_dst   = (inst.dst.type == ShaderOperandType::VccLo && inst.dst.size == static_cast<int>(components) && components <= 2u) ||
	                     (inst.dst.type == ShaderOperandType::VccHi && inst.dst.size == 1 && components == 1u);
	if (!spirv->UsesGuestDeviceAddress() || components == 0u || components > 16u || inst.smem_flags != 0u || inst.src_num != 2 ||
	    inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 4 || inst.src[0].register_id < 0 || inst.src[0].register_id > 100 ||
	    (inst.src[0].register_id % 4) != 0 || (!sgpr_dst && !vcc_dst) || inst.src[1].dpp || inst.src[1].absolute ||
	    inst.src[1].negate || inst.src[1].swizzle != 6u)
	{
		return false;
	}
	const auto tag = String8::FromPrintf("gsb_%u", index);
	String8 source;
	// The byte offset is SOFFSET + OFFSET (RDNA2 ISA, SMEM).
	if (!operand_load_uint(spirv, inst.src[1], tag + "_soffset", tag, &source)) { return false; }
	source += String8::FromPrintf("\n%%%s_offset = OpIAdd %%uint %%%s_soffset %%%s\n", tag.c_str(), tag.c_str(),
	                              spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset)).c_str());
	String8 table = GuestScalarBufferAddress(spirv, inst, tag, tag + "_offset");
	if (!EmitGuestScalarBufferWords(spirv, tag, components, index, &table)) { return false; }
	const char*                     word_suffix = "_value";
	ProgramRelativeScalarDescriptor descriptor;
	if (ShaderProgramRelativeScalarDescriptor(code, index, &descriptor) &&
	    EmitProgramWindowScalarBufferLoad(spirv, descriptor, tag, components, table, &source))
	{
		word_suffix = "_word";
	} else
	{
		source += table;
	}
	// Load every word before committing results: SDST may overlap SBASE/SOFFSET.
	for (uint32_t word = 0; word < components; ++word)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(word));
		source += String8::FromPrintf("OpStore %%%s %%%s_%u%s\n", dst.value.c_str(), tag.c_str(), word, word_suffix);
	}
	*dst_source += source;
	return true;
}

// S_BUFFER_LOAD through a by-address row (ShaderStorageResources::by_address):
// SOFFSET + OFFSET (RDNA2 ISA, SMEM) from the device address in words 0-1.
// WriteStorageAddressRow writes the backed byte count directly into word 2.
static bool EmitAddressScalarBufferLoad(Spirv* spirv, const ShaderInstruction& inst, uint32_t index, uint32_t components,
                                        String8* dst_source)
{
	if (inst.smem_flags != 0u || inst.src_num != 2 || inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 4 ||
	    inst.src[1].dpp || inst.src[1].absolute || inst.src[1].negate || inst.src[1].swizzle != 6u)
	{
		return false;
	}
	const auto imm     = spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset));
	const auto mask16  = spirv->GetConstantUint(0xffffu);
	const auto align4  = spirv->GetConstantUint(0xfffffffcu);
	const auto shift32 = spirv->GetConstantUint(32u);
	const auto shift16 = spirv->GetConstantUint(16u);
	if (imm == "unknown_uint_constant" || mask16 == "unknown_uint_constant" || align4 == "unknown_uint_constant" ||
	    shift32 == "unknown_uint_constant" || shift16 == "unknown_uint_constant")
	{
		return false;
	}
	const auto tag = String8::FromPrintf("asb_%u", index);
	String8    source;
	if (!operand_load_uint(spirv, inst.src[1], tag + "_soffset", tag, &source))
	{
		return false;
	}
	source += String8(R"(
%<t>_offset = OpIAdd %uint %<t>_soffset %<imm>
%<t>_off = OpBitwiseAnd %uint %<t>_offset %<align4>
%<t>_d0 = OpLoad %uint %<d0>
%<t>_d1 = OpLoad %uint %<d1>
%<t>_bytes = OpLoad %uint %<d2>
%<t>_hi = OpBitwiseAnd %uint %<t>_d1 %<mask16>
%<t>_lo64 = OpUConvert %ulong %<t>_d0
%<t>_hi64 = OpUConvert %ulong %<t>_hi
%<t>_his = OpShiftLeftLogical %ulong %<t>_hi64 %<shift32>
%<t>_b48 = OpBitwiseOr %ulong %<t>_his %<t>_lo64
%<t>_bsh = OpShiftLeftLogical %ulong %<t>_b48 %<shift16>
%<t>_base = OpShiftRightArithmetic %ulong %<t>_bsh %<shift16>
)")
	              .ReplaceStr("<t>", tag)
	              .ReplaceStr("<imm>", imm)
	              .ReplaceStr("<align4>", align4)
	              .ReplaceStr("<mask16>", mask16)
	              .ReplaceStr("<shift32>", shift32)
	              .ReplaceStr("<shift16>", shift16)
	              .ReplaceStr("<d0>", operand_variable_to_str(inst.src[0], 0).value)
	              .ReplaceStr("<d1>", operand_variable_to_str(inst.src[0], 1).value)
	              .ReplaceStr("<d2>", operand_variable_to_str(inst.src[0], 2).value);
	if (!emit_address_words(spirv, inst, tag, "%" + tag + "_base", "%" + tag + "_off", "%" + tag + "_bytes", components,
	                        SpirvType::Uint, &source))
	{
		return false;
	}
	*dst_source += source;
	return true;
}

// Pixel, compute and geometry-pass programs read runtime V#s at guest device addresses.
static bool ScalarBufferUsesGuestAddress(const Spirv* spirv, const ShaderInstruction& inst)
{
	const auto* bind           = spirv->GetBindInfo();
	const auto* vertex         = spirv->GetVsInputInfo();
	const bool  vertex_front   = vertex != nullptr && vertex->gs_prolog;
	const int   user_data_base = vertex_front ? 8 : 0;
	const bool  stage          = spirv->GetPsInputInfo() != nullptr || spirv->UsesGeometryCompute() ||
	                    spirv->GetCode().GetType() == ShaderType::Compute;
	if (!Config::IsNextGen() || bind == nullptr || !ShaderScalarBufferUsesRuntimeDescriptor(*bind, inst, user_data_base))
	{
		return false;
	}
	// A vertex front's SGPRs below its user data hold system values at entry: a
	// V# there, or one that replaced a bound descriptor, was built by the shader.
	return stage || (vertex_front && (inst.src[0].register_id + 4 <= user_data_base ||
	                                  ShaderBufferConsumerRedefinesDescriptor(*bind, inst)));
}

static bool RecompileZeroSBufferLoad(const ShaderInstruction& inst, uint32_t components, const ShaderBindResources* bind_info,
                                     String8* dst_source)
{
	if (bind_info == nullptr || dst_source == nullptr || inst.src_num == 0 || inst.src[0].type != ShaderOperandType::Sgpr)
	{
		return false;
	}
	bool zero_descriptor = false;
	for (int i = 0; i < bind_info->zero_sbuffer_resources.buffers_num; ++i)
	{
		zero_descriptor = zero_descriptor || bind_info->zero_sbuffer_resources.start_register[i] == inst.src[0].register_id;
	}
	if (!zero_descriptor)
	{
		return false;
	}
	String8 source;
	for (uint32_t component = 0; component < components; ++component)
	{
		const auto dst = operand_variable_to_str(inst.dst, static_cast<int>(component));
		if (dst.type != SpirvType::Uint || dst.value.IsEmpty())
		{
			return false;
		}
		source += String8::FromPrintf("               OpStore %%%s %%uint_0\n", dst.value.c_str());
	}
	*dst_source += source;
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_SBufferLoadDword_SdstSvSoffset)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (ScalarBufferUsesGuestAddress(spirv, inst))
	{
		return EmitGuestScalarBufferLoad(code, spirv, inst, index, 1u, dst_source);
	}
	if (buffer_reads_by_address(spirv, inst, 0))
	{
		return EmitAddressScalarBufferLoad(spirv, inst, index, 1u, dst_source);
	}
	if (RecompileZeroSBufferLoad(inst, 1, bind_info, dst_source))
	{
		return true;
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		auto    dst_value   = operand_variable_to_str(inst.dst);
		auto    src0_value0 = operand_variable_to_str(inst.src[0], 0);
		auto    src0_value1 = operand_variable_to_str(inst.src[0], 1);
		String8 index_str   = String8::FromPrintf("%u", index);
		String8 load1;

		if (dst_value.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src0_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }
		if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
		{
			return false;
		}

		const String8 sub_mask = spirv->GetConstantUint(Config::IsNextGen() ? 0x0000ffffu : 0x00000fffu);
		static const char* text_plain = R"(
        <load1>
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
        %t1sub_raw_<index> = OpLoad %uint %<src0_value1>
        %t1sub_<index> = OpBitwiseAnd %uint %t1sub_raw_<index> %<sub_mask>
        %t1off_<index> = OpIAdd %uint %t1_<index> %t1sub_<index>
        %t102_<index> = OpBitcast %int %t1off_<index>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword %<p0> %temp_int_1 %temp_int_2
)";
		static const char* text_imm   = R"(
        <load1>
        %t1imm_<index> = OpIAdd %uint %t1_<index> %<imm>
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
        %t1sub_raw_<index> = OpLoad %uint %<src0_value1>
        %t1sub_<index> = OpBitwiseAnd %uint %t1sub_raw_<index> %<sub_mask>
        %t1off_<index> = OpIAdd %uint %t1imm_<index> %t1sub_<index>
        %t102_<index> = OpBitcast %int %t1off_<index>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword %<p0> %temp_int_1 %temp_int_2
)";
		const char*        text       = (inst.smem_imm_offset != 0) ? text_imm : text_plain;
		*dst_source += String8(text)
		                   .ReplaceStr("<load1>", load1)
		                   .ReplaceStr("<index>", index_str)
		                   .ReplaceStr("<src0_value0>", src0_value0.value)
		                   .ReplaceStr("<src0_value1>", src0_value1.value)
		                   .ReplaceStr("<sub_mask>", sub_mask)
		                   .ReplaceStr("<p0>", dst_value.value)
		                   .ReplaceStr("<imm>", spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset)));

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_SBufferLoadDwordx2_Sdst2SvSoffset)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (ScalarBufferUsesGuestAddress(spirv, inst))
	{
		return EmitGuestScalarBufferLoad(code, spirv, inst, index, 2u, dst_source);
	}
	if (buffer_reads_by_address(spirv, inst, 0))
	{
		return EmitAddressScalarBufferLoad(spirv, inst, index, 2u, dst_source);
	}
	if (RecompileZeroSBufferLoad(inst, 2, bind_info, dst_source))
	{
		return true;
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    src0_value0 = operand_variable_to_str(inst.src[0], 0);
		auto    src0_value1 = operand_variable_to_str(inst.src[0], 1);
		String8 index_str   = String8::FromPrintf("%u", index);
		String8 load1;

		if (dst_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src0_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }
		if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
		{
			return false;
		}

		const String8 sub_mask = spirv->GetConstantUint(Config::IsNextGen() ? 0x0000ffffu : 0x00000fffu);
		static const char* text_plain = R"(
        <load1>
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
        %t1sub_raw_<index> = OpLoad %uint %<src0_value1>
        %t1sub_<index> = OpBitwiseAnd %uint %t1sub_raw_<index> %<sub_mask>
        %t1off_<index> = OpIAdd %uint %t1_<index> %t1sub_<index>
        %t102_<index> = OpBitcast %int %t1off_<index>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword_2 %<p0> %<p1> %temp_int_1 %temp_int_2
)";
		static const char* text_imm   = R"(
        <load1>
        %t1imm_<index> = OpIAdd %uint %t1_<index> %<imm>
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
        %t1sub_raw_<index> = OpLoad %uint %<src0_value1>
        %t1sub_<index> = OpBitwiseAnd %uint %t1sub_raw_<index> %<sub_mask>
        %t1off_<index> = OpIAdd %uint %t1imm_<index> %t1sub_<index>
        %t102_<index> = OpBitcast %int %t1off_<index>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword_2 %<p0> %<p1> %temp_int_1 %temp_int_2
)";
		const char*        text       = (inst.smem_imm_offset != 0) ? text_imm : text_plain;
		*dst_source += String8(text)
		                   .ReplaceStr("<load1>", load1)
		                   .ReplaceStr("<index>", index_str)
		                   .ReplaceStr("<src0_value0>", src0_value0.value)
		                   .ReplaceStr("<src0_value1>", src0_value1.value)
		                   .ReplaceStr("<sub_mask>", sub_mask)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<imm>", spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset)));

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_SBufferLoadDwordx4_Sdst4SvSoffset)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (ScalarBufferUsesGuestAddress(spirv, inst))
	{
		return EmitGuestScalarBufferLoad(code, spirv, inst, index, 4u, dst_source);
	}
	if (buffer_reads_by_address(spirv, inst, 0))
	{
		return EmitAddressScalarBufferLoad(spirv, inst, index, 4u, dst_source);
	}
	if (RecompileZeroSBufferLoad(inst, 4, bind_info, dst_source))
	{
		return true;
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		// EXIT_NOT_IMPLEMENTED(!operand_is_constant(inst.src[1]));

		auto dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto src0_value0 = operand_variable_to_str(inst.src[0], 0);
		auto src0_value1 = operand_variable_to_str(inst.src[0], 1);
		// String8 offset      = spirv->GetConstant(inst.src[1]);

		if (dst_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src0_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }

		if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }

		String8 index_str = String8::FromPrintf("%u", index);

		String8 load1;

		if (!operand_load_uint(spirv, inst.src[1], "t1_<index>", index_str, &load1))
		{
			return false;
		}

		// Optional SMEM immediate: final byte offset = SGPR soffset + signed imm
		// (captured s_buffer_load_dwordx4 s[…], s[…], s24 offset:0x10).
		const String8 sub_mask = spirv->GetConstantUint(Config::IsNextGen() ? 0x0000ffffu : 0x00000fffu);
		static const char* text_plain = R"(
        <load1>
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
        %t1sub_raw_<index> = OpLoad %uint %<src0_value1>
        %t1sub_<index> = OpBitwiseAnd %uint %t1sub_raw_<index> %<sub_mask>
        %t1off_<index> = OpIAdd %uint %t1_<index> %t1sub_<index>
        %t102_<index> = OpBitcast %int %t1off_<index>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword_4 %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2
)";
		static const char* text_imm   = R"(
        <load1>
        %t1imm_<index> = OpIAdd %uint %t1_<index> %<imm>
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
        %t1sub_raw_<index> = OpLoad %uint %<src0_value1>
        %t1sub_<index> = OpBitwiseAnd %uint %t1sub_raw_<index> %<sub_mask>
        %t1off_<index> = OpIAdd %uint %t1imm_<index> %t1sub_<index>
        %t102_<index> = OpBitcast %int %t1off_<index>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword_4 %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2
)";
		const char*        text       = (inst.smem_imm_offset != 0) ? text_imm : text_plain;
		*dst_source += String8(text)
		                   .ReplaceStr("<load1>", load1)
		                   .ReplaceStr("<src0_value0>", src0_value0.value)
		                   .ReplaceStr("<src0_value1>", src0_value1.value)
		                   .ReplaceStr("<sub_mask>", sub_mask)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value)
		                   .ReplaceStr("<imm>", spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset)))
		                   .ReplaceStr("<index>", index_str);

		return true;
	}

	return false;
}

// s_buffer_load byte offset as %t102_<index> (int): an inline/literal
// constant, or an SGPR, VCC word or M0 read at execution time.
String8 Spirv::WrapVertexScalarBufferProbe(const ShaderInstruction& inst, uint32_t index,
                                          uint32_t site, const String8& original)
{
	if (!UsesVertexClipProbe() || site >= kVertexScalarBufferProbeSites || inst.src_num < 2 ||
	    inst.src[0].type != ShaderOperandType::Sgpr || inst.src[0].size != 4 ||
	    inst.dst.size <= 0 || inst.dst.size > 16)
	{
		return original;
	}
	const uint32_t components = static_cast<uint32_t>(inst.dst.size);
	// A destination word with no SPIR-V variable (for example the second word of a VCC pair) cannot be observed.
	for (uint32_t word = 0; word < components; ++word)
	{
		if (operand_variable_to_str(inst.dst, word).value.IsEmpty()) { return original; }
	}
	String8 before;
	const auto tag = String8::FromPrintf("vs_sbuffer_%u", index);
	if (!operand_load_uint(this, inst.src[1], tag + "_offset_raw", tag, &before)) { return original; }
	before += String8::FromPrintf("\n%%%s_offset = OpIAdd %%uint %%%s_offset_raw %%%s\n",
	                              tag.c_str(), tag.c_str(), GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset)).c_str());
	for (uint32_t word = 0; word < 4u; ++word)
	{
		before += String8::FromPrintf("%%vs_sbuffer_desc_%u_%u = OpLoad %%uint %%%s\n", index, word,
		                              operand_variable_to_str(inst.src[0], word).value.c_str());
	}
	const auto pointer = [&](uint32_t field)
	{
		return String8::FromPrintf("%%vs_sbuffer_ptr_%u_%u = OpAccessChain %%_ptr_StorageBuffer_uint %%vertex_clip_probe %%int_51 %%%s\n",
		                           index, field, GetConstantInt(static_cast<int>(site * kVertexScalarBufferProbeWords + field)).c_str());
	};
	String8 after = pointer(0u);
	after += String8::FromPrintf(
	    "%%vs_sbuffer_claim_ptr_%u = OpCopyObject %%_ptr_StorageBuffer_uint %%vs_sbuffer_ptr_%u_0\n"
	    "%%vs_sbuffer_prior_%u = OpAtomicCompareExchange %%uint %%vs_sbuffer_claim_ptr_%u %%uint_1 %%uint_72 %%uint_0 %%uint_1 %%uint_0\n"
	    "%%vs_sbuffer_won_%u = OpIEqual %%bool %%vs_sbuffer_prior_%u %%uint_0\n"
	    "OpSelectionMerge %%vs_sbuffer_merge_%u None\n"
	    "OpBranchConditional %%vs_sbuffer_won_%u %%vs_sbuffer_store_%u %%vs_sbuffer_merge_%u\n"
	    "%%vs_sbuffer_store_%u = OpLabel\n",
	    index, index, index, index, index, index, index, index, index, index, index);
	const auto store = [&](uint32_t field, const String8& value)
	{
		after += pointer(field);
		after += String8::FromPrintf("OpStore %%vs_sbuffer_ptr_%u_%u %s\n", index, field, value.c_str());
	};
	store(1u, String8("%") + GetConstantUint(inst.pc));
	store(2u, String8("%") + GetConstantUint(components));
	store(3u, String8::FromPrintf("%%%s_offset", tag.c_str()));
	for (uint32_t word = 0; word < 4u; ++word)
	{
		store(4u + word, String8::FromPrintf("%%vs_sbuffer_desc_%u_%u", index, word));
	}
	for (uint32_t word = 0; word < components; ++word)
	{
		after += String8::FromPrintf("%%vs_sbuffer_value_%u_%u = OpLoad %%uint %%%s\n", index, word,
		                             operand_variable_to_str(inst.dst, word).value.c_str());
		store(8u + word, String8::FromPrintf("%%vs_sbuffer_value_%u_%u", index, word));
	}
	after += String8::FromPrintf("OpBranch %%vs_sbuffer_merge_%u\n%%vs_sbuffer_merge_%u = OpLabel\n", index, index);
	return before + original + after;
}

static String8 SBufferOffsetDefinition(Spirv* spirv, const ShaderOperand& descriptor, const ShaderOperand& offset,
                                       uint32_t index, int32_t immediate)
{
	const auto    src0_value1 = operand_variable_to_str(descriptor, 1);
	const String8 sub_mask    = spirv->GetConstantUint(Config::IsNextGen() ? 0x0000ffffu : 0x00000fffu);
	String8       definition;
	String8       base_uint;
	if (operand_is_constant(offset))
	{
		const auto c_uint = String8::FromPrintf("%%t102_c_%u", index);
		definition += String8::FromPrintf("        %s = OpBitcast %%uint %%%s\n", c_uint.c_str(), spirv->GetConstant(offset).c_str());
		base_uint = c_uint;
	} else
	{
		const auto raw = String8::FromPrintf("%%t102_raw_%u", index);
		definition += String8::FromPrintf("        %s = OpLoad %%uint %%%s\n", raw.c_str(), operand_variable_to_str(offset).value.c_str());
		if (immediate != 0)
		{
			const auto adjusted = String8::FromPrintf("%%t102_imm_%u", index);
			definition += String8::FromPrintf("        %s = OpIAdd %%uint %s %%%s\n", adjusted.c_str(), raw.c_str(),
			                                  spirv->GetConstantUint(static_cast<uint32_t>(immediate)).c_str());
			base_uint = adjusted;
		} else
		{
			base_uint = raw;
		}
	}
	const auto sub_raw = String8::FromPrintf("%%t102_sub_raw_%u", index);
	const auto sub     = String8::FromPrintf("%%t102_sub_%u", index);
	const auto total   = String8::FromPrintf("%%t102_off_%u", index);
	definition += String8::FromPrintf("        %s = OpLoad %%uint %%%s\n", sub_raw.c_str(), src0_value1.value.c_str());
	definition += String8::FromPrintf("        %s = OpBitwiseAnd %%uint %s %%%s\n", sub.c_str(), sub_raw.c_str(), sub_mask.c_str());
	definition += String8::FromPrintf("        %s = OpIAdd %%uint %s %s\n", total.c_str(), base_uint.c_str(), sub.c_str());
	definition += String8::FromPrintf("        %%t102_%u = OpBitcast %%int %s", index, total.c_str());
	return definition;
}

KYTY_RECOMPILER_FUNC(Recompile_SBufferLoadDwordx8_Sdst8SvSoffset)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (ScalarBufferUsesGuestAddress(spirv, inst))
	{
		return EmitGuestScalarBufferLoad(code, spirv, inst, index, 8u, dst_source);
	}
	if (buffer_reads_by_address(spirv, inst, 0))
	{
		return EmitAddressScalarBufferLoad(spirv, inst, index, 8u, dst_source);
	}
	if (RecompileZeroSBufferLoad(inst, 8, bind_info, dst_source))
	{
		return true;
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (!operand_is_constant(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[1]) condition ignored (continuing)\n"); }

		SpirvValue dst_value[8];

		for (int i = 0; i < 8; i++)
		{
			dst_value[i] = operand_variable_to_str(inst.dst, i);
		}

		auto    src0_value0 = operand_variable_to_str(inst.src[0], 0);
		String8 offset      = spirv->GetConstant(inst.src[1]);

		if (dst_value[0].type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value[0].type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src0_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }

		if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }

		String8 text = R"(
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
<offset_def>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword_8 %<p0> %<p1> %<p2> %<p3> %<p4> %<p5> %<p6> %<p7> %temp_int_1 %temp_int_2
)";

		for (int i = 0; i < 8; i++)
		{
			text = text.ReplaceStr(String8::FromPrintf("<p%d>", i), dst_value[i].value);
		}

		*dst_source += text.ReplaceStr("<offset_def>", SBufferOffsetDefinition(spirv, inst.src[0], inst.src[1], index, inst.smem_imm_offset))
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src0_value0>", src0_value0.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_SBufferLoadDwordx16_Sdst16SvSoffset)
{
	const auto& inst      = code.GetInstructions().At(index);
	const auto* bind_info = spirv->GetBindInfo();
	if (ScalarBufferUsesGuestAddress(spirv, inst))
	{
		return EmitGuestScalarBufferLoad(code, spirv, inst, index, 16u, dst_source);
	}
	if (buffer_reads_by_address(spirv, inst, 0))
	{
		return EmitAddressScalarBufferLoad(spirv, inst, index, 16u, dst_source);
	}
	if (RecompileZeroSBufferLoad(inst, 16, bind_info, dst_source))
	{
		return true;
	}

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (!operand_is_constant(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[1]) condition ignored (continuing)\n"); }

		SpirvValue dst_value[16];

		for (int i = 0; i < 16; i++)
		{
			dst_value[i] = operand_variable_to_str(inst.dst, i);
		}

		auto    src0_value0 = operand_variable_to_str(inst.src[0], 0);
		String8 offset      = spirv->GetConstant(inst.src[1]);

		if (dst_value[0].type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value[0].type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src0_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }

		if (operand_is_exec(inst.dst)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: operand_is_exec(inst.dst) condition ignored (continuing)\n"); }

		String8 text = R"(
        %t100_<index> = OpLoad %uint %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_2 %t101_<index>
<offset_def>
               OpStore %temp_int_1 %t102_<index>
        %t110_<index> = OpFunctionCall %void %sbuffer_load_dword_16 %<p0> %<p1> %<p2> %<p3> %<p4> %<p5> %<p6> %<p7> %<p8> %<p9> %<p10> %<p11> %<p12> %<p13> %<p14> %<p15> %temp_int_1 %temp_int_2
)";

		for (int i = 0; i < 16; i++)
		{
			text = text.ReplaceStr(String8::FromPrintf("<p%d>", i), dst_value[i].value);
		}

		*dst_source += text.ReplaceStr("<offset_def>", SBufferOffsetDefinition(spirv, inst.src[0], inst.src[1], index, inst.smem_imm_offset))
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src0_value0>", src0_value0.value);

		return true;
	}

	return false;
}

// KYTY_RECOMPILER_FUNC(Recompile_SCbranchExecz_Label)
//{
//	const auto& inst = code.GetInstructions().At(index);
//
//	EXIT_NOT_IMPLEMENTED(!operand_is_constant(inst.src[0]));
//
//	EXIT_NOT_IMPLEMENTED(code.ReadBlock(ShaderLabel(inst).GetDst()).is_discard);
//
//	String8 label = ShaderLabel(inst).ToString();
//
//	static const char* text = R"(
//         %execz_u_<index> = OpLoad %uint %execz
//         %execz_b_<index> = OpINotEqual %bool %execz_u_<index> %uint_0
//                OpSelectionMerge %<label> None
//                OpBranchConditional %execz_b_<index> %<label> %t230_<index>
//         %t230_<index> = OpLabel
//)";
//
//	*dst_source += String8(text).ReplaceStr("<index>", String8::FromPrintf("%u", index)).ReplaceStr("<label>", label);
//
//	return true;
// }


static bool recompile_sload_from_extended(uint32_t index, const ShaderInstruction& inst, Spirv* spirv, String8* dst_source, int dword_count)
{
	// A PC-keyed mapping (an EUD or SRT pointer table load) names its table
	// offset; other loads index the EUD by their SMEM offset.
	const auto* bind_info     = spirv->GetBindInfo();
	int         mapped_offset = 0;
	const bool  pc_mapped     = spirv->GetDynamicSLoadOffset(inst.pc, inst.dst.register_id, &mapped_offset);
	if (bind_info == nullptr || (!bind_info->extended.used && !pc_mapped))
	{
		return false;
	}

	const auto* vs_info    = spirv->GetVsInputInfo();
	int         shift_regs = (vs_info != nullptr && vs_info->gs_prolog ? 8 : 0);

	if (shift_regs != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: shift_regs != 0 condition ignored (continuing)\n"); }
	if (!operand_is_constant(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[1]) condition ignored (continuing)\n"); }
	if (!pc_mapped && inst.src[0].register_id != bind_info->extended.start_register) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.src[0].register_id != bind_info->extended.start_register condition ignored (continuing)\n"); }

	// TODO() check pointer

	if (dword_count <= 0 || dword_count > 16)
	{
		return false;
	}
	if (inst.dst.size != dword_count)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != dword_count condition ignored (continuing)\n");
	}

	SpirvValue dst_value[16];
	for (int i = 0; i < dword_count; i++)
	{
		dst_value[i] = (dword_count == 1 ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, i));
		if (dst_value[i].type != SpirvType::Uint)
		{
			KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value[i].type != SpirvType::Uint condition ignored (continuing)\n");
		}
	}

	auto src0_value0 = operand_variable_to_str(inst.src[0], 0);
	auto src0_value1 = operand_variable_to_str(inst.src[0], 1);
	const int offset = pc_mapped ? mapped_offset : static_cast<int>(inst.src[1].constant.u >> 2u);
	if (offset < 0 || offset > SHADER_GEN5_EUD_MAX_DWORDS - dword_count)
	{
		return false;
	}

	if (src0_value0.type != SpirvType::Uint)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Uint condition ignored (continuing)\n");
	}
	if (src0_value1.type != SpirvType::Uint)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value1.type != SpirvType::Uint condition ignored (continuing)\n");
	}

	// Resolve every source dword before emitting any loads. A missing static
	// descriptor field must not silently read row zero or leave partial output.
	// A dword of a descriptor that binds nothing is written zero ({-1, -1}).
	std::array<std::array<int, 2>, 16> mapped_fields {};
	for (int i = 0; i < dword_count; i++)
	{
		int  buffer = 0;
		int  field  = 0;
		bool mapped = spirv->GetDynamicSLoadMappedIndex(inst.pc, offset + i, &buffer, &field);
		if (!mapped)
		{
			mapped = spirv->GetMappedIndex(offset + i, &buffer, &field);
		}
		if (!mapped && pc_mapped && ShaderScalarLoadWritesZero(*bind_info, inst.pc, inst.dst.register_id + i))
		{
			mapped = true;
			buffer = -1;
			field  = -1;
		}
		if (!mapped)
		{
			return false;
		}
		mapped_fields[i] = {buffer, field};
	}

	for (int i = 0; i < dword_count; i++)
	{
		const auto& mapping = mapped_fields[i];
		if (mapping[0] < 0)
		{
			*dst_source += String8::FromPrintf("OpStore %%%s %%%s\n", dst_value[i].value.c_str(), spirv->GetConstantUint(0u).c_str());
			continue;
		}
		const auto id = String8::FromPrintf("vsharp_%u_%d_value_%s", index, i, dst_value[i].value.c_str());
		*dst_source += spirv->EmitMetadataLoad(mapping[0], mapping[1], id);
		*dst_source += String8::FromPrintf("OpStore %%%s %%%s\n", dst_value[i].value.c_str(), id.c_str());
	}

	return true;
}

// Materialize S_LOAD from the Gen5 vertex attribute table (fetch_attrib_reg).
// Destinations receive the snapshotted guest dwords so later SBfe/SLshl see defined values.
static bool recompile_sload_from_fetch_attrib(uint32_t index, const ShaderInstruction& inst, Spirv* spirv, String8* dst_source,
                                              int dword_count)
{
	const auto* vs_info = spirv->GetVsInputInfo();
	if (vs_info == nullptr || !vs_info->fetch_embedded || vs_info->fetch_external || vs_info->fetch_inline)
	{
		return false;
	}

	int shift_regs = (vs_info->gs_prolog ? 8 : 0);
	if (inst.src[0].register_id != vs_info->fetch_attrib_reg + shift_regs)
	{
		return false;
	}

	if (!operand_is_constant(inst.src[1])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[1]) condition ignored (continuing)\n"); }
	if (dword_count <= 0 || dword_count > 4) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dword_count <= 0 || dword_count > 4 condition ignored (continuing)\n"); }
	if (inst.dst.size != dword_count) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: inst.dst.size != dword_count condition ignored (continuing)\n"); }

	int dword_index = static_cast<int>(inst.src[1].constant.u >> 2u);
	if (dword_index < 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dword_index < 0 condition ignored (continuing)\n"); }
	if (dword_index + dword_count > vs_info->fetch_attrib_data_num) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dword_index + dword_count > vs_info->fetch_attrib_data_num condition ignored (continuing)\n"); }

	static const char* text = R"(
		         %sload_attr_<index> = OpBitcast %uint %<const>
		               OpStore %<reg> %sload_attr_<index>
				)";

	for (int i = 0; i < dword_count; i++)
	{
		auto dst = (dword_count == 1 ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, i));
		if (dst.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst.type != SpirvType::Uint condition ignored (continuing)\n"); }

		uint32_t value = vs_info->fetch_attrib_data[dword_index + i];
		*dst_source += String8(text)
		                   .ReplaceStr("<reg>", dst.value)
		                   .ReplaceStr("<const>", spirv->GetConstantUint(value))
		                   .ReplaceStr("<index>", String8::FromPrintf("%u_%d", index, i));
	}

	return true;
}

// Whether entry is the first heap texture with its loop (by_load false) or its
// load (by_load true), which declares and writes that record index.
static bool ShaderHeapFirstRecordEntry(const ShaderBindResources& bind, uint32_t entry, bool by_load)
{
	const auto& heap = bind.heap_textures.At(entry);
	for (uint32_t prior = 0; prior < entry; ++prior)
	{
		const auto& other = bind.heap_textures.At(prior);
		if (other.slot_pc != UINT32_MAX && (by_load ? other.load_pc == heap.load_pc : other.slot_pc == heap.slot_pc))
		{
			return false;
		}
	}
	return true;
}

String8 Spirv::HeapRecordVariables() const
{
	String8 source;
	for (uint32_t entry = 0; m_bind != nullptr && entry < m_bind->heap_textures.Size(); ++entry)
	{
		const auto& heap = m_bind->heap_textures.At(entry);
		if (heap.slot_pc == UINT32_MAX)
		{
			continue;
		}
		if (ShaderHeapFirstRecordEntry(*m_bind, entry, false))
		{
			source += String8::FromPrintf("%%heap_slot_%u = OpVariable %%_ptr_Function_uint Function\n", heap.slot_pc);
		}
		if (ShaderHeapFirstRecordEntry(*m_bind, entry, true))
		{
			source += String8::FromPrintf("%%heap_record_%u = OpVariable %%_ptr_Function_uint Function\n", heap.load_pc);
		}
	}
	return source;
}

// The loop's S_MUL_I32 keeps the record index it scales, a heap load keeps the
// one it read with (a later iteration may rescale it before the image read),
// and the image read selects the metadata of that record's texture. Every
// record inside the light V# binds one, so the loaded words survive only for a
// record past it, which the guest loop does not reach.
String8 Spirv::MaterializeHeapTextures(const ShaderInstruction& inst) const
{
	String8                  source;
	const ShaderHeapTexture* first = nullptr;
	for (uint32_t entry = 0; entry < m_bind->heap_textures.Size(); ++entry)
	{
		const auto& heap = m_bind->heap_textures.At(entry);
		if (heap.slot_pc == inst.pc && ShaderHeapFirstRecordEntry(*m_bind, entry, false))
		{
			const auto index = operand_variable_to_str(heap.slot_index);
			source += String8::FromPrintf("%%heap_slot_value_%u = OpLoad %%uint %%%s\nOpStore %%heap_slot_%u %%heap_slot_value_%u\n", inst.pc,
			                              index.value.c_str(), inst.pc, inst.pc);
		}
		if (heap.slot_pc != UINT32_MAX && heap.load_pc == inst.pc && ShaderHeapFirstRecordEntry(*m_bind, entry, true))
		{
			source += String8::FromPrintf("%%heap_record_value_%u = OpLoad %%uint %%heap_slot_%u\nOpStore %%heap_record_%u %%heap_record_value_%u\n",
			                              inst.pc, heap.slot_pc, inst.pc, inst.pc);
		}
		first = first == nullptr && heap.consumer_pc == inst.pc ? &heap : first;
	}
	if (first == nullptr)
	{
		return source;
	}
	const bool select = first->slot_pc != UINT32_MAX;
	if (select)
	{
		source += String8::FromPrintf("%%heap_k_%u = OpLoad %%uint %%heap_record_%u\n", inst.pc, first->load_pc);
	}
	for (const auto& heap: m_bind->heap_textures)
	{
		if (select && heap.consumer_pc == inst.pc)
		{
			source += String8::FromPrintf("%%heap_hit_%u_%u = OpIEqual %%bool %%heap_k_%u %%%s\n", inst.pc, heap.record, inst.pc,
			                              GetConstantUint(heap.record).c_str());
		}
	}
	for (int word = 0; word < 8; ++word)
	{
		const auto variable = operand_variable_to_str(inst.src[1], word);
		auto       value    = String8::FromPrintf("heap_raw_%u_%d", inst.pc, word);
		if (select)
		{
			source += String8::FromPrintf("%%%s = OpLoad %%uint %%%s\n", value.c_str(), variable.value.c_str());
		}
		for (const auto& heap: m_bind->heap_textures)
		{
			if (heap.consumer_pc != inst.pc)
			{
				continue;
			}
			const int  row = m_bind->storage_buffers.buffers_num + heap.texture_index * 2 + word / 4;
			const auto id  = String8::FromPrintf("heap_tsharp_%u_%u_%d", inst.pc, heap.record, word);
			source += EmitMetadataLoad(row, word % 4, id);
			const auto selected = String8::FromPrintf("heap_sel_%u_%u_%d", inst.pc, heap.record, word);
			source += select ? String8::FromPrintf("%%%s = OpSelect %%uint %%heap_hit_%u_%u %%%s %%%s\n", selected.c_str(), inst.pc, heap.record,
			                                       id.c_str(), value.c_str())
			                 : String8();
			value = select ? selected : id;
		}
		source += String8::FromPrintf("OpStore %%%s %%%s\n", variable.value.c_str(), value.c_str());
	}
	return source;
}

static bool OperandWritesSgpr(const ShaderOperand& operand, int reg)
{
	return operand.type == ShaderOperandType::Sgpr && reg >= operand.register_id && reg < operand.register_id + operand.size;
}

String8 Spirv::MaterializeAssembledDescriptors(const ShaderInstruction& inst, String8* restore) const
{
	String8 source;
	if (m_bind == nullptr)
	{
		return source;
	}
	for (const auto& record: m_bind->assembled_descriptors)
	{
		if (record.consumer_pc != inst.pc)
		{
			continue;
		}
		for (int field = 0; field < 4; ++field)
		{
			const int     reg = record.register_id + field;
			ShaderOperand word;
			word.type        = ShaderOperandType::Sgpr;
			word.register_id = reg;
			word.size        = 1;
			const auto variable = operand_variable_to_str(word);
			const auto id       = String8::FromPrintf("assembled_vsharp_%u_%d", inst.pc, field);
			// Preserve the guest V# words across the consumer so a later spill or
			// guest-address read sees the original descriptor instead of our slot.
			if (restore != nullptr && !OperandWritesSgpr(inst.dst, reg) && !OperandWritesSgpr(inst.dst2, reg))
			{
				const auto saved = String8::FromPrintf("assembled_vsharp_saved_%u_%d", inst.pc, field);
				source += String8::FromPrintf("%%%s = OpLoad %%uint %%%s\n", saved.c_str(), variable.value.c_str());
				*restore += String8::FromPrintf("OpStore %%%s %%%s\n", variable.value.c_str(), saved.c_str());
			}
			source += EmitMetadataLoad(record.resource_index, field, id);
			source += String8::FromPrintf("OpStore %%%s %%%s\n", variable.value.c_str(), id.c_str());
		}
	}
	// A constant S# takes its sampler's metadata the same way.
	for (const auto& constant: m_bind->constant_samplers)
	{
		if (constant.consumer_pc != inst.pc)
		{
			continue;
		}
		const int row = m_bind->storage_buffers.buffers_num + m_bind->textures2D.textures_num * 2 + constant.sampler_index;
		for (int field = 0; field < 4; ++field)
		{
			const auto variable = operand_variable_to_str(inst.src[2], field);
			const auto id       = String8::FromPrintf("constant_ssharp_%u_%d", inst.pc, field);
			if (restore != nullptr && inst.src[2].type == ShaderOperandType::Sgpr &&
			    !OperandWritesSgpr(inst.dst, inst.src[2].register_id + field) &&
			    !OperandWritesSgpr(inst.dst2, inst.src[2].register_id + field))
			{
				const auto saved = String8::FromPrintf("constant_ssharp_saved_%u_%d", inst.pc, field);
				source += String8::FromPrintf("%%%s = OpLoad %%uint %%%s\n", saved.c_str(), variable.value.c_str());
				*restore += String8::FromPrintf("OpStore %%%s %%%s\n", variable.value.c_str(), saved.c_str());
			}
			source += EmitMetadataLoad(row, field, id);
			source += String8::FromPrintf("OpStore %%%s %%%s\n", variable.value.c_str(), id.c_str());
		}
	}
	return source + MaterializeHeapTextures(inst);
}

// fetch_buffer_reg SLoads feed DetectFetch buffer-descriptor tracking; destinations
// are not consumed after BufferLoad→Fetch rewrite. Keep as recognized no-op.
static bool recompile_sload_fetch_buffer_meta(const ShaderInstruction& inst, Spirv* spirv)
{
	const auto* vs_info = spirv->GetVsInputInfo();
	if (vs_info == nullptr || !vs_info->fetch_embedded || vs_info->fetch_external || vs_info->fetch_inline)
	{
		return false;
	}

	int shift_regs = (vs_info->gs_prolog ? 8 : 0);
	return inst.src[0].register_id == vs_info->fetch_buffer_reg + shift_regs;
}

// s_load through a guest pointer that is not the mapped extended pointer:
// ADDR = SGPR[base][47:0] + offset with the low two bits cleared (RDNA2 SMEM).
static bool recompile_sload_guest(uint32_t index, const ShaderInstruction& inst, Spirv* spirv, String8* dst_source, int dword_count)
{
	const auto* bind          = spirv->GetBindInfo();
	int         mapped_offset = 0;
	// The 64-bit base is an SGPR pair or VCC (a pointer an earlier load placed there).
	const bool pair_base = inst.src[0].type == ShaderOperandType::Sgpr || inst.src[0].type == ShaderOperandType::VccLo;
	bool       has_guest_load_record = false;
	if (bind != nullptr)
	{
		for (const auto& record: bind->dynamic_sloads.records)
		{
			if (record.instruction_pc == inst.pc && record.guest_load)
			{
				has_guest_load_record = true;
				break;
			}
		}
	}
	if (!spirv->UsesGuestDeviceAddress() || bind == nullptr || !pair_base ||
	    (bind->extended.used && inst.src[0].type == ShaderOperandType::Sgpr &&
	     inst.src[0].register_id == bind->extended.start_register && !ShaderEudDescriptorLoadIsUnmapped(*bind, inst) &&
	     !has_guest_load_record) ||
	    spirv->GetDynamicSLoadOffset(inst.pc, inst.dst.register_id, &mapped_offset))
	{
		return false;
	}
	const auto i      = String8::FromPrintf("sg_%u", index);
	uint32_t   bound_words_mask = 0u;
	if (dword_count > 0 && dword_count <= 16)
	{
		for (const auto& record: bind->dynamic_sloads.records)
		{
			if (record.instruction_pc != inst.pc || !record.guest_load)
			{
				continue;
			}
			const int rel = record.destination_register - inst.dst.register_id;
			for (int word = 0; word < record.dword_count; ++word)
			{
				const int pos = rel + word;
				if (pos >= 0 && pos < dword_count)
				{
					bound_words_mask |= (1u << static_cast<uint32_t>(pos));
				}
			}
		}
	}
	const bool all_words_bound =
	    dword_count > 0 && dword_count <= 16 && bound_words_mask == ((1u << static_cast<uint32_t>(dword_count)) - 1u);

	String8 source;
	if (!all_words_bound)
	{
		const auto base0  = operand_variable_to_str(inst.src[0], 0);
		const auto base1  = operand_variable_to_str(inst.src[0], 1);
		String8    offset = String8::FromPrintf("%%%s_off = OpCopyObject %%uint %%%s\n", i.c_str(), spirv->GetConstantUint(0u).c_str());
		if (operand_is_constant(inst.src[1]))
		{
			offset = String8::FromPrintf("%%%s_off = OpCopyObject %%uint %%%s\n", i.c_str(), spirv->GetConstantUint(inst.src[1].constant.u).c_str());
		} else if (inst.src[1].type == ShaderOperandType::Sgpr || inst.src[1].type == ShaderOperandType::VccLo ||
		           inst.src[1].type == ShaderOperandType::VccHi || inst.src[1].type == ShaderOperandType::M0)
		{
			offset = String8::FromPrintf("%%%s_off = OpLoad %%uint %%%s\n", i.c_str(), operand_variable_to_str(inst.src[1]).value.c_str());
		} else
		{
			return false;
		}
		source = offset;
		source += String8::FromPrintf("%%%s_imm = OpIAdd %%uint %%%s_off %%%s\n", i.c_str(), i.c_str(),
		                              spirv->GetConstantUint(static_cast<uint32_t>(inst.smem_imm_offset)).c_str());
		source += String8(R"(
%<i>_blo = OpLoad %uint %<b0>
%<i>_braw = OpLoad %uint %<b1>
%<i>_bhi = OpBitwiseAnd %uint %<i>_braw %<mask48>
%<i>_sum = OpIAdd %uint %<i>_blo %<i>_imm
%<i>_carry_b = OpULessThan %bool %<i>_sum %<i>_blo
%<i>_carry = OpSelect %uint %<i>_carry_b %uint_1 %uint_0
%<i>_hi = OpIAdd %uint %<i>_bhi %<i>_carry
%<i>_lo = OpBitwiseAnd %uint %<i>_sum %<align>
)")
		              .ReplaceStr("<i>", i)
		              .ReplaceStr("<b0>", base0.value)
		              .ReplaceStr("<b1>", base1.value)
		              .ReplaceStr("<mask48>", spirv->GetConstantUint(0xffffu))
		              .ReplaceStr("<align>", spirv->GetConstantUint(0xfffffffcu));
		if (!spirv->EmitGuestLoad(i + "_lo", i + "_hi", dword_count, i, &source, false, index))
		{
			return false;
		}
		for (int word = 0; word < dword_count; word++)
		{
			if ((bound_words_mask & (1u << static_cast<uint32_t>(word))) != 0u)
			{
				continue;
			}
			const auto dst = dword_count == 1 ? operand_variable_to_str(inst.dst) : operand_variable_to_str(inst.dst, word);
			source += String8::FromPrintf("               OpStore %%%s %%%s_d%d\n", dst.value.c_str(), i.c_str(), word);
		}
	}
	// A descriptor bound from this load is consumed through its binding, whose base dword is
	// the descriptor slot; the raw guest base would index the descriptor array out of range.
	for (const auto& record: bind->dynamic_sloads.records)
	{
		if (record.instruction_pc != inst.pc || !record.guest_load)
		{
			continue;
		}
		for (int word = 0; word < record.dword_count; word++)
		{
			int row   = 0;
			int field = 0;
			spirv->GetDynamicSLoadRecordField(record, word, &row, &field);
			const auto dst = dword_count == 1
			                     ? operand_variable_to_str(inst.dst)
			                     : operand_variable_to_str(inst.dst, record.destination_register - inst.dst.register_id + word);
			const auto id  = String8::FromPrintf("%s_bound_%d_%d", i.c_str(), record.destination_register, word);
			source += spirv->EmitMetadataLoad(row, field, id);
			source += String8::FromPrintf("               OpStore %%%s %%%s\n", dst.value.c_str(), id.c_str());
		}
	}
	*dst_source += source;
	return true;
}

KYTY_RECOMPILER_FUNC(Recompile_SLoadDword_SdstSbaseSoffset)
{
	const auto& inst = code.GetInstructions().At(index);

	if (recompile_sload_guest(index, inst, spirv, dst_source, 1))
	{
		return true;
	}

	if (recompile_sload_from_fetch_attrib(index, inst, spirv, dst_source, 1))
	{
		return true;
	}
	if (recompile_sload_fetch_buffer_meta(inst, spirv))
	{
		return true;
	}
	return recompile_sload_from_extended(index, inst, spirv, dst_source, 1);
}

KYTY_RECOMPILER_FUNC(Recompile_SLoadDwordx2_Sdst2Ssrc02Ssrc1)
{
	const auto& inst = code.GetInstructions().At(index);

	if (recompile_sload_guest(index, inst, spirv, dst_source, 2))
	{
		return true;
	}

	if (recompile_sload_from_fetch_attrib(index, inst, spirv, dst_source, 2))
	{
		return true;
	}
	if (recompile_sload_fetch_buffer_meta(inst, spirv))
	{
		return true;
	}
	return recompile_sload_from_extended(index, inst, spirv, dst_source, 2);
}

KYTY_RECOMPILER_FUNC(Recompile_SLoadDwordx4_Sdst4SbaseSoffset)
{
	const auto& inst = code.GetInstructions().At(index);

	if (recompile_sload_guest(index, inst, spirv, dst_source, 4))
	{
		return true;
	}

	if (recompile_sload_from_fetch_attrib(index, inst, spirv, dst_source, 4))
	{
		return true;
	}
	if (recompile_sload_fetch_buffer_meta(inst, spirv))
	{
		return true;
	}
	return recompile_sload_from_extended(index, inst, spirv, dst_source, 4);
}

KYTY_RECOMPILER_FUNC(Recompile_SLoadDwordx8_Sdst8SbaseSoffset)
{
	const auto& inst = code.GetInstructions().At(index);

	if (recompile_sload_guest(index, inst, spirv, dst_source, 8))
	{
		return true;
	}

	if (recompile_sload_fetch_buffer_meta(inst, spirv))
	{
		return true;
	}
	return recompile_sload_from_extended(index, inst, spirv, dst_source, 8);
}

KYTY_RECOMPILER_FUNC(Recompile_SLoadDwordx16_Sdst16SbaseSoffset)
{
	const auto& inst = code.GetInstructions().At(index);
	if (recompile_sload_guest(index, inst, spirv, dst_source, 16))
	{
		return true;
	}
	return recompile_sload_from_extended(index, inst, spirv, dst_source, 16);
}


static bool TBufferFloatLoadSupported(const ShaderInstruction& inst, uint8_t components)
{
	if (!ShaderInstructionLoweringPreconditions(inst) || inst.src_num != 3 || inst.dst.size != components ||
	    inst.mtbuf_components != components || inst.mtbuf_format_is_gen5 != Config::IsNextGen()) { return false; }
	// These emitters perform unconverted 32-bit float loads; other Gen5 formats
	// decode through emit_tbuffer_format_load.
	if (inst.mtbuf_format_is_gen5)
	{
		return SpirvGen5TBufferLoadIsRawFloat(inst);
	}
	switch (components)
	{
		case 1: return inst.mtbuf_format == 0x74u;
		case 2: return inst.mtbuf_format == 0x7bu;
		case 4: return inst.mtbuf_format == 0x7eu;
		default: return false;
	}
}

// Gen5 typed load through a V# that no binding describes. The supported
// formats are unconverted 32-bit floats, so the element dwords are read as
// stored; the instruction's format sizes the element for the range check.
// Vertex stages with an embedded fetch shader keep the stream resolver, which owns the fetched stream V#s.
static bool tbuffer_load_uses_guest_address(const Spirv* spirv, const ShaderInstruction& inst)
{
	const auto* vs_info = spirv->GetVsInputInfo();
	return Config::IsNextGen() && (vs_info == nullptr || !vs_info->fetch_embedded) && buffer_descriptor_is_runtime(spirv, inst) &&
	       spirv->UsesGuestDeviceAddress();
}

static bool emit_guest_tbuffer_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t components,
                                    String8* dst_source)
{
	const uint32_t element_bytes = std::max(ShaderGen5TextureBytesPerElement(inst.mtbuf_format), components * 4u);
	return emit_guest_buffer_load(spirv, inst, instruction_index, components, element_bytes, dst_source);
}

// A Gen5 TBUFFER load of a format the raw float emitters do not serve: one
// element of the instruction's format, decoded with identity DST_SEL.
static bool emit_tbuffer_format_load(Spirv* spirv, const ShaderInstruction& inst, int instruction_index, uint32_t components,
                                     String8* dst_source)
{
	if (!SpirvGen5TBufferLoadDecodes(inst) || !ShaderInstructionLoweringPreconditions(inst) || inst.src_num != 3 ||
	    inst.dst.size != static_cast<int>(components) || inst.mtbuf_components != components)
	{
		return false;
	}
	if (tbuffer_load_uses_guest_address(spirv, inst))
	{
		return emit_guest_typed_buffer_load(spirv, inst, instruction_index, components, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}
	return emit_gen5_mubuf_format_load(spirv, inst, instruction_index, components, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_TBufferLoadFormatX_Vdata1VaddrSvSoffsIdxenFloat1)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!TBufferFloatLoadSupported(inst, 1)) { return emit_tbuffer_format_load(spirv, inst, static_cast<int>(index), 1u, dst_source); }
	if (tbuffer_load_uses_guest_address(spirv, inst))
	{
		return emit_guest_tbuffer_load(spirv, inst, static_cast<int>(index), 1u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_tbuffer_load(spirv, inst, static_cast<int>(index), "tbuffer_load_format_x", inst.mtbuf_format, 1, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		// TODO() check VSKIP
		// TODO() check EXEC

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
               OpStore %temp_int_5 %int_36
        %t110_<index> = OpFunctionCall %void %tbuffer_load_format_x %<p0> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_TBufferLoadFormatXyzw_Vdata4VaddrSvSoffsIdxenFloat4)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!TBufferFloatLoadSupported(inst, 4)) { return emit_tbuffer_format_load(spirv, inst, static_cast<int>(index), 4u, dst_source); }
	if (tbuffer_load_uses_guest_address(spirv, inst))
	{
		return emit_guest_tbuffer_load(spirv, inst, static_cast<int>(index), 4u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_tbuffer_load(spirv, inst, static_cast<int>(index), "tbuffer_load_format_xyzw", inst.mtbuf_format, 4, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto    src0_value  = operand_variable_to_str(inst.src[0]);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		// TODO() check VSKIP
		// TODO() check EXEC

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0>
        %t101_<index> = OpBitcast %int %t100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %<offset>
               OpStore %temp_int_5 %int_119
        %t110_<index> = OpFunctionCall %void %tbuffer_load_format_xyzw %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0>", src0_value.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value);

		return true;
	}

	return false;
}

KYTY_RECOMPILER_FUNC(Recompile_TBufferLoadFormatXy_Vdata2VaddrSvSoffsIdxenFloat2)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!TBufferFloatLoadSupported(inst, 2)) { return emit_tbuffer_format_load(spirv, inst, static_cast<int>(index), 2u, dst_source); }
	if (tbuffer_load_uses_guest_address(spirv, inst))
	{
		return emit_guest_tbuffer_load(spirv, inst, static_cast<int>(index), 2u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}
	if (Config::IsNextGen())
	{
		return emit_gen5_tbuffer_load(spirv, inst, static_cast<int>(index), "tbuffer_load_format_xy", inst.mtbuf_format, 2, dst_source);
	}
	if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }
	auto dst0 = operand_variable_to_str(inst.dst, 0);
	auto dst1 = operand_variable_to_str(inst.dst, 1);
	auto addr = operand_variable_to_str(inst.src[0]);
	auto desc0 = operand_variable_to_str(inst.src[1], 0);
	auto desc1 = operand_variable_to_str(inst.src[1], 1);
	String8 offset = GetBufferOffsetIntConstant(spirv, inst.src[2]);
	if (dst0.type != SpirvType::Float || dst1.type != SpirvType::Float || addr.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst0.type != SpirvType::Float || dst1.type != SpirvType::Float || addr.type != SpirvType::Float condition ignored (continuing)\n"); }
	if (desc0.type != SpirvType::Uint || desc1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: desc0.type != SpirvType::Uint || desc1.type != SpirvType::Uint condition ignored (continuing)\n"); }
	static const char* text = R"(
%txy_addr_<index> = OpLoad %float %<addr>
%txy_index_<index> = OpBitcast %int %txy_addr_<index>
OpStore %temp_int_1 %txy_index_<index>
%txy_desc1_<index> = OpLoad %uint %<desc1>
%txy_stride_u_<index> = OpShiftRightLogical %uint %txy_desc1_<index> %int_16
%txy_stride_mask_<index> = OpBitwiseAnd %uint %txy_stride_u_<index> %uint_0x00003fff
%txy_stride_<index> = OpBitcast %int %txy_stride_mask_<index>
OpStore %temp_int_3 %txy_stride_<index>
%txy_desc0_<index> = OpLoad %uint %<desc0>
%txy_buffer_<index> = OpBitcast %int %txy_desc0_<index>
OpStore %temp_int_4 %txy_buffer_<index>
OpStore %temp_int_2 %<offset>
OpStore %temp_int_5 %int_64
%txy_call_<index> = OpFunctionCall %void %tbuffer_load_format_xy %<dst0> %<dst1> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)";
	*dst_source += String8(text)
	                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
	                   .ReplaceStr("<addr>", addr.value)
	                   .ReplaceStr("<desc0>", desc0.value)
	                   .ReplaceStr("<desc1>", desc1.value)
	                   .ReplaceStr("<offset>", offset)
	                   .ReplaceStr("<dst0>", dst0.value)
	                   .ReplaceStr("<dst1>", dst1.value);
	return true;
}

// Gen5 three-component float typed load of an RGB32F (74) or RGBA32F (77) element.
KYTY_RECOMPILER_FUNC(Recompile_TBufferLoadFormatXyz_Vdata3VaddrSvSoffsIdxenFloat3)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!TBufferFloatLoadSupported(inst, 3)) { return emit_tbuffer_format_load(spirv, inst, static_cast<int>(index), 3u, dst_source); }
	if (tbuffer_load_uses_guest_address(spirv, inst))
	{
		return emit_guest_tbuffer_load(spirv, inst, static_cast<int>(index), 3u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();
	if (bind_info == nullptr || bind_info->storage_buffers.buffers_num == 0)
	{
		return false;
	}
	return emit_gen5_tbuffer_load(spirv, inst, static_cast<int>(index), "tbuffer_load_format_xyz", inst.mtbuf_format, 3, dst_source);
}

KYTY_RECOMPILER_FUNC(Recompile_TBufferLoadFormatXyzw_Vdata4Vaddr2SvSoffsOffenIdxenFloat4)
{
	const auto& inst      = code.GetInstructions().At(index);
	if (!TBufferFloatLoadSupported(inst, 4)) { return emit_tbuffer_format_load(spirv, inst, static_cast<int>(index), 4u, dst_source); }
	if (tbuffer_load_uses_guest_address(spirv, inst))
	{
		return emit_guest_tbuffer_load(spirv, inst, static_cast<int>(index), 4u, dst_source);
	}
	const auto* bind_info = spirv->GetBindInfo();

	if (bind_info != nullptr && bind_info->storage_buffers.buffers_num > 0)
	{
		if (Config::IsNextGen())
		{
			return emit_gen5_tbuffer_load(spirv, inst, static_cast<int>(index), "tbuffer_load_format_xyzw", inst.mtbuf_format, 4, dst_source);
		}

		if (!operand_is_constant(inst.src[2])) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !operand_is_constant(inst.src[2]) condition ignored (continuing)\n"); }

		auto    dst_value0  = operand_variable_to_str(inst.dst, 0);
		auto    dst_value1  = operand_variable_to_str(inst.dst, 1);
		auto    dst_value2  = operand_variable_to_str(inst.dst, 2);
		auto    dst_value3  = operand_variable_to_str(inst.dst, 3);
		auto    src0_value0 = operand_variable_to_str(inst.src[0], 0);
		auto    src0_value1 = operand_variable_to_str(inst.src[0], 1);
		auto    src1_value0 = operand_variable_to_str(inst.src[1], 0);
		auto    src1_value1 = operand_variable_to_str(inst.src[1], 1);
		String8 offset      = GetBufferOffsetIntConstant(spirv, inst.src[2]);

		if (dst_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: dst_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value0.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value0.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src0_value1.type != SpirvType::Float) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src0_value1.type != SpirvType::Float condition ignored (continuing)\n"); }
		if (src1_value0.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value0.type != SpirvType::Uint condition ignored (continuing)\n"); }
		if (src1_value1.type != SpirvType::Uint) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: src1_value1.type != SpirvType::Uint condition ignored (continuing)\n"); }

		// TODO() check VSKIP
		// TODO() check EXEC

		static const char* text = R"(
        %t100_<index> = OpLoad %float %<src0_value0>
        %t101_<index> = OpBitcast %int %t100_<index>
       %to100_<index> = OpLoad %float %<src0_value1>
       %to101_<index> = OpBitcast %int %to100_<index>
               OpStore %temp_int_1 %t101_<index>
        %t148_<index> = OpLoad %uint %<src1_value1>
        %t150_<index> = OpShiftRightLogical %uint %t148_<index> %int_16
        %t152_<index> = OpBitwiseAnd %uint %t150_<index> %uint_0x00003fff
        %t153_<index> = OpBitcast %int %t152_<index>
               OpStore %temp_int_3 %t153_<index>
        %t155_<index> = OpLoad %uint %<src1_value0>
        %t156_<index> = OpBitcast %int %t155_<index>
      %offset_<index> = OpIAdd %int %to101_<index> %<offset>
               OpStore %temp_int_4 %t156_<index>
               OpStore %temp_int_2 %offset_<index>
               OpStore %temp_int_5 %int_119
        %t110_<index> = OpFunctionCall %void %tbuffer_load_format_xyzw %<p0> %<p1> %<p2> %<p3> %temp_int_1 %temp_int_2 %temp_int_3 %temp_int_4 %temp_int_5
)";
		*dst_source += String8(text)
		                   .ReplaceStr("<index>", String8::FromPrintf("%u", index))
		                   .ReplaceStr("<src0_value0>", src0_value0.value)
		                   .ReplaceStr("<src0_value1>", src0_value1.value)
		                   .ReplaceStr("<offset>", offset)
		                   .ReplaceStr("<src1_value0>", src1_value0.value)
		                   .ReplaceStr("<src1_value1>", src1_value1.value)
		                   .ReplaceStr("<p0>", dst_value0.value)
		                   .ReplaceStr("<p1>", dst_value1.value)
		                   .ReplaceStr("<p2>", dst_value2.value)
		                   .ReplaceStr("<p3>", dst_value3.value);

		return true;
	}

	return false;
}

// EXEC masks the VGPRs a vector-memory or LDS read returns (RDNA2 ISA, "Vector memory instructions ... are also
// subject to the EXEC mask"). The load emitters write every lane, so each inactive lane gets its previous value back.
String8 GuardVectorLoadDestinations(const String8& source, const ShaderInstruction& inst, uint32_t index)
{
	if (source.IsEmpty() || inst.dst.type != ShaderOperandType::Vgpr || inst.dst.register_id < 0 ||
	    !(LaneFlow::IsVectorLoad(inst.type) || LaneFlow::StartsWith(inst.type, "DsRead")))
	{
		return source;
	}
	String8 before = String8::FromPrintf("        %%load_exec_value_%u = OpLoad %%uint %%exec_lo\n"
	                                     "        %%load_exec_active_%u = OpINotEqual %%bool %%load_exec_value_%u %%uint_0\n",
	                                     index, index, index);
	String8 after;
	for (int i = 0; i < std::max(inst.dst.size, 1); i++)
	{
		const int reg = inst.dst.register_id + i;
		before += String8::FromPrintf("        %%load_exec_old_%u_%d = OpLoad %%float %%v%d\n", index, i, reg);
		after += String8::FromPrintf("        %%load_exec_new_%u_%d = OpLoad %%float %%v%d\n"
		                             "        %%load_exec_keep_%u_%d = OpSelect %%float %%load_exec_active_%u %%load_exec_new_%u_%d %%load_exec_old_%u_%d\n"
		                             "               OpStore %%v%d %%load_exec_keep_%u_%d\n",
		                             index, i, reg, index, i, index, index, i, index, i, reg, index, i);
	}
	return before + source + after;
}

/* XXX: F, Eq, Ge, Gt, Le, Lg, Lt, Neq, Nge, Ngt, Nlg, Nlt, O, Tru, U */

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
