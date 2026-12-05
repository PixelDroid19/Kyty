#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderScalarLiveness.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Log.h"
#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"
#include "../../../emulator/src/Graphics/ShaderStorageAnalysis.h"

#include <array>
#include <cstdlib>
#include <map>
#include <vector>

UT_BEGIN(EmulatorShaderResourcePointers);

using namespace Libs::Graphics;

static ShaderBindResources ParseVertexFetchPointers(ShaderParsedUsage* usage, HW::UserSgprInfo* user_sgpr)
{
	std::array<uint16_t, 11> offsets;
	offsets.fill(0xffffu);
	offsets[8]  = 4; // Descriptor-table pointer, not a four-word V#.
	offsets[10] = 6; // Attribute-table pointer.
	ShaderUserData data {};
	data.direct_resource_offset = offsets.data();
	data.direct_resource_count  = offsets.size();
	for (uint32_t word = 0; word < 8u; ++word)
	{
		user_sgpr->value[word] = 0x10203040u + word;
	}
	ShaderBindResources bind {};
	ShaderParseUsage2(&data, usage, &bind, *user_sgpr, 8, nullptr, 8);
	return bind;
}

TEST(EmulatorShaderResourcePointers, NggFetchTablePointersRemainDirectApiWords)
{
	ShaderParsedUsage usage {};
	HW::UserSgprInfo user_sgpr {};
	const auto bind = ParseVertexFetchPointers(&usage, &user_sgpr);
	EXPECT_TRUE(usage.vertex_buffer);
	EXPECT_TRUE(usage.vertex_attrib);
	EXPECT_EQ(usage.vertex_buffer_reg, 4);
	EXPECT_EQ(usage.vertex_attrib_reg, 6);
	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	ASSERT_EQ(bind.direct_sgprs.sgprs_num, 8);
	for (int word = 0; word < 8; ++word)
	{
		EXPECT_EQ(bind.direct_sgprs.start_register[word], word);
		EXPECT_EQ(bind.direct_sgprs.sgprs[word].field, user_sgpr.value[word]);
		EXPECT_FALSE(bind.direct_sgprs.absolute_register[word]);
	}
}

TEST(EmulatorShaderResourcePointers, NggNativeFetchTableLoadsHaveInitializedShaderPointers)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	ShaderParsedUsage usage {};
	HW::UserSgprInfo user_sgpr {};
	ShaderVertexInputInfo input {};
	input.bind                     = ParseVertexFetchPointers(&usage, &user_sgpr);
	input.bind.device_address_used = true;
	input.gs_prolog                = true;
	input.fetch_embedded           = true;
	input.fetch_attrib_reg         = usage.vertex_attrib_reg;
	input.fetch_buffer_reg         = usage.vertex_buffer_reg;
	ShaderCalcBindingIndices(&input.bind);

	ShaderInstruction attr {};
	attr.type               = ShaderInstructionType::SLoadDwordx2;
	attr.format             = ShaderInstructionFormat::Sdst2Ssrc02Ssrc1;
	attr.dst                = {.type = ShaderOperandType::Sgpr, .register_id = 32, .size = 2};
	attr.src[0]             = {.type = ShaderOperandType::Sgpr, .register_id = 14, .size = 2};
	attr.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	attr.src_num            = 2;
	ShaderInstruction descriptor = attr;
	descriptor.pc                 = 8;
	descriptor.type               = ShaderInstructionType::SLoadDwordx4;
	descriptor.format             = ShaderInstructionFormat::Sdst4SbaseSoffset;
	descriptor.dst                = {.type = ShaderOperandType::Sgpr, .register_id = 36, .size = 4};
	descriptor.src[0].register_id = 12;
	ShaderInstruction end {};
	end.pc     = 16;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(attr);
	code.GetInstructions().Add(descriptor);
	code.GetInstructions().Add(end);
	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
	for (int reg = 12; reg < 16; ++reg)
	{
		const auto store = source.FindIndex(String8::FromPrintf("OpStore %%s%d %%vsharp_value_s%d_", reg, reg));
		EXPECT_NE(store, Core::STRING8_INVALID_INDEX) << reg;
		EXPECT_LT(store, source.FindIndex("%sg_0_blo = OpLoad %uint %s14")) << reg;
	}
	EXPECT_NE(source.FindIndex("%sg_1_blo = OpLoad %uint %s12"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s36 %sg_1_d0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%sload_attr_"), Core::STRING8_INVALID_INDEX);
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
	String8 error;
	const bool valid = ShaderToolchain::Run(source, &binary, &error);
	Config::Load(restore);
	EXPECT_TRUE(valid) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

static void ParseLiveDirectStorageAcrossPartialSrtSpan()
{
	std::array<uint16_t, 2> offsets = {0xffffu, 0u};
	ShaderUserData data {};
	data.direct_resource_offset = offsets.data();
	data.direct_resource_count  = offsets.size();
	data.srt_size_dw            = 2;

	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x1000u;
	user_sgpr.value[2] = 64u;

	ShaderInstruction load {};
	load.pc               = 0;
	load.type             = ShaderInstructionType::BufferLoadDword;
	load.src_num          = 2;
	load.src[0].type      = ShaderOperandType::Vgpr;
	load.src[0].size      = 1;
	load.src[1].type      = ShaderOperandType::Sgpr;
	load.src[1].size      = 4;
	ShaderInstruction end {};
	end.pc   = 4;
	end.type = ShaderInstructionType::SEndpgm;
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(load);
	code.GetInstructions().Add(end);

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&data, &usage, &bind, user_sgpr, 4, &code, 0, false);
}

TEST(EmulatorShaderResourcePointers, MixedSrtAndEudRetainsExplicitEudPointer)
{
	std::array<uint16_t, 6> offsets;
	offsets.fill(0xffffu);
	offsets[5] = 12;
	ShaderUserData data {};
	data.direct_resource_offset = offsets.data();
	data.direct_resource_count  = offsets.size();
	data.eud_size_dw            = 48;
	data.srt_size_dw            = 2;
	EXPECT_TRUE(Gen5HasEudPointer(&data));
	data.srt_size_dw = 0;
	EXPECT_TRUE(Gen5HasEudPointer(&data));
	data.eud_size_dw = 0;
	EXPECT_FALSE(Gen5HasEudPointer(&data));
	data.eud_size_dw = 48;
	offsets[5] = 0xffffu;
	EXPECT_FALSE(Gen5HasEudPointer(&data));
	data.direct_resource_offset = nullptr;
	EXPECT_FALSE(Gen5HasEudPointer(&data));
	EXPECT_FALSE(Gen5HasEudPointer(nullptr));
}

TEST(EmulatorShaderResourcePointers, SparseSharpSlotsDoNotConsumeDescriptorStorage)
{
	std::array<ShaderSharp, 96> sharps {};
	for (auto& sharp: sharps) { sharp.offset_dw = 0x7fffu; }
	sharps[0].offset_dw = 32;
	sharps.back().offset_dw = 32; // Two API slots can refer to the same words.
	ShaderUserData data {};
	data.eud_size_dw = 48;
	data.sharp_resource_count[0] = sharps.size();
	data.sharp_resource_offset[0] = sharps.data();
	uint32_t end = 0;
	EXPECT_TRUE(ShaderGen5EudRequiredEndDwords(&data, 16, 14, nullptr, 0, &end));
	EXPECT_EQ(end, 48u);
	std::array<uint32_t, 48> snapshot {};
	end = snapshot.size();
	EXPECT_TRUE(ShaderGen5EudExpandEndDwordsForSharpImages(&data, 16, snapshot.data(), snapshot.size(), &end));
	EXPECT_EQ(end, snapshot.size());
	// Offset 30 lies between the 16-word user-SGPR window and EUD base 32.
	// A descriptor starting in that gap is unsupported.
	sharps.back().offset_dw = 30;
	EXPECT_FALSE(ShaderGen5EudRequiredEndDwords(&data, 16, 14, nullptr, 0, &end));
	EXPECT_FALSE(ShaderGen5EudExpandEndDwordsForSharpImages(&data, 16, snapshot.data(), snapshot.size(), &end));
}

TEST(EmulatorShaderResourcePointers, PartialSrtDirectResourceSpanRemainsRawForScalarLoadPointer)
{
	std::array<uint16_t, 6> offsets;
	offsets.fill(0xffffu);
	offsets[1] = 0;
	offsets[5] = 14;
	ShaderUserData data {};
	data.direct_resource_offset = offsets.data();
	data.direct_resource_count  = offsets.size();
	data.eud_size_dw            = 64;
	data.srt_size_dw            = 2;

	HW::UserSgprInfo user_sgpr {};
	// S0:S3 look enough like a non-null V# to trigger the existing generic
	// direct-resource fallback, but the metadata-declared SRT span is only S0:S1.
	// The code's first use treats S0:S1 as the base for a scalar load.
	user_sgpr.value[0] = 0x1000u;
	user_sgpr.value[2] = 64u;

	ShaderInstruction load {};
	load.pc                  = 0;
	load.type                = ShaderInstructionType::SLoadDwordx2;
	load.format              = ShaderInstructionFormat::Sdst2Ssrc02Ssrc1;
	load.src_num             = 2;
	load.src[0].type         = ShaderOperandType::Sgpr;
	load.src[0].register_id  = 0;
	load.src[0].size         = 2;
	load.src[1].type         = ShaderOperandType::IntegerInlineConstant;
	load.src[1].size         = 0;
	load.dst.type            = ShaderOperandType::Sgpr;
	load.dst.register_id     = 16;
	load.dst.size            = 2;
	ShaderInstruction end {};
	end.pc     = 4;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(load);
	code.GetInstructions().Add(end);

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&data, &usage, &bind, user_sgpr, 16, &code, 0, false);

	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	EXPECT_EQ(usage.storage_buffers_readonly, 0);
	EXPECT_TRUE(bind.extended.used);
	EXPECT_EQ(bind.extended.start_register, 14);
	ASSERT_EQ(bind.direct_sgprs.sgprs_num, 14);
	EXPECT_EQ(bind.direct_sgprs.start_register[0], 0);
	EXPECT_EQ(bind.direct_sgprs.start_register[1], 1);
	EXPECT_EQ(bind.direct_sgprs.start_register[13], 13);
}

TEST(EmulatorShaderResourcePointers, DirectStorageConsumerAcrossSrtBoundaryFailsClosed)
{
#if defined(_WIN32)
	constexpr int rejected_exit = 321;
#else
	constexpr int rejected_exit = 65;
#endif
	ASSERT_EXIT(
	    {
		    ParseLiveDirectStorageAcrossPartialSrtSpan();
		    std::_Exit(0);
	    },
	    ::testing::ExitedWithCode(rejected_exit), "");
}

TEST(EmulatorShaderResourcePointers, LaterDescriptorConsumerAfterSrtSgprOverwriteDoesNotProveLiveInVsharp)
{
	std::array<uint16_t, 6> offsets;
	offsets.fill(0xffffu);
	offsets[1] = 0;
	offsets[5] = 14;
	ShaderUserData data {};
	data.direct_resource_offset = offsets.data();
	data.direct_resource_count  = offsets.size();
	data.eud_size_dw            = 64;
	data.srt_size_dw            = 2;

	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x1000u;
	user_sgpr.value[2] = 64u;

	ShaderInstruction pointer_load {};
	pointer_load.pc                 = 0;
	pointer_load.type               = ShaderInstructionType::SLoadDwordx2;
	pointer_load.format             = ShaderInstructionFormat::Sdst2Ssrc02Ssrc1;
	pointer_load.src_num            = 2;
	pointer_load.src[0].type        = ShaderOperandType::Sgpr;
	pointer_load.src[0].register_id = 0;
	pointer_load.src[0].size        = 2;
	pointer_load.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	pointer_load.src[1].size        = 0;
	pointer_load.dst.type           = ShaderOperandType::Sgpr;
	pointer_load.dst.register_id    = 16;
	pointer_load.dst.size           = 2;

	ShaderInstruction descriptor_load {};
	descriptor_load.pc                 = 4;
	descriptor_load.type               = ShaderInstructionType::SLoadDwordx4;
	descriptor_load.format             = ShaderInstructionFormat::Sdst4SbaseSoffset;
	descriptor_load.src_num            = 2;
	descriptor_load.src[0].type        = ShaderOperandType::Sgpr;
	descriptor_load.src[0].register_id = 14;
	descriptor_load.src[0].size        = 2;
	descriptor_load.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	descriptor_load.src[1].size        = 0;
	descriptor_load.dst.type           = ShaderOperandType::Sgpr;
	descriptor_load.dst.register_id    = 0;
	descriptor_load.dst.size           = 4;

	ShaderInstruction buffer_load {};
	buffer_load.pc                 = 8;
	buffer_load.type               = ShaderInstructionType::BufferLoadDword;
	buffer_load.src_num            = 2;
	buffer_load.src[0].type        = ShaderOperandType::Vgpr;
	buffer_load.src[0].size        = 1;
	buffer_load.src[1].type        = ShaderOperandType::Sgpr;
	buffer_load.src[1].register_id = 0;
	buffer_load.src[1].size        = 4;
	ShaderInstruction end {};
	end.pc   = 12;
	end.type = ShaderInstructionType::SEndpgm;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(pointer_load);
	code.GetInstructions().Add(descriptor_load);
	code.GetInstructions().Add(buffer_load);
	code.GetInstructions().Add(end);

	EXPECT_EQ(AnalyzeShaderStorageUse(code, 0).access, ShaderStorageAccess::Unknown);
	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&data, &usage, &bind, user_sgpr, 16, &code, 0, false);

	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	EXPECT_EQ(usage.storage_buffers_readonly, 0);
	EXPECT_TRUE(bind.extended.used);
	ASSERT_GE(bind.direct_sgprs.sgprs_num, 2);
	EXPECT_EQ(bind.direct_sgprs.start_register[0], 0);
	EXPECT_EQ(bind.direct_sgprs.start_register[1], 1);
}

