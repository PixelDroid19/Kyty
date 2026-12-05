#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_H_

#include "Kyty/Core/Common.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/String8.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Common.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderComputeWaveLayout.h"
#include "Emulator/Graphics/RenderResolutionShaderScale.h"
#include "Emulator/Graphics/VertexClipProbe.h"

#include <cstring>
#include <bitset>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>
#include <algorithm>
#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

struct ShaderScalarFlow;

namespace HW {
struct VertexShaderInfo;
struct PixelShaderInfo;
struct ComputeShaderInfo;
struct ShaderRegisters;
struct UserSgprInfo;
enum class UserSgprType;
} // namespace HW

namespace State {
enum class ImageSampleOperation;
} // namespace State

enum class ShaderType
{
	Unknown,
	Vertex,
	Pixel,
	Fetch,
	Compute
};

enum class ShaderInstructionType : uint32_t
{
	Unknown,

	BufferLoadDword,
	BufferLoadDwordx2,
	BufferLoadDwordx3,
	BufferLoadDwordx4,
	BufferLoadFormatX,
	BufferLoadFormatXy,
	BufferLoadFormatXyz,
	BufferLoadFormatXyzw,
	BufferLoadFormatD16X,
	BufferLoadFormatD16HiX,
	BufferLoadFormatD16Xy,
	BufferLoadFormatD16Xyz,
	BufferLoadFormatD16Xyzw,
	BufferLoadUbyte,
	BufferLoadUshort,
	BufferLoadSbyte,
	BufferLoadSshort,
	BufferAtomicAdd,
	BufferAtomicAnd,
	BufferAtomicOr,
	BufferAtomicSmax,
	BufferAtomicSmin,
	BufferAtomicSub,
	BufferAtomicUmax,
	BufferAtomicUmin,
	BufferAtomicXor,
	BufferAtomicFmin,
	BufferAtomicFmax,
	BufferStoreByte,
	BufferStoreShort,
	BufferStoreDword,
	BufferStoreDwordx2,
	BufferStoreDwordx3,
	BufferStoreDwordx4,
	BufferStoreFormatX,
	BufferStoreFormatXy,
	BufferStoreFormatXyzw,
	BufferStoreFormatD16X,
	BufferStoreFormatD16HiX,
	BufferStoreFormatD16Xy,
	BufferStoreFormatD16Xyz,
	BufferStoreFormatD16Xyzw,
	DsAppend,
	DsConsume,
	DsAddU32,
	DsAndB32,
	DsDecU32,
	DsIncU32,
	DsMaxI32,
	DsMaxU32,
	DsMinF32,
	DsMaxF32,
	DsMinI32,
	DsMinU32,
	DsOrB32,
	DsRsubU32,
	DsSubU32,
	DsXorB32,
	DsReadB32,
	DsReadI8,
	DsReadU8,
	DsReadI16,
	DsReadU16,
	DsReadU16D16,
	DsReadU16D16Hi,
	DsBpermuteB32,
	// ds_swizzle_b32: a lane permute fixed by the offset; it does not access LDS.
	DsSwizzleB32,
	DsRead2B32,
	DsRead2St64B32,
	DsWriteB32,
	DsWriteB8,
	DsWriteB16,
	DsWriteB16D16Hi,
	// ds_write2[st64]_b32: two dwords at ADDR + OFFSET0 * 4 and ADDR + OFFSET1 * 4 (times 64 for st64).
	DsWrite2B32,
	DsWrite2St64B32,
	// ds_write2[st64]_b64: two qwords at ADDR + OFFSET0 * 8 and ADDR + OFFSET1 * 8
	// (times 64 for st64); DATA0 and DATA1 each name a two-dword register pair.
	DsWrite2B64,
	DsWrite2St64B64,
	// ds_read2[st64]_b64: two qwords from the same addresses into four VGPRs.
	DsRead2B64,
	DsRead2St64B64,
	// ds_write_addtid_b32 / ds_read_addtid_b32: per-lane LDS slot at
	// M0[15:0] + offset + TID*4 (RDNA2 ISA 10.4). In graphics stages the
	// slot is private to the invocation (compiler spill/reload idiom).
	DsWriteAddtidB32,
	DsReadAddtidB32,
	DsWrxchgRtnB32,
	// ds_cmpst_b32 / ds_cmpst_rtn_b32: MEM = (MEM == DATA) ? DATA2 : MEM. The
	// comparand is DATA (src[1]) and the replacement is DATA2 (src[2]), the
	// reverse of BUFFER_ATOMIC_CMPSWAP (ISA 12.13).
	DsCmpstB32,
	DsCmpstRtnB32,
	SBitcmp0B32,
	SBitcmp1B32,
	SBitcmp0B64,
	SBitcmp1B64,
	SBcnt0I32B32,
	SBcnt0I32B64,
	SBcnt1I32B32,
	SBcnt1I32B64,
	SFf1I32B32,
	SFf1I32B64,
	SFlbitI32B32,
	SFlbitI32B64,
	STrap,
	VCmpLtU64,
	VCmpEqU64,
	VCmpLeU64,
	VCmpGtU64,
	VCmpNeU64,
	VCmpGeU64,
	SLshl1AddU32,
	SLshl2AddU32,
	SLshl3AddU32,
	Exp,
	GlobalLoadDword,
	GlobalLoadDwordx2,
	GlobalLoadDwordx3,
	GlobalLoadDwordx4,
	GlobalLoadUbyteD16Hi,
	GlobalLoadSbyteD16Hi,
	ScratchLoadDword,
	FlatStoreDword,
	ImageGetResinfo,
	ImageGather4,
	ImageLoad,
	ImageSample,
	ImageSampleL,
	ImageSampleLz,
	ImageSampleLzO,
	ImageSampleB,
	ImageSampleDrefLz,
	ImageSampleCd,
	ImageSampleD,
	ImageStore,
	ImageStoreMip,
	SAddcU32,
	SAddI32,
	SAddU32,
	SAndB32,
	SAndB64,
	SAndn2B32,
	SAndn2B64,
	SAshrI32,
	SAndSaveexecB32,
	SOrSaveexecB32,
	SXorSaveexecB32,
	SAndn2SaveexecB32,
	SOrn2SaveexecB32,
	SNandSaveexecB32,
	SNorSaveexecB32,
	SXnorSaveexecB32,
	SAndn1SaveexecB32,
	SOrn1SaveexecB32,
	SAndSaveexecB64,
	SAndn1SaveexecB64,
	SAndn2SaveexecB64,
	SNandSaveexecB64,
	SNorSaveexecB64,
	SOrSaveexecB64,
	SOrn2SaveexecB64,
	SXnorSaveexecB64,
	SXorSaveexecB64,
	SBfeI32,
	SBfeU32,
	SBfeU64,
	SBfeI64,
	SBfmB32,
	SBfmB64,
	SBarrier,
	SBranch,
	SBufferLoadDword,
	SBufferLoadDwordx16,
	SBufferLoadDwordx2,
	SBufferLoadDwordx4,
	SBufferLoadDwordx8,
	SCbranchExecz,
	SCbranchScc0,
	SCbranchScc1,
	SCbranchVccz,
	SCbranchVccnz,
	SCmpEqI32,
	SCmpEqU32,
	SCmpGeI32,
	SCmpGeU32,
	SCmpGtI32,
	SCmpGtU32,
	SCmpLeI32,
	SCmpLeU32,
	SCmpLgI32,
	SCmpLgU32,
	SCmpLtI32,
	SCmpLtU32,
	SCselectB32,
	SCselectB64,
	SCmovB32,
	SCmovB64,
	SEndpgm,
	SInstPrefetch,
	SLoadDword,
	SLoadDwordx2,
	SLoadDwordx4,
	SLoadDwordx8,
	SLoadDwordx16,
	SLshl4AddU32,
	SLshlB32,
	SLshrB32,
	SLshlB64,
	SLshrB64,
	SMovB32,
	SMovB64,
	SMovkI32,
	// SOP1: bitwise not (sets SCC if result non-zero).
	SNotB32,
	SNotB64,
	SBrevB32,
	// SOP1: each source bit fills two adjacent destination bits (SCC unchanged).
	SBitreplicateB64B32,
	SQuadmaskB32,
	SQuadmaskB64,
	SMulHiU32,
	SMulI32,
	SMulkI32,
	SMaxI32,
	SMaxU32,
	SMinI32,
	SMinU32,
	SNandB32,
	SNandB64,
	SNorB32,
	SNorB64,
	SOrB32,
	SOrB64,
	SOrn2B32,
	SOrn2B64,
	SSendmsg,
	SSetpcB64,
	SSwappcB64,
	SSubI32,
	SWaitcnt,
	SWaitcntDepctr,
	SWqmB32,
	SWqmB64,
	SXnorB32,
	SXorB32,
	SXnorB64,
	SXorB64,
	TBufferLoadFormatX,
	TBufferLoadFormatXy,
	TBufferLoadFormatXyzw,
	VAddF32,
	VAddF64,
	VAddF16,
	VAddI16,
	VAddU16,
	VAddI32,
	// VOP3 V_ADD_CO_CI_U32: vector sum with SGPR-pair carry-in and carry-out.
	VAddCoCiU32,
	// VOP3: dst = src0 + src1 + src2 (u32). RDNA2 op 0x36D.
	VAdd3U32,
	VAndB32,
	VAndOrB32,
	VAshrI32,
	VAshrrevI32,
	VBcntU32B32,
	VBfeI32,
	VBfeU32,
	VBfiB32,
	VBfmB32,
	VBfrevB32,
	VCeilF32,
	VCeilF64,
	VCeilF16,
	VCmpEqF32,
	VCmpEqF16,
	VCmpEqI16,
	VCmpxEqI16,
	VCmpxEqU16,
	VCmpEqU16,
	VCmpEqF64,
	VCmpEqI32,
	VCmpEqU32,
	VCmpFF32,
	VCmpFF64,
	VCmpFF16,
	VCmpFI32,
	VCmpFU32,
	VCmpGeF32,
	VCmpGeF16,
	VCmpGeF64,
	VCmpGeI16,
	VCmpxGeI16,
	VCmpxGeU16,
	VCmpGeU16,
	VCmpGeI32,
	VCmpGeU32,
	VCmpGtF32,
	VCmpGtF16,
	VCmpGtI16,
	VCmpxGtI16,
	VCmpxGtU16,
	VCmpGtU16,
	VCmpGtF64,
	VCmpGtI32,
	VCmpGtU32,
	VCmpLeF32,
	VCmpLeF16,
	VCmpLeI16,
	VCmpxLeI16,
	VCmpxLeU16,
	VCmpLeU16,
	VCmpLeF64,
	VCmpLeI32,
	VCmpLeU32,
	VCmpLgF32,
	VCmpLgF16,
	VCmpNeI16,
	VCmpxNeI16,
	VCmpxNeU16,
	VCmpNeU16,
	VCmpLgF64,
	VCmpLtF32,
	VCmpLtF16,
	VCmpLtF64,
	VCmpLtI16,
	VCmpxLtI16,
	VCmpxLtU16,
	VCmpLtU16,
	VCmpLtI32,
	VCmpLtU32,
	VCmpNeI32,
	VCmpNeqF32,
	VCmpNeqF16,
	VCmpNeqF64,
	VCmpNeU32,
	VCmpNgeF32,
	VCmpNgeF16,
	VCmpNgeF64,
	VCmpNgtF32,
	VCmpNgtF16,
	VCmpNgtF64,
	VCmpNleF32,
	VCmpNleF16,
	VCmpNleF64,
	VCmpNlgF32,
	VCmpNlgF16,
	VCmpNlgF64,
	VCmpNltF32,
	VCmpNltF16,
	VCmpNltF64,
	VCmpOF32,
	VCmpOF16,
	VCmpOF64,
	VCmpTI32,
	VCmpTruF32,
	VCmpTruF64,
	VCmpTruF16,
	VCmpTU32,
	VCmpUF32,
	VCmpUF16,
	VCmpUF64,
	VCmpxEqF32,
	VCmpxEqF16,
	VCmpxEqI32,
	VCmpxEqU32,
	VCmpxGeF32,
	VCmpxGeF16,
	VCmpxGeI32,
	VCmpxGeU32,
	VCmpxGtF32,
	VCmpxGtF16,
	VCmpxGtI32,
	VCmpxGtU32,
	VCmpxLeF32,
	VCmpxLeF16,
	VCmpxLeI32,
	VCmpxLeU32,
	VCmpxLgF32,
	VCmpxLgF16,
	VCmpxLtF32,
	VCmpxLtF16,
	VCmpxLtI32,
	VCmpxLtU32,
	VCmpxNgeF32,
	VCmpxNgeF16,
	VCmpxNgtF32,
	VCmpxNgtF16,
	VCmpxNleF32,
	VCmpxNleF16,
	VCmpxNlgF32,
	VCmpxNlgF16,
	VCmpxNltF32,
	VCmpxNltF16,
	VCmpxNeqF32,
	VCmpxNeqF16,
	VCmpxNeI32,
	VCmpxNeU32,
	VCmpxFF32,
	VCmpxOF32,
	VCmpxTruF32,
	VCmpxUF32,
	VCndmaskB32,
	VCosF32,
	VCosF16,
	VCubeIdF32,
	VCubescF32,
	VCubetcF32,
	VCvtF32F16,
	VCvtF16F32,
	VCvtF16I16,
	VCvtF16U16,
	VCvtI16F16,
	VCvtU16F16,
	VCvtF32F64,
	VCvtF64F32,
	VCvtF64I32,
	VCvtF64U32,
	VCvtI32F64,
	VCvtU32F64,
	VCvtF32I32,
	VCvtF32U32,
	VCvtF32Ubyte0,
	VCvtF32Ubyte1,
	VCvtF32Ubyte2,
	VCvtF32Ubyte3,
	VCvtFlrI32F32,
	VCvtRpiI32F32,
	// Convert the signed low four-bit offset to a normalized float.
	VCvtOffF32I4,
	VCvtI32F32,
	VCvtPkrtzF16F32,
	VCvtPknormU16F32,
	VCvtPknormI16F32,
	VCvtPkU16U32,
	VCvtPkI16I32,
	VCvtPkU8F32,
	VCvtU32F32,
	VExpF32,
	VExpF16,
	VFloorF32,
	VFloorF64,
	VFloorF16,
	VFmaF32,
	VFmaF64,
	VFmaF16,
	// VOP3P fused multiply-add with independently selected input precision.
	VFmaMixF32,
	VFmaMixLoF16,
	VFmaMixHiF16,
	// VOP3P packed half arithmetic: two independent operations in one VGPR.
	VPkFmaF16,
	VPkAddF16,
	VPkMulF16,
	VPkMinF16,
	VPkMaxF16,
	// RDNA2 dot-product with accumulation in destination register
	VDot2cF32F16,
	VDot4cI32I8,
	VFractF32,
	VFractF64,
	VInterpMovF32,
	VInterpP1F32,
	VInterpP2F32,
	VLogF32,
	VLogF16,
	// VOP3 0x362: dst.f = src0.f * 2**src1.i; src1 is a signed integer exponent.
	VLdexpF32,
	VAddLshlU32,
	VLshlAddU32,
	// VOP3 0x345: dst = (src0 ^ src1) + src2 (u32, SHA256 idiom).
	VXadU32,
	VLshlB32,
	VLshlOrB32,
	VLshlrevB32,
	VLshrB32,
	VLshrrevB32,
	VLshlrevB64,
	VLshrrevB64,
	VAshrrevI64,
	VMacF32,
	VMadakF32,
	VMadF32,
	VMadU16,
	VMadI16,
	VMadmkF32,
	VMadU32U24,
	VMadU64U32,
	VCubeMaF32,
	VMax3F32,
	VMax3F16,
	VMax3I16,
	VMax3U16,
	VMax3I32,
	VMax3U32,
	VMaxF32,
	VMaxF64,
	VMaxF16,
	VMaxI16,
	VMaxU16,
	VMaxI32,
	VMaxU32,
	VMbcntHiU32B32,
	VMbcntLoU32B32,
	VMed3F32,
	VMed3F16,
	VMed3I16,
	VMed3U16,
	VMed3I32,
	VMed3U32,
	VMin3F32,
	VMin3F16,
	VMin3I16,
	VMin3U16,
	VMin3I32,
	VMin3U32,
	VMinF32,
	VMinF64,
	VMinF16,
	VMinI16,
	VMinU16,
	VMinI32,
	VMinU32,
	VMovB32,
	// M0-relative VGPR moves. The source and/or destination register index is
	// offset by M0 at run time; lowering resolves M0 only when provably literal.
	VMovrelsB32,
	VMovreldB32,
	VMovrelsdB32,
	VMovrelsd2B32,
	// VOP1/VOP3 v_nop: padding; SPIR-V emits nothing.
	VNop,
	VMulF32,
	VMulF64,
	VMulF16,
	VMulI16,
	VMulU16,
	VMulHiI32,
	VMulHiU32,
	VMulI32I24,
	VMulLoI32,
	VMulLoU32,
	VMulU32U24,
	VNotB32,
	VOrB32,
	VOr3B32,
	VXnorB32,
	VRcpF32,
	VRcpF64,
	VRcpF16,
	// VOP1/VOP3: copy the first guest-EXEC-active lane of a VGPR into an SGPR.
	VReadfirstlaneB32,
	// VOP3: exchange a 32-bit value between a VGPR lane and an SGPR.
	VReadlaneB32,
	VWritelaneB32,
	VRndneF32,
	VRndneF64,
	VRndneF16,
	VRsqF32,
	VRsqF64,
	VRsqF16,
	VMsadU8,
	VDivScaleF32,
	VDivFmasF32,
	VDivFixupF32,
	VSadHiU8,
	VSadU16,
	VSadU32,
	VSadU8,
	VSinF32,
	VSinF16,
	VSqrtF32,
	VSqrtF64,
	VSqrtF16,
	VSubF32,
	VSubF64,
	VSubF16,
	VSubrevF16,
	VSubI16,
	VSubU16,
	VSubI32,
	VSubrevF32,
	VSubrevI32,
	VTruncF32,
	VTruncF64,
	VTruncF16,
	VXorB32,

	FetchX,
	FetchXy,
	FetchXyz,
	FetchXyzw,

