#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Log.h"

#include "../../../emulator/src/Graphics/ShaderSpirvInternal.h"
#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"

#include <array>
#include <cstdint>
#include <cstdlib>

UT_BEGIN(EmulatorShaderLaneScratch);

using namespace Libs::Graphics;

namespace {

// FLAT encodings (RDNA2 Shader ISA, section 12.18): word 0 holds the opcode in [24:18],
// SEG in [15:14], LDS in bit 13 and the 12-bit OFFSET; word 1 holds VDST in [31:24],
// SADDR in [22:16], DATA in [15:8] and ADDR in [7:0].
constexpr uint32_t kSegmentFlat    = 0u;
constexpr uint32_t kSegmentScratch = 1u;
constexpr uint32_t kSaddrOff       = 0x7fu;
constexpr uint32_t kLoadDword      = 12u;
constexpr uint32_t kStoreDword     = 28u;
constexpr uint32_t kSEndpgm        = 0xbf810000u;
// s_mov_b64 vcc, src_shared_base and s_mov_b64 s[22:23], src_private_base (SOP1 opcode 4).
constexpr uint32_t kMovSharedBase  = 0xbeea04ebu;
constexpr uint32_t kMovPrivateBase = 0xbe9604edu;

#if defined(_WIN32)
constexpr int kRejectedExit = 321;
#else
constexpr int kRejectedExit = 65;
#endif

uint32_t FlatWord0(uint32_t opcode, uint32_t segment, uint32_t offset)
{
	return 0xdc000000u | (opcode << 18u) | (segment << 14u) | (offset & 0xfffu);
}

uint32_t FlatWord1(uint32_t vdst, uint32_t data, uint32_t vaddr, uint32_t saddr = kSaddrOff)
{
	return (vdst << 24u) | (saddr << 16u) | (data << 8u) | vaddr;
}

// s_setreg_b32 hwreg(id, 0, 32), s<sgpr>: SOPK opcode 19, SIMM16 = {size-1, offset, id}.
uint32_t SetregWord(uint32_t id, uint32_t sgpr)
{
	return 0xb0000000u | (19u << 23u) | (sgpr << 16u) | (31u << 11u) | id;
}

void InitializeConfig()
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
}

class ValidationOn final: public Config::ConfigSource
{
public:
	ValidationOn() { Config::Load(*this); }
	bool         Has(const Core::String& key) const override { return key == U"ShaderValidationEnabled"; }
	int64_t      GetInteger(const Core::String&) const override { return 0; }
	bool         GetBool(const Core::String&) const override { return true; }
	Core::String GetString(const Core::String&) const override { return {}; }
};

void ParseOrDie(const std::array<uint32_t, 2>& program)
{
	InitializeConfig();
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	(void)ShaderTryParseBounded(program.data(), sizeof(program), &code);
}

// The traversal-stack shape: a FLAT push and a scratch pop. Generation exits the process
// on an internal emitter failure, so callers run this in a child process.
bool AssemblePushAndPop()
{
	InitializeConfig();
	const ValidationOn            validation;
	const std::array<uint32_t, 9> program = {kMovSharedBase,
	                                         kMovPrivateBase,
	                                         SetregWord(20u, 96u),
	                                         SetregWord(21u, 97u),
	                                         FlatWord0(kStoreDword, kSegmentFlat, 0u),
	                                         FlatWord1(0u, 4u, 7u),
	                                         FlatWord0(kLoadDword, kSegmentScratch, 0u),
	                                         FlatWord1(5u, 0u, 1u),
	                                         kSEndpgm};
	ShaderCode                    code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(program.data(), sizeof(program), &code))
	{
		return false;
	}
	ShaderComputeInputInfo input {};
	input.threads_num[0]                   = 32;
	input.threads_num[1]                   = 1;
	input.threads_num[2]                   = 1;
	input.lds_dwords                       = 64;
	input.scratch_dwords                   = 48;
	input.wave_layout.guest_wave_size      = 32;
	input.wave_layout.native_subgroup_size = 32;
	input.bind.device_address_used         = true;
	input.bind.device_store_used           = true;
	ShaderCalcBindingIndices(&input.bind);
	Spirv spirv;
	spirv.SetCode(code);
	spirv.SetCsInputInfo(&input);
	spirv.GenerateSource();
	Vector<uint32_t> binary;
	Core::String8    error;
	return ShaderToolchain::Run(spirv.GetSource(), &binary, &error);
}

} // namespace