TEST(EmulatorShaderResourcePointers, DirectStorageSpanContainedBySrtRemainsBindable)
{
	std::array<uint16_t, 2> offsets = {0xffffu, 0u};
	ShaderUserData data {};
	data.direct_resource_offset = offsets.data();
	data.direct_resource_count  = offsets.size();
	data.srt_size_dw            = 4;

	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x1000u;
	user_sgpr.value[2] = 64u;

	ShaderInstruction end {};
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	// A descriptor is live only if the instruction stream actually consumes it.
	ShaderInstruction load {};
	load.type               = ShaderInstructionType::BufferLoadDword;
	load.format             = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
	load.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
	load.src[0]             = {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1};
	load.src[1]             = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	load.src[2].type        = ShaderOperandType::IntegerInlineConstant;
	load.src_num            = 3;
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(load);
	code.GetInstructions().Add(end);

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&data, &usage, &bind, user_sgpr, 8, &code, 0, false);

	ASSERT_EQ(bind.storage_buffers.buffers_num, 1);
	EXPECT_EQ(bind.storage_buffers.start_register[0], 0);
	EXPECT_EQ(usage.storage_buffers_readonly, 1);
}

TEST(EmulatorShaderResourcePointers, ZeroSBufferLoadToVccHiEmitsValidStoreBeforeScalarMove)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	input.bind.zero_sbuffer_resources.start_register[0] = 20;
	input.bind.zero_sbuffer_resources.buffers_num       = 1;

	ShaderInstruction load {};
	load.pc                  = 0;
	load.type                = ShaderInstructionType::SBufferLoadDword;
	load.format              = ShaderInstructionFormat::SdstSvSoffset;
	load.dst                 = {.type = ShaderOperandType::VccHi, .register_id = 0, .size = 1};
	load.src[0]              = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	load.src[1].type         = ShaderOperandType::IntegerInlineConstant;
	load.src[1].size         = 0;
	load.src_num             = 2;
	load.smem_imm_offset      = 64;
	ShaderInstruction move {};
	move.pc                  = 8;
	move.type                = ShaderInstructionType::SMovB32;
	move.format              = ShaderInstructionFormat::SVdstSVsrc0;
	move.dst                 = {.type = ShaderOperandType::Sgpr, .register_id = 18, .size = 1};
	move.src[0].type         = ShaderOperandType::FloatInlineConstant;
	move.src[0].constant.f   = 0.3333f;
	move.src[0].size         = 0;
	move.src_num             = 1;
	ShaderInstruction end {};
	end.pc     = 12;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(load);
	code.GetInstructions().Add(move);
	code.GetInstructions().Add(end);

	const auto source    = SpirvGenerateSource(code, nullptr, &input, nullptr);
	const auto vcc_store = source.FindIndex("OpStore %vcc_hi %uint_0");
	const auto move_store = source.FindIndex("OpStore %s18");
	EXPECT_NE(vcc_store, Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore % %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(move_store, Core::STRING8_INVALID_INDEX);
	EXPECT_LT(vcc_store, move_store);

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
	String8 error;
	const bool valid = ShaderToolchain::Run(source, &binary, &error);
	Config::Load(restore);
	EXPECT_TRUE(valid) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

static ShaderInstruction GsUserDataLoad(uint32_t pc, ShaderInstructionType type, int dst, int dwords, uint32_t offset_bytes)
{
	ShaderInstruction load {};
	load.pc                   = pc;
	load.type                 = type;
	load.dst                  = {.type = ShaderOperandType::Sgpr, .register_id = dst, .size = dwords};
	load.src[0]               = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	load.src[1].type          = ShaderOperandType::LiteralConstant;
	load.src[1].constant.u    = offset_bytes;
	load.src_num              = 2;
	return load;
}

static ShaderInstruction GsUserDataBranch(uint32_t pc, ShaderInstructionType type, uint32_t target)
{
	ShaderInstruction branch {};
	branch.pc                 = pc;
	branch.type               = type;
	branch.format             = ShaderInstructionFormat::Label;
	branch.src[0].type        = ShaderOperandType::LiteralConstant;
	branch.src[0].constant.i  = static_cast<int32_t>(target - pc - 4u);
	branch.src_num            = 1;
	return branch;
}

static ShaderInstruction GsUserDataSample(uint32_t pc)
{
	ShaderInstruction sample {};
	sample.pc     = pc;
	sample.type   = ShaderInstructionType::ImageSampleLz;
	sample.dst    = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	sample.src[0] = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 2};
	sample.src[1] = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2] = {.type = ShaderOperandType::Sgpr, .register_id = 32, .size = 4};
	sample.src_num = 3;
	return sample;
}

static ShaderCode GsUserDataProgram(const std::vector<ShaderInstruction>& instructions)
{
	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	for (const auto& inst: instructions)
	{
		code.GetInstructions().Add(inst);
		if (ShaderInstructionHasStaticBranchTarget(inst.type))
		{
			code.GetLabels().Add(ShaderLabel(inst));
		}
	}
	return code;
}

// A T# and S# loaded through the s[0:1] user-data address bind for every
// sample the load reaches, including one past an unconditional branch.
TEST(EmulatorShaderResourcePointers, GsUserDataDescriptorsReachConsumersPastBranches)
{
	ShaderInstruction end {};
	end.pc   = 32;
	end.type = ShaderInstructionType::SEndpgm;
	const auto code  = GsUserDataProgram({GsUserDataLoad(0, ShaderInstructionType::SLoadDwordx8, 8, 8, 32),
	                                      GsUserDataLoad(8, ShaderInstructionType::SLoadDwordx4, 32, 4, 64),
	                                      GsUserDataBranch(16, ShaderInstructionType::SCbranchScc0, 28), GsUserDataSample(20),
	                                      GsUserDataBranch(24, ShaderInstructionType::SBranch, 32), GsUserDataSample(28), end});
	const auto loads = ShaderFindGsUserDataDescriptorLoads(code);
	ASSERT_EQ(loads.size(), 2u);
	EXPECT_EQ(loads[0].use.kind, ShaderDynamicSLoadResourceKind::Texture);
	EXPECT_EQ(loads[0].offset_dw, 8);
	EXPECT_EQ(loads[0].use.last_consumer_pc, 28u);
	EXPECT_EQ(loads[1].use.kind, ShaderDynamicSLoadResourceKind::Sampler);
	EXPECT_EQ(loads[1].offset_dw, 16);
	EXPECT_EQ(loads[1].use.last_consumer_pc, 28u);
}

// A sample that sees the loaded T# on one path only binds nothing.
TEST(EmulatorShaderResourcePointers, GsUserDataDescriptorClobberedOnOnePathIsNotBound)
{
	ShaderInstruction clobber {};
	clobber.pc          = 20;
	clobber.type        = ShaderInstructionType::SMovB32;
	clobber.dst         = {.type = ShaderOperandType::Sgpr, .register_id = 9, .size = 1};
	clobber.src[0].type = ShaderOperandType::IntegerInlineConstant;
	clobber.src_num     = 1;
	ShaderInstruction end {};
	end.pc   = 28;
	end.type = ShaderInstructionType::SEndpgm;
	const auto code  = GsUserDataProgram({GsUserDataLoad(0, ShaderInstructionType::SLoadDwordx8, 8, 8, 0),
	                                      GsUserDataLoad(8, ShaderInstructionType::SLoadDwordx4, 32, 4, 32),
	                                      GsUserDataBranch(16, ShaderInstructionType::SCbranchScc0, 24), clobber, GsUserDataSample(24),
	                                      end});
	const auto loads = ShaderFindGsUserDataDescriptorLoads(code);
	ASSERT_EQ(loads.size(), 1u);
	EXPECT_EQ(loads[0].use.kind, ShaderDynamicSLoadResourceKind::Sampler);
}

// Read-only raw dword vector buffers loaded through s[0:1] bind by device
// address, while writable or format-loaded V# blocks stay unbound.
TEST(EmulatorShaderResourcePointers, GsUserDataReadOnlyDwordVectorBuffersBindByAddress)
{
	auto make_buf = [](uint32_t pc, ShaderInstructionType type, int sgpr)
	{
		ShaderInstruction inst {};
		inst.pc           = pc;
		inst.type         = type;
		inst.dst          = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
		inst.src[0]       = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 1};
		inst.src[1]       = {.type = ShaderOperandType::Sgpr, .register_id = sgpr, .size = 4};
		inst.src[2].type  = ShaderOperandType::IntegerInlineConstant;
		inst.src[2].constant.u = 0;
		inst.src_num      = 3;
		inst.buffer_idxen = true;
		return inst;
	};
	ShaderInstruction sbuf {};
	sbuf.pc               = 20;
	sbuf.type             = ShaderInstructionType::SBufferLoadDwordx4;
	sbuf.dst              = {.type = ShaderOperandType::Sgpr, .register_id = 28, .size = 4};
	sbuf.src[0]           = {.type = ShaderOperandType::Sgpr, .register_id = 24, .size = 4};
	sbuf.src[1].type      = ShaderOperandType::IntegerInlineConstant;
	sbuf.src[1].constant.u = 0;
	sbuf.src_num          = 2;
	sbuf.smem_flags       = 0;
	ShaderInstruction end {};
	end.pc   = 44;
	end.type = ShaderInstructionType::SEndpgm;
	const auto code = GsUserDataProgram({
	    GsUserDataLoad(0, ShaderInstructionType::SLoadDwordx8, 12, 8, 64),
	    GsUserDataLoad(8, ShaderInstructionType::SLoadDwordx8, 20, 8, 96),
	    make_buf(16, ShaderInstructionType::BufferLoadDwordx4, 12),
	    sbuf,
	    make_buf(28, ShaderInstructionType::BufferStoreDword, 16),
	    make_buf(36, ShaderInstructionType::BufferLoadFormatXyzw, 20),
	    end,
	});
	const auto loads = ShaderFindGsUserDataDescriptorLoads(code);
	ASSERT_EQ(loads.size(), 2u);
	EXPECT_EQ(loads[0].use.kind, ShaderDynamicSLoadResourceKind::StorageBuffer);
	EXPECT_EQ(loads[0].offset_dw, 16);
	EXPECT_EQ(loads[0].block.dst.register_id, 12);
	EXPECT_TRUE(loads[0].use.dword_loads_only);
	EXPECT_TRUE(loads[0].use.raw_only);
	EXPECT_EQ(loads[1].use.kind, ShaderDynamicSLoadResourceKind::StorageBuffer);
	EXPECT_EQ(loads[1].offset_dw, 28);
	EXPECT_EQ(loads[1].block.dst.register_id, 24);
	EXPECT_TRUE(loads[1].use.dword_loads_only);
	EXPECT_TRUE(loads[1].use.raw_smem_use);

	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);
	ShaderSetStorageAddressReads(true);

	struct TableReader final : ShaderGuestDescriptorReader
	{
		std::array<uint32_t, 32> table {};
		bool                     Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr != 0x20000000ull || dwords > table.size()) { return false; }
			std::copy_n(table.data(), dwords, out);
			return true;
		}
	};
	TableReader reader;
	reader.table[16] = 0x10000000u;
	reader.table[17] = (16u << 16u) | 0x0001u;
	reader.table[18] = 1024u;
	reader.table[19] = 0u;
	reader.table[28] = 0x12000000u;
	reader.table[29] = 0x0001u;
	reader.table[30] = 2048u;
	reader.table[31] = 0u;
	ScopedShaderGuestDescriptorReader scope(&reader);

	ShaderBindResources bind {};
	bind.descriptor_flow_proven = true;
	ShaderParsedUsage usage {};
	HW::UserSgprInfo  user_sgpr {};
	ShaderBindGsUserDataDescriptors(code, loads, 0x20000000ull, user_sgpr, &bind, &usage, nullptr);
	ShaderCalcBindingIndices(&bind);

	Config::SetNextGen(prev_next_gen);

	ASSERT_EQ(bind.storage_buffers.buffers_num, 2);
	EXPECT_TRUE(bind.storage_buffers.by_address[0]);
	EXPECT_TRUE(bind.storage_buffers.by_address[1]);
	EXPECT_TRUE(bind.storage_address_used);
	EXPECT_TRUE(bind.storage_buffers.dword_loads_only[0]);
	EXPECT_TRUE(bind.storage_buffers.dword_loads_only[1]);
	ASSERT_EQ(bind.dynamic_sloads.records.Size(), 2u);
	EXPECT_TRUE(bind.dynamic_sloads.records.At(0).guest_load);
	EXPECT_TRUE(bind.dynamic_sloads.records.At(1).guest_load);
	const ShaderOperand aliased_sgpr {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	EXPECT_EQ(ShaderStorageBufferBoundIndex(bind, aliased_sgpr, 8), -1);
}