	// Gen5 VOP2/VOP3B V_SUBREV_CO_CI_U32: src1 - src0 - borrow-in.
	// Keep this at the end so existing instruction ids remain stable.
	VSubrevCoCiU32,
	ImageBvhIntersectRay,
	SBitset1B32,
	SCmpLgU64,
	SPackLlB32B16,
	SGetpcB64,
	DsAddRtnU32,
	SCbranchExecnz,
	SCmpEqU64,
	SAbsI32,
	ImageAtomicAdd,
	VCmpClassF32,
	VPermlane16B32,
	VPermlanex16B32,
	SSubU32,
	TBufferLoadFormatXyz,
	BufferAtomicSwap,
	ImageSampleO,
	SSubbU32,
	SAshrI64,
	ImageAtomicSwap,
	SPackLhB32B16,
	SPackHhB32B16,
	SAbsdiffI32,
	SBitset0B32,
	ImageGather4C,
	VFfblB32,
	VFfbhU32,
	VFfbhI32,
	ImageAtomicSub,
	ImageAtomicSMin,
	ImageAtomicUMin,
	ImageAtomicSMax,
	ImageAtomicUMax,
	ImageAtomicAnd,
	ImageAtomicOr,
	ImageAtomicXor,
	VLshrrevB16,
	VAshrrevI16,
	VLshlrevB16,
	VPackB32F16,
	VPkMulLoU16,
	VPkAddI16,
	VPkSubI16,
	VPkLshlrevB16,
	VPkLshrrevB16,
	VPkAshrrevI16,
	VPkMaxI16,
	VPkMinI16,
	VPkAddU16,
	VPkSubU16,
	VPkMaxU16,
	VPkMinU16,
	VXor3B32,
	VAlignbitB32,
	VAlignbyteB32,
	VPermB32,
	VMadI32I24,
	VMadU32U16,
	VMadI32I16,
	VLerpU8,
	// Appended so earlier values keep their numbers. VCmpxLtF64..VCmpxGeU64 write EXEC; the block ends at VCmpTU64.
	VCmpxLtF64,
	VCmpxEqF64,
	VCmpxLeF64,
	VCmpxGtF64,
	VCmpxLgF64,
	VCmpxGeF64,
	VCmpxOF64,
	VCmpxUF64,
	VCmpxNgeF64,
	VCmpxNlgF64,
	VCmpxNgtF64,
	VCmpxNleF64,
	VCmpxNeqF64,
	VCmpxNltF64,
	VCmpxOF16,
	VCmpxUF16,
	VCmpxLtI64,
	VCmpxEqI64,
	VCmpxLeI64,
	VCmpxGtI64,
	VCmpxNeI64,
	VCmpxGeI64,
	VCmpxLtU64,
	VCmpxEqU64,
	VCmpxLeU64,
	VCmpxGtU64,
	VCmpxNeU64,
	VCmpxGeU64,
	VCmpLtI64,
	VCmpEqI64,
	VCmpLeI64,
	VCmpGtI64,
	VCmpNeI64,
	VCmpGeI64,
	VCmpFU64,
	VCmpTU64,
	// Float class compares other than v_cmp_class_f32; the v_cmpx forms write EXEC.
	VCmpClassF16,
	VCmpClassF64,
	VCmpxClassF16,
	VCmpxClassF32,
	VCmpxClassF64,
	// Gen5 VOP2/VOP3B V_SUB_CO_CI_U32: src0 - src1 - borrow-in.
	VSubCoCiU32,
	// MUBUF 32-bit atomic compare-and-swap: vdata[0] = src (and returned old value when glc=1), vdata[1] = cmp.
	BufferAtomicCmpswap,
	// MUBUF 64-bit bitwise atomics: vdata[0:1] = data (and the returned old value when glc=1).
	BufferAtomicAndX2,
	BufferAtomicOrX2,
	BufferAtomicXorX2,
	// MUBUF 64-bit swap and arithmetic atomics, one 64-bit atomic each: vdata[0:1] = data (and the returned old value when glc=1).
	BufferAtomicSwapX2,
	BufferAtomicAddX2,
	BufferAtomicSubX2,
	BufferAtomicSminX2,
	BufferAtomicUminX2,
	BufferAtomicSmaxX2,
	BufferAtomicUmaxX2,

	ZMax
};

// Mnemonic of an instruction type without allocating. Only ShaderDebug.cpp
// declares the full enum range, so every name lookup must go through these
// helpers rather than instantiating magic_enum in other translation units.
[[nodiscard]] std::string_view ShaderInstructionTypeName(ShaderInstructionType type);
[[nodiscard]] bool             ShaderInstructionTypeStartsWith(ShaderInstructionType type, std::string_view prefix);
// MUBUF or MTBUF instruction type (mnemonic "Buffer*" or "TBuffer*"), from a table built once.
[[nodiscard]] bool             ShaderInstructionIsVectorBufferAccess(ShaderInstructionType type);
// The classifiers below are tables built once from the mnemonic prefixes
// "BufferLoad", "TBufferLoad" and "SLoad".
[[nodiscard]] bool             ShaderInstructionIsBufferLoad(ShaderInstructionType type);
[[nodiscard]] bool             ShaderInstructionIsTypedBufferLoad(ShaderInstructionType type);
[[nodiscard]] bool             ShaderInstructionIsScalarMemoryLoad(ShaderInstructionType type);

namespace ShaderInstructionFormat {

enum FormatByte : uint64_t
{
	U = 0,
	N,
	D,      // operand_to_str(inst.dst)
	D2,     // operand_to_str(inst.dst2)
	S0,     // operand_to_str(inst.src[0])
	S1,     // operand_to_str(inst.src[1])
	S2,     // operand_to_str(inst.src[2])
	S3,     // operand_to_str(inst.src[3])
	DA2,    // operand_array_to_str(inst.dst, 2)
	DA3,    // operand_array_to_str(inst.dst, 3)
	DA4,    // operand_array_to_str(inst.dst, 4)
	DA8,    // operand_array_to_str(inst.dst, 8)
	DA16,   // operand_array_to_str(inst.dst, 16)
	D2A2,   // operand_array_to_str(inst.dst2, 2)
	D2A3,   // operand_array_to_str(inst.dst2, 3)
	D2A4,   // operand_array_to_str(inst.dst2, 4)
	S0A2,   // operand_array_to_str(inst.src[0], 2)
	S0A3,   // operand_array_to_str(inst.src[0], 3)
	S0A4,   // operand_array_to_str(inst.src[0], 4)
	S1A2,   // operand_array_to_str(inst.src[1], 2)
	S1A3,   // operand_array_to_str(inst.src[1], 3)
	S1A4,   // operand_array_to_str(inst.src[1], 4)
	S1A8,   // operand_array_to_str(inst.src[1], 8)
	S2A2,   // operand_array_to_str(inst.src[2], 2)
	S2A3,   // operand_array_to_str(inst.src[2], 3)
	S2A4,   // operand_array_to_str(inst.src[2], 4)
	Attr,   // attr%u.%u <- inst.src[1].constant.u, inst.src[2].constant.u
	Idxen,  // idxen
	Offen,  // offen
	Float1, // format:float1
	Float2, // format:float2
	Float4, // format:float4
	Pos0,   // pos0
	Done,   // done
	Param0, // param0
	Param1, // param1
	Param2, // param2
	Param3, // param3
	Param4, // param4
	Param5, // param5 — Gen5 VS export target 0x25
	Param6,  // param6 — Gen5 VS export target 0x26 (EXP range 0x20+N)
	Param7,  // param7 — Gen5 VS export target 0x27 (EXP range 0x20+N)
	Param8,  // param8 — Gen5 VS export target 0x28 (EXP range 0x20+N)
	Param9,  // param9 — Gen5 VS export target 0x29 (EXP range 0x20+N)
	Param10, // param10 — Gen5 VS export target 0x2a (EXP range 0x20+N)
	Param11, // param11 — Gen5 VS export target 0x2b (EXP range 0x20+N)
	Param12, // param12 — Gen5 VS export target 0x2c (EXP range 0x20+N)
	Param13, // param13 — Gen5 VS export target 0x2d (EXP range 0x20+N)
	Param14, // param14 — Gen5 VS export target 0x2e (EXP range 0x20+N)
	Param15, // param15 — Gen5 VS export target 0x2f (EXP range 0x20+N)
	Param16, // param16 — Gen5 VS export target 0x30 (EXP range 0x20+N)
	Param17, // param17 — Gen5 VS export target 0x31 (EXP range 0x20+N)
	Param18, // param18 — Gen5 VS export target 0x32 (EXP range 0x20+N)
	Param19, // param19 — Gen5 VS export target 0x33 (EXP range 0x20+N)
	Param20, // param20 — Gen5 VS export target 0x34 (EXP range 0x20+N)
	Param21, // param21 — Gen5 VS export target 0x35 (EXP range 0x20+N)
	Param22, // param22 — Gen5 VS export target 0x36 (EXP range 0x20+N)
	Param23, // param23 — Gen5 VS export target 0x37 (EXP range 0x20+N)
	Param24, // param24 — Gen5 VS export target 0x38 (EXP range 0x20+N)
	Param25, // param25 — Gen5 VS export target 0x39 (EXP range 0x20+N)
	Param26, // param26 — Gen5 VS export target 0x3a (EXP range 0x20+N)
	Param27, // param27 — Gen5 VS export target 0x3b (EXP range 0x20+N)
	Param28, // param28 — Gen5 VS export target 0x3c (EXP range 0x20+N)
	Param29, // param29 — Gen5 VS export target 0x3d (EXP range 0x20+N)
	Param30, // param30 — Gen5 VS export target 0x3e (EXP range 0x20+N)
	Param31, // param31 — Gen5 VS export target 0x3f (EXP range 0x20+N)
	Mrt0,   // mrt_color0
	Mrt1,   // mrt_color1
	Mrt2,   // mrt_color2
	Mrt3,   // mrt_color3 — captured EXP target 0x03
	Mrt4,   // mrt_color4 — EXP target 0x04
	Mrt5,   // mrt_color5
	Mrt6,   // mrt_color6
	Mrt7,   // mrt_color7
	Prim,   // prim
	Off,    // off
	Compr,  // compr
	Vm,     // vm
	L,      // label_%u
	DmaskF, // dmask:0xf
	Dmask7, // dmask:0x7
	Dmask1, // dmask:0x1
	Dmask8, // dmask:0x8
	Dmask3, // dmask:0x3
	Dmask5, // dmask:0x5
	Dmask9, // dmask:0x9
	DmaskA, // dmask:0xa (G+A, two components)
	Dmask4, // dmask:0x4 (B channel only)
	Dmask2, // dmask:0x2 (G channel only)
	DmaskB, // dmask:0xb (R+G+A, three components)
	DmaskC, // dmask:0xc (B+A, two components)
	DmaskD, // dmask:0xd (R+B+A, three components)
	Gds,    // gds
	Pos1,   // position miscellaneous vector
	DA,     // operand_array_to_str(inst.dst, inst.dst.size)
	MimgDmask, // dmask carried by ShaderInstruction::mimg_dmask
	PixelZ, // pixel Z
	NullTarget, // pixel valid mask without data
	DsOff,  // byte offset carried by ShaderInstruction::ds_offset
	Float3, // format:float3
	S0A6,   // operand_array_to_str(inst.src[0], 6)
};

constexpr uint64_t FormatDefine(std::initializer_list<uint64_t> f)
{
	uint64_t r = 0;
	for (auto n: f)
	{
		r = (r << 8u) | n;
	}
	return r;
}

enum Format : uint64_t
{
	Unknown               = FormatDefine({U}),
	Empty                 = FormatDefine({N}),
	Imm                   = FormatDefine({S0}),
	Label                 = FormatDefine({L}),
	NullVmDone            = FormatDefine({NullTarget, Vm, Done}),
	Mrt0OffOffComprVmDone = FormatDefine({Mrt0, Off, Off, Compr, Vm, Done}),
	// Null MRT export (en=0): no channels written; often ends the export sequence.
	// Any MRT target is a discard when bracketed by exec=0 and endpgm; otherwise
	// MRT1-3 remain no-op sequence terminators.
	Mrt1OffOffComprVmDone = FormatDefine({Mrt1, Off, Off, Compr, Vm, Done}),
	Mrt2OffOffComprVmDone = FormatDefine({Mrt2, Off, Off, Compr, Vm, Done}),
	Mrt3OffOffComprVmDone = FormatDefine({Mrt3, Off, Off, Compr, Vm, Done}),
	Mrt4OffOffComprVmDone = FormatDefine({Mrt4, Off, Off, Compr, Vm, Done}),
	Mrt5OffOffComprVmDone = FormatDefine({Mrt5, Off, Off, Compr, Vm, Done}),
	Mrt6OffOffComprVmDone = FormatDefine({Mrt6, Off, Off, Compr, Vm, Done}),
	Mrt7OffOffComprVmDone = FormatDefine({Mrt7, Off, Off, Compr, Vm, Done}),
	// Compressed half2 MRT export (en=0xf, compr=1). Done may be 0 or 1;
	// the "Done" token in the Mrt0 format name is historical.
	Mrt0Vsrc0Vsrc1ComprVmDone           = FormatDefine({Mrt0, S0, S1, Compr, Vm, Done}),
	Mrt1Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt1, S0, S1, Compr, Vm}),
	Mrt2Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt2, S0, S1, Compr, Vm}),
	Mrt3Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt3, S0, S1, Compr, Vm}),
	Mrt4Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt4, S0, S1, Compr, Vm}),
	Mrt5Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt5, S0, S1, Compr, Vm}),
	Mrt6Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt6, S0, S1, Compr, Vm}),
	Mrt7Vsrc0Vsrc1ComprVm               = FormatDefine({Mrt7, S0, S1, Compr, Vm}),
	Mrt0Vsrc0Vsrc1Vsrc2Vsrc3VmDone      = FormatDefine({Mrt0, S0, S1, S2, S3, Vm, Done}),
	Mrt1Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt1, S0, S1, S2, S3, Vm}),
	Mrt2Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt2, S0, S1, S2, S3, Vm}),
	Mrt3Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt3, S0, S1, S2, S3, Vm}),
	Mrt4Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt4, S0, S1, S2, S3, Vm}),
	Mrt5Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt5, S0, S1, S2, S3, Vm}),
	Mrt6Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt6, S0, S1, S2, S3, Vm}),
	Mrt7Vsrc0Vsrc1Vsrc2Vsrc3Vm          = FormatDefine({Mrt7, S0, S1, S2, S3, Vm}),
	// RDNA2 pixel Z export (target 0x08): en=0x1, compr=0, vm=1; done=0 when color exports follow.
	PixelZVsrc0Vm                        = FormatDefine({PixelZ, S0, Vm}),
	PixelZVsrc0VmDone                    = FormatDefine({PixelZ, S0, Vm, Done}),
	Param0Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param0, S0, S1, S2, S3}),
	Param1Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param1, S0, S1, S2, S3}),
	Param2Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param2, S0, S1, S2, S3}),
	Param3Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param3, S0, S1, S2, S3}),
	Param4Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param4, S0, S1, S2, S3}),
	Param5Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param5, S0, S1, S2, S3}),
	Param6Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param6, S0, S1, S2, S3}),
	Param7Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param7, S0, S1, S2, S3}),
	Param8Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param8, S0, S1, S2, S3}),
	Param9Vsrc0Vsrc1Vsrc2Vsrc3          = FormatDefine({Param9, S0, S1, S2, S3}),
	Param10Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param10, S0, S1, S2, S3}),
	Param11Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param11, S0, S1, S2, S3}),
	Param12Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param12, S0, S1, S2, S3}),
	Param13Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param13, S0, S1, S2, S3}),
	Param14Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param14, S0, S1, S2, S3}),
	Param15Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param15, S0, S1, S2, S3}),
	Param16Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param16, S0, S1, S2, S3}),
	Param17Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param17, S0, S1, S2, S3}),
	Param18Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param18, S0, S1, S2, S3}),
	Param19Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param19, S0, S1, S2, S3}),
	Param20Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param20, S0, S1, S2, S3}),
	Param21Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param21, S0, S1, S2, S3}),
	Param22Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param22, S0, S1, S2, S3}),
	Param23Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param23, S0, S1, S2, S3}),
	Param24Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param24, S0, S1, S2, S3}),
	Param25Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param25, S0, S1, S2, S3}),
	Param26Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param26, S0, S1, S2, S3}),
	Param27Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param27, S0, S1, S2, S3}),
	Param28Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param28, S0, S1, S2, S3}),
	Param29Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param29, S0, S1, S2, S3}),
	Param30Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param30, S0, S1, S2, S3}),
	Param31Vsrc0Vsrc1Vsrc2Vsrc3         = FormatDefine({Param31, S0, S1, S2, S3}),
	Pos0Vsrc0Vsrc1Vsrc2Vsrc3           = FormatDefine({Pos0, S0, S1, S2, S3}),
	Pos0Vsrc0Vsrc1Vsrc2Vsrc3Done        = FormatDefine({Pos0, S0, S1, S2, S3, Done}),
	Pos1OffOffVsrc0Off                = FormatDefine({Pos1, Off, Off, S0, Off}),
	Pos1Vsrc0OffOffOff                 = FormatDefine({Pos1, S0, Off, Off, Off}),
	Pos1Vsrc0OffOffOffDone             = FormatDefine({Pos1, S0, Off, Off, Off, Done}),
	Pos1Vsrc0Vsrc1Vsrc2Vsrc3           = FormatDefine({Pos1, S0, S1, S2, S3}),
	Pos1Vsrc0Vsrc1Vsrc2Vsrc3Done       = FormatDefine({Pos1, S0, S1, S2, S3, Done}),
	PrimVsrc0OffOffOffDone              = FormatDefine({Prim, S0, Off, Off, Off, Done}),
	Saddr                               = FormatDefine({S0A2}),
	SdstSbaseSoffset                    = FormatDefine({D, S0A2, S1}),
	Sdst16SbaseSoffset                  = FormatDefine({DA16, S0A2, S1}),
	Sdst16SvSoffset                     = FormatDefine({DA16, S0A4, S1}),
	Sdst2Ssrc02                         = FormatDefine({DA2, S0A2}),
	Sdst2                              = FormatDefine({DA2}),
	Sdst2Ssrc02Ssrc1                    = FormatDefine({DA2, S0A2, S1}),
	Sdst2Ssrc02Ssrc12                   = FormatDefine({DA2, S0A2, S1A2}),
	Sdst2SvSoffset                      = FormatDefine({DA2, S0A4, S1}),
	Sdst4SbaseSoffset                   = FormatDefine({DA4, S0A2, S1}),
	Sdst4SvSoffset                      = FormatDefine({DA4, S0A4, S1}),
	Sdst8SbaseSoffset                   = FormatDefine({DA8, S0A2, S1}),
	Sdst8SvSoffset                      = FormatDefine({DA8, S0A4, S1}),
	SdstSvSoffset                       = FormatDefine({D, S0A4, S1}),
	SmaskVsrc0Vsrc1                     = FormatDefine({DA2, S0, S1}),
	Sdst2Ssrc0                          = FormatDefine({DA2, S0}),
	Ssrc0Ssrc1                          = FormatDefine({S0, S1}),
	Ssrc02Ssrc12                        = FormatDefine({S0A2, S1A2}),
	Ssrc02Ssrc1                         = FormatDefine({S0A2, S1}),
	SVdstSVsrc02                        = FormatDefine({D, S0A2}),
	SVdstSVsrc0                         = FormatDefine({D, S0}),
	SVdstSVsrc0SVsrc1                   = FormatDefine({D, S0, S1}),
	Vdata1Vaddr3StSsDmask1              = FormatDefine({D, S0A3, S1A8, S2A4, Dmask1}),
	Vdata1Vaddr3StSsDmask2              = FormatDefine({D, S0A3, S1A8, S2A4, Dmask2}),
	Vdata1Vaddr3StSsDmask4              = FormatDefine({D, S0A3, S1A8, S2A4, Dmask4}),
	Vdata1Vaddr3StSsDmask8              = FormatDefine({D, S0A3, S1A8, S2A4, Dmask8}),
	Vdata1Vaddr2SvSoffsOffenIdxen       = FormatDefine({D, S0A2, S1A4, S2, Offen, Idxen}),
	Vdata1VaddrSvSoffsOffen             = FormatDefine({D, S0, S1A4, S2, Offen}),
	Vdata1VaddrSvSoffsIdxen             = FormatDefine({D, S0, S1A4, S2, Idxen}),
	Vdata1VaddrSvSoffsIdxenFloat1       = FormatDefine({D, S0, S1A4, S2, Idxen, Float1}),
	Vdata2Vaddr3StSsDmask3              = FormatDefine({DA2, S0A3, S1A8, S2A4, Dmask3}),
	Vdata2Vaddr3StSsDmask5              = FormatDefine({DA2, S0A3, S1A8, S2A4, Dmask5}),
	Vdata2Vaddr3StSsDmask9              = FormatDefine({DA2, S0A3, S1A8, S2A4, Dmask9}),
	Vdata2Vaddr3StSsDmaskA              = FormatDefine({DA2, S0A3, S1A8, S2A4, DmaskA}),
	Vdata2Vaddr3StSsDmaskC              = FormatDefine({DA2, S0A3, S1A8, S2A4, DmaskC}),
	Vdata2VaddrSvSoffsIdxen             = FormatDefine({DA2, S0, S1A4, S2, Idxen}),
	Vdata2VaddrSvSoffsIdxenFloat2       = FormatDefine({DA2, S0, S1A4, S2, Idxen, Float2}),
	Vdata3VaddrSvSoffsIdxenFloat3       = FormatDefine({DA3, S0, S1A4, S2, Idxen, Float3}),
	Vdata3Vaddr3StSsDmask7              = FormatDefine({DA3, S0A3, S1A8, S2A4, Dmask7}),
	Vdata3Vaddr3StSsDmaskB              = FormatDefine({DA3, S0A3, S1A8, S2A4, DmaskB}),
	Vdata3Vaddr3StSsDmaskD              = FormatDefine({DA3, S0A3, S1A8, S2A4, DmaskD}),
	Vdata3Vaddr4StSsDmask7              = FormatDefine({DA3, S0A4, S1A8, S2A4, Dmask7}),
	Vdata3VaddrSvSoffsIdxen             = FormatDefine({DA3, S0, S1A4, S2, Idxen}),
	Vdata4Vaddr2SvSoffsOffenIdxenFloat4 = FormatDefine({DA4, S0A2, S1A4, S2, Offen, Idxen, Float4}),
	Vdata4Vaddr3StDmaskF                = FormatDefine({DA4, S0A3, S1A8, DmaskF}),
	Vdata4Vaddr3StSsDmaskF              = FormatDefine({DA4, S0A3, S1A8, S2A4, DmaskF}),
	Vdata4Vaddr2StSsDmaskF              = FormatDefine({DA4, S0A2, S1A8, S2A4, DmaskF}),

	Vdata1Vaddr2StSsDmask1                  = FormatDefine({D, S0A2, S1A8, S2A4, Dmask1}),
	Vdata1Vaddr4StSsDmask1                  = FormatDefine({D, S0A4, S1A8, S2A4, Dmask1}),
	Vdata3Vaddr4StSsDmaskB                  = FormatDefine({DA3, S0A4, S1A8, S2A4, DmaskB}),
	Vdata4Vaddr4StSsDmaskF                  = FormatDefine({DA4, S0A4, S1A8, S2A4, DmaskF}),
	VdataVaddr2StSsMimgDmask                = FormatDefine({DA, S0A2, S1A8, S2A4, MimgDmask}),
	VdataVaddr3StSsMimgDmask                = FormatDefine({DA, S0A3, S1A8, S2A4, MimgDmask}),
	VdataVaddr4StSsMimgDmask                = FormatDefine({DA, S0A4, S1A8, S2A4, MimgDmask}),
	VdataVaddr6StSsMimgDmask                = FormatDefine({DA, S0A6, S1A8, S2A4, MimgDmask}),
	Vdata4Vaddr4StDmaskF                = FormatDefine({DA4, S0A4, S1A8, DmaskF}),
	// image_gather4 returns four values from the selected component. The MIMG
	// component mask selects that component; it does not alter result width.
	Vdata4Vaddr3StSsMimgDmask           = FormatDefine({DA4, S0A3, S1A8, S2A4, MimgDmask}),
	// image_get_resinfo writes one consecutive destination VGPR for each
	// enabled MIMG component. Both the destination width and component mask
	// are carried by the instruction because the hardware permits every mask.
	VdataVaddrStDmask                   = FormatDefine({DA, S0, S1A8, MimgDmask}),
	// image_load has the same dynamic destination mask but carries up to three
	// integer image coordinates rather than the scalar LOD used by resinfo.
	VdataVaddr3StDmask                  = FormatDefine({DA, S0A3, S1A8, MimgDmask}),
	VdataVaddr4StDmask                  = FormatDefine({DA, S0A4, S1A8, MimgDmask}),
	Vdata1Vaddr2StVsrc2Dmask1           = FormatDefine({D, S0A2, S1A8, S2, Dmask1}),
	Vdata4VaddrSvSoffsIdxen             = FormatDefine({DA4, S0, S1A4, S2, Idxen}),
	// GLOBAL: a 64-bit VGPR address, or a 32-bit VGPR offset from a 64-bit SGPR base.
	VdataVaddr2Off                      = FormatDefine({DA, S0A2, Off}),
	VdataVaddrSaddr2                    = FormatDefine({DA, S0, S1A2}),
	// SCRATCH without SADDR: a 32-bit VGPR byte offset into the lane's private space.
	VdataVaddrOff                       = FormatDefine({DA, S0, Off}),
	// FLAT store: the 64-bit VGPR address (S0) and the data VGPR (S1).
	Vaddr2VdataOff                      = FormatDefine({S0A2, S1, Off}),
	Vdata4VaddrSvSoffsIdxenFloat4       = FormatDefine({DA4, S0, S1A4, S2, Idxen, Float4}),
	VdstGds                             = FormatDefine({D, Gds}),
	VaddrVdataOffset                    = FormatDefine({S0, S1}),
	// ds_write_b32 with GDS=1: the store addresses GDS through M0, not LDS.
	VaddrVdataOffsetGds                 = FormatDefine({S0, S1, Gds}),
	VaddrOffset                         = FormatDefine({S0}),
	// ds_*_addtid_b32: no ADDR field; S0 carries DATA0 for the write.
	VdataOffset                         = FormatDefine({S0, DsOff}),
	VdstOffset                          = FormatDefine({D, DsOff}),
	VdstVaddrOffset                     = FormatDefine({D, S0}),
	VdstVaddrVdataOffset                = FormatDefine({D, S0, S1}),
	// ds_read2_b32: vdst is a VGPR pair; offsets live in ds_offset (see field comment).
	Vdst2VaddrOffset01            = FormatDefine({DA2, S0}),
	// ds_write2_b32: S0 = ADDR, S1 = DATA0, S2 = DATA1; offsets live in ds_offset.
	VaddrVdata2Offset01           = FormatDefine({S0, S1, S2}),
	// ds_cmpst: one address, DATA (S1) and DATA2 (S2), and a single byte offset in
	// ds_offset. The DsOff token keeps these values distinct from the VOP3 and
	// write2 formats, which are matched by value in several places.
	VaddrVdata2Offset             = FormatDefine({S0, S1, S2, DsOff}),
	VdstVaddrVdata2Offset         = FormatDefine({D, S0, S1, S2, DsOff}),
	VdstSdst2Vsrc0Vsrc1           = FormatDefine({D, D2A2, S0, S1}),
	VdstSdst2Vsrc0Vsrc1Vsrc2      = FormatDefine({D, D2A2, S0, S1, S2}),
	VdstSdst2Vsrc0Vsrc1Ssrc2A2    = FormatDefine({D, D2A2, S0, S1, S2A2}),
	Vdst2Sdst2Vsrc0Vsrc1Vsrc2Pair = FormatDefine({DA2, D2A2, S0, S1, S2A2}),
	// v_*_b64 shifts: a 32-bit count in S0 and a 64-bit value in S1.
	Vdst2Vsrc0Vsrc1Pair           = FormatDefine({DA2, S0, S1A2}),
	VdstVsrc0Vsrc1Smask2          = FormatDefine({D, S0, S1, S2A2}),
	VdstVsrc0Vsrc1Vsrc2           = FormatDefine({D, S0, S1, S2}),
	VdstVsrcAttrChan              = FormatDefine({D, S0, Attr}),
	Vdata4BvhAddressSrsrc4        = FormatDefine({DA4, S0, S1A4}),
};

} // namespace ShaderInstructionFormat

