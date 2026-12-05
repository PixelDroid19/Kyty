#include "Kyty/UnitTest.h"

#include "Emulator/Config.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "Emulator/Graphics/ShaderScalarLiveness.h"
#include "Emulator/Log.h"
#include "Kyty/Core/VirtualMemory.h"
#include "../../../emulator/src/Graphics/ShaderStorageAnalysis.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <vector>

UT_BEGIN(EmulatorShaderDynamicMappings);

using namespace Libs::Graphics;

[[noreturn]] static void RunSharedMappingsProbe()
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	constexpr uint32_t kLoadCount = 65;
	constexpr uint32_t kFirstPc   = 8;
	constexpr uint32_t kPairSize  = 16;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	for (uint32_t index = 0; index < kLoadCount; ++index)
	{
		const uint32_t pc = kFirstPc + index * kPairSize;
		ShaderInstruction sload {};
		sload.pc                 = pc;
		sload.type               = ShaderInstructionType::SLoadDwordx4;
		sload.format             = ShaderInstructionFormat::Sdst4SbaseSoffset;
		sload.dst                = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 4};
		sload.src[0]             = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
		sload.src[1].type        = ShaderOperandType::IntegerInlineConstant;
		sload.src[1].constant.u  = 160u;
		sload.src_num            = 2;
		code.GetInstructions().Add(sload);

		ShaderInstruction consumer {};
		consumer.pc                 = pc + 8u;
		consumer.type               = ShaderInstructionType::SBufferLoadDwordx4;
		consumer.format             = ShaderInstructionFormat::Sdst4SvSoffset;
		consumer.dst                = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 4};
		consumer.src[0]             = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 4};
		consumer.src[1].type        = ShaderOperandType::IntegerInlineConstant;
		consumer.src[1].constant.u  = 0;
		consumer.src_num            = 2;
		code.GetInstructions().Add(consumer);
	}
	ShaderInstruction end {};
	end.pc   = kFirstPc + kLoadCount * kPairSize;
	end.type = ShaderInstructionType::SEndpgm;
	code.GetInstructions().Add(end);

	// Every load addresses the same valid EUD descriptor.
	alignas(16) uint32_t eud[64] = {};
	eud[40]                      = 0x00100000u;
	eud[41]                      = 4u << 16u;
	eud[42]                      = 16u;
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	if (eud_ptr == 0 || !Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud))) { std::_Exit(2); }

	HW::UserSgprInfo user_sgpr {};
	for (int index = 0; index < 16; ++index)
	{
		user_sgpr.type[index] = HW::UserSgprType::Region;
	}
	user_sgpr.value[0] = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1] = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets) { offset = 0xffffu; }
	direct_offsets[5] = 0;

	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);

	if (!Core::VirtualMemory::Free(eud_ptr)) { std::_Exit(3); }
	if (bind.storage_buffers.buffers_num != 1 ||
	    bind.dynamic_sloads.records.Size() != kLoadCount)
	{
		std::_Exit(4);
	}
	for (uint32_t index = 0; index < kLoadCount; ++index)
	{
		const uint32_t pc = kFirstPc + index * kPairSize;
		const auto& record = bind.dynamic_sloads.records.At(index);
		if (record.kind != ShaderDynamicSLoadResourceKind::StorageBuffer || record.resource_index != 0 ||
		    record.destination_register != 4 || record.instruction_pc != pc || record.last_consumer_pc != pc + 8u)
		{
			std::_Exit(5);
		}
	}

	ShaderBindResources copied_bind = bind;
	copied_bind.dynamic_sloads.records[0].instruction_pc = 0xdeadbeefu;
	if (copied_bind.dynamic_sloads.records.At(0).instruction_pc != 0xdeadbeefu ||
	    bind.dynamic_sloads.records.At(0).instruction_pc != kFirstPc)
	{
		std::_Exit(6);
	}

	std::_Exit(0);
}

TEST(EmulatorShaderDynamicMappings, Preserves65LoadsThatShareOneStorageResource)
{
	ASSERT_EXIT(RunSharedMappingsProbe(), ::testing::ExitedWithCode(0), "");
}