// S_LSHL_B32 vcc_lo, s4, 4; S_LOAD_DWORDX4 s[0:3], s[0:1]; S_BUFFER_LOAD_DWORDX4
// s[0:3], s[0:3], vcc_lo offset:16; IMAGE_SAMPLE with S# s[0:3]. An optional
// S_MOV_B32 s4 first replaces the user-data index.
static ShaderCode TableSamplerProgram(bool overwrite_index)
{
	std::vector<ShaderInstruction> program;
	uint32_t                       pc = 0;
	if (overwrite_index)
	{
		ShaderInstruction move {};
		move.type        = ShaderInstructionType::SMovB32;
		move.dst         = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 1};
		move.src[0].type = ShaderOperandType::IntegerInlineConstant;
		move.src_num     = 1;
		program.push_back(move);
	}
	ShaderInstruction shift {};
	shift.type               = ShaderInstructionType::SLshlB32;
	shift.dst                = {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 1};
	shift.src[0]             = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 1};
	shift.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	shift.src[1].constant.u  = 4;
	shift.src_num            = 2;
	program.push_back(shift);
	auto vsharp = GsUserDataLoad(0, ShaderInstructionType::SLoadDwordx4, 0, 4, 0);
	program.push_back(vsharp);
	ShaderInstruction record {};
	record.type            = ShaderInstructionType::SBufferLoadDwordx4;
	record.dst             = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	record.src[0]          = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	record.src[1]          = {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 1};
	record.src_num         = 2;
	record.smem_imm_offset = 16;
	program.push_back(record);
	auto sample   = GsUserDataSample(0);
	sample.type   = ShaderInstructionType::ImageSample;
	sample.src[2] = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	program.push_back(sample);
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	program.push_back(end);
	for (auto& inst: program)
	{
		inst.pc = pc;
		pc += 8;
	}
	auto code = GsUserDataProgram(program);
	code.SetType(ShaderType::Pixel);
	return code;
}

struct SamplerTableReader final : ShaderGuestDescriptorReader
{
	std::array<uint32_t, 4>  vsharp {0x30000000u, 0u, 64u, 0u}; // stride 0: 64 bytes, four records
	std::array<uint32_t, 16> records {};
	bool                     Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
	{
		if (addr == 0x20000000ull && dwords == vsharp.size())
		{
			std::copy_n(vsharp.data(), dwords, out);
			return true;
		}
		const uint64_t first = (addr - 0x30000000ull) / sizeof(uint32_t);
		if (addr < 0x30000000ull || first + dwords > records.size()) { return false; }
		std::copy_n(records.data() + first, dwords, out);
		return true;
	}
};

static ShaderBindResources CollectTableSamplers(const ShaderCode& code, uint32_t index)
{
	SamplerTableReader reader;
	for (uint32_t word = 0; word < reader.records.size(); ++word) { reader.records[word] = 0xa0000000u + word; }
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x20000000u;
	user_sgpr.value[4] = index;
	ShaderBindResources bind {};
	ShaderParsedUsage   usage {};
	ShaderCollectTableSamplers(code, &bind, &usage, user_sgpr, 8, 0, *ShaderScalarFlowOf(code), nullptr);
	return bind;
}

// Record 1 plus the 16-byte immediate selects record 2: dwords 8 to 11.
TEST(EmulatorShaderResourcePointers, TableSamplerBindsTheRecordUserDataSelects)
{
	const auto code = TableSamplerProgram(false);
	ASSERT_EQ(ShaderFindTableSamplerReads(code).size(), 1u);
	const auto bind = CollectTableSamplers(code, 1);
	ASSERT_EQ(bind.samplers.samplers_num, 1);
	for (int field = 0; field < 4; ++field)
	{
		EXPECT_EQ(bind.samplers.samplers[0].fields[field], 0xa0000008u + static_cast<uint32_t>(field));
	}
	ASSERT_EQ(bind.constant_samplers.Size(), 1u);
	EXPECT_EQ(bind.constant_samplers.At(0).consumer_pc, 24u);
	EXPECT_EQ(ShaderFindImageSamplerDescriptor(code.GetInstructions().At(3), bind, 0), 0);
}

// An index the program writes before the shift is not the draw's user data.
TEST(EmulatorShaderResourcePointers, TableSamplerIndexMustHoldUserData)
{
	const auto code = TableSamplerProgram(true);
	ASSERT_EQ(ShaderFindTableSamplerReads(code).size(), 1u);
	const auto bind = CollectTableSamplers(code, 1);
	EXPECT_EQ(bind.samplers.samplers_num, 0);
	EXPECT_EQ(bind.constant_samplers.Size(), 0u);
}

static ShaderOperand HeapConstant(uint32_t value)
{
	ShaderOperand operand {};
	operand.type       = ShaderOperandType::LiteralConstant;
	operand.constant.u = value;
	operand.size       = 1;
	return operand;
}

static ShaderInstruction HeapScalar(ShaderInstructionType type, ShaderOperand dst, ShaderOperand src0, ShaderOperand src1)
{
	ShaderInstruction inst {};
	inst.type    = type;
	inst.dst     = dst;
	inst.src[0]  = src0;
	inst.src[1]  = src1;
	inst.src_num = 2;
	return inst;
}

static ShaderInstruction HeapBufferLoad(ShaderInstructionType type, ShaderOperand dst, int vsharp, ShaderOperand offset, int imm)
{
	auto load            = HeapScalar(type, dst, {.type = ShaderOperandType::Sgpr, .register_id = vsharp, .size = 4}, offset);
	load.smem_imm_offset = imm;
	return load;
}

// A light loop: each pass takes its record's T# and S# heap indexes, scales
// them to heap offsets in VCC_LO and VCC_HI, and samples through the heap
// descriptors. The record index s38 is written before the loop and on the back
// edge, so only the S_MUL_I32 that scales it reaches the record loads.
static ShaderCode HeapLightLoopProgram()
{
	const ShaderOperand vcc_lo {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 1};
	const ShaderOperand vcc_hi {.type = ShaderOperandType::VccHi, .register_id = 0, .size = 1};
	const ShaderOperand index {.type = ShaderOperandType::Sgpr, .register_id = 38, .size = 1};
	std::vector<ShaderInstruction> program;
	program.push_back(GsUserDataLoad(0, ShaderInstructionType::SLoadDwordx8, 16, 8, 0)); // sampler heap s[16:19], texture heap s[20:23]
	auto lights          = GsUserDataLoad(0, ShaderInstructionType::SLoadDwordx4, 32, 4, 0);
	lights.src[0].register_id = 4;
	program.push_back(lights);
	auto first   = HeapScalar(ShaderInstructionType::SMovB32, index, HeapConstant(0), {});
	first.src_num = 1;
	program.push_back(first);
	program.push_back(HeapScalar(ShaderInstructionType::SMulI32, vcc_hi, index, HeapConstant(16))); // loop head, pc 24
	program.push_back(HeapBufferLoad(ShaderInstructionType::SBufferLoadDword, vcc_lo, 32, vcc_hi, 4));
	program.push_back(HeapBufferLoad(ShaderInstructionType::SBufferLoadDword, vcc_hi, 32, vcc_hi, 8));
	program.push_back(HeapScalar(ShaderInstructionType::SLshlB32, vcc_lo, vcc_lo, HeapConstant(5)));
	program.push_back(HeapScalar(ShaderInstructionType::SLshlB32, vcc_hi, vcc_hi, HeapConstant(4)));
	program.push_back(HeapBufferLoad(ShaderInstructionType::SBufferLoadDwordx4, {.type = ShaderOperandType::Sgpr, .register_id = 24, .size = 4},
	                                 16, vcc_hi, 0));
	program.push_back(HeapBufferLoad(ShaderInstructionType::SBufferLoadDwordx8, {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8},
	                                 20, vcc_lo, 0));
	auto sample   = GsUserDataSample(0);
	sample.type   = ShaderInstructionType::ImageSample;
	sample.src[2] = {.type = ShaderOperandType::Sgpr, .register_id = 24, .size = 4};
	program.push_back(sample);
	program.push_back(HeapScalar(ShaderInstructionType::SAddU32, index, index, HeapConstant(1)));
	auto compare = HeapScalar(ShaderInstructionType::SCmpLtU32, {}, index, HeapConstant(3));
	program.push_back(compare);
	program.push_back(GsUserDataBranch(0, ShaderInstructionType::SCbranchScc1, 24));
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	program.push_back(end);
	uint32_t pc = 0;
	for (auto& inst: program)
	{
		inst.pc = pc;
		pc += 8;
	}
	program[13].src[0].constant.i = static_cast<int32_t>(24u - program[13].pc - 4u);
	auto code = GsUserDataProgram(program);
	code.SetType(ShaderType::Pixel);
	return code;
}

// Guest memory of the light loop: a heap table, a light V# of three 16-byte
// records holding a T# and an S# heap index, and the two heaps.
struct HeapLightReader final : ShaderGuestDescriptorReader
{
	static constexpr uint64_t kHeaps       = 0x10000000ull;
	static constexpr uint64_t kLights      = 0x18000000ull;
	static constexpr uint64_t kRecords     = 0x40000000ull;
	static constexpr uint64_t kSamplerHeap = 0x20000000ull;
	static constexpr uint64_t kTextureHeap = 0x30000000ull;
	static constexpr std::array<uint32_t, 3> kTextureIndex {5, 2, 7};
	static constexpr std::array<uint32_t, 3> kSamplerIndex {3, 0, 1};

	bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
	{
		for (uint32_t word = 0; word < dwords; ++word)
		{
			if (!Word(addr + word * 4ull, &out[word]))
			{
				return false;
			}
		}
		return true;
	}

	static bool Word(uint64_t addr, uint32_t* out)
	{
		const std::array<uint32_t, 8> heaps {static_cast<uint32_t>(kSamplerHeap), 0u, 16u * 4u, 0u, static_cast<uint32_t>(kTextureHeap), 0u,
		                                     32u * 8u, 0u};
		const std::array<uint32_t, 4> lights {static_cast<uint32_t>(kRecords), 16u << 16u, 3u, 0u};
		if (addr >= kHeaps && addr < kHeaps + 32)
		{
			*out = heaps[(addr - kHeaps) / 4];
			return true;
		}
		if (addr >= kLights && addr < kLights + 16)
		{
			*out = lights[(addr - kLights) / 4];
			return true;
		}
		if (addr >= kRecords && addr < kRecords + 48)
		{
			const uint64_t record = (addr - kRecords) / 16;
			const uint64_t field  = (addr - kRecords) % 16 / 4;
			*out = field == 1 ? kTextureIndex[record] : (field == 2 ? kSamplerIndex[record] : 0u);
			return true;
		}
		if (addr >= kTextureHeap && addr < kTextureHeap + 32 * 8)
		{
			*out = 0xc0000000u + static_cast<uint32_t>((addr - kTextureHeap) / 4);
			return true;
		}
		if (addr >= kSamplerHeap && addr < kSamplerHeap + 16 * 4)
		{
			*out = 0xd0000000u + static_cast<uint32_t>((addr - kSamplerHeap) / 4);
			return true;
		}
		return false;
	}
};

// Each record of the light V# selects its own T# and S#; past the last record
// the record load leaves the V# and the read has no descriptor.
TEST(EmulatorShaderResourcePointers, HeapDescriptorReadsFollowTheLightRecordIndex)
{
	const auto code  = HeapLightLoopProgram();
	const auto reads = ShaderFindHeapDescriptorReads(code);
	ASSERT_EQ(reads.size(), 2u);
	HeapLightReader                  reader;
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo                 user_sgpr {};
	user_sgpr.value[0]      = static_cast<uint32_t>(HeapLightReader::kHeaps);
	user_sgpr.value[4]      = static_cast<uint32_t>(HeapLightReader::kLights);
	const auto& entry       = ShaderScalarFlowOf(code)->holding_entry_value;
	for (const auto& read: reads)
	{
		EXPECT_EQ(read.instruction, 10u);
		EXPECT_EQ(read.slot, 3u);
		const int root = static_cast<int>(read.nodes.size()) - 1;
		for (uint32_t record = 0; record < 3; ++record)
		{
			std::array<uint32_t, 8> words {};
			ASSERT_TRUE(ShaderEvalScalarChain(read.nodes, root, record, user_sgpr, 8, 0, entry, words.data()));
			const uint32_t first = read.sampler ? 0xd0000000u + HeapLightReader::kSamplerIndex[record] * 4u
			                                    : 0xc0000000u + HeapLightReader::kTextureIndex[record] * 8u;
			for (int word = 0; word < (read.sampler ? 4 : 8); ++word)
			{
				EXPECT_EQ(words[word], first + static_cast<uint32_t>(word)) << "record " << record << " sampler " << read.sampler;
			}
		}
		std::array<uint32_t, 8> words {};
		EXPECT_FALSE(ShaderEvalScalarChain(read.nodes, root, 3, user_sgpr, 8, 0, entry, words.data()));
	}
}

// The light loop's heaps holding 2D image T#s and, unless the S#s differ per
// heap index, one S# for every index.
struct HeapImageReader final : ShaderGuestDescriptorReader
{
	bool distinct_samplers = false;

	bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
	{
		for (uint32_t word = 0; word < dwords; ++word)
		{
			const uint64_t at = addr + word * 4ull;
			if (at >= HeapLightReader::kTextureHeap && at < HeapLightReader::kTextureHeap + 32 * 8)
			{
				const auto index = static_cast<uint32_t>((at - HeapLightReader::kTextureHeap) / 32);
				const auto field = (at - HeapLightReader::kTextureHeap) % 32 / 4;
				out[word]        = field == 0 ? 0x1000u * (index + 1u) : (field == 1 ? 20u << 20u : (field == 3 ? 9u << 28u : 0u));
			} else if (at >= HeapLightReader::kSamplerHeap && at < HeapLightReader::kSamplerHeap + 16 * 4)
			{
				const auto index = static_cast<uint32_t>((at - HeapLightReader::kSamplerHeap) / 16);
				out[word]        = 0x50u + static_cast<uint32_t>((at - HeapLightReader::kSamplerHeap) % 16 / 4) + (distinct_samplers ? index << 8u : 0u);
			} else if (!HeapLightReader::Word(at, &out[word]))
			{
				return false;
			}
		}
		return true;
	}
};

