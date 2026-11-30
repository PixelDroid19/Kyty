#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"
#include "Emulator/Log.h"

#include <initializer_list>

UT_BEGIN(EmulatorShaderNarrowOps);

using namespace Libs::Graphics;

// SAD, division helpers, 8/16-bit DS and MUBUF accesses: each program decodes from its
// RDNA2 encoding, lowers through its own emitter and passes SPIR-V validation.

static constexpr uint32_t kEnd = 0xbf810000u;

static void InitializeConfig()
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
}

// VOP3 operands are 9-bit source codes: 256 + n is VGPR n, 106 is VCC_LO.
static constexpr uint32_t Vop3Word0(uint32_t op, uint32_t vdst, uint32_t sdst = 0u)
{
	return 0xd4000000u | (op << 16u) | (sdst << 8u) | vdst;
}
static constexpr uint32_t Vop3Word1(uint32_t src0, uint32_t src1, uint32_t src2)
{
	return src0 | (src1 << 9u) | (src2 << 18u);
}
static constexpr uint32_t V(uint32_t n)
{
	return 256u + n;
}
static constexpr uint32_t DsWord0(uint32_t op, uint32_t offset)
{
	return 0xd8000000u | (op << 18u) | offset;
}
static constexpr uint32_t DsWord1(uint32_t addr, uint32_t data0, uint32_t vdst)
{
	return addr | (data0 << 8u) | (vdst << 24u);
}
// OFFEN form, V# s[8:11], SOFFSET inline 0.
static constexpr uint32_t MubufWord0(uint32_t op)
{
	return 0xe0000000u | (op << 18u) | (1u << 12u);
}
static constexpr uint32_t MubufWord1(uint32_t vaddr, uint32_t vdata)
{
	return vaddr | (vdata << 8u) | (2u << 16u) | (128u << 24u);
}

static bool Validate(const String8& source, String8* error)
{
	class ValidationConfig final: public Config::ConfigSource
	{
	public:
		explicit ValidationConfig(bool enabled): m_enabled(enabled) {}
		bool Has(const Core::String& key) const override { return key == U"ShaderValidationEnabled"; }
		int64_t GetInteger(const Core::String&) const override { return 0; }
		bool GetBool(const Core::String&) const override { return m_enabled; }
		Core::String GetString(const Core::String&) const override { return {}; }

	private:
		bool m_enabled;
	};
	const ValidationConfig restore(Config::ShaderValidationEnabled());
	Config::Load(ValidationConfig(true));
	Vector<uint32_t> binary;
	const bool       valid = ShaderToolchain::Run(source, &binary, error) && !binary.IsEmpty();
	Config::Load(restore);
	return valid;
}

static ShaderCode Parse(const uint32_t* words, uint32_t bytes)
{
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	EXPECT_TRUE(ShaderTryParseBounded(words, bytes, &code));
	return code;
}

static ShaderComputeInputInfo ComputeInput(uint32_t lds_dwords, bool storage)
{
	ShaderComputeInputInfo input {};
	input.threads_num[0] = 64;
	input.threads_num[1] = input.threads_num[2] = 1;
	input.lds_dwords     = lds_dwords;
	if (storage)
	{
		input.bind.storage_buffers.buffers_num       = 1;
		input.bind.storage_buffers.start_register[0] = 8;
		input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
	}
	ShaderCalcBindingIndices(&input.bind);
	return input;
}

static void ExpectTypes(const ShaderCode& code, std::initializer_list<ShaderInstructionType> types)
{
	ASSERT_EQ(code.GetInstructions().Size(), types.size() + 1u);
	uint32_t index = 0;
	for (const auto type: types)
	{
		EXPECT_EQ(code.GetInstructions().At(index++).type, type);
	}
}

static void ExpectEmitted(const String8& source, std::initializer_list<const char*> markers)
{
	for (const char* marker: markers)
	{
		EXPECT_NE(source.FindIndex(marker), Core::STRING8_INVALID_INDEX) << marker;
	}
}

TEST(EmulatorShaderNarrowOps, SadFamilyLowersEveryByteAndHalf)
{
	InitializeConfig();
	const uint32_t words[] = {Vop3Word0(0x15a, 1), Vop3Word1(V(2), V(3), V(4)), Vop3Word0(0x15b, 5), Vop3Word1(V(2), V(3), V(4)),
	                          Vop3Word0(0x15c, 6), Vop3Word1(V(2), V(3), V(4)), Vop3Word0(0x171, 7), Vop3Word1(V(2), V(3), V(4)),
	                          kEnd};
	const auto     code    = Parse(words, sizeof(words));
	ExpectTypes(code, {ShaderInstructionType::VSadU8, ShaderInstructionType::VSadHiU8, ShaderInstructionType::VSadU16,
	                   ShaderInstructionType::VMsadU8});
	const auto input  = ComputeInput(0, false);
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ExpectEmitted(source, {"%sd3_0 = OpFunctionCall %uint %abs_diff", "%sh_1 = OpShiftLeftLogical %uint %ss_1",
	                       "%sd1_2 = OpFunctionCall %uint %abs_diff", "%sm3_3 = OpSelect"});
	EXPECT_EQ(source.FindIndex("%sd2_2"), Core::STRING8_INVALID_INDEX);
	String8 error;
	EXPECT_TRUE(Validate(source, &error)) << error.c_str();
}