static ShaderInstruction SplitTextureHalfLoad(uint32_t pc, int destination, uint32_t byte_offset)
{
	ShaderInstruction sload {};
	sload.pc                = pc;
	sload.type              = ShaderInstructionType::SLoadDwordx4;
	sload.format            = ShaderInstructionFormat::Sdst4SbaseSoffset;
	sload.dst               = {.type = ShaderOperandType::Sgpr, .register_id = destination, .size = 4};
	sload.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	sload.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	sload.src[1].constant.u = byte_offset;
	sload.src_num           = 2;
	return sload;
}

// An image consumer whose T# s[8:15] is loaded from the EUD as two halves:
// low s[8:11] from dword 16 and high s[12:15] from dword 20. With a clobber,
// an S_MOV rewrites s9 between the loads and the consumer.
[[noreturn]] static void RunSplitTextureProbe(bool high_first, bool clobber, bool use_memo)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	const auto low  = SplitTextureHalfLoad(high_first ? 8u : 0u, 8, 64u);
	const auto high = SplitTextureHalfLoad(high_first ? 0u : 8u, 12, 80u);
	code.GetInstructions().Add(high_first ? high : low);
	code.GetInstructions().Add(high_first ? low : high);
	if (clobber)
	{
		ShaderInstruction mov {};
		mov.pc                = 16;
		mov.type              = ShaderInstructionType::SMovB32;
		mov.format            = ShaderInstructionFormat::SVdstSVsrc0;
		mov.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 9, .size = 1};
		mov.src[0].type       = ShaderOperandType::IntegerInlineConstant;
		mov.src[0].constant.u = 0;
		mov.src_num           = 1;
		code.GetInstructions().Add(mov);
	}
	ShaderInstruction load {};
	load.pc             = 24;
	load.type           = ShaderInstructionType::ImageLoad;
	load.format         = ShaderInstructionFormat::Vdata4Vaddr3StDmaskF;
	load.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	load.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	load.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	load.src_num        = 2;
	load.mimg_dimension = 1;
	load.mimg_dmask     = 15;
	code.GetInstructions().Add(load);
	ShaderInstruction end {};
	end.pc   = 32;
	end.type = ShaderInstructionType::SEndpgm;
	code.GetInstructions().Add(end);

	alignas(16) uint32_t eud[64] = {};
	for (uint32_t word = 0; word < 8; ++word)
	{
		eud[16 + word] = 0x1000u + word;
	}
	eud[19] = 9u << 28u; // 2D T# type in dword 3.
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	if (eud_ptr == 0 || !Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud))) { std::_Exit(2); }

	HW::UserSgprInfo user_sgpr {};
	for (int index = 0; index < 16; ++index)
	{
		user_sgpr.type[index] = HW::UserSgprType::Region;
	}
	user_sgpr.value[0] = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1] = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets) { offset = 0xffffu; }
	direct_offsets[5] = 0;

	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	// The memo is shared by draws of one program: the second parse reads its cached candidates.
	const ShaderCodeResourceMemo memo;
	ShaderParsedUsage            usage {};
	ShaderBindResources          bind {};
	for (int parse = 0; parse < (use_memo ? 2 : 1); ++parse)
	{
		usage = {};
		bind  = {};
		ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code, 0, false, nullptr, nullptr, nullptr,
		                  use_memo ? &memo : nullptr);
	}
	if (!Core::VirtualMemory::Free(eud_ptr)) { std::_Exit(3); }

	uint32_t texture_records = 0;
	for (const auto& record: bind.dynamic_sloads.records)
	{
		texture_records += record.kind == ShaderDynamicSLoadResourceKind::Texture ? 1u : 0u;
	}
	if (clobber)
	{
		std::_Exit(bind.textures2D.textures_num == 0 && texture_records == 0 ? 0 : 4);
	}
	if (bind.textures2D.textures_num != 1 || texture_records != 2 || !bind.textures2D.desc[0].dynamic_sload ||
	    bind.textures2D.desc[0].start_register != 8)
	{
		std::_Exit(5);
	}
	for (int field = 0; field < 8; ++field)
	{
		if (bind.textures2D.desc[0].texture.fields[field] != eud[16 + field]) { std::_Exit(6); }
	}
	for (const auto& record: bind.dynamic_sloads.records)
	{
		const bool low_record = record.instruction_pc == low.pc && record.offset_dw == 16 && record.resource_field_offset == 0;
		const bool high_record = record.instruction_pc == high.pc && record.offset_dw == 20 && record.resource_field_offset == 4;
		if (record.kind == ShaderDynamicSLoadResourceKind::Texture && !low_record && !high_record) { std::_Exit(7); }
	}
	std::_Exit(0);
}