// Each record binds its own texture, so the module depends on the record count
// and not on which records share a T#; the S# is baked, so records must share it.
TEST(EmulatorShaderResourcePointers, HeapReadsBindATexturePerRecordAndOneSharedSampler)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);
	const auto code   = HeapLightLoopProgram();
	const auto sample = code.GetInstructions().At(10);
	for (const bool distinct: {false, true})
	{
		HeapImageReader reader;
		reader.distinct_samplers = distinct;
		ScopedShaderGuestDescriptorReader scope(&reader);
		HW::UserSgprInfo                  user_sgpr {};
		user_sgpr.value[0] = static_cast<uint32_t>(HeapLightReader::kHeaps);
		user_sgpr.value[4] = static_cast<uint32_t>(HeapLightReader::kLights);
		ShaderBindResources bind {};
		ShaderParsedUsage   info {};
		ShaderCollectHeapDescriptors(code, &bind, &info, user_sgpr, 8, 0, *ShaderScalarFlowOf(code), nullptr);
		ASSERT_EQ(bind.heap_textures.Size(), 3u);
		EXPECT_EQ(bind.textures2D.textures_num, 3);
		for (uint32_t record = 0; record < 3; ++record)
		{
			const auto& heap = bind.heap_textures.At(record);
			EXPECT_EQ(heap.consumer_pc, sample.pc);
			EXPECT_EQ(heap.load_pc, code.GetInstructions().At(9).pc);
			EXPECT_EQ(heap.slot_pc, code.GetInstructions().At(3).pc);
			EXPECT_EQ(heap.slot_index.register_id, 38);
			EXPECT_EQ(heap.record, record);
			EXPECT_EQ(bind.textures2D.desc[heap.texture_index].texture.fields[0], 0x1000u * (HeapLightReader::kTextureIndex[record] + 1u));
		}
		EXPECT_EQ(ShaderFindImageSampledTextureDescriptor(sample, bind, 0), bind.heap_textures.At(0).texture_index);
		EXPECT_EQ(ShaderFindImageSamplerDescriptor(sample, bind, 0) >= 0, !distinct);
		EXPECT_EQ(bind.samplers.samplers_num, distinct ? 0 : 1);
	}
	Config::SetNextGen(prev_next_gen);
}

// A dynamic S_LOAD writes its destination SGPRs during shader execution, not at
// entry. Direct user SGPRs that share those register numbers must still load
// their entry values from push constants.
TEST(EmulatorShaderResourcePointers, DirectSgprsOverlappingDynamicSLoadDescriptorsAreInitialized)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction load_ptr {};
	load_ptr.pc          = 0;
	load_ptr.type        = ShaderInstructionType::SLoadDwordx2;
	load_ptr.format      = ShaderInstructionFormat::Sdst2Ssrc02Ssrc1;
	load_ptr.dst         = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 2};
	load_ptr.src[0]      = {.type = ShaderOperandType::Sgpr, .register_id = 2, .size = 2};
	load_ptr.src[1].type = ShaderOperandType::IntegerInlineConstant;
	load_ptr.src[1].constant.u = 32;
	load_ptr.src_num     = 2;

	ShaderInstruction end {};
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(load_ptr);
	code.GetInstructions().Add(end);

	for (const bool texture_overlap: {false, true})
	{
		ShaderComputeInputInfo input {};
		input.threads_num[0]             = 64;
		input.threads_num[1]             = 1;
		input.threads_num[2]             = 1;
		input.bind.device_address_used   = true;
		input.bind.direct_sgprs.sgprs_num = 2;
		input.bind.direct_sgprs.start_register[0] = 2;
		input.bind.direct_sgprs.start_register[1] = 3;
		if (texture_overlap)
		{
			input.bind.textures2D.textures_num              = 1;
			input.bind.textures2D.desc[0].start_register    = 0;
			input.bind.textures2D.desc[0].extended          = false;
			input.bind.textures2D.desc[0].dynamic_sload     = true;
			input.bind.textures2D.desc[0].usage             = ShaderTextureUsage::ReadOnly;
			input.bind.textures2D.desc[0].texture.fields[1] = 20u << 20u;
			input.bind.textures2D.desc[0].texture.fields[3] = 9u << 28u;
		} else
		{
			input.bind.storage_buffers.buffers_num       = 1;
			input.bind.storage_buffers.start_register[0] = 0;
			input.bind.storage_buffers.extended[0]       = false;
			input.bind.storage_buffers.dynamic_sload[0]  = true;
			input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
		}
		ShaderCalcBindingIndices(&input.bind);

		const auto source   = SpirvGenerateSource(code, nullptr, nullptr, &input);
		const auto ptr_load = source.FindIndex("%sg_0_blo = OpLoad %uint %s2");
		ASSERT_NE(ptr_load, Core::STRING8_INVALID_INDEX) << texture_overlap;
		for (int reg = 2; reg <= 3; ++reg)
		{
			const auto init = source.FindIndex(String8::FromPrintf("OpStore %%s%d %%vsharp_value_s%d_", reg, reg));
			EXPECT_NE(init, Core::STRING8_INVALID_INDEX) << "reg=" << reg << " texture=" << texture_overlap;
			EXPECT_LT(init, ptr_load) << "reg=" << reg << " texture=" << texture_overlap;
		}
	}

	Config::SetNextGen(prev_next_gen);
}

TEST(EmulatorShaderResourcePointers, SplitSrtAndEudTextureAcrossBranchAndLoopMaterializesCleanly)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);

	// SRT/EUD layout: dwords 0..3 = V# (blur weights), dwords 4..11 = 2D T# (format 71 = R16G16B16A16_FLOAT, type 9).
	// Loaded by S_LOAD_DWORDX8 s[4:11], s[2:3], 0 and S_LOAD_DWORDX4 s[12:15], s[2:3], 32,
	// then consumed by two IMAGE_SAMPLE_L instructions inside a loop after a conditional branch.
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	auto add = [&](ShaderInstruction inst)
	{
		inst.pc = static_cast<uint32_t>(code.GetInstructions().Size() * 4u);
		code.GetInstructions().Add(inst);
	};
	{
		ShaderInstruction load8 {};
		load8.type    = ShaderInstructionType::SLoadDwordx8;
		load8.format  = ShaderInstructionFormat::Sdst8SbaseSoffset;
		load8.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
		load8.src_num = 2;
		load8.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 2, .size = 2};
		load8.src[1]  = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
		load8.src[1].constant.u = 0u;
		add(load8);
	}
	{
		ShaderInstruction load4 {};
		load4.type    = ShaderInstructionType::SLoadDwordx4;
		load4.format  = ShaderInstructionFormat::Sdst4SbaseSoffset;
		load4.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 4};
		load4.src_num = 2;
		load4.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 2, .size = 2};
		load4.src[1]  = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
		load4.src[1].constant.u = 32u;
		add(load4);
	}
	{
		ShaderInstruction branch {};
		branch.type    = ShaderInstructionType::SCbranchScc0;
		branch.format  = ShaderInstructionFormat::Label;
		branch.src_num = 1;
		branch.src[0]  = {.type = ShaderOperandType::LiteralConstant, .size = 1};
		branch.src[0].constant.i = 12; // pc=8 -> 8 + 4 + 12 = 24 (S_ENDPGM)
		add(branch);
	}
	for (int sample_num = 0; sample_num < 2; ++sample_num)
	{
		ShaderInstruction sample {};
		sample.type           = ShaderInstructionType::ImageSampleL;
		sample.format         = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
		sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 10 + sample_num * 4, .size = 4};
		sample.src_num        = 3;
		sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 3};
		sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
		sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
		sample.mimg_dimension = 1u;
		sample.mimg_dmask     = 0xfu;
		add(sample);
	}
	{
		ShaderInstruction loop_back {};
		loop_back.type    = ShaderInstructionType::SCbranchScc1;
		loop_back.format  = ShaderInstructionFormat::Label;
		loop_back.src_num = 1;
		loop_back.src[0]  = {.type = ShaderOperandType::LiteralConstant, .size = 1};
		loop_back.src[0].constant.i = -12; // pc=20 -> 20 + 4 - 12 = 12 (first sample)
		add(loop_back);
	}
	{
		ShaderInstruction end {};
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		add(end);
	}
	code.GetLabels().Add(ShaderLabel(code.GetInstructions().At(2)));
	code.GetLabels().Add(ShaderLabel(code.GetInstructions().At(5)));

	std::array<uint32_t, 12> table {};
	table[0] = 0x1000u;
	table[2] = 0x40u;
	table[4] = 0x2000u;      // T# word 0
	table[5] = 71u << 20u;   // format 71 (float)
	table[7] = 9u << 28u;    // type 9 (2D)

	constexpr uint64_t kTableBase = 0x40000000ull;
	struct TableReader final : ShaderGuestDescriptorReader
	{
		const std::array<uint32_t, 12>* words = nullptr;
		uint64_t                        base  = 0u;
		bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr < base || addr + dwords * 4ull > base + words->size() * 4ull) { return false; }
			const size_t first = static_cast<size_t>((addr - base) / 4ull);
			std::copy_n(words->begin() + static_cast<std::ptrdiff_t>(first), dwords, out);
			return true;
		}
	};
	TableReader reader;
	reader.words = &table;
	reader.base  = kTableBase;
	ScopedShaderGuestDescriptorReader scope(&reader);

	const auto flow = ShaderScalarFlowOf(code);
	ASSERT_NE(flow, nullptr);

	// 1. Direct SRT pointer path.
	{
		HW::UserSgprInfo user_sgpr {};
		user_sgpr.value[2] = static_cast<uint32_t>(kTableBase);
		user_sgpr.value[3] = static_cast<uint32_t>(kTableBase >> 32u);
		ShaderComputeInputInfo cs {};
		cs.threads_num[0] = cs.threads_num[1] = cs.threads_num[2] = 1;
		ShaderParsedUsage info {};
		ShaderCollectPointerTableResources(code, &cs.bind, user_sgpr, 4, &info, 4, 0, *flow, nullptr);
		ASSERT_EQ(cs.bind.textures2D.textures_num, 1);
		EXPECT_EQ(cs.bind.textures2D.textures2d_sampled_num, 1);
		ASSERT_EQ(cs.bind.dynamic_sloads.records.Size(), 2u);
		EXPECT_TRUE(cs.bind.dynamic_sloads.records[0].guest_load);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[0].destination_register, 8);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[0].dword_count, 4);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[0].resource_field_offset, 0);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[0].last_consumer_pc, 16u);
		EXPECT_TRUE(cs.bind.dynamic_sloads.records[1].guest_load);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[1].destination_register, 12);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[1].dword_count, 4);
		EXPECT_EQ(cs.bind.dynamic_sloads.records[1].resource_field_offset, 4);
		EXPECT_EQ(ShaderFindImageSampledTextureDescriptor(code.GetInstructions().At(3), cs.bind, 0), 0);
		EXPECT_EQ(ShaderFindImageSampledTextureDescriptor(code.GetInstructions().At(4), cs.bind, 0), 0);

		cs.bind.samplers.samplers_num      = 1;
		cs.bind.samplers.start_register[0] = 20;
		cs.bind.device_address_used        = true;
		ShaderCalcBindingIndices(&cs.bind);
		const auto source = SpirvGenerateSource(code, nullptr, nullptr, &cs);
		EXPECT_TRUE(source.ContainsStr("%sg_0_d0")) << "unbound low half of x8 loads from guest memory";
		EXPECT_TRUE(source.ContainsStr("OpStore %s8 %sg_0_bound_8_0")) << "bound high half of x8 loads T# metadata";
		EXPECT_FALSE(source.ContainsStr("%sg_1_d0")) << "fully bound x4 skips guest load";
		EXPECT_TRUE(source.ContainsStr("%sample_l_value_3 = OpImageSampleExplicitLod"));
		EXPECT_TRUE(source.ContainsStr("%sample_l_value_4 = OpImageSampleExplicitLod"));
	}

	// 2. EUD pointer path with partial x8 + x4 across the same branch/loop.
	{
		HW::UserSgprInfo    user_sgpr {};
		ShaderBindResources bind {};
		ShaderParsedUsage   info {};
		bind.extended.used           = true;
		bind.extended.start_register = 2;
		bind.extended.eud_size_dw    = 12;
		ShaderCollectDynamicScalarResources(code, &bind, user_sgpr, &info, table.data(), 12, 0, *flow, nullptr);
		ASSERT_EQ(bind.textures2D.textures_num, 1);
		EXPECT_TRUE(bind.extended.read_at_runtime);
		ASSERT_EQ(bind.dynamic_sloads.records.Size(), 2u);
		EXPECT_TRUE(bind.dynamic_sloads.records[0].guest_load);
		EXPECT_FALSE(bind.dynamic_sloads.records[1].guest_load);
	}

	// 3. Whole partitioned S_LOAD_DWORDX16 holding two 8-dword T#s is claimed by
	//    PointerTableLoads first without conflicting with SplitPointerTextures.
	{
		ShaderCode x16_code;
		x16_code.SetType(ShaderType::Compute);
		ShaderInstruction load16 {};
		load16.pc      = 0u;
		load16.type    = ShaderInstructionType::SLoadDwordx16;
		load16.format  = ShaderInstructionFormat::Sdst16SbaseSoffset;
		load16.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 16};
		load16.src_num = 2;
		load16.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 2, .size = 2};
		load16.src[1]  = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
		load16.src[1].constant.u = 0u;
		x16_code.GetInstructions().Add(load16);
		for (int t = 0; t < 2; ++t)
		{
			ShaderInstruction sample {};
			sample.pc             = static_cast<uint32_t>((t + 1) * 4);
			sample.type           = ShaderInstructionType::ImageSampleLz;
			sample.format         = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
			sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = t * 4, .size = 4};
			sample.src_num        = 3;
			sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 3};
			sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 4 + t * 8, .size = 8};
			sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
			sample.mimg_dimension = 1u;
			sample.mimg_dmask     = 0xfu;
			x16_code.GetInstructions().Add(sample);
		}
		ShaderInstruction end {};
		end.pc     = 12u;
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		x16_code.GetInstructions().Add(end);

		std::array<uint32_t, 16> x16_table {};
		x16_table[0]  = 0x2000u;
		x16_table[1]  = 71u << 20u;
		x16_table[3]  = 9u << 28u;
		x16_table[8]  = 0x3000u;
		x16_table[9]  = 71u << 20u;
		x16_table[11] = 9u << 28u;
		struct X16Reader final : ShaderGuestDescriptorReader
		{
			const std::array<uint32_t, 16>* words = nullptr;
			uint64_t                        base  = 0u;
			bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
			{
				if (addr < base || addr + dwords * 4ull > base + words->size() * 4ull) { return false; }
				std::copy_n(words->begin() + static_cast<std::ptrdiff_t>((addr - base) / 4ull), dwords, out);
				return true;
			}
		} x16_reader;
		x16_reader.words = &x16_table;
		x16_reader.base  = kTableBase;
		ScopedShaderGuestDescriptorReader x16_scope(&x16_reader);

		HW::UserSgprInfo user_sgpr {};
		user_sgpr.value[2] = static_cast<uint32_t>(kTableBase);
		user_sgpr.value[3] = static_cast<uint32_t>(kTableBase >> 32u);
		ShaderCodeResourceMemo memo;
		ShaderBindResources    bind {};
		ShaderParsedUsage      info {};
		ShaderCollectPointerTableResources(x16_code, &bind, user_sgpr, 4, &info, 4, 0, *ShaderScalarFlowOf(x16_code), &memo);
		EXPECT_EQ(bind.textures2D.textures_num, 2);
		EXPECT_EQ(bind.dynamic_sloads.records.Size(), 2u);
	}

	// 4. Unmapped EUD S_LOAD_DWORDX16 (e.g. a 4x4 matrix constant in EUD) marks
	//    extended.read_at_runtime so guest-address lowering reads all 16 dwords.
	{
		ShaderCode eud16_code;
		eud16_code.SetType(ShaderType::Compute);
		ShaderInstruction load16 {};
		load16.pc      = 0u;
		load16.type    = ShaderInstructionType::SLoadDwordx16;
		load16.format  = ShaderInstructionFormat::Sdst16SbaseSoffset;
		load16.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 48, .size = 16};
		load16.src_num = 2;
		load16.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 2};
		load16.src[1]  = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
		load16.src[1].constant.u = 48u;
		eud16_code.GetInstructions().Add(load16);
		ShaderInstruction end {};
		end.pc     = 8u;
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		eud16_code.GetInstructions().Add(end);

		std::array<uint32_t, 32> eud_words {};
		HW::UserSgprInfo         user_sgpr {};
		ShaderComputeInputInfo   cs {};
		cs.threads_num[0] = cs.threads_num[1] = cs.threads_num[2] = 1;
		cs.bind.extended.used           = true;
		cs.bind.extended.start_register = 4;
		cs.bind.extended.eud_size_dw    = 32;
		ShaderParsedUsage info {};
		ShaderCollectDynamicScalarResources(eud16_code, &cs.bind, user_sgpr, &info, eud_words.data(), 32, 0,
		                                    *ShaderScalarFlowOf(eud16_code), nullptr);
		EXPECT_TRUE(cs.bind.extended.read_at_runtime);
		EXPECT_TRUE(ShaderEudDescriptorLoadIsUnmapped(cs.bind, load16));
		cs.bind.device_address_used = true;
		ShaderCalcBindingIndices(&cs.bind);
		const auto source = SpirvGenerateSource(eud16_code, nullptr, nullptr, &cs);
		EXPECT_TRUE(source.ContainsStr("%sg_0_d15")) << "guest load emits all 16 dwords from EUD";
	}

	Config::SetNextGen(prev_next_gen);
}

