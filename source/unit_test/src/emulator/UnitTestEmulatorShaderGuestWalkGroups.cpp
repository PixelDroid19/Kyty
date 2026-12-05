#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Log.h"

#include "../../../emulator/src/Graphics/ShaderSpirvInternal.h"
#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"

#include <cstdint>
#include <cstdlib>
#include <vector>

UT_BEGIN(EmulatorShaderGuestWalkGroups);

using namespace Libs::Graphics;

namespace {

// SMEM encoding (RDNA2 Shader ISA, section 12.3): word 0 holds the opcode in [25:18], SDATA in
// [12:6] and SBASE/2 in [5:0]; word 1 holds SOFFSET in [31:25] and the 21-bit OFFSET.
constexpr uint32_t kLoadDword   = 0u;
constexpr uint32_t kBufferLoadDwordx16 = 12u;
constexpr uint32_t kLoadDwordx2 = 1u;
constexpr uint32_t kSoffsetNull = 0x7du;
constexpr uint32_t kSEndpgm     = 0xbf810000u;
// More loads than the walk budget, through fewer distinct offsets than a group may hold.
constexpr uint32_t kLoads   = 430u;
constexpr uint32_t kOffsets = 64u;

void AppendScalarLoad(std::vector<uint32_t>* program, uint32_t opcode, uint32_t sdata, uint32_t sbase, uint32_t offset)
{
	program->push_back((0x3du << 26u) | (opcode << 18u) | (sdata << 6u) | (sbase >> 1u));
	program->push_back((kSoffsetNull << 25u) | offset);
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

uint32_t CountOf(const Core::String8& text, const char* needle)
{
	uint32_t count = 0;
	for (uint32_t at = text.FindIndex(needle); at != Core::STRING8_INVALID_INDEX; at = text.FindIndex(needle, at + 1))
	{
		count++;
	}
	return count;
}

// s[2:3] = a table pointer, then many dword loads from it. Generation exits the process on an
// internal emitter failure, so callers run this in a child process.
int TranslateLoadsThroughOnePointer()
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	const ValidationOn    validation;
	std::vector<uint32_t> program;
	AppendScalarLoad(&program, kLoadDwordx2, 2u, 0u, 0u);
	for (uint32_t load = 0; load < kLoads; load++)
	{
		AppendScalarLoad(&program, kLoadDword, 4u, 2u, 4u * (load % kOffsets));
	}
	program.push_back(kSEndpgm);
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(program.data(), static_cast<uint32_t>(program.size() * sizeof(uint32_t)), &code))
	{
		return 2;
	}
	ShaderComputeInputInfo input {};
	input.threads_num[0]           = 64;
	input.threads_num[1]           = 1;
	input.threads_num[2]           = 1;
	input.bind.device_address_used = true;
	ShaderCalcBindingIndices(&input.bind);
	Spirv spirv;
	spirv.SetCode(code);
	spirv.SetCsInputInfo(&input);
	spirv.GenerateSource();
	const Core::String8 source = spirv.GetSource();
	// The pointer's own load and the group's slot loop walk; the grouped loads do not.
	if (CountOf(source, "OpFunctionCall %ulong %guest_device_address ") > 4u)
	{
		return 3;
	}
	if (CountOf(source, "OpFunctionCall %ulong %guest_device_range ") == 0u)
	{
		return 4;
	}
	Vector<uint32_t> binary;
	Core::String8    error;
	return ShaderToolchain::Run(source, &binary, &error) ? 0 : 5;
}

// s[16:17] = a table pointer with loads through it, then a scalar buffer load from the bound storage
// buffer s[4:7] overwrites s[16:31] through the load helper's output pointers, and more loads follow.
int TranslateGroupBaseWrittenByBufferLoad()
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	const ValidationOn    validation;
	std::vector<uint32_t> program;
	AppendScalarLoad(&program, kLoadDwordx2, 16u, 0u, 0u);
	for (uint32_t load = 0; load < kLoads; load++)
	{
		AppendScalarLoad(&program, kLoadDword, 40u, 16u, 4u * (load % kOffsets));
	}
	AppendScalarLoad(&program, kBufferLoadDwordx16, 16u, 4u, 128u);
	for (uint32_t load = 0; load < kOffsets; load++)
	{
		AppendScalarLoad(&program, kLoadDword, 40u, 16u, 4u * load);
	}
	program.push_back(kSEndpgm);
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(program.data(), static_cast<uint32_t>(program.size() * sizeof(uint32_t)), &code))
	{
		return 2;
	}
	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 64;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.device_address_used               = true;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 4;
	ShaderCalcBindingIndices(&input.bind);
	Spirv spirv;
	spirv.SetCode(code);
	spirv.SetCsInputInfo(&input);
	spirv.GenerateSource();
	const Core::String8 source = spirv.GetSource();
	// The group walks its new base after the helper wrote it.
	const uint32_t write = source.FindIndex("OpFunctionCall %void %sbuffer_load_dword_16 ");
	if (write == Core::STRING8_INVALID_INDEX)
	{
		return 3;
	}
	if (source.FindIndex("OpFunctionCall %ulong %guest_device_range ", write) == Core::STRING8_INVALID_INDEX)
	{
		return 4;
	}
	Vector<uint32_t> binary;
	Core::String8    error;
	return ShaderToolchain::Run(source, &binary, &error) ? 0 : 5;
}

} // namespace

// Checks that the grouped module assembles and passes the SPIR-V validator; the loaded values need a device run.
TEST(EmulatorShaderGuestWalkGroups, LoadsThroughOnePointerShareItsTranslation)
{
	EXPECT_EXIT(std::_Exit(TranslateLoadsThroughOnePointer()), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorShaderGuestWalkGroups, AHelperWriteOfTheBaseWalksTheGroupAgain)
{
	EXPECT_EXIT(std::_Exit(TranslateGroupBaseWrittenByBufferLoad()), ::testing::ExitedWithCode(0), "");
}

UT_END();
