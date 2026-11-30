#include "Emulator/Graphics/GuestDeviceAddress.h"

#include "ShaderSpirvInternal.h"
#include "ShaderStorageAnalysis.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

namespace {

// Byte offsets reachable from one translated address: up to a 128-byte BVH
// node or a 64-byte s_load_dwordx16, plus the table's entry fields.
constexpr uint32_t kMaxLoadBytes = 128;

// %<value> = load of `type` (uint or v4uint) at device address %<address>. A coherent load (GLC/DLC) misses
// the per-CU caches and rereads L2 (RDNA2 ISA 8.1.10): it reads through a Coherent block member, Volatile.
String8 GuestLoadValue(const String8& value, const char* type, const String8& address, bool coherent)
{
	if (!coherent)
	{
		return String8::FromPrintf("%%%s_ptr = OpConvertUToPtr %%_ptr_PhysicalStorageBuffer_%s %%%s\n"
		                           "%%%s = OpLoad %%%s %%%s_ptr Aligned 4\n",
		                           value.c_str(), type, address.c_str(), value.c_str(), type, value.c_str());
	}
	return String8::FromPrintf("%%%s_block = OpConvertUToPtr %%_ptr_PhysicalStorageBuffer_gda_coherent_%s %%%s\n"
	                           "%%%s_ptr = OpAccessChain %%_ptr_PhysicalStorageBuffer_%s %%%s_block %%gda_u32_0\n"
	                           "%%%s = OpLoad %%%s %%%s_ptr Volatile|Aligned 4\n",
	                           value.c_str(), type, address.c_str(), value.c_str(), type, value.c_str(), value.c_str(), type,
	                           value.c_str());
}

} // namespace

bool Spirv::UsesGuestDeviceAddress() const
{
	return m_bind != nullptr && m_bind->device_address_used;
}

bool Spirv::UsesGuestDeviceStore() const
{
	return m_bind != nullptr && m_bind->device_store_used;
}

bool Spirv::UsesPhysicalStorageBuffer() const
{
	return m_bind != nullptr && (m_bind->device_address_used || m_bind->storage_address_used);
}

String8 Spirv::GuestDeviceAddressAnnotations()
{
	return R"(
       OpMemberDecorate %gda_coherent_uint 0 Offset 0
       OpMemberDecorate %gda_coherent_uint 0 Coherent
       OpDecorate %gda_coherent_uint Block
       OpMemberDecorate %gda_coherent_v4uint 0 Offset 0
       OpMemberDecorate %gda_coherent_v4uint 0 Coherent
       OpDecorate %gda_coherent_v4uint Block
)";
}

String8 Spirv::GuestDeviceAddressTypes(bool ulong_declared) const
{
	String8 types = ulong_declared ? "" : "\n %ulong = OpTypeInt 64 0\n %slong = OpTypeInt 64 1\n";
	types += R"(
%_ptr_PhysicalStorageBuffer_uint = OpTypePointer PhysicalStorageBuffer %uint
%_ptr_PhysicalStorageBuffer_v4uint = OpTypePointer PhysicalStorageBuffer %v4uint
%gda_coherent_uint = OpTypeStruct %uint
%gda_coherent_v4uint = OpTypeStruct %v4uint
%_ptr_PhysicalStorageBuffer_gda_coherent_uint = OpTypePointer PhysicalStorageBuffer %gda_coherent_uint
%_ptr_PhysicalStorageBuffer_gda_coherent_v4uint = OpTypePointer PhysicalStorageBuffer %gda_coherent_v4uint
%_ptr_Function_ulong_gda = OpTypePointer Function %ulong
%function_gda = OpTypeFunction %ulong %ulong %ulong
%gda_u32_0 = OpConstant %uint 0
%gda_u32_2 = OpConstant %uint 2
%gda_u32_12 = OpConstant %uint 12
%gda_u32_21 = OpConstant %uint 21
%gda_u32_36 = OpConstant %uint 36
%gda_u32_48 = OpConstant %uint 48
%gda_u32_m12 = OpConstant %uint 4095
%gda_u32_m15 = OpConstant %uint 32767
%gda_u32_m9 = OpConstant %uint 511
%gda_u32_m10 = OpConstant %uint 1023
%gda_u32_leaf = OpConstant %uint 2147483648
%gda_u32_idxm = OpConstant %uint 2147483647
)";
	for (uint32_t offset = 0; offset <= kMaxLoadBytes; offset += 4)
	{
		types += String8::FromPrintf("%%gda_u64_%u = OpConstant %%ulong %u\n", offset, offset);
	}
	types += String8::FromPrintf("%%gda_u64_null = OpConstant %%ulong %u\n", kGuestDeviceAddressNullBytes);
	types += String8::FromPrintf("%%gda_u64_page = OpConstant %%ulong %u\n", kGuestDeviceAddressPageBytes);
	types += String8::FromPrintf("%%gda_u64_page_mask = OpConstant %%ulong %u\n", kGuestDeviceAddressPageBytes - 1u);
	if (m_guest_walk_fold || !m_guest_walk_groups.empty())
	{
		types += "%gda_u32_1 = OpConstant %uint 1\n";
	}
	types += GuestWalkGroupTypes();
	if (UsesGuestDeviceStore())
	{
		types += "%function_gen5_guest_store_words = OpTypeFunction %void %ulong %uint %v4uint\n";
	}
	return types;
}

