#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/FragmentTransportCapture.h"
#include "Emulator/Graphics/FragmentTransportResolve.h"
#include "Emulator/Graphics/FragmentTransportShade.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "NggPassthroughFixture.h"

#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"

#include <cstdint>

UT_BEGIN(EmulatorFragmentTransport);

using namespace Libs::Graphics;

namespace {

using namespace NggFixture;

// The production path assembles these modules with the guest program's real
// lane packing. Force the same validation here so an incomplete interface or a
// packed offset that does not match the record fails the suite instead of the
// driver.
class ScopedShaderValidation final: public Config::ConfigSource
{
public:
	ScopedShaderValidation(): m_previous(Config::ShaderValidationEnabled()) { Config::Load(*this); }
	~ScopedShaderValidation() override
	{
		m_enabled = m_previous;
		Config::Load(*this);
	}
	bool         Has(const Core::String& key) const override { return key == U"ShaderValidationEnabled"; }
	int64_t      GetInteger(const Core::String&) const override { return 0; }
	bool         GetBool(const Core::String&) const override { return m_enabled; }
	Core::String GetString(const Core::String&) const override { return {}; }

private:
	bool m_previous;
	bool m_enabled = true;
};

ShaderInstruction Interpolation(ShaderInstructionType type, uint32_t destination, uint32_t attribute, uint32_t channel)
{
	ShaderInstruction instruction {};
	instruction.type               = type;
	instruction.format             = ShaderInstructionFormat::VdstVsrcAttrChan;
	instruction.dst.type           = ShaderOperandType::Vgpr;
	instruction.dst.register_id    = static_cast<int>(destination);
	instruction.dst.size           = 1;
	instruction.src[0].type        = ShaderOperandType::Vgpr;
	instruction.src[0].register_id = 0;
	instruction.src[0].size        = 1;
	instruction.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	instruction.src[1].constant.u  = attribute;
	instruction.src[2].type        = ShaderOperandType::IntegerInlineConstant;
	instruction.src[2].constant.u  = channel;
	instruction.src_num            = 3;
	return instruction;
}

void SplitShadeModuleValidates()
{
	ScopedShaderValidation validation;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(Interpolation(ShaderInstructionType::VInterpP1F32, 0, 0, 0));
	code.GetInstructions().Add(Interpolation(ShaderInstructionType::VInterpP2F32, 1, 0, 0));
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo pixel {};
	pixel.input_num = 1;

	for (const uint32_t part_lanes: {8u, 16u, 32u})
	{
		Vector<uint32_t> binary;
		String8          error;
		Check(FragmentTransportBuildShadeModule(code, pixel, 0u, 0u, part_lanes, &binary, &error), error.c_str());
		Check(binary.Size() > 8u, "split shade module has code");
	}
}

// A compressed export reads each half pair either from the packed-half shadow or
// from the plain VGPR; a plain VGPR pair must not drop what the export emitted before it.
void SplitShadeCompressedExportValidates()
{
	ScopedShaderValidation validation;

	Vector<uint32_t> words;
	words.Add(0x7e0002f2u); // v_mov_b32 v0, 1.0
	words.Add(0x7e0202f2u); // v_mov_b32 v1, 1.0
	words.Add(0xf8001c0fu); // exp mrt0, v0, v1, compr, vm, done, en:0xf
	words.Add(0x00000100u);
	words.Add(0xbf810000u); // s_endpgm
	for (uint32_t pad = 0; pad < 64u; ++pad)
	{
		words.Add(0xbf9f0000u); // s_code_end
	}
	ShaderCode code;
	Check(ShaderTryParseBounded(words.GetDataConst(), words.Size() * 4u, &code), "program parses");
	code.SetType(ShaderType::Pixel);

	ShaderPixelInputInfo pixel {};
	pixel.target_output_mode[0] = 4u;

	for (const uint32_t part_lanes: {8u, 16u, 32u})
	{
		Vector<uint32_t> binary;
		String8          error;
		Check(FragmentTransportBuildShadeModule(code, pixel, 0u, 0u, part_lanes, &binary, &error), error.c_str());
		Check(binary.Size() > 8u, "split shade module has code");
	}
}

// A transported pixel ds_append runs under the architectural EXEC of the split
// guest wave; after CMPX narrows it the module still assembles and validates.
void SplitShadeGdsAppendValidates()
{
	ScopedShaderValidation validation;

	Vector<uint32_t> words;
	words.Add(0xbe8e030eu); // s_mov_b32 s14, s14 materializes the bound GDS pointer SGPR
	words.Add(0xbefc0380u); // s_mov_b32 m0, 0
	words.Add(0x7e040300u); // v_mov_b32 v2, v0
	words.Add(0x7e020281u); // v_mov_b32 v1, 1
	words.Add(0x7da40300u); // v_cmpx_eq_u32 vcc, v0, v1
	words.Add(0xd8fa0000u); // ds_append v2, gds
	words.Add(0x02000000u);
	words.Add(0xbf810000u); // s_endpgm
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	Check(ShaderTryParseBounded(words.GetDataConst(), words.Size() * 4u, &code), "program parses");

	ShaderPixelInputInfo pixel {};
	pixel.bind.gds_pointers.pointers_num      = 1;
	pixel.bind.gds_pointers.start_register[0] = 14;
	ShaderCalcBindingIndices(&pixel.bind);

	for (const uint32_t part_lanes: {8u, 16u, 32u})
	{
		Vector<uint32_t> binary;
		String8          error;
		Check(FragmentTransportBuildShadeModule(code, pixel, 0u, 0u, part_lanes, &binary, &error), error.c_str());
		Check(binary.Size() > 8u, "split shade module has code");
	}
}

void ResolveModuleValidates()
{
	ScopedShaderValidation validation;

	for (bool depth_export: {false, true})
	{
		// The parameters follow the guest vertex stage's push data in the shared block.
		const auto source = FragmentTransport::GenerateResolveSource(2u, 64u, 0x00000033u, depth_export);
		Check(!source.StartsWith("OpKyty"), "resolve source is generated");
		Check(source.ContainsStr("OpMemberDecorate %TransportParameters 0 Offset 64\n") &&
		          source.ContainsStr("OpMemberDecorate %TransportParameters 6 Offset 88\n"),
		      "resolve parameters start at the requested push offset");

		Vector<uint32_t> binary;
		String8          error;
		Check(ShaderToolchain::Run(source, &binary, &error), error.c_str());
		Check(binary.Size() > 8u, "resolve module has code");
	}
}

void LaneWordsFollowInterpolatorSource()
{
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(Interpolation(ShaderInstructionType::VInterpP1F32, 0, 1, 0));
	code.GetInstructions().Add(Interpolation(ShaderInstructionType::VInterpP2F32, 1, 1, 0));
	ShaderInstruction move = Interpolation(ShaderInstructionType::VInterpMovF32, 2, 1, 3);
	move.src[0].type       = ShaderOperandType::IntegerInlineConstant;
	move.src[0].constant.u = 0;
	move.src[0].size       = 0;
	code.GetInstructions().Add(move);

	ShaderPixelInputInfo pixel {};
	pixel.input_num = 2;
	const uint32_t base = 1u + FragmentTransportInitialVgprs(pixel);
	Check(FragmentTransportLaneWords(code, pixel) == base + 4u, "a parameter v_interp_mov shares the interpolated slot");

	pixel.custom_interpolation.per_vertex_inputs = 1u << 1u;
	Check(FragmentTransportLaneWords(code, pixel) == base + 16u, "a per-vertex v_interp_mov stores three vertices");
}

// v_interp_p1/p2 of attr0 channel `channel` from the barycentric pair starting at `bary`.
void AddInterpolatedChannel(ShaderCode* code, uint32_t destination, uint32_t bary, uint32_t channel)
{
	for (auto type: {ShaderInstructionType::VInterpP1F32, ShaderInstructionType::VInterpP2F32})
	{
		ShaderInstruction instruction = Interpolation(type, destination, 0, channel);
		instruction.src[0].register_id = static_cast<int>(bary + (type == ShaderInstructionType::VInterpP2F32 ? 1u : 0u));
		instruction.pc                 = 4u * static_cast<uint32_t>(code->GetInstructions().Size());
		code->GetInstructions().Add(instruction);
	}
}

void CaptureInterpolatesEachChannelAtItsOwnLocation()
{
	ScopedShaderValidation validation;

	// Hardware lets each V_INTERP_P1 pick its barycentrics: one channel at the pixel centre (v0:v1), the others at
	// the centroid (v2:v3). A third pair at linear centre (v4:v5) changes the perspective mode and stays refused.
	ShaderPixelInputInfo pixel {};
	pixel.input_num            = 1;
	pixel.system_input_enable  = 0x26u;
	pixel.system_input_address = 0x26u;
	for (uint32_t field: {1u, 2u, 5u})
	{
		pixel.custom_interpolation.barycentric_locations[field] = field;
	}
	ShaderFragmentComputeInfo transport {};
	transport.initial_vgpr_count = 6u;
	for (uint32_t linear = 0; linear < 2u; ++linear)
	{
		ShaderCode code;
		code.SetType(ShaderType::Pixel);
		AddInterpolatedChannel(&code, 8u, 2u, 0u);
		AddInterpolatedChannel(&code, 9u, 2u, 1u);
		AddInterpolatedChannel(&code, 10u, linear != 0u ? 4u : 0u, 2u);
		const auto source = FragmentTransport::GenerateCaptureSource(code, pixel, transport);
		if (linear != 0u)
		{
			Check(source.StartsWith("OpKyty"), "a channel in another perspective mode has no capture form");
			continue;
		}
		Check(!source.StartsWith("OpKyty"), source.c_str());
		Vector<uint32_t> binary;
		String8          error;
		Check(ShaderToolchain::Run(source, &binary, &error), error.c_str());
	}
}

void CaptureReadsTheAncillaryLayer()
{
	ScopedShaderValidation validation;

	// Perspective centre in v0:v1, ANCILLARY (render-target array index) in v2.
	ShaderPixelInputInfo pixel {};
	pixel.input_num            = 1;
	pixel.system_input_enable  = 0x2002u;
	pixel.system_input_address = 0x2002u;
	pixel.custom_interpolation.barycentric_locations[1] = 1u;
	ShaderFragmentComputeInfo transport {};
	transport.initial_vgpr_count = 3u;
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	AddInterpolatedChannel(&code, 8u, 0u, 0u);
	const auto source = FragmentTransport::GenerateCaptureSource(code, pixel, transport);
	Check(!source.StartsWith("OpKyty"), source.c_str());
	Vector<uint32_t> binary;
	String8          error;
	Check(ShaderToolchain::Run(source, &binary, &error), error.c_str());
}

void LaneWordsPackOnlyObservedForms()
{
	ScopedShaderValidation validation;

	ShaderCode parameter_code;
	parameter_code.SetType(ShaderType::Pixel);
	parameter_code.GetInstructions().Add(Interpolation(ShaderInstructionType::VInterpP1F32, 0, 0, 0));

	ShaderPixelInputInfo pixel {};
	pixel.input_num = 1;
	const auto parameter_words = FragmentTransportLaneWords(parameter_code, pixel);
	Check(parameter_words == 1u + FragmentTransportInitialVgprs(pixel) + 4u, "one interpolated parameter costs four words");

	ShaderCode raw_code;
	raw_code.SetType(ShaderType::Pixel);
	ShaderInstruction move = Interpolation(ShaderInstructionType::VInterpMovF32, 0, 0, 0);
	move.src[0].type       = ShaderOperandType::IntegerInlineConstant;
	move.src[0].constant.u = 0;
	move.src[0].size       = 0;
	raw_code.GetInstructions().Add(move);
	pixel.custom_interpolation.per_vertex_inputs = 1u << 0u;
	const auto raw_words = FragmentTransportLaneWords(raw_code, pixel);
	Check(raw_words == 1u + FragmentTransportInitialVgprs(pixel) + 12u, "one per-vertex v_interp_mov source costs twelve words");
}

} // namespace