TEST(EmulatorShaderLaneScratch, DecodesScratchLoadAndFlatStoreOperands)
{
	InitializeConfig();
	// Scratch OFFSET 0xffc is -4 (signed); the FLAT OFFSET stays unsigned.
	const std::array<uint32_t, 5> program = {FlatWord0(kLoadDword, kSegmentScratch, 0xffcu), FlatWord1(5u, 0u, 1u),
	                                         FlatWord0(kStoreDword, kSegmentFlat, 0x800u), FlatWord1(0u, 4u, 7u), kSEndpgm};
	ShaderCode                    code;
	code.SetType(ShaderType::Compute);
	ASSERT_TRUE(ShaderTryParseBounded(program.data(), sizeof(program), &code));
	ASSERT_TRUE(code.GetInstructions().Size() == 3u);
	const auto& load = code.GetInstructions().At(0);
	EXPECT_TRUE(load.type == ShaderInstructionType::ScratchLoadDword);
	EXPECT_TRUE(load.dst.register_id == 5 && load.dst.size == 1);
	EXPECT_TRUE(load.src_num == 1 && load.src[0].register_id == 1 && load.src[0].size == 1);
	EXPECT_TRUE(load.flat_offset == -4);
	const auto& store = code.GetInstructions().At(1);
	EXPECT_TRUE(store.type == ShaderInstructionType::FlatStoreDword);
	EXPECT_TRUE(store.dst.type == ShaderOperandType::Unknown);
	EXPECT_TRUE(store.src_num == 2);
	EXPECT_TRUE(store.src[0].register_id == 7 && store.src[0].size == 2);
	EXPECT_TRUE(store.src[1].register_id == 4 && store.src[1].size == 1);
	EXPECT_TRUE(store.flat_offset == 0x800);
}

TEST(EmulatorShaderLaneScratch, SetregOfFlatScratchDefinesNothing)
{
	InitializeConfig();
	const std::array<uint32_t, 3> program = {SetregWord(20u, 96u), SetregWord(21u, 97u), kSEndpgm};
	ShaderCode                    code;
	code.SetType(ShaderType::Compute);
	ASSERT_TRUE(ShaderTryParseBounded(program.data(), sizeof(program), &code));
	ASSERT_TRUE(code.GetInstructions().Size() == 3u);
	for (uint32_t index = 0; index < 2u; index++)
	{
		const auto& setreg = code.GetInstructions().At(index);
		EXPECT_TRUE(setreg.dst.type == ShaderOperandType::Unknown);
		EXPECT_TRUE(setreg.src_num == 1 && setreg.src[0].type == ShaderOperandType::LiteralConstant);
	}
}

TEST(EmulatorShaderLaneScratch, DecodesApertureBasesAsSixtyFourBitSources)
{
	InitializeConfig();
	const std::array<uint32_t, 3> program = {kMovSharedBase, kMovPrivateBase, kSEndpgm};
	ShaderCode                    code;
	code.SetType(ShaderType::Compute);
	ASSERT_TRUE(ShaderTryParseBounded(program.data(), sizeof(program), &code));
	ASSERT_TRUE(code.GetInstructions().Size() == 3u);
	for (uint32_t index = 0; index < 2u; index++)
	{
		const auto& source = code.GetInstructions().At(index).src[0];
		EXPECT_TRUE(source.type == ShaderOperandType::MemoryAperture);
		EXPECT_TRUE(source.register_id == (index == 0 ? 235 : 237));
		EXPECT_TRUE(source.size == 2);
	}
}

TEST(EmulatorShaderLaneScratch, RejectsOtherHardwareRegistersAndScratchForms)
{
	// MODE (1) changes rounding; a SADDR scratch address and a scratch store are not modelled.
	const std::array<uint32_t, 2> cases[] = {
	    {SetregWord(1u, 96u), kSEndpgm},
	    {FlatWord0(kLoadDword, kSegmentScratch, 0u), FlatWord1(5u, 0u, 1u, 4u)},
	    {FlatWord0(kStoreDword, kSegmentScratch, 0u), FlatWord1(0u, 4u, 1u)},
	};
	for (const auto& program: cases)
	{
		EXPECT_EXIT(ParseOrDie(program), ::testing::ExitedWithCode(kRejectedExit), "");
	}
}

// Checks that the module assembles and passes the SPIR-V validator; the routed values need a device run.
TEST(EmulatorShaderLaneScratch, EmitsModuleThatAssemblesForPushAndPop)
{
	EXPECT_EXIT(std::_Exit(AssemblePushAndPop() ? 0 : 3), ::testing::ExitedWithCode(0), "");
}

UT_END();