// Walks a 4-level branchless radix table (L0 64 GiB / L1 2 MiB / L2 4 KiB /
// L3 4-byte sub-page) with zero loops and zero branches so driver inlining
// across hundreds of call sites does not explode CFG liveness/register allocation.
// Shared by guest_device_address and guest_device_store up to %gda_device;
// %gda_inside tells whether %gda_device holds the access.
static const char* const kGuestDeviceAddressWalk = R"(%gda_tlo_p = OpAccessChain %<ptr> %vsharp %int_0 %<block> %int_0
%gda_thi_p = OpAccessChain %<ptr> %vsharp %int_0 %<block> %int_1
%gda_cnt_p = OpAccessChain %<ptr> %vsharp %int_0 %<block> %int_2
%gda_tlo = OpLoad %uint %gda_tlo_p
%gda_thi = OpLoad %uint %gda_thi_p
%gda_count = OpLoad %uint %gda_cnt_p
%gda_tlo64 = OpUConvert %ulong %gda_tlo
%gda_thi64 = OpUConvert %ulong %gda_thi
%gda_this = OpShiftLeftLogical %ulong %gda_thi64 %uint_32
%gda_table = OpBitwiseOr %ulong %gda_this %gda_tlo64
%gda_entries = OpIAdd %ulong %gda_table %gda_u64_null
%gda_hdr_a = OpIAdd %ulong %gda_table %gda_u64_<header>
%gda_hdr_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_v4uint %gda_hdr_a
%gda_hdr = OpLoad %v4uint %gda_hdr_p Aligned 16
%gda_roff_lo = OpCompositeExtract %uint %gda_hdr 0
%gda_roff_hi = OpCompositeExtract %uint %gda_hdr 1
%gda_root_raw = OpCompositeExtract %uint %gda_hdr 2
%gda_roff_lo64 = OpUConvert %ulong %gda_roff_lo
%gda_roff_hi64 = OpUConvert %ulong %gda_roff_hi
%gda_roff_his = OpShiftLeftLogical %ulong %gda_roff_hi64 %uint_32
%gda_roff = OpBitwiseOr %ulong %gda_roff_his %gda_roff_lo64
%gda_radix = OpIAdd %ulong %gda_table %gda_roff
%gda_hi48 = OpShiftRightLogical %ulong %gda_addr %gda_u32_48
%gda_in48 = OpIEqual %bool %gda_hi48 %gda_u64_0
%gda_l0_off = OpSelect %uint %gda_in48 %gda_root_raw %gda_u32_0
%gda_l0_nz = OpINotEqual %bool %gda_l0_off %gda_u32_0
%gda_s0 = OpShiftRightLogical %ulong %gda_addr %gda_u32_36
%gda_i0_raw = OpUConvert %uint %gda_s0
%gda_i0_m = OpBitwiseAnd %uint %gda_i0_raw %gda_u32_m12
%gda_i0 = OpSelect %uint %gda_l0_nz %gda_i0_m %gda_u32_0
%gda_w0_idx = OpIAdd %uint %gda_l0_off %gda_i0
%gda_w0_off = OpUConvert %ulong %gda_w0_idx
%gda_w0_b = OpShiftLeftLogical %ulong %gda_w0_off %gda_u32_2
%gda_w0_a = OpIAdd %ulong %gda_radix %gda_w0_b
%gda_w0_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gda_w0_a
%gda_w0 = OpLoad %uint %gda_w0_p Aligned 4
%gda_leaf0_b = OpBitwiseAnd %uint %gda_w0 %gda_u32_leaf
%gda_leaf0 = OpINotEqual %bool %gda_leaf0_b %gda_u32_0
%gda_w0_id = OpBitwiseAnd %uint %gda_w0 %gda_u32_idxm
%gda_idx0 = OpSelect %uint %gda_leaf0 %gda_w0_id %gda_u32_0
%gda_l1_off = OpSelect %uint %gda_leaf0 %gda_u32_0 %gda_w0
%gda_l1_nz = OpINotEqual %bool %gda_l1_off %gda_u32_0
%gda_s1 = OpShiftRightLogical %ulong %gda_addr %gda_u32_21
%gda_i1_raw = OpUConvert %uint %gda_s1
%gda_i1_m = OpBitwiseAnd %uint %gda_i1_raw %gda_u32_m15
%gda_i1 = OpSelect %uint %gda_l1_nz %gda_i1_m %gda_u32_0
%gda_w1_idx = OpIAdd %uint %gda_l1_off %gda_i1
%gda_w1_off = OpUConvert %ulong %gda_w1_idx
%gda_w1_b = OpShiftLeftLogical %ulong %gda_w1_off %gda_u32_2
%gda_w1_a = OpIAdd %ulong %gda_radix %gda_w1_b
%gda_w1_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gda_w1_a
%gda_w1 = OpLoad %uint %gda_w1_p Aligned 4
%gda_leaf1_b = OpBitwiseAnd %uint %gda_w1 %gda_u32_leaf
%gda_leaf1 = OpINotEqual %bool %gda_leaf1_b %gda_u32_0
%gda_w1_id = OpBitwiseAnd %uint %gda_w1 %gda_u32_idxm
%gda_idx1 = OpSelect %uint %gda_leaf1 %gda_w1_id %gda_idx0
%gda_l2_off = OpSelect %uint %gda_leaf1 %gda_u32_0 %gda_w1
%gda_l2_nz = OpINotEqual %bool %gda_l2_off %gda_u32_0
%gda_s2 = OpShiftRightLogical %ulong %gda_addr %gda_u32_12
%gda_i2_raw = OpUConvert %uint %gda_s2
%gda_i2_m = OpBitwiseAnd %uint %gda_i2_raw %gda_u32_m9
%gda_i2 = OpSelect %uint %gda_l2_nz %gda_i2_m %gda_u32_0
%gda_w2_idx = OpIAdd %uint %gda_l2_off %gda_i2
%gda_w2_off = OpUConvert %ulong %gda_w2_idx
%gda_w2_b = OpShiftLeftLogical %ulong %gda_w2_off %gda_u32_2
%gda_w2_a = OpIAdd %ulong %gda_radix %gda_w2_b
%gda_w2_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gda_w2_a
%gda_w2 = OpLoad %uint %gda_w2_p Aligned 4
%gda_leaf2_b = OpBitwiseAnd %uint %gda_w2 %gda_u32_leaf
%gda_leaf2 = OpINotEqual %bool %gda_leaf2_b %gda_u32_0
%gda_w2_id = OpBitwiseAnd %uint %gda_w2 %gda_u32_idxm
%gda_idx2 = OpSelect %uint %gda_leaf2 %gda_w2_id %gda_idx1
%gda_l3_off = OpSelect %uint %gda_leaf2 %gda_u32_0 %gda_w2
%gda_l3_nz = OpINotEqual %bool %gda_l3_off %gda_u32_0
%gda_s3 = OpShiftRightLogical %ulong %gda_addr %gda_u32_2
%gda_i3_raw = OpUConvert %uint %gda_s3
%gda_i3_m = OpBitwiseAnd %uint %gda_i3_raw %gda_u32_m10
%gda_i3 = OpSelect %uint %gda_l3_nz %gda_i3_m %gda_u32_0
%gda_w3_idx = OpIAdd %uint %gda_l3_off %gda_i3
%gda_w3_off = OpUConvert %ulong %gda_w3_idx
%gda_w3_b = OpShiftLeftLogical %ulong %gda_w3_off %gda_u32_2
%gda_w3_a = OpIAdd %ulong %gda_radix %gda_w3_b
%gda_w3_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gda_w3_a
%gda_w3 = OpLoad %uint %gda_w3_p Aligned 4
%gda_idx_raw = OpSelect %uint %gda_l3_nz %gda_w3 %gda_idx2
%gda_idx_ok = OpULessThanEqual %bool %gda_idx_raw %gda_count
%gda_idx = OpSelect %uint %gda_idx_ok %gda_idx_raw %gda_u32_0
%gda_any = OpINotEqual %bool %gda_idx %gda_u32_0
%gda_off64 = OpUConvert %ulong %gda_idx
%gda_eoff = OpIMul %ulong %gda_off64 %gda_u64_32
%gda_e0_a = OpIAdd %ulong %gda_entries %gda_eoff
%gda_e1_a = OpIAdd %ulong %gda_e0_a %gda_u64_16
%gda_e0_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_v4uint %gda_e0_a
%gda_e1_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_v4uint %gda_e1_a
%gda_e0 = OpLoad %v4uint %gda_e0_p Aligned 16
%gda_e1 = OpLoad %v4uint %gda_e1_p Aligned 16
%gda_base_lo = OpCompositeExtract %uint %gda_e0 0
%gda_base_hi = OpCompositeExtract %uint %gda_e0 1
%gda_size_lo = OpCompositeExtract %uint %gda_e0 2
%gda_size_hi = OpCompositeExtract %uint %gda_e0 3
%gda_dev_lo = OpCompositeExtract %uint %gda_e1 0
%gda_dev_hi = OpCompositeExtract %uint %gda_e1 1
%gda_span_lo = OpCompositeExtract %uint %gda_e1 2
%gda_span_hi = OpCompositeExtract %uint %gda_e1 3
%gda_base_lo64 = OpUConvert %ulong %gda_base_lo
%gda_base_hi64 = OpUConvert %ulong %gda_base_hi
%gda_base_his = OpShiftLeftLogical %ulong %gda_base_hi64 %uint_32
%gda_base = OpBitwiseOr %ulong %gda_base_his %gda_base_lo64
%gda_size_lo64 = OpUConvert %ulong %gda_size_lo
%gda_size_hi64 = OpUConvert %ulong %gda_size_hi
%gda_size_his = OpShiftLeftLogical %ulong %gda_size_hi64 %uint_32
%gda_size = OpBitwiseOr %ulong %gda_size_his %gda_size_lo64
%gda_dev_lo64 = OpUConvert %ulong %gda_dev_lo
%gda_dev_hi64 = OpUConvert %ulong %gda_dev_hi
%gda_dev_his = OpShiftLeftLogical %ulong %gda_dev_hi64 %uint_32
%gda_dev = OpBitwiseOr %ulong %gda_dev_his %gda_dev_lo64
%gda_span_lo64 = OpUConvert %ulong %gda_span_lo
%gda_span_hi64 = OpUConvert %ulong %gda_span_hi
%gda_span_his = OpShiftLeftLogical %ulong %gda_span_hi64 %uint_32
%gda_span = OpBitwiseOr %ulong %gda_span_his %gda_span_lo64
%gda_rel = OpISub %ulong %gda_addr %gda_base
%gda_started = OpULessThan %bool %gda_rel %gda_size
%gda_inspan = OpULessThan %bool %gda_rel %gda_span
%gda_room = OpISub %ulong %gda_span %gda_rel
%gda_fit = OpUGreaterThanEqual %bool %gda_room %gda_bytes
%gda_end_ok = OpLogicalAnd %bool %gda_inspan %gda_fit
%gda_inside0 = OpLogicalAnd %bool %gda_started %gda_end_ok
%gda_inside = OpLogicalAnd %bool %gda_inside0 %gda_any
%gda_device = OpIAdd %ulong %gda_dev %gda_rel
)";