TEST(EmulatorShaderDynamicMappings, ResolvesSplitEudTextureInEitherLoadOrder)
{
	ASSERT_EXIT(RunSplitTextureProbe(false, false, false), ::testing::ExitedWithCode(0), "");
	ASSERT_EXIT(RunSplitTextureProbe(true, false, false), ::testing::ExitedWithCode(0), "");
	ASSERT_EXIT(RunSplitTextureProbe(false, false, true), ::testing::ExitedWithCode(0), "");
	ASSERT_EXIT(RunSplitTextureProbe(true, false, true), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorShaderDynamicMappings, RejectsSplitEudTextureRewrittenBeforeConsumer)
{
	ASSERT_EXIT(RunSplitTextureProbe(false, true, false), ::testing::ExitedWithCode(0), "");
	ASSERT_EXIT(RunSplitTextureProbe(false, true, true), ::testing::ExitedWithCode(0), "");
}

// A V# built from SRT table words, a literal and a bit set, then written:
//   s_load_dwordx2 s[80:81], s[8:9], 168    s_mov_b32 s83, 0x16204    s_bitset1_b32 s81, 20
//   s_load_dword s82, s[8:9], 128           s_waitcnt lgkmcnt(0)      [s_mov_b32 s20, s80]
//   buffer_store_dwordx4 v[0:3], v30, s[80:83], 0 idxen                s_endpgm
[[noreturn]] static void RunComposedDescriptorProbe(bool read_word0)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	std::vector<uint32_t> words = {0xf4041404u, 0xfa0000a8u, 0xbed303ffu, 0x00016204u, 0xbed11d94u, 0xf4001484u, 0xfa000080u, 0xbf8cc07fu};
	if (read_word0)
	{
		words.push_back(0xbe940350u);
	}
	words.insert(words.end(), {0xe0782000u, 0x8014001eu, 0xbf810000u});
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(words.data(), static_cast<uint32_t>(words.size() * sizeof(uint32_t)), &code))
	{
		std::_Exit(2);
	}
	const auto found = ShaderFindComposedPointerBuffers(code);
	if (read_word0)
	{
		std::_Exit(found.empty() ? 0 : 3);
	}
	const bool composed = found.size() == 1u && found[0].pointer_register == 8 && found[0].table_dw == std::array<int, 4> {42, 43, 32, -1} &&
	                      found[0].constant[3] == 0x16204u && found[0].or_mask[1] == (1u << 20u) && found[0].and_mask[1] == ~0u &&
	                      found[0].or_mask[0] == 0u && found[0].loads.size() == 2u && found[0].word0_load == 0u;
	std::_Exit(composed ? 0 : 4);
}

TEST(EmulatorShaderDynamicMappings, ComposesAWrittenDescriptorFromTableWords)
{
	EXPECT_EXIT(RunComposedDescriptorProbe(false), ::testing::ExitedWithCode(0), "");
}

// After the binding word 0 holds the descriptor slot, so another reader of it refuses the composition.
TEST(EmulatorShaderDynamicMappings, RefusesAComposedDescriptorWithAnotherReader)
{
	EXPECT_EXIT(RunComposedDescriptorProbe(true), ::testing::ExitedWithCode(0), "");
}