struct ShaderInstructionTypeFormat
{
	ShaderInstructionType           type   = ShaderInstructionType::Unknown;
	ShaderInstructionFormat::Format format = ShaderInstructionFormat::Unknown;
};

enum class ShaderOperandType
{
	Unknown,
	LiteralConstant,
	IntegerInlineConstant,
	FloatInlineConstant,
	VccLo,
	VccHi,
	VccZ,
	ExecLo,
	ExecHi,
	ExecZ,
	Scc,
	Vgpr,
	Sgpr,
	M0,
	Null,
	// SRC_SHARED_BASE (235) or SRC_PRIVATE_BASE (237); register_id holds the code.
	MemoryAperture
};

union ShaderConstant
{
	int32_t  i;
	uint32_t u;
	float    f;
};

struct ShaderOperand
{
	ShaderOperandType type        = ShaderOperandType::Unknown;
	ShaderConstant    constant    = {0};
	int               register_id = 0;
	int               size        = 0;
	float             multiplier  = 1.0f;
	bool              absolute    = false;
	bool              negate      = false;
	bool              clamp       = false;
	// SDWA channel select (GCN/RDNA): 0-3 = BYTE_n, 4-5 = WORD_n, 6 = DWORD.
	// Applied as an extract when loading the operand for recompile: zero-extend,
	// or sign-extend when the SDWA SEXT bit of the source is set.
	uint8_t swizzle   = 6;
	bool    sdwa_sext = false;
	// DPP (data-parallel primitive) sources read a VGPR from another wave lane.
	// Keep its routing controls in the IR; they cannot be folded into a register.
	bool     dpp                = false;
	uint16_t dpp_ctrl           = 0;
	uint8_t  dpp_row_mask       = 0;
	uint8_t  dpp_bank_mask      = 0;
	bool     dpp_fetch_inactive = false;
	bool     dpp_bound_ctrl     = false;
	// DPP control-dword bits without an established lowering contract.
	uint32_t dpp_unmodeled_bits = 0;

	bool operator==(const ShaderOperand& other) const
	{
		return type == other.type && constant.u == other.constant.u && register_id == other.register_id && size == other.size &&
		       swizzle == other.swizzle && sdwa_sext == other.sdwa_sext && dpp == other.dpp && dpp_ctrl == other.dpp_ctrl && dpp_row_mask == other.dpp_row_mask &&
		       dpp_bank_mask == other.dpp_bank_mask && dpp_fetch_inactive == other.dpp_fetch_inactive &&
		       dpp_bound_ctrl == other.dpp_bound_ctrl && dpp_unmodeled_bits == other.dpp_unmodeled_bits;
	}
};

struct ShaderInstruction
{
	uint32_t                        pc     = 0;
	ShaderInstructionType           type   = ShaderInstructionType::Unknown;
	ShaderInstructionFormat::Format format = ShaderInstructionFormat::Unknown;
	// Keep the original SOPP opcode when several encodings share one IR type.
	uint8_t                         sopp_opcode = 0xffu;
	// First raw encoding word, so unsupported placeholders remain identifiable.
	uint32_t raw_word = 0;
	ShaderOperand                   src[4];
	int                             src_num = 0;
	// EXP control bits: VM, DONE, COMPR. Unknown for other instruction families.
	uint8_t                         exp_control = 0xffu;
	ShaderOperand                   dst;
	ShaderOperand                   dst2;
	// Preserve VOP3 source-selection controls for exact backend admission.
	uint8_t vop3_op_sel = 0;
	uint8_t vop3_omod   = 0;
	// VOP3P uses three additional precision/select bits instead of OMOD.
	// The sentinel distinguishes instructions decoded from other families.
	uint8_t vop3p_op_sel_hi = 0xffu;
	// SDWA destination/sign controls are not fully represented by operands.
	bool vop_sdwa = false;
	// Raw SDWA control dword (the encoding's second word) so admission can
	// verify every select/sext/neg/abs/dst field and the reserved bits exactly.
	uint32_t vop_sdwa_ctrl = 0;
	// Encoded MIMG NSA address slots in order, including VADDR as address 0.
	// Empty for the normal sequential encoding; trailing slots may be unused by
	// the selected opcode and resource dimension.
	ShaderOperand mimg_address[13];
	int           mimg_address_num = 0;
	// MIMG component mask. For image_get_resinfo it maps result components to
	// consecutive destination VGPRs.
	uint8_t mimg_dmask = 0;
	// MIMG D16: each data VGPR packs two 16-bit components, low half first.
	bool mimg_d16 = false;
	// MIMG DIM field. It defines the instruction's coordinate contract and is
	// independent from the set of descriptors bound by the pipeline.
	uint8_t mimg_dimension = 0;
	// IMAGE_LOAD_MIP fetches the resource-view level carried after the coordinates.
	bool mimg_explicit_lod = false;
	// The _O variants carry 6-bit signed texel offsets (x in bits 5:0, y in bits
	// 13:8) in the first address VGPR, before the coordinates.
	bool mimg_offset = false;
	// Image atomics replace VDATA with the pre-operation value only for GLC=1.
	bool mimg_return_old_value = false;
	// GLC=1 on an image load or store: a globally coherent access, whose reads miss the L0 cache (RDNA2 8.1.10).
	bool mimg_coherent = false;
	// SMEM: signed immediate offset added to SGPR soffset when both are present
	// (addr = sbase + soffset + imm). Zero when offset is fully represented in src[1].
	int32_t smem_imm_offset = 0;
	// FLAT/GLOBAL: signed byte offset added to the 64-bit address.
	int16_t flat_offset = 0;
	// Preserve cache-control bits for exact SMEM admission. Unknown is fail-closed.
	uint8_t smem_flags = 0xffu; // bit 0: GLC; bit 1: DLC; bit 7: undefined encoding bits set
	// MUBUF/MTBUF byte-address controls. The instruction's 12-bit immediate is
	// deliberately separate from src[2] (S_OFFSET): Gen5 swizzle applies to
	// index * stride + (imm + V_OFFSET), and adds S_OFFSET afterwards.
	uint16_t buffer_imm_offset = 0;
	bool     buffer_idxen      = false;
	bool     buffer_offen      = false;
	// MUBUF atomics replace VDATA with the pre-operation value only when GLC
	// requests that result.
	bool buffer_return_old_value = false;
	// Preserve MUBUF/MTBUF controls for exact admission. Unknown is fail-closed.
	// Bit 7 also rejects legacy ADDR64, whose bit 15 must not become Gen5 DLC.
	uint8_t buffer_flags = 0xffu; // bit 0: LDS; bit 1: SLC; bit 2: TFE; bit 3: DLC; bit 7: reserved/unmodeled encoding
	// MTBUF memory format is independent of the opcode's result component count.
	// Gen5 uses a unified 7-bit format; legacy packs NFMT:DFMT in the same bits.
	uint8_t mtbuf_format         = 0xffu;
	uint8_t mtbuf_components     = 0;
	bool    mtbuf_format_is_gen5 = false;
	// DS addressing:
	// - DsAddU32: byte offset added to the byte address in src[0].
	// - DsWriteB32: byte offset added to the byte address in src[0].
	// - DsReadB32: byte offset added to the byte address in src[0].
	// - DsRead2B32: packed as (offset1 << 8) | offset0; each offset is dword-scaled
	//   while src[0] remains a byte address (addr_i = vaddr + offset_i * 4).
	// - DsWrite2B64: the same packing, each offset qword-scaled (addr_i = vaddr + offset_i * 8).
	// - DsRead2B64: the same packing and qword scaling, into four destination dwords.
	uint16_t ds_offset = 0;
	// Retain exact DS encoding for admission: legacy aliases and ignored
	// controls must not become evidence that a different operation is supported.
	uint32_t ds_encoding_control   = 0;
	uint32_t ds_encoding_registers = 0;
	// EXP channel enable mask. Compressed exports map bits 0..1 to the two
	// halves of src0 and bits 2..3 to src1.
	uint8_t exp_enable_mask = 0x0f;
};

class ShaderLabel
{
public:
	ShaderLabel(uint32_t dst, uint32_t src): m_dst(dst), m_src(src) {}
	explicit ShaderLabel(const ShaderInstruction& inst): m_dst(inst.pc + 4 + inst.src[0].constant.i), m_src(inst.pc) {}
	~ShaderLabel() = default;
	KYTY_CLASS_DEFAULT_COPY(ShaderLabel);

	[[nodiscard]] uint32_t GetDst() const { return m_dst; }
	[[nodiscard]] uint32_t GetSrc() const { return m_src; }

	[[nodiscard]] String8 ToString() const { return String8::FromPrintf("label_%04" PRIx32 "_%04" PRIx32, m_dst, m_src); }

	void Disable()
	{
		m_dst = 0;
		m_src = 0;
	}

	[[nodiscard]] bool IsDisabled() const { return m_dst == 0 && m_src == 0; }

private:
	uint32_t m_dst;
	uint32_t m_src;
};

struct ShaderDebugPrintf
{
	enum class Type
	{
		Uint,
		Int,
		Float
	};
	uint32_t              pc = 0;
	String                format;
	Vector<Type>          types;
	Vector<ShaderOperand> args;
};

struct ShaderControlFlowBlock
{
	uint32_t          pc         = 0;
	bool              is_discard = false;
	bool              is_valid   = false;
	ShaderInstruction last;
};

enum class ShaderGuestSourceSnapshotStatus: uint8_t
{
	Unavailable,
	Captured,
	Truncated,
	UnsupportedContinuation,
};

class ShaderCode
{
public:
	ShaderCode() { m_instructions.Expand(128); };
	virtual ~ShaderCode() = default;
	KYTY_CLASS_DEFAULT_COPY(ShaderCode);

	[[nodiscard]] const Vector<ShaderInstruction>& GetInstructions() const { return m_instructions; }
	Vector<ShaderInstruction>&                     GetInstructions() { return m_instructions; }
	[[nodiscard]] const Vector<ShaderLabel>&       GetLabels() const { return m_labels; }
	Vector<ShaderLabel>&                           GetLabels() { return m_labels; }
	[[nodiscard]] const Vector<ShaderLabel>&       GetIndirectLabels() const { return m_indirect_labels; }
	Vector<ShaderLabel>&                           GetIndirectLabels() { return m_indirect_labels; }
	[[nodiscard]] const Vector<ShaderDebugPrintf>& GetDebugPrintfs() const { return m_debug_printfs; }
	Vector<ShaderDebugPrintf>&                     GetDebugPrintfs() { return m_debug_printfs; }

	[[nodiscard]] String8 DbgDump() const;

	static String8 DbgInstructionToStr(const ShaderInstruction& inst);

	[[nodiscard]] ShaderType GetType() const { return m_type; }
	void                     SetType(ShaderType type) { this->m_type = type; }

	// Pixel spill admission needs the launch allocation, not only the instruction bytes.
	void SetPixelLdsAllocation(uint32_t extra_dwords, int parameter_sgpr)
	{
		m_pixel_extra_lds_dwords = extra_dwords;
		m_pixel_parameter_sgpr   = parameter_sgpr;
	}
	[[nodiscard]] uint32_t GetPixelExtraLdsDwords() const { return m_pixel_extra_lds_dwords; }
	[[nodiscard]] int      GetPixelParameterSgpr() const { return m_pixel_parameter_sgpr; }

	[[nodiscard]] bool HasAnyOf(std::initializer_list<ShaderInstructionType> types) const
	{
		return std::any_of(types.begin(), types.end(), [this](auto type)
		                   { return m_instructions.Contains(type, [](auto inst, auto type) { return inst.type == type; }); });
	}

	[[nodiscard]] bool     IsVsEmbedded() const { return m_vs_embedded; }
	void                   SetVsEmbedded(bool embedded) { this->m_vs_embedded = embedded; }
	[[nodiscard]] uint32_t GetVsEmbeddedId() const { return m_vs_embedded_id; }
	void                   SetVsEmbeddedId(uint32_t embedded_id) { m_vs_embedded_id = embedded_id; }
	// The program holds only while the guest runs it as wave32, so a compare or carry-out writes the low SGPR of the pair
	// it names: set for a compute program analyzed at guest width 32 and by a lowered wave32 mask idiom
	// (ShaderLowerWaterfallMoves).
	[[nodiscard]] bool     UsesWave32Masks() const { return m_wave32_masks; }
	void                   SetWave32Masks() { m_wave32_masks = true; }
	[[nodiscard]] bool     IsPsEmbedded() const { return m_ps_embedded; }
	void                   SetPsEmbedded(bool embedded) { this->m_ps_embedded = embedded; }
	[[nodiscard]] uint32_t GetPsEmbeddedId() const { return m_ps_embedded_id; }
	void                   SetPsEmbeddedId(uint32_t embedded_id) { m_ps_embedded_id = embedded_id; }