TEST(EmulatorShaderNarrowOps, DivisionSequenceLowersScaleFmasAndFixup)
{
	InitializeConfig();
	// v_div_scale_f32 v1, vcc_lo, v2, v2, v3; v_div_fmas_f32 v4, v1, v5, v6; v_div_fixup_f32 v7, v4, v2, v3
	const uint32_t words[] = {Vop3Word0(0x16d, 1, 106), Vop3Word1(V(2), V(2), V(3)), Vop3Word0(0x16f, 4),
	                          Vop3Word1(V(1), V(5), V(6)),      Vop3Word0(0x15f, 7),  Vop3Word1(V(4), V(2), V(3)),
	                          kEnd};
	const auto     code    = Parse(words, sizeof(words));
	ExpectTypes(code, {ShaderInstructionType::VDivScaleF32, ShaderInstructionType::VDivFmasF32, ShaderInstructionType::VDivFixupF32});
	EXPECT_EQ(code.GetInstructions().At(0).dst2.type, ShaderOperandType::VccLo);
	const auto input  = ComputeInput(0, false);
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ExpectEmitted(source, {"%dv_flag_out_0 = OpSelect %uint", "%dv_q_den_0 = OpLogicalAnd", "Ldexp %dv_fma_1 %dv_pow_1",
	                       "%dv_r5_2 = OpSelect %uint %dv_n_nan_2"});
	String8 error;
	EXPECT_TRUE(Validate(source, &error)) << error.c_str();
}

TEST(EmulatorShaderNarrowOps, LdsByteAndHalfAccessesMergeIntoTheirDword)
{
	InitializeConfig();
	// ds_write_b8 v2, v3 offset:1; ds_write_b16 v2, v3 offset:6; ds_read_i8 v4, v2 offset:1; ds_read_u16 v5, v2 offset:6
	const uint32_t words[] = {DsWord0(0x1e, 1), DsWord1(2, 3, 0), DsWord0(0x1f, 6), DsWord1(2, 3, 0),
	                          DsWord0(0x39, 1), DsWord1(2, 0, 4), DsWord0(0x3c, 6), DsWord1(2, 0, 5), kEnd};
	const auto     code    = Parse(words, sizeof(words));
	ExpectTypes(code, {ShaderInstructionType::DsWriteB8, ShaderInstructionType::DsWriteB16, ShaderInstructionType::DsReadI8,
	                   ShaderInstructionType::DsReadU16});
	const auto input  = ComputeInput(16, false);
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ExpectEmitted(source, {"%lds_seen_0 = OpAtomicCompareExchange %uint %lds_ptr_0", "%lds_seen_1 = OpAtomicCompareExchange %uint %lds_ptr_1",
	                       "%lds_field_2 = OpBitFieldSExtract", "%lds_field_3 = OpBitFieldUExtract"});
	String8 error;
	EXPECT_TRUE(Validate(source, &error)) << error.c_str();
}

TEST(EmulatorShaderNarrowOps, BufferByteAndShortAccessesUseTheRawAddress)
{
	InitializeConfig();
	// buffer_store_byte v1, v0, s[8:11], 0 offen; buffer_store_short v1, ...; buffer_load_sbyte v3, ...;
	// buffer_load_sshort v4, ...
	const uint32_t words[] = {MubufWord0(0x18), MubufWord1(0, 1), MubufWord0(0x1a), MubufWord1(0, 1), MubufWord0(0x09),
	                          MubufWord1(0, 3), MubufWord0(0x0b), MubufWord1(0, 4), kEnd};
	const auto     code    = Parse(words, sizeof(words));
	ExpectTypes(code, {ShaderInstructionType::BufferStoreByte, ShaderInstructionType::BufferStoreShort,
	                   ShaderInstructionType::BufferLoadSbyte, ShaderInstructionType::BufferLoadSshort});
	const auto input  = ComputeInput(0, true);
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ExpectEmitted(source, {"%gen5_narrow_store_0_0 = OpFunctionCall %void %gen5_buffer_store_words",
	                       "%gen5_narrow_store_1_0 = OpFunctionCall %void %gen5_buffer_store_words", "%gen5_raw_ubyte_result_2_0 = OpBitFieldSExtract",
	                       "%gen5_raw_ushort_result_3_0 = OpBitFieldSExtract"});
	String8 error;
	EXPECT_TRUE(Validate(source, &error)) << error.c_str();
}

UT_END();