// A V# whose word 2 copies a user-data SGPR, after a read of word 0's entry value:
//   s_mov_b32 s20, s8                   s_load_dwordx2 s[8:9], s[0:1], 32    s_bitset1_b32 s9, 26
//   s_mov_b32 s10, s7                   s_mov_b32 s11, 0x16204               s_waitcnt lgkmcnt(0)
//   buffer_store_dword v1, v0, s[8:11], 0 offen                              s_endpgm
// With s7 inside the user data the binding takes word 2 from it; outside, the V# stays a runtime descriptor.
[[noreturn]] static void RunEntryWordComposedProbe(int user_sgpr_num)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const uint32_t words[] = {0xbe940308u, 0xf4040200u, 0xfa000020u, 0xbe891d9au, 0xbe8a0307u, 0xbe8b03ffu,
	                          0x00016204u, 0xbf8cc07fu, 0xe0701000u, 0x80020100u, 0xbf810000u};
	ShaderCode     code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(words, sizeof(words), &code))
	{
		std::_Exit(2);
	}
	const auto found = ShaderFindComposedPointerBuffers(code);
	const bool traced = found.size() == 1u && found[0].pointer_register == 0 && found[0].table_dw == std::array<int, 4> {8, 9, -1, -1} &&
	                    found[0].entry_copy == std::array<uint32_t, 4> {UINT32_MAX, UINT32_MAX, 3u, UINT32_MAX} &&
	                    found[0].constant[3] == 0x16204u && found[0].or_mask[1] == (1u << 26u) && found[0].word0_load == 1u;
	if (!traced)
	{
		std::_Exit(3);
	}

	struct TableReader final: ShaderGuestDescriptorReader
	{
		std::array<uint32_t, 16> table {};
		bool                     Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr != 0x20000000ull || dwords > table.size()) { return false; }
			std::copy_n(table.data(), dwords, out);
			return true;
		}
	};
	TableReader reader;
	reader.table[8] = 0x30000000u;
	reader.table[9] = 0x0001u;
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x20000000u;
	user_sgpr.value[7] = 4096u;
	ShaderBindResources bind {};
	ShaderParsedUsage   usage {};
	const auto          flow = ShaderScalarFlowOf(code);
	ShaderCollectPointerTableResources(code, &bind, user_sgpr, user_sgpr_num, &usage, 8, 0, *flow, nullptr);
	const auto& store   = code.GetInstructions().At(6);
	const bool  runtime = ShaderVectorBufferUsesRuntimeDescriptor(bind, store, 0);
	if (user_sgpr_num <= 7)
	{
		std::_Exit(runtime && bind.storage_buffers.buffers_num == 0 ? 0 : 4);
	}
	const auto& fields = bind.storage_buffers.buffers[0].fields;
	const bool  bound  = !runtime && bind.storage_buffers.buffers_num == 1 && fields[0] == 0x30000000u &&
	                   fields[1] == (0x0001u | (1u << 26u)) && fields[2] == 4096u && fields[3] == 0x16204u;
	std::_Exit(bound ? 0 : 5);
}

TEST(EmulatorShaderDynamicMappings, ComposesADescriptorWordCopiedFromUserData)
{
	EXPECT_EXIT(RunEntryWordComposedProbe(8), ::testing::ExitedWithCode(0), "");
	EXPECT_EXIT(RunEntryWordComposedProbe(7), ::testing::ExitedWithCode(0), "");
}