	//[[nodiscard]] bool                      IsDiscardBlock(uint32_t pc) const;
	//[[nodiscard]] bool                      IsDiscardInstruction(uint32_t index) const;
	//[[nodiscard]] Vector<ShaderInstruction> GetDiscardBlock(uint32_t pc) const;
	[[nodiscard]] ShaderControlFlowBlock    ReadBlock(uint32_t pc) const;
	[[nodiscard]] Vector<ShaderInstruction> ReadIntructions(const ShaderControlFlowBlock& block) const;

	[[nodiscard]] uint32_t GetCrc32() const { return m_crc32; }
	void                   SetCrc32(uint32_t c) { this->m_crc32 = c; }
	[[nodiscard]] uint32_t GetHash0() const { return m_hash0; }
	void                   SetHash0(uint32_t h) { this->m_hash0 = h; }
	// First PC of an appended continuation; earlier PCs are offsets from the
	// program's own base address.
	[[nodiscard]] uint32_t GetContinuationPc() const { return m_continuation_pc; }
	void                   SetContinuationPc(uint32_t pc) { m_continuation_pc = pc; }
	[[nodiscard]] const std::shared_ptr<const std::vector<uint32_t>>& GetGuestSourceSnapshot() const
	{
		return m_guest_source_snapshot;
	}
	[[nodiscard]] ShaderGuestSourceSnapshotStatus GetGuestSourceSnapshotStatus() const { return m_guest_source_snapshot_status; }
	void SetGuestSourceSnapshot(std::shared_ptr<const std::vector<uint32_t>> snapshot)
	{
		m_guest_source_snapshot = snapshot;
		m_guest_source_snapshot_status = snapshot != nullptr ? ShaderGuestSourceSnapshotStatus::Captured :
		                                                       ShaderGuestSourceSnapshotStatus::Unavailable;
	}
	void SetGuestSourceSnapshotStatus(ShaderGuestSourceSnapshotStatus status)
	{
		m_guest_source_snapshot.reset();
		m_guest_source_snapshot_status = status;
	}

private:
	uint32_t                  m_continuation_pc = UINT32_MAX;
	uint32_t                  m_hash0 = 0;
	uint32_t                  m_crc32 = 0;
	Vector<ShaderInstruction> m_instructions;
	Vector<ShaderLabel>       m_labels;
	Vector<ShaderLabel>       m_indirect_labels;
	ShaderType                m_type = ShaderType::Unknown;
	uint32_t                  m_pixel_extra_lds_dwords = 0;
	int                       m_pixel_parameter_sgpr = -1;
	Vector<ShaderDebugPrintf> m_debug_printfs;
	std::shared_ptr<const std::vector<uint32_t>> m_guest_source_snapshot;
	ShaderGuestSourceSnapshotStatus             m_guest_source_snapshot_status = ShaderGuestSourceSnapshotStatus::Unavailable;
	uint32_t                  m_vs_embedded_id = 0;
	uint32_t                  m_ps_embedded_id = 0;
	bool                      m_vs_embedded    = false;
	bool                      m_ps_embedded    = false;
	bool                      m_wave32_masks   = false;
};

// Returns true when a scalar VCC branch can be evaluated once per invocation
// without a subgroup-wide vote.  The proof is intentionally conservative: only
// scalar/constant compare operands are accepted, and any EXEC/VCC mutation
// between the compare and branch invalidates it.
[[nodiscard]] bool ShaderVccBranchIsWaveUniform(const ShaderCode& code, uint32_t instruction_index);
[[nodiscard]] bool ShaderReadfirstlaneCanUseUniformCopy(const ShaderCode& code, uint32_t instruction_index);

struct ShaderId
{
	uint32_t         hash0 = 0;
	uint32_t         crc32 = 0;
	Vector<uint32_t> ids;

	bool operator==(const ShaderId& other) const
	{
		// Pipeline lookups compare long id vectors on every draw; memcmp vectorizes, the element loop does not.
		return hash0 == other.hash0 && crc32 == other.crc32 && ids.Size() == other.ids.Size() &&
		       (ids.Size() == 0 || std::memcmp(ids.GetDataConst(), other.ids.GetDataConst(), ids.Size() * sizeof(uint32_t)) == 0);
	}
	bool operator!=(const ShaderId& other) const { return !(*this == other); }
};

constexpr uint32_t DstSel(uint32_t x, uint32_t y = 0, uint32_t z = 0, uint32_t w = 0)
{
	return x | (y << 3u) | (z << 6u) | (w << 9u);
}

// Gen5 vertex attribute control word, decoded the way guest fetch code does:
// bits 0..4 V# slot, 5..6 component count - 1, 7..13 buffer data format
// (0 keeps the V# format and DST_SEL), 14..25 byte offset, 26 instance index.
struct ShaderGen5VertexAttrib
{
	uint32_t slot       = 0;
	uint32_t components = 0;
	uint8_t  format     = 0;
	uint32_t offset     = 0;
	bool     instance   = false;
};

constexpr ShaderGen5VertexAttrib ShaderDecodeGen5VertexAttrib(uint32_t word)
{
	ShaderGen5VertexAttrib attrib;
	attrib.slot       = word & 0x1fu;
	attrib.components = ((word >> 5u) & 0x3u) + 1u;
	attrib.format     = static_cast<uint8_t>((word >> 7u) & 0x7fu);
	attrib.offset     = (word >> 14u) & 0xfffu;
	attrib.instance   = ((word >> 26u) & 0x1u) != 0;
	return attrib;
}

// DST_SEL the guest writes for a format override: present components are
// identity, missing Y/Z read 0 and missing W reads 1.
constexpr uint32_t ShaderGen5VertexAttribDstSel(uint32_t components)
{
	switch (components)
	{
		case 1: return DstSel(4, 0, 0, 1);
		case 2: return DstSel(4, 5, 0, 1);
		case 3: return DstSel(4, 5, 6, 1);
		default: return DstSel(4, 5, 6, 7);
	}
}

bool     ShaderIsGen5FourComponent32BitBufferFormat(uint8_t format);
bool     ShaderIsGen5SingleComponent32BitBufferFormat(uint8_t format);
bool     ShaderIsNullMrtDoneFormat(ShaderInstructionFormat::Format format);

// Opt-in evidence dump of a guest program a refusal is about: the decoded listing (<kind>_<id>.txt) and the raw
// bytes (<kind>_<id>.bin) through the bounded exclusive process writer. `dump_dir` is the operator's directory
// (null or empty disables). Returns the per-file outcome for the fatal message, which Silent logging would hide.
[[nodiscard]] std::string ShaderDumpGuestProgram(const char* dump_dir, const char* kind, uint64_t id, uint64_t program_addr,
                                                 const ShaderCode& code);
uint32_t ShaderColorExportSourceComponent(uint32_t channel_order, uint32_t output_component);
// Bytes per element for Gen5 sampled formats; compressed formats use block elements (0 if unknown).
uint32_t ShaderGen5TextureBytesPerElement(uint32_t format);

enum class ShaderVertexPosition1Usage : uint32_t
{
	Unknown,
	RenderTargetLayer,
	ClipDistance0,
	ClipDistances4,
};

[[nodiscard]] ShaderVertexPosition1Usage ShaderDecodeVertexPosition1Usage(uint32_t position_format, uint32_t output_control,
                                                                         bool next_gen);
// True when one texture element represents a 4x4 compressed texel block.
bool ShaderGen5TextureIsBlockCompressed(uint32_t format);
// Linear Gen5 texture row pitch in texels: 256-byte aligned rows (GFX linear surface rule).
uint32_t ShaderGen5LinearTexturePitch(uint32_t width, uint32_t format);
// Resolve sample row pitch for Gen5 linear (tile 0): max(width, descriptor pitch), then 256-byte align.
uint32_t ShaderGen5ResolveLinearPitch(uint32_t width, uint32_t format, uint8_t type, uint32_t word4);
// Only layered image types use the descriptor's array-addressing fields.
// Color3D has a separate volume layout and must not be validated as an array.
constexpr bool ShaderGen5TextureTypeUsesArrayAddressing(uint8_t type)
{
	// 12 = 1D array; 13 = 2D array; 11 = cube (six faces addressed like layers).
	return type == 12u || type == 13u || type == 11u;
}

// T# types that the sampled and storage image path can bind (8 = 1D through 13 = 2D array).
constexpr bool ShaderGen5TextureTypeIsImage(uint8_t type)
{
	return type == 8u || type == 9u || type == 10u || type == 11u || type == 12u || type == 13u;
}

// Sampled-image descriptor arrays have a static SPIR-V view type. Classify
// the descriptor once so shader emission and descriptor binding select the
// same typed array.
enum class ShaderGen5SampledTextureShape : uint8_t
{
	TwoDimensional,
	TwoDimensionalArray,
	ThreeDimensional,
};

constexpr ShaderGen5SampledTextureShape ShaderGen5SampledTextureShapeForType(uint8_t type)
{
	if (type == 10u)
	{
		return ShaderGen5SampledTextureShape::ThreeDimensional;
	}
	if (ShaderGen5TextureTypeUsesArrayAddressing(type))
	{
		return ShaderGen5SampledTextureShape::TwoDimensionalArray;
	}
	return ShaderGen5SampledTextureShape::TwoDimensional;
}

[[nodiscard]] bool ShaderGen5SampledTextureShapeForMimgDimension(uint8_t dimension,
                                                                 ShaderGen5SampledTextureShape* shape);

// MIMG DIM selects the address layout the instruction supplies; the T# type selects the
// addressing the texture unit performs. A volume DIM therefore cannot turn a resource
// whose type is not 3D into a volume, and no other DIM can turn a volume into a flat
// resource: the descriptor keeps the shape of its own type. (The other
// instruction-derived shapes stay: an array resource read as a plain 2D slice, for
// example, is a usage the renderer resolves per instruction.)
constexpr bool ShaderGen5InstructionShapeAppliesToType(uint8_t type, ShaderGen5SampledTextureShape shape)
{
	return (shape == ShaderGen5SampledTextureShape::ThreeDimensional) == (type == 10u);
}

constexpr uint8_t ShaderGen5HostSampledTextureType(uint8_t guest_type, ShaderGen5SampledTextureShape shape)
{
	switch (shape)
	{
		case ShaderGen5SampledTextureShape::TwoDimensional: return guest_type == 8u ? 8u : 9u;
		case ShaderGen5SampledTextureShape::TwoDimensionalArray: return 13u;
		case ShaderGen5SampledTextureShape::ThreeDimensional: return 10u;
	}
	return guest_type;
}

enum class ShaderSampledImageViewKind : uint8_t
{
	Missing,
	Color2D,
	Color2DArray,
	Color3D,
	Depth2D,
	Depth2DArray,
};

struct ShaderSampledImageViewDecision
{
	bool                       compatible = false;
	ShaderSampledImageViewKind view       = ShaderSampledImageViewKind::Missing;
};

[[nodiscard]] ShaderSampledImageViewDecision ResolveDepthReferenceImageView(State::ImageSampleOperation operation,
                                                                            ShaderGen5SampledTextureShape shape,
                                                                            bool floating_point,
                                                                            ShaderSampledImageViewKind resolved_view);

inline uint8_t GetDstSel(uint32_t swizzle, uint32_t channel)
{
	return (swizzle >> (channel * 3u)) & 0x7u;
}

// Formatted image stores put shader component i in memory channel DST_SEL[i]; a
// component that selects a constant is not stored. Storage views keep identity
// components and, for formats with a red/blue-exchanged host format, BGRA selects
// that view; the image-store emitter applies any other selection of distinct
// channels that covers the view: all four, or red alone on a single-channel view.
inline bool ShaderStorageImageSwizzleInShader(uint32_t swizzle, bool red_blue_view, bool single_channel)
{
	uint32_t channels  = 0;
	bool     constants = false;
	for (uint32_t component = 0; component < 4; component++)
	{
		const uint32_t select = GetDstSel(swizzle, component);
		if (select == 0u || select == 1u)
		{
			constants = true;
			continue;
		}
		if (select < 4u || (channels & (1u << (select - 4u))) != 0u)
		{
			return false;
		}
		channels |= 1u << (select - 4u);
	}
	if (constants && !(single_channel && channels == 1u))
	{
		return false;
	}
	return swizzle != DstSel(4, 5, 6, 7) && !(red_blue_view && swizzle == DstSel(6, 5, 4, 7));
}

struct ShaderBufferResource
{
	uint32_t fields[4] = {0};

	void UpdateAddress44(uint64_t gpu_addr)
	{
		auto lo   = static_cast<uint32_t>(gpu_addr & 0xffffffffu);
		auto hi   = static_cast<uint32_t>(gpu_addr >> 32u);
		fields[0] = lo;
		fields[1] = (fields[1] & 0xfffff000u) | (hi & 0x00000fffu);
	}

	void UpdateAddress48(uint64_t gpu_addr)
	{
		auto lo   = static_cast<uint32_t>(gpu_addr & 0xffffffffu);
		auto hi   = static_cast<uint32_t>(gpu_addr >> 32u);
		fields[0] = lo;
		fields[1] = (fields[1] & 0xffff0000u) | (hi & 0x0000ffffu);
	}

	[[nodiscard]] uint16_t Stride() const { return (fields[1] >> 16u) & 0x3FFFu; }
	[[nodiscard]] bool     SwizzleEnabled() const { return ((fields[1] >> 31u) & 0x1u) == 1; }
	[[nodiscard]] uint32_t NumRecords() const { return fields[2]; }
	[[nodiscard]] uint8_t  DstSelX() const { return (fields[3] >> 0u) & 0x7u; }
	[[nodiscard]] uint8_t  DstSelY() const { return (fields[3] >> 3u) & 0x7u; }
	[[nodiscard]] uint8_t  DstSelZ() const { return (fields[3] >> 6u) & 0x7u; }
	[[nodiscard]] uint8_t  DstSelW() const { return (fields[3] >> 9u) & 0x7u; }
	[[nodiscard]] uint32_t DstSelXY() const { return (fields[3] >> 0u) & 0x3Fu; }
	[[nodiscard]] uint32_t DstSelXYZ() const { return (fields[3] >> 0u) & 0x1FFu; }
	[[nodiscard]] uint32_t DstSelXYZW() const { return (fields[3] >> 0u) & 0xFFFu; }
	[[nodiscard]] uint8_t  IndexStride() const { return (fields[3] >> 21u) & 0x3u; }
	[[nodiscard]] bool     AddTid() const { return ((fields[3] >> 23u) & 0x1u) == 1; }

	[[nodiscard]] uint64_t Base48() const { return (fields[0] | (static_cast<uint64_t>(fields[1]) << 32u)) & 0xFFFFFFFFFFFFu; }
	[[nodiscard]] uint8_t  Format() const { return (fields[3] >> 12u) & 0x7Fu; }
	[[nodiscard]] uint8_t  OutOfBounds() const { return (fields[3] >> 28u) & 0x3u; }

	[[nodiscard]] uint64_t Base44() const { return (fields[0] | (static_cast<uint64_t>(fields[1]) << 32u)) & 0x0FFFFFFFFFFFu; }
	[[nodiscard]] uint8_t  Nfmt() const { return (fields[3] >> 12u) & 0x7u; }
	[[nodiscard]] uint8_t  Dfmt() const { return (fields[3] >> 15u) & 0xFu; }
	[[nodiscard]] uint8_t  MemoryType() const
	{
		return ((fields[1] >> 7u) & 0x60u) | ((fields[3] >> 25u) & 0x1cu) | ((fields[1] >> 14u) & 0x3u);
	}
};

struct ShaderTextureResource
{
	uint32_t fields[8] = {0};

	void UpdateAddress38(uint64_t gpu_addr)
	{
		auto lo   = static_cast<uint32_t>(gpu_addr & 0xffffffffu);
		auto hi   = static_cast<uint32_t>(gpu_addr >> 32u);
		fields[0] = lo;
		fields[1] = (fields[1] & 0xffffffc0u) | (hi & 0x0000003fu);
	}

	void UpdateAddress40(uint64_t gpu_addr)
	{
		auto lo   = static_cast<uint32_t>(gpu_addr & 0xffffffffu);
		auto hi   = static_cast<uint32_t>(gpu_addr >> 32u);
		fields[0] = lo;
		fields[1] = (fields[1] & 0xffffff00u) | (hi & 0x000000ffu);
	}

	[[nodiscard]] uint16_t MinLod() const { return (fields[1] >> 8u) & 0xFFFu; }
	[[nodiscard]] uint8_t  DstSelX() const { return (fields[3] >> 0u) & 0x7u; }
	[[nodiscard]] uint8_t  DstSelY() const { return (fields[3] >> 3u) & 0x7u; }
	[[nodiscard]] uint8_t  DstSelZ() const { return (fields[3] >> 6u) & 0x7u; }
	[[nodiscard]] uint8_t  DstSelW() const { return (fields[3] >> 9u) & 0x7u; }
	[[nodiscard]] uint32_t DstSelXY() const { return (fields[3] >> 0u) & 0x3Fu; }
	[[nodiscard]] uint32_t DstSelXYZ() const { return (fields[3] >> 0u) & 0x1FFu; }
	[[nodiscard]] uint32_t DstSelXYZW() const { return (fields[3] >> 0u) & 0xFFFu; }
	[[nodiscard]] uint8_t  BaseLevel() const { return (fields[3] >> 12u) & 0xFu; }
	[[nodiscard]] uint8_t  LastLevel() const { return (fields[3] >> 16u) & 0xFu; }
	[[nodiscard]] uint8_t  TileMode() const { return (fields[3] >> 20u) & 0x1Fu; }
	[[nodiscard]] uint8_t  Type() const { return (fields[3] >> 28u) & 0xFu; }
	[[nodiscard]] uint16_t Depth() const { return (fields[4] >> 0u) & 0x1FFFu; }