TEST(EmulatorShaderResourcePointers, BindlessHeapComputeAndMixedPixelValidateSpirv)
{
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);

	constexpr uint64_t kSrtBase      = 0x40000000ull;
	constexpr uint64_t kTexHeapBase  = 0x50000000ull;
	constexpr uint32_t kTexHeapBytes = 4u * 1024u * 1024u;
	constexpr uint64_t kSmpHeapBase  = 0x60000000ull;
	constexpr uint32_t kSmpHeapBytes = 1024u * 16u;

	// SRT table at kSrtBase: +16 holds texture-heap V# (4 MiB), +32 holds sampler-heap V# (16 KiB).
	std::array<uint32_t, 12> srt {};
	srt[4]  = static_cast<uint32_t>(kTexHeapBase);
	srt[5]  = static_cast<uint32_t>(kTexHeapBase >> 32u);
	srt[6]  = kTexHeapBytes;
	srt[7]  = 0u;
	srt[8]  = static_cast<uint32_t>(kSmpHeapBase);
	srt[9]  = static_cast<uint32_t>(kSmpHeapBase >> 32u);
	srt[10] = kSmpHeapBytes;
	srt[11] = 0u;

	struct SrtReader final : ShaderGuestDescriptorReader
	{
		const std::array<uint32_t, 12>* words = nullptr;
		uint64_t                        base  = 0u;
		bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr < base || addr + dwords * 4ull > base + words->size() * 4ull) { return false; }
			std::copy_n(words->begin() + static_cast<std::ptrdiff_t>((addr - base) / 4ull), dwords, out);
			return true;
		}
	} reader;
	reader.words = &srt;
	reader.base  = kSrtBase;
	ScopedShaderGuestDescriptorReader scope(&reader);

	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = static_cast<uint32_t>(kSrtBase);
	user_sgpr.value[1] = static_cast<uint32_t>(kSrtBase >> 32u);

	// 1. Pure bindless compute shader: SLoadDwordx4 -> SBufferLoadDwordx8 (vcc_lo) -> Resinfo + Load(lod) + Load(d16).
	{
		ShaderCode code;
		code.SetType(ShaderType::Compute);
		auto add = [&code](ShaderInstruction inst)
		{
			inst.pc = code.GetInstructions().Size() * 4u;
			code.GetInstructions().Add(inst);
		};
		{
			ShaderInstruction i {};
			i.type            = ShaderInstructionType::SLoadDwordx4;
			i.format          = ShaderInstructionFormat::Sdst4SbaseSoffset;
			i.dst             = {.type = ShaderOperandType::Sgpr, .register_id = 44, .size = 4};
			i.src_num         = 2;
			i.src[0]          = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
			i.src[1]          = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
			i.src[1].constant.u = 16u;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type    = ShaderInstructionType::SBufferLoadDwordx8;
			i.format  = ShaderInstructionFormat::Sdst8SvSoffset;
			i.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.src_num = 2;
			i.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 44, .size = 4};
			i.src[1]  = {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 1};
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type           = ShaderInstructionType::ImageGetResinfo;
			i.format         = ShaderInstructionFormat::VdataVaddrStDmask;
			i.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 3};
			i.src_num        = 2;
			i.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 1};
			i.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.mimg_dimension = 1u;
			i.mimg_dmask     = 0xbu;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type              = ShaderInstructionType::ImageLoad;
			i.format            = ShaderInstructionFormat::VdataVaddr3StDmask;
			i.dst               = {.type = ShaderOperandType::Vgpr, .register_id = 8, .size = 1};
			i.src_num           = 2;
			i.src[0]            = {.type = ShaderOperandType::Vgpr, .register_id = 10, .size = 3};
			i.src[1]            = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.mimg_dimension    = 1u;
			i.mimg_dmask        = 0x1u;
			i.mimg_explicit_lod = true;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type           = ShaderInstructionType::ImageLoad;
			i.format         = ShaderInstructionFormat::VdataVaddr3StDmask;
			i.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 14, .size = 2};
			i.src_num        = 2;
			i.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 10, .size = 3};
			i.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.mimg_dimension = 1u;
			i.mimg_dmask     = 0xfu;
			i.mimg_d16       = true;
			add(i);
		}
		{
			ShaderInstruction end {};
			end.type   = ShaderInstructionType::SEndpgm;
			end.format = ShaderInstructionFormat::Empty;
			add(end);
		}

		ShaderComputeInputInfo cs {};
		cs.threads_num[0] = 64u;
		cs.threads_num[1] = 1u;
		cs.threads_num[2] = 1u;
		const auto flow = ShaderScalarFlowOf(code);
		ASSERT_NE(flow, nullptr);
		ShaderCollectBindlessHeapResources(code, &cs.bind, user_sgpr, 2, 0, *flow, nullptr);
		ASSERT_TRUE(cs.bind.bindless_heap.used);
		EXPECT_EQ(cs.bind.bindless_heap.descriptor_set_slot, 1u);
		EXPECT_EQ(cs.bind.bindless_heap.texture_heap_base, kTexHeapBase);
		EXPECT_EQ(cs.bind.bindless_heap.texture_heap_bytes, kTexHeapBytes);
		ASSERT_EQ(cs.bind.bindless_heap.loads.Size(), 1u);
		EXPECT_TRUE(cs.bind.bindless_heap.loads.At(0).skip_raw_load);
		ASSERT_EQ(cs.bind.bindless_heap.consumers.Size(), 3u);

		// Shader cache key must ignore runtime heap address/size.
		const uint32_t        dummy_code[2] = {0xbf810000u, 0u};
		HW::ComputeShaderInfo cs_regs {};
		cs_regs.cs_regs.data_addr                     = reinterpret_cast<uint64_t>(dummy_code);
		auto cs_moved                         = cs;
		cs_moved.bind.bindless_heap.texture_heap_base  = 0x70000000ull;
		cs_moved.bind.bindless_heap.texture_heap_bytes = 8u * 1024u * 1024u;
		EXPECT_EQ(ShaderGetIdCS(&cs_regs, &cs), ShaderGetIdCS(&cs_regs, &cs_moved));

		cs.bind.device_address_used = true;
		ShaderCalcBindingIndices(&cs.bind);
		const auto       source = SpirvGenerateSource(code, nullptr, nullptr, &cs);
		Vector<uint32_t> binary;
		String8          error;
		EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
		EXPECT_GT(binary.Size(), 0u);
	}

	// 2. Mixed pixel shader: regular 2D/2DA/3D float+uint textures + regular sampler + bindless T# & S#
	//    + implicit ImageSample (OpDPdx/OpDPdy above guard) + ImageSampleDrefLz + ImageGather4.
	{
		ShaderCode code;
		code.SetType(ShaderType::Pixel);
		auto add = [&code](ShaderInstruction inst)
		{
			inst.pc = code.GetInstructions().Size() * 4u;
			code.GetInstructions().Add(inst);
		};
		{
			ShaderInstruction i {};
			i.type              = ShaderInstructionType::SLoadDwordx4;
			i.format            = ShaderInstructionFormat::Sdst4SbaseSoffset;
			i.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 40, .size = 4};
			i.src_num           = 2;
			i.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
			i.src[1]            = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
			i.src[1].constant.u = 16u;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type              = ShaderInstructionType::SLoadDwordx4;
			i.format            = ShaderInstructionFormat::Sdst4SbaseSoffset;
			i.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 44, .size = 4};
			i.src_num           = 2;
			i.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
			i.src[1]            = {.type = ShaderOperandType::IntegerInlineConstant, .size = 1};
			i.src[1].constant.u = 32u;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type    = ShaderInstructionType::SBufferLoadDwordx8;
			i.format  = ShaderInstructionFormat::Sdst8SvSoffset;
			i.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.src_num = 2;
			i.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 40, .size = 4};
			i.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 50, .size = 1};
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type    = ShaderInstructionType::SBufferLoadDwordx4;
			i.format  = ShaderInstructionFormat::Sdst4SvSoffset;
			i.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 4};
			i.src_num = 2;
			i.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 44, .size = 4};
			i.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 51, .size = 1};
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type           = ShaderInstructionType::ImageSample;
			i.format         = ShaderInstructionFormat::VdataVaddr2StSsMimgDmask;
			i.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
			i.src_num        = 3;
			i.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 10, .size = 2};
			i.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 4};
			i.mimg_dimension = 1u;
			i.mimg_dmask     = 0xfu;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type           = ShaderInstructionType::ImageSampleDrefLz;
			i.format         = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
			i.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 1};
			i.src_num        = 3;
			i.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 10, .size = 3};
			i.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 4};
			i.mimg_dimension = 1u;
			i.mimg_dmask     = 0x1u;
			add(i);
		}
		{
			ShaderInstruction i {};
			i.type           = ShaderInstructionType::ImageGather4;
			i.format         = ShaderInstructionFormat::VdataVaddr2StSsMimgDmask;
			i.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 4};
			i.src_num        = 3;
			i.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 10, .size = 2};
			i.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
			i.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 4};
			i.mimg_dimension = 1u;
			i.mimg_dmask     = 0x1u;
			add(i);
		}
		{
			ShaderInstruction end {};
			end.type   = ShaderInstructionType::SEndpgm;
			end.format = ShaderInstructionFormat::Empty;
			add(end);
		}

		ShaderPixelInputInfo ps {};
		// Pre-populate regular 2D/2DA/3D float+uint textures + regular sampler to prove OpTypeImage deduplication.
		ps.bind.textures2D.textures_num                  = 4;
		ps.bind.textures2D.textures2d_sampled_num        = 2;
		ps.bind.textures2D.textures2d_sampled_uint_num   = 1;
		ps.bind.textures2D.textures2d_array_sampled_num  = 1;
		ps.bind.textures2D.textures3d_sampled_num        = 1;
		ps.bind.textures2D.desc[0].start_register        = 60;
		ps.bind.textures2D.desc[0].usage                 = ShaderTextureUsage::ReadOnly;
		ps.bind.textures2D.desc[0].texture.fields[1]     = 71u << 20u; // float
		ps.bind.textures2D.desc[0].texture.fields[3]     = 9u << 28u;  // 2D
		ps.bind.textures2D.desc[1].start_register        = 68;
		ps.bind.textures2D.desc[1].usage                 = ShaderTextureUsage::ReadOnly;
		ps.bind.textures2D.desc[1].texture.fields[1]     = 20u << 20u; // uint (R32_UINT)
		ps.bind.textures2D.desc[1].texture.fields[3]     = 9u << 28u;  // 2D
		ps.bind.textures2D.desc[2].start_register        = 76;
		ps.bind.textures2D.desc[2].usage                 = ShaderTextureUsage::ReadOnly;
		ps.bind.textures2D.desc[2].texture.fields[1]     = 71u << 20u;
		ps.bind.textures2D.desc[2].texture.fields[3]     = 13u << 28u; // 2D array
		ps.bind.textures2D.desc[3].start_register        = 84;
		ps.bind.textures2D.desc[3].usage                 = ShaderTextureUsage::ReadOnly;
		ps.bind.textures2D.desc[3].texture.fields[1]     = 71u << 20u;
		ps.bind.textures2D.desc[3].texture.fields[3]     = 10u << 28u; // 3D
		ps.bind.samplers.samplers_num                    = 1;
		ps.bind.samplers.start_register[0]               = 92;

		const auto flow = ShaderScalarFlowOf(code);
		ASSERT_NE(flow, nullptr);
		ShaderCollectBindlessHeapResources(code, &ps.bind, user_sgpr, 2, 0, *flow, nullptr);
		ASSERT_TRUE(ps.bind.bindless_heap.used);
		EXPECT_EQ(ps.bind.bindless_heap.descriptor_set_slot, 3u);
		EXPECT_TRUE(ps.bind.bindless_heap.uses_texture_heap);
		EXPECT_TRUE(ps.bind.bindless_heap.uses_sampler_heap);
		ASSERT_EQ(ps.bind.bindless_heap.consumers.Size(), 3u);

		ps.bind.device_address_used = true;
		ShaderCalcBindingIndices(&ps.bind);
		const auto       source = SpirvGenerateSource(code, nullptr, &ps, nullptr);
		Vector<uint32_t> binary;
		String8          error;
		EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
		EXPECT_GT(binary.Size(), 0u);
	}

	Config::SetNextGen(prev_next_gen);
}