// Two written V#s whose word 0 is not the first dword of a narrow load: an inner dword of an x8 load (s36) and a
// copy of one (s28), read before the program rewrites its source:
//   s_load_dwordx8 s[32:39], s[0:1], 72     s_load_dwordx4 s[20:23], s[0:1], 120    s_waitcnt lgkmcnt(0)
//   s_mov_b32 s28, s34                      s_mov_b32 s34, s22                      s_or_b32 s29, s35, 0xc0000
//   s_mov_b32 s30, s21                      s_mov_b32 s31, 0x16204                  s_bitset1_b32 s37, 22
//   s_mov_b32 s38, s21                      s_mov_b32 s39, 0x1001a604
//   buffer_store_dword v1, v0, s[36:39], 0 offen                                    buffer_atomic_add v1, v0, s[28:31], 0 offen glc
// Each binds its own row; only the V# register takes the slot, at the instruction that writes its word 0.
[[noreturn]] static void RunInnerWordComposedProbe()
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const uint32_t words[] = {0xf40c0800u, 0xfa000048u, 0xf4080500u, 0xfa000078u, 0xbf8cc07fu, 0xbe9c0322u, 0xbea20316u,
	                          0x881dff23u, 0x000c0000u, 0xbe9e0315u, 0xbe9f03ffu, 0x00016204u, 0xbea51d96u, 0xbea60315u,
	                          0xbea703ffu, 0x1001a604u, 0xe0701000u, 0x80090100u, 0xe0c85000u, 0x80070100u, 0xbf810000u};
	ShaderCode     code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(words, sizeof(words), &code))
	{
		std::_Exit(2);
	}
	const auto& instructions = code.GetInstructions();
	const auto  found        = ShaderFindComposedPointerBuffers(code);
	const auto  find         = [&](int base)
	{
		const auto it = std::find_if(found.begin(), found.end(), [&](const auto& c) { return c.base_register == base; });
		return it == found.end() ? nullptr : &*it;
	};
	const auto* inner = find(36);
	const auto* copy  = find(28);
	const bool  traced = found.size() == 2u && inner != nullptr && copy != nullptr && inner->word0_load == 0u &&
	                    inner->table_dw == std::array<int, 4> {22, 23, 31, -1} && inner->or_mask[1] == (1u << 22u) &&
	                    inner->constant[3] == 0x1001a604u && copy->word0_load == 3u && copy->table_dw == std::array<int, 4> {20, 21, 31, -1} &&
	                    copy->or_mask[1] == 0xc0000u && copy->constant[3] == 0x16204u;
	if (!traced)
	{
		std::_Exit(3);
	}

	struct TableReader final: ShaderGuestDescriptorReader
	{
		std::array<uint32_t, 34> table {};
		bool                     Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr != 0x20000000ull || dwords > table.size()) { return false; }
			std::copy_n(table.data(), dwords, out);
			return true;
		}
	};
	TableReader reader;
	for (uint32_t dw = 0; dw < reader.table.size(); ++dw)
	{
		reader.table[dw] = 0x31000000u + dw;
	}
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x20000000u;
	ShaderBindResources bind {};
	ShaderParsedUsage   usage {};
	const auto          flow = ShaderScalarFlowOf(code);
	ShaderCollectPointerTableResources(code, &bind, user_sgpr, 2, &usage, 2, 0, *flow, nullptr);
	if (bind.storage_buffers.buffers_num != 2 || ShaderVectorBufferUsesRuntimeDescriptor(bind, instructions.At(11), 0) ||
	    ShaderVectorBufferUsesRuntimeDescriptor(bind, instructions.At(12), 0))
	{
		std::_Exit(4);
	}
	uint32_t slots = 0;
	for (const auto& record: bind.dynamic_sloads.records)
	{
		const bool at_load = record.instruction_pc == instructions.At(0).pc && record.destination_register == 36;
		const bool at_copy = record.instruction_pc == instructions.At(3).pc && record.destination_register == 28;
		if (record.kind != ShaderDynamicSLoadResourceKind::StorageBuffer || !(at_load || at_copy) || record.dword_count != 1 ||
		    !record.guest_load || record.resource_field_offset != 0)
		{
			std::_Exit(5);
		}
		const auto& fields = bind.storage_buffers.buffers[record.resource_index].fields;
		const auto  words  = at_load ? std::array<uint32_t, 4> {reader.table[22], reader.table[23] | (1u << 22u), reader.table[31], 0x1001a604u}
		                             : std::array<uint32_t, 4> {reader.table[20], reader.table[21] | 0xc0000u, reader.table[31], 0x16204u};
		const bool  value  = std::equal(words.begin(), words.end(), fields);
		slots += value ? 1u : 0u;
	}
	std::_Exit(slots == 2u && bind.dynamic_sloads.records.Size() == 2u ? 0 : 6);
}

TEST(EmulatorShaderDynamicMappings, ComposesDescriptorsWhoseWordZeroIsAnInnerOrCopiedDword)
{
	EXPECT_EXIT(RunInnerWordComposedProbe(), ::testing::ExitedWithCode(0), "");
}