// ulong guest_device_address(ulong guest, ulong bytes): device address of
// `guest`, or the table's zero prefix when no imported range contains the
// whole access (GuestDeviceAddressAccessFits).
String8 Spirv::GuestDeviceAddressFunction() const
{
	static const char* head = R"(
%guest_device_address = OpFunction %ulong DontInline %function_gda
%gda_addr = OpFunctionParameter %ulong
%gda_bytes = OpFunctionParameter %ulong
%gda_entry = OpLabel
<program window>)";
	static const char* tail = R"(%gda_ret = OpSelect %ulong %gda_inside %gda_device %gda_table
OpReturnValue %gda_ret
OpFunctionEnd
)";
	static_assert(kMaxLoadBytes <= kGuestDeviceAddressDirectoryHeaderOffset && kGuestDeviceAddressDirectoryHeaderOffset + 16u <= kGuestDeviceAddressNullBytes,
	              "a miss must read zeros below the directory header");
	// An access inside the program-base window (GuestDeviceAddressWindow,
	// resolved at bind against this table) translates without a table read;
	// the window holds only bytes the walk translates the same way.
	static const char* program_window = R"(%gda_pb_lo_p = OpAccessChain %<ptr> %vsharp %int_0 %<program block> %int_0
%gda_pb_hi_p = OpAccessChain %<ptr> %vsharp %int_0 %<program block> %int_1
%gda_pd_lo_p = OpAccessChain %<ptr> %vsharp %int_0 %<program block> %int_2
%gda_pd_hi_p = OpAccessChain %<ptr> %vsharp %int_0 %<program block> %<int 3>
%gda_pw_p = OpAccessChain %<ptr> %vsharp %int_0 %<block> %<int 3>
%gda_pb_lo = OpLoad %uint %gda_pb_lo_p
%gda_pb_hi = OpLoad %uint %gda_pb_hi_p
%gda_pd_lo = OpLoad %uint %gda_pd_lo_p
%gda_pd_hi = OpLoad %uint %gda_pd_hi_p
%gda_pw = OpLoad %uint %gda_pw_p
%gda_pb_lo64 = OpUConvert %ulong %gda_pb_lo
%gda_pb_hi64 = OpUConvert %ulong %gda_pb_hi
%gda_pb_his = OpShiftLeftLogical %ulong %gda_pb_hi64 %uint_32
%gda_pbase = OpBitwiseOr %ulong %gda_pb_his %gda_pb_lo64
%gda_pd_lo64 = OpUConvert %ulong %gda_pd_lo
%gda_pd_hi64 = OpUConvert %ulong %gda_pd_hi
%gda_pd_his = OpShiftLeftLogical %ulong %gda_pd_hi64 %uint_32
%gda_pdev = OpBitwiseOr %ulong %gda_pd_his %gda_pd_lo64
%gda_pw64 = OpUConvert %ulong %gda_pw
%gda_prel = OpISub %ulong %gda_addr %gda_pbase
%gda_pin = OpULessThan %bool %gda_prel %gda_pw64
%gda_proom = OpISub %ulong %gda_pw64 %gda_prel
%gda_pfit = OpUGreaterThanEqual %bool %gda_proom %gda_bytes
%gda_phit = OpLogicalAnd %bool %gda_pin %gda_pfit
%gda_pdevice = OpIAdd %ulong %gda_pdev %gda_prel
OpSelectionMerge %gda_walk None
OpBranchConditional %gda_phit %gda_program %gda_walk
%gda_program = OpLabel
OpReturnValue %gda_pdevice
%gda_walk = OpLabel
)";
	const bool program_base = m_bind->program_base_used;
	return (String8(head) + kGuestDeviceAddressWalk + tail)
	    .ReplaceStr("<program window>", program_base ? program_window : "")
	    .ReplaceStr("<program block>", program_base ? GetConstantInt(static_cast<int>(m_bind->program_base_offset_dw / 4u)) : String8())
	    .ReplaceStr("<int 3>", program_base ? GetConstantInt(3) : String8())
	    .ReplaceStr("<header>", String8::FromPrintf("%u", kGuestDeviceAddressDirectoryHeaderOffset))
	    .ReplaceStr("<ptr>", m_bind->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint")
	    .ReplaceStr("<block>", GetConstantInt(static_cast<int>(m_bind->device_address_offset_dw / 4u)));
}