TEST(EmulatorFragmentTransport, SplitShadeModuleValidates)
{
	ASSERT_EXIT(([] { Initialize(); SplitShadeModuleValidates(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, SplitShadeCompressedExportValidates)
{
	ASSERT_EXIT(([] { Initialize(); SplitShadeCompressedExportValidates(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, SplitShadeGdsAppendValidates)
{
	ASSERT_EXIT(([] { Initialize(); SplitShadeGdsAppendValidates(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, ResolveModuleValidates)
{
	ASSERT_EXIT(([] { Initialize(); ResolveModuleValidates(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, CaptureInterpolatesEachChannelAtItsOwnLocation)
{
	ASSERT_EXIT(([] { Initialize(); CaptureInterpolatesEachChannelAtItsOwnLocation(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, CaptureReadsTheAncillaryLayer)
{
	ASSERT_EXIT(([] { Initialize(); CaptureReadsTheAncillaryLayer(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, LaneWordsPackOnlyObservedForms)
{
	ASSERT_EXIT(([] { Initialize(); LaneWordsPackOnlyObservedForms(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorFragmentTransport, LaneWordsFollowInterpolatorSource)
{
	ASSERT_EXIT(([] { Initialize(); LaneWordsFollowInterpolatorSource(); std::_Exit(0); })(), ::testing::ExitedWithCode(0), "");
}

UT_END();