	[[nodiscard]] uint64_t Base40() const { return ((fields[0] | (static_cast<uint64_t>(fields[1]) << 32u)) & 0xFFFFFFFFFFu) << 8u; }
	[[nodiscard]] uint16_t Format() const { return (fields[1] >> 20u) & 0x1FFu; }
	// RDNA2 SQ_IMG_RSRC: WIDTH is 16 bits split across word1[31:30] and word2[13:0].
	[[nodiscard]] uint16_t Width5() const { return ((fields[1] >> 30u) & 0x3u) | (((fields[2] >> 0u) & 0x3FFFu) << 2u); }
	// HEIGHT is word2[29:14] (16 bits).
	[[nodiscard]] uint16_t Height5() const { return (fields[2] >> 14u) & 0xFFFFu; }
	// 256-bit 1D/2D/2D-MSAA: word4[13:0] = pitch-1. Zero word4 => 128-bit resource, pitch = width.
	[[nodiscard]] uint32_t Pitch5(uint32_t width) const
	{
		const uint8_t  type  = Type();
		const uint32_t word4 = fields[4];
		if ((type == 8u || type == 9u || type == 14u) && word4 != 0u)
		{
			return (word4 & 0x3FFFu) + 1u;
		}
		return width;
	}
	[[nodiscard]] uint8_t  BCSwizzle() const { return (fields[3] >> 25u) & 0x7u; }
	[[nodiscard]] uint16_t BaseArray5() const { return (fields[4] >> 16u) & 0x1FFFu; }
	[[nodiscard]] uint8_t  ArrayPitch() const { return (fields[5] >> 0u) & 0xFu; }
	[[nodiscard]] uint8_t  MaxMip() const { return (fields[5] >> 4u) & 0xFu; }
	[[nodiscard]] uint16_t MinLodWarn5() const { return (fields[5] >> 8u) & 0xFFFu; }
	[[nodiscard]] uint8_t  PerfMod5() const { return (fields[5] >> 20u) & 0x7u; }
	[[nodiscard]] bool     CornerSample() const { return ((fields[5] >> 23u) & 0x1u) == 1; }
	[[nodiscard]] bool     MipStatsCntEn() const { return ((fields[5] >> 25u) & 0x1u) == 1; }
	[[nodiscard]] bool     PrtDefColor() const { return ((fields[5] >> 26u) & 0x1u) == 1; }
	[[nodiscard]] uint8_t  MipStatsCntId() const { return (fields[6] >> 0u) & 0xFFu; }
	[[nodiscard]] bool     MsaaDepth() const { return ((fields[6] >> 10u) & 0x1u) == 1; }
	[[nodiscard]] uint8_t  MaxUncompBlkSize() const { return (fields[6] >> 15u) & 0x3u; }
	[[nodiscard]] uint8_t  MaxCompBlkSize() const { return (fields[6] >> 17u) & 0x3u; }
	[[nodiscard]] bool     MetaPipeAligned() const { return ((fields[6] >> 19u) & 0x1u) == 1; }
	[[nodiscard]] bool     WriteCompress() const { return ((fields[6] >> 20u) & 0x1u) == 1; }
	[[nodiscard]] bool     MetaCompress() const { return ((fields[6] >> 21u) & 0x1u) == 1; }
	[[nodiscard]] bool     DccAlphaPos() const { return ((fields[6] >> 22u) & 0x1u) == 1; }
	[[nodiscard]] bool     DccColorTransf() const { return ((fields[6] >> 23u) & 0x1u) == 1; }
	[[nodiscard]] uint64_t MetaAddr() const { return ((fields[6] >> 24u) & 0xFFu) | (static_cast<uint64_t>(fields[7]) << 8u); }

	[[nodiscard]] uint64_t Base38() const { return ((fields[0] | (static_cast<uint64_t>(fields[1]) << 32u)) & 0x3FFFFFFFFFu) << 8u; }
	[[nodiscard]] uint8_t  Dfmt() const { return (fields[1] >> 20u) & 0x3Fu; }
	[[nodiscard]] uint8_t  Nfmt() const { return (fields[1] >> 26u) & 0xFu; }
	[[nodiscard]] uint16_t Width4() const { return (fields[2] >> 0u) & 0x3FFFu; }
	[[nodiscard]] uint16_t Height4() const { return (fields[2] >> 14u) & 0x3FFFu; }
	[[nodiscard]] uint8_t  PerfMod() const { return (fields[2] >> 28u) & 0x7u; }
	[[nodiscard]] bool     Interlaced() const { return ((fields[2] >> 31u) & 0x1u) == 1; }
	[[nodiscard]] bool     Pow2Pad() const { return ((fields[3] >> 25u) & 0x1u) == 1; }
	[[nodiscard]] uint16_t Pitch() const { return (fields[4] >> 13u) & 0x3FFFu; }
	[[nodiscard]] uint16_t BaseArray() const { return (fields[5] >> 0u) & 0x1FFFu; }
	[[nodiscard]] uint16_t LastArray() const { return (fields[5] >> 13u) & 0x1FFFu; }
	[[nodiscard]] uint16_t MinLodWarn() const { return (fields[6] >> 0u) & 0xFFFu; }
	[[nodiscard]] bool     LodHdwCntEn() const { return ((fields[6] >> 20u) & 0x1u) == 1; }
	[[nodiscard]] uint8_t  CounterBankId() const { return (fields[6] >> 12u) & 0xFFu; }
	[[nodiscard]] uint8_t  MemoryType() const
	{
		return ((fields[1] >> 6u) & 0x3u) | ((fields[1] >> 30u) << 2u) | ((fields[3] & 0x04000000u) == 0 ? 0x60u : 0x10u);
	}
};

// ShaderStorageImageSwizzleInShader for a bound T#, with the red/blue view decided by its storage format.
[[nodiscard]] bool ShaderStorageTextureSwizzleInShader(const ShaderTextureResource& texture);

// A comparison sample of a Gen5 color surface compares its first channel in the
// shader: Vulkan depth-reference sampling requires a depth view.
[[nodiscard]] State::ImageSampleOperation ShaderTextureSampleOperation(const ShaderTextureResource& texture,
                                                                       State::ImageSampleOperation operation);

// A Gen5 sampled descriptor may carry a metadata address even when compression
// is disabled. Such an address is inert for the uncompressed sampling path;
// only descriptors with compression metadata flags require DCC handling.
[[nodiscard]] bool ShaderGen5SampledTextureMetadataRequiresDcc(const ShaderTextureResource& resource);

struct ShaderSamplerResource
{
	uint32_t fields[4] = {0};

	void UpdateIndex(uint32_t index) { fields[0] = index; }

	[[nodiscard]] uint8_t  ClampX() const { return (fields[0] >> 0u) & 0x7u; }
	[[nodiscard]] uint8_t  ClampY() const { return (fields[0] >> 3u) & 0x7u; }
	[[nodiscard]] uint8_t  ClampZ() const { return (fields[0] >> 6u) & 0x7u; }
	[[nodiscard]] uint8_t  MaxAnisoRatio() const { return (fields[0] >> 9u) & 0x7u; }
	[[nodiscard]] uint8_t  DepthCompareFunc() const { return (fields[0] >> 12u) & 0x7u; }
	[[nodiscard]] bool     ForceUnormCoords() const { return ((fields[0] >> 15u) & 0x1u) == 1; }
	[[nodiscard]] uint8_t  AnisoThreshold() const { return (fields[0] >> 16u) & 0x7u; }
	[[nodiscard]] bool     ForceDegamma() const { return ((fields[0] >> 20u) & 0x1u) == 1; }
	[[nodiscard]] uint8_t  AnisoBias() const { return (fields[0] >> 21u) & 0x3Fu; }
	[[nodiscard]] bool     TruncCoord() const { return ((fields[0] >> 27u) & 0x1u) == 1; }
	[[nodiscard]] bool     DisableCubeWrap() const { return ((fields[0] >> 28u) & 0x1u) == 1; }
	[[nodiscard]] uint8_t  FilterMode() const { return (fields[0] >> 29u) & 0x3u; }
	[[nodiscard]] uint16_t MinLod() const { return (fields[1] >> 0u) & 0xFFFu; }
	[[nodiscard]] uint16_t MaxLod() const { return (fields[1] >> 12u) & 0xFFFu; }
	[[nodiscard]] uint8_t  PerfMip() const { return (fields[1] >> 24u) & 0xFu; }
	[[nodiscard]] uint8_t  PerfZ() const { return (fields[1] >> 28u) & 0xFu; }
	[[nodiscard]] uint16_t LodBias() const { return (fields[2] >> 0u) & 0x3FFFu; }
	[[nodiscard]] uint8_t  LodBiasSec() const { return (fields[2] >> 14u) & 0x3Fu; }
	[[nodiscard]] uint8_t  XyMagFilter() const { return (fields[2] >> 20u) & 0x3u; }
	[[nodiscard]] uint8_t  XyMinFilter() const { return (fields[2] >> 22u) & 0x3u; }
	[[nodiscard]] uint8_t  ZFilter() const { return (fields[2] >> 24u) & 0x3u; }
	[[nodiscard]] uint8_t  MipFilter() const { return (fields[2] >> 26u) & 0x3u; }
	[[nodiscard]] uint16_t BorderColorPtr() const { return (fields[3] >> 0u) & 0xFFFu; }
	[[nodiscard]] uint8_t  BorderColorType() const { return (fields[3] >> 30u) & 0x3u; }

	[[nodiscard]] bool SkipDegamma() const { return ((fields[0] >> 31u) & 0x1u) == 1; }
	[[nodiscard]] bool PointPreclamp() const { return ((fields[3] >> 28u) & 0x1u) == 1; }
	[[nodiscard]] bool AnisoOverride() const { return ((fields[3] >> 28u) & 0x1u) == 1; }
	[[nodiscard]] bool BlendZeroPrt() const { return ((fields[3] >> 28u) & 0x1u) == 1; }

	[[nodiscard]] bool McCoordTrunc() const { return ((fields[0] >> 19u) & 0x1u) == 1; }
};

struct ShaderGdsResource
{
	uint32_t field = 0;

	[[nodiscard]] uint16_t Base() const { return (field >> 16u) & 0xFFFFu; }
	[[nodiscard]] uint16_t Size() const { return field & 0xFFFFu; }
};

struct ShaderDirectSgprResource
{
	uint32_t field = 0;
};

struct ShaderExtendedResource
{
	uint32_t fields[2] = {0};

	void UpdateAddress(uint64_t gpu_addr)
	{
		auto lo   = static_cast<uint32_t>(gpu_addr & 0xffffffffu);
		auto hi   = static_cast<uint32_t>(gpu_addr >> 32u);
		fields[0] = lo;
		fields[1] = hi;
	}

	// A guest pointer in an SGPR pair addresses 48 bits, as for S_LOAD and SRT
	// table pointers; the top 16 bits of the high word are not part of it.
	[[nodiscard]] uint64_t Base() const { return (fields[0] | ((static_cast<uint64_t>(fields[1]) & 0xffffu) << 32u)); }
};

struct ShaderVertexInputBuffer
{
	static constexpr int ATTR_MAX = 16;

	uint64_t addr                   = 0;
	uint32_t stride                 = 0;
	uint32_t num_records            = 0;
	int      attr_num               = 0;
	int      attr_indices[ATTR_MAX] = {0};
	uint32_t attr_offsets[ATTR_MAX] = {0};
	// SSBO slot in bind.storage_buffers when this stream backs untagged MUBUF
	// format-loads. -1 means the stream is Fetch-only.
	int      storage_slot           = -1;
	// The stream steps per instance instead of per vertex.
	bool     instance               = false;
};

struct ShaderVertexDestination
{
	int register_start = 0;
	int registers_num  = 0;
	// Guest attribute-table semantic. This is not necessarily the dense Vulkan
	// input location used by resources/resources_dst.
	int semantic = -1;
	// The attribute word selects the instance id as the fetch index.
	bool instance = false;
};

enum class ShaderStorageUsage
{
	Unknown,
	Constant,
	ReadOnly,
	ReadWrite,
};

inline bool ShaderStorageUsageIsReadOnly(ShaderStorageUsage usage)
{
	return usage == ShaderStorageUsage::Constant || usage == ShaderStorageUsage::ReadOnly;
}

enum class ShaderStorageAccess
{
	Unknown,
	Raw,
	Typed,
	Mixed,
	UnusedMetadata,
};

enum class ShaderStorageBindingSource
{
	DirectResource,
	MetadataSharp,
	DynamicScalarLoad,
};

enum class ShaderStorageUnknownReason
{
	None,
	CodeUnavailable,
	NoMatchingInstruction,
	RegisterBaseMismatch,
	MetadataOnlyBinding,
};

struct ShaderStorageAccessEvidence
{
	ShaderStorageAccess        access         = ShaderStorageAccess::Unknown;
	ShaderStorageUnknownReason reason         = ShaderStorageUnknownReason::None;
	bool                       code_available = false;
	bool                       exact_match    = false;
	bool                       unbased_match  = false;
};

struct ShaderStorageUseEvidence
{
	ShaderStorageAccess access                  = ShaderStorageAccess::Unknown;
	bool                decoded_unknown         = false;
	bool                indirect_descriptor_use = false;
	bool                raw_vmem_oob_guarded    = false;
	bool                raw_smem_use            = false;
	bool                raw_tbuffer_use         = false;
	uint64_t            raw_smem_required_bytes = 0;
	bool                raw_smem_dynamic_offset = false;
	// Every instruction that consumes the V# is a raw BUFFER_LOAD_DWORD[x2..x4] or S_BUFFER_LOAD_DWORD[x2..x16].
	bool dword_loads_only = false;
	// Every instruction that consumes the V# is a BUFFER_LOAD_FORMAT_*, and no unknown or indirect use can hide another.
	bool format_loads_only = false;
};

// Structural evidence for a compute kernel that writes one uniform four-word
// value to a typed buffer at one linear invocation index. `valid` proves only
// the decoded instruction/dataflow shape; callers must still validate live
// bindings, value words, ranges, and dispatch coverage before assigning any
// resource semantics.
struct ShaderComputeUniformBufferFillEvidence
{
	bool     valid                      = false;
	int      destination_start_register = -1;
	int      workgroup_register         = -1;
	uint32_t workgroup_shift            = 0;
	// Scalar source SGPRs in the component order consumed by the store.
	int      value_registers[4]         = {-1, -1, -1, -1};
	// Bytes one invocation stores. The four-byte form (the SDK pattern fill)
	// stores record i as value_registers[i % period] for every i below count;
	// it is uniform only when the live period is 1.
	uint32_t record_bytes               = 16;
	int      count_register             = -1;
	int      period_register            = -1;
	// The constant form stores one inline or literal value with
	// buffer_store_format_x at every invocation index; value_registers stay -1.
	bool     value_is_constant          = false;
	uint32_t constant_value             = 0;
	// The loaded form stores the first word of the one-descriptor source at
	// this SGPR, read with s_buffer_load_dword, the same way; with 16-byte
	// records it stores the first four words, read with s_buffer_load_dwordx4.
	int      value_buffer_register      = -1;
};

// Structural evidence for one narrowly defined compute metadata-fill family.
// `valid` establishes only the decoded instruction/dataflow proof below; the
// caller still has to validate the live descriptors, parameter/source words,
// allocation generations, and dispatch coverage before assigning semantics.
struct ShaderComputeMetaFillEvidence
{
	int      source_start_register      = -1;
	int      destination_start_register = -1;
	int      parameter_start_register   = -1;
	int      workgroup_register         = -1;
	uint32_t workgroup_shift            = 0;
	bool     compute_shader             = false;
	bool     linear_index_valid         = false;
	bool     parameter_loads_valid      = false;
	bool     bounds_guard_valid         = false;
	bool     source_mask_valid          = false;
	bool     source_load_valid          = false;
	bool     destination_store_valid    = false;
	bool     descriptor_uses_valid      = false;
	bool     no_unknown_instructions    = false;
	bool     no_bitwise_xor             = false;
	bool     control_flow_valid         = false;
	bool     valid                      = false;
};

// Dynamic S_LOAD descriptors identify a physical binding without extending
// the lifetime of the temporary SGPR result. A shader can load the same
// descriptor into several temporary SGPR ranges, so every mapping is keyed by
// the producing instruction rather than by the destination register alone.
enum class ShaderDynamicSLoadResourceKind : uint8_t
{
	StorageBuffer,
	Texture,
	Sampler,
};

struct ShaderDynamicSLoadMapping
{
	ShaderDynamicSLoadResourceKind kind                  = ShaderDynamicSLoadResourceKind::StorageBuffer;
	int                            resource_index        = 0;
	int                            destination_register  = 0;
	uint32_t                       instruction_pc        = 0;
	int                            offset_dw             = 0;
	int                            dword_count           = 0;
	int                            resource_field_offset = 0;
	uint32_t                       last_consumer_pc      = 0;
	bool                           raw_vmem_oob_guarded  = false;
	// The S_LOAD still reads guest memory; the record only names the bound
	// resource its consumers sample.
	bool                           guest_load            = false;
};

struct ShaderDynamicSLoadMappings
{
	Vector<ShaderDynamicSLoadMapping> records;
};

// A V# the shader assembles from user-data words with S_MOV copies: the
// buffer instruction at consumer_pc reads storage resource resource_index
// through the four SGPRs at register_id, which are written with that
// resource's metadata right before the instruction.
struct ShaderAssembledDescriptor
{
	uint32_t consumer_pc    = 0;
	int      register_id    = 0;
	int      resource_index = 0;
};

// An image instruction whose T# or S# reaches it only as a scalar copy of a
// bound descriptor (S_MOV window shifts): the descriptors it reads, keyed by
// its pc, -1 where the copy does not resolve to one.
struct ShaderCopiedImageDescriptor
{
	uint32_t consumer_pc   = 0;
	int      texture_index = -1;
	int      sampler_index = -1;
};

// An S# whose words are fixed for the draw: constants the shader assembles (an
// inline sampler) or the sampler-table record user data selects. The image
// read at consumer_pc samples through sampler resource sampler_index.
struct ShaderConstantSampler
{
	uint32_t consumer_pc   = 0;
	int      sampler_index = -1;
};

// A T# an image read takes from a bindless heap, for one record of the loop
// that indexes the heap: the load at load_pc read it when the record index the
// S_MUL_I32 at slot_pc scales (slot_index) was record, and the read at
// consumer_pc then samples texture_index. Without a loop slot_pc is UINT32_MAX
// and the read has the one record 0.
struct ShaderHeapTexture
{
	uint32_t      consumer_pc   = 0;
	uint32_t      load_pc       = 0;
	uint32_t      slot_pc       = UINT32_MAX;
	ShaderOperand slot_index    = {};
	uint32_t      record        = 0;
	int           texture_index = -1;
};

enum class ShaderTextureUsage
{
	Unknown,
	ReadOnly,
	ReadWrite,
};

struct ShaderDirectImageUse
{
	ShaderTextureUsage          texture          = ShaderTextureUsage::Unknown;
	State::ImageSampleOperation sample_operation {};
	ShaderGen5SampledTextureShape sampled_shape  = ShaderGen5SampledTextureShape::TwoDimensional;
	int                         sampler_register = -1;
	bool                        reads            = false;
	bool                        writes           = false;
	bool                        sampled_shape_known    = false;
	bool                        sampled_shape_conflict = false;
};

struct ShaderStorageResources
{
	// Guest programs are not limited to 16 V#s: a compute program reads 17 distinct buffers through nested tables.
	// The host limits are checked against the device when the descriptor layout is planned.
	static constexpr int BUFFERS_MAX = 64;

	ShaderBufferResource       buffers[BUFFERS_MAX];
	ShaderStorageUsage         usages[BUFFERS_MAX]                  = {};
	ShaderStorageAccess        accesses[BUFFERS_MAX]                = {};
	ShaderStorageBindingSource sources[BUFFERS_MAX]                 = {};
	ShaderStorageUnknownReason unknown_reasons[BUFFERS_MAX]         = {};
	bool                       code_available[BUFFERS_MAX]          = {};
	bool                       exact_matches[BUFFERS_MAX]           = {};
	bool                       unbased_matches[BUFFERS_MAX]         = {};
	bool                       decoded_unknown[BUFFERS_MAX]         = {};
	bool                       indirect_descriptor_use[BUFFERS_MAX] = {};
	// Every raw MUBUF consumer represented here is lowered with the explicit
	// zero-record OOB guard before it can issue a storage-buffer access.
	bool     raw_vmem_oob_guarded[BUFFERS_MAX]    = {};
	bool     raw_smem_use[BUFFERS_MAX]            = {};
	bool     raw_tbuffer_use[BUFFERS_MAX]         = {};
	uint64_t raw_smem_required_bytes[BUFFERS_MAX] = {};
	bool     raw_smem_dynamic_offset[BUFFERS_MAX] = {};
	// True only when this physical binding exists solely for a dynamic S_LOAD
	// result and must therefore not be initialized at shader entry.
	bool                       dynamic_sload[BUFFERS_MAX]           = {};
	// A vertex-stream SSBO that no instruction of the compiled program reads. The
	// slot stays in the layout; its descriptor gets an empty carrier.
	bool                       unread_stream[BUFFERS_MAX]           = {};
	// Every consumer is a raw dword load (ShaderStorageUseEvidence::dword_loads_only).
	bool dword_loads_only[BUFFERS_MAX] = {};
	// Every consumer is a format load (ShaderStorageUseEvidence::format_loads_only).
	bool format_loads_only[BUFFERS_MAX] = {};
	// Some consumer's V# register keeps word 0 but not words 1-2 on some path,
	// so its row is not the one bound (ShaderCollectRedefinedBufferDescriptors).
	bool row_redefined[BUFFERS_MAX] = {};
	// Read through a device address the CPU writes into the V#'s metadata row
	// (words 0-1) with the bytes it backs (word 2); the slot holds a carrier.
	// Set by ShaderCalcBindingIndices (ShaderStorageBufferReadsByAddress).
	bool by_address[BUFFERS_MAX] = {};
	int                        slots[BUFFERS_MAX]                   = {0};
	int                        start_register[BUFFERS_MAX]          = {0};
	bool                       extended[BUFFERS_MAX]                = {};
	int                        buffers_num   = 0;
	int                        binding_index = 0;
	// Per-buffer page flags that translated stores and atomics set (see
	// ShaderSpirvStorageWriteMask.h); -1 when the module declares none.
	int write_mask_binding_index = -1;
};