// Two written V#s that share a table dword (s6): word 2 of s[4:7] and an operand of the sum that is word 2 of s[0:3]:
//   s_load_dword s18, s[0:1], 128      s_load_dwordx2 s[4:5], s[0:1], 80    s_load_dword s6, s[0:1], 124
//   s_load_dwordx2 s[0:1], s[0:1], 96  s_waitcnt lgkmcnt(0)                  s_or_b32 s5, s5, 0xc0000
//   s_mov_b32 s7, 0x16204              s_add_i32 s2, s6, s18                 s_mov_b32 s3, 0x16204
//   s_bitset1_b32 s1, 18               buffer_store_dword v6, v3, s[4:7], 0 offen
//   buffer_store_dword v3, v8, s[0:3], 0 offen
// Each binds its own row from its x2 load; the sum is composed for the row and its operands keep their guest dwords.
[[noreturn]] static void RunSummedWordComposedProbe()
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const uint32_t words[] = {0xf4000480u, 0xfa000080u, 0xf4040100u, 0xfa000050u, 0xf4000180u, 0xfa00007cu, 0xf4040000u,
	                          0xfa000060u, 0xbf8cc07fu, 0x8805ff05u, 0x000c0000u, 0xbe8703ffu, 0x00016204u, 0x81021206u,
	                          0xbe8303ffu, 0x00016204u, 0xbe811d92u, 0xe0701000u, 0x80010603u, 0xe0701000u, 0x80000308u,
	                          0xbf810000u};
	ShaderCode     code;
	code.SetType(ShaderType::Compute);
	if (!ShaderTryParseBounded(words, sizeof(words), &code))
	{
		std::_Exit(2);
	}
	const auto& instructions = code.GetInstructions();
	const auto  found        = ShaderFindComposedPointerBuffers(code);
	const auto  find         = [&](int base)
	{
		const auto it = std::find_if(found.begin(), found.end(), [&](const auto& c) { return c.base_register == base; });
		return it == found.end() ? nullptr : &*it;
	};
	const auto* tail = find(4);
	const auto* sum  = find(0);
	const bool  traced =
	    found.size() == 2u && tail != nullptr && sum != nullptr && tail->word0_load == 1u && tail->table_dw == std::array<int, 4> {20, 21, 31, -1} &&
	    tail->addend_dw == std::array<int, 4> {-1, -1, -1, -1} && tail->or_mask[1] == 0xc0000u && sum->word0_load == 3u &&
	    sum->table_dw == std::array<int, 4> {24, 25, 31, -1} && sum->addend_dw == std::array<int, 4> {-1, -1, 32, -1} &&
	    sum->or_mask[1] == (1u << 18u) && sum->constant[3] == 0x16204u;
	if (!traced)
	{
		std::_Exit(3);
	}

	struct TableReader final: ShaderGuestDescriptorReader
	{
		std::array<uint32_t, 34> table {};
		bool                     Read(uint64_t addr, uint32_t dwords, uint32_t* out) override
		{
			if (addr != 0x20000000ull || dwords > table.size()) { return false; }
			std::copy_n(table.data(), dwords, out);
			return true;
		}
	};
	TableReader reader;
	for (uint32_t dw = 0; dw < reader.table.size(); ++dw)
	{
		reader.table[dw] = 0x31000000u + dw;
	}
	ScopedShaderGuestDescriptorReader scope(&reader);
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[0] = 0x20000000u;
	ShaderBindResources bind {};
	ShaderParsedUsage   usage {};
	const auto          flow = ShaderScalarFlowOf(code);
	ShaderCollectPointerTableResources(code, &bind, user_sgpr, 2, &usage, 2, 0, *flow, nullptr);
	if (bind.storage_buffers.buffers_num != 2 || ShaderVectorBufferUsesRuntimeDescriptor(bind, instructions.At(10), 0) ||
	    ShaderVectorBufferUsesRuntimeDescriptor(bind, instructions.At(11), 0))
	{
		std::_Exit(4);
	}
	uint32_t rows = 0;
	for (const auto& record: bind.dynamic_sloads.records)
	{
		const bool at_tail = record.instruction_pc == instructions.At(1).pc && record.destination_register == 4;
		const bool at_sum  = record.instruction_pc == instructions.At(3).pc && record.destination_register == 0;
		if (record.kind != ShaderDynamicSLoadResourceKind::StorageBuffer || !(at_tail || at_sum) || record.dword_count != 2 || record.guest_load)
		{
			std::_Exit(5);
		}
		const auto& fields = bind.storage_buffers.buffers[record.resource_index].fields;
		const auto  words  = at_tail ? std::array<uint32_t, 4> {reader.table[20], reader.table[21] | 0xc0000u, reader.table[31], 0x16204u}
		                             : std::array<uint32_t, 4> {reader.table[24], reader.table[25] | (1u << 18u),
		                                                       reader.table[31] + reader.table[32], 0x16204u};
		rows += std::equal(words.begin(), words.end(), fields) ? 1u : 0u;
	}
	std::_Exit(rows == 2u && bind.dynamic_sloads.records.Size() == 2u ? 0 : 6);
}

TEST(EmulatorShaderDynamicMappings, ComposesDescriptorsThatSumTwoTableDwords)
{
	EXPECT_EXIT(RunSummedWordComposedProbe(), ::testing::ExitedWithCode(0), "");
}

UT_END();