// ulong guest_device_store(ulong guest, ulong bytes): device address of a
// store of `bytes` at `guest`, or 0 when no entry importing the guest's own
// pages holds the whole store (the table's store flags). The dispatch's
// GuestDeviceStoreReport receives the pages stored, or the fault and its address.
String8 Spirv::GuestDeviceStoreFunction() const
{
	static const char* head = R"(
%guest_device_store = OpFunction %ulong DontInline %function_gda
%gds_addr = OpFunctionParameter %ulong
%gds_bytes = OpFunctionParameter %ulong
%gds_entry = OpLabel
)";
	static const char* tail = R"(%gds_flags_off = OpCompositeExtract %uint %gds_hdr 3
%gds_flags_off64 = OpUConvert %ulong %gds_flags_off
%gds_flags = OpIAdd %ulong %gds_table %gds_flags_off64
%gds_flag_b = OpShiftLeftLogical %ulong %gds_off64 %gda_u32_2
%gds_flag_a = OpIAdd %ulong %gds_flags %gds_flag_b
%gds_flag_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gds_flag_a
%gds_flag = OpLoad %uint %gds_flag_p Aligned 4
%gds_writable = OpINotEqual %bool %gds_flag %gda_u32_0
%gds_ok = OpLogicalAnd %bool %gds_inside %gds_writable
%gds_rlo_p = OpAccessChain %<ptr> %vsharp %int_0 %<report block> %int_0
%gds_rhi_p = OpAccessChain %<ptr> %vsharp %int_0 %<report block> %int_1
%gds_rlo = OpLoad %uint %gds_rlo_p
%gds_rhi = OpLoad %uint %gds_rhi_p
%gds_rlo64 = OpUConvert %ulong %gds_rlo
%gds_rhi64 = OpUConvert %ulong %gds_rhi
%gds_rhis = OpShiftLeftLogical %ulong %gds_rhi64 %uint_32
%gds_report = OpBitwiseOr %ulong %gds_rhis %gds_rlo64
OpSelectionMerge %gds_reported None
OpBranchConditional %gds_ok %gds_stored %gds_fault
%gds_stored = OpLabel
%gds_last = OpIAdd %ulong %gds_rel %gds_bytes
%gds_last_up = OpIAdd %ulong %gds_last %gda_u64_page_mask
%gds_first64 = OpShiftRightLogical %ulong %gds_rel %gda_u32_12
%gds_end64 = OpShiftRightLogical %ulong %gds_last_up %gda_u32_12
%gds_first = OpUConvert %uint %gds_first64
%gds_end = OpUConvert %uint %gds_end64
%gds_rec_b = OpIAdd %ulong %gds_flag_b %gds_flag_b
%gds_recs = OpIAdd %ulong %gds_report %gda_u64_16
%gds_rec_a = OpIAdd %ulong %gds_recs %gds_rec_b
%gds_rec_e = OpIAdd %ulong %gds_rec_a %gda_u64_4
%gds_first_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gds_rec_a
%gds_end_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gds_rec_e
%gds_min = OpAtomicUMin %uint %gds_first_p %uint_1 %gda_u32_0 %gds_first
%gds_max = OpAtomicUMax %uint %gds_end_p %uint_1 %gda_u32_0 %gds_end
OpBranch %gds_reported
%gds_fault = OpLabel
%gds_fault_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gds_report
%gds_or = OpAtomicOr %uint %gds_fault_p %uint_1 %gda_u32_0 %uint_1
%gds_where_lo = OpUConvert %uint %gds_addr
%gds_where_hs = OpShiftRightLogical %ulong %gds_addr %uint_32
%gds_where_hi = OpUConvert %uint %gds_where_hs
%gds_where_lo_a = OpIAdd %ulong %gds_report %gda_u64_8
%gds_where_hi_a = OpIAdd %ulong %gds_report %gda_u64_12
%gds_where_lo_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gds_where_lo_a
%gds_where_hi_p = OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint %gds_where_hi_a
OpStore %gds_where_lo_p %gds_where_lo Aligned 4
OpStore %gds_where_hi_p %gds_where_hi Aligned 4
OpBranch %gds_reported
%gds_reported = OpLabel
%gds_ret = OpSelect %ulong %gds_ok %gds_device %gda_u64_0
OpReturnValue %gds_ret
OpFunctionEnd
)";
	static_assert(kGuestDeviceStoreFault == 1u && kGuestDeviceStoreReportHeaderBytes == 16u, "the fault bit and records above");
	const String8 walk =
	    String8(kGuestDeviceAddressWalk).ReplaceStr("%gda_", "%gds_").ReplaceStr("%gds_u32_", "%gda_u32_").ReplaceStr("%gds_u64_", "%gda_u64_");
	const int block = static_cast<int>(m_bind->device_address_offset_dw / 4u);
	return (String8(head) + walk + tail)
	    .ReplaceStr("<header>", String8::FromPrintf("%u", kGuestDeviceAddressDirectoryHeaderOffset))
	    .ReplaceStr("<ptr>", m_bind->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint")
	    .ReplaceStr("<report block>", GetConstantInt(block + 1))
	    .ReplaceStr("<block>", GetConstantInt(block));
}