// Scalar descriptors with no readable dwords are lowered directly to zero.
// The list is part of the shader specialization key, so a later nonempty
// descriptor cannot reuse that lowering.
struct ShaderZeroSBufferResources
{
	static constexpr int BUFFERS_MAX = 16;

	int start_register[BUFFERS_MAX] = {0};
	int buffers_num                 = 0;
};

// Image reads whose T# is an all-zero resource: the RDNA2 ISA defines such a
// resource as unbound, returning zero in every component.
// An image read through start_register returns zero. A user-data descriptor
// covers the whole program; a descriptor S_LOAD (loaded) covers the reads in
// (load_pc, last_pc].
struct ShaderZeroImageResources
{
	static constexpr int IMAGES_MAX = 32;

	int      start_register[IMAGES_MAX] = {0};
	bool     loaded[IMAGES_MAX]         = {false};
	uint32_t load_pc[IMAGES_MAX]        = {0};
	uint32_t last_pc[IMAGES_MAX]        = {0};
	int      images_num                 = 0;
};

// Descriptor S_LOADs whose descriptor binds nothing (a T# of buffer type, or an
// S# that only feeds reads of such a T#) write zero to the SGPRs
// [first_register, first_register + dwords) at pc. Sized for a T# load and an
// S# load per zero image.
struct ShaderZeroDescriptorLoads
{
	static constexpr int LOADS_MAX = 2 * ShaderZeroImageResources::IMAGES_MAX;

	uint32_t pc[LOADS_MAX]             = {0};
	int      first_register[LOADS_MAX] = {0};
	int      dwords[LOADS_MAX]         = {0};
	int      loads_num                 = 0;
};

[[nodiscard]] constexpr uint64_t ShaderBufferByteSize(uint32_t stride, uint32_t records)
{
	return stride == 0 ? static_cast<uint64_t>(records) : static_cast<uint64_t>(stride) * records;
}

// A V# whose every consumer is a format load: the load decodes any table-47 format and the DST_SEL.
[[nodiscard]] bool ShaderGen5FormatLoadDescriptorSupported(const ShaderBufferResource& resource);
[[nodiscard]] bool ShaderGen5StorageDescriptorSupported(const ShaderBufferResource& resource, ShaderStorageAccess access);
[[nodiscard]] bool ShaderRawStorageDescriptorSupported(const ShaderBufferResource& resource);
// A zero-record raw descriptor is architecturally empty. Such a descriptor
// must not cause the host to materialize guest memory; every raw transfer is
// out of bounds.
[[nodiscard]] bool ShaderGen5RawDescriptorAlwaysOutOfBounds(const ShaderBufferResource& resource);
// Scalar-buffer bounds use stride and NumRecords directly. A zero record count
// leaves no scalar dword in range, regardless of OOB_SELECT.
[[nodiscard]] bool ShaderGen5SBufferDescriptorAlwaysOutOfBounds(const ShaderBufferResource& resource);
[[nodiscard]] bool ShaderStorageDescriptorSwizzleAllowed(bool gen5, const ShaderBufferResource& resource);
// GFX10 buffer byte-address calculation. offset is the MUBUF immediate plus
// VADDR offset; scalar_offset is S_OFFSET and is added after descriptor
// swizzling, as required by the descriptor addressing mode.
[[nodiscard]] uint32_t                    ShaderRawBufferByteAddress(const ShaderBufferResource& resource, uint32_t index, uint32_t offset,
                                                                     uint32_t scalar_offset, uint32_t lane_index);
[[nodiscard]] ShaderStorageAccessEvidence ResolveShaderStorageAccessEvidence(bool code_available, ShaderStorageBindingSource source,
                                                                             ShaderStorageAccess exact_match,
                                                                             ShaderStorageAccess unbased_match, bool decoded_unknown,
                                                                             bool indirect_descriptor_use);
[[nodiscard]] ShaderStorageUseEvidence    AnalyzeShaderStorageUse(const ShaderCode& code, int start_register);
[[nodiscard]] ShaderComputeUniformBufferFillEvidence AnalyzeShaderComputeUniformBufferFill(const ShaderCode& code);
[[nodiscard]] ShaderComputeMetaFillEvidence AnalyzeShaderComputeMetaFill(const ShaderCode& code, int source_start_register,
	                                                                      int destination_start_register, int parameter_start_register);
struct ShaderBindResources;
// Metadata uses API user-data indices. The fused Gen5 vertex front emits those
// indices at s8; negative stream sentinels never identify shader registers.
[[nodiscard]] bool ShaderStorageBufferResourceIsBound(const ShaderBindResources& bind, const ShaderOperand& resource,
                                                       int user_data_register_base = 0);
// Index of the bound storage buffer whose user-data registers `resource` names, or -1.
[[nodiscard]] int ShaderStorageBufferBoundIndex(const ShaderBindResources& bind, const ShaderOperand& resource,
                                                int user_data_register_base = 0);
// Whether the device can read storage buffers by address; set once at device creation.
void               ShaderSetStorageAddressReads(bool supported);
// A vector buffer V# that no discovered resource describes: neither a bound
// storage buffer register still holding its user data nor the destination of a mapped descriptor S_LOAD
// that reaches this consumer. It is built at run time (for example from
// s_getpc), so its base is a guest address, never a descriptor slot.
// A MUBUF store (not D16) or 32-bit integer atomic through a V# that no binding
// and no assembled record describes; it writes through guest device addressing.
[[nodiscard]] bool ShaderBufferStoreUsesGuestAddress(const ShaderBindResources& bind, const ShaderInstruction& inst);
[[nodiscard]] bool ShaderVectorBufferUsesRuntimeDescriptor(const ShaderBindResources& bind, const ShaderInstruction& inst,
                                                           int user_data_register_base = 0);
// The instruction's V# register is a bound descriptor's, redefined before it.
[[nodiscard]] bool ShaderBufferConsumerRedefinesDescriptor(const ShaderBindResources& bind, const ShaderInstruction& inst);
[[nodiscard]] bool ShaderIsDynamicVectorStorageConsumer(const ShaderBindResources& bind, const ShaderInstruction& inst);
// GLOBAL memory loads dereference per-lane guest addresses through the
// guest device address table.
[[nodiscard]] bool ShaderHasGlobalMemoryLoad(const ShaderCode& code);
[[nodiscard]] bool ShaderHasUnboundBufferLoad(const ShaderCode& code, const ShaderBindResources& bind,
                                              int user_data_register_base = 0);
// Image reads that return one destination dword per DMASK component.
[[nodiscard]] bool ShaderImageReadReturnsDmaskComponents(ShaderInstructionType type);
// The image read's T# is an all-zero resource recorded by the usage parse.
[[nodiscard]] bool ShaderImageReadsZeroResource(const ShaderBindResources& bind, const ShaderInstruction& inst);
// An image store or atomic through an all-zero T# loaded from memory, which the ISA defines as unbound: the write is
// discarded and an atomic's returned value is zero.
[[nodiscard]] bool ShaderImageWriteTargetsZeroResource(const ShaderBindResources& bind, const ShaderInstruction& inst);
void ShaderAddZeroImageResource(ShaderZeroImageResources* resources, int register_id);
void ShaderAddLoadedZeroImageResource(ShaderZeroImageResources* resources, int register_id, uint32_t load_pc, uint32_t last_pc);
void ShaderAddZeroDescriptorLoad(ShaderZeroDescriptorLoads* loads, uint32_t pc, int first_register, int dwords);
[[nodiscard]] bool ShaderScalarLoadWritesZero(const ShaderBindResources& bind, uint32_t pc, int register_id);
[[nodiscard]] bool ShaderScalarLoadIsZero(const ShaderBindResources& bind, const ShaderInstruction& inst);
struct ShaderComputeEmptyGate
{
	int      storage_buffer_index = -1;
	uint32_t byte_offset          = 0;
};
[[nodiscard]] ShaderComputeEmptyGate AnalyzeShaderComputeEmptyGate(const ShaderCode& code, const ShaderBindResources& bind);
// With entry_values (see ShaderSgprsHoldingEntryValue), only instructions whose
// descriptor SGPRs still hold their user-data value count as direct uses.
[[nodiscard]] ShaderDirectImageUse         AnalyzeShaderDirectImageUse(const ShaderCode& code, int start_register,
                                                                       const std::vector<std::bitset<106>>* entry_values = nullptr);
struct ShaderStorageImageTileCoverage
{
	uint32_t width  = 0;
	uint32_t height = 0;
	// A nonnegative index requires a validated, read-only runtime snapshot of
	// the exact image width and height before the seed may be skipped.
	int bounds_storage_buffer_index = -1;
	uint32_t bounds_byte_offset = 0;
	// A nonnegative origin offset requires one coherent origin/bounds snapshot
	// and a zero origin before whole-image coverage can skip initialization.
	int origin_byte_offset = -1;
};
[[nodiscard]] ShaderStorageImageTileCoverage AnalyzeShaderStorageImageTileCoverage(const ShaderCode& code,
                                                                                   const ShaderBindResources& bind, int texture_index,
                                                                                   int workgroup_register, const uint32_t threads[3],
                                                                                   bool native_xy_thread_ids = false,
                                                                                   bool group_xy_enabled = false,
                                                                                   bool paired_xy_thread_ids = false);
[[nodiscard]] State::ImageSampleOperation AnalyzeShaderSamplerOperation(const ShaderCode& code, int start_register);
void                                      ExcludeUnusedMetadataStorage(ShaderStorageResources* resources,
                                                                       ShaderDynamicSLoadMappings* dynamic_sloads = nullptr);

struct ShaderTextureDescriptor
{
	ShaderTextureResource texture;
	ShaderTextureUsage    usage                      = ShaderTextureUsage::Unknown;
	State::ImageSampleOperation sample_operation {};
	ShaderGen5SampledTextureShape sampled_shape = ShaderGen5SampledTextureShape::TwoDimensional;
	int                   slot                       = 0;
	int                   start_register             = 0;
	bool                  extended                   = false;
	bool                  dynamic_sload              = false;
	uint16_t              sampler_indices_mask       = 0;
	bool                  textures2d_without_sampler = false;
	bool                  sampled_shape_from_instruction = false;
	// Set only for a compute storage image whose shader has an image store and
	// no image read for this descriptor. The dispatch still has to prove full
	// coverage before the backing upload can be omitted.
	bool                  storage_image_write_only   = false;
	bool                  atomic_64bit               = false;
};

constexpr ShaderGen5SampledTextureShape ShaderResolvedSampledTextureShape(const ShaderTextureDescriptor& descriptor)
{
	return descriptor.sampled_shape_from_instruction ? descriptor.sampled_shape
	                                                 : ShaderGen5SampledTextureShapeForType(descriptor.texture.Type());
}

struct ShaderTextureResources;
// Sets the instruction-derived shape of a read-only sampled descriptor and moves its bank count
// from the shape it was registered with to the resolved shape.
void ShaderSetSampledTextureInstructionShape(ShaderTextureResources* textures, int index, ShaderGen5SampledTextureShape shape);

struct ShaderTextureResources
{
	// This table combines sampled and storage images. The host descriptor
	// classes have separate limits, checked when constructing their layouts.
	static constexpr int RES_MAX = 64;
	static_assert(RES_MAX <= 64, "storage-image write-only masks use one uint64_t bit per logical resource");
	// A virtual sampled-texture descriptor carries a local index and the
	// SPIR-V image shape of its target descriptor array. Vulkan descriptor
	// arrays are statically typed, so 2D, 2D-array and 3D images cannot share
	// one array even when their guest descriptors occupy the same user-SGPR
	// table.
	static constexpr uint32_t UNSIGNED_INTEGER_INDEX_TAG      = 0x20000000u;
	static constexpr uint32_t TWO_DIMENSIONAL_ARRAY_INDEX_TAG = 0x40000000u;
	static constexpr uint32_t THREE_DIMENSIONAL_INDEX_TAG     = 0x80000000u;
	static constexpr uint32_t DESCRIPTOR_INDEX_MASK           = 0x1fffffffu;

	ShaderTextureDescriptor desc[RES_MAX];
	int                     textures_num             = 0;
	int                     textures2d_sampled_num   = 0;
	int                     textures2d_sampled_depth_num = 0;
	int                     textures2d_array_sampled_num = 0;
	int                     textures3d_sampled_num   = 0;
	int                     textures2d_sampled_uint_num = 0;
	int                     textures2d_array_sampled_uint_num = 0;
	int                     textures3d_sampled_uint_num = 0;
	int                     textures2d_storage_num   = 0;
	int                     binding_sampled_index    = 0;
	int                     binding_sampled_depth_index = -1;
	int                     binding_sampled_array_index = -1;
	int                     binding_sampled_3d_index = -1;
	int                     binding_sampled_uint_index = -1;
	int                     binding_sampled_array_uint_index = -1;
	int                     binding_sampled_3d_uint_index = -1;
	int                     binding_storage_index    = 0;
};

struct ShaderSamplerResources
{
	static constexpr int RES_MAX = 16;

	ShaderSamplerResource samplers[RES_MAX];
	State::ImageSampleOperation operations[RES_MAX] = {};
	int                   slots[RES_MAX]          = {0};
	int                   start_register[RES_MAX] = {0};
	bool                  extended[RES_MAX]       = {};
	bool                  dynamic_sload[RES_MAX]  = {};
	int                   samplers_num            = 0;
	int                   binding_index           = 0;
};

// One Vulkan sampler is shared by every sampled image carrying its slot. It is
// comparison-safe only when all matching uses are normalized, pure 2D depth
// references; otherwise every use must stay on the regular/manual path.
[[nodiscard]] bool ShaderSamplerDepthComparisonEligible(const ShaderTextureResources& textures,
                                                        const ShaderSamplerResources& samplers, int sampler_index);

struct ShaderGdsResources
{
	static constexpr int POINTERS_MAX = 1;

	ShaderGdsResource pointers[POINTERS_MAX];
	int               slots[POINTERS_MAX]          = {0};
	int               start_register[POINTERS_MAX] = {0};
	bool              extended[POINTERS_MAX]       = {};
	int               pointers_num                 = 0;
	int               binding_index                = 0;
	// The program reads or writes GDS memory through a constant M0, so the
	// buffer is bound even when no SGPR carries a GDS pointer.
	bool              memory_used                  = false;
};

[[nodiscard]] inline bool ShaderGdsBufferBound(const ShaderGdsResources& gds)
{
	return gds.pointers_num > 0 || gds.memory_used;
}

struct ShaderDirectSgprsResources
{
	static constexpr int SGPRS_MAX = 34;

	ShaderDirectSgprResource sgprs[SGPRS_MAX];
	int                      start_register[SGPRS_MAX] = {0};
	bool                     absolute_register[SGPRS_MAX] = {};
	int                      sgprs_num                 = 0;
};

struct ShaderExtendedResources
{
	bool                   used           = false;
	int                    slot           = 0;
	int                    start_register = 0;
	int                    eud_user_sgpr_num = 0;
	uint16_t               eud_size_dw       = 0;
	int                    eud_offset_base    = 0;
	bool                   read_at_runtime    = false;
	ShaderExtendedResource data;
};

struct ShaderBindlessHeapLoad
{
	uint32_t load_pc      = 0;
	int      dst_register = -1;
	bool     sampler      = false;
	bool     skip_raw_load = false;
};

struct ShaderBindlessHeapConsumer
{
	uint32_t consumer_pc      = 0;
	bool     bindless_texture = false;
	bool     bindless_sampler = false;
};

struct ShaderBindlessHeapResources
{
	static constexpr uint32_t MAX_LOADS     = 64;
	static constexpr uint32_t MAX_CONSUMERS = 128;

	bool     used                = false;
	uint32_t descriptor_set_slot = 0; // Set 1 for Compute, Set 3 for Graphics
	// Per-draw/dispatch runtime guest heap ranges (never part of ShaderGetBindIds).
	uint64_t texture_heap_base   = 0;
	uint64_t texture_heap_bytes  = 0;
	uint64_t sampler_heap_base   = 0;
	uint64_t sampler_heap_bytes  = 0;
	// Static program structure (part of ShaderGetBindIds).
	bool                               uses_texture_heap  = false;
	bool                               uses_sampler_heap  = false;
	bool                               uses_storage_write = false;
	Vector<ShaderBindlessHeapLoad>     loads;
	Vector<ShaderBindlessHeapConsumer> consumers;
};

struct ShaderBindResources
{
	// Vulkan guarantees only 128 bytes of push constants. Larger descriptor
	// metadata is supplied through a transient UBO so layouts remain portable.
	static constexpr uint32_t PORTABLE_PUSH_CONSTANT_BYTES = 128;

	uint32_t                   push_constant_offset  = 0;
	uint32_t                   push_constant_size    = 0;
	uint32_t                   descriptor_set_slot   = 0;
	bool                       vsharp_uniform_buffer = false;
	int                        vsharp_binding_index  = -1;
	// Address values are per-dispatch data, never part of shader identity.
	bool                       program_base_used             = false;
	uint32_t                   program_base_offset_dw        = 0;
	uint64_t                   program_base                  = 0;
	// Minimum program-base window bytes covering every program-relative scalar
	// table load in this stage (0 when none). Runtime check, not shader identity.
	uint64_t                   program_window_required_bytes = 0;
	// Guest-memory device addressing: a metadata block {table_lo, table_hi,
	// entries, 0} filled at bind time (see GuestDeviceAddress.h).
	bool     device_address_used      = false;
	uint32_t device_address_offset_dw = 0;
	// A compute stage stores through a V# no binding describes: the block is
	// followed by {report_lo, report_hi, 0, 0}, its GuestDeviceStoreReport.
	bool device_store_used = false;
	// Some storage buffer is read by address (storage_buffers.by_address).
	bool storage_address_used = false;
	// Explicit-LOD gather4 specializes sampler address/LOD controls into SPIR-V.
	bool explicit_lod_gather_used = false;
	// The scalar flow resolved, so redefined_descriptor_consumers and
	// storage_buffers.row_redefined are complete.
	bool descriptor_flow_proven = false;
	// Per-dispatch global thread limits (USE_THREAD_DIMENSIONS), runtime data.
	bool     thread_limits_used      = false;
	uint32_t thread_limits_offset_dw = 0;
	uint32_t thread_limits[3]        = {0, 0, 0};
	// Geometry compute pass and the draw that reads its output: two runtime
	// blocks (ShaderGeometryComputeInfo), per-draw data.
	bool     geometry_used      = false;
	uint32_t geometry_offset_dw = 0;
	uint32_t geometry_block[8]  = {};
	ShaderStorageResources     storage_buffers;
	ShaderZeroSBufferResources zero_sbuffer_resources;
	ShaderTextureResources     textures2D;
	ShaderZeroImageResources   zero_image_resources;
	ShaderZeroDescriptorLoads  zero_descriptor_loads;
	ShaderSamplerResources     samplers;
	ShaderGdsResources         gds_pointers;
	ShaderDirectSgprsResources direct_sgprs;
	ShaderExtendedResources    extended;
	ShaderDynamicSLoadMappings dynamic_sloads;
	Vector<ShaderAssembledDescriptor> assembled_descriptors;
	// Buffer instructions whose V# register is a bound descriptor's but no
	// longer holds its user-data value there (redefined, for example from
	// s_getpc): they read through the runtime V#, never the descriptor slot.
	Vector<uint32_t> redefined_descriptor_consumers;
	// The same consumers in a stage with no runtime V# lowering (the vertex
	// front): they keep the slot path, so their buffer may still be read by
	// address everywhere else.
	Vector<uint32_t> slot_only_consumers;
	Vector<ShaderCopiedImageDescriptor> copied_image_descriptors;
	Vector<ShaderConstantSampler>       constant_samplers;
	Vector<ShaderHeapTexture>           heap_textures;
	ShaderBindlessHeapResources         bindless_heap;
};