// A store V# the program builds from user data: words 0 and 2 copied, word 1
// the user word with a stride OR'd in (S_OR_B32, or a copy and S_BITSET1_B32
// with set_bit), word 3 a literal. With rewrite_source the OR reads s1 after
// an add has replaced its user-data value. With statically_bound the user data
// at s8..s11 is itself a bound V#, which the program then overwrites.
static ShaderBindResources CollectComposedUserVsharp(bool rewrite_source, bool set_bit = false, bool statically_bound = false)
{
	const auto sgpr    = [](int reg) { return ShaderOperand {.type = ShaderOperandType::Sgpr, .register_id = reg, .size = 1}; };
	const auto literal = [](uint32_t value)
	{
		ShaderOperand operand {};
		operand.type       = ShaderOperandType::LiteralConstant;
		operand.constant.u = value;
		return operand;
	};
	const auto scalar = [](ShaderInstructionType type, ShaderOperand dst, ShaderOperand src0, const ShaderOperand* src1)
	{
		ShaderInstruction inst {};
		inst.type    = type;
		inst.dst     = dst;
		inst.src[0]  = src0;
		inst.src_num = 1;
		if (src1 != nullptr)
		{
			inst.src[1]  = *src1;
			inst.src_num = 2;
		}
		return inst;
	};
	const auto stride     = literal(0x100000u);
	const auto four       = literal(4u);
	const auto stride_bit = literal(20u);
	std::vector<ShaderInstruction> program;
	program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(8), sgpr(0), nullptr));
	program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(10), sgpr(2), nullptr));
	program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(11), literal(0x16204u), nullptr));
	if (rewrite_source)
	{
		program.push_back(scalar(ShaderInstructionType::SAddU32, sgpr(1), sgpr(1), &four));
	}
	if (set_bit)
	{
		const auto s9 = sgpr(9);
		program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(9), sgpr(1), nullptr));
		program.push_back(scalar(ShaderInstructionType::SBitset1B32, sgpr(9), stride_bit, &s9));
	} else
	{
		program.push_back(scalar(ShaderInstructionType::SOrB32, sgpr(9), sgpr(1), &stride));
	}
	ShaderInstruction store {};
	store.type    = ShaderInstructionType::BufferStoreDwordx4;
	store.format  = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
	store.dst     = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	store.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 14, .size = 1};
	store.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 4};
	store.src[2]  = literal(0u);
	store.src_num = 3;
	program.push_back(store);
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	program.push_back(end);
	uint32_t pc = 0;
	for (auto& inst: program)
	{
		inst.pc = pc;
		pc += 8;
	}
	auto code = GsUserDataProgram(program);
	code.SetType(ShaderType::Compute);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x40001000u;
	user_sgpr.value[1] = 0x00000002u;
	user_sgpr.value[2] = 0x00000100u;
	ShaderBindResources bind {};
	if (statically_bound)
	{
		bind.storage_buffers.buffers_num       = 1;
		bind.storage_buffers.start_register[0] = 8;
		bind.storage_buffers.buffers[0].fields[0] = 0x1000u;
		bind.storage_buffers.buffers[0].fields[3] = 0x16204u;
	}
	ShaderCollectAssembledBufferDescriptors(code, &bind, user_sgpr, 4, 0, *ShaderScalarFlowOf(code), nullptr);
	return bind;
}

TEST(EmulatorShaderResourcePointers, ComposedUserDataVsharpBindsAWritableBuffer)
{
	for (const bool set_bit: {false, true})
	{
		SCOPED_TRACE(set_bit ? "S_BITSET1_B32" : "S_OR_B32");
		const auto bind = CollectComposedUserVsharp(false, set_bit);
		ASSERT_EQ(bind.assembled_descriptors.Size(), 1u);
		const auto& record = bind.assembled_descriptors.At(0);
		EXPECT_EQ(record.register_id, 8);
		ASSERT_GE(record.resource_index, 0);
		ASSERT_LT(record.resource_index, bind.storage_buffers.buffers_num);
		const auto& fields = bind.storage_buffers.buffers[record.resource_index].fields;
		EXPECT_EQ(fields[0], 0x40001000u);
		EXPECT_EQ(fields[1], 0x00100002u);
		EXPECT_EQ(fields[2], 0x00000100u);
		EXPECT_EQ(fields[3], 0x00016204u);
		EXPECT_EQ(bind.storage_buffers.usages[record.resource_index], ShaderStorageUsage::ReadWrite);
	}
}

TEST(EmulatorShaderResourcePointers, ComposedVsharpOverAStaticallyBoundRegisterBindsItsOwnBuffer)
{
	const auto bind = CollectComposedUserVsharp(false, false, true);
	ASSERT_EQ(bind.assembled_descriptors.Size(), 1u);
	const auto& record = bind.assembled_descriptors.At(0);
	EXPECT_EQ(record.register_id, 8);
	ASSERT_EQ(record.resource_index, 1);
	const auto& fields = bind.storage_buffers.buffers[1].fields;
	EXPECT_EQ(fields[0], 0x40001000u);
	EXPECT_EQ(fields[1], 0x00100002u);
	EXPECT_EQ(fields[2], 0x00000100u);
	EXPECT_EQ(fields[3], 0x00016204u);
}

// A store through the user data at s[0:3] as it is: bound here only when no
// static binding already describes those registers.
static ShaderBindResources CollectInPlaceUserVsharp(bool statically_bound)
{
	ShaderInstruction store {};
	store.type    = ShaderInstructionType::BufferStoreDword;
	store.format  = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
	store.dst     = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
	store.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1};
	store.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	store.src[2].type = ShaderOperandType::IntegerInlineConstant;
	store.src_num = 3;
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	end.pc   = 8;
	auto code = GsUserDataProgram({store, end});
	code.SetType(ShaderType::Compute);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x9399a3a0u;
	user_sgpr.value[1] = 0x00080010u;
	user_sgpr.value[2] = 0x00000002u;
	user_sgpr.value[3] = 0x00005204u;
	ShaderBindResources bind {};
	if (statically_bound)
	{
		bind.storage_buffers.buffers_num       = 1;
		bind.storage_buffers.start_register[0] = 0;
		for (int field = 0; field < 4; ++field)
		{
			bind.storage_buffers.buffers[0].fields[field] = user_sgpr.value[field];
		}
	}
	ShaderCollectAssembledBufferDescriptors(code, &bind, user_sgpr, 4, 0, *ShaderScalarFlowOf(code), nullptr);
	return bind;
}

TEST(EmulatorShaderResourcePointers, InPlaceUserVsharpWithoutStaticBindingBindsAWritableBuffer)
{
	const auto bind = CollectInPlaceUserVsharp(false);
	ASSERT_EQ(bind.assembled_descriptors.Size(), 1u);
	const auto& record = bind.assembled_descriptors.At(0);
	EXPECT_EQ(record.register_id, 0);
	ASSERT_EQ(record.resource_index, 0);
	const auto& fields = bind.storage_buffers.buffers[0].fields;
	EXPECT_EQ(fields[0], 0x9399a3a0u);
	EXPECT_EQ(fields[1], 0x00080010u);
	EXPECT_EQ(fields[2], 0x00000002u);
	EXPECT_EQ(fields[3], 0x00005204u);
	EXPECT_EQ(bind.storage_buffers.usages[0], ShaderStorageUsage::ReadWrite);

	const auto bound = CollectInPlaceUserVsharp(true);
	EXPECT_EQ(bound.assembled_descriptors.Size(), 0u);
	EXPECT_EQ(bound.storage_buffers.buffers_num, 1);
}

// A spin on a status word: the program rebuilds the statically bound V# at
// s[0:3] from other user words, polls it with a GLC load and may store to it.
// With guest device addressing on, the load reads its bound slot whether or not
// the program writes it: word 0 of the row its V# registers take is the slot
// index, so a guest address read through it would miss and return zeros.
TEST(EmulatorShaderResourcePointers, GlcLoadThroughAnAssembledVsharpReadsTheRowItsStoresWrite)
{
	for (const bool with_store: {true, false})
	{
		SCOPED_TRACE(with_store ? "load and store" : "load only");
		if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
		Config::SetNextGen(true);
		Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
		const auto sgpr = [](int reg) { return ShaderOperand {.type = ShaderOperandType::Sgpr, .register_id = reg, .size = 1}; };
		const auto literal = [](uint32_t value)
		{
			ShaderOperand operand {};
			operand.type       = ShaderOperandType::LiteralConstant;
			operand.constant.u = value;
			return operand;
		};
		const auto scalar = [](ShaderInstructionType type, ShaderOperand dst, ShaderOperand src0, ShaderOperand src1, int src_num)
		{
			ShaderInstruction inst {};
			inst.type    = type;
			inst.dst     = dst;
			inst.src[0]  = src0;
			inst.src[1]  = src1;
			inst.src_num = src_num;
			inst.format  = src_num == 1 ? ShaderInstructionFormat::SVdstSVsrc0 : ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
			return inst;
		};
		const auto access = [](ShaderInstructionType type, bool glc)
		{
			ShaderInstruction inst {};
			inst.type                    = type;
			inst.format                  = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
			inst.dst                     = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
			inst.src[0]                  = {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1};
			inst.src[1]                  = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
			inst.src[2].type             = ShaderOperandType::IntegerInlineConstant;
			inst.src_num                 = 3;
			inst.buffer_idxen            = true;
			inst.buffer_flags            = 0;
			inst.buffer_return_old_value = glc;
			return inst;
		};
		std::vector<ShaderInstruction> program;
		program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(0), sgpr(8), {}, 1));
		program.push_back(scalar(ShaderInstructionType::SOrB32, sgpr(1), sgpr(9), literal(0x140000u), 2));
		program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(2), sgpr(13), {}, 1));
		program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(3), literal(0x16204u), {}, 1));
		program.push_back(access(ShaderInstructionType::BufferLoadDword, true));
		if (with_store) { program.push_back(access(ShaderInstructionType::BufferStoreDword, false)); }
		ShaderInstruction end {};
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		program.push_back(end);
		uint32_t pc = 0;
		for (auto& inst: program)
		{
			inst.pc = pc;
			pc += 8;
		}
		auto code = GsUserDataProgram(program);
		code.SetType(ShaderType::Compute);
		HW::UserSgprInfo user_sgpr {};
		user_sgpr.value[0]  = 0x9399c780u;
		user_sgpr.value[1]  = 0x00040010u;
		user_sgpr.value[2]  = 0x00000001u;
		user_sgpr.value[3]  = 0x00005204u;
		user_sgpr.value[8]  = 0x9399c784u;
		user_sgpr.value[9]  = 0x00000010u;
		user_sgpr.value[13] = 0x00000003u;
		ShaderComputeInputInfo cs {};
		cs.threads_num[0] = 64;
		cs.threads_num[1] = cs.threads_num[2] = 1;
		cs.bind.storage_buffers.buffers_num       = 1;
		cs.bind.storage_buffers.start_register[0] = 0;
		for (int field = 0; field < 4; ++field)
		{
			cs.bind.storage_buffers.buffers[0].fields[field] = user_sgpr.value[field];
		}
		const auto& flow = *ShaderScalarFlowOf(code);
		ShaderCollectRedefinedBufferDescriptors(code, &cs.bind, 0, flow);
		ShaderCollectAssembledBufferDescriptors(code, &cs.bind, user_sgpr, 16, 0, flow, nullptr);
		ASSERT_EQ(cs.bind.assembled_descriptors.Size(), with_store ? 2u : 1u);
		cs.bind.device_address_used = true;
		ShaderCalcBindingIndices(&cs.bind);
		const auto source = SpirvGenerateSource(code, nullptr, nullptr, &cs);
		ASSERT_FALSE(source.IsEmpty());
		EXPECT_FALSE(source.ContainsStr("OpFunctionCall %ulong %guest_device_address")) << "no guest address read";
		EXPECT_TRUE(source.ContainsStr("OpFunctionCall %void %buffer_load_float1")) << "the load reads its bound slot";
		EXPECT_TRUE(source.ContainsStr("OpMemberDecorate %BufferObject 0 Coherent")) << "the GLC load rereads the row";
		Kyty::Vector<uint32_t> binary;
		String8                error;
		EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
	}
}