// ulong guest_device_range(ulong guest, ulong bytes): device address of `guest` when one entry's
// guest size and imported span both hold all `bytes`, so every dword inside translates by the
// same offset as a walk of its own would (GuestDeviceAddressAccessFits); 0 otherwise. The
// program window is not consulted: it translates only bytes the table translates the same way.
String8 Spirv::GuestDeviceRangeFunction() const
{
	static const char* head = R"(
%guest_device_range = OpFunction %ulong DontInline %function_gda
%gdr_addr = OpFunctionParameter %ulong
%gdr_bytes = OpFunctionParameter %ulong
%gdr_entry = OpLabel
)";
	static const char* tail = R"(%gdr_size_room = OpISub %ulong %gdr_size %gdr_rel
%gdr_size_fit = OpUGreaterThanEqual %bool %gdr_size_room %gdr_bytes
%gdr_held = OpLogicalAnd %bool %gdr_inside %gdr_size_fit
%gdr_ret = OpSelect %ulong %gdr_held %gdr_device %gda_u64_0
OpReturnValue %gdr_ret
OpFunctionEnd
)";
	const String8 walk =
	    String8(kGuestDeviceAddressWalk).ReplaceStr("%gda_", "%gdr_").ReplaceStr("%gdr_u32_", "%gda_u32_").ReplaceStr("%gdr_u64_", "%gda_u64_");
	return (String8(head) + walk + tail)
	    .ReplaceStr("<header>", String8::FromPrintf("%u", kGuestDeviceAddressDirectoryHeaderOffset))
	    .ReplaceStr("<ptr>", m_bind->vsharp_uniform_buffer ? "_ptr_Uniform_uint" : "_ptr_PushConstant_uint")
	    .ReplaceStr("<block>", GetConstantInt(static_cast<int>(m_bind->device_address_offset_dw / 4u)));
}