[[nodiscard]] inline const ShaderBindlessHeapLoad* ShaderFindBindlessHeapLoad(const ShaderBindResources& bind, uint32_t pc)
{
	if (!bind.bindless_heap.used)
	{
		return nullptr;
	}
	for (uint32_t i = 0; i < bind.bindless_heap.loads.Size(); ++i)
	{
		if (bind.bindless_heap.loads.At(i).load_pc == pc)
		{
			return &bind.bindless_heap.loads.At(i);
		}
	}
	return nullptr;
}

[[nodiscard]] inline const ShaderBindlessHeapConsumer* ShaderFindBindlessHeapConsumer(const ShaderBindResources& bind, uint32_t pc)
{
	if (!bind.bindless_heap.used)
	{
		return nullptr;
	}
	for (uint32_t i = 0; i < bind.bindless_heap.consumers.Size(); ++i)
	{
		if (bind.bindless_heap.consumers.At(i).consumer_pc == pc)
		{
			return &bind.bindless_heap.consumers.At(i);
		}
	}
	return nullptr;
}

[[nodiscard]] int ShaderFindImageSampledTextureDescriptor(const ShaderInstruction& inst, const ShaderBindResources& bind,
	                                                       int user_data_register_base);
[[nodiscard]] int ShaderFindImageStorageTextureDescriptor(const ShaderCode& code, uint32_t index, const ShaderBindResources& bind,
                                                         int user_data_register_base);
// IMAGE_ATOMIC_ADD and IMAGE_ATOMIC_SWAP: 32-bit read-modify-writes of one storage image texel.
[[nodiscard]] bool ShaderIsImageAtomic(ShaderInstructionType type);
[[nodiscard]] bool ShaderHasImageAtomic(const ShaderCode& code);
[[nodiscard]] bool ShaderHasImageAtomic64(const ShaderCode& code);
// True when a pixel program exports depth (target Z) on any path.
[[nodiscard]] bool ShaderHasPixelDepthExport(const ShaderCode& code);
[[nodiscard]] bool ShaderImageAtomicSupported(const ShaderInstruction& instruction);
[[nodiscard]] bool ShaderImageAtomicResourceSupported(const ShaderCode& code, uint32_t index, const ShaderBindResources& bind);
// 16, 32 or 64 for a v_cmp(x)_class form, 0 otherwise.
[[nodiscard]] int  ShaderFloatClassWidth(ShaderInstructionType type);
// guest_wave32: the mask destination is the one SGPR the pair decode starts at.
[[nodiscard]] bool ShaderFloatClassComparisonSupported(const ShaderInstruction& instruction, bool guest_wave32);
[[nodiscard]] int ShaderFindImageSamplerDescriptor(const ShaderInstruction& inst, const ShaderBindResources& bind,
	                                                int user_data_register_base);
class ShaderCodeResourceMemo;
void ShaderAssociateSampledTextureSamplers(const ShaderCode& code, ShaderBindResources* bind, int user_data_register_base,
                                           const ShaderCodeResourceMemo* memo = nullptr);
// Bytes read through a dynamically loaded buffer descriptor: the union of every
// scalar buffer load that consumes the mapping. False when a consumer reads the
// descriptor another way or at a non-constant offset.
[[nodiscard]] bool ShaderDynamicSLoadScalarSpan(const ShaderCode& code, const ShaderDynamicSLoadMapping& mapping,
                                                uint64_t* required_bytes);

[[nodiscard]] constexpr bool ShaderBindRequiresDescriptorSet(const ShaderBindResources& bind)
{
	return bind.storage_buffers.buffers_num > 0 || bind.textures2D.textures_num > 0 || bind.samplers.samplers_num > 0 ||
	       bind.gds_pointers.pointers_num > 0 || bind.vsharp_uniform_buffer;
}

struct ShaderParsedUsage
{
	bool fetch                     = false;
	int  fetch_reg                 = 0;
	bool vertex_buffer             = false;
	int  vertex_buffer_reg         = 0;
	bool vertex_attrib             = false;
	int  vertex_attrib_reg         = 0;
	int  storage_buffers_readwrite = 0;
	int  storage_buffers_readonly  = 0;
	int  storage_buffers_constant  = 0;
	int  textures2D_readonly       = 0;
	int  textures2D_readwrite      = 0;
	bool extended_buffer           = false;
	int  samplers                  = 0;
	int  gds_pointers              = 0;
	int  direct_sgprs              = 0;
};

// Guest architecture and proof are independent of the eventual host size.
// In particular FragmentNeutral32 never changes a guest64 mask into wave32.
enum class ShaderNativeWaveProof : uint32_t
{
	Unclassified,
	LaneLocal,
	QuadLocal,
	ExactSubgroup,
	FragmentNeutral32,
	// A Wave64 or Wave32 pixel program whose only whole-wave observations are proven idempotent reductions and reads that
	// stay inside launched quads, run as a partially populated guest wave on a host subgroup of any width.
	FragmentPartialWave,
};

struct ShaderNativeWaveInfo
{
	uint32_t guest_wave_size = 0;
	ShaderNativeWaveProof proof = ShaderNativeWaveProof::Unclassified;
	uint32_t refusal_pc = 0;
	const char* refusal_reason = nullptr;
};

struct GraphicsGeRawRegister;
[[nodiscard]] uint32_t ShaderVertexGuestWaveSize(const GraphicsGeRawRegister& stages, bool next_gen, bool gs_front);
[[nodiscard]] bool ShaderUsesNativeWaveState(const ShaderCode& code);
[[nodiscard]] ShaderNativeWaveInfo ShaderAnalyzeNativeWave(const ShaderCode& code, uint32_t guest_wave_size);
// True for the fragment participation refusals: they name a source lane that a
// narrower or varying host subgroup cannot represent. An exact guest-width
// subgroup executes every guest lane, so those refusals do not apply there.
// Semantic refusals (a mask used as a number, an invalid operand form) are not
// participation refusals and stay fatal at every width.
[[nodiscard]] bool ShaderNativeWaveParticipationRefusal(const char* reason);

// ShaderAnalyzeNativeWave once per immutable program and guest width. The analysis walks the
// whole program (mask flow to a fixpoint, 0.1-3 ms) and must not run per draw.
class ShaderNativeWaveVerdict
{
public:
	[[nodiscard]] ShaderNativeWaveInfo Get(const ShaderCode& code, uint32_t guest_wave_size) const;

private:
	struct Slot
	{
		std::once_flag       once;
		ShaderNativeWaveInfo info;
	};
	mutable Slot m_wave32;
	mutable Slot m_wave64;
};


struct ShaderVertexProgram;

struct ShaderVertexInputInfo
{
	static constexpr int RES_MAX = 16;

	ShaderBufferResource    resources[RES_MAX];
	ShaderVertexDestination resources_dst[RES_MAX];
	ShaderVertexInputBuffer buffers[RES_MAX];
	ShaderBindResources     bind;
	// Raw guest attribute-table dwords (byte-offset/4 from fetch_attrib_reg).
	// Snapshot for SLoad materialization; same memory ShaderParseAttrib consumes.
	uint32_t fetch_attrib_data[RES_MAX] = {};
	int      fetch_attrib_data_num      = 0;
	int      resources_num              = 0;
	int      fetch_shader_reg           = 0;
	int      fetch_attrib_reg           = 0;
	int      fetch_buffer_reg           = 0;
	int      buffers_num                = 0;
	int      export_count               = 0;
	ShaderVertexPosition1Usage position1_usage = ShaderVertexPosition1Usage::Unknown;
	int32_t  vertex_offset_sgpr         = -1;
	uint32_t vertex_offset_value        = 0;
	bool     fetch_external             = false;
	bool     fetch_embedded             = false;
	bool     fetch_inline               = false;
	bool     gs_prolog                  = false;
	bool     input_resources_valid      = true;
	uint8_t  float_mode                 = 0;
	bool     dx10_clamp                 = false;
	bool     ieee_mode                  = false;
	bool     fp16_overflow              = false;
	bool     fp16_overflow_known        = false;
	ShaderNativeWaveInfo native_wave;
	uint32_t required_subgroup_size = 0;
	// Gen5 proof, cache identity and emission share this immutable linked IR.
	// The definition is private to Shader.cpp; resource ABI queries retain its front view.
	std::shared_ptr<const ShaderVertexProgram> program;
	// Immutable diagnostic selection resolved at the draw boundary. The host
	// descriptor set is assigned by the renderer after both stages are known.
	ShaderVertexClipProbeConfig clip_probe;
	uint32_t                     clip_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
	// The host stage draws the output of a merged ES+GS geometry pass instead of
	// running the guest program (SpirvGenerateGeometryPullSource). Its records carry
	// geometry_pull_parameters parameters; geometry_pull_layer exports the layer.
	// Each output group holds geometry_pull_waves waves of records.
	bool     geometry_pull            = false;
	bool     geometry_pull_layer      = false;
	uint32_t geometry_pull_parameters = 0;
	uint32_t geometry_pull_waves      = 0;
};

// Bind each merged vertex stream as a ReadOnly raw SSBO so untagged MUBUF
// format-loads can address through the live V# base instead of Fetch-remapping
// onto semantic 0. start_register stays negative so bind-time UpdateAddress48
// leaves the guest base in the descriptor word.
// streams_read false records every SSBO appended here as unread: PrepareStorageBuffers then
// binds an empty carrier instead of materializing the stream range.
void ShaderAppendVertexStreamStorage(ShaderVertexInputInfo* info, bool streams_read = true);

// MUBUF format loads of a fetch-embedded vertex program that the generator rewrites into
// vertex-attribute fetches, with the input resource each one reads.
[[nodiscard]] Vector<std::pair<ShaderInstruction, int>> ShaderDetectVertexFetchLoads(const ShaderCode&            code,
                                                                                    const ShaderVertexInputInfo& info);
// MUBUF/MTBUF instructions of a fetch-embedded vertex program, scanned once per program and
// fetch-register pair. Each fetch candidate keeps the attribute semantic it reads; whether it
// becomes a fetch depends on the input resources of the draw.
struct ShaderVertexStreamAccessScan
{
	int fetch_attrib_reg = 0;
	int fetch_buffer_reg = 0;
	// A MUBUF/MTBUF instruction that is never a fetch candidate always reads its stream.
	bool                             unconditional_reader = false;
	Vector<std::pair<uint32_t, int>> fetch_candidates;
	// Per attribute-table dword, the bits the program can observe through loads of fetch_attrib_reg.
	uint32_t         attrib_demanded_bits[ShaderVertexInputInfo::RES_MAX] = {};
	Vector<uint32_t> attrib_load_pcs;
};
[[nodiscard]] ShaderVertexStreamAccessScan ShaderScanVertexStreamAccesses(const ShaderCode& code, int fetch_attrib_reg,
                                                                          int fetch_buffer_reg);
// Only a MUBUF/MTBUF instruction left after that rewrite addresses a vertex-stream SSBO.
// False when every such instruction becomes a fetch: the streams then have no reader.
[[nodiscard]] bool ShaderVertexStreamStorageHasReader(const ShaderVertexStreamAccessScan& scan, const ShaderVertexInputInfo& info);

// Why the fused NGG front of this vertex stage was not proven width neutral at its guest
// width ("" when it was, or when the stage has no fused front). For the native-wave
// admission diagnostic, which otherwise cannot tell a refused proof from a missing one.
[[nodiscard]] Kyty::Core::String8 ShaderVertexNggFrontRefusal(const ShaderVertexInputInfo& info);

// Remap an embedded MUBUF format-load to resources[i] only when the V# was
// tracked as a buffer whose attrib_id came from the attribute table. A default
// attrib_id of 0 (untagged SGPR) would otherwise match the position semantic
// and bind UV/normal fetches to world XYZ.
[[nodiscard]] inline int ShaderResolveEmbeddedFetchResource(bool resource_is_tracked_buffer, bool attrib_chain_valid, int attrib_id,
                                                            const ShaderVertexDestination* destinations, int resource_count)
{
	if (!resource_is_tracked_buffer || !attrib_chain_valid || destinations == nullptr || attrib_id < 0 || resource_count <= 0)
	{
		return -1;
	}
	const int count = resource_count < ShaderVertexInputInfo::RES_MAX ? resource_count : ShaderVertexInputInfo::RES_MAX;
	for (int i = 0; i < count; i++)
	{
		if (destinations[i].semantic == attrib_id)
		{
			return i;
		}
	}
	return -1;
};

struct ShaderGen5MubufStreamSpan
{
	uint64_t guest_base = 0;
	uint64_t guest_size = 0;
	uint32_t slot       = 0;
};

// RDNA2 default-mode f32 min/max select a numeric operand when exactly one
// input is NaN. When both are NaN the RHS payload is preserved. The ordinary
// numeric min/max result is supplied separately so this policy does not invent
// signed-zero ordering or other arithmetic semantics.
[[nodiscard]] constexpr uint32_t ShaderSelectRdna2MinMaxResultBits(bool lhs_nan, bool rhs_nan, uint32_t lhs_bits,
                                                                  uint32_t rhs_bits, uint32_t numeric_bits)
{
	const uint32_t rhs_number = rhs_nan ? lhs_bits : numeric_bits;
	return lhs_nan ? rhs_bits : rhs_number;
}

// desc0 is either a bind-time slot (< bound_slots) or a live 48-bit V# base.
// raw_byte_offset is the descriptor addressing result (index*stride+imm+soffset).
// access_size_bytes is the complete load/store/atomic width, not merely the
// first byte touched by the instruction.
[[nodiscard]] inline bool ShaderResolveGen5MubufLiveAddress(uint64_t desc0, uint32_t raw_byte_offset,
                                                           uint32_t access_size_bytes, uint32_t bound_slots,
                                                           const ShaderGen5MubufStreamSpan* spans, uint32_t span_count,
                                                           uint32_t* out_slot, uint32_t* out_byte_offset)
{
	if (out_slot == nullptr || out_byte_offset == nullptr || access_size_bytes == 0)
	{
		return false;
	}
	if (desc0 < static_cast<uint64_t>(bound_slots))
	{
		*out_slot        = static_cast<uint32_t>(desc0);
		*out_byte_offset = raw_byte_offset;
		return true;
	}
	if (spans == nullptr)
	{
		return false;
	}
	for (uint32_t i = 0; i < span_count; i++)
	{
		if (spans[i].guest_size == 0 || desc0 < spans[i].guest_base)
		{
			continue;
		}
		const uint64_t rel = desc0 - spans[i].guest_base;
		if (rel >= spans[i].guest_size)
		{
			continue;
		}
		if (rel > UINT64_MAX - static_cast<uint64_t>(raw_byte_offset))
		{
			continue;
		}
		const uint64_t total = rel + static_cast<uint64_t>(raw_byte_offset);
		if (total >= spans[i].guest_size || total > 0xffffffffull ||
		    static_cast<uint64_t>(access_size_bytes) > spans[i].guest_size - total)
		{
			continue;
		}
		*out_slot        = spans[i].slot;
		*out_byte_offset = static_cast<uint32_t>(total);
		return true;
	}
	return false;
}

struct ShaderComputeInputInfo
{
	// Initial wave FP controls copied from CS RSRC1. Mode-sensitive emission
	// requires fp_mode_known; F16 also requires fp16_overflow_known. Defaults
	// represent unavailable evidence, including an unwritten overflow bit.
	uint8_t float_mode    = 0;
	bool    dx10_clamp    = false;
	bool    ieee_mode     = false;
	bool    fp_mode_known = false;
	bool    fp16_overflow       = false;
	bool    fp16_overflow_known = false;
	ShaderComputeWaveLayout wave_layout;
	// A native Gen5 wave32 shader needs exact physical lanes only when its guest
	// instructions observe wave state. Generated subgroup operations by
	// themselves do not establish guest sensitivity.
	bool                    native_wave_sensitive = false;
	// Proven wave-width-independent compute program with no cross-lane or
	// barrier instructions: every lane keeps its own mask state without
	// subgroup ballots, and EXEC/VCC branches lower to per-lane control flow.
	bool                    lane_private_masks    = false;
	// See ShaderComputeWaveAnalysisResult::lds_order_barriers; empty unless the native-equivalent layout needs them.
	std::vector<uint32_t>   lds_order_barriers;
	uint32_t                required_subgroup_size = 0;
	// Identity of the subroutines linked into the program (targets and their
	// guest words); zero when the program makes no calls.
	uint64_t                call_link_hash = 0;
	// See ShaderComputeWaveDispatchPlan::native_equivalent_layout.
	bool                    native_equivalent_valid = false;
	ShaderComputeWaveLayout native_equivalent_layout;
	// See ShaderComputeWaveDispatchPlan::wave32_split_layout.
	bool                    wave32_split_valid = false;
	ShaderComputeWaveLayout wave32_split_layout;
	bool                    native_equivalence_required = false;
	bool                    thread_limits_used          = false;
	uint32_t                thread_limits[3]            = {0, 0, 0};
	uint32_t            dispatch_mode      = 0;
	uint32_t            threads_num[3]     = {0, 0, 0};
	uint32_t            lds_dwords         = 0;
	// Private (scratch) dwords of each lane, from the shader header; zero unless the
	// program addresses scratch or the private aperture.
	uint32_t            scratch_dwords     = 0;
	bool                group_id[3]        = {false, false, false};
	int                 thread_ids_num     = 0;
	int                 workgroup_register = 0;
	uint64_t            storage_image_write_only_mask = 0;
	ShaderStorageImageTileCoverage storage_image_tile_coverage[ShaderTextureResources::RES_MAX] {};
	ShaderComputeEmptyGate empty_gate;
	ShaderComputeMetaFillEvidence meta_fill;
	ShaderComputeUniformBufferFillEvidence uniform_buffer_fill;
	ShaderBindResources bind;
};

[[nodiscard]] uint64_t ShaderComputeStorageSeedSkipMask(const ShaderComputeInputInfo& input_info, bool next_gen,
                                                       uint32_t groups_x, uint32_t groups_y, uint32_t groups_z);

[[nodiscard]] constexpr uint32_t ShaderComputeLdsDwords(uint16_t granulated_lds_size)
{
	return static_cast<uint32_t>(granulated_lds_size) * 128u;
}