// The OR reads s1 after s_add_u32 s1, s1, 4: word 1 is the rewritten value
// with the stride, never the stale user word 0x00100002.
TEST(EmulatorShaderResourcePointers, ComposedUserDataVsharpComputesARewrittenSource)
{
	const auto bind = CollectComposedUserVsharp(true);
	ASSERT_EQ(bind.assembled_descriptors.Size(), 1u);
	const int resource = bind.assembled_descriptors.At(0).resource_index;
	ASSERT_GE(resource, 0);
	EXPECT_EQ(bind.storage_buffers.buffers[resource].fields[1], 0x00100006u);
}

// A store V# whose record count is a dword the program loads from the table
// that user data s[2:3] points to (s_load_dword s14, s[2:3], 124) and copies
// into word 2; the other words come from user data and a literal.
TEST(EmulatorShaderResourcePointers, ComposedVsharpTakesItsCountFromTheUserTable)
{
	const auto sgpr = [](int reg, int size = 1) { return ShaderOperand {.type = ShaderOperandType::Sgpr, .register_id = reg, .size = size}; };
	const auto literal = [](uint32_t value)
	{
		ShaderOperand operand {};
		operand.type       = ShaderOperandType::LiteralConstant;
		operand.constant.u = value;
		return operand;
	};
	const auto scalar = [](ShaderInstructionType type, ShaderOperand dst, ShaderOperand src0, ShaderOperand src1, int src_num)
	{
		ShaderInstruction inst {};
		inst.type    = type;
		inst.dst     = dst;
		inst.src[0]  = src0;
		inst.src[1]  = src1;
		inst.src_num = src_num;
		return inst;
	};
	std::vector<ShaderInstruction> program;
	program.push_back(scalar(ShaderInstructionType::SLoadDword, sgpr(14), sgpr(2, 2), literal(124u), 2));
	program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(8), sgpr(0), {}, 1));
	program.push_back(scalar(ShaderInstructionType::SOrB32, sgpr(9), sgpr(1), literal(0x100000u), 2));
	program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(10), sgpr(14), {}, 1));
	program.push_back(scalar(ShaderInstructionType::SMovB32, sgpr(11), literal(0x16204u), {}, 1));
	ShaderInstruction store {};
	store.type    = ShaderInstructionType::BufferStoreDwordx4;
	store.format  = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
	store.dst     = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	store.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 14, .size = 1};
	store.src[1]  = sgpr(8, 4);
	store.src[2]  = literal(0u);
	store.src_num = 3;
	program.push_back(store);
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	program.push_back(end);
	uint32_t pc = 0;
	for (auto& inst: program)
	{
		inst.pc = pc;
		pc += 8;
	}
	auto code = GsUserDataProgram(program);
	code.SetType(ShaderType::Compute);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x40001000u;
	user_sgpr.value[1] = 0x00000002u;
	user_sgpr.value[2] = 0x20000000u;

	struct TableReader final: ShaderGuestDescriptorReader
	{
		bool readable = true;
		bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (!readable || addr != 0x20000000ull + 124u || dwords != 1u) { return false; }
			*out = 7u;
			return true;
		}
	};
	TableReader                       reader;
	ScopedShaderGuestDescriptorReader scope(&reader);
	ShaderBindResources               bind {};
	ShaderCollectAssembledBufferDescriptors(code, &bind, user_sgpr, 4, 0, *ShaderScalarFlowOf(code), nullptr);
	ASSERT_EQ(bind.assembled_descriptors.Size(), 1u);
	const auto& record = bind.assembled_descriptors.At(0);
	EXPECT_EQ(record.register_id, 8);
	ASSERT_GE(record.resource_index, 0);
	ASSERT_LT(record.resource_index, bind.storage_buffers.buffers_num);
	const auto& fields = bind.storage_buffers.buffers[record.resource_index].fields;
	EXPECT_EQ(fields[0], 0x40001000u);
	EXPECT_EQ(fields[1], 0x00100002u);
	EXPECT_EQ(fields[2], 7u);
	EXPECT_EQ(fields[3], 0x00016204u);
	EXPECT_EQ(bind.storage_buffers.usages[record.resource_index], ShaderStorageUsage::ReadWrite);

	// An unreadable table leaves the V# unknown at bind.
	reader.readable = false;
	ShaderBindResources unread {};
	ShaderCollectAssembledBufferDescriptors(code, &unread, user_sgpr, 4, 0, *ShaderScalarFlowOf(code), nullptr);
	EXPECT_EQ(unread.assembled_descriptors.Size(), 0u);
}

// Builders for programs that compute V# words from user data at bind time.
static ShaderOperand BindScalarSgpr(int reg, int size = 1)
{
	return ShaderOperand {.type = ShaderOperandType::Sgpr, .register_id = reg, .size = size};
}

static ShaderOperand BindScalarLiteral(uint32_t value)
{
	ShaderOperand operand {};
	operand.type       = ShaderOperandType::LiteralConstant;
	operand.constant.u = value;
	return operand;
}

static ShaderInstruction BindScalarOp(ShaderInstructionType type, ShaderOperand dst, ShaderOperand src0, ShaderOperand src1 = {},
                                      int src_num = 2)
{
	ShaderInstruction inst {};
	inst.type    = type;
	inst.dst     = dst;
	inst.src[0]  = src0;
	inst.src[1]  = src1;
	inst.src_num = src_num;
	return inst;
}

// A dword store through s[descriptor:descriptor+3], then the program end.
static ShaderCode BindScalarStoreProgram(std::vector<ShaderInstruction> program, int descriptor)
{
	ShaderInstruction store {};
	store.type    = ShaderInstructionType::BufferStoreDword;
	store.format  = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
	store.dst     = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
	store.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1};
	store.src[1]  = BindScalarSgpr(descriptor, 4);
	store.src[2]  = BindScalarLiteral(0u);
	store.src_num = 3;
	program.push_back(store);
	ShaderInstruction end {};
	end.type = ShaderInstructionType::SEndpgm;
	program.push_back(end);
	uint32_t pc = 0;
	for (auto& inst: program)
	{
		inst.pc = pc;
		pc += 8;
	}
	auto code = GsUserDataProgram(program);
	code.SetType(ShaderType::Compute);
	return code;
}

// Guest dwords keyed by address; any other read fails.
struct BindScalarTableReader final: ShaderGuestDescriptorReader
{
	std::map<uint64_t, uint32_t> dwords;
	bool                         Read(uint64_t addr, uint32_t count, uint32_t* out) override
	{
		const auto found = dwords.find(addr);
		if (count != 1u || found == dwords.end()) { return false; }
		*out = found->second;
		return true;
	}
};

// The table pointer is {s0 & -2, s1}; bit 0 of s0 selects the V# pair at
// offset 48 or 56 (s_andn2 1, s0; s_lshl3_add_u32 vcc_lo, s22, 48), loaded
// through vcc_lo; the count is the table dword at 124.
static std::array<uint32_t, 4> BindScalarSelectedVsharp(uint32_t s0, bool* found)
{
	const ShaderOperand vcc_lo {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 1};
	std::vector<ShaderInstruction> program;
	program.push_back(BindScalarOp(ShaderInstructionType::SAndB32, BindScalarSgpr(12), BindScalarLiteral(0xfffffffeu), BindScalarSgpr(0)));
	program.push_back(BindScalarOp(ShaderInstructionType::SMovB32, BindScalarSgpr(13), BindScalarSgpr(1), {}, 1));
	program.push_back(BindScalarOp(ShaderInstructionType::SAndB32, BindScalarSgpr(1), BindScalarLiteral(1u), BindScalarSgpr(0)));
	program.push_back(BindScalarOp(ShaderInstructionType::SLoadDword, BindScalarSgpr(26), BindScalarSgpr(12, 2), BindScalarLiteral(124u)));
	program.push_back(BindScalarOp(ShaderInstructionType::SAndn2B32, BindScalarSgpr(22), BindScalarLiteral(1u), BindScalarSgpr(0)));
	program.push_back(BindScalarOp(ShaderInstructionType::SLshl3AddU32, vcc_lo, BindScalarSgpr(22), BindScalarLiteral(48u)));
	program.push_back(BindScalarOp(ShaderInstructionType::SMovB32, BindScalarSgpr(10), BindScalarSgpr(26), {}, 1));
	program.push_back(BindScalarOp(ShaderInstructionType::SLoadDwordx2, BindScalarSgpr(8, 2), BindScalarSgpr(12, 2), vcc_lo));
	program.push_back(BindScalarOp(ShaderInstructionType::SMovB32, BindScalarSgpr(11), BindScalarLiteral(0x16204u), {}, 1));
	program.push_back(BindScalarOp(ShaderInstructionType::SBitset1B32, BindScalarSgpr(9), BindScalarLiteral(18u), BindScalarSgpr(9)));
	const auto code = BindScalarStoreProgram(program, 8);

	BindScalarTableReader reader;
	reader.dwords = {{0x20000000ull + 48u, 0x11110000u}, {0x20000000ull + 52u, 0x00000001u}, {0x20000000ull + 56u, 0x22220000u},
	                 {0x20000000ull + 60u, 0x00000002u}, {0x20000000ull + 124u, 640u}};
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo                  user_sgpr {};
	user_sgpr.value[0] = s0;
	ShaderBindResources bind {};
	ShaderCollectAssembledBufferDescriptors(code, &bind, user_sgpr, 4, 0, *ShaderScalarFlowOf(code), nullptr);
	*found = bind.assembled_descriptors.Size() == 1u && bind.assembled_descriptors.At(0).resource_index >= 0;
	if (!*found)
	{
		return {};
	}
	const int resource = bind.assembled_descriptors.At(0).resource_index;
	EXPECT_TRUE(bind.storage_buffers.raw_vmem_oob_guarded[resource]);
	const auto& fields = bind.storage_buffers.buffers[resource].fields;
	return {fields[0], fields[1], fields[2], fields[3]};
}

TEST(EmulatorShaderResourcePointers, ComposedVsharpSelectsItsTableEntryFromUserData)
{
	bool found = false;
	auto words = BindScalarSelectedVsharp(0x20000001u, &found);
	ASSERT_TRUE(found);
	EXPECT_EQ(words, (std::array<uint32_t, 4> {0x11110000u, 0x00040001u, 640u, 0x16204u}));
	words = BindScalarSelectedVsharp(0x20000000u, &found);
	ASSERT_TRUE(found);
	EXPECT_EQ(words, (std::array<uint32_t, 4> {0x22220000u, 0x00040002u, 640u, 0x16204u}));
}

// A V# base offset by a table dword with a 64-bit add (s_add_u32 then
// s_addc_u32 reading its carry, a move and a prefetch between them); an SCC
// write between them refuses the V#.
static bool BindScalarCarriedVsharp(bool clobber_scc, std::array<uint32_t, 4>* words)
{
	const ShaderOperand vcc {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 2};
	const ShaderOperand vcc_lo {.type = ShaderOperandType::VccLo, .register_id = 0, .size = 1};
	const ShaderOperand vcc_hi {.type = ShaderOperandType::VccHi, .register_id = 0, .size = 1};
	std::vector<ShaderInstruction> program;
	program.push_back(BindScalarOp(ShaderInstructionType::SLoadDwordx2, vcc, BindScalarSgpr(2, 2), BindScalarLiteral(72u)));
	program.push_back(BindScalarOp(ShaderInstructionType::SAddU32, BindScalarSgpr(4), vcc_lo, BindScalarSgpr(2)));
	program.push_back(BindScalarOp(ShaderInstructionType::VMovB32, {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1},
	                               BindScalarLiteral(0u), {}, 1));
	program.push_back(BindScalarOp(ShaderInstructionType::SInstPrefetch, {}, BindScalarLiteral(0u), {}, 1));
	if (clobber_scc)
	{
		program.push_back(BindScalarOp(ShaderInstructionType::SAndB32, BindScalarSgpr(20), BindScalarSgpr(20), BindScalarLiteral(1u)));
	}
	program.push_back(BindScalarOp(ShaderInstructionType::SAddcU32, BindScalarSgpr(5), vcc_hi, BindScalarSgpr(3)));
	program.push_back(BindScalarOp(ShaderInstructionType::SMovB32, BindScalarSgpr(6), BindScalarLiteral(16u), {}, 1));
	program.push_back(BindScalarOp(ShaderInstructionType::SMovB32, BindScalarSgpr(7), BindScalarLiteral(0x16204u), {}, 1));
	program.push_back(BindScalarOp(ShaderInstructionType::SBitset1B32, BindScalarSgpr(5), BindScalarLiteral(18u), BindScalarSgpr(5)));
	const auto code = BindScalarStoreProgram(program, 4);

	BindScalarTableReader reader;
	reader.dwords = {{0x2f0000000ull + 72u, 0x20000000u}, {0x2f0000000ull + 76u, 0u}};
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo                  user_sgpr {};
	user_sgpr.value[2] = 0xf0000000u;
	user_sgpr.value[3] = 0x00000002u;
	ShaderBindResources bind {};
	ShaderCollectAssembledBufferDescriptors(code, &bind, user_sgpr, 4, 0, *ShaderScalarFlowOf(code), nullptr);
	if (bind.assembled_descriptors.Size() != 1u || bind.assembled_descriptors.At(0).resource_index < 0)
	{
		return false;
	}
	const auto& fields = bind.storage_buffers.buffers[bind.assembled_descriptors.At(0).resource_index].fields;
	*words             = {fields[0], fields[1], fields[2], fields[3]};
	return true;
}