// Loads `dwords` consecutive dwords at the 64-bit guest address {lo, hi} as
// %<prefix>_d<i> (uint).
bool Spirv::EmitGuestLoad(const String8& lo, const String8& hi, int dwords, const String8& prefix, String8* output, bool coherent,
                          uint32_t guest_walk_site) const
{
	if (output == nullptr || !UsesGuestDeviceAddress() || dwords < 1 || static_cast<uint32_t>(dwords) * 4u > kMaxLoadBytes)
	{
		return false;
	}
	const auto* p    = prefix.c_str();
	const auto* site = GuestWalkSiteAt(guest_walk_site, dwords);
	const bool  fold = m_guest_walk_fold && dwords > 1 && site == nullptr;
	*output += String8::FromPrintf("%%%s_lo64 = OpUConvert %%ulong %%%s\n"
	                               "%%%s_hi64 = OpUConvert %%ulong %%%s\n"
	                               "%%%s_his = OpShiftLeftLogical %%ulong %%%s_hi64 %%uint_32\n"
	                               "%%%s_guest = OpBitwiseOr %%ulong %%%s_his %%%s_lo64\n",
	                               p, lo.c_str(), p, hi.c_str(), p, p, p, p, p);
	if (site != nullptr)
	{
		*output += GuestWalkSiteDevices(*site, dwords, prefix);
	} else if (!fold)
	{
		*output += String8::FromPrintf("%%%s_device = OpFunctionCall %%ulong %%guest_device_address %%%s_guest %%gda_u64_4\n", p, p);
	}
	if (dwords == 1)
	{
		*output += GuestLoadValue(prefix + "_d0", "uint", prefix + "_device", coherent);
		return true;
	}

	// Chunks have page-aligned boundaries. A load of at most 128 bytes crosses
	// at most one 4 KiB page boundary; merge the fast single-page vec4/scalar
	// path and the rare page-crossing path into a single CFG diamond.
	const int vectors = dwords / 4;
	*output += String8::FromPrintf(
	    "%%%s_page_offset = OpBitwiseAnd %%ulong %%%s_guest %%gda_u64_page_mask\n"
	    "%%%s_last_offset = OpIAdd %%ulong %%%s_page_offset %%gda_u64_%u\n"
	    "%%%s_crosses = OpUGreaterThanEqual %%bool %%%s_last_offset %%gda_u64_page\n",
	    p, p, p, p, static_cast<uint32_t>(dwords - 1) * 4u, p, p);
	if (fold)
	{
		// One inlined walk serves both pages: a crossing load runs the next page first, so
		// only that result crosses the back edge, and the last pass yields the first page.
		*output += String8(R"(%<p>_next_delta = OpISub %ulong %gda_u64_page %<p>_page_offset
%<p>_next_guest = OpIAdd %ulong %<p>_guest %<p>_next_delta
%<p>_passes = OpSelect %uint %<p>_crosses %gda_u32_2 %gda_u32_1
OpBranch %<p>_walk_pre
%<p>_walk_pre = OpLabel
OpBranch %<p>_walk_head
%<p>_walk_head = OpLabel
%<p>_pass = OpPhi %uint %gda_u32_0 %<p>_walk_pre %<p>_pass_next %<p>_walk_cont
%<p>_carried = OpPhi %ulong %gda_u64_0 %<p>_walk_pre %<p>_walked %<p>_walk_cont
OpLoopMerge %<p>_walk_end %<p>_walk_cont None
OpBranch %<p>_walk_body
%<p>_walk_body = OpLabel
%<p>_pass_next = OpIAdd %uint %<p>_pass %gda_u32_1
%<p>_last_pass = OpIEqual %bool %<p>_pass_next %<p>_passes
%<p>_walk_guest = OpSelect %ulong %<p>_last_pass %<p>_guest %<p>_next_guest
%<p>_walked = OpFunctionCall %ulong %guest_device_address %<p>_walk_guest %gda_u64_4
OpBranch %<p>_walk_cont
%<p>_walk_cont = OpLabel
OpBranchConditional %<p>_last_pass %<p>_walk_end %<p>_walk_head
%<p>_walk_end = OpLabel
%<p>_device = OpCopyObject %ulong %<p>_walked
%<p>_next_device = OpCopyObject %ulong %<p>_carried
)")
		               .ReplaceStr("<p>", prefix);
	}
	*output += String8::FromPrintf(
	    "OpSelectionMerge %%%s_load_end None\n"
	    "OpBranchConditional %%%s_crosses %%%s_word_load %%%s_fast_load\n"
	    "%%%s_fast_load = OpLabel\n",
	    p, p, p, p, p);
	for (int word = 0; word < dwords; word++)
	{
		if (word % 4 == 0 && word / 4 < vectors)
		{
			*output += String8::FromPrintf("%%%s_v%d_a = OpIAdd %%ulong %%%s_device %%gda_u64_%d\n", p, word / 4, p, word * 4);
			*output += GuestLoadValue(String8::FromPrintf("%s_v%d", p, word / 4), "v4uint", String8::FromPrintf("%s_v%d_a", p, word / 4),
			                          coherent);
		}
		if (word / 4 < vectors)
		{
			*output += String8::FromPrintf("%%%s_w%d = OpCompositeExtract %%uint %%%s_v%d %d\n", p, word, p, word / 4, word % 4);
			continue;
		}
		*output += String8::FromPrintf("%%%s_w%d_a = OpIAdd %%ulong %%%s_device %%gda_u64_%d\n", p, word, p, word * 4);
		*output += GuestLoadValue(String8::FromPrintf("%s_w%d", p, word), "uint", String8::FromPrintf("%s_w%d_a", p, word), coherent);
	}
	*output += String8::FromPrintf("OpBranch %%%s_load_end\n"
	                               "%%%s_word_load = OpLabel\n",
	                               p, p);
	if (!fold && site == nullptr)
	{
		*output += String8::FromPrintf("%%%s_next_delta = OpISub %%ulong %%gda_u64_page %%%s_page_offset\n"
		                               "%%%s_next_guest = OpIAdd %%ulong %%%s_guest %%%s_next_delta\n"
		                               "%%%s_next_device = OpFunctionCall %%ulong %%guest_device_address %%%s_next_guest %%gda_u64_4\n",
		                               p, p, p, p, p, p, p);
	}
	for (int word = 0; word < dwords; word++)
	{
		if (word == 0)
		{
			*output += String8::FromPrintf("%%%s_a0 = OpCopyObject %%ulong %%%s_device\n", p, p);
		} else
		{
			*output += String8::FromPrintf(
			    "%%%s_offset%d = OpIAdd %%ulong %%%s_page_offset %%gda_u64_%d\n"
			    "%%%s_second%d = OpUGreaterThanEqual %%bool %%%s_offset%d %%gda_u64_page\n"
			    "%%%s_next_offset%d = OpISub %%ulong %%%s_offset%d %%gda_u64_page\n"
			    "%%%s_next_addr%d = OpIAdd %%ulong %%%s_next_device %%%s_next_offset%d\n"
			    "%%%s_first_addr%d = OpIAdd %%ulong %%%s_device %%gda_u64_%d\n"
			    "%%%s_a%d = OpSelect %%ulong %%%s_second%d %%%s_next_addr%d %%%s_first_addr%d\n",
			    p, word, p, word * 4, p, word, p, word, p, word, p, word, p, word, p, p, word,
			    p, word, p, word * 4, p, word, p, word, p, word, p, word);
		}
		*output += GuestLoadValue(String8::FromPrintf("%s_s%d", p, word), "uint", String8::FromPrintf("%s_a%d", p, word), coherent);
	}
	*output += String8::FromPrintf("OpBranch %%%s_load_end\n%%%s_load_end = OpLabel\n", p, p);
	for (int word = 0; word < dwords; word++)
	{
		*output += String8::FromPrintf("%%%s_d%d = OpPhi %%uint %%%s_w%d %%%s_fast_load %%%s_s%d %%%s_word_load\n", p, word, p, word, p, p,
		                               word, p);
	}
	return true;
}