struct ShaderFragmentTapConfig
{
	bool     enabled              = false;
	bool     draw_scoped          = false;
	bool     select_ordinal       = false;
	bool     signed_visualization = false;
	bool     query_lod_visualization = false;
	uint32_t selector             = 0;
	uint64_t diagnostic_identity  = 0;
};

struct ShaderPixelCustomInterpolation
{
	uint32_t inputs = 0;
	uint32_t per_vertex_inputs = 0;
	// Different interpolation qualifiers may consume the same guest export,
	// but Vulkan requires a separate location for each such input view.
	uint32_t aliased_parameter_inputs = 0;
	uint32_t locations[32] {};
	uint32_t barycentric_locations[7] {};
	uint32_t location_count = 0;

	[[nodiscard]] bool Enabled() const { return per_vertex_inputs != 0 || aliased_parameter_inputs != 0; }
};

// Non-null color exports per guest MRT, summarized from the parsed pixel program.
struct ShaderPixelColorExports
{
	uint8_t enable[8]       = {}; // OR of export EN bits; 0 = target never exported
	uint8_t packed          = 0;  // bit per target with a COMPR export
	uint8_t full            = 0;  // bit per target with a non-COMPR export
	uint8_t partial_targets = 0;  // bit per target with any color export whose EN is not 0xF
};

// Attribute inputs read by V_INTERP_* in a parsed pixel program.
struct ShaderPixelInterpolationUse
{
	uint32_t inputs             = 0; // bit per attribute read by any V_INTERP_*
	uint32_t barycentric_inputs = 0; // bit per attribute read by V_INTERP_P1/P2
};

[[nodiscard]] ShaderPixelInterpolationUse ShaderSummarizePixelInterpolation(const ShaderCode& code);

// Values derived only from a parsed pixel program. Descriptor and user-data
// predicates remain per draw because their inputs can change between draws.
struct ShaderImmutablePixelAnalysis
{
	bool has_only_null_exports = false;
	ShaderPixelColorExports color_exports;
	ShaderPixelInterpolationUse interpolation;
	bool uses_native_wave_state = false;
	bool has_getpc = false;
	uint64_t program_window_required_bytes = 0;
	bool has_global_memory_load = false;
	// Buffer, typed buffer and scalar loads, in instruction order: the only
	// instructions whose per-draw descriptor checks can require the guest
	// device address table.
	std::vector<uint32_t> descriptor_load_indices;
};

[[nodiscard]] ShaderPixelColorExports ShaderSummarizePixelColorExports(const ShaderCode& code);
// Minimum program-base window size in bytes that covers every in-bounds
// program-relative scalar buffer load of `code` (0 when none).
[[nodiscard]] uint64_t ShaderProgramWindowRequiredBytes(const ShaderCode& code);

struct ShaderPixelInputInfo
{
	bool                   stage_enabled             = true;
	uint32_t               interpolator_settings[32] = {0};
	uint32_t               input_num                 = 0;
	uint32_t               system_input_enable       = 0;
	uint32_t               system_input_address      = 0;
	ShaderPixelCustomInterpolation custom_interpolation;
	uint8_t                target_output_mode[8]     = {};
	uint8_t                target_output_order[8]    = {};
	uint8_t                target_output_number[8]   = {};
	// CB_SHADER_MASK targets when an export ordinal lands past a hole, else 0.
	uint8_t                routed_color_targets      = 0;
	RenderHostToGuestScale host_to_guest_scale;
	bool                   ps_position               = false;
	bool                   front_face_all_bits       = false;
	bool                   integer_image_coordinates = false;
	bool                   image_size_query          = false;
	bool                   texel_offset_sampling     = false;
	bool                   ps_pixel_kill_enable      = false;
	bool                   ps_early_z                = false;
	bool                   ps_execute_on_noop        = false;
	bool                   has_only_null_exports     = false;
	uint8_t                float_mode                = 0;
	bool                   dx10_clamp                = false;
	bool                   ieee_mode                 = false;
	bool                   fp16_overflow             = false;
	bool                   fp16_overflow_known       = false;
	// Summary of the parsed color exports. Filled only for admitted Gen5 pixel programs.
	ShaderPixelColorExports color_exports;
	// Guest MRT1 is lowered to Location 0 Index 1 for blend0's SRC1 factors.
	bool                   dual_source_blend         = false;
	// Immutable diagnostic configuration resolved once at the draw boundary.
	ShaderFragmentTapConfig fragment_tap;
	// Immutable host-only aggregate selection resolved at the draw boundary.
	// The renderer assigns the descriptor set only after both stage layouts are known.
	ShaderPixelInput0ProbeConfig input0_probe;
	uint32_t                     input0_probe_descriptor_set = kVertexClipProbeInvalidDescriptorSet;
	// Preferred width for wave-sensitive lowering. native_wave may prove a
	// smaller physical subgroup valid; architectural width always comes from
	// native_wave.guest_wave_size, never from a host-size selection.
	uint32_t               required_subgroup_size    = 0;
	ShaderNativeWaveInfo    native_wave;
	ShaderBindResources    bind;

	[[nodiscard]] bool FrontFaceEnabled() const
	{
		return (system_input_enable & system_input_address & (1u << 12u)) != 0;
	}
	// ANCILLARY_ENA: bits 16..26 of the VGPR hold the render-target array index.
	[[nodiscard]] bool AncillaryEnabled() const
	{
		return (system_input_enable & system_input_address & (1u << 13u)) != 0;
	}
};
// The shader input information of one direct draw, prepared ahead of its recording.
struct PreparedDrawInputs
{
	// For a geometry pass, `vs` is the host vertex stage that draws the pass output and
	// `geometry_front` the input of the pass itself; otherwise `geometry_front` is null.
	ShaderVertexInputInfo                  vs;
	std::unique_ptr<ShaderVertexInputInfo> geometry_front;
	ShaderPixelInputInfo                   ps {};
	// The shader ids of `vs` and `ps` as prepared. The recording sets the two pixel fields copied
	// below after it takes the inputs, so it reuses the ids only while both keep these values.
	ShaderId               vs_id;
	ShaderId               ps_id;
	RenderHostToGuestScale ids_host_to_guest_scale;
	bool                   ids_dual_source_blend = false;
};

[[nodiscard]] ShaderFragmentTapConfig ShaderResolveFragmentTapConfig(uint64_t code_id, bool indexed, uint32_t guest_count);

enum class ShaderPixelInterpolatorSource
{
	Parameter,
	PerVertex,
	Default
};

struct ShaderPixelInterpolator
{
	ShaderPixelInterpolatorSource source        = ShaderPixelInterpolatorSource::Parameter;
	uint32_t                      location      = 0;
	bool                          flat          = false;
	uint32_t                      default_value = 0;
};

[[nodiscard]] bool     ShaderPixelInputMaskSupported(uint32_t enable_mask, uint32_t address_mask);
[[nodiscard]] bool     ShaderPixelPositionEnabled(uint32_t enable_mask, uint32_t address_mask);
[[nodiscard]] uint32_t ShaderResolvePixelInterpolatorSetting(uint32_t stored_setting, uint32_t written_mask, uint32_t index);
[[nodiscard]] uint32_t ShaderPixelCanonicalInterpolator(const ShaderPixelInputInfo& info, uint32_t index);
[[nodiscard]] bool ShaderDecodePixelInterpolator(uint32_t setting, ShaderPixelInterpolator* interpolator);
[[nodiscard]] float ShaderPixelInterpolatorDefaultComponent(const ShaderPixelInterpolator& interpolator, uint32_t component);
[[nodiscard]] bool ShaderPixelInputActive(const ShaderPixelInputInfo& info, uint32_t index);
[[nodiscard]] uint32_t ShaderPixelSystemInputRegister(const ShaderPixelInputInfo& info, uint32_t field);
void ShaderResolveCustomInterpolation(const ShaderPixelInterpolationUse& use, const ShaderVertexInputInfo& producer, ShaderPixelInputInfo* info);
[[nodiscard]] Vector<uint32_t> ShaderCompileInterpolationGeometry(const ShaderPixelInputInfo& info, bool forward_primitive_id);
[[nodiscard]] Vector<uint32_t> ShaderCompileRectGeometry(uint32_t parameter_count, uint32_t flat_parameters);

struct ShaderSharp
{
	uint16_t offset_dw : 15;
	uint16_t size      : 1;
};

struct ShaderUserData
{
	uint16_t*    direct_resource_offset;
	ShaderSharp* sharp_resource_offset[4];
	uint16_t     eud_size_dw;
	uint16_t     srt_size_dw;
	uint16_t     direct_resource_count;
	uint16_t     sharp_resource_count[4];
};

// Cached scalar flows and memos must correspond to their code stream; EUD descriptor code can differ from general code.
void ShaderParseUsage2(const ShaderUserData* user_data, ShaderParsedUsage* info, ShaderBindResources* bind,
                       const HW::UserSgprInfo& user_sgpr, int user_sgpr_num, const ShaderCode* code = nullptr,
                       int user_data_register_base = 0, bool vertex_resource_types = true, const ShaderCode* eud_descriptor_code = nullptr,
                       const ShaderScalarFlow* cached_code_flow = nullptr, const ShaderScalarFlow* cached_eud_flow = nullptr,
                       const ShaderCodeResourceMemo* code_memo = nullptr, const ShaderCodeResourceMemo* eud_code_memo = nullptr);

[[nodiscard]] bool ShaderGen5EudRequiredEndDwords(const ShaderUserData* user_data, int user_sgpr_num, int eud_pointer_register,
                                                  const ShaderCode* code, int user_data_register_base, uint32_t* required_end_dw,
                                                  const ShaderScalarFlow*       scalar_flow = nullptr,
                                                  const ShaderCodeResourceMemo* memo        = nullptr);
[[nodiscard]] bool ShaderGen5EudExpandEndDwordsForSharpImages(const ShaderUserData* user_data, int user_sgpr_num,
                                                               const uint32_t* eud_snapshot, uint32_t snapshot_dwords,
                                                               uint32_t* required_end_dw);

// Test-only hook invoked between the two guest reads of a Gen5 EUD snapshot.
// Lets focused tests mutate the table mid-capture to prove no descriptor words
// are assembled from two different guest-memory versions.
using ShaderGen5EudSnapshotTestHook = void (*)(void*);
void ShaderSetGen5EudSnapshotTestHook(ShaderGen5EudSnapshotTestHook hook, void* context);

// Gen5 EUD table extent is bounded by the guest metadata field's representation.
constexpr int             SHADER_GEN5_EUD_MAX_DWORDS = std::numeric_limits<uint16_t>::max();
[[nodiscard]] int         ShaderGen5EudOffsetBase(int user_sgpr_num);
[[nodiscard]] uint32_t    ShaderResolveGen5UserSgprCount(uint32_t declared_count, uint32_t written_count, uint16_t eud_size_dw);
// Metadata eud_size_dw is a lower bound; api is the ShaderGet* start index
// (16 + EUD dword offset). Reject spans that exceed the table's representable extent.
[[nodiscard]] inline bool ShaderGen5EudSpanAllowed(int api, int dwords, uint16_t /*eud_size_dw*/)
{
	if (api < 16 || dwords <= 0 || dwords > SHADER_GEN5_EUD_MAX_DWORDS)
	{
		return false;
	}
	return api - 16 <= SHADER_GEN5_EUD_MAX_DWORDS - dwords;
}

struct ShaderRegisterRange
{
	uint16_t start;
	uint16_t end;
};

struct ShaderDrawModifier
{
	uint32_t enbl_start_vertex_offset   : 1;
	uint32_t enbl_start_index_offset    : 1;
	uint32_t enbl_start_instance_offset : 1;
	uint32_t enbl_draw_index            : 1;
	uint32_t enbl_user_vgprs            : 1;
	uint32_t render_target_slice_offset : 3;
	uint32_t fuse_draws                 : 1;
	uint32_t compiler_flags             : 23;
	uint32_t is_default                 : 1;
	uint32_t reserved                   : 31;
};

struct ShaderRegister
{
	uint32_t offset;
	uint32_t value;
};

struct ShaderSpecialRegs
{
	ShaderRegister      ge_cntl;
	ShaderRegister      vgt_shader_stages_en;
	uint32_t            dispatch_modifier;
	ShaderRegisterRange user_data_range;
	ShaderDrawModifier  draw_modifier;
	ShaderRegister      vgt_gs_out_prim_type;
	ShaderRegister      ge_user_vgpr_en;
};

struct ShaderSemantic
{
	uint32_t semantic         : 8;
	uint32_t hardware_mapping : 8;
	uint32_t size_in_elements : 4;
	uint32_t is_f16           : 2;
	uint32_t is_flat_shaded   : 1;
	uint32_t is_linear        : 1;
	uint32_t is_custom        : 1;
	uint32_t static_vb_index  : 1;
	uint32_t static_attribute : 1;
	uint32_t reserved         : 1;
	uint32_t default_value    : 2;
	uint32_t default_value_hi : 2;
};

struct Shader
{
	uint32_t             file_header;
	uint32_t             version;
	ShaderUserData*      user_data;
	const volatile void* code;
	ShaderRegister*      cx_registers;
	ShaderRegister*      sh_registers;
	ShaderSpecialRegs*   specials;
	ShaderSemantic*      input_semantics;
	ShaderSemantic*      output_semantics;
	uint32_t             header_size;
	uint32_t             shader_size;
	uint32_t             embedded_constant_buffer_size_dqw;
	uint32_t             target;
	uint32_t             num_input_semantics;
	uint16_t             scratch_size_dw_per_thread;
	uint16_t             num_output_semantics;
	uint16_t             special_sizes_bytes;
	uint8_t              type;
	uint8_t              num_cx_registers;
	uint8_t              num_sh_registers;
};

struct ShaderMappedData
{
	ShaderUserData* user_data           = nullptr;
	ShaderSemantic* input_semantics     = nullptr;
	uint32_t        num_input_semantics = 0;
	uint32_t        code_size_bytes     = 0;
	uint32_t        scratch_dwords_per_lane = 0;
};

void ShaderInit();
void ShaderMapUserData(uint64_t addr, const ShaderMappedData& data);
// Gen5 fused GS front→back: terminal s_setpc in the front half transfers to a
// separately allocated back half. Record the relationship at fuse time so the
// recompiler can linearize the chain.
[[nodiscard]] bool ShaderRegisterContinuation(uint64_t front_code_addr, uint64_t back_code_addr);
uint64_t ShaderLookupContinuation(uint64_t front_code_addr);
[[nodiscard]] bool ShaderHasTerminalSetpc(const ShaderCode& code);

void                  ShaderCalcBindingIndices(ShaderBindResources* bind);
[[nodiscard]] int32_t ShaderDetectVertexOffsetSgpr(const ShaderCode& code, uint32_t user_data_base, uint32_t user_data_count);
[[nodiscard]] bool    ShaderResolveVertexOffset(uint32_t index_offset, const ShaderVertexInputInfo& input_info,
	                                             int32_t* resolved_offset, int32_t vertex_offset_add = 0);
// Records a host vertex stream starts after the guest buffer base. An embedded
// fetch adds a user-data base vertex to the vertex index in the shader itself
// (v_sad_u32/v_add of the index VGPR); host attribute fetches index by
// gl_VertexIndex, so the stream is shifted instead of the vertex index.
[[nodiscard]] uint32_t ShaderVertexStreamRecordOffset(const ShaderVertexInputInfo& input_info);
[[nodiscard]] bool    ShaderPreventsNoopPixelElision(const ShaderCode& code);
[[nodiscard]] bool    ShaderHasOnlyNullPixelExports(const ShaderCode& code);
ShaderStorageUsage    ShaderGetDirectStorageUsage(const ShaderCode& code, int start_register);
bool                  ShaderCanBindDirectSgpr(const ShaderUserData* user_data, int start_register, HW::UserSgprType type);
void                  ShaderGetInputInfoVS(const HW::VertexShaderInfo* regs, const HW::ShaderRegisters* sh, ShaderVertexInputInfo* info,
                                          const GraphicsGeRawRegister* shader_stages = nullptr);
// Fills a value-initialized ps_info ({}): callers build a fresh one per draw, and
// resetting it again builds and frees a whole temporary input info.
void             ShaderGetInputInfoPS(const HW::PixelShaderInfo* regs, const HW::ShaderRegisters* sh, const ShaderVertexInputInfo* vs_info,
                                      uint32_t cb_target_mask, ShaderPixelInputInfo* ps_info, bool allow_noop_stage_disable = false);
void             ShaderGetInputInfoCS(const HW::ComputeShaderInfo* regs, const HW::ShaderRegisters* sh, uint32_t dispatch_mode,
                                      ShaderComputeInputInfo* info);
void             ShaderDbgDumpInputInfo(const ShaderVertexInputInfo* info);
void             ShaderDbgDumpInputInfo(const ShaderPixelInputInfo* info);
void             ShaderDbgDumpInputInfo(const ShaderComputeInputInfo* info);
ShaderId         ShaderGetIdVS(const HW::VertexShaderInfo* regs, const ShaderVertexInputInfo* input_info);
ShaderId         ShaderGetIdPS(const HW::PixelShaderInfo* regs, const ShaderPixelInputInfo* input_info);
ShaderId         ShaderGetIdCS(const HW::ComputeShaderInfo* regs, const ShaderComputeInputInfo* input_info);
// Renderers call this before ANY pipeline/module cache lookup. Metadata-only
// identity fixtures may omit an owner; Gen5 production may not.
void             ShaderRequireVertexProgram(const HW::VertexShaderInfo* regs, const ShaderVertexInputInfo* input_info);
ShaderCode       ShaderParseVS(const HW::VertexShaderInfo* regs, const HW::ShaderRegisters* sh,
                              const ShaderVertexInputInfo* input_info);
// Standalone diagnostic/parser path. Not a substitute for the bound renderer overload.
ShaderCode       ShaderParseVS(const HW::VertexShaderInfo* regs, const HW::ShaderRegisters* sh);
ShaderCode       ShaderParsePS(const HW::PixelShaderInfo* regs, const HW::ShaderRegisters* sh);
ShaderCode       ShaderParseCS(const HW::ComputeShaderInfo* regs, const HW::ShaderRegisters* sh);
[[nodiscard]] bool ShaderPixelSampleProbeMatchesInstruction(const ShaderCode& code,
	                                                            const ShaderPixelInput0ProbeConfig& config);
[[nodiscard]] bool ShaderPixelMrtProbeMatchesInstruction(const ShaderCode& code,
	                                                         const ShaderPixelInputInfo& input_info,
	                                                         const ShaderPixelInput0ProbeConfig& config);
Vector<uint32_t> ShaderRecompileVS(const ShaderCode& code, const ShaderVertexInputInfo* input_info);
// Host vertex stage of a geometry pull draw (input_info.geometry_pull).
Vector<uint32_t> ShaderCompileGeometryPullVS(const ShaderVertexInputInfo& input_info);
Vector<uint32_t> ShaderRecompilePS(const ShaderCode& code, const ShaderPixelInputInfo* input_info);
Vector<uint32_t> ShaderRecompileCS(const ShaderCode& code, const ShaderComputeInputInfo* input_info);
struct ShaderGeometryComputeInfo;
// Compute pass running the linked merged ES+GS program `code` (SpirvGenerateGeometryComputeSource).
Vector<uint32_t> ShaderRecompileGeometryCS(const ShaderCode& code, const ShaderVertexInputInfo& input_info,
                                           const ShaderGeometryComputeInfo& geometry);
bool             ShaderIsDisabled(uint64_t addr);
bool             ShaderIsDisabled2(uint64_t addr, uint64_t chksum);
void             ShaderDisable(uint64_t id);
void             ShaderInjectDebugPrintf(uint64_t id, const ShaderDebugPrintf& cmd);

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_H_ */