TEST(EmulatorShaderResourcePointers, ComposedVsharpAddsTheCarryOfItsBaseOffset)
{
	std::array<uint32_t, 4> words {};
	ASSERT_TRUE(BindScalarCarriedVsharp(false, &words));
	// 0x2_f0000000 + 0x20000000 carries into the high word: 2 + 0 + 1, then bit 18.
	EXPECT_EQ(words, (std::array<uint32_t, 4> {0x10000000u, 0x00040003u, 16u, 0x16204u}));
	EXPECT_FALSE(BindScalarCarriedVsharp(true, &words));
}

// A waterfall over a heap T#: the lane compare names s[7:8] right before the
// heap V# s[8:11] is read, and the S# is built from constants.
static ShaderBindResources CollectWaterfallHeapSample(bool wave32)
{
	constexpr uint64_t kSrtBase     = 0x40000000ull;
	constexpr uint64_t kTexHeapBase = 0x50000000ull;
	std::array<uint32_t, 12> srt {};
	srt[4] = static_cast<uint32_t>(kTexHeapBase);
	srt[5] = static_cast<uint32_t>(kTexHeapBase >> 32u);
	srt[6] = 4u * 1024u * 1024u;

	struct SrtReader final : ShaderGuestDescriptorReader
	{
		const std::array<uint32_t, 12>* words = nullptr;
		bool Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr < kSrtBase || addr + dwords * 4ull > kSrtBase + words->size() * 4ull) { return false; }
			std::copy_n(words->begin() + static_cast<std::ptrdiff_t>((addr - kSrtBase) / 4ull), dwords, out);
			return true;
		}
	} reader;
	reader.words = &srt;
	ScopedShaderGuestDescriptorReader scope(&reader);

	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = static_cast<uint32_t>(kSrtBase);
	user_sgpr.value[1] = static_cast<uint32_t>(kSrtBase >> 32u);

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	auto add = [&code](ShaderInstruction inst)
	{
		inst.pc = code.GetInstructions().Size() * 4u;
		code.GetInstructions().Add(inst);
	};
	auto constant = [](uint32_t value)
	{
		ShaderOperand operand {.type = ShaderOperandType::LiteralConstant, .size = 1};
		operand.constant.u = value;
		return operand;
	};
	ShaderInstruction table {.type = ShaderInstructionType::SLoadDwordx8, .format = ShaderInstructionFormat::Sdst8SbaseSoffset};
	table.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	table.src_num = 2;
	table.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	table.src[1]  = constant(16u);
	add(table);
	ShaderInstruction first {.type = ShaderInstructionType::VReadfirstlaneB32, .format = ShaderInstructionFormat::SVdstSVsrc0};
	first.dst     = {.type = ShaderOperandType::VccLo, .size = 1};
	first.src_num = 1;
	first.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 22, .size = 1};
	add(first);
	ShaderInstruction lanes {.type = ShaderInstructionType::VCmpEqU32, .format = ShaderInstructionFormat::SmaskVsrc0Vsrc1};
	lanes.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 7, .size = 2};
	lanes.src_num = 2;
	lanes.src[0]  = {.type = ShaderOperandType::VccLo, .size = 1};
	lanes.src[1]  = {.type = ShaderOperandType::Vgpr, .register_id = 22, .size = 1};
	add(lanes);
	ShaderInstruction scale {.type = ShaderInstructionType::SLshlB32, .format = ShaderInstructionFormat::SVdstSVsrc0SVsrc1};
	scale.dst     = {.type = ShaderOperandType::VccLo, .size = 1};
	scale.src_num = 2;
	scale.src[0]  = {.type = ShaderOperandType::VccLo, .size = 1};
	scale.src[1]  = constant(5u);
	add(scale);
	ShaderInstruction tsharp {.type = ShaderInstructionType::SBufferLoadDwordx8, .format = ShaderInstructionFormat::Sdst8SvSoffset};
	tsharp.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 8};
	tsharp.src_num = 2;
	tsharp.src[0]  = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 4};
	tsharp.src[1]  = {.type = ShaderOperandType::VccLo, .size = 1};
	add(tsharp);
	ShaderInstruction word0 {.type = ShaderInstructionType::SMovkI32, .format = ShaderInstructionFormat::SVdstSVsrc0};
	word0.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 1};
	word0.src_num = 1;
	word0.src[0]  = constant(438u);
	add(word0);
	ShaderInstruction word1 {.type = ShaderInstructionType::SBfmB32, .format = ShaderInstructionFormat::SVdstSVsrc0SVsrc1};
	word1.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 1, .size = 1};
	word1.src_num = 2;
	word1.src[0]  = constant(12u);
	word1.src[1]  = constant(12u);
	add(word1);
	ShaderInstruction words23 {.type = ShaderInstructionType::SMovB64, .format = ShaderInstructionFormat::Sdst2Ssrc02};
	words23.dst     = {.type = ShaderOperandType::Sgpr, .register_id = 2, .size = 2};
	words23.src_num = 1;
	words23.src[0]  = constant(0x06500000u);
	add(words23);
	ShaderInstruction sample {.type = ShaderInstructionType::ImageSampleLz, .format = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask};
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 19, .size = 1};
	sample.src_num        = 3;
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 29, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	sample.mimg_dimension = 1u;
	sample.mimg_dmask     = 0x2u;
	add(sample);
	add({.type = ShaderInstructionType::SEndpgm, .format = ShaderInstructionFormat::Empty});
	if (wave32)
	{
		code.SetWave32Masks();
	}

	ShaderBindResources bind {};
	ShaderParsedUsage   info {};
	const auto          flow = ShaderScalarFlowOf(code, wave32 ? 32u : 64u);
	ShaderCollectConstantSamplers(code, &bind, &info, 0, nullptr);
	ShaderCollectBindlessHeapResources(code, &bind, user_sgpr, 2, 0, *flow, nullptr);
	return bind;
}

TEST(EmulatorShaderResourcePointers, Wave32WaterfallBindsAHeapTextureWithAConstantSampler)
{
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);
	const auto bind = CollectWaterfallHeapSample(true);
	Config::SetNextGen(prev_next_gen);
	ASSERT_TRUE(bind.bindless_heap.used);
	EXPECT_EQ(bind.bindless_heap.texture_heap_base, 0x50000000ull);
	ASSERT_EQ(bind.bindless_heap.loads.Size(), 1u);
	EXPECT_EQ(bind.bindless_heap.loads.At(0).load_pc, 16u);
	ASSERT_EQ(bind.bindless_heap.consumers.Size(), 1u);
	EXPECT_TRUE(bind.bindless_heap.consumers.At(0).bindless_texture);
	EXPECT_FALSE(bind.bindless_heap.consumers.At(0).bindless_sampler);
}

TEST(EmulatorShaderResourcePointers, Wave64WaterfallCompareRedefinesTheHeapVsharp)
{
	const bool prev_next_gen = Config::IsNextGen();
	Config::SetNextGen(true);
	const auto bind = CollectWaterfallHeapSample(false);
	Config::SetNextGen(prev_next_gen);
	EXPECT_FALSE(bind.bindless_heap.used);
}

// A pixel shader S# whose word 3 is a quad mask shifted by `shift`:
//   v_cmp_eq_u32 vcc, 1, v4; s_quadmask_b64 vcc, vcc; s_movk_i32 s36, 438; s_bfm_b32 s37, 12, 12;
//   s_mov_b32 s38, 0x06500000; s_lshl_b32 s39, vcc_lo, shift; image_sample_b v[4:5], v[12:14], s[8:15], s[36:39]
static std::vector<ShaderConstantSamplerRead> FindQuadMaskSamplerReads(uint32_t shift)
{
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	auto add = [&code](ShaderInstruction inst)
	{
		inst.pc = code.GetInstructions().Size() * 4u;
		code.GetInstructions().Add(inst);
	};
	auto constant = [](uint32_t value)
	{
		ShaderOperand operand {.type = ShaderOperandType::LiteralConstant, .size = 1};
		operand.constant.u = value;
		return operand;
	};
	auto scalar = [&](ShaderInstructionType type, ShaderInstructionFormat::Format format, int dst, std::initializer_list<ShaderOperand> src)
	{
		ShaderInstruction inst {.type = type, .format = format};
		inst.dst     = {.type = ShaderOperandType::Sgpr, .register_id = dst, .size = 1};
		inst.src_num = static_cast<int>(src.size());
		std::copy(src.begin(), src.end(), inst.src);
		add(inst);
	};
	ShaderInstruction lanes {.type = ShaderInstructionType::VCmpEqU32, .format = ShaderInstructionFormat::SmaskVsrc0Vsrc1};
	lanes.dst     = {.type = ShaderOperandType::VccLo, .size = 2};
	lanes.src_num = 2;
	lanes.src[0]  = constant(1u);
	lanes.src[1]  = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 1};
	add(lanes);
	ShaderInstruction quads {.type = ShaderInstructionType::SQuadmaskB64, .format = ShaderInstructionFormat::Sdst2Ssrc02};
	quads.dst     = {.type = ShaderOperandType::VccLo, .size = 2};
	quads.src_num = 1;
	quads.src[0]  = {.type = ShaderOperandType::VccLo, .size = 2};
	add(quads);
	scalar(ShaderInstructionType::SMovkI32, ShaderInstructionFormat::SVdstSVsrc0, 36, {constant(438u)});
	scalar(ShaderInstructionType::SBfmB32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, 37, {constant(12u), constant(12u)});
	scalar(ShaderInstructionType::SMovB32, ShaderInstructionFormat::SVdstSVsrc0, 38, {constant(0x06500000u)});
	scalar(ShaderInstructionType::SLshlB32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, 39,
	       {ShaderOperand {.type = ShaderOperandType::VccLo, .size = 1}, constant(shift)});
	ShaderInstruction sample {.type = ShaderInstructionType::ImageSampleB, .format = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask};
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 2};
	sample.src_num        = 3;
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 12, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 36, .size = 4};
	sample.mimg_dimension = 1u;
	sample.mimg_dmask     = 0x3u;
	add(sample);
	add({.type = ShaderInstructionType::SEndpgm, .format = ShaderInstructionFormat::Empty});
	return ShaderFindConstantSamplerReads(code);
}

TEST(EmulatorShaderResourcePointers, QuadMaskOutsideTheDecodedSamplerBitsKeepsTheSamplerFixed)
{
	const auto reads = FindQuadMaskSamplerReads(12u);
	ASSERT_EQ(reads.size(), 1u);
	EXPECT_EQ(reads[0].resource.fields[0], 438u);
	EXPECT_EQ(reads[0].resource.fields[1], 0x00FFF000u);
	EXPECT_EQ(reads[0].resource.fields[2], 0x06500000u);
	EXPECT_EQ(reads[0].resource.fields[3], 0u);
}

TEST(EmulatorShaderResourcePointers, QuadMaskReachingTheBorderColorTypeLeavesTheSamplerUnproven)
{
	EXPECT_TRUE(FindQuadMaskSamplerReads(16u).empty());
}

// An observed pixel shader S# built from constants, its word 3 by bit reversal:
//   s_movk_i32 s76, 12470; s_bfm_b32 s77, 12, 12; s_mov_b32 s78, 0x0a500000; s_brev_b32 s79, 1;
//   image_sample_c_lz v46, v[47:49], s[52:59], s[76:79]
TEST(EmulatorShaderResourcePointers, BitReversedSamplerWordIsAFixedSampler)
{
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	auto add = [&code](ShaderInstruction inst)
	{
		inst.pc = code.GetInstructions().Size() * 4u;
		code.GetInstructions().Add(inst);
	};
	auto scalar = [&](ShaderInstructionType type, ShaderInstructionFormat::Format format, int dst, std::initializer_list<uint32_t> values)
	{
		ShaderInstruction inst {.type = type, .format = format};
		inst.dst     = {.type = ShaderOperandType::Sgpr, .register_id = dst, .size = 1};
		inst.src_num = static_cast<int>(values.size());
		int source   = 0;
		for (const uint32_t value: values)
		{
			inst.src[source]            = {.type = ShaderOperandType::LiteralConstant, .size = 1};
			inst.src[source++].constant.u = value;
		}
		add(inst);
	};
	scalar(ShaderInstructionType::SMovkI32, ShaderInstructionFormat::SVdstSVsrc0, 76, {12470u});
	scalar(ShaderInstructionType::SBfmB32, ShaderInstructionFormat::SVdstSVsrc0SVsrc1, 77, {12u, 12u});
	scalar(ShaderInstructionType::SMovB32, ShaderInstructionFormat::SVdstSVsrc0, 78, {0x0a500000u});
	scalar(ShaderInstructionType::SBrevB32, ShaderInstructionFormat::SVdstSVsrc0, 79, {1u});
	ShaderInstruction sample {.type = ShaderInstructionType::ImageSampleDrefLz, .format = ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1};
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 46, .size = 1};
	sample.src_num        = 3;
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 47, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 52, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 76, .size = 4};
	sample.mimg_dimension = 1u;
	sample.mimg_dmask     = 0x1u;
	add(sample);
	add({.type = ShaderInstructionType::SEndpgm, .format = ShaderInstructionFormat::Empty});
	const auto reads = ShaderFindConstantSamplerReads(code);
	ASSERT_EQ(reads.size(), 1u);
	EXPECT_EQ(reads[0].resource.fields[0], 12470u);
	EXPECT_EQ(reads[0].resource.fields[1], 0x00FFF000u);
	EXPECT_EQ(reads[0].resource.fields[2], 0x0A500000u);
	EXPECT_EQ(reads[0].resource.fields[3], 0x80000000u);
}

UT_END();