bool Spirv::EmitGuestLoad64Aligned(const String8& lo, const String8& hi, int dwords, const String8& prefix, String8* output) const
{
	if (!UsesGuestDeviceAddress() || output == nullptr || dwords <= 0 || dwords > 32 || (dwords % 4) != 0)
	{
		return false;
	}
	const auto* p = prefix.c_str();
	*output += String8::FromPrintf("%%%s_lo64 = OpUConvert %%ulong %%%s\n"
	                               "%%%s_hi64 = OpUConvert %%ulong %%%s\n"
	                               "%%%s_hi_shift = OpShiftLeftLogical %%ulong %%%s_hi64 %%uint_32\n"
	                               "%%%s_guest = OpBitwiseOr %%ulong %%%s_hi_shift %%%s_lo64\n"
	                               "%%%s_device = OpFunctionCall %%ulong %%guest_device_address %%%s_guest %%gda_u64_4\n",
	                               p, lo.c_str(), p, hi.c_str(), p, p, p, p, p, p, p);

	// Caller guarantees 64-byte guest alignment: words 0..15 cannot cross a 4 KiB
	// page, and words 16..dwords-1 cross at most once as a contiguous tail.
	if (dwords > 16)
	{
		*output += String8::FromPrintf(
		    "%%%s_page_offset = OpBitwiseAnd %%ulong %%%s_guest %%gda_u64_page_mask\n"
		    "%%%s_tail_start_off = OpIAdd %%ulong %%%s_page_offset %%gda_u64_64\n"
		    "%%%s_crosses = OpUGreaterThanEqual %%bool %%%s_tail_start_off %%gda_u64_page\n"
		    "%%%s_next_guest = OpIAdd %%ulong %%%s_guest %%gda_u64_64\n"
		    "OpSelectionMerge %%%s_split_end None\n"
		    "OpBranchConditional %%%s_crosses %%%s_split_load %%%s_split_skip\n"
		    "%%%s_split_load = OpLabel\n"
		    "%%%s_next_device_raw = OpFunctionCall %%ulong %%guest_device_address %%%s_next_guest %%gda_u64_4\n"
		    "OpBranch %%%s_split_end\n"
		    "%%%s_split_skip = OpLabel\n"
		    "%%%s_tail_normal = OpIAdd %%ulong %%%s_device %%gda_u64_64\n"
		    "OpBranch %%%s_split_end\n"
		    "%%%s_split_end = OpLabel\n"
		    "%%%s_tail_device = OpPhi %%ulong %%%s_next_device_raw %%%s_split_load %%%s_tail_normal %%%s_split_skip\n",
		    p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p, p);
	}

	// Emit vec4 loads directly with 4-byte alignment so no scalar fallback branch
	// or per-word OpPhi array is kept live across adjacent BVH paths.
	const int vectors = dwords / 4;
	for (int v = 0; v < vectors; v++)
	{
		const char* base     = (v < 4) ? "device" : "tail_device";
		const int   byte_off = (v % 4) * 16;
		*output += String8::FromPrintf("%%%s_v%d_a = OpIAdd %%ulong %%%s_%s %%gda_u64_%d\n"
		                               "%%%s_v%d_p = OpConvertUToPtr %%_ptr_PhysicalStorageBuffer_v4uint %%%s_v%d_a\n"
		                               "%%%s_v%d = OpLoad %%v4uint %%%s_v%d_p Aligned 4\n",
		                               p, v, p, base, byte_off, p, v, p, v, p, v, p, v);
		for (int c = 0; c < 4; c++)
		{
			const int word = v * 4 + c;
			*output += String8::FromPrintf("%%%s_d%d = OpCompositeExtract %%uint %%%s_v%d %d\n", p, word, p, v, c);
		}
	}
	return true;
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
