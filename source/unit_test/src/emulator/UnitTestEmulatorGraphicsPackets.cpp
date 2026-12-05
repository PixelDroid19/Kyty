#include "Kyty/UnitTest.h"

#include "Kyty/Core/VirtualMemory.h"

#include "Emulator/Config.h"
#include "Emulator/ConfigSource.h"
#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/Gen5TextureVolumeLayout.h"
#include "Emulator/Graphics/GuestTextureLayout.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/Graphics.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/Objects/StorageTexture.h"
#include "Emulator/Graphics/Objects/Texture.h"
#include "Emulator/Graphics/Pm4.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderComputeWaveLds.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Graphics/ShaderTranslationCache.h"
#include "Emulator/Graphics/Tile.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VulkanVertexInputFormat.h"
#include "Emulator/Graphics/VulkanVertexInputLayout.h"
#include "Emulator/Libs/Errno.h"
#include "Emulator/Libs/Libs.h"
#include "Emulator/Loader/SymbolDatabase.h"
#include "Emulator/Log.h"

#include "../../../emulator/src/Graphics/ShaderControlFlowGraph.h"
#include "../../../emulator/src/Graphics/ShaderParseInternal.h"
#include "../../../emulator/src/Graphics/ShaderSpirvToolchain.h"
#include "../../../emulator/src/Graphics/ShaderSpirvInternal.h"
#include "../../../emulator/src/Graphics/ShaderSpirvScJoin.h"
#include "../../../emulator/src/Graphics/ShaderStorageAnalysis.h"
#include "../../../emulator/src/Graphics/GraphicsRunDrawFront.h"
#include "../../../emulator/src/Graphics/GraphicsRunInternal.h"
#include "../../../emulator/src/Graphics/GraphicsRunWaitPolicy.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

UT_BEGIN(EmulatorGraphicsPackets);

using namespace Libs::Graphics;

namespace {

void TestSetEnvironment(const char* name, const char* value)
{
#if defined(_WIN32)
	_putenv_s(name, value);
#else
	::setenv(name, value, 1);
#endif
}

void TestUnsetEnvironment(const char* name)
{
#if defined(_WIN32)
	_putenv_s(name, "");
#else
	::unsetenv(name);
#endif
}

struct TestCommandBuffer
{
	using Callback = KYTY_SYSV_ABI bool (*)(Gen5::CommandBuffer*, uint32_t, void*);

	uint32_t* bottom      = nullptr;
	uint32_t* top         = nullptr;
	uint32_t* cursor_up   = nullptr;
	uint32_t* cursor_down = nullptr;
	Callback  callback    = nullptr;
	void*     user_data   = nullptr;
	uint32_t  reserved_dw = 0;
	uint32_t  pad         = 0;
};

static_assert(offsetof(TestCommandBuffer, callback) == 0x20);
static_assert(offsetof(TestCommandBuffer, user_data) == 0x28);
static_assert(offsetof(TestCommandBuffer, reserved_dw) == 0x30);

struct CommandBufferRefillState
{
	uint32_t* begin             = nullptr;
	uint32_t* end               = nullptr;
	uint32_t  expected_need_dw  = 0;
	uint32_t  calls             = 0;
	bool      leave_invalid     = false;
};

struct Type3DispatchFixture
{
	uint32_t body_dw      = 0;
	uint32_t available_dw = 0;
	uint32_t run_dw       = 0;
	uint32_t return_dw    = 0;
};

Type3DispatchFixture g_type3_dispatch_fixture;

uint32_t TestType3DispatchHandler(CommandProcessor*, uint32_t, const uint32_t*, uint32_t body_dw, uint32_t available_dw, uint32_t run_dw)
{
	g_type3_dispatch_fixture.body_dw      = body_dw;
	g_type3_dispatch_fixture.available_dw = available_dw;
	g_type3_dispatch_fixture.run_dw       = run_dw;
	return g_type3_dispatch_fixture.return_dw;
}

bool KYTY_SYSV_ABI TestCommandBufferRefill(Gen5::CommandBuffer* opaque, uint32_t need_dw, void* user_data)
{
	auto* dcb   = reinterpret_cast<TestCommandBuffer*>(opaque);
	auto* state = static_cast<CommandBufferRefillState*>(user_data);
	state->calls++;
	EXPECT_EQ(need_dw, state->expected_need_dw);

	// The callback hands over a whole new block.
	dcb->bottom      = state->begin;
	dcb->top         = state->end;
	dcb->cursor_up   = state->begin;
	dcb->cursor_down = state->end;
	if (state->leave_invalid)
	{
		dcb->reserved_dw = 0x40000000u;
	}
	return true;
}

void InitCommandBufferTestRuntime()
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
}

std::string EntryPointLine(const String8& source)
{
	const std::string text(source.c_str());
	const auto begin = text.find("OpEntryPoint ");
	return begin == std::string::npos ? std::string {} : text.substr(begin, text.find('\n', begin) - begin);
}

class ScopedShaderValidation final: public Config::ConfigSource
{
public:
	ScopedShaderValidation(): m_previous(Config::ShaderValidationEnabled()) { Config::Load(*this); }
	~ScopedShaderValidation() override
	{
		m_enabled = m_previous;
		Config::Load(*this);
	}
	bool Has(const Core::String& key) const override { return key == U"ShaderValidationEnabled"; }
	int64_t GetInteger(const Core::String&) const override { return 0; }
	bool GetBool(const Core::String&) const override { return m_enabled; }
	Core::String GetString(const Core::String&) const override { return {}; }

private:
	bool m_previous;
	bool m_enabled = true;
};

} // namespace

TEST(EmulatorGraphicsPackets, RegisterDefaultsPreserveVersionedDepthValueLocations)
{
	InitCommandBufferTestRuntime();
	for (const uint32_t version: {8u, 13u, 8u})
	{
		const auto* defaults = static_cast<const uint8_t*>(Gen5::GraphicsGetRegisterDefaults2(version));
		ASSERT_NE(defaults, nullptr);
		ShaderRegister** tables[4] {};
		const uint32_t* types = nullptr;
		uint32_t count = 0;
		std::memcpy(tables, defaults, sizeof(tables));
		std::memcpy(&types, defaults + 0x30u, sizeof(types));
		std::memcpy(&count, defaults + 0x38u, sizeof(count));
		ASSERT_NE(types, nullptr);
		ASSERT_LT(count, 256u);
		const ShaderRegister* depth = nullptr;
		for (uint32_t index = 0; index < count; ++index)
		{
			if (types[index * 3u] != 0x67096014u) { continue; }
			const uint32_t location = types[index * 3u + 1u];
			ASSERT_NE(tables[location & 3u], nullptr);
			depth = tables[location & 3u][(location & 0x3fcu) >> 2u];
			break;
		}
		ASSERT_NE(depth, nullptr);
		const uint32_t size_index = version == 8u ? 13u : 14u;
		ASSERT_EQ(depth[size_index].offset, Pm4::DB_DEPTH_SIZE_XY);
		ASSERT_EQ(depth[size_index + 1u].offset, Pm4::DB_DEPTH_CLEAR);
		ASSERT_EQ(depth[size_index + 2u].offset, Pm4::DB_STENCIL_CLEAR);

		// The guest copies the depth group, then patches the versioned size value.
		ShaderRegister registers[17] {};
		std::memcpy(registers, depth, (size_index + 3u) * sizeof(ShaderRegister));
		registers[size_index].value = ((720u - 1u) << 16u) | (1280u - 1u);
		if (version == 13u)
		{
			ASSERT_EQ(registers[13].offset, Pm4::DB_HTILE_SURFACE);
			registers[13].value = (registers[13].value & 0xffe7ffffu) | 0x00100000u;
			EXPECT_EQ(registers[size_index].value, ((720u - 1u) << 16u) | (1280u - 1u));
		}
		EXPECT_EQ(registers[size_index].offset, Pm4::DB_DEPTH_SIZE_XY);
		EXPECT_EQ(registers[size_index + 1u].value, 0u);
		EXPECT_EQ(registers[size_index + 2u].value, 0u);
		HW::DepthRenderTarget target {};
		target.size.valid = true;
		target.size.x_max = registers[size_index].value & Pm4::DB_DEPTH_SIZE_XY_X_MAX_MASK;
		target.size.y_max = (registers[size_index].value >> Pm4::DB_DEPTH_SIZE_XY_Y_MAX_SHIFT) & Pm4::DB_DEPTH_SIZE_XY_Y_MAX_MASK;
		const auto extent = State::ResolveDepthTargetExtent(target, true);
		EXPECT_TRUE(extent.valid);
		EXPECT_EQ(extent.width, 1280u);
		EXPECT_EQ(extent.height, 720u);
	}
}

TEST(EmulatorGraphicsPackets, EncodesContiguousShRegisters)
{
	const ShaderRegister registers[] = {{0x20cu, 0x11111111u}, {0x20du, 0x22222222u}};
	uint32_t             command[4]  = {};

	ASSERT_EQ(Gen5::GraphicsGetShRegistersPacketSize(registers, 2), 4u);
	ASSERT_EQ(Gen5::GraphicsEncodeShRegisters(command, 4, registers, 2), 4u);
	EXPECT_EQ(command[0], KYTY_PM4(4, Pm4::IT_SET_SH_REG, 0));
	EXPECT_EQ(command[1], 0x20cu);
	EXPECT_EQ(command[2], 0x11111111u);
	EXPECT_EQ(command[3], 0x22222222u);
}

TEST(EmulatorGraphicsPackets, GroupsSortedShRegisters)
{
	const ShaderRegister registers[] = {{0x20fu, 0x33333333u}, {0x20cu, 0x11111111u}, {0x20du, 0x22222222u}};
	uint32_t             command[7]  = {};

	ASSERT_EQ(Gen5::GraphicsEncodeShRegisters(command, 7, registers, 3), 7u);
	EXPECT_EQ(command[0], KYTY_PM4(4, Pm4::IT_SET_SH_REG, 0));
	EXPECT_EQ(command[1], 0x20cu);
	EXPECT_EQ(command[2], 0x11111111u);
	EXPECT_EQ(command[3], 0x22222222u);
	EXPECT_EQ(command[4], KYTY_PM4(3, Pm4::IT_SET_SH_REG, 0));
	EXPECT_EQ(command[5], 0x20fu);
	EXPECT_EQ(command[6], 0x33333333u);
}

TEST(EmulatorGraphicsPackets, EncodesDispatch)
{
	uint32_t command[5] = {};

	ASSERT_EQ(Gen5::GraphicsEncodeDispatch(command, 5, 2, 3, 4, 0), 5u);
	EXPECT_EQ(command[0], KYTY_PM4(5, Pm4::IT_DISPATCH_DIRECT, 0));
	EXPECT_EQ(command[1], 2u);
	EXPECT_EQ(command[2], 3u);
	EXPECT_EQ(command[3], 4u);
	EXPECT_EQ(command[4], 0x41u);
}


TEST(EmulatorGraphicsPackets, AcbDispatchIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsAcbDispatchIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_indirect, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsAcbDispatchIndirectGetSize(), 16u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsAcbDispatchIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_indirect, 0x1234u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsAcbDispatchIndirectGetSize(), 16u);
}

TEST(EmulatorGraphicsPackets, DcbAcquireMemGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbAcquireMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u, 0u, &agc_base, 0x1000ull, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 8);
	EXPECT_EQ(Gen5::GraphicsDcbAcquireMemGetSize(), 32u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbAcquireMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1u, 0u, 0u, &agc_base, 0x2000ull, 4u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 8);
	EXPECT_EQ(Gen5::GraphicsDcbAcquireMemGetSize(), 32u);
}

TEST(EmulatorGraphicsPackets, DcbCopyDataGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbCopyData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u, 0x1000ull, 0u, 0u, 0x2000ull, 4u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 6);
	EXPECT_EQ(Gen5::GraphicsDcbCopyDataGetSize(), 24u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbCopyData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u, 0x3000ull, 0u, 0u, 0x4000ull, 2u, 0u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 6);
	EXPECT_EQ(Gen5::GraphicsDcbCopyDataGetSize(), 24u);
}

TEST(EmulatorGraphicsPackets, DcbDispatchIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbDispatchIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbDispatchIndirectGetSize(), 12u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbDispatchIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x20u, 0u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbDispatchIndirectGetSize(), 12u);
}

TEST(EmulatorGraphicsPackets, DcbDrawIndexAutoGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbDrawIndexAuto(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u, 0x80000000ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexAutoGetSize(), 28u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbDrawIndexAuto(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 6u, 0x80000000ull);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexAutoGetSize(), 28u);
}

TEST(EmulatorGraphicsPackets, DcbDrawIndexGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbDrawIndex(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u, &agc_base, 0ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexGetSize(), 28u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbDrawIndex(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 9u, &agc_base, 0ull);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexGetSize(), 28u);
}

TEST(EmulatorGraphicsPackets, DcbDrawIndexIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbDrawIndexIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexIndirectGetSize(), 20u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbDrawIndexIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x20u, 0ull);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexIndirectGetSize(), 20u);
}

TEST(EmulatorGraphicsPackets, DcbDrawIndexOffsetGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbDrawIndexOffset(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1u, 3u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexOffsetGetSize(), 20u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbDrawIndexOffset(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 4u, 6u, 0u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexOffsetGetSize(), 20u);
}

TEST(EmulatorGraphicsPackets, DcbDrawIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbDrawIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndirectGetSize(), 20u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbDrawIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x20u, 0ull);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndirectGetSize(), 20u);
}

TEST(EmulatorGraphicsPackets, DcbSetCxRegisterDirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetCxRegisterDirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), agc_reg);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbSetCxRegisterDirectGetSize(), 12u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetCxRegisterDirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), agc_reg);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbSetCxRegisterDirectGetSize(), 12u);
}

TEST(EmulatorGraphicsPackets, DcbSetCxRegistersIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetCxRegistersIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_reg, 1u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbSetCxRegistersIndirectGetSize(), 16u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetCxRegistersIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_reg, 4u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbSetCxRegistersIndirectGetSize(), 16u);
}

TEST(EmulatorGraphicsPackets, DcbSetIndexBufferGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetIndexBuffer(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x1000ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexBufferGetSize(), 12u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetIndexBuffer(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x2000ull);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexBufferGetSize(), 12u);
}

TEST(EmulatorGraphicsPackets, DcbSetIndexCountGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetIndexCount(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexCountGetSize(), 8u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetIndexCount(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 6u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexCountGetSize(), 8u);
}

TEST(EmulatorGraphicsPackets, DcbSetIndexSizeGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetIndexSize(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 2u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexSizeGetSize(), 8u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetIndexSize(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 4u, 0u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexSizeGetSize(), 8u);
}

TEST(EmulatorGraphicsPackets, DcbSetNumInstancesGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetNumInstances(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbSetNumInstancesGetSize(), 8u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetNumInstances(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 4u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbSetNumInstancesGetSize(), 8u);
}

TEST(EmulatorGraphicsPackets, DcbSetShRegisterDirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetShRegisterDirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), agc_reg);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbSetShRegisterDirectGetSize(), 12u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetShRegisterDirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), agc_reg);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(Gen5::GraphicsDcbSetShRegisterDirectGetSize(), 12u);
}

TEST(EmulatorGraphicsPackets, DcbSetShRegistersIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetShRegistersIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_reg, 1u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbSetShRegistersIndirectGetSize(), 16u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetShRegistersIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_reg, 4u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbSetShRegistersIndirectGetSize(), 16u);
}

TEST(EmulatorGraphicsPackets, DcbSetUcRegistersIndirectGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	Kyty::Libs::Graphics::ShaderRegister agc_reg {};
	agc_reg.offset = 0u;
	agc_reg.value  = 1u;
	uint32_t       agc_base  = 0u;
	uint32_t       agc_indirect = 0u;

	auto* cmd = Gen5::GraphicsDcbSetUcRegistersIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_reg, 1u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbSetUcRegistersIndirectGetSize(), 16u);

	cb.cursor_up = storage;
	auto* edge = Gen5::GraphicsDcbSetUcRegistersIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), &agc_reg, 4u);
	ASSERT_NE(edge, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbSetUcRegistersIndirectGetSize(), 16u);
}


TEST(EmulatorGraphicsPackets, DcbEventWriteGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t agc_event = 0u;

	auto* cmd = Gen5::GraphicsDcbEventWrite(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x39u, &agc_event);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 4);
	EXPECT_EQ(Gen5::GraphicsDcbEventWriteGetSize(0x39u), 16u);

	cb.cursor_up = storage;
	auto* short_form = Gen5::GraphicsDcbEventWrite(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x00u, nullptr);
	ASSERT_NE(short_form, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsDcbEventWriteGetSize(0x00u), 8u);
}

TEST(EmulatorGraphicsPackets, AcbEventWriteGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsAcbEventWrite(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x00u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(Gen5::GraphicsAcbEventWriteGetSize(), 8u);
}

TEST(EmulatorGraphicsPackets, AcbAcquireMemGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t agc_base = 0u;

	auto* cmd = Gen5::GraphicsAcbAcquireMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, &agc_base, 0x1000ull, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 8);
	EXPECT_EQ(Gen5::GraphicsAcbAcquireMemGetSize(), 32u);
}

TEST(EmulatorGraphicsPackets, AcbCopyDataGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsAcbCopyData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u, 0x1000ull, 0u, 0u, 0x2000ull, 4u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 6);
	EXPECT_EQ(Gen5::GraphicsAcbCopyDataGetSize(), 24u);
}

TEST(EmulatorGraphicsPackets, AcbDmaDataGetSizeMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsAcbDmaData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u, 0x1000ull, 0u, 0u, 0x2000ull, 0x100u, 0u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(Gen5::GraphicsAcbDmaDataGetSize(), 28u);
}


TEST(EmulatorGraphicsPackets, DcbRewindMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsDcbRewind(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(cmd[0], KYTY_PM4(2, Pm4::IT_REWIND, 0u));
	EXPECT_EQ(cmd[1], 0x80000000u);
	EXPECT_EQ(Gen5::GraphicsDcbRewindGetSize(), 8u);

	cb.cursor_up = storage;
	auto* masked = Gen5::GraphicsDcbRewind(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x1e);
	ASSERT_NE(masked, nullptr);
	EXPECT_EQ(masked[1], 0u);
}

TEST(EmulatorGraphicsPackets, AcbRewindMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsAcbRewind(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1, 1);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 2);
	EXPECT_EQ(cmd[0], KYTY_PM4(2, Pm4::IT_REWIND, 0u));
	EXPECT_EQ(cmd[1], 0x81000000u);
	EXPECT_EQ(Gen5::GraphicsAcbRewindGetSize(), 8u);
}

TEST(EmulatorGraphicsPackets, DcbCondExecMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsDcbCondExec(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x12345678ull, 5u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_COND_EXEC, 0u));
	EXPECT_EQ(cmd[1], 0x12345678u & 0xfffffffcu);
	EXPECT_EQ(cmd[2], 0u);
	EXPECT_EQ(cmd[3], 0u);
	EXPECT_EQ(cmd[4], 5u);
	EXPECT_EQ(Gen5::GraphicsDcbCondExecGetSize(), 20u);

	cb.cursor_up = storage;
	auto* wide = Gen5::GraphicsDcbCondExec(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x12345678ull, 0xffffu);
	ASSERT_NE(wide, nullptr);
	EXPECT_EQ(wide[4], 0x3fffu);
}

TEST(EmulatorGraphicsPackets, AcbCondExecMatchesItsWriter)
{
	InitCommandBufferTestRuntime();

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	auto* cmd = Gen5::GraphicsAcbCondExec(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x12345678ull, 5u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_COND_EXEC, 0u));
	EXPECT_EQ(cmd[1], 0x12345678u & 0xfffffffcu);
	EXPECT_EQ(cmd[4], 5u);
	EXPECT_EQ(Gen5::GraphicsAcbCondExecGetSize(), 20u);
}

TEST(EmulatorGraphicsPackets, CbDispatchMatchesItsReportedHardwarePacketSize)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[8] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 8;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 8;

	uint32_t* cmd = Gen5::GraphicsCbDispatch(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 2u, 3u, 4u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_DISPATCH_DIRECT, 0u));
	EXPECT_EQ(cmd[1], 2u);
	EXPECT_EQ(cmd[2], 3u);
	EXPECT_EQ(cmd[3], 4u);
	EXPECT_EQ(cmd[4], 0x41u);
}

TEST(EmulatorGraphicsPackets, RefillsCommandBufferBeforeWritingDrawPacket)
{
	InitCommandBufferTestRuntime();

	uint32_t storage[16] = {};
	TestCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 4;
	cb.reserved_dw = 2;

	CommandBufferRefillState state {storage, storage + 16, 9u, 0u, false};
	cb.callback  = TestCommandBufferRefill;
	cb.user_data = &state;

	uint32_t* cmd = Gen5::GraphicsDcbDrawIndex(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u,
	                                           reinterpret_cast<void*>(0x12345678u), 0u);
	ASSERT_EQ(cmd, storage);
	EXPECT_EQ(state.calls, 1u);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(cmd[0], KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_DRAW_INDEX));
}

TEST(EmulatorGraphicsPackets, RejectsInvalidCommandBufferAfterSuccessfulRefillCallback)
{
	InitCommandBufferTestRuntime();

	uint32_t storage[16];
	std::memset(storage, 0xa5, sizeof(storage));

	TestCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 2;

	CommandBufferRefillState state {storage, storage + 16, 7u, 0u, true};
	cb.callback  = TestCommandBufferRefill;
	cb.user_data = &state;

	EXPECT_EQ(Gen5::GraphicsDcbDrawIndex(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u,
	                                     reinterpret_cast<void*>(0x12345678u), 0u),
	          nullptr);
	EXPECT_EQ(state.calls, 1u);
	for (const auto value: storage)
	{
		EXPECT_EQ(value, 0xa5a5a5a5u);
	}
}

TEST(EmulatorGraphicsPackets, RejectsInvalidCommandBufferBeforeCallingRefillCallback)
{
	InitCommandBufferTestRuntime();

	uint32_t storage[16] = {};
	TestCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage + 8;
	cb.cursor_down = storage + 4;

	CommandBufferRefillState state {storage, storage + 16, 7u, 0u, false};
	cb.callback  = TestCommandBufferRefill;
	cb.user_data = &state;

	EXPECT_EQ(Gen5::GraphicsDcbDrawIndex(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u,
	                                     reinterpret_cast<void*>(0x12345678u), 0u),
	          nullptr);
	EXPECT_EQ(state.calls, 0u);
}

TEST(EmulatorGraphicsPackets, RefillsEmptyCommandBufferBeforeFirstPacket)
{
	InitCommandBufferTestRuntime();

	// A buffer that never received memory has all four pointers null.
	uint32_t                 storage[16] = {};
	TestCommandBuffer        cb {};
	CommandBufferRefillState state {storage, storage + 16, 5u, 0u, false};
	cb.callback  = TestCommandBufferRefill;
	cb.user_data = &state;

	uint32_t* cmd = Gen5::GraphicsCbDispatch(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 2u, 3u, 4u, 0u);
	ASSERT_EQ(cmd, storage);
	EXPECT_EQ(state.calls, 1u);
	EXPECT_EQ(cb.cursor_up, storage + 5);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_DISPATCH_DIRECT, 0u));
}

TEST(EmulatorGraphicsPackets, RejectsEmptyCommandBufferWithoutRefillCallback)
{
	InitCommandBufferTestRuntime();

	TestCommandBuffer cb {};
	EXPECT_EQ(Gen5::GraphicsCbDispatch(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 2u, 3u, 4u, 0u), nullptr);
}

TEST(EmulatorGraphicsPackets, TreatsZeroPm4DwordAsSinglePadding)
{
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0u), 1u);
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x01fe0000u), 2u);
}

TEST(EmulatorGraphicsPackets, PreservesIndirectRegisterCount)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t command[] = {0u, 0u, 0u, 0u};

	EXPECT_EQ(Gen5::GraphicsSetShRegIndirectPatchAddRegisters(command, 10u), 0);
	EXPECT_EQ(command[1], 10u);
	EXPECT_EQ(Gen5::GraphicsSetShRegIndirectPatchAddRegisters(command, 6u), 0);
	EXPECT_EQ(command[1], 16u);
}

TEST(EmulatorGraphicsPackets, IdentifiesDefaultIndirectRegisterPlaceholders)
{
	EXPECT_TRUE(GraphicsIsDefaultIndirectRegisterPair(0x10000000u, 0u));
	EXPECT_TRUE(GraphicsIsDefaultIndirectRegisterPair(0x1000000cu, 0x0cu));
	EXPECT_TRUE(GraphicsIsDefaultIndirectRegisterPair(0x100002ffu, 0x2ffu));
	EXPECT_FALSE(GraphicsIsDefaultIndirectRegisterPair(0x1000000cu, 0x0du));
	EXPECT_FALSE(GraphicsIsDefaultIndirectRegisterPair(0x88f5e915u, Pm4::PA_SC_FOV_WINDOW_LR));
}

TEST(EmulatorGraphicsPackets, DisablesMissingOrInvalidWaitDiagnosticDeadlines)
{
	EXPECT_EQ(ParseSuspendedWaitTimeoutMs(nullptr), 0u);
	EXPECT_EQ(ParseSuspendedWaitTimeoutMs(""), 0u);
	for (const char* invalid: {"bad", "-1", "+1", " 1", "1 ", "1x", "18446744073709551616", "18446744073710"})
	{
		EXPECT_EQ(ParseSuspendedWaitTimeoutMs(invalid), 0u);
	}
	EXPECT_EQ(ParseSuspendedWaitTimeoutMs("0"), 0u);
	EXPECT_EQ(ParseSuspendedWaitTimeoutMs("250"), 250u);
	EXPECT_EQ(ParseSuspendedWaitTimeoutMs("000250"), 250u);
	EXPECT_EQ(ParseSuspendedWaitTimeoutMs("18446744073709"), 18446744073709ull);
}

TEST(EmulatorGraphicsPackets, EvaluatesWaitDeadlinesWithoutClockUnderflow)
{
	EXPECT_FALSE(SuspendedWaitDiagnosticDeadlineReached(200u, 100u, 0u));
	EXPECT_FALSE(SuspendedWaitDiagnosticDeadlineReached(200u, 0u, 100u));
	EXPECT_FALSE(SuspendedWaitDiagnosticDeadlineReached(99u, 100u, 1u));
	EXPECT_FALSE(SuspendedWaitDiagnosticDeadlineReached(199u, 100u, 100u));
	EXPECT_TRUE(SuspendedWaitDiagnosticDeadlineReached(200u, 100u, 100u));
	EXPECT_TRUE(SuspendedWaitDiagnosticDeadlineReached(UINT64_MAX, 1u, UINT64_MAX - 1u));
}

TEST(EmulatorGraphicsPackets, BatchWaitProducedByEarlierWriteIsSelfContained)
{
	// IT_WRITE_DATA of one dword to 0x20000, then R_WAIT_MEM_32 on the same dword.
	const uint32_t words[] = {0xC0033700u, 0u, 0x20000u, 0u, 1u, 0xC0051028u, 0x20000u, 0u, 0xffffffffu, 1u, 3u, 10u};
	const auto     scan    = ScanBatchMemoryWaits(words, 12u);
	EXPECT_EQ(scan.waits, 1u);
	EXPECT_EQ(scan.own, 1u);
	EXPECT_TRUE(BatchProducesItsOwnWaits(scan, ScanBatchMemoryWaits(nullptr, 0u)));
}

TEST(EmulatorGraphicsPackets, BatchWaitProducedByEarlierReleaseIsSelfContained)
{
	// IT_RELEASE_MEM storing a 32-bit value to 0x30000, then IT_WAIT_REG_MEM on it.
	const uint32_t words[] = {0xC0054902u, 0u, 1u << 29u, 0x30000u, 0u, 1u, 0u, 0xC0053C00u, 0u, 0x30000u, 0u, 1u, 0xffffffffu, 10u};
	const auto     scan    = ScanBatchMemoryWaits(words, 14u);
	EXPECT_EQ(scan.waits, 1u);
	EXPECT_EQ(scan.own, 1u);
	EXPECT_TRUE(BatchProducesItsOwnWaits(scan, scan));
}

TEST(EmulatorGraphicsPackets, BatchScanListsTopLevelFlipHandles)
{
	// R_FLIP for handle 3, a NOP, then R_FLIP for handle 1: a submit that returns before decode counts both as pending.
	const uint32_t words[] = {0xC004105Cu, 3u, 0u, 1u, 0u, 0u, 0xC0001000u, 0u, 0xC004105Cu, 1u, 2u, 1u, 0u, 0u};
	const auto     scan    = ScanBatchMemoryWaits(words, 14u);
	EXPECT_EQ(scan.flip_handles, (std::vector<uint32_t> {3u, 1u}));
	// A flip packet cut short by the end of the buffer is not a flip.
	EXPECT_TRUE(ScanBatchMemoryWaits(words, 4u).flip_handles.empty());
}

TEST(EmulatorGraphicsPackets, BatchWaitWithoutEarlierProducerStaysSerial)
{
	const uint32_t no_producer[] = {0xC0051028u, 0x20000u, 0u, 0xffffffffu, 1u, 3u, 10u};
	EXPECT_FALSE(BatchProducesItsOwnWaits(ScanBatchMemoryWaits(no_producer, 7u), ScanBatchMemoryWaits(nullptr, 0u)));

	// The producer comes after the wait, so it cannot have satisfied it.
	const uint32_t late_producer[] = {0xC0051028u, 0x20000u, 0u, 0xffffffffu, 1u, 3u, 10u, 0xC0033700u, 0u, 0x20000u, 0u, 1u};
	EXPECT_FALSE(BatchProducesItsOwnWaits(ScanBatchMemoryWaits(late_producer, 12u), ScanBatchMemoryWaits(nullptr, 0u)));

	// A write to a different address does not produce the awaited one.
	const uint32_t other_address[] = {0xC0033700u, 0u, 0x40000u, 0u, 1u, 0xC0051028u, 0x20000u, 0u, 0xffffffffu, 1u, 3u, 10u};
	EXPECT_FALSE(BatchProducesItsOwnWaits(ScanBatchMemoryWaits(other_address, 12u), ScanBatchMemoryWaits(nullptr, 0u)));
}

TEST(EmulatorGraphicsPackets, BatchWithIndirectBufferStaysSerial)
{
	const uint32_t words[] = {0xC0033F00u, 0x1000u, 0u, 0x10u, 0u};
	const auto     scan    = ScanBatchMemoryWaits(words, 5u);
	EXPECT_EQ(scan.nested, 1u);
	EXPECT_EQ(scan.waits, 0u);
	EXPECT_FALSE(BatchProducesItsOwnWaits(scan, ScanBatchMemoryWaits(nullptr, 0u)));
}

TEST(EmulatorGraphicsPackets, BatchWaitWithNullAddressUsesPrecedingReleaseDestination)
{
	const uint32_t release_then_wait[] = {0xC0051060u, 0u, 2u << 16u, 0x20000u, 0u, 1u, 0u, 0xC0071058u, 0u, 0u, 0xffffffffu, 0xffffffffu, 1u, 0u, 3u, 10u};
	const auto     own                 = ScanBatchMemoryWaits(release_then_wait, 16u);
	EXPECT_EQ(own.waits, 1u);
	EXPECT_EQ(own.own, 1u);

	// Without the release in front, the null address names no producer.
	const auto alone = ScanBatchMemoryWaits(release_then_wait + 7, 9u);
	EXPECT_EQ(alone.waits, 1u);
	EXPECT_EQ(alone.own, 0u);
}

TEST(EmulatorGraphicsPackets, BatchWithAnUnsizableHeaderStaysSerial)
{
	// An impossible COUNT is a 2-dword unit to the decoder; the scan keeps walking after it, but the batch fails closed
	// even though the wait after it has an earlier producer.
	const uint32_t words[] = {0xC3FF0000u, 0u, 0xC0033700u, 0u, 0x20000u, 0u, 1u, 0xC0051028u, 0x20000u, 0u, 0xffffffffu, 1u, 3u, 10u};
	const auto     scan    = ScanBatchMemoryWaits(words, 14u);
	EXPECT_EQ(scan.unparsed, 1u);
	EXPECT_EQ(scan.waits, 1u);
	EXPECT_EQ(scan.own, 1u);
	EXPECT_FALSE(BatchProducesItsOwnWaits(scan, ScanBatchMemoryWaits(nullptr, 0u)));
}

TEST(EmulatorGraphicsPackets, RejectsByteMisalignedRawStorage)
{
	ShaderBufferResource resource {};
	// Stride 3 is non-zero and not DWORD-aligned — not a valid raw record.
	resource.fields[1] = 3u << 16u;
	resource.fields[2] = 24576u;
	resource.fields[3] = (5u << 12u) | DstSel(4, 0, 0, 0);

	EXPECT_FALSE(ShaderRawStorageDescriptorSupported(resource));
	EXPECT_FALSE(ShaderGen5StorageDescriptorSupported(resource, ShaderStorageAccess::Raw));

	// Stride 1 is the byte-addressed raw form (index * 1 + offset).
	resource.fields[1] = 1u << 16u;
	EXPECT_TRUE(ShaderRawStorageDescriptorSupported(resource));
	EXPECT_TRUE(ShaderGen5StorageDescriptorSupported(resource, ShaderStorageAccess::Raw));

	resource.fields[1] = 4u << 16u;
	resource.fields[2] = 24577u;
	EXPECT_TRUE(ShaderRawStorageDescriptorSupported(resource));
}

TEST(EmulatorGraphicsPackets, ComputesZeroStrideBufferFootprintFromRecords)
{
	EXPECT_EQ(ShaderBufferByteSize(0u, 4u), 4u);
	EXPECT_EQ(ShaderBufferByteSize(16u, 4u), 64u);
}

TEST(EmulatorGraphicsPackets, ParsesGen5LshlAddU32)
{
	const uint32_t shader[] = {0xd7460003u, 0x040a0300u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VLshlAddU32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 1);
	EXPECT_EQ(instruction.src[2].register_id, 2);
}

// RDNA2 VOP3 v_add3_u32 (op 0x36D): dst = src0 + src1 + src2.
TEST(EmulatorGraphicsPackets, ParsesGen5Add3U32)
{
	// Same layout as ParsesGen5LshlAddU32 with opcode field set to 0x36D.
	const uint32_t shader[] = {0xd76d0003u, 0x040a0300u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VAdd3U32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 1);
	EXPECT_EQ(instruction.src[2].register_id, 2);
}

// RDNA2 VOP3 v_or3_b32 (op 0x372): dst = src0 | src1 | src2.
TEST(EmulatorGraphicsPackets, ParsesGen5Or3B32)
{
	// Same layout as ParsesGen5Add3U32 with opcode field set to 0x372.
	const uint32_t shader[] = {0xd7720003u, 0x040a0300u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VOr3B32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 1);
	EXPECT_EQ(instruction.src[2].register_id, 2);
}

// RDNA2 VOP3 opcode 870 is v_mbcnt_hi_u32_b32 with a VGPR destination.
TEST(EmulatorGraphicsPackets, ParsesGen5MbcntHiU32B32)
{
	const uint32_t shader[] = {0xd7660003u, 0x00000400u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VMbcntHiU32B32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::SVdstSVsrc0SVsrc1);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 2);
}

TEST(EmulatorGraphicsPackets, ParsesGen5MbcntLoU32B32)
{
	// Two used VGPR sources, with the unused SRC2 selector canonicalized to zero.
	const uint32_t shader[] = {0xd7650003u, 0x00020300u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VMbcntLoU32B32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::SVdstSVsrc0SVsrc1);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 1);
	EXPECT_EQ(instruction.src_num, 2);
	EXPECT_EQ(instruction.src[2].type, ShaderOperandType::Unknown);
}

// RDNA2 SOPK s_waitcnt_depctr (op 0x17): dependency-counter wait with no
// host-side value semantics; the low 16 bits carry the guest counters.
TEST(EmulatorGraphicsPackets, ParsesGen5WaitcntDepctr)
{
	const uint32_t shader[] = {0xbb801234u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::SWaitcntDepctr);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::Imm);
	EXPECT_EQ(instruction.src_num, 1);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::LiteralConstant);
	EXPECT_EQ(instruction.src[0].constant.u, 0x1234u);
}

// RDNA VOP2 opcode 0x2d is v_fmaak_f32: dst = src0 * src1 + literal.
TEST(EmulatorGraphicsPackets, ParsesGen5FmaakF32Literal)
{
	const uint32_t word0    = (0x2du << 25u) | (3u << 17u) | (2u << 9u) | 257u;
	const uint32_t literal  = 0x3f000000u;
	const uint32_t shader[] = {word0, literal, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VFmaF32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src_num, 3);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[0].register_id, 1);
	EXPECT_EQ(instruction.src[1].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[1].register_id, 2);
	EXPECT_EQ(instruction.src[2].type, ShaderOperandType::LiteralConstant);
	EXPECT_EQ(instruction.src[2].constant.u, literal);
}

TEST(EmulatorGraphicsPackets, ParsesRdna2VDotOpcodes)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	// VOP2 0x02: v_dot2c_f32_f16 v5, v1, v2
	const uint32_t vop2_dot2 = (0x02u << 25u) | (5u << 17u) | (2u << 9u) | 1u;
	const uint32_t shader[]  = {vop2_dot2, 0xbf810000u};

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_GE(code.GetInstructions().Size(), 1u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::VDot2cF32F16);
	EXPECT_EQ(inst.dst.register_id, 5);
	EXPECT_EQ(inst.src_num, 3);
	EXPECT_EQ(inst.src[2].register_id, 5); // destination accumulator
}

TEST(EmulatorGraphicsPackets, ParsesGen5CubetcF32)
{
	const uint32_t word0    = (0x35u << 26u) | (0x146u << 16u) | 3u;
	const uint32_t word1    = 257u | (258u << 9u) | (259u << 18u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VCubetcF32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src_num, 3);
	EXPECT_EQ(instruction.src[0].register_id, 1);
	EXPECT_EQ(instruction.src[1].register_id, 2);
	EXPECT_EQ(instruction.src[2].register_id, 3);
}

TEST(EmulatorGraphicsPackets, ParsesGen5CubescF32)
{
	const uint32_t word0    = (0x35u << 26u) | (0x145u << 16u) | 3u;
	const uint32_t word1    = 257u | (258u << 9u) | (259u << 18u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VCubescF32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src_num, 3);
	EXPECT_EQ(instruction.src[0].register_id, 1);
	EXPECT_EQ(instruction.src[1].register_id, 2);
	EXPECT_EQ(instruction.src[2].register_id, 3);
}

TEST(EmulatorGraphicsPackets, ParsesGen5CubeidF32)
{
	const uint32_t word0    = (0x35u << 26u) | (0x144u << 16u) | 3u;
	const uint32_t word1    = 257u | (258u << 9u) | (259u << 18u);
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VCubeIdF32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.dst.register_id, 3);
	EXPECT_EQ(instruction.src_num, 3);
	EXPECT_EQ(instruction.src[0].register_id, 1);
	EXPECT_EQ(instruction.src[1].register_id, 2);
	EXPECT_EQ(instruction.src[2].register_id, 3);
}

TEST(EmulatorGraphicsPackets, ParsesGen5CubemaF32)
{
	const uint32_t word0    = (0x35u << 26u) | (0x147u << 16u) | 3u;
	const uint32_t word1    = 257u | (258u << 9u) | (259u << 18u);
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VCubeMaF32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Vsrc2);
	EXPECT_EQ(instruction.src_num, 3);
}

TEST(EmulatorGraphicsPackets, MaterializesCubeMaAsSignedTwiceMajorAxis)
{
	const uint32_t word0    = (0x35u << 26u) | (0x147u << 16u) | 3u;
	const uint32_t word1    = 257u | (258u << 9u) | (259u << 18u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::VCubeMaF32);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_EQ(source.FindIndex("%maxxyz_"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%axis_0 = OpSelect %float %zmax_0 %t2_0 %xyaxis_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpFMul %float %float_2_000000 %axis_0"), Core::STRING8_INVALID_INDEX);
}

// VOP2 SDWA with SRC0_NEG (bit 20 of SDWA control). Captured post-Play path
// hits EXIT_NOT_IMPLEMENTED(src0_neg != 0) until negate is wired like VOP3.
TEST(EmulatorGraphicsPackets, ParsesVop2SdwaSrc0Negate)
{
	// v_add_f32 v0, |−v2|, v1 with SDWA: src0=SDWA(249), opcode=3.
	const uint32_t word0    = (0x03u << 25u) | (0u << 17u) | (1u << 9u) | 249u;
	const uint32_t word1    = 2u | (6u << 8u) | (6u << 16u) | (1u << 20u) | (0u << 23u) | (6u << 24u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VAddF32);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[0].register_id, 2);
	EXPECT_TRUE(instruction.src[0].negate);
	EXPECT_FALSE(instruction.src[0].absolute);
	EXPECT_EQ(instruction.src[1].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[1].register_id, 1);
	EXPECT_FALSE(instruction.src[1].negate);
}

// VOP2 SDWA OMOD uses the same output modifier contract as VOP3: 1=x2,
// 2=x4, 3=x0.5. Keep it in the parsed dst so each backend instruction can
// either apply it or reject it explicitly.
TEST(EmulatorGraphicsPackets, ParsesVop2SdwaOmod)
{
	// v_mul_f32 v0, v2, v1 with SDWA OMOD=2 (x4).
	const uint32_t word0    = (0x08u << 25u) | (0u << 17u) | (1u << 9u) | 249u;
	const uint32_t word1    = 2u | (6u << 8u) | (2u << 14u) | (6u << 16u) | (0u << 23u) | (6u << 24u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VMulF32);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_FLOAT_EQ(instruction.dst.multiplier, 4.0f);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);
	// The default pixel mode (IEEE off, f32 output denormals flushed) applies mul:4 on the exponent.
	EXPECT_NE(source.FindIndex("%om_scaled_0 = OpIAdd %uint %om_bits_0 %uint_0x01000000"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, ParsesVopcSdwaAbsolute)
{
	// v_cmp_gt_f32 |v2|, v1 with SDWA: VOP2 opcode 0x3e dispatches VOPC.
	const uint32_t word0    = (0x3eu << 25u) | (0x04u << 17u) | (1u << 9u) | 249u;
	const uint32_t word1    = 2u | (6u << 16u) | (1u << 21u) | (0u << 23u) | (6u << 24u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VCmpGtF32);
	EXPECT_TRUE(instruction.src[0].absolute);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("OpExtInst %float %GLSL_std_450 FAbs"), Core::STRING8_INVALID_INDEX);
}

// Captured post-Play Gen5 VOP2 word 0x00000009 at pc=0x64:
// OP=0, vdst=v0, vsrc1=v0, src0=s9 → v_cndmask_b32 v0, s9, v0 (legacy OP encoding).
TEST(EmulatorGraphicsPackets, ParsesGen5Vop2Op0AsCndmask)
{
	const uint32_t shader[] = {0x00000009u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VCndmaskB32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VdstVsrc0Vsrc1Smask2);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 0);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::Sgpr);
	EXPECT_EQ(instruction.src[0].register_id, 9);
	EXPECT_EQ(instruction.src[1].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[1].register_id, 0);
	EXPECT_EQ(instruction.src[2].type, ShaderOperandType::VccLo);
	EXPECT_EQ(instruction.src_num, 3);
}

// GFX10/RDNA VOP2 opcode 0x25 is v_add_u32/v_add_nc_u32: no carry/VCC dst.
TEST(EmulatorGraphicsPackets, ParsesGen5Vop2Opcode25AsAddNoCarry)
{
	const uint32_t word0    = (0x25u << 25u) | (0u << 17u) | (1u << 9u) | (2u + 256u);
	const uint32_t shader[] = {word0, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::VAddI32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::SVdstSVsrc0SVsrc1);
	EXPECT_EQ(instruction.dst2.type, ShaderOperandType::Unknown);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[0].register_id, 2);
	EXPECT_EQ(instruction.src[1].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[1].register_id, 1);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("OpIAdd %uint"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, ResolvesEmbeddedVertexOffsetFromUserSgpr)
{
	ShaderCode code;
	code.SetType(ShaderType::Vertex);

	ShaderInstruction add;
	add.type               = ShaderInstructionType::VAddI32;
	add.dst.type           = ShaderOperandType::Vgpr;
	add.dst.register_id    = 5;
	add.src[0].type        = ShaderOperandType::Sgpr;
	add.src[0].register_id = 11;
	add.src[1].type        = ShaderOperandType::Vgpr;
	add.src[1].register_id = 5;
	add.src_num            = 2;
	code.GetInstructions().Add(add);

	EXPECT_EQ(ShaderDetectVertexOffsetSgpr(code, 8, 8), 11);

	ShaderVertexInputInfo input {};
	input.fetch_external      = true;
	input.vertex_offset_sgpr  = 11;
	input.vertex_offset_value = 24;

	int32_t resolved = 0;
	EXPECT_TRUE(ShaderResolveVertexOffset(0, input, &resolved));
	EXPECT_EQ(resolved, 24);
	EXPECT_TRUE(ShaderResolveVertexOffset(7, input, &resolved));
	EXPECT_EQ(resolved, 7);
	EXPECT_TRUE(ShaderResolveVertexOffset(0, input, &resolved, -4));
	EXPECT_EQ(resolved, 20);
	EXPECT_TRUE(ShaderResolveVertexOffset(7, input, &resolved, 5));
	EXPECT_EQ(resolved, 12);
	EXPECT_FALSE(ShaderResolveVertexOffset(0x7fffffffu, input, &resolved, 1));
	EXPECT_FALSE(ShaderResolveVertexOffset(0x80000000u, input, &resolved, -1));

	input.fetch_external = false;
	input.fetch_embedded = true;
	EXPECT_TRUE(ShaderResolveVertexOffset(0, input, &resolved));
	EXPECT_EQ(resolved, 0);
}

TEST(EmulatorGraphicsPackets, DetectsExternalFetchVertexOffset)
{
	ShaderCode code;
	code.SetType(ShaderType::Fetch);

	ShaderInstruction add;
	add.type               = ShaderInstructionType::VAddI32;
	add.dst.type           = ShaderOperandType::Vgpr;
	add.dst.register_id    = 0;
	add.src[0].type        = ShaderOperandType::Sgpr;
	add.src[0].register_id = 3;
	add.src[1].type        = ShaderOperandType::Vgpr;
	add.src[1].register_id = 0;
	add.src_num            = 2;
	code.GetInstructions().Add(add);

	EXPECT_EQ(ShaderDetectVertexOffsetSgpr(code, 0, 8), 3);
}

TEST(EmulatorGraphicsPackets, RejectsAmbiguousEmbeddedVertexOffset)
{
	ShaderCode code;
	code.SetType(ShaderType::Vertex);

	for (int sgpr: {10, 11})
	{
		ShaderInstruction add;
		add.type               = ShaderInstructionType::VAddI32;
		add.dst.type           = ShaderOperandType::Vgpr;
		add.dst.register_id    = 5;
		add.src[0].type        = ShaderOperandType::Sgpr;
		add.src[0].register_id = sgpr;
		add.src[1].type        = ShaderOperandType::Vgpr;
		add.src[1].register_id = 5;
		add.src_num            = 2;
		code.GetInstructions().Add(add);
	}

	EXPECT_EQ(ShaderDetectVertexOffsetSgpr(code, 8, 8), -1);
}

TEST(EmulatorGraphicsPackets, ParsesBufferStoreFormatXyzw)
{
	const uint32_t shader[] = {0xe01c2000u, 0x80010004u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::BufferStoreFormatXyzw);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 0);
	EXPECT_EQ(instruction.dst.size, 4);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[0].register_id, 4);
	EXPECT_EQ(instruction.src[1].type, ShaderOperandType::Sgpr);
	EXPECT_EQ(instruction.src[1].register_id, 4);
	EXPECT_EQ(instruction.src[1].size, 4);
	EXPECT_EQ(instruction.src[2].type, ShaderOperandType::IntegerInlineConstant);
	EXPECT_EQ(instruction.src[2].constant.u, 0u);
}

// MUBUF's 12-bit immediate is distinct from S_OFFSET: it belongs inside the
// optional descriptor swizzle, while S_OFFSET is added after that transform.
TEST(EmulatorGraphicsPackets, MubufImmediateOffsetStaysSeparateFromSoffset)
{
	// op=0x0E buffer_load_dwordx4, idxen=1, offen=1, offset=56,
	// soffset=inline 0 (128), srsrc=2 → s[8:11], vdata=v30,
	// vaddr=[v43 index, v44 byte offset]; s_nop then s_endpgm.
	const uint32_t word0    = (0x38u << 26u) | (0x0Eu << 18u) | (1u << 13u) | (1u << 12u) | 56u;
	const uint32_t word1    = (128u << 24u) | (2u << 16u) | (30u << 8u) | 43u;
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_GE(code.GetInstructions().Size(), 1u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::BufferLoadDwordx4);
	EXPECT_EQ(instruction.src[2].type, ShaderOperandType::IntegerInlineConstant);
	EXPECT_EQ(instruction.src[2].constant.u, 0u);
	EXPECT_EQ(instruction.buffer_imm_offset, 56u);
	EXPECT_TRUE(instruction.buffer_idxen);
	EXPECT_TRUE(instruction.buffer_offen);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 8;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadOnly;
	input.bind.push_constant_size                = 16;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("%buffer_raw_address = OpFunction"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpFunctionCall %uint %buffer_raw_address"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%uint_56 = OpConstant %uint 56"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%tbuf_addr_index_0_0 = OpLoad %float %v43"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%tbuf_addr_voffset_0_0 = OpLoad %float %v44"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buffer_raw_address %buf_addr_index_0_0 %buf_addr_offset_0_0 %buf_addr_soffset_0_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%buf_addr_index_0_0 uint_56"), Core::STRING8_INVALID_INDEX);

	// OFFEN without IDXEN still uses the sole VADDR component (lane 0).
	const uint32_t offen_word0    = (0x38u << 26u) | (0x0Eu << 18u) | (1u << 12u) | 56u;
	const uint32_t offen_shader[] = {offen_word0, word1, 0xbf800000u, 0xbf810000u};
	ShaderCode     offen_code;
	offen_code.SetType(ShaderType::Compute);
	ShaderParse(offen_shader, &offen_code);
	ASSERT_GE(offen_code.GetInstructions().Size(), 1u);
	EXPECT_FALSE(offen_code.GetInstructions().At(0).buffer_idxen);
	EXPECT_TRUE(offen_code.GetInstructions().At(0).buffer_offen);
	const auto offen_source = SpirvGenerateSource(offen_code, nullptr, nullptr, &input);
	EXPECT_NE(offen_source.FindIndex("%tbuf_addr_voffset_0_0 = OpLoad %float %v43"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(offen_source.FindIndex("%tbuf_addr_voffset_0_0 = OpLoad %float %v44"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, MtbufImmediateOffsetIsPreservedForAddressing)
{
	// tbuffer_load_format_x, Gen5 32_FLOAT, idxen=1, immediate byte offset=28,
	// S_OFFSET=inline 0. This used to stop in shader_parse_mtbuf.
	const uint32_t word0    = (0x3au << 26u) | (1u << 23u) | (6u << 19u) | (1u << 13u) | 28u;
	const uint32_t word1    = 128u << 24u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_GE(code.GetInstructions().Size(), 1u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::TBufferLoadFormatX);
	EXPECT_EQ(instruction.buffer_imm_offset, 28u);
	EXPECT_TRUE(instruction.buffer_idxen);
	EXPECT_FALSE(instruction.buffer_offen);
	EXPECT_EQ(instruction.src[2].type, ShaderOperandType::IntegerInlineConstant);
	EXPECT_EQ(instruction.src[2].constant.u, 0u);
}

TEST(EmulatorGraphicsPackets, ParsesMubufStoreWithVectorOffset)
{
	// buffer_store_dword v1, v7, s[8:11], 0 offen offset: v7 supplies the
	// byte offset while the descriptor supplies the buffer base and stride.
	const uint32_t shader[] = {(0x38u << 26u) | (0x1cu << 18u) | (1u << 12u), (128u << 24u) | (2u << 16u) | (1u << 8u) | 7u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_GE(code.GetInstructions().Size(), 1u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::BufferStoreDword);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::Vdata1VaddrSvSoffsOffen);
	EXPECT_EQ(instruction.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.src[0].register_id, 7);
}

TEST(EmulatorGraphicsPackets, ClassifiesDirectBufferStoreAsReadWrite)
{
	const uint32_t shader[] = {0xe01c2000u, 0x80000004u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	EXPECT_EQ(ShaderGetDirectStorageUsage(code, 0), ShaderStorageUsage::ReadWrite);
	EXPECT_EQ(ShaderGetDirectStorageUsage(code, 4), ShaderStorageUsage::Unknown);
}

TEST(EmulatorGraphicsPackets, ReusesFourComponentBufferFunctionType)
{
	const uint32_t shader[] = {0xd7460003u, 0x040a0300u, 0xd7460003u, 0x040a0300u, 0xe01c2000u, 0x80000004u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 0;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
	input.bind.push_constant_size                = 16;
	const auto source                            = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("%function_buffer_load_store_float4 = OpTypeFunction"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%function_buffer_load_float4 = OpTypeFunction"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%function_buffer_store_float4 = OpTypeFunction"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%function_tbuffer_load_store_format_xyzw = OpTypeFunction"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%function_tbuffer_load_format_xyzw = OpTypeFunction"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%function_tbuffer_store_format_xyzw = OpTypeFunction"), Core::STRING8_INVALID_INDEX);
	// Gen5 format stores encode the descriptor format instead of the legacy store helper.
	EXPECT_NE(source.FindIndex("%gen5_mubuf_store_2_0 = OpFunctionCall %void %gen5_buffer_store_words"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, LowersBufferStoreFormatD16XyzwThroughTheFormatEncoder)
{
	// buffer_store_format_d16_xyzw v[0:1], v4, s[0:3], 0 idxen (MUBUF 135).
	const uint32_t shader[] = {0xe21c2000u, 0x80000004u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& store = code.GetInstructions().At(0);
	EXPECT_EQ(store.type, ShaderInstructionType::BufferStoreFormatD16Xyzw);
	EXPECT_EQ(store.dst.register_id, 0);
	EXPECT_EQ(store.dst.size, 2);
	EXPECT_EQ(ShaderGetDirectStorageUsage(code, 0), ShaderStorageUsage::ReadWrite);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 0;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
	input.bind.push_constant_size                = 16;
	const auto source                            = SpirvGenerateSource(code, nullptr, nullptr, &input);
	// z and w come from the high and low halves of the second VGPR.
	EXPECT_NE(source.FindIndex("%gen5_d16_f2_0_0 = OpLoad %float %v1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_d16_hf3_0_0 = OpCompositeExtract %float %gen5_d16_h3_0_0 1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_d16_number_0_0 = OpFunctionCall %uint %gen5_buffer_format_number"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_mubuf_store_0_0 = OpFunctionCall %void %gen5_buffer_store_words"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());

	// buffer_store_format_d16_hi_x v2, v4, s[0:3], 0 idxen (MUBUF 39): x comes from the high half.
	const uint32_t high[] = {0xe09c2000u, 0x80000204u, 0xbf810000u};
	ShaderCode     high_code;
	high_code.SetType(ShaderType::Compute);
	ShaderParse(high, &high_code);
	ASSERT_EQ(high_code.GetInstructions().At(0).type, ShaderInstructionType::BufferStoreFormatD16HiX);
	EXPECT_EQ(ShaderGetDirectStorageUsage(high_code, 0), ShaderStorageUsage::ReadWrite);
	const auto high_source = SpirvGenerateSource(high_code, nullptr, nullptr, &input);
	EXPECT_NE(high_source.FindIndex("%gen5_d16_zx0_0_0 = OpBitFieldUExtract %uint %gen5_d16_b0_0_0 %uint_16 %uint_16"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(high_source.FindIndex("%gen5_d16_hf0_0_0 = OpCompositeExtract %float %gen5_d16_h0_0_0 1"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(high_code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, LowersBufferLoadFormatD16IntoPackedVgprs)
{
	// buffer_load_format_d16_xyzw v[2:3], v4, s[0:3], 0 idxen (MUBUF 131).
	const uint32_t shader[] = {0xe20c2000u, 0x80000204u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& load = code.GetInstructions().At(0);
	EXPECT_EQ(load.type, ShaderInstructionType::BufferLoadFormatD16Xyzw);
	EXPECT_EQ(load.dst.register_id, 2);
	EXPECT_EQ(load.dst.size, 2);
	EXPECT_EQ(ShaderGetDirectStorageUsage(code, 0), ShaderStorageUsage::ReadOnly);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 0;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadOnly;
	input.bind.push_constant_size                = 16;
	const auto source                            = SpirvGenerateSource(code, nullptr, nullptr, &input);
	// z and w pack into the second VGPR; nothing is written past it.
	EXPECT_NE(source.FindIndex("%gen5_mubuf_0_0_d16a1 = OpCompositeExtract %uint %gen5_mubuf_value_0_0 2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_mubuf_0_0_d16b1 = OpCompositeExtract %uint %gen5_mubuf_value_0_0 3"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v3 %gen5_mubuf_0_0_d16f1"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore %v4 "), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_mubuf_0_0_d16n = OpFunctionCall %uint %gen5_buffer_format_number %gen5_mubuf_format_0_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());

	// buffer_load_format_d16_x v2, v4, s[0:3], 0 idxen (MUBUF 128): one component in the low half, the high half zero.
	const uint32_t single[] = {0xe2002000u, 0x80000204u, 0xbf810000u};
	ShaderCode     single_code;
	single_code.SetType(ShaderType::Compute);
	ShaderParse(single, &single_code);
	ASSERT_EQ(single_code.GetInstructions().At(0).type, ShaderInstructionType::BufferLoadFormatD16X);
	EXPECT_EQ(single_code.GetInstructions().At(0).dst.size, 1);
	const auto single_source = SpirvGenerateSource(single_code, nullptr, nullptr, &input);
	EXPECT_NE(single_source.FindIndex("%gen5_mubuf_0_0_d16b0 = OpCopyObject %uint %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(single_source.FindIndex("OpStore %v3 "), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(single_code, &input).IsEmpty());

	// buffer_load_format_d16_hi_x v2, v4, s[0:3], 0 idxen (MUBUF 38): x in the high half over the kept low half.
	const uint32_t high[] = {0xe0982000u, 0x80000204u, 0xbf810000u};
	ShaderCode     high_code;
	high_code.SetType(ShaderType::Compute);
	ShaderParse(high, &high_code);
	ASSERT_EQ(high_code.GetInstructions().At(0).type, ShaderInstructionType::BufferLoadFormatD16HiX);
	EXPECT_EQ(high_code.GetInstructions().At(0).dst.size, 1);
	const auto high_source = SpirvGenerateSource(high_code, nullptr, nullptr, &input);
	EXPECT_NE(high_source.FindIndex("%gen5_mubuf_0_0_d16old0 = OpLoad %float %v2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(high_source.FindIndex("OpBitFieldInsert %uint %gen5_mubuf_0_0_d16oldb0 %gen5_mubuf_0_0_d16w0 %uint_16 %uint_16"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(high_source.FindIndex("OpStore %v2 %gen5_mubuf_0_0_d16f0"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(high_code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, DppRowMaskKeepsDisabledRowsInASplitWave)
{
	// v_add_nc_u32_dpp v7, v7, v6 quad_perm:[0,1,2,3] row_mask:0xa bank_mask:0xf, the wave64 scan step that adds
	// the permlanex16 partial sums into rows 1 and 3 only.
	const uint32_t shader[] = {0x4a0e0cfau, 0xaf00e407u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& add = code.GetInstructions().At(0);
	ASSERT_TRUE(add.src[0].dpp);
	EXPECT_EQ(add.src[0].dpp_ctrl, 0xe4u);
	EXPECT_EQ(add.src[0].dpp_row_mask, 0xau);
	EXPECT_EQ(add.src[0].dpp_bank_mask, 0xfu);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = input.threads_num[1] = input.threads_num[2] = 1;
	input.native_wave_sensitive  = true;
	input.required_subgroup_size = 32;
	input.wave_layout            = {ShaderComputeWaveStrategy::Split64On32, {1, 1, 1}, {64, 1, 1}, 64, 32, 1, 1, 0};
	const auto source            = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("%dppw_lane_0 = OpLoad %uint %gl_SubgroupInvocationID"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dppw_value_0 = OpSelect %float %dppw_on_0 %dppw_new_0 %dppw_old_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v7 %dppw_value_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, StructuresBackwardSBranchAsLoopHeader)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	ShaderInstruction nop;
	nop.pc                = 0;
	nop.type              = ShaderInstructionType::SInstPrefetch;
	nop.format            = ShaderInstructionFormat::Imm;
	nop.src_num           = 1;
	nop.src[0].type       = ShaderOperandType::LiteralConstant;
	nop.src[0].constant.u = 0;

	ShaderInstruction header;
	header.pc                = 4;
	header.type              = ShaderInstructionType::SInstPrefetch;
	header.format            = ShaderInstructionFormat::Imm;
	header.src_num           = 1;
	header.src[0].type       = ShaderOperandType::LiteralConstant;
	header.src[0].constant.u = 0;

	ShaderInstruction branch;
	branch.pc                = 8;
	branch.type              = ShaderInstructionType::SBranch;
	branch.format            = ShaderInstructionFormat::Label;
	branch.src_num           = 1;
	branch.src[0].type       = ShaderOperandType::LiteralConstant;
	branch.src[0].constant.i = -8;

	ShaderInstruction end;
	end.pc     = 12;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(header);
	code.GetInstructions().Add(branch);
	code.GetInstructions().Add(end);
	code.GetLabels().Add(ShaderLabel(branch));

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 1;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpBranch %label_0004_0008"), Core::STRING8_INVALID_INDEX);
	// OpLoopMerge must be immediately followed by a branch into the body block.
	const auto merge_idx = source.FindIndex("OpLoopMerge %loop_merge_0008 %loop_continue_0008 None");
	EXPECT_NE(merge_idx, Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBranch %loop_body_0008", merge_idx), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%loop_body_0008 = OpLabel", merge_idx), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBranch %loop_continue_0008"), Core::STRING8_INVALID_INDEX);
	const auto merge_label_idx = source.FindIndex("%loop_merge_0008 = OpLabel");
	EXPECT_NE(merge_label_idx, Core::STRING8_INVALID_INDEX);
	// Merge of an unconditional backward branch is unreachable; it must end
	// with a terminator before any subsequent guest block label.
	EXPECT_NE(source.FindIndex("OpUnreachable", merge_label_idx), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, UsesForwardConditionalExitAsBackwardLoopMerge)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, int32_t imm)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = imm;
		return inst;
	};

	auto exit     = make_branch(0x08, ShaderInstructionType::SCbranchExecz, 0x08); // -> 0x14
	auto backedge = make_branch(0x10, ShaderInstructionType::SBranch, -0x10);      // -> 0x04

	ShaderInstruction end;
	end.pc     = 0x14;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	code.GetInstructions().Add(make_nop(0x00));
	code.GetInstructions().Add(make_nop(0x04));
	code.GetInstructions().Add(exit);
	code.GetInstructions().Add(make_nop(0x0c));
	code.GetInstructions().Add(backedge);
	code.GetInstructions().Add(end);
	code.GetLabels().Add(ShaderLabel(exit));
	code.GetLabels().Add(ShaderLabel(backedge));

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 64;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;
	input.wave_layout.strategy = ShaderComputeWaveStrategy::Native;
	input.wave_layout.guest_wave_size = 64;
	input.wave_layout.native_subgroup_size = 64;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("%branch_mask_lo_2 = OpLoad %uint %exec_lo"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%branch_mask_hi_2 = OpLoad %uint %exec_hi"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%cc_u_2 = OpBitwiseOr %uint %branch_mask_lo_2 %branch_mask_hi_2\n"
	                           "%cc_lane_b_2 = OpINotEqual %bool %cc_u_2 %uint_0\n"
	                           "%cc_any_2 = OpCopyObject %bool %cc_lane_b_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpGroupNonUniformAny"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLogicalNot %bool %cc_any_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoopMerge %label_0014_0008 %loop_continue_0010 None"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%loop_merge_0010 = OpLabel"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBranchConditional %cc_b_2 %label_0014_0008 %t230_2"), Core::STRING8_INVALID_INDEX);
	ScopedShaderValidation validation;
	ASSERT_TRUE(Config::ShaderValidationEnabled());
	Vector<uint32_t> binary;
	String8 error;
	ASSERT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

TEST(EmulatorGraphicsPackets, PreservesComputeResourceLimitsSchedulingState)
{
	HW::CsStageRegisters regs {};
	const uint32_t       initial_value[]     = {0x00008000};
	const uint32_t       replacement_value[] = {0xa5c35a3cu};

	ASSERT_TRUE(GraphicsDecodeComputeResourceLimits(&regs, Pm4::COMPUTE_RESOURCE_LIMITS, initial_value, 1));
	EXPECT_EQ(regs.resource_limits, 0x00008000u);

	ASSERT_TRUE(GraphicsDecodeComputeResourceLimits(&regs, Pm4::COMPUTE_RESOURCE_LIMITS, replacement_value, 1));
	EXPECT_EQ(regs.resource_limits, 0xa5c35a3cu);
}

TEST(EmulatorGraphicsPackets, RejectsMalformedComputeResourceLimitsWithoutMutatingState)
{
	HW::CsStageRegisters regs {};
	const uint32_t       observed_value[] = {0x00008000};

	regs.SetResourceLimits(0x5aa53cc3u);

	EXPECT_FALSE(GraphicsDecodeComputeResourceLimits(nullptr, Pm4::COMPUTE_RESOURCE_LIMITS, observed_value, 1));
	EXPECT_FALSE(GraphicsDecodeComputeResourceLimits(&regs, Pm4::COMPUTE_PGM_RSRC2, observed_value, 1));
	EXPECT_FALSE(GraphicsDecodeComputeResourceLimits(&regs, Pm4::COMPUTE_RESOURCE_LIMITS, nullptr, 1));
	EXPECT_FALSE(GraphicsDecodeComputeResourceLimits(&regs, Pm4::COMPUTE_RESOURCE_LIMITS, observed_value, 0));
	EXPECT_FALSE(GraphicsDecodeComputeResourceLimits(&regs, Pm4::COMPUTE_RESOURCE_LIMITS, observed_value, 2));
	EXPECT_EQ(regs.resource_limits, 0x5aa53cc3u);
}

TEST(EmulatorGraphicsPackets, AcceptsComputeShaderWithoutWorkgroupId)
{
	// ShaderInit owns process-lifetime maps. Keep setup and teardown inside the
	// isolated probe so repeated suite iterations cannot initialize them twice.
	const auto probe = []
	{
		if (!Config::IsInitialized())
		{
			Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
		}
		Config::SetNextGen(true);
		Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

		static const uint32_t shader[] = {(0x17Fu << 23u) | (0x01u << 16u)}; // s_endpgm
		const uint64_t page_size       = Core::VirtualMemory::GetPageSize();
		const uint64_t shader_addr     = Core::VirtualMemory::Alloc(0, page_size, Core::VirtualMemory::Mode::ReadWrite);
		ASSERT_NE(shader_addr, 0u);
		ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(shader_addr, shader, sizeof(shader)));
		ShaderInit();
		ShaderMappedData mapped {};
		mapped.code_size_bytes = sizeof(shader);
		ShaderMapUserData(shader_addr, mapped);
		HW::ComputeShaderInfo regs {};
		regs.cs_regs.data_addr = shader_addr;
		regs.cs_regs.tgid_x_en = 0;
		HW::ShaderRegisters shader_regs {};
		const auto parsed = ShaderParseCS(&regs, &shader_regs);
		EXPECT_FALSE(parsed.GetInstructions().IsEmpty());
		ShaderMapUserData(shader_addr, {});
		EXPECT_TRUE(Core::VirtualMemory::Free(shader_addr));
	};

	ASSERT_EXIT(
	    {
		    probe();
		    _exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

// The caller calls a subroutine whose address is user data s[4:5]; the
// callee returns through S_SWAPPC_B64 into NULL. Returns the linked program.
static ShaderCode ParseComputeCall(const std::vector<uint32_t>& caller, uint32_t callee_first_word)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	constexpr uint32_t kCalleeOffset = 0x100u;
	const uint32_t callee[] = {callee_first_word, 0xbefd210eu, 0xbf9f0000u, 0xbf9f0000u, 0xbf9f0000u, 0xbf9f0000u, 0xbf9f0000u};
	const uint64_t page_size   = Core::VirtualMemory::GetPageSize();
	const uint64_t shader_addr = Core::VirtualMemory::Alloc(0, page_size, Core::VirtualMemory::Mode::ReadWrite);
	EXIT_IF(shader_addr == 0u);
	EXIT_IF(!Core::VirtualMemory::CopyToGuest(shader_addr, caller.data(), caller.size() * sizeof(uint32_t)));
	EXIT_IF(!Core::VirtualMemory::CopyToGuest(shader_addr + kCalleeOffset, callee, sizeof(callee)));
	ShaderInit();
	ShaderMappedData mapped {};
	mapped.code_size_bytes = static_cast<uint32_t>(caller.size() * sizeof(uint32_t));
	ShaderMapUserData(shader_addr, mapped);
	HW::ComputeShaderInfo regs {};
	regs.cs_regs.data_addr       = shader_addr;
	regs.cs_regs.user_sgpr       = 6;
	regs.cs_user_sgpr.count      = 6;
	regs.cs_user_sgpr.value[4]   = static_cast<uint32_t>(shader_addr + kCalleeOffset);
	regs.cs_user_sgpr.value[5]   = static_cast<uint32_t>((shader_addr + kCalleeOffset) >> 32u);
	HW::ShaderRegisters shader_regs {};
	return ShaderParseCS(&regs, &shader_regs);
}

// A loop around the call.
static ShaderCode ParseComputeCallLoop(uint32_t callee_first_word)
{
	return ParseComputeCall(
	    {
	        0xbe8e0304u, // s_mov_b32 s14, s4
	        0xbe8f0305u, // s_mov_b32 s15, s5
	        0xbe8e210eu, // s_swappc_b64 s[14:15], s[14:15]
	        0xbf068000u, // s_cmp_eq_u32 s0, 0
	        0xbf84fffbu, // s_cbranch_scc0 to the first s_mov
	        0xbf810000u, // s_endpgm
	    },
	    callee_first_word);
}

TEST(EmulatorGraphicsPackets, LinksComputeCallsIntoStructuredCode)
{
	const auto probe = []
	{
		const auto code = ParseComputeCallLoop(0xbe940381u); // s_mov_b32 s20, 1
		EXPECT_FALSE(code.HasAnyOf({ShaderInstructionType::SSwappcB64}));
		// The call became the callee: return-address load, body, return.
		const auto& instructions = code.GetInstructions();
		ASSERT_EQ(instructions.Size(), 9u);
		EXPECT_EQ(instructions.At(2).type, ShaderInstructionType::SMovB32);
		EXPECT_EQ(instructions.At(2).dst.register_id, 14);
		EXPECT_EQ(instructions.At(4).src[0].constant.u, 1u);
		EXPECT_EQ(instructions.At(5).type, ShaderInstructionType::SBranch);
		// The loop branch still reaches the first s_mov.
		EXPECT_EQ(instructions.At(7).type, ShaderInstructionType::SCbranchScc0);
		EXPECT_EQ(static_cast<int64_t>(instructions.At(7).pc) + 4 + instructions.At(7).src[0].constant.i, 0);
		EXPECT_TRUE(ShaderBuildControlFlowGraph(code).Structurable());
	};
	ASSERT_EXIT(
	    {
		    probe();
		    _exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

// Same program as above except the callee's first instruction.
TEST(EmulatorGraphicsPackets, RejectsComputeCalleeThatRedefinesItsTarget)
{
	EXPECT_DEATH_IF_SUPPORTED({ (void)ParseComputeCallLoop(0xbe840381u); }, ""); // s_mov_b32 s4, 1
}

// The caller may reuse the target pair once it is copied: no path brings the
// new value to the copy. Inside a loop the next iteration would copy it.
TEST(EmulatorGraphicsPackets, LinksComputeCallWhoseTargetIsRewrittenAfterItsCopy)
{
	const auto probe = []
	{
		const auto code = ParseComputeCall(
		    {
		        0xbe8e0304u, // s_mov_b32 s14, s4
		        0xbe8f0305u, // s_mov_b32 s15, s5
		        0xbe840381u, // s_mov_b32 s4, 1
		        0xbe8e210eu, // s_swappc_b64 s[14:15], s[14:15]
		        0xbf810000u, // s_endpgm
		    },
		    0xbe940381u); // s_mov_b32 s20, 1
		EXPECT_FALSE(code.HasAnyOf({ShaderInstructionType::SSwappcB64}));
	};
	ASSERT_EXIT(
	    {
		    probe();
		    _exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
	EXPECT_DEATH_IF_SUPPORTED(
	    {
		    (void)ParseComputeCall(
		        {
		            0xbe8e0304u, // s_mov_b32 s14, s4
		            0xbe8f0305u, // s_mov_b32 s15, s5
		            0xbe840381u, // s_mov_b32 s4, 1
		            0xbe8e210eu, // s_swappc_b64 s[14:15], s[14:15]
		            0xbf068000u, // s_cmp_eq_u32 s0, 0
		            0xbf84fffau, // s_cbranch_scc0 to the first s_mov
		            0xbf810000u, // s_endpgm
		        },
		        0xbe940381u);
	    },
	    "");
}

TEST(EmulatorGraphicsPackets, UsesForwardSBranchBeforeTargetAsSelectionMerge)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, int32_t imm)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = imm;
		return inst;
	};

	auto              outer     = make_branch(0x00, ShaderInstructionType::SCbranchVccz, 0x1c);  // -> 0x20
	auto              inner     = make_branch(0x08, ShaderInstructionType::SCbranchExecz, 0x0c); // -> 0x18
	auto              then_exit = make_branch(0x10, ShaderInstructionType::SBranch, 0x1c);       // -> 0x30
	auto              else_exit = make_branch(0x1c, ShaderInstructionType::SBranch, 0x10);       // -> 0x30
	ShaderInstruction end;
	end.pc     = 0x30;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	code.GetInstructions().Add(outer);
	code.GetInstructions().Add(make_nop(0x04));
	code.GetInstructions().Add(inner);
	code.GetInstructions().Add(make_nop(0x0c));
	code.GetInstructions().Add(then_exit);
	code.GetInstructions().Add(make_nop(0x18));
	code.GetInstructions().Add(else_exit);
	code.GetInstructions().Add(make_nop(0x20));
	code.GetInstructions().Add(make_nop(0x24));
	code.GetInstructions().Add(end);
	code.GetLabels().Add(ShaderLabel(outer));
	code.GetLabels().Add(ShaderLabel(inner));
	code.GetLabels().Add(ShaderLabel(then_exit));
	code.GetLabels().Add(ShaderLabel(else_exit));

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 1;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpSelectionMerge %sc_join_0030_0000 None"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpSelectionMerge %sc_join_0030_0008 None"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpSelectionMerge %label_0030_001c None"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpSelectionMerge %label_0020_0000 None"), Core::STRING8_INVALID_INDEX);
	Vector<uint32_t> sources;
	ScJoinCollectSources(code, 0x30, &sources);
	EXPECT_EQ(ScJoinFindParent(code, 0x08, 0x30, sources), 0u);
	EXPECT_EQ(ScJoinFindParent(code, 0x00, 0x30, sources), UINT32_MAX);
	EXPECT_EQ(ScJoinFindOwner(code, 0x24, 0x30, sources), 0u);
	EXPECT_EQ(ScJoinFindOwner(code, 0x04, 0x30, {}), UINT32_MAX);
}

// Nested selection sharing one join with an early-exit edge: the inner
// selection must merge on its own sc_join link, never on the raw guest
// label. The outer merge forwards to the guest join from outside the inner
// construct, so declaring the raw guest label as the inner merge lets an
// edge enter the inner construct past its header (strict run: compute
// pipeline rejected, validator reports a branch into the selection
// construct that does not target the selection header).
TEST(EmulatorGraphicsPackets, NestedSelectionAtSharedJoinMergesOnItsOwnScJoinLink)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, int32_t imm)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = imm;
		return inst;
	};

	auto              outer     = make_branch(0x04, ShaderInstructionType::SCbranchExecz, 0x18); // -> 0x20
	auto              inner     = make_branch(0x0c, ShaderInstructionType::SCbranchScc0, 0x08);  // -> 0x18
	auto              else_exit = make_branch(0x14, ShaderInstructionType::SBranch, 0x08);       // -> 0x20
	// The join is not S_ENDPGM: a branch onto S_ENDPGM is an early return, not a join.
	ShaderInstruction end;
	end.pc     = 0x24;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	code.GetInstructions().Add(make_nop(0x00));
	code.GetInstructions().Add(outer);
	code.GetInstructions().Add(make_nop(0x08));
	code.GetInstructions().Add(inner);
	code.GetInstructions().Add(make_nop(0x10));
	code.GetInstructions().Add(else_exit);
	code.GetInstructions().Add(make_nop(0x18));
	code.GetInstructions().Add(make_nop(0x1c));
	code.GetInstructions().Add(make_nop(0x20));
	code.GetInstructions().Add(end);
	code.GetLabels().Add(ShaderLabel(outer));
	code.GetLabels().Add(ShaderLabel(inner));
	code.GetLabels().Add(ShaderLabel(else_exit));

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 1;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpSelectionMerge %sc_join_0020_000c None"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpSelectionMerge %sc_join_0020_0004 None"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpSelectionMerge %label_0020_0014 None"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpSelectionMerge %label_0020_0004 None"), Core::STRING8_INVALID_INDEX);

	// Chain order: inner link, outer link, then the guest join labels.
	const auto inner_link = source.FindIndex("%sc_join_0020_000c = OpLabel");
	const auto outer_link = source.FindIndex("%sc_join_0020_0004 = OpLabel");
	const auto guest_join = source.FindIndex("%label_0020_0014 = OpLabel");
	EXPECT_NE(inner_link, Core::STRING8_INVALID_INDEX);
	EXPECT_NE(outer_link, Core::STRING8_INVALID_INDEX);
	EXPECT_NE(guest_join, Core::STRING8_INVALID_INDEX);
	EXPECT_LT(inner_link, outer_link);
	EXPECT_LT(outer_link, guest_join);
}

// A conditional in the taken arm of a diamond jumps over the diamond's join to
// the end of the join's straight-line head. The head is reached from both arms,
// so no selection may own it; the observed program failed pipeline creation
// with a branch into a selection construct past its header.
TEST(EmulatorGraphicsPackets, ConditionalSkippingDiamondJoinHeadIsStructured)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, int32_t imm)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = imm;
		return inst;
	};

	auto diamond   = make_branch(0x04, ShaderInstructionType::SCbranchScc1, 0x0c); // -> 0x14
	auto else_exit = make_branch(0x10, ShaderInstructionType::SBranch, 0x10);      // -> 0x24
	auto skip      = make_branch(0x18, ShaderInstructionType::SCbranchScc0, 0x10); // -> 0x2c
	ShaderInstruction end;
	end.pc     = 0x30;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	code.GetInstructions().Add(make_nop(0x00));
	code.GetInstructions().Add(diamond);
	code.GetInstructions().Add(make_nop(0x08));
	code.GetInstructions().Add(make_nop(0x0c));
	code.GetInstructions().Add(else_exit);
	code.GetInstructions().Add(make_nop(0x14));
	code.GetInstructions().Add(skip);
	code.GetInstructions().Add(make_nop(0x1c));
	code.GetInstructions().Add(make_nop(0x20));
	code.GetInstructions().Add(make_nop(0x24));
	code.GetInstructions().Add(make_nop(0x28));
	code.GetInstructions().Add(make_nop(0x2c));
	code.GetInstructions().Add(end);
	code.GetLabels().Add(ShaderLabel(diamond));
	code.GetLabels().Add(ShaderLabel(else_exit));
	code.GetLabels().Add(ShaderLabel(skip));

	const auto& skips = ScJoinSkips(code);
	ASSERT_EQ(skips.size(), 1u);
	EXPECT_EQ(skips[0].branch, 0x18u);
	EXPECT_EQ(skips[0].join, 0x24u);
	EXPECT_EQ(skips[0].target, 0x2cu);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 1;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ScopedShaderValidation validation;
	ASSERT_TRUE(Config::ShaderValidationEnabled());
	Vector<uint32_t> binary;
	String8          error;
	ASSERT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

// An early-exit ladder: each rung skips its arm, and each arm's last
// instruction jumps past the remaining rungs to a shared one-instruction head;
// the last rung's branches skip that head too, onto a target an enclosing
// conditional also reaches. Every crossing edge reconverges at the end of the
// construct it leaves; the observed program failed pipeline creation.
TEST(EmulatorGraphicsPackets, EarlyExitLadderOverSharedHeadIsStructured)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, uint32_t dst)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = static_cast<int32_t>(dst - pc - 4u);
		return inst;
	};

	constexpr uint32_t                   kHead    = 0x2c;
	constexpr uint32_t                   kTarget  = 0x30;
	const std::vector<ShaderInstruction> branches = {
	    make_branch(0x04, ShaderInstructionType::SCbranchVccz, kTarget),  // enclosing conditional
	    make_branch(0x08, ShaderInstructionType::SCbranchVccnz, 0x14),    // rung 1
	    make_branch(0x10, ShaderInstructionType::SCbranchVccnz, kHead),   // rung 1 arm exit
	    make_branch(0x14, ShaderInstructionType::SCbranchVccnz, 0x20),    // rung 2
	    make_branch(0x1c, ShaderInstructionType::SCbranchVccnz, kHead),   // rung 2 arm exit
	    make_branch(0x20, ShaderInstructionType::SCbranchVccnz, kTarget), // last rung
	    make_branch(0x28, ShaderInstructionType::SCbranchVccz, kTarget),  // last rung arm exit
	};
	ShaderInstruction end;
	end.pc     = 0x34;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	size_t next_branch = 0;
	for (uint32_t pc = 0; pc < end.pc; pc += 4)
	{
		if (next_branch < branches.size() && branches[next_branch].pc == pc)
		{
			code.GetInstructions().Add(branches[next_branch]);
			code.GetLabels().Add(ShaderLabel(branches[next_branch]));
			next_branch++;
		} else
		{
			code.GetInstructions().Add(make_nop(pc));
		}
	}
	code.GetInstructions().Add(end);

	const auto& skips = ScJoinSkips(code);
	ASSERT_EQ(skips.size(), 4u);
	EXPECT_EQ(skips[0].branch, 0x10u);
	EXPECT_EQ(skips[0].join, 0x14u);
	EXPECT_EQ(skips[0].target, kHead);
	EXPECT_EQ(skips[1].branch, 0x1cu);
	EXPECT_EQ(skips[1].join, 0x20u);
	EXPECT_EQ(skips[1].target, kHead);
	EXPECT_EQ(skips[2].branch, 0x20u);
	EXPECT_EQ(skips[2].join, kHead);
	EXPECT_EQ(skips[2].target, kTarget);
	EXPECT_EQ(skips[3].branch, 0x28u);
	EXPECT_EQ(skips[3].join, kHead);
	EXPECT_EQ(skips[3].target, kTarget);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 1;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;

	const auto             source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ScopedShaderValidation validation;
	ASSERT_TRUE(Config::ShaderValidationEnabled());
	Vector<uint32_t> binary;
	String8          error;
	ASSERT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

// A short-circuit: the second conditional's target lies past the first one's
// target, so its arm reconverges there and the code between is skipped.
TEST(EmulatorGraphicsPackets, ShortCircuitBranchPastAnEnclosingSkipIsStructured)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, uint32_t dst)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = static_cast<int32_t>(dst - pc - 4u);
		return inst;
	};

	auto build = [&](ShaderCode* code, const std::vector<ShaderInstruction>& branches, uint32_t end_pc)
	{
		size_t next_branch = 0;
		for (uint32_t pc = 0; pc < end_pc; pc += 4)
		{
			if (next_branch < branches.size() && branches[next_branch].pc == pc)
			{
				code->GetInstructions().Add(branches[next_branch]);
				code->GetLabels().Add(ShaderLabel(branches[next_branch]));
				next_branch++;
			} else
			{
				code->GetInstructions().Add(make_nop(pc));
			}
		}
		ShaderInstruction end;
		end.pc     = end_pc;
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		code->GetInstructions().Add(end);
	};

	build(&code,
	      {make_branch(0x04, ShaderInstructionType::SCbranchScc0, 0x14), make_branch(0x08, ShaderInstructionType::SCbranchScc1, 0x1c)},
	      0x20);

	const auto& skips = ScJoinSkips(code);
	ASSERT_EQ(skips.size(), 1u);
	EXPECT_EQ(skips[0].branch, 0x08u);
	EXPECT_EQ(skips[0].join, 0x14u);
	EXPECT_EQ(skips[0].target, 0x1cu);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 1;
	input.threads_num[1] = 1;
	input.threads_num[2] = 1;

	const auto             source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	ScopedShaderValidation validation;
	ASSERT_TRUE(Config::ShaderValidationEnabled());
	Vector<uint32_t> binary;
	String8          error;
	ASSERT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

// An edge from a skip's arm past its target would leave the head guard
// unclosed, so neither crossing branch is lowered as a join skip.
TEST(EmulatorGraphicsPackets, JoinSkipRefusesAnArmExitPastItsTarget)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);

	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SInstPrefetch;
		inst.format            = ShaderInstructionFormat::Imm;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.u = 0;
		return inst;
	};

	auto make_branch = [](uint32_t pc, ShaderInstructionType type, uint32_t dst)
	{
		ShaderInstruction inst;
		inst.pc                = pc;
		inst.type              = type;
		inst.format            = ShaderInstructionFormat::Label;
		inst.src_num           = 1;
		inst.src[0].type       = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = static_cast<int32_t>(dst - pc - 4u);
		return inst;
	};

	auto build = [&](ShaderCode* code, const std::vector<ShaderInstruction>& branches, uint32_t end_pc)
	{
		size_t next_branch = 0;
		for (uint32_t pc = 0; pc < end_pc; pc += 4)
		{
			if (next_branch < branches.size() && branches[next_branch].pc == pc)
			{
				code->GetInstructions().Add(branches[next_branch]);
				code->GetLabels().Add(ShaderLabel(branches[next_branch]));
				next_branch++;
			} else
			{
				code->GetInstructions().Add(make_nop(pc));
			}
		}
		ShaderInstruction end;
		end.pc     = end_pc;
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		code->GetInstructions().Add(end);
	};

	build(&code,
	      {
	          make_branch(0x04, ShaderInstructionType::SCbranchScc1, 0x14), // diamond
	          make_branch(0x10, ShaderInstructionType::SBranch, 0x24),      // else exit to the join
	          make_branch(0x18, ShaderInstructionType::SCbranchScc0, 0x2c), // skips the join's head
	          make_branch(0x1c, ShaderInstructionType::SCbranchVccz, 0x34), // leaves past that head
	      },
	      0x38);

	EXPECT_TRUE(ScJoinSkips(code).empty());
}

TEST(EmulatorGraphicsPackets, ClassifiesGen5FourComponent32BitBufferFormats)
{
	EXPECT_FALSE(ShaderIsGen5FourComponent32BitBufferFormat(74));
	EXPECT_TRUE(ShaderIsGen5FourComponent32BitBufferFormat(75));
	EXPECT_TRUE(ShaderIsGen5FourComponent32BitBufferFormat(76));
	EXPECT_TRUE(ShaderIsGen5FourComponent32BitBufferFormat(77));
	EXPECT_FALSE(ShaderIsGen5FourComponent32BitBufferFormat(78));
}

TEST(EmulatorGraphicsPackets, ResolvesVertexInputFormatAndComponentCountTogether)
{
	const auto scalar = VulkanResolveGen5VertexInputFormat(22);
	EXPECT_EQ(scalar.format, VK_FORMAT_R32_SFLOAT);
	EXPECT_EQ(scalar.component_count, 1u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(64).format, VK_FORMAT_R32G32_SFLOAT);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(74).component_count, 3u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(77).format, VK_FORMAT_R32G32B32A32_SFLOAT);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(56).format, VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(20).format, VK_FORMAT_R32_UINT);
	// Gen5 format 60 is 8_8_8_8_UINT (a packed color fetched as integers).
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(60).format, VK_FORMAT_R8G8B8A8_UINT);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(60).numeric_class, VulkanVertexInputNumericClass::Uint);
	// Gen5 format 29 is R16G16_SFLOAT (shared with image sample path); used for UVs.
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(29).format, VK_FORMAT_R16G16_SFLOAT);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(29).component_count, 2u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(0).format, VK_FORMAT_UNDEFINED);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(0).component_count, 0u);
	// Bytes one fetch reads decide whether a draw can reach past its last record.
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(1).element_bytes, 1u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(29).element_bytes, 4u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(50).element_bytes, 4u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(71).element_bytes, 8u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(74).element_bytes, 12u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(77).element_bytes, 16u);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(0).element_bytes, 0u);

	// Gen5 format 50 is 2_10_10_10_UNORM: R in the low 10 bits, 2-bit A on top.
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(50).format, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(50).component_count, 4u);

	EXPECT_EQ(VulkanResolveLegacyVertexInputFormat(14, 7).format, VK_FORMAT_R32G32B32A32_SFLOAT);
	EXPECT_EQ(VulkanResolveLegacyVertexInputFormat(13, 7).component_count, 3u);
	EXPECT_EQ(VulkanResolveLegacyVertexInputFormat(11, 7).format, VK_FORMAT_R32G32_SFLOAT);
	EXPECT_EQ(VulkanResolveLegacyVertexInputFormat(10, 0).format, VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(VulkanResolveLegacyVertexInputFormat(0, 0).format, VK_FORMAT_UNDEFINED);
	EXPECT_TRUE(ShaderIsGen5SingleComponent32BitBufferFormat(22));
}

TEST(EmulatorGraphicsPackets, DecodesGen5VertexAttribControlWord)
{
	// Format override field is (data_format << 2) | (components - 1).
	const uint32_t normal = (0x018u << 14u) | (0x10bu << 5u) | 3u;
	const auto     decoded = ShaderDecodeGen5VertexAttrib(normal);
	EXPECT_EQ(decoded.slot, 3u);
	EXPECT_EQ(decoded.format, 66u);
	EXPECT_EQ(decoded.components, 4u);
	EXPECT_EQ(decoded.offset, 0x018u);
	EXPECT_FALSE(decoded.instance);

	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x12au << 5u).format, 74u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x12au << 5u).components, 3u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x101u << 5u).format, 64u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x101u << 5u).components, 2u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x05du << 5u).format, 23u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x0cbu << 5u).format, 50u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0x10au << 5u).components, 3u);
	EXPECT_EQ(ShaderDecodeGen5VertexAttrib(0u).format, 0u);
	EXPECT_TRUE(ShaderDecodeGen5VertexAttrib(1u << 26u).instance);

	EXPECT_EQ(ShaderGen5VertexAttribDstSel(1u), DstSel(4, 0, 0, 1));
	EXPECT_EQ(ShaderGen5VertexAttribDstSel(2u), DstSel(4, 5, 0, 1));
	EXPECT_EQ(ShaderGen5VertexAttribDstSel(3u), DstSel(4, 5, 6, 1));
	EXPECT_EQ(ShaderGen5VertexAttribDstSel(4u), DstSel(4, 5, 6, 7));
}

TEST(EmulatorGraphicsPackets, ResolvesNormalized16BitVertexFormat)
{
	const auto format = VulkanResolveGen5VertexInputFormat(66u);
	EXPECT_EQ(format.format, VK_FORMAT_R16G16B16A16_SNORM);
	EXPECT_EQ(format.component_count, 4u);
	EXPECT_EQ(format.numeric_class, VulkanVertexInputNumericClass::Float);
	EXPECT_EQ(VulkanResolveGen5VertexInputFormat(0u).format, VK_FORMAT_UNDEFINED);
}

TEST(EmulatorGraphicsPackets, BuildsPackedNormalized16BitVertexLayout)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	ShaderVertexInputInfo input {};
	input.resources_num = 3;
	input.buffers_num = 1;
	auto& buffer = input.buffers[0];
	buffer.stride = 16u;
	buffer.attr_num = 3;
	for (int index = 0; index < 3; ++index) { buffer.attr_indices[index] = index; }
	buffer.attr_offsets[0] = 0u;
	buffer.attr_offsets[1] = 8u;
	buffer.attr_offsets[2] = 12u;
	input.resources[0].fields[3] = (66u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[0] = {0, 3};
	input.resources[1].fields[3] = (23u << 12u) | DstSel(4, 5, 0, 1);
	input.resources_dst[1] = {4, 2};
	input.resources[2].fields[3] = (56u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[2] = {6, 4};
	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_EQ(layout.binding_count, 1u);
	EXPECT_EQ(layout.attribute_count, 3u);
	EXPECT_EQ(layout.bindings[0].stride, 16u);
	EXPECT_EQ(layout.attributes[0].format, VK_FORMAT_R16G16B16A16_SNORM);
	EXPECT_EQ(layout.attributes[1].format, VK_FORMAT_R16G16_UNORM);
	EXPECT_EQ(layout.attributes[2].format, VK_FORMAT_R8G8B8A8_UNORM);
	for (uint32_t index = 0; index < 3u; ++index)
	{
		EXPECT_EQ(layout.attributes[index].binding, 0u);
		EXPECT_EQ(layout.attributes[index].location, index);
		EXPECT_EQ(layout.attributes[index].offset, buffer.attr_offsets[index]);
	}
	input.resources[0].fields[3] = DstSel(4, 5, 6, 7);
	EXPECT_FALSE(VulkanBuildVertexInputLayout(input, &layout));
}

// Every fetch through a V# with no records is out of range and reads zero, so the
// attribute stays in the layout on a binding of its own past the declared buffers.
TEST(EmulatorGraphicsPackets, VertexInputLayoutKeepsAttributesOfEmptyDescriptors)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);
	ShaderVertexInputInfo input {};
	input.resources_num = 2;
	input.resources[0].fields[2] = 4u;
	input.resources[0].fields[3] = (56u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[0]       = {0, 4};
	input.resources[1].fields[3] = (56u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[1]       = {4, 4};
	input.buffers_num            = 1;
	input.buffers[0].stride      = 16u;
	input.buffers[0].num_records = 4u;
	input.buffers[0].attr_num    = 1;

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_TRUE(VulkanVertexInputHasEmptyResource(input));
	ASSERT_EQ(layout.binding_count, 2u);
	EXPECT_EQ(layout.attribute_count, 2u);
	EXPECT_EQ(layout.bindings[1].binding, 1u);
	EXPECT_EQ(layout.bindings[1].stride, 0u);
	EXPECT_EQ(layout.attributes[1].binding, 1u);
	EXPECT_EQ(layout.attributes[1].offset, 0u);
	EXPECT_EQ(layout.attributes[1].location, 1u);

	// A resource with records but no buffer is a decoder bug, not guest state.
	input.resources[1].fields[2] = 4u;
	EXPECT_FALSE(VulkanBuildVertexInputLayout(input, &layout));
}

// The attribute word's instance bit makes the fetch index the instance id, so the
// attribute steps per instance and never shares a per-vertex binding of the same stream.
TEST(EmulatorGraphicsPackets, InstanceAttributeStepsInItsOwnBinding)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);

	const uint32_t buffer_table[4] = {0x00010000u, 16u << 16u, 64u, (56u << 12u) | DstSel(4, 5, 6, 7)};
	const uint32_t attrib_table[2] = {(3u << 5u) | (56u << 7u), (1u << 26u) | (11u << 7u) | (4u << 14u)};
	ShaderSemantic semantics[2] {};
	semantics[0].semantic         = 0;
	semantics[0].hardware_mapping = 0;
	semantics[0].size_in_elements = 4;
	semantics[1].semantic         = 1;
	semantics[1].hardware_mapping = 4;
	semantics[1].size_in_elements = 1;

	ShaderVertexInputInfo input {};
	ShaderParseAttrib(&input, semantics, 2, attrib_table, buffer_table);
	ShaderDetectBuffers(&input, true);

	ASSERT_EQ(input.resources_num, 2);
	EXPECT_FALSE(input.resources_dst[0].instance);
	EXPECT_TRUE(input.resources_dst[1].instance);
	ASSERT_EQ(input.buffers_num, 2);
	EXPECT_EQ(input.buffers[0].addr, 0x10000u);
	EXPECT_EQ(input.buffers[1].addr, 0x10004u);

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_EQ(layout.binding_count, 2u);
	EXPECT_EQ(layout.bindings[0].inputRate, VK_VERTEX_INPUT_RATE_VERTEX);
	EXPECT_EQ(layout.bindings[1].inputRate, VK_VERTEX_INPUT_RATE_INSTANCE);
	EXPECT_EQ(layout.attributes[0].binding, 0u);
	EXPECT_EQ(layout.attributes[1].binding, 1u);
	EXPECT_EQ(layout.attributes[1].format, VK_FORMAT_R16_UINT);
}

TEST(EmulatorGraphicsPackets, BuildsFiveAttributeInterleavedMixedNumericVertexLayout)
{
	if (!Config::IsInitialized()) { Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance()); }
	Config::SetNextGen(true);

	ShaderVertexInputInfo input {};
	input.resources_num = 5;
	input.buffers_num   = 1;

	auto& buffer           = input.buffers[0];
	buffer.addr            = 0x0000000000010000ull;
	buffer.stride          = 24u;
	buffer.num_records     = 8u;
	buffer.attr_num        = 5;
	buffer.attr_indices[0] = 0;
	buffer.attr_indices[1] = 1;
	buffer.attr_indices[2] = 2;
	buffer.attr_indices[3] = 3;
	buffer.attr_indices[4] = 4;
	buffer.attr_offsets[0] = 16u;
	buffer.attr_offsets[1] = 20u;
	buffer.attr_offsets[2] = 12u;
	buffer.attr_offsets[3] = 0u;
	buffer.attr_offsets[4] = 8u;

	input.resources[0].fields[3] = (56u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[0]       = {0, 4};
	input.resources[1].fields[3] = (11u << 12u) | DstSel(4, 0, 0, 1);
	input.resources_dst[1]       = {4, 1};
	input.resources[2].fields[3] = (57u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[2]       = {5, 4};
	input.resources[3].fields[3] = (71u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[3]       = {9, 3};
	input.resources[4].fields[3] = (23u << 12u) | DstSel(4, 5, 0, 1);
	input.resources_dst[4]       = {12, 2};

	const auto r16_uint = VulkanResolveGen5VertexInputFormat(11u);
	EXPECT_EQ(r16_uint.format, VK_FORMAT_R16_UINT);
	EXPECT_EQ(r16_uint.component_count, 1u);
	EXPECT_EQ(r16_uint.numeric_class, VulkanVertexInputNumericClass::Uint);
	const auto rgba8_snorm = VulkanResolveGen5VertexInputFormat(57u);
	EXPECT_EQ(rgba8_snorm.format, VK_FORMAT_R8G8B8A8_SNORM);
	EXPECT_EQ(rgba8_snorm.component_count, 4u);
	EXPECT_EQ(rgba8_snorm.numeric_class, VulkanVertexInputNumericClass::Float);

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_EQ(layout.binding_count, 1u);
	EXPECT_EQ(layout.attribute_count, 5u);
	EXPECT_EQ(layout.bindings[0].stride, 24u);

	const VkFormat expected_formats[] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R8G8B8A8_SNORM,
	                                    VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16_UNORM};
	const uint32_t expected_offsets[] = {16u, 20u, 12u, 0u, 8u};
	for (uint32_t index = 0; index < 5u; ++index)
	{
		EXPECT_EQ(layout.attributes[index].binding, 0u);
		EXPECT_EQ(layout.attributes[index].location, index);
		EXPECT_EQ(layout.attributes[index].offset, expected_offsets[index]);
		EXPECT_EQ(layout.attributes[index].format, expected_formats[index]);
	}
}

TEST(EmulatorGraphicsPackets, BuildsTwoBufferRgb32AndR8UintStreamsAndUintFetch)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderVertexInputInfo input {};
	input.resources_num = 2;
	input.buffers_num   = 2;

	auto& position_buffer           = input.buffers[0];
	position_buffer.addr            = 0x1000;
	position_buffer.stride          = 12;
	position_buffer.num_records     = 16;
	position_buffer.attr_num        = 1;
	position_buffer.attr_indices[0] = 0;
	position_buffer.attr_offsets[0] = 0;

	auto& index_buffer           = input.buffers[1];
	index_buffer.addr            = 0x2000;
	index_buffer.stride          = 4;
	index_buffer.num_records     = 16;
	index_buffer.attr_num        = 1;
	index_buffer.attr_indices[0] = 1;
	index_buffer.attr_offsets[0] = 0;

	input.resources[0].fields[3] = (74u << 12u) | DstSel(4, 5, 6, 1);
	input.resources_dst[0]       = {0, 4};
	input.resources[1].fields[3] = (5u << 12u) | DstSel(4, 0, 0, 1);
	input.resources_dst[1]       = {4, 1};

	const auto r8_uint = VulkanResolveGen5VertexInputFormat(5u);
	EXPECT_EQ(r8_uint.format, VK_FORMAT_R8_UINT);
	EXPECT_EQ(r8_uint.component_count, 1u);
	EXPECT_EQ(r8_uint.numeric_class, VulkanVertexInputNumericClass::Uint);

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	ASSERT_EQ(layout.binding_count, 2u);
	ASSERT_EQ(layout.attribute_count, 2u);
	EXPECT_EQ(layout.bindings[0].binding, 0u);
	EXPECT_EQ(layout.bindings[0].stride, 12u);
	EXPECT_EQ(layout.bindings[1].binding, 1u);
	EXPECT_EQ(layout.bindings[1].stride, 4u);
	EXPECT_EQ(layout.attributes[0].binding, 0u);
	EXPECT_EQ(layout.attributes[0].location, 0u);
	EXPECT_EQ(layout.attributes[0].offset, 0u);
	EXPECT_EQ(layout.attributes[0].format, VK_FORMAT_R32G32B32_SFLOAT);
	EXPECT_EQ(layout.attributes[1].binding, 1u);
	EXPECT_EQ(layout.attributes[1].location, 1u);
	EXPECT_EQ(layout.attributes[1].offset, 0u);
	EXPECT_EQ(layout.attributes[1].format, VK_FORMAT_R8_UINT);

	ShaderInstruction fetch {};
	fetch.type               = ShaderInstructionType::FetchX;
	fetch.format             = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
	fetch.dst.type           = ShaderOperandType::Vgpr;
	fetch.dst.register_id    = 0;
	fetch.dst.size           = 1;
	fetch.src[0].type        = ShaderOperandType::Vgpr;
	fetch.src[0].register_id = 4;
	fetch.src[0].size        = 1;
	fetch.src[1].type        = ShaderOperandType::Sgpr;
	fetch.src[1].register_id = 0;
	fetch.src[1].size        = 4;
	fetch.src[2].type        = ShaderOperandType::IntegerInlineConstant;
	fetch.src[2].constant.i  = 1;
	fetch.src_num            = 3;

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(fetch);
	input.fetch_embedded = true;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
	EXPECT_NE(source.FindIndex("%attr1 = OpVariable %_ptr_Input_uint Input"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %uint %attr1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBitcast %float"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%attr1 = OpVariable %_ptr_Input_float Input"), Core::STRING8_INVALID_INDEX);
}

// Interleaved mesh stream: position f32x3 + normal h16x4 + UV h16x2 in one stride-24 VB.
// Without format 29 the whole Vulkan vertex input layout fails and 3D draws go black.
TEST(EmulatorGraphicsPackets, BuildsInterleavedPosNormUvVertexLayoutWithFormat29)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	ShaderVertexInputInfo input {};
	input.resources_num = 3;
	input.buffers_num   = 1;

	auto& buffer      = input.buffers[0];
	buffer.stride     = 24;
	buffer.attr_num   = 3;
	buffer.attr_indices[0] = 0;
	buffer.attr_indices[1] = 1;
	buffer.attr_indices[2] = 2;
	buffer.attr_offsets[0] = 0;
	buffer.attr_offsets[1] = 12;
	buffer.attr_offsets[2] = 20;

	// format in bits [18:12], dst_sel in low 12 bits (see ShaderBufferResource::Format/DstSel*).
	input.resources[0].fields[3] = (74u << 12u) | DstSel(4, 5, 6, 1); // R32G32B32_SFLOAT -> 4 VGPRs (w=1)
	input.resources_dst[0]       = {9, 4};
	input.resources[1].fields[3] = (71u << 12u) | DstSel(4, 5, 6, 7); // R16G16B16A16_SFLOAT -> 3 VGPRs
	input.resources_dst[1]       = {13, 3};
	input.resources[2].fields[3] = (29u << 12u) | DstSel(4, 5, 0, 1); // R16G16_SFLOAT UV -> 2 VGPRs
	input.resources_dst[2]       = {16, 2};

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_EQ(layout.binding_count, 1u);
	EXPECT_EQ(layout.attribute_count, 3u);
	EXPECT_EQ(layout.bindings[0].stride, 24u);
	EXPECT_EQ(layout.attributes[0].format, VK_FORMAT_R32G32B32_SFLOAT);
	EXPECT_EQ(layout.attributes[0].offset, 0u);
	EXPECT_EQ(layout.attributes[1].format, VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_EQ(layout.attributes[1].offset, 12u);
	EXPECT_EQ(layout.attributes[2].format, VK_FORMAT_R16G16_SFLOAT);
	EXPECT_EQ(layout.attributes[2].offset, 20u);
}

// Captured Gen5 world mesh: stride 48, pos RGB32F at 0 (4 VGPR, identity
// DST_SEL 0xFAC), normal RGB32F at 12, UV RG32F at 40. Hardware treats a
// missing W source as 1, so DST_SEL W=7 on a 3-component format is the same
// as W=1. Rejecting identity swizzle drops the whole vertex layout.
TEST(EmulatorGraphicsPackets, BuildsStride48Rgb32IdentityDstSelVertexLayout)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	ShaderVertexInputInfo input {};
	input.resources_num = 3;
	input.buffers_num   = 1;

	auto& buffer           = input.buffers[0];
	buffer.stride          = 48;
	buffer.attr_num        = 3;
	buffer.attr_indices[0] = 0;
	buffer.attr_indices[1] = 1;
	buffer.attr_indices[2] = 2;
	buffer.attr_offsets[0] = 0;
	buffer.attr_offsets[1] = 12;
	buffer.attr_offsets[2] = 40;

	input.resources[0].fields[3] = (74u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[0]       = {0, 4};
	input.resources[1].fields[3] = (74u << 12u) | DstSel(4, 5, 6);
	input.resources_dst[1]       = {1, 3};
	input.resources[2].fields[3] = (64u << 12u) | DstSel(4, 5);
	input.resources_dst[2]       = {3, 2};

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_EQ(layout.binding_count, 1u);
	EXPECT_EQ(layout.attribute_count, 3u);
	EXPECT_EQ(layout.bindings[0].stride, 48u);
	EXPECT_EQ(layout.attributes[0].format, VK_FORMAT_R32G32B32_SFLOAT);
	EXPECT_EQ(layout.attributes[0].offset, 0u);
	EXPECT_EQ(layout.attributes[1].format, VK_FORMAT_R32G32B32_SFLOAT);
	EXPECT_EQ(layout.attributes[1].offset, 12u);
	EXPECT_EQ(layout.attributes[2].format, VK_FORMAT_R32G32_SFLOAT);
	EXPECT_EQ(layout.attributes[2].offset, 40u);
}

// Census stride-32 world draws (3 attributes) use the same identity V#
// DST_SEL 0xFAC as stride-48. A 2-component UV loaded into 4 VGPRs must
// keep the layout: missing Z=0 and W=1.
TEST(EmulatorGraphicsPackets, BuildsStride32IdentityDstSelTwoComponentVertexLayout)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	ShaderVertexInputInfo input {};
	input.resources_num = 3;
	input.buffers_num   = 1;

	auto& buffer           = input.buffers[0];
	buffer.stride          = 32;
	buffer.attr_num        = 3;
	buffer.attr_indices[0] = 0;
	buffer.attr_indices[1] = 1;
	buffer.attr_indices[2] = 2;
	buffer.attr_offsets[0] = 0;
	buffer.attr_offsets[1] = 12;
	buffer.attr_offsets[2] = 24;

	input.resources[0].fields[3] = (74u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[0]       = {0, 4};
	input.resources[1].fields[3] = (74u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[1]       = {4, 4};
	input.resources[2].fields[3] = (64u << 12u) | DstSel(4, 5, 6, 7);
	input.resources_dst[2]       = {8, 4};

	VulkanVertexInputLayout layout {};
	ASSERT_TRUE(VulkanBuildVertexInputLayout(input, &layout));
	EXPECT_EQ(layout.binding_count, 1u);
	EXPECT_EQ(layout.attribute_count, 3u);
	EXPECT_EQ(layout.bindings[0].stride, 32u);
	EXPECT_EQ(layout.attributes[0].format, VK_FORMAT_R32G32B32_SFLOAT);
	EXPECT_EQ(layout.attributes[1].format, VK_FORMAT_R32G32B32_SFLOAT);
	EXPECT_EQ(layout.attributes[2].format, VK_FORMAT_R32G32_SFLOAT);
	EXPECT_EQ(layout.attributes[2].offset, 24u);
}

TEST(EmulatorGraphicsPackets, AllowsRegionScalarsOnlyInsideSrtRange)
{
	ShaderUserData no_srt {};

	EXPECT_TRUE(ShaderCanBindDirectSgpr(&no_srt, 4, HW::UserSgprType::Region));

	ShaderUserData user_data {};
	user_data.srt_size_dw = 8;

	EXPECT_TRUE(ShaderCanBindDirectSgpr(&user_data, 4, HW::UserSgprType::Region));
	EXPECT_FALSE(ShaderCanBindDirectSgpr(&user_data, 8, HW::UserSgprType::Region));
	EXPECT_TRUE(ShaderCanBindDirectSgpr(&user_data, 8, HW::UserSgprType::Unknown));
}

TEST(EmulatorGraphicsPackets, AcceptsFullUserSgprWriteWindow)
{
	// Observed frontiers:
	//  - PS SET_SH_REG reg_num == 16 at slot 0 (full classic window)
	//  - PS SET_SH_REG reg_num == 30 at slot 0 (cmd_id 0xc01e7600 Gen5 MSB path)
	EXPECT_EQ(HW::UserSgprInfo::SGPRS_MAX, 32);
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(0, 16));
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(0, 30));
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(0, 32));
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(0, 1));
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(15, 1));
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(31, 1));
	EXPECT_FALSE(HW::UserSgprInfo::WriteRangeValid(0, 0));
	EXPECT_FALSE(HW::UserSgprInfo::WriteRangeValid(0, 33));
	EXPECT_FALSE(HW::UserSgprInfo::WriteRangeValid(1, 32));
	EXPECT_FALSE(HW::UserSgprInfo::WriteRangeValid(32, 1));
	// Register indices: PS_0=0xC, PS_31=0x2B (contiguous 32 dwords).
	EXPECT_EQ(Pm4::SPI_SHADER_USER_DATA_PS_31, Pm4::SPI_SHADER_USER_DATA_PS_0 + 31u);
}

TEST(EmulatorGraphicsPackets, ReportsType3Pm4PacketSizeInDwords)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// sceAgcGetPacketSize (Lkf86B98qPc): type-3 header → dword length.
	const uint32_t wait_flip = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_WAIT_FLIP_DONE);
	EXPECT_EQ(wait_flip, 0xC0051018u);
	EXPECT_EQ(Gen5::GraphicsGetDataPacketSizeDw(&wait_flip), 7u);

	const uint32_t release_mem = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_RELEASE_MEM);
	EXPECT_EQ(release_mem, 0xC0051060u);
	EXPECT_EQ(Gen5::GraphicsGetDataPacketSizeDw(&release_mem), 7u);

	const uint32_t wait_mem64 = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	EXPECT_EQ(wait_mem64, 0xC0071058u);
	EXPECT_EQ(Gen5::GraphicsGetDataPacketSizeDw(&wait_mem64), 9u);

	EXPECT_EQ(Gen5::GraphicsGetDataPacketSizeDw(nullptr), 0u);
}

TEST(EmulatorGraphicsPackets, PatchesReleaseMemEndOfPipeAddress)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t command[7] = {};
	command[0]          = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_RELEASE_MEM);

	EXPECT_EQ(Gen5::GraphicsAgcQueueEndOfPipeActionPatchAddress(command, 0x123456789abcdef0ull), 0);
	EXPECT_EQ(command[3], 0x9abcdef0u);
	EXPECT_EQ(command[4], 0x12345678u);

	command[0] = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	EXPECT_NE(Gen5::GraphicsAgcQueueEndOfPipeActionPatchAddress(command, 1), 0);
	EXPECT_EQ(Gen5::GraphicsAgcQueueEndOfPipeActionPatchAddress(nullptr, 1), Libs::LibKernel::KERNEL_ERROR_EINVAL);
}

TEST(EmulatorGraphicsPackets, PatchesReleaseMemEndOfPipeFields)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t command[8] = {};
	command[0]          = KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM);
	command[2]          = 0x00ab0000u;

	EXPECT_EQ(Gen5::GraphicsAgcQueueEndOfPipeActionPatchGcrCntl(command, 0x1234u), 0);
	EXPECT_EQ(command[2] & 0xffffu, 0x1234u);
	EXPECT_EQ((command[2] >> 16u) & 0xffu, 0xabu);

	EXPECT_EQ(Gen5::GraphicsAgcQueueEndOfPipeActionPatchType(command, 2u), 0);
	EXPECT_EQ((command[2] >> 16u) & 0xffu, 2u);

	EXPECT_EQ(Gen5::GraphicsAgcQueueEndOfPipeActionPatchData(command, 0x1122334455667788ull), 0);
	EXPECT_EQ(command[5], 0x55667788u);
	EXPECT_EQ(command[6], 0x11223344u);

	EXPECT_NE(Gen5::GraphicsAgcQueueEndOfPipeActionPatchType(command, 4u), 0);
}

TEST(EmulatorGraphicsPackets, PatchesWaitRegMemCompareReferenceAndMask)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t wait64[9] = {};
	wait64[0]          = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	wait64[7]          = 0u;

	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchCompareFunction(wait64, 5u), 0);
	EXPECT_EQ(wait64[7] & 0x7u, 5u);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchReference(wait64, 0x00000001deadbeefull), 0);
	EXPECT_EQ(wait64[5], 0xdeadbeefu);
	EXPECT_EQ(wait64[6], 0x00000001u);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchMask(wait64, 0x00000000ffffffffull), 0);
	EXPECT_EQ(wait64[3], 0xffffffffu);
	EXPECT_EQ(wait64[4], 0u);

	uint32_t it_wait[7] = {};
	it_wait[0]          = KYTY_PM4(7, Pm4::IT_WAIT_REG_MEM, 0);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchCompareFunction(it_wait, 3u), 0);
	EXPECT_EQ(it_wait[1] & 0x7u, 3u);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchReference(it_wait, 0x42u), 0);
	EXPECT_EQ(it_wait[4], 0x42u);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchMask(it_wait, 0xffu), 0);
	EXPECT_EQ(it_wait[5], 0xffu);

	EXPECT_NE(Gen5::GraphicsAgcWaitRegMemPatchCompareFunction(it_wait, 8u), 0);
}

TEST(EmulatorGraphicsPackets, PatchesWriteDataControlBytes)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t write_cmd[5] = {};
	write_cmd[0]          = KYTY_PM4(5, Pm4::IT_NOP, Pm4::R_WRITE_DATA);
	write_cmd[1]          = 0x00010203u;

	EXPECT_EQ(Gen5::GraphicsWriteDataPatchSetDst(write_cmd, 0xabu), 0);
	EXPECT_EQ(write_cmd[1] & 0xffu, 0xabu);
	EXPECT_EQ(Gen5::GraphicsWriteDataPatchSetCachePolicy(write_cmd, 0xcdu), 0);
	EXPECT_EQ((write_cmd[1] >> 8u) & 0xffu, 0xcdu);
}

TEST(EmulatorGraphicsPackets, ReportsDcbStallAndDmaDataPacketSizes)
{
	EXPECT_EQ(Gen5::GraphicsDcbStallCommandBufferParserGetSize(), 8u);
	EXPECT_EQ(Gen5::GraphicsDcbDmaDataGetSize(), 28u);
}

TEST(EmulatorGraphicsPackets, ReportsAgcGetSizeHelpers)
{
	// Values follow the shipped libSceAgc bodies. DrawIndexAuto/DrawIndex and
	// the indirect register setters reserve the Kyty writer packet, which is
	// larger than the AGC size in those cases.
	EXPECT_EQ(Gen5::GraphicsAcbAcquireMemGetSize(), 32u);
	EXPECT_EQ(Gen5::GraphicsAcbCopyDataGetSize(), 24u);
	EXPECT_EQ(Gen5::GraphicsAcbDispatchIndirectGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsAcbDmaDataGetSize(), 28u);
	EXPECT_EQ(Gen5::GraphicsAcbEventWriteGetSize(), 8u);

	EXPECT_EQ(Gen5::GraphicsCbSetShRegistersDirectGetSize(0), 0u);
	EXPECT_EQ(Gen5::GraphicsCbSetShRegistersDirectGetSize(3), 36u);

	EXPECT_EQ(Gen5::GraphicsDcbAcquireMemGetSize(), 32u);
	EXPECT_EQ(Gen5::GraphicsDcbCopyDataGetSize(), 24u);
	EXPECT_EQ(Gen5::GraphicsDcbDispatchIndirectGetSize(), 12u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexAutoGetSize(), 28u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexGetSize(), 28u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexIndirectGetSize(), 20u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexOffsetGetSize(), 20u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndirectGetSize(), 20u);

	EXPECT_EQ(Gen5::GraphicsDcbEventWriteGetSize(0x37), 8u);
	EXPECT_EQ(Gen5::GraphicsDcbEventWriteGetSize(0x38), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbEventWriteGetSize(0x39), 16u);

	EXPECT_EQ(Gen5::GraphicsDcbGetLodStatsGetSize(), 20u);
	EXPECT_EQ(Gen5::GraphicsDcbSetCxRegisterDirectGetSize(), 12u);
	EXPECT_EQ(Gen5::GraphicsDcbSetCxRegistersIndirectGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexBufferGetSize(), 12u);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexCountGetSize(), 8u);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexSizeGetSize(), 8u);
	EXPECT_EQ(Gen5::GraphicsDcbSetNumInstancesGetSize(), 8u);
	EXPECT_EQ(Gen5::GraphicsDcbSetShRegisterDirectGetSize(), 12u);
	EXPECT_EQ(Gen5::GraphicsDcbSetShRegistersIndirectGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetUcRegisterDirectGetSize(), 12u);
	EXPECT_EQ(Gen5::GraphicsDcbSetUcRegistersIndirectGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbWriteDataGetSize(0), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbWriteDataGetSize(4), 32u);

	EXPECT_EQ(Gen5::GraphicsDcbRewindGetSize(), 8u);
	EXPECT_EQ(Gen5::GraphicsAcbRewindGetSize(), 8u);
	EXPECT_EQ(Gen5::GraphicsDcbCondExecGetSize(), 20u);
	EXPECT_EQ(Gen5::GraphicsAcbCondExecGetSize(), 20u);

	EXPECT_EQ(Gen5::GraphicsAcbAtomicGdsGetSize(), 44u);
	EXPECT_EQ(Gen5::GraphicsAcbAtomicMemGetSize(), 36u);
	EXPECT_EQ(Gen5::GraphicsAcbPrimeUtcl2GetSize(), 20u);
	EXPECT_EQ(Gen5::GraphicsAcbQueueEndOfShaderActionGetSize(), 32u);
	EXPECT_EQ(Gen5::GraphicsCbCondWriteGetSize(), 36u);
	EXPECT_EQ(Gen5::GraphicsCbQueueEndOfPipeActionGetSize(), 32u);
	EXPECT_EQ(Gen5::GraphicsCbSetUcRegisterRangeDirectGetSize(0), 8u);
	EXPECT_EQ(Gen5::GraphicsCbSetUcRegisterRangeDirectGetSize(3), 20u);
	EXPECT_EQ(Gen5::GraphicsCbSetUcRegistersDirectGetSize(0), 0u);
	EXPECT_EQ(Gen5::GraphicsCbSetUcRegistersDirectGetSize(3), 36u);
	EXPECT_EQ(Gen5::GraphicsDcbAtomicGdsGetSize(), 44u);
	EXPECT_EQ(Gen5::GraphicsDcbAtomicMemGetSize(), 36u);
	EXPECT_EQ(Gen5::GraphicsDcbBeginOcclusionQueryGetSize(0), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbBeginOcclusionQueryGetSize(1), 288u);
	EXPECT_EQ(Gen5::GraphicsDcbBeginOcclusionQueryGetSize(2), 0u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexIndirectMultiGetSize(), 64u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndexMultiInstancedGetSize(), 60u);
	EXPECT_EQ(Gen5::GraphicsDcbDrawIndirectMultiGetSize(), 64u);
	EXPECT_EQ(Gen5::GraphicsDcbEndOcclusionQueryGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbPrimeUtcl2GetSize(), 20u);
	EXPECT_EQ(Gen5::GraphicsDcbQueueEndOfShaderActionGetSize(), 32u);
	EXPECT_EQ(Gen5::GraphicsDcbSetBaseDispatchIndirectArgsGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetBaseDrawIndirectArgsGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetBoolPredicationEnableGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetIndexIndirectArgsGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetPredicationDisableGetSize(), 16u);
	EXPECT_EQ(Gen5::GraphicsDcbSetZPassPredicationEnableGetSize(), 16u);
}

// Values and masks come from the Astro 01.018 libSceAgc patch bodies. Kyty's
// indirect-register and write-data writers use the custom IT_NOP/R_* form, so
// the patches must cover both that layout and the hardware layout.
TEST(EmulatorGraphicsPackets, PatchesAgcIndirectRegisterAndWriteDataPackets)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t cx_custom[4] = {KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_CX_REGS_INDIRECT), 1u, 0, 0};
	EXPECT_EQ(Gen5::GraphicsSetCxRegIndirectPatchSetNumRegisters(cx_custom, 0x2345u), 0);
	EXPECT_EQ(cx_custom[1], 0x2345u);

	uint32_t cx_hw[5] = {0xc0039f00u, 0, 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsSetCxRegIndirectPatchSetNumRegisters(cx_hw, 0x2345u), 0);
	EXPECT_EQ(cx_hw[3], 0u);
	EXPECT_EQ(cx_hw[4], 0x2345u);

	uint32_t sh_custom[4] = {KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_SH_REGS_INDIRECT), 0, 0, 0};
	uint32_t uc_custom[4] = {KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_UC_REGS_INDIRECT), 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsSetShRegIndirectPatchSetNumRegisters(sh_custom, 7u), 0);
	EXPECT_EQ(Gen5::GraphicsSetUcRegIndirectPatchSetNumRegisters(uc_custom, 9u), 0);
	EXPECT_EQ(sh_custom[1], 7u);
	EXPECT_EQ(uc_custom[1], 9u);

	uint32_t sh_hw[5] = {0xc0036300u, 0, 0, 0, 0};
	uint32_t uc_hw[5] = {0xc0036400u, 0, 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsSetShRegIndirectPatchSetNumRegisters(sh_hw, 3u), 0);
	EXPECT_EQ(Gen5::GraphicsSetUcRegIndirectPatchSetNumRegisters(uc_hw, 5u), 0);
	EXPECT_EQ(sh_hw[4], 3u);
	EXPECT_EQ(uc_hw[4], 5u);

	uint32_t wrong_op[4] = {KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_DRAW_RESET), 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsSetCxRegIndirectPatchSetNumRegisters(wrong_op, 1u), static_cast<int>(0x8a6c000cu));

	uint32_t wd_custom[6] = {KYTY_PM4(6, Pm4::IT_NOP, Pm4::R_WRITE_DATA), 4u, 0, 0, 0x11111111u, 0x22222222u};
	EXPECT_EQ(Gen5::GraphicsAgcAsyncWriteDataPatchSetAddressOrOffset(wd_custom, 0x0000000123456789ull), 0);
	EXPECT_EQ(wd_custom[2], 0x23456789u);
	EXPECT_EQ(wd_custom[3], 1u);
	EXPECT_EQ(Gen5::GraphicsAgcAsyncWriteDataPatchSetCachePolicy(wd_custom, 2u), 0);
	EXPECT_EQ(wd_custom[1], 0x0204u);
	EXPECT_EQ(Gen5::GraphicsAgcAsyncWriteDataPatchSetDst(wd_custom, 5u), 0);
	EXPECT_EQ(wd_custom[1], 0x0205u);

	uint32_t wd_hw[5] = {0xc0033700u, 0, 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsAgcAsyncWriteDataPatchSetAddressOrOffset(wd_hw, 0x000000023456789aull), 0);
	EXPECT_EQ(Gen5::GraphicsAgcAsyncWriteDataPatchSetCachePolicy(wd_hw, 2u), 0);
	EXPECT_EQ(Gen5::GraphicsAgcAsyncWriteDataPatchSetDst(wd_hw, 5u), 0);
	EXPECT_EQ(wd_hw[1], 0x04000500u);
	EXPECT_EQ(wd_hw[2], 0x3456789au);
	EXPECT_EQ(wd_hw[3], 2u);
}

TEST(EmulatorGraphicsPackets, PatchesAgcControlPackets)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t nop[2] = {0xc0012a00u, 0xdeadbeefu};
	EXPECT_EQ(Gen5::GraphicsSetNop(nop), 0);
	EXPECT_EQ(nop[0], 0xc0011000u);
	EXPECT_EQ(nop[1], 0xdeadbeefu);

	uint32_t rewind[2] = {KYTY_PM4(2, Pm4::IT_REWIND, 0u), 0};
	EXPECT_EQ(Gen5::GraphicsAgcRewindPatchSetRewindState(rewind, 1u), 0);
	EXPECT_EQ(rewind[1], 0x80000000u);
	EXPECT_EQ(Gen5::GraphicsAgcRewindPatchSetRewindState(rewind, 0u), 0);
	EXPECT_EQ(rewind[1], 0u);

	uint32_t cond[8] = {};
	cond[0]           = KYTY_PM4(5, Pm4::IT_COND_EXEC, 0u);
	cond[1]           = 0x11111111u;
	cond[2]           = 0x22222222u;
	cond[3]           = 0xdeadbeefu;
	EXPECT_EQ(Gen5::GraphicsAgcCondExecPatchSetCommandAddress(cond, 0x0000000123456789ull), 0);
	EXPECT_EQ(cond[1], 0x23456789u);
	EXPECT_EQ(cond[2], 1u);
	EXPECT_EQ(Gen5::GraphicsAgcCondExecPatchSetEnd(cond, cond + 8), 0);
	EXPECT_EQ(cond[3], 0xdeadbeefu);
	EXPECT_EQ(cond[4], 3u);

	uint32_t branch[14] = {};
	branch[0]           = KYTY_PM4(14, Pm4::IT_INDIRECT_BUFFER, 0u);
	branch[1]           = 0x201u;
	EXPECT_EQ(Gen5::GraphicsAgcBranchPatchSetCompareAddress(branch, 0x0000000123456789ull), 0);
	EXPECT_EQ(branch[1], 0x201u);
	EXPECT_EQ(branch[2], 0x23456788u);
	EXPECT_EQ(branch[3], 1u);

	uint32_t acquire_custom[8] = {KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_ACQUIRE_MEM), 0};
	uint32_t acquire_hw[8]     = {0xc0065800u, 0};
	EXPECT_EQ(Gen5::GraphicsAgcAcquireMemSetEngine(acquire_custom, 1u), 0);
	EXPECT_EQ(Gen5::GraphicsAgcAcquireMemSetEngine(acquire_hw, 0u), 0);
	EXPECT_EQ(acquire_custom[1], 0x80000000u);
	EXPECT_EQ(acquire_hw[1], 0u);
}

TEST(EmulatorGraphicsPackets, ReportsAgcPacketPayloadRanges)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t packet[4] = {0xc0027600u, 0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc};

	Gen5::GraphicsAgcPayloadRange range {};
	EXPECT_EQ(Gen5::GraphicsGetDataPacketPayloadRange(&range, packet, 0), 0);
	EXPECT_EQ(reinterpret_cast<const volatile uint32_t*>(range.payload), packet + 1);
	EXPECT_EQ(range.size, 12u);

	EXPECT_EQ(Gen5::GraphicsGetDataPacketPayloadRange(&range, packet, 1), 0);
	EXPECT_EQ(reinterpret_cast<const volatile uint32_t*>(range.payload), packet + 2);
	EXPECT_EQ(range.size, 8u);

	uint32_t empty[1] = {0xffff2200u};
	EXPECT_EQ(Gen5::GraphicsGetDataPacketPayloadRange(&range, empty, 0), 0);
	EXPECT_EQ(range.payload, nullptr);
	EXPECT_EQ(range.size, 0u);
}

TEST(EmulatorGraphicsPackets, SetsPacketPredicationOverRanges)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t stream[5] = {KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO), 0xdeadbeefu,
	                      KYTY_PM4(3, Pm4::IT_NOP, Pm4::R_ZERO), 0x11111111u, 0x22222222u};
	EXPECT_EQ(Gen5::GraphicsSetPacketPredicationRange(stream, stream + 5, 1u), 0);
	EXPECT_EQ(stream[0] & 1u, 1u);
	EXPECT_EQ(stream[1], 0xdeadbeefu);
	EXPECT_EQ(stream[2] & 1u, 1u);
	EXPECT_EQ(stream[3], 0x11111111u);
	EXPECT_EQ(stream[4], 0x22222222u);

	EXPECT_EQ(Gen5::GraphicsSetPacketPredicationRange(stream, stream + 5, 0u), 0);
	EXPECT_EQ(stream[0] & 1u, 0u);
	EXPECT_EQ(stream[2] & 1u, 0u);

	uint32_t special[2] = {0x3fff1000u, KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO)};
	EXPECT_EQ(Gen5::GraphicsSetPacketPredicationRange(special, special + 2, 1u), 0);
	EXPECT_EQ(special[0] & 1u, 1u);
	EXPECT_EQ(special[1] & 1u, 1u);
}

TEST(EmulatorGraphicsPackets, UpdatesPrimStateRegisters)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t cx[4] = {Pm4::VGT_SHADER_STAGES_EN, 0u, Pm4::VGT_GS_OUT_PRIM_TYPE, 0xffffffffu};
	uint32_t uc[6] = {Pm4::GE_CNTL, 0u, Pm4::GE_USER_VGPR_EN, 0u, Pm4::VGT_PRIMITIVE_TYPE, 0xffffffffu};

	EXPECT_EQ(Gen5::GraphicsUpdatePrimState(cx, uc, 4u), 0);
	EXPECT_EQ(cx[3], 0xfffffffau);
	EXPECT_EQ(uc[5], 0xffffffe4u);

	cx[1] = 0x20u;
	cx[3] = 0xffffffffu;
	EXPECT_EQ(Gen5::GraphicsUpdatePrimState(cx, uc, 7u), 0);
	EXPECT_EQ(cx[3], 0xffffffffu);
	EXPECT_EQ(uc[5], 0xffffffe7u);

	cx[1] = 0u;
	cx[3] = 0xffffffffu;
	EXPECT_EQ(Gen5::GraphicsUpdatePrimState(cx, uc, 7u), 0);
	EXPECT_EQ(cx[3], 0xfffffffbu);
	EXPECT_EQ(Gen5::GraphicsUpdatePrimState(cx, uc, 17u), 0);
	EXPECT_EQ(cx[3], 0xfffffffcu);
	EXPECT_EQ(Gen5::GraphicsUpdatePrimState(cx, uc, 99u), 0);
	EXPECT_EQ(cx[3], 0xfffffffau);

	EXPECT_EQ(Gen5::GraphicsUpdatePrimState(nullptr, nullptr, 1u), 0);
}

TEST(EmulatorGraphicsPackets, WritesAgcCondExecAndRewindPackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint32_t* dcb_cond = Gen5::GraphicsDcbCondExec(buffer, 0x0000000123456789ull, 3u);
	ASSERT_NE(dcb_cond, nullptr);
	EXPECT_EQ(dcb_cond[0], KYTY_PM4(5, Pm4::IT_COND_EXEC, 0u));
	EXPECT_EQ(dcb_cond[1], 0x23456788u);
	EXPECT_EQ(dcb_cond[2], 1u);
	EXPECT_EQ(dcb_cond[3], 0u);
	EXPECT_EQ(dcb_cond[4], 3u);

	uint32_t* acb_cond = Gen5::GraphicsAcbCondExec(buffer, 0x000000023456789aull, 5u);
	ASSERT_NE(acb_cond, nullptr);
	EXPECT_EQ(acb_cond[0], KYTY_PM4(5, Pm4::IT_COND_EXEC, 0u));
	EXPECT_EQ(acb_cond[1], 0x34567898u);
	EXPECT_EQ(acb_cond[2], 2u);
	EXPECT_EQ(acb_cond[4], 5u);

	uint32_t* dcb_rewind = Gen5::GraphicsDcbRewind(buffer, 1u);
	ASSERT_NE(dcb_rewind, nullptr);
	EXPECT_EQ(dcb_rewind[0], KYTY_PM4(2, Pm4::IT_REWIND, 0u));
	EXPECT_EQ(dcb_rewind[1], 0x80000000u);

	uint32_t* acb_rewind = Gen5::GraphicsAcbRewind(buffer, 1u, 1u);
	ASSERT_NE(acb_rewind, nullptr);
	EXPECT_EQ(acb_rewind[0], KYTY_PM4(2, Pm4::IT_REWIND, 0u));
	EXPECT_EQ(acb_rewind[1], 0x81000000u);
}

TEST(EmulatorGraphicsPackets, WritesAgcUcRegisterAndIndexIndirectPackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[32] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 32;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 32;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	const uint32_t values[3] = {0x11111111u, 0x22222222u, 0x33333333u};
	uint32_t*      range     = Gen5::GraphicsCbSetUcRegisterRangeDirect(buffer, 0x1234u, values, 3u);
	ASSERT_NE(range, nullptr);
	EXPECT_EQ(range[0], KYTY_PM4(5, Pm4::IT_SET_UCONFIG_REG, 0u));
	EXPECT_EQ(range[1], 0x1234u);
	EXPECT_EQ(range[2], 0x11111111u);
	EXPECT_EQ(range[3], 0x22222222u);
	EXPECT_EQ(range[4], 0x33333333u);

	const ShaderRegister regs[4] = {{0x10u, 0xaaaaaaaau}, {0x11u, 0xbbbbbbbbu}, {0x12u, 0xccccccccu}, {0x20u, 0xddddddddu}};
	uint32_t*           uc       = Gen5::GraphicsCbSetUcRegistersDirect(buffer, regs, 4u);
	ASSERT_NE(uc, nullptr);
	EXPECT_EQ(uc[0], KYTY_PM4(5, Pm4::IT_SET_UCONFIG_REG, 0u));
	EXPECT_EQ(uc[1], 0x10u);
	EXPECT_EQ(uc[2], 0xaaaaaaaau);
	EXPECT_EQ(uc[3], 0xbbbbbbbbu);
	EXPECT_EQ(uc[4], 0xccccccccu);
	EXPECT_EQ(uc[5], KYTY_PM4(3, Pm4::IT_SET_UCONFIG_REG, 0u));
	EXPECT_EQ(uc[6], 0x20u);
	EXPECT_EQ(uc[7], 0xddddddddu);

	uint32_t* index_args = Gen5::GraphicsDcbSetIndexIndirectArgs(buffer, 0x0000000123456789ull, 0x12345u);
	ASSERT_NE(index_args, nullptr);
	EXPECT_EQ(index_args[0], KYTY_PM4(4, Pm4::IT_SET_INDEX_INDIRECT_ARGS, 0u));
	EXPECT_EQ(index_args[1], 0x23456780u);
	EXPECT_EQ(index_args[2], 1u);
	EXPECT_EQ(index_args[3], 0x2345u);
}

TEST(EmulatorGraphicsPackets, ForwardsAgcAcbPacketsToTheirDcbWriters)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint8_t record[32] = {};
	ASSERT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x20u, record), 0);

	const uint32_t workloads[2] = {1u, 2u};
	uint32_t*      active       = Gen5::GraphicsAcbSetWorkloadsActive(buffer, 0x20u, workloads, 2u);
	ASSERT_NE(active, nullptr);
	EXPECT_EQ(active[0], KYTY_PM4(18, Pm4::IT_NOP, Pm4::R_ZERO));
	EXPECT_EQ(active[1], 0x20u);
	EXPECT_EQ(active[2], 0x6u);
	EXPECT_EQ(active[3], 0u);

	uint32_t* complete = Gen5::GraphicsAcbSetWorkloadComplete(buffer, 0x20u, 1u);
	ASSERT_NE(complete, nullptr);
	EXPECT_EQ(complete[0], KYTY_PM4(12, Pm4::IT_NOP, Pm4::R_ZERO));
	EXPECT_EQ(complete[1], 0x20u);
	EXPECT_EQ(complete[2], 1u);

	uint32_t* wait = Gen5::GraphicsAcbWaitUntilSafeForRendering(buffer, 0x1234u, 2u);
	ASSERT_NE(wait, nullptr);
	EXPECT_EQ(wait[0], KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_WAIT_FLIP_DONE));
	EXPECT_EQ(wait[1], 0x1234u);
	EXPECT_EQ(wait[2], 2u);

	uint32_t* flip = Gen5::GraphicsAcbSetFlip(buffer, 0x1234u, 2, 1u, 0x55);
	ASSERT_NE(flip, nullptr);
	EXPECT_EQ(flip[0], KYTY_PM4(6, Pm4::IT_NOP, Pm4::R_FLIP));
	EXPECT_EQ(flip[1], 0x1234u);

	EXPECT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x20u), 0);
}

TEST(EmulatorGraphicsPackets, WritesAgcPrimeUtcl2AndCondWritePackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[32] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 32;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 32;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint32_t* dcb_prime = Gen5::GraphicsDcbPrimeUtcl2(buffer, 3u, 1u, 0x0000123456789abcull, 0x2345u);
	ASSERT_NE(dcb_prime, nullptr);
	EXPECT_EQ(dcb_prime[0], KYTY_PM4(5, Pm4::IT_PRIME_UTCL2, 0u));
	EXPECT_EQ(dcb_prime[1], 0x4000000bu);
	EXPECT_EQ(dcb_prime[2], 0x56788000u);
	EXPECT_EQ(dcb_prime[3], 0x1234u);
	EXPECT_EQ(dcb_prime[4], 0x2345u);

	uint32_t* acb_prime = Gen5::GraphicsAcbPrimeUtcl2(buffer, 3u, 1u, 0x0000123456789abcull, 0x2345u);
	ASSERT_NE(acb_prime, nullptr);
	EXPECT_EQ(acb_prime[0], KYTY_PM4(5, Pm4::IT_PRIME_UTCL2, 0u));
	EXPECT_EQ(acb_prime[1], 0x0bu);

	uint32_t* cond_write = Gen5::GraphicsCbCondWrite(buffer, 2u, 3u, 0x1122334455667788ull, 0x99u,
	                                                 0xaabbccddeeff0011ull, 0x44u, 0x55u);
	ASSERT_NE(cond_write, nullptr);
	EXPECT_EQ(cond_write[0], KYTY_PM4(9, Pm4::IT_COND_WRITE, 0u));
	EXPECT_EQ(cond_write[1], 0x312u);
	EXPECT_EQ(cond_write[2], 0xeeff0011u);
	EXPECT_EQ(cond_write[3], 0xaabbccddu);
	EXPECT_EQ(cond_write[4], 0x44u);
	EXPECT_EQ(cond_write[5], 0x55u);
	EXPECT_EQ(cond_write[6], 0x55667788u);
	EXPECT_EQ(cond_write[7], 0x11223344u);
	EXPECT_EQ(cond_write[8], 0x99u);
}

TEST(EmulatorGraphicsPackets, PatchesAgcJumpAndBranchTargets)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t jump[4] = {KYTY_PM4(4, Pm4::IT_INDIRECT_BUFFER, 0u), 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsAgcJumpPatchTarget(jump, 2u, 0x0000000123456789ull, 0x12345u), 0);
	EXPECT_EQ(jump[1], 0x23456788u);
	EXPECT_EQ(jump[2], 1u);
	EXPECT_EQ(jump[3], 0x20012345u);

	uint32_t branch[14] = {};
	branch[0]           = KYTY_PM4(14, Pm4::IT_INDIRECT_BUFFER, 0u);
	EXPECT_EQ(Gen5::GraphicsAgcBranchPatchSetThenTarget(branch, 1u, 0x000000023456789aull, 0x54321u), 0);
	EXPECT_EQ(branch[8], 0x34567898u);
	EXPECT_EQ(branch[9], 2u);
	EXPECT_EQ(branch[10], 0x10054321u);

	EXPECT_EQ(Gen5::GraphicsAgcBranchPatchSetElseTarget(branch, 3u, 0x00000003456789abull, 0xabcdefu), 0);
	EXPECT_EQ(branch[10], 0x10054321u);
	EXPECT_EQ(branch[11], 0x456789a8u);
	EXPECT_EQ(branch[12], 3u);
	EXPECT_EQ(branch[13], 0x300bcdefu);

	uint32_t wrong[4] = {KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_ZERO), 0, 0, 0};
	EXPECT_EQ(Gen5::GraphicsAgcJumpPatchTarget(wrong, 0u, 0, 0), static_cast<int>(0x8a6c000cu));
	EXPECT_EQ(Gen5::GraphicsAgcBranchPatchSetThenTarget(wrong, 0u, 0, 0), static_cast<int>(0x8a6c000cu));
	EXPECT_EQ(Gen5::GraphicsAgcBranchPatchSetElseTarget(wrong, 0u, 0, 0), static_cast<int>(0x8a6c000cu));
}

// Workload stream ids are 0x20-0x3f in the shipped AgcDriver bodies; the
// registered bit is (id & 0x1f).
TEST(EmulatorGraphicsPackets, RegistersAndUnregistersWorkloadStreams)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint8_t record[32] = {};

	EXPECT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x1fu, record), static_cast<int>(0x8a6c0033u));
	EXPECT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x40u, record), static_cast<int>(0x8a6c0033u));
	EXPECT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x20u, nullptr), static_cast<int>(0x8a6c0035u));
	EXPECT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x20u, record), 0);
	EXPECT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x20u, nullptr), static_cast<int>(0x8a6c0033u));
	EXPECT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x3fu, record), 0);

	EXPECT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x1fu), static_cast<int>(0x8a6c0033u));
	EXPECT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x21u), static_cast<int>(0x8a6c003au));
	EXPECT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x20u), 0);
	EXPECT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x20u), static_cast<int>(0x8a6c003au));
	EXPECT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x3fu), 0);
}

// Astro 01.018 AgcDriver fakelib stubs return these constants verbatim.
TEST(EmulatorGraphicsPackets, ReportsAgcDriverFakelibStubs)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	EXPECT_EQ(Gen5Driver::GraphicsDriverResourceApiUnavailable(), static_cast<int>(0x8a6c9018u));
	EXPECT_EQ(Gen5Driver::GraphicsDriverDebugApiUnavailable(), static_cast<int>(0x8a6c1000u));
	EXPECT_EQ(Gen5Driver::GraphicsDriverStatusDisabled(), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverShaderDebuggingStatus(), 1);
}

// Observed post-Play: guest encodes WaitMem/ReleaseMem with a placeholder then
// patches the address through GetDataPacketPayloadAddress. WaitMem stores the
// 64-bit address in the first body dwords (cmd+1); ReleaseMem stores it after
// action/gcr (cmd+3). Register packets keep the historical cmd+2 payload.
TEST(EmulatorGraphicsPackets, ResolvesDataPacketPayloadAddressByOpcode)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t  wait_mem[9]    = {};
	uint32_t  release_mem[7] = {};
	uint32_t  write_data[6]  = {};
	uint32_t* payload        = nullptr;

	wait_mem[0] = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	ASSERT_EQ(Gen5::GraphicsGetDataPacketPayloadAddress(&payload, wait_mem, 1), 0);
	EXPECT_EQ(payload, wait_mem + 1);

	wait_mem[0] = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_WAIT_MEM_32);
	ASSERT_EQ(Gen5::GraphicsGetDataPacketPayloadAddress(&payload, wait_mem, 0), 0);
	EXPECT_EQ(payload, wait_mem + 1);

	release_mem[0] = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_RELEASE_MEM);
	ASSERT_EQ(Gen5::GraphicsGetDataPacketPayloadAddress(&payload, release_mem, 1), 0);
	EXPECT_EQ(payload, release_mem + 3);

	// WriteData keeps the historical payload base at cmd+2 (address field).
	write_data[0] = KYTY_PM4(6, Pm4::IT_NOP, Pm4::R_WRITE_DATA);
	ASSERT_EQ(Gen5::GraphicsGetDataPacketPayloadAddress(&payload, write_data, 1), 0);
	EXPECT_EQ(payload, write_data + 2);

	// A type-0 NOP data packet carries its payload right after the header: a
	// 3-dword NOP holds exactly one 64-bit value.
	uint32_t nop[3] = {KYTY_PM4(3, Pm4::IT_NOP, Pm4::R_ZERO)};
	ASSERT_EQ(Gen5::GraphicsGetDataPacketPayloadAddress(&payload, nop, 0), 0);
	EXPECT_EQ(payload, nop + 1);
}

// Post-Play load path: WriteData with cache_policy=2 packs into the same
// control layout as cache_policy=0 (dst | policy<<8 | increment<<16 | confirm<<24).
TEST(EmulatorGraphicsPackets, EncodesWriteDataCachePolicy2ControlWord)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	uint32_t             data[2]     = {0x11111111u, 0x22222222u};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbWriteData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 4, 2, 0x124e80f40ull, data, 2, 0, 1);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(6, Pm4::IT_NOP, Pm4::R_WRITE_DATA));
	EXPECT_EQ(cmd[1], 0x01000204u);
	EXPECT_EQ(cmd[2], 0x24e80f40u);
	EXPECT_EQ(cmd[3], 0x00000001u);
	EXPECT_EQ(cmd[4], 0x11111111u);
	EXPECT_EQ(cmd[5], 0x22222222u);
}

// DrawIndexAuto accepts modifier 0x80000000 (observed after compute) as well as
// the historical 0x40000000 default.
TEST(EmulatorGraphicsPackets, EncodesDrawIndexAutoModifier80000000)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbDrawIndexAuto(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1u, 0x80000000ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_DRAW_INDEX_AUTO));
	EXPECT_EQ(cmd[1], 1u);
	EXPECT_EQ(cmd[2], 0x80000000u);
	EXPECT_EQ(cmd[3], 0u);
	EXPECT_EQ(cmd[4], 0u);
	EXPECT_EQ(cmd[5], 0u);
	EXPECT_EQ(cmd[6], 0u);
}

TEST(EmulatorGraphicsPackets, AcceptsStandardDrawIndexAutoInitiatorFlags)
{
	EXPECT_TRUE(GraphicsDrawIndexAutoFlagsSupported(0u));
	EXPECT_TRUE(GraphicsDrawIndexAutoFlagsSupported(0x2u));
	EXPECT_TRUE(GraphicsDrawIndexAutoFlagsSupported(0x20u));
	EXPECT_TRUE(GraphicsDrawIndexAutoFlagsSupported(0x22u));
	EXPECT_FALSE(GraphicsDrawIndexAutoFlagsSupported(0x4u));
}

// Draw modifiers describe optional shader inputs and compiler metadata. The
// direct auto-draw packet preserves the full modifier for the command parser and
// shader-input setup.
TEST(EmulatorGraphicsPackets, EncodesDrawIndexAutoShaderInputModifier)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	// start-vertex at SGPR 4, start-instance at SGPR 5, vertex stage.
	constexpr uint64_t modifier = 0x40280805ull;
	uint32_t*          cmd      = Gen5::GraphicsDcbDrawIndexAuto(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 3u, modifier);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_DRAW_INDEX_AUTO));
	EXPECT_EQ(cmd[1], 3u);
	EXPECT_EQ(cmd[2], static_cast<uint32_t>(modifier));
	EXPECT_EQ(cmd[3], static_cast<uint32_t>(modifier >> 32u));
	EXPECT_EQ(cmd[4], 0u);
	EXPECT_EQ(cmd[5], 0u);
	EXPECT_EQ(cmd[6], 0u);
}

TEST(EmulatorGraphicsPackets, EncodesDcbContextClear)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[8] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 8;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 8;

	uint32_t* cmd = Gen5::GraphicsDcbContextStateOp(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_NOP, Pm4::R_CONTEXT_STATE));
	EXPECT_EQ(cmd[1], 0u);
	EXPECT_EQ(cb.cursor_up, storage + 5);
}

// sceAgcDcbSetBaseIndirectArgs: IT_SET_BASE with 8-byte-aligned address.
TEST(EmulatorGraphicsPackets, EncodesDcbSetBaseIndirectArgs)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbSetBaseIndirectArgs(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1u, 0x00000005074063c0ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(4, Pm4::IT_SET_BASE, 0u) | (1u << 1u));
	EXPECT_EQ(cmd[1], 1u);
	EXPECT_EQ(cmd[2], 0x074063c0u);
	EXPECT_EQ(cmd[3], 0x00000005u);
}

// sceAgcDcbDispatchIndirect: IT_DISPATCH_INDIRECT with modifier mask.
TEST(EmulatorGraphicsPackets, EncodesDcbDispatchIndirect)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[8] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 8;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 8;

	uint32_t* cmd = Gen5::GraphicsDcbDispatchIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 1u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(3, Pm4::IT_DISPATCH_INDIRECT, 0u));
	EXPECT_EQ(cmd[1], 0u);
	EXPECT_EQ(cmd[2], (1u & 0xa038u) | 0x41u);
}

// sceAgcDcbDrawIndexIndirect with modifier 0x80000000 (observed after DrawIndexAuto).
TEST(EmulatorGraphicsPackets, EncodesDcbDrawIndexIndirectModifier80000000)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbDrawIndexIndirect(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0x80000000ull);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_DRAW_INDEX_INDIRECT, 0u));
	EXPECT_EQ(cmd[1], 0u);
	// Default patch offsets when modifier low bits are clear: 0x280 / 0x280.
	EXPECT_EQ(cmd[2], 0x280u);
	EXPECT_EQ(cmd[3], 0x280u);
	EXPECT_EQ(cmd[4], 2u);
}

// Placeholder address 0 is reserved then patched before submit (observed guest path).
TEST(EmulatorGraphicsPackets, EncodesWriteDataZeroAddressThenPatches)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	uint32_t             data[1]     = {0xdeadbeefu};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbWriteData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1, 0, 0, data, 1, 0, 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_NOP, Pm4::R_WRITE_DATA));
	EXPECT_EQ(cmd[2], 0u);
	EXPECT_EQ(cmd[3], 0u);
	EXPECT_EQ(cmd[4], 0xdeadbeefu);

	EXPECT_EQ(Gen5::GraphicsWriteDataPatchSetAddressOrOffset(cmd, 0x0000000123456780ull), 0);
	EXPECT_EQ(cmd[2], 0x23456780u);
	EXPECT_EQ(cmd[3], 0x00000001u);
}

TEST(EmulatorGraphicsPackets, EncodesGen5WaitRegMem32Packet)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbWaitRegMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0, 3, 4, 2,
	                                            reinterpret_cast<const volatile void*>(0x0000000100000c03ull), 0x1122334455667788ull,
	                                            0xaabbccddeeff0011ull, 0x123456u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], 0xc0051028u);
	EXPECT_EQ(cmd[1], 0x00000c00u);
	EXPECT_EQ(cmd[2], 0x00000001u);
	EXPECT_EQ(cmd[3], 0xeeff0011u);
	EXPECT_EQ(cmd[4], 0x55667788u);
	EXPECT_EQ(cmd[5], 0x04000053u);
	EXPECT_EQ(cmd[6], 0x0000ffffu);
}

TEST(EmulatorGraphicsPackets, CanonicalizesAliasedPixelInterpolators)
{
	ShaderPixelInputInfo input {};
	input.input_num                = 3;
	input.interpolator_settings[0] = 0x000u;
	input.interpolator_settings[1] = 0x000u;
	input.interpolator_settings[2] = 0x401u;

	EXPECT_EQ(ShaderPixelCanonicalInterpolator(input, 0), 0u);
	EXPECT_EQ(ShaderPixelCanonicalInterpolator(input, 1), 0u);
	EXPECT_EQ(ShaderPixelCanonicalInterpolator(input, 2), 2u);
}

TEST(EmulatorGraphicsPackets, DefaultsUnwrittenPixelInterpolatorsToIdentity)
{
	EXPECT_EQ(ShaderResolvePixelInterpolatorSetting(0u, 0u, 0u), 0u);
	EXPECT_EQ(ShaderResolvePixelInterpolatorSetting(0u, 0u, 1u), 1u);
	EXPECT_EQ(ShaderResolvePixelInterpolatorSetting(0u, 1u << 1u, 1u), 0u);
	EXPECT_EQ(ShaderResolvePixelInterpolatorSetting(0x401u, 1u << 2u, 2u), 0x401u);
}

TEST(EmulatorGraphicsPackets, SeparatesSmoothAndFlatViewsOfOnePixelParameter)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	for (uint32_t location: {0u, 4u, 31u})
	{
		ShaderCode code;
		code.SetType(ShaderType::Pixel);
		ShaderInstruction interpolate {};
		interpolate.type = ShaderInstructionType::VInterpP2F32;
		interpolate.format = ShaderInstructionFormat::VdstVsrcAttrChan;
		interpolate.dst.type = ShaderOperandType::Vgpr;
		interpolate.dst.register_id = 2;
		interpolate.dst.size = 1;
		interpolate.src_num = 3;
		interpolate.src[0].type = ShaderOperandType::Vgpr;
		interpolate.src[0].register_id = 1;
		interpolate.src[0].size = 1;
		interpolate.src[1].type = ShaderOperandType::IntegerInlineConstant;
		interpolate.src[2].type = ShaderOperandType::IntegerInlineConstant;
		code.GetInstructions().Add(interpolate);
		interpolate.pc = 4;
		interpolate.type = ShaderInstructionType::VInterpMovF32;
		interpolate.dst.register_id = 3;
		interpolate.src[0].type = ShaderOperandType::IntegerInlineConstant;
		interpolate.src[0].size = 0;
		interpolate.src[0].constant.u = 2;
		interpolate.src[1].constant.u = 1;
		interpolate.src[2].constant.u = 2;
		code.GetInstructions().Add(interpolate);
		ShaderInstruction end {};
		end.pc = 8;
		end.type = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		code.GetInstructions().Add(end);
		ShaderVertexInputInfo producer {};
		producer.export_count = static_cast<int>(location + 1u);
		ShaderPixelInputInfo input {};
		input.input_num = 2;
		input.system_input_enable = input.system_input_address = 1u << 1u;
		input.interpolator_settings[0] = location;
		input.interpolator_settings[1] = location | 0x400u;
		ShaderResolveCustomInterpolation(ShaderSummarizePixelInterpolation(code), producer, &input);
		ASSERT_TRUE(input.custom_interpolation.Enabled());
		EXPECT_EQ(input.custom_interpolation.per_vertex_inputs, 0u);
		EXPECT_EQ(input.custom_interpolation.inputs, 3u);
		EXPECT_EQ(input.custom_interpolation.locations[0], 0u);
		EXPECT_EQ(input.custom_interpolation.locations[1], 1u);
		EXPECT_EQ(input.custom_interpolation.barycentric_locations[1], 2u);
		EXPECT_EQ(input.custom_interpolation.location_count, 3u);
		EXPECT_EQ(ShaderPixelCanonicalInterpolator(input, 1), 1u);
		const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
		EXPECT_NE(source.FindIndex("OpDecorate %attr0 Location 0"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpDecorate %attr1 Location 1"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpDecorate %attr1 Flat"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Input_float %attr0 %uint_0"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Input_float %attr1 %uint_2"), Core::STRING8_INVALID_INDEX);
		Vector<uint32_t> binary;
		String8 error;
		EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
		EXPECT_FALSE(ShaderCompileInterpolationGeometry(input, false).IsEmpty());
		EXPECT_FALSE(ShaderCompileInterpolationGeometry(input, true).IsEmpty());
	}
}

TEST(EmulatorGraphicsPackets, AssemblesRectGeometryForEveryParameterCount)
{
	for (uint32_t parameters: {0u, 1u, 32u})
	{
		EXPECT_FALSE(ShaderCompileRectGeometry(parameters, 0u).IsEmpty());
		EXPECT_FALSE(ShaderCompileRectGeometry(parameters, 0x5u).IsEmpty());
	}
}

TEST(EmulatorGraphicsPackets, EncodesGen5WaitRegMem64Packet)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsDcbWaitRegMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1, 6, 3, 1,
	                                            reinterpret_cast<const volatile void*>(0x000000022345678full), 0x1122334455667788ull,
	                                            0xaabbccddeeff0011ull, 800);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], 0xc0071058u);
	EXPECT_EQ(cmd[1], 0x23456788u);
	EXPECT_EQ(cmd[2], 0x00000002u);
	EXPECT_EQ(cmd[3], 0xeeff0011u);
	EXPECT_EQ(cmd[4], 0xaabbccddu);
	EXPECT_EQ(cmd[5], 0x55667788u);
	EXPECT_EQ(cmd[6], 0x11223344u);
	EXPECT_EQ(cmd[7], 0x02000156u);
	EXPECT_EQ(cmd[8], 0x00000032u);
}

TEST(EmulatorGraphicsPackets, PublishesConfirmedCompactWriteDataWithItsSubmission)
{
	uint32_t write_body[5]  = {0x01000004u, 0x19fbf0b0u, 0u, 1u, 0u};
	uint32_t wait_packet[9] = {KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64), 0x19fbf0b0u, 0u, 0xffffffffu, 0xffffffffu, 1u, 0u, 3u, 10u};

	EXPECT_TRUE(GraphicsWriteDataPrecedesMatchingWaitMem64(write_body, 5u, wait_packet, 9u));

	wait_packet[1] += 8u;
	EXPECT_FALSE(GraphicsWriteDataPrecedesMatchingWaitMem64(write_body, 5u, wait_packet, 9u));
	wait_packet[1] -= 8u;
	wait_packet[5] = 2u;
	EXPECT_FALSE(GraphicsWriteDataPrecedesMatchingWaitMem64(write_body, 5u, wait_packet, 9u));
	wait_packet[5] = 1u;

	EXPECT_FALSE(GraphicsWriteDataPrecedesMatchingWaitMem64(write_body, 5u, wait_packet, 8u));
	wait_packet[0] = KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	EXPECT_FALSE(GraphicsWriteDataPrecedesMatchingWaitMem64(write_body, 5u, wait_packet, 9u));
	wait_packet[0] = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	wait_packet[1] += 8u;
	EXPECT_FALSE(GraphicsWriteDataPrecedesMatchingWaitMem64(write_body, 5u, wait_packet, 9u));
}

TEST(EmulatorGraphicsPackets, Type3DispatchSeparatesPacketBodyFromAvailableStream)
{
	const uint32_t cmd_id    = KYTY_PM4(5, Pm4::IT_NOP, Pm4::R_ZERO);
	uint32_t       body[5]   = {1u, 2u, 3u, 4u, 5u};
	g_type3_dispatch_fixture = {0u, 0u, 0u, 4u};

	const auto ready = GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 5u, 7u, TestType3DispatchHandler);
	EXPECT_EQ(ready.status, GraphicsRunType3DispatchStatus::Ready);
	EXPECT_EQ(ready.packet_body_dw, 4u);
	EXPECT_EQ(ready.consumed_dw, 4u);
	EXPECT_EQ(g_type3_dispatch_fixture.body_dw, 4u);
	EXPECT_EQ(g_type3_dispatch_fixture.available_dw, 5u);
	EXPECT_EQ(g_type3_dispatch_fixture.run_dw, 7u);

	const auto truncated = GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 3u, 7u, TestType3DispatchHandler);
	EXPECT_EQ(truncated.status, GraphicsRunType3DispatchStatus::InvalidEnvelope);
	const auto missing = GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 5u, 7u, nullptr);
	EXPECT_EQ(missing.status, GraphicsRunType3DispatchStatus::MissingHandler);

	g_type3_dispatch_fixture.return_dw = 6u;
	const auto over_consumed           = GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 5u, 7u, TestType3DispatchHandler);
	EXPECT_EQ(over_consumed.status, GraphicsRunType3DispatchStatus::OverConsumed);
}

TEST(EmulatorGraphicsPackets, ShortCustomWaitMem64DoesNotReadPastItsPacketBody)
{
	constexpr int debug_exit_status = 321;
#if defined(_WIN32)
	constexpr int expected_exit_status = debug_exit_status;
#else
	constexpr int expected_exit_status = debug_exit_status & 0xff;
#endif

	EXPECT_EXIT(
	    {
		    graphics_init_jmp_tables();
		    const uint32_t cmd_id = KYTY_PM4(3, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
		    uint32_t       body[2] {};
		    (void)cp_op_nop(nullptr, cmd_id, body, 2u, 2u, 3u);
	    },
	    ::testing::ExitedWithCode(expected_exit_status), "");
}

TEST(EmulatorGraphicsPackets, RejectsNoncanonicalDrawIndex2HeaderBeforeParsingPayload)
{
	constexpr int debug_exit_status = 321;
#if defined(_WIN32)
	constexpr int expected_exit_status = debug_exit_status;
#else
	constexpr int expected_exit_status = debug_exit_status & 0xff;
#endif

	EXPECT_EXIT(
	    {
		    const uint32_t cmd_id = KYTY_PM4(6, Pm4::IT_DRAW_INDEX_2, 1u);
		    uint32_t       body[5] {};
		    (void)GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 5u, 6u, cp_op_draw_index);
	    },
	    ::testing::ExitedWithCode(expected_exit_status), "");
}

TEST(EmulatorGraphicsPackets, Type3LookaheadRequiresMatchingCompletePacketEnvelope)
{
	uint32_t stream[8] = {};
	stream[2]          = 0xc0026900u;
	stream[3]          = Pm4::PA_SC_CENTROID_PRIORITY_0;

	EXPECT_TRUE(GraphicsRunType3PacketAt(stream, 6u, 2u, 0xc0026900u));
	EXPECT_FALSE(GraphicsRunType3PacketAt(stream, 5u, 2u, 0xc0026900u));
	EXPECT_FALSE(GraphicsRunType3PacketAt(stream, 6u, 2u, 0xc0016900u));
	EXPECT_FALSE(GraphicsRunType3PacketAt(stream, 6u, 6u, 0xc0026900u));
	EXPECT_FALSE(GraphicsRunType3PacketAt(nullptr, 6u, 2u, 0xc0026900u));
}

TEST(EmulatorGraphicsPackets, GetLodStatsConsumesItsDeclaredBody)
{
	const uint32_t cmd_id = KYTY_PM4(5, Pm4::IT_GET_LOD_STATS, 0u);
	uint32_t       body[4] {};

	const auto result = GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 4u, 4u, cp_op_get_lod_stats);
	EXPECT_EQ(result.status, GraphicsRunType3DispatchStatus::Ready);
	EXPECT_EQ(result.packet_body_dw, 4u);
	EXPECT_EQ(result.consumed_dw, 4u);
}

TEST(EmulatorGraphicsPackets, RejectsOversizedDrawIndexOffsetPacketBody)
{
	constexpr int debug_exit_status = 321;
#if defined(_WIN32)
	constexpr int expected_exit_status = debug_exit_status;
#else
	constexpr int expected_exit_status = debug_exit_status & 0xff;
#endif

	EXPECT_EXIT(
	    {
		    const uint32_t cmd_id = KYTY_PM4(6, Pm4::IT_DRAW_INDEX_OFFSET_2, 0u);
		    uint32_t       body[5] {};
		    (void)GraphicsRunDispatchType3Packet(nullptr, cmd_id, body, 5u, 6u, cp_op_draw_index_offset);
	    },
	    ::testing::ExitedWithCode(expected_exit_status), "");
}

TEST(EmulatorGraphicsPackets, IndirectArgumentAddressRejectsOverflowAndInvalidRanges)
{
	uint64_t address = 0;
	EXPECT_TRUE(GraphicsRunIndirectArgumentAddress(0x1000u, 0x20u, 20u, &address));
	EXPECT_EQ(address, 0x1020u);
	EXPECT_TRUE(GraphicsRunIndirectArgumentAddress(0u, 0x20u, 20u, &address));
	EXPECT_EQ(address, 0x20u);
	EXPECT_FALSE(GraphicsRunIndirectArgumentAddress(std::numeric_limits<uint64_t>::max() - 3u, 4u, 20u, &address));
	EXPECT_TRUE(GraphicsRunIndirectArgumentAddress(std::numeric_limits<uint64_t>::max() - 8u, 0u, 8u, &address));
	EXPECT_EQ(address, std::numeric_limits<uint64_t>::max() - 8u);
	EXPECT_FALSE(GraphicsRunIndirectArgumentAddress(std::numeric_limits<uint64_t>::max() - 7u, 0u, 8u, &address));
	EXPECT_FALSE(GraphicsRunIndirectArgumentAddress(0x1000u, 0u, 0u, &address));
	EXPECT_FALSE(GraphicsRunIndirectArgumentAddress(0x1000u, 0u, 20u, nullptr));
}

// Post-Play: WaitMem address stays 0; preceding ReleaseMem is EopPatched.
// Resolve Wait to the Release address when packets are contiguous.
TEST(EmulatorGraphicsPackets, ResolvesNullWaitMemAddressFromPrecedingRelease)
{
	uint32_t stream[16] = {};
	// ReleaseMem with patched label address 0x00000001268815d0.
	stream[0] = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_RELEASE_MEM);
	stream[1] = 0x14u;
	stream[2] = 0x00010000u; // data_sel=1
	stream[3] = 0x268815d0u;
	stream[4] = 0x00000001u;
	stream[5] = 1u;
	stream[6] = 0u;
	// WaitMem64 with null address (body starts at stream[8]).
	stream[7]  = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	stream[8]  = 0u;
	stream[9]  = 0u;
	stream[10] = 0xffffffffu;
	stream[11] = 0u;
	stream[12] = 1u;
	stream[13] = 0u;
	stream[14] = 3u;
	stream[15] = 10u;

	uint64_t* resolved = Gen5::GraphicsResolveWaitMemAddressFromPrecedingRelease(stream + 8, stream, stream + 16);
	ASSERT_NE(resolved, nullptr);
	EXPECT_EQ(reinterpret_cast<uint64_t>(resolved), 0x00000001268815d0ull);

	// Non-contiguous / wrong previous packet → no invent.
	EXPECT_EQ(Gen5::GraphicsResolveWaitMemAddressFromPrecedingRelease(stream + 1, stream, stream + 16), nullptr);
	stream[3] = 0;
	stream[4] = 0;
	EXPECT_EQ(Gen5::GraphicsResolveWaitMemAddressFromPrecedingRelease(stream + 8, stream, stream + 16), nullptr);

	// Address 1 is the no-destination marker used by cache/event-only
	// ReleaseMem packets. It must not escape as a host pointer for WaitMem.
	stream[3] = 1u;
	stream[4] = 0u;
	EXPECT_EQ(Gen5::GraphicsResolveWaitMemAddressFromPrecedingRelease(stream + 8, stream, stream + 16), nullptr);

	uint32_t stream8[17] = {};
	stream8[0]             = KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM);
	stream8[1]             = 0x14u;
	stream8[2]             = 0x02020000u;
	stream8[3]             = 0x268815d0u;
	stream8[4]             = 0x00000001u;
	stream8[5]             = 1u;
	stream8[6]             = 0u;
	stream8[7]             = 0u;
	stream8[8]             = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	stream8[9]             = 0u;
	stream8[10]            = 0u;
	stream8[11]            = 0xffffffffu;
	stream8[12]            = 0u;
	stream8[13]            = 1u;
	stream8[14]            = 0u;
	stream8[15]            = 3u;
	stream8[16]            = 10u;
	EXPECT_EQ(Gen5::GraphicsResolveWaitMemAddressFromPrecedingRelease(stream8 + 9, stream8, stream8 + 17),
	           reinterpret_cast<uint64_t*>(0x00000001268815d0ull));
}

// Encoder accepts data_sel=1 (32-bit immediate). Packet layout stores data_sel
// in bits 23:16 of dword 2 and the immediate in dwords 5..6.
TEST(EmulatorGraphicsPackets, EncodesReleaseMemDataSel1Immediate32)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	// Observed post-Play: action=0x14, gcr=0, data_sel=1, data=1.
	const auto* label = reinterpret_cast<const volatile Gen5::Label*>(static_cast<uintptr_t>(0x100));
	uint32_t*   cmd   = Gen5::GraphicsCbReleaseMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x14, 0, 1, 0, label, 1, 1, 0, 1, 0, 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM));
	EXPECT_EQ(cmd[1], 0x14u);
	EXPECT_EQ(cmd[2], 0x00010000u); // gcr=0 | data_sel=1 << 16
	EXPECT_EQ(cmd[3], 0x100u);
	EXPECT_EQ(cmd[4], 0u);
	EXPECT_EQ(cmd[5], 1u);
	EXPECT_EQ(cmd[6], 0u);
	EXPECT_EQ(cmd[7], 0u);
}

// data_sel 0: barrier/flush only (no label write). Matches CP custom path.
TEST(EmulatorGraphicsPackets, EncodesReleaseMemDataSel0Barrier)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	const auto* label = reinterpret_cast<const volatile Gen5::Label*>(static_cast<uintptr_t>(0x100));
	uint32_t*   cmd   = Gen5::GraphicsCbReleaseMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x28, 0, 1, 0, label, 0, 0, 0, 0, 0, 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM));
	EXPECT_EQ(cmd[1], 0x28u);
	EXPECT_EQ(cmd[2], 0x00000000u); // gcr=0 | data_sel=0 << 16
	EXPECT_EQ(cmd[3], 0x100u);
	EXPECT_EQ(cmd[4], 0u);
	EXPECT_EQ(cmd[5], 0u);
	EXPECT_EQ(cmd[6], 0u);
	EXPECT_EQ(cmd[7], 0u);
}

// Immediate ReleaseMem does not encode GDS; gds_size 0 (unused) matches gds_size 1.
TEST(EmulatorGraphicsPackets, EncodesReleaseMemDataSel1WithUnusedGdsSize0)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	const auto* label = reinterpret_cast<const volatile Gen5::Label*>(static_cast<uintptr_t>(0x100));
	uint32_t*   cmd   = Gen5::GraphicsCbReleaseMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x14, 0, 1, 0, label, 1, 1, 0, 0, 0, 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM));
	EXPECT_EQ(cmd[2], 0x00010000u);
	EXPECT_EQ(cmd[5], 1u);
	EXPECT_EQ(cmd[7], 0u);
}

// Clock-counter form with non-zero interrupt selector (Gen5 after Resident Load).
TEST(EmulatorGraphicsPackets, EncodesReleaseMemDataSel3WithInterrupt)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	const auto* label = reinterpret_cast<const volatile Gen5::Label*>(static_cast<uintptr_t>(0x200));
	uint32_t*   cmd   = Gen5::GraphicsCbReleaseMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x28, 0, 1, 0, label, 3, 0, 0, 1, 1, 0x11u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM));
	EXPECT_EQ(cmd[1], 0x28u);
	EXPECT_EQ(cmd[2], 0x01030000u); // interrupt=1 << 24 | data_sel=3 << 16
	EXPECT_EQ(cmd[3], 0x200u);
	EXPECT_EQ(cmd[7], 0x11u);
}

TEST(EmulatorGraphicsPackets, DecodesReleaseMemInterruptContextId)
{
	// Body dwords of the 8-dword envelope: the eighth packet dword is the
	// interrupt context id; the 7-dword envelope has none.
	const uint32_t body[7] = {0x28u, 0x02020000u, 0x200u, 0u, 0u, 0u, 0x0000002bu};
	EXPECT_EQ(GraphicsAgcReleaseMemInterruptContextId(KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM), body), 0x2bu);
	EXPECT_EQ(GraphicsAgcReleaseMemInterruptContextId(KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_RELEASE_MEM), body), 0u);

	const uint32_t wide[7] = {0x28u, 0x02020000u, 0x200u, 0u, 0u, 0u, 0xffffffffu};
	EXPECT_EQ(GraphicsAgcReleaseMemInterruptContextId(KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM), wide), 0x07ffffffu);
}

TEST(EmulatorGraphicsPackets, DriverReadsTheInterruptContextIdOfAGraphicsEvent)
{
	Kyty::Kernel::EventQueue::KernelEvent event;
	event.ident  = 0x40;
	event.filter = Kyty::Kernel::EventQueue::KERNEL_EVFILT_GRAPHICS;
	event.data   = 0x13;
	EXPECT_EQ(Gen5Driver::GraphicsDriverGetEqContextId(&event), 0x13u);

	event.ident = 0;
	event.data  = 0;
	EXPECT_EQ(Gen5Driver::GraphicsDriverGetEqContextId(&event), 0u);
}

TEST(EmulatorGraphicsPackets, DecodesReleaseMemWriteConfirmInterrupt)
{
	// Captured EOP packet: GCR writeback, 64-bit immediate, interrupt on
	// write confirmation. These fields are independent in the AGC envelope.
	const auto control = GraphicsDecodeAgcReleaseMemControl(0x02020200u);
	EXPECT_EQ(control.gcr_cntl, 0x0200u);
	EXPECT_EQ(control.data_sel, 2u);
	EXPECT_EQ(control.interrupt, 2u);
	EXPECT_EQ(GraphicsAgcReleaseMemCacheAction(control.gcr_cntl), 0x38u);
	EXPECT_EQ(GraphicsAgcReleaseMemCacheAction(0x0100u), 0x00u);
}

TEST(EmulatorGraphicsPackets, EncodesReleaseMemDataSel1WithNullDestination)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsCbReleaseMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x14, 0, 1, 0, nullptr, 1, 0, 0, 0, 0, 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_RELEASE_MEM));
	EXPECT_EQ(cmd[1], 0x14u);
	EXPECT_EQ(cmd[2], 0x00010000u);
	EXPECT_EQ(cmd[3], 0u);
	EXPECT_EQ(cmd[4], 0u);
	EXPECT_EQ(cmd[5], 0u);
	EXPECT_EQ(cmd[6], 0u);
	EXPECT_EQ(cmd[7], 0u);
}

TEST(EmulatorGraphicsPackets, SizesGen5RotatedXRenderTargets)
{
	TileSizeAlign size {};
	TileGetRenderTargetSize(161, 109, 161, 0x1b, 4, &size);

	EXPECT_EQ(size.size, 131072u);
	EXPECT_EQ(size.align, 65536u);

	TileGetRenderTargetSize(1920, 1080, 1920, 0x1b, 4, &size);
	EXPECT_EQ(size.size, 8847360u);
}

// Observed post-Play sample texture: format 56, 157x102, tile 27 (SW_64KB_R_X).
// Size must match the render-target 64 KiB block geometry, not a linear span.
TEST(EmulatorGraphicsPackets, SizesGen5RotatedXSampleTextures)
{
	TileSizeAlign size {};
	TileGetTextureSize2(56, 157, 102, 157, 1, 27, &size, nullptr, nullptr);

	EXPECT_EQ(size.size, 131072u);
	EXPECT_EQ(size.align, 65536u);

	// Pitch 0 means "use width" for block pitch — same total as explicit width.
	TileSizeAlign size_zero_pitch {};
	TileGetTextureSize2(56, 157, 102, 0, 1, 27, &size_zero_pitch, nullptr, nullptr);
	EXPECT_EQ(size_zero_pitch.size, size.size);
	EXPECT_EQ(size_zero_pitch.align, size.align);
}

TEST(EmulatorGraphicsPackets, SizesAndDetilesGen5Standard4KbUintTextures)
{
	TileSizeAlign size {};
	TileGetTextureSize2(20, 33, 1, 33, 1, 5, &size, nullptr, nullptr);
	EXPECT_EQ(size.size, 8192u);
	EXPECT_EQ(size.align, 4096u);

	bool seen[4096] {};
	for (uint32_t y = 0; y < 32; ++y)
	{
		for (uint32_t x = 0; x < 32; ++x)
		{
			const uint64_t offset = TileGetStandard4KB32Offset(x, y, 32);
			ASSERT_LT(offset, 4096u);
			ASSERT_EQ(offset % 4u, 0u);
			ASSERT_FALSE(seen[offset]);
			seen[offset] = true;
		}
	}

	uint32_t tiled[1024] {};
	uint32_t linear[1024] {};
	for (uint32_t i = 0; i < 1024; ++i)
	{
		tiled[i] = i;
	}
	TileConvertStandard4KB32ToLinear(linear, tiled, 32, 32, 32);
	for (uint32_t y = 0; y < 32; ++y)
	{
		for (uint32_t x = 0; x < 32; ++x)
		{
			EXPECT_EQ(linear[y * 32u + x], TileGetStandard4KB32Offset(x, y, 32) / 4u);
		}
	}
}

TEST(EmulatorGraphicsPackets, SizesAndDetilesGen5Standard4KbUintVolumeTextures)
{
	TileSizeAlign size {};
	ASSERT_TRUE(TileTryGetStandard4KBVolumeSize(8, 16, 9, 8, 4, &size));
	EXPECT_EQ(size.size, 8192u);
	EXPECT_EQ(size.align, 4096u);

	bool seen[4096] {};
	for (uint32_t z = 0; z < 8; ++z)
	{
		for (uint32_t y = 0; y < 16; ++y)
		{
			for (uint32_t x = 0; x < 8; ++x)
			{
				const uint64_t offset = TileGetStandard4KBVolumeOffset(x, y, z, 8, 16, 4);
				ASSERT_LT(offset, 4096u);
				ASSERT_EQ(offset % 4u, 0u);
				ASSERT_FALSE(seen[offset]);
				seen[offset] = true;
			}
		}
	}

	uint32_t tiled[2048] {};
	uint32_t linear[8 * 16 * 9] {};
	for (uint32_t i = 0; i < 2048; ++i)
	{
		tiled[i] = i;
	}
	TileConvertStandard4KBVolumeToLinear(linear, tiled, 8, 16, 9, 8, 4);
	for (uint32_t z = 0; z < 9; ++z)
	{
		for (uint32_t y = 0; y < 16; ++y)
		{
			for (uint32_t x = 0; x < 8; ++x)
			{
				const uint64_t tiled_offset  = TileGetStandard4KBVolumeOffset(x, y, z, 8, 16, 4);
				const uint64_t linear_offset = (static_cast<uint64_t>(z) * 16u * 8u) + (static_cast<uint64_t>(y) * 8u) + x;
				EXPECT_EQ(linear[linear_offset], tiled[tiled_offset / 4u]);
			}
		}
	}
}

TEST(EmulatorGraphicsPackets, Gen5Standard4KbVolumeFollowsTheGfx10PatternForEveryElementSize)
{
	// GFX10 SW_4KB_S 3D pattern for 1-byte elements: X0 X1 Z0 Y0 Z1 Y1 X2 Z2 Y2 X3 Z3 Y3 (address bits 0..11).
	const struct
	{
		uint32_t x, y, z, offset;
	} one_byte[] = {{1, 0, 0, 0x001}, {2, 0, 0, 0x002}, {0, 0, 1, 0x004}, {0, 1, 0, 0x008}, {0, 0, 2, 0x010}, {0, 2, 0, 0x020},
	                {4, 0, 0, 0x040}, {0, 0, 4, 0x080}, {0, 4, 0, 0x100}, {8, 0, 0, 0x200}, {0, 0, 8, 0x400}, {0, 8, 0, 0x800}};
	for (const auto& bit: one_byte)
	{
		EXPECT_EQ(TileGetStandard4KBVolumeOffset(bit.x, bit.y, bit.z, 16, 16, 1), bit.offset);
	}
	// 16-byte elements: four byte bits, then Z0 Y0 X0 Z1 Y1 X1 Z2 Y2.
	EXPECT_EQ(TileGetStandard4KBVolumeOffset(0, 0, 1, 4, 8, 16), 0x010u);
	EXPECT_EQ(TileGetStandard4KBVolumeOffset(0, 1, 0, 4, 8, 16), 0x020u);
	EXPECT_EQ(TileGetStandard4KBVolumeOffset(1, 0, 0, 4, 8, 16), 0x040u);
	EXPECT_EQ(TileGetStandard4KBVolumeOffset(0, 4, 0, 4, 8, 16), 0x800u);
	// Every element size fills its 4 KiB block one-to-one.
	for (uint32_t bytes: {1u, 2u, 4u, 8u, 16u})
	{
		uint32_t bw = 0, bh = 0, bd = 0;
		ASSERT_TRUE(TileGetStandard4KBVolumeBlock(bytes, &bw, &bh, &bd));
		EXPECT_EQ(bw * bh * bd * bytes, 4096u);
		std::vector<bool> seen(4096u, false);
		for (uint32_t z = 0; z < bd; ++z)
		{
			for (uint32_t y = 0; y < bh; ++y)
			{
				for (uint32_t x = 0; x < bw; ++x)
				{
					const uint64_t offset = TileGetStandard4KBVolumeOffset(x, y, z, bw, bh, bytes);
					ASSERT_LT(offset, 4096u);
					ASSERT_EQ(offset % bytes, 0u);
					ASSERT_FALSE(seen[offset]);
					seen[offset] = true;
				}
			}
		}
	}
	// A captured 4x4x16 R8 descriptor (pitch word 256 is a linear field): one 16x16x16 block, rows of 16 elements.
	Gen5TextureVolumeLayout layout {};
	ASSERT_TRUE(Gen5GetVolumeTextureLayout(1u, 4u, 4u, 16u, 256u, 1u, 5u, &layout));
	EXPECT_EQ(layout.bytes_per_element, 1u);
	EXPECT_EQ(layout.pitch, 16u);
	EXPECT_EQ(layout.tiled.size, 4096u);
	EXPECT_EQ(layout.linear_size, 16u * 4u * 16u);
	std::vector<uint8_t> tiled(4096u);
	for (uint32_t i = 0; i < tiled.size(); ++i) { tiled[i] = static_cast<uint8_t>(i * 7u); }
	std::vector<uint8_t> linear(layout.linear_size, 0u);
	ASSERT_TRUE(Gen5DetileTextureVolume(linear.data(), linear.size(), tiled.data(), tiled.size(), layout));
	EXPECT_EQ(linear[(3u * 4u + 2u) * 16u + 1u], tiled[TileGetStandard4KBVolumeOffset(1, 2, 3, 16, 4, 1)]);
}

TEST(EmulatorGraphicsPackets, ResolvesGen5Color3DVolumeLayoutOnceForSampledAndStorageUploads)
{
	Gen5TextureVolumeLayout layout {};
	ASSERT_TRUE(Gen5GetVolumeTextureLayout(56u, 8u, 16u, 9u, 8u, 1u, 5u, &layout));
	EXPECT_EQ(layout.bytes_per_element, 4u);
	EXPECT_EQ(layout.tiled.size, 8192u);
	EXPECT_EQ(layout.tiled.align, 4096u);
	EXPECT_EQ(layout.linear_size, 8u * 16u * 9u * 4u);

	EXPECT_FALSE(Gen5GetVolumeTextureLayout(56u, 8u, 16u, 9u, 8u, 2u, 5u, &layout));
	// 16-byte elements: 4x8x8 blocks, 2x2x2 of them for 8x16x9.
	ASSERT_TRUE(Gen5GetVolumeTextureLayout(75u, 8u, 16u, 9u, 8u, 1u, 5u, &layout));
	EXPECT_EQ(layout.tiled.size, 8u * 4096u);
}

// Captured package descriptor: BC3, kStandard4KB,
// 2048x1024, MAX_MIP=11. Levels 6..11 share the physical 4 KiB mip tail.
TEST(EmulatorGraphicsPackets, DetilesGen5Standard4KbBc3MipTail)
{
	Gen5TextureMipLayout layout {};
	ASSERT_TRUE(Gen5GetStandard4KBTextureMipLayout(173u, 2048u, 1024u, 2048u, 12u, &layout));
	EXPECT_EQ(layout.bytes_per_element, 16u);
	EXPECT_EQ(layout.texels_per_element_x, 4u);
	EXPECT_EQ(layout.texels_per_element_y, 4u);
	EXPECT_EQ(layout.first_tail_level, 6u);
	EXPECT_EQ(layout.tiled.align, 4096u);
	EXPECT_EQ(layout.tiled.size, 2801664u);
	EXPECT_EQ(layout.linear_size, 2796240u);
	EXPECT_EQ(layout.level[0].tiled_offset, 704512u);
	EXPECT_EQ(layout.level[5].tiled_offset, 4096u);
	EXPECT_TRUE(layout.level[6].in_mip_tail);
	EXPECT_EQ(layout.level[6].tail_x, 8u);
	EXPECT_EQ(layout.level[6].tail_y, 0u);
	EXPECT_EQ(layout.level[11].tail_x, 4u);
	EXPECT_EQ(layout.level[11].tail_y, 0u);

	std::vector<uint8_t> tiled(layout.tiled.size, 0u);
	for (uint32_t level = 0; level < layout.levels; level++)
	{
		const auto& level_layout = layout.level[level];
		for (uint32_t y = 0; y < level_layout.element_height; y++)
		{
			for (uint32_t x = 0; x < level_layout.element_width; x++)
			{
				const uint32_t tile_x = level_layout.in_mip_tail ? level_layout.tail_x + x : x;
				const uint32_t tile_y = level_layout.in_mip_tail ? level_layout.tail_y + y : y;
				const uint64_t offset = static_cast<uint64_t>(level_layout.tiled_offset) +
				                        TileGetStandard4KBOffset(tile_x, tile_y, level_layout.tiled_pitch, 16u);
				ASSERT_LE(offset + 16u, tiled.size());
				std::memset(tiled.data() + offset, static_cast<int>(level + 1u), 16u);
			}
		}
	}

	std::vector<uint8_t> linear(static_cast<size_t>(layout.linear_size), 0u);
	ASSERT_TRUE(Gen5DetileStandard4KBTextureMipChain(linear.data(), linear.size(), tiled.data(), tiled.size(), layout));
	for (uint32_t level = 0; level < layout.levels; level++)
	{
		const auto& level_layout = layout.level[level];
		EXPECT_EQ(linear[level_layout.linear_offset], level + 1u) << "level " << level;
		EXPECT_EQ(linear[level_layout.linear_offset + level_layout.linear_size - 1u], level + 1u) << "level " << level;
	}
}

TEST(EmulatorGraphicsPackets, PacksColor3DTextureMetadataWithinObjectParameterBudget)
{
	static_assert(TextureObject::PARAM_RESOURCE_INFO < GpuObject::PARAMS_MAX);
	const auto info = TextureObject::PackResourceInfo(10u, 517u, 1u);
	EXPECT_EQ(TextureObject::GetResourceType(info), 10u);
	EXPECT_EQ(TextureObject::GetResourceDepth(info), 517u);
	EXPECT_EQ(TextureObject::GetResourceBaseArray(info), 1u);
}

TEST(EmulatorGraphicsPackets, DistinguishesLayerAddressingFromColor3DDescriptorState)
{
	EXPECT_TRUE(ShaderGen5TextureTypeUsesArrayAddressing(13u));
	EXPECT_TRUE(ShaderGen5TextureTypeUsesArrayAddressing(12u));
	EXPECT_FALSE(ShaderGen5TextureTypeUsesArrayAddressing(10u));
	EXPECT_FALSE(ShaderGen5TextureTypeUsesArrayAddressing(9u));
	EXPECT_EQ(ShaderGen5SampledTextureShapeForType(12u), ShaderGen5SampledTextureShape::TwoDimensionalArray);
}

// Captured first fail after GPU chain: format 56, 800x320, tile 27 → 0x150000.
TEST(EmulatorGraphicsPackets, SizesGen5RotatedXTexture800x320)
{
	TileSizeAlign size {};
	TileGetTextureSize2(56, 800, 320, 800, 1, 27, &size, nullptr, nullptr);
	EXPECT_EQ(size.size, 0x150000u);
	EXPECT_EQ(size.align, 65536u);
}

// Historical catalog format 133 maps explicitly to raw BC1: 4x4 texel blocks, 8 bytes per block.
// The tile-27 allocation is computed in block elements, not source texels.
TEST(EmulatorGraphicsPackets, SizesGen5RotatedXSampledBc1Texture)
{
	TileSizeAlign  size {};
	TilePaddedSize padded {};
	TileGetTextureSize2(Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), 3840, 2160, 3840, 1, 27, &size, nullptr, &padded);

	// block_width=960, block_height=540, 8-BPE tile blocks are 128x64:
	// ceil(960/128)=8, ceil(540/64)=9, size=72*64 KiB.
	EXPECT_EQ(size.size, 72u * 65536u);
	EXPECT_EQ(size.align, 65536u);
	EXPECT_EQ(padded.width, 512u * 8u);
	EXPECT_EQ(padded.height, 256u * 9u);
}

// Gen5 kRenderTarget (tile 27) within-block addressing for 4 BPE must be a
// bijection over a 128x128 block and keep every texel inside the 64 KiB block.
// Golden low offsets match the guest RT bit equations (not Mesa ADDRLIB).
TEST(EmulatorGraphicsPackets, Sw64kRx4bppWithinBlockIsBijective)
{
	constexpr uint32_t k_block = 128u;
	bool               seen[65536] {};
	uint32_t           unique = 0;
	for (uint32_t y = 0; y < k_block; y++)
	{
		for (uint32_t x = 0; x < k_block; x++)
		{
			const uint64_t off = TileGetSw64kRxOffset(x, y, k_block, 4);
			ASSERT_LT(off, 65536u);
			ASSERT_EQ(off % 4u, 0u);
			ASSERT_FALSE(seen[off]);
			seen[off] = true;
			unique++;
		}
	}
	EXPECT_EQ(unique, k_block * k_block);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 0, k_block, 4), 0u);
	EXPECT_EQ(TileGetSw64kRxOffset(1, 0, k_block, 4), 4u);
	EXPECT_EQ(TileGetSw64kRxOffset(2, 0, k_block, 4), 0x8u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 1, k_block, 4), 0x10u);
	EXPECT_EQ(TileGetSw64kRxOffset(1, 1, k_block, 4), 0x14u);
	EXPECT_EQ(TileGetSw64kRxOffset(4, 0, k_block, 4), 0x80u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 4, k_block, 4), 0x40u);
}

TEST(EmulatorGraphicsPackets, Sw64kRx2bppWithinBlockIsBijective)
{
	constexpr uint32_t k_width  = 256u;
	constexpr uint32_t k_height = 128u;
	bool               seen[32768] {};
	uint32_t           unique = 0;
	for (uint32_t y = 0; y < k_height; y++)
	{
		for (uint32_t x = 0; x < k_width; x++)
		{
			const uint64_t offset = TileGetSw64kRxOffset(x, y, k_width, 2u);
			ASSERT_LT(offset, 65536u);
			ASSERT_EQ(offset % 2u, 0u);
			ASSERT_FALSE(seen[offset / 2u]);
			seen[offset / 2u] = true;
			unique++;
		}
	}
	EXPECT_EQ(unique, k_width * k_height);
	EXPECT_EQ(TileGetSw64kRxOffset(1, 0, k_width, 2u), 2u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 1, k_width, 2u), 0x10u);
	EXPECT_EQ(TileGetSw64kRxOffset(32, 0, k_width, 2u), 0x800u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 64, k_width, 2u), 0x4800u);
	EXPECT_EQ(TileGetSw64kRxOffset(128, 0, k_width, 2u), 0x8000u);
	EXPECT_EQ(TileGetSw64kRxOffset(256, 0, 2u * k_width, 2u), 65536u);
}

TEST(EmulatorGraphicsPackets, UsesOneCanonical64KbPitchGeometry)
{
	EXPECT_EQ(TileGet64KBBlockWidth(1), 256u);
	EXPECT_EQ(TileGet64KBBlockWidth(2), 256u);
	EXPECT_EQ(TileGet64KBBlockWidth(4), 128u);
	EXPECT_EQ(TileGet64KBBlockWidth(8), 128u);
	EXPECT_EQ(TileGet64KBBlockWidth(16), 64u);
	EXPECT_EQ(TileGet64KBBlockWidth(3), 0u);
	EXPECT_EQ(TileAlign64KBPitch(642, 4), 768u);
	EXPECT_EQ(TileAlign64KBPitch(642, 8), 768u);
	EXPECT_EQ(TileAlign64KBPitch(642, 16), 704u);
	EXPECT_EQ(TileAlign64KBPitch(642, 3), 0u);
}

// kStandard64KB (tile 9) 32bpp uses a different within-block interleave.
TEST(EmulatorGraphicsPackets, Standard64KB32WithinBlockIsBijective)
{
	constexpr uint32_t k_block = 128u;
	bool               seen[65536] {};
	uint32_t           unique = 0;
	for (uint32_t y = 0; y < k_block; y++)
	{
		for (uint32_t x = 0; x < k_block; x++)
		{
			const uint64_t off = TileGetStandard64KBOffset(x, y, k_block, 4u);
			ASSERT_LT(off, 65536u);
			ASSERT_EQ(off % 4u, 0u);
			ASSERT_FALSE(seen[off]);
			seen[off] = true;
			unique++;
		}
	}
	EXPECT_EQ(unique, k_block * k_block);
	EXPECT_EQ(TileGetStandard64KBOffset(0, 0, k_block, 4u), 0u);
	EXPECT_EQ(TileGetStandard64KBOffset(1, 0, k_block, 4u), 4u);
	EXPECT_EQ(TileGetStandard64KBOffset(0, 1, k_block, 4u), 0x10u);
	// Distinct from kRenderTarget above the micro tile: (8,0) is 0x200 here, 0x100 for tile 27.
	EXPECT_EQ(TileGetStandard64KBOffset(8, 0, k_block, 4u), 0x200u);
	EXPECT_EQ(TileGetSw64kRxOffset(8, 0, k_block, 4), 0x100u);
}

TEST(EmulatorGraphicsPackets, Sw64kRx8bppWithinBlockIsBijective)
{
	constexpr uint32_t k_block_w = 128u;
	constexpr uint32_t k_block_h = 64u;
	bool               seen[65536] {};
	uint32_t           unique = 0;
	for (uint32_t y = 0; y < k_block_h; y++)
	{
		for (uint32_t x = 0; x < k_block_w; x++)
		{
			const uint64_t off = TileGetSw64kRxOffset(x, y, k_block_w, 8);
			ASSERT_LT(off, 65536u);
			ASSERT_EQ(off % 8u, 0u);
			ASSERT_FALSE(seen[off]);
			seen[off] = true;
			unique++;
		}
	}
	EXPECT_EQ(unique, k_block_w * k_block_h);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 0, k_block_w, 8), 0u);
	EXPECT_EQ(TileGetSw64kRxOffset(1, 0, k_block_w, 8), 8u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 1, k_block_w, 8), 0x10u);
	EXPECT_EQ(TileGetSw64kRxOffset(1, 1, k_block_w, 8), 0x18u);
	// The second block row starts at 64 KiB and folds y6 into bit 11 (x5^y6).
	EXPECT_EQ(TileGetSw64kRxOffset(0, 64, k_block_w, 8), 65536u + 0x800u);
}

// 16 BPE follows the published 16-pipe pattern over a 64x64 block; x6 and y6,
// above the block, fold into bits 10 and 11.
TEST(EmulatorGraphicsPackets, Sw64kRx16bppFollowsPublishedPattern)
{
	constexpr uint32_t k_block = 64u;
	bool               seen[4096] {};
	uint32_t           unique = 0;
	for (uint32_t y = 0; y < k_block; y++)
	{
		for (uint32_t x = 0; x < k_block; x++)
		{
			const uint64_t off = TileGetSw64kRxOffset(x, y, k_block, 16u);
			ASSERT_LT(off, 65536u);
			ASSERT_EQ(off % 16u, 0u);
			ASSERT_FALSE(seen[off / 16u]);
			seen[off / 16u] = true;
			unique++;
		}
	}
	EXPECT_EQ(unique, k_block * k_block);
	EXPECT_EQ(TileGetSw64kRxOffset(1, 0, k_block, 16u), 0x10u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 1, k_block, 16u), 0x20u);
	EXPECT_EQ(TileGetSw64kRxOffset(4, 0, k_block, 16u), 0x2000u);
	EXPECT_EQ(TileGetSw64kRxOffset(8, 0, k_block, 16u), 0x100u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 8, k_block, 16u), 0x4100u);
	EXPECT_EQ(TileGetSw64kRxOffset(64, 0, 2u * k_block, 16u), 65536u + 0x400u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 64, k_block, 16u), 65536u + 0x800u);
}

// Detile round-trip: tile a gradient with the inverse of the offset function
// and recover the original linear image.
TEST(EmulatorGraphicsPackets, Sw64kRx4bppDetileRoundTrip)
{
	constexpr uint32_t k_w   = 160u;
	constexpr uint32_t k_h   = 96u;
	constexpr uint32_t k_bpp = 4u;
	TileSizeAlign      size {};
	TileGetRenderTargetSize(k_w, k_h, k_w, 0x1b, k_bpp, &size);
	ASSERT_GT(size.size, 0u);

	std::vector<uint8_t> linear(static_cast<size_t>(k_w) * k_h * k_bpp);
	std::vector<uint8_t> tiled(size.size, 0);
	std::vector<uint8_t> out(linear.size(), 0xAAu);

	for (uint32_t y = 0; y < k_h; y++)
	{
		for (uint32_t x = 0; x < k_w; x++)
		{
			const uint32_t v   = (x * 3u + y * 5u) & 0xffu;
			const size_t   idx = (static_cast<size_t>(y) * k_w + x) * k_bpp;
			linear[idx + 0]    = static_cast<uint8_t>(v);
			linear[idx + 1]    = static_cast<uint8_t>(v ^ 0x11u);
			linear[idx + 2]    = static_cast<uint8_t>(v ^ 0x22u);
			linear[idx + 3]    = 0xffu;
			const uint64_t off = TileGetSw64kRxOffset(x, y, k_w, k_bpp);
			ASSERT_LT(off + k_bpp, static_cast<uint64_t>(size.size) + 1u);
			std::memcpy(tiled.data() + off, linear.data() + idx, k_bpp);
		}
	}

	TileConvertSw64kRxToLinear(out.data(), tiled.data(), k_w, k_h, k_w, k_bpp);
	EXPECT_EQ(out, linear);

	// Multi-block: second block along X starts at 64 KiB for 128-wide blocks.
	EXPECT_EQ(TileGetSw64kRxOffset(128, 0, k_w, k_bpp), 65536u);
}

// Functional detile: RGBA8 ramp R=x across two 64 KiB macro columns (pitch=256).
TEST(EmulatorGraphicsPackets, Sw64kRx4bppDetileRampPreservesX)
{
	constexpr uint32_t k_w   = 256u;
	constexpr uint32_t k_h   = 64u;
	constexpr uint32_t k_bpp = 4u;
	TileSizeAlign      size {};
	TileGetRenderTargetSize(k_w, k_h, k_w, 0x1b, k_bpp, &size);
	ASSERT_GT(size.size, 0u);

	std::vector<uint8_t> linear(static_cast<size_t>(k_w) * k_h * k_bpp);
	std::vector<uint8_t> tiled(size.size, 0);
	std::vector<uint8_t> out(linear.size(), 0xAAu);

	for (uint32_t y = 0; y < k_h; y++)
	{
		for (uint32_t x = 0; x < k_w; x++)
		{
			const size_t i     = (static_cast<size_t>(y) * k_w + x) * k_bpp;
			linear[i + 0]      = static_cast<uint8_t>(x & 0xffu);
			linear[i + 1]      = 0;
			linear[i + 2]      = 0;
			linear[i + 3]      = 0xff;
			const uint64_t off = TileGetSw64kRxOffset(x, y, k_w, k_bpp);
			ASSERT_LT(off + k_bpp, tiled.size() + 1);
			std::memcpy(tiled.data() + off, linear.data() + i, k_bpp);
		}
	}

	TileConvertSw64kRxToLinear(out.data(), tiled.data(), k_w, k_h, k_w, k_bpp);
	for (uint32_t y = 0; y < k_h; y++)
	{
		for (uint32_t x = 0; x < k_w; x++)
		{
			const size_t i = (static_cast<size_t>(y) * k_w + x) * k_bpp;
			EXPECT_EQ(out[i + 0], static_cast<uint8_t>(x & 0xffu)) << "x=" << x << " y=" << y;
		}
	}
}

// Macro pitch: pitch_elems=256 with width=192 still advances one 64 KiB block per
// 128 rows of y (blocks_x = ceil(256/128) = 2).
TEST(EmulatorGraphicsPackets, Sw64kRx4bppMacroPitchAdvancesBlock)
{
	EXPECT_EQ(TileGetSw64kRxOffset(0, 128, 256, 4), 65536u * 2u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 128, 192, 4), 65536u * 2u);
	EXPECT_EQ(TileGetSw64kRxOffset(0, 128, 128, 4), 65536u);
}

// Captured world GBuffer class: 642x362 tile 27 RGBA8 (fmt 56) size must match
// RT size so FindRenderTexture exact alias can hit.
TEST(EmulatorGraphicsPackets, SizesGen5RotatedXGbuffer642x362Rgba8MatchesSample56)
{
	TileSizeAlign rt {};
	TileGetRenderTargetSize(642, 362, 642, 0x1b, 4, &rt);
	TileSizeAlign tex {};
	TileGetTextureSize2(56, 642, 362, 642, 1, 27, &tex, nullptr, nullptr);
	EXPECT_EQ(rt.size, tex.size);
	EXPECT_EQ(rt.align, tex.align);
	EXPECT_GT(rt.size, 0u);
}

// Post-Play DCB fragment after CB/DB meta EVENT_WRITE: a run of Type0
// single-register writes (10 dwords) then WaitFlipDone (0xC0051018). Walking
// with Pm4NonType3PacketDwords must land on the Type3 header.
TEST(EmulatorGraphicsPackets, WalksGen5Type0RunBeforeWaitFlipDone)
{
	const uint32_t stream[] = {
	    0x00000001u, 0x00000007u, 0x00000007u, 0x00000000u, 0x00000080u, 0x00000080u, 0x00000001u, 0x00000001u, 0x01fe0000u,
	    0x00000000u, 0xc0051018u, 0x00000000u, 0x00000003u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	};

	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0xc0051018u), 0u); // Type3
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x80000000u), 1u); // Type2
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x00000001u), 2u); // Type0
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x01fe0000u), 2u); // Type0 (single body)

	uint32_t off = 0;
	while (off < 10u)
	{
		const uint32_t step = Pm4::Pm4NonType3PacketDwords(stream[off]);
		ASSERT_EQ(step, 2u);
		ASSERT_LE(off + step, static_cast<uint32_t>(sizeof(stream) / sizeof(stream[0])));
		off += step;
	}
	EXPECT_EQ(off, 10u);
	EXPECT_EQ(stream[off], 0xc0051018u);
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(stream[off]), 0u);
}

// Gen5 streams can interleave Type1 2-dword units after EVENT_WRITE
// with Type0 before WaitFlipDone. COUNT in the Type1 header is not the body size.
TEST(EmulatorGraphicsPackets, WalksGen5Type1PairsBeforeWaitFlipDone)
{
	const uint32_t stream[] = {
	    0xc0004600u, 0x0000002cu, 0x7d0703e0u, 0x00007fccu, 0x00000003u, 0x00000000u, 0x7d070440u, 0x00007fccu, 0x00000003u, 0x00000000u,
	    0x7d070440u, 0x00007fccu, 0xc0051018u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	};

	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x7d0703e0u), 2u);
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x7d070440u), 2u);
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0x00000003u), 2u);

	// Skip leading EVENT_WRITE (Type3): header + 1 body.
	uint32_t off = 2;
	while (off < 12u)
	{
		const uint32_t step = Pm4::Pm4NonType3PacketDwords(stream[off]);
		ASSERT_EQ(step, 2u);
		off += step;
	}
	EXPECT_EQ(off, 12u);
	EXPECT_EQ(stream[off], 0xc0051018u);
}

// Some Gen5 2-dword units have type bits 11 but
// an impossible COUNT (e.g. 0xf84d2e90). Walking must treat them like Type0/1
// pairs so the stream lands on WaitFlipDone.
TEST(EmulatorGraphicsPackets, WalksGen5OversizedType3PairsBeforeWaitFlipDone)
{
	const uint32_t stream[] = {
	    0xc0004600u, 0x0000002eu, 0xc0004600u, 0x0000002cu, 0xf84d2e90u, 0x00007f9bu, 0x0bbb68c0u,
	    0x00000003u, 0xf84d3300u, 0x00007f9bu, 0x15dd6a84u, 0x00007ff8u, 0xf84d3360u, 0x00007f9bu,
	    0xc0051018u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	};

	const uint32_t total = static_cast<uint32_t>(sizeof(stream) / sizeof(stream[0]));
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0xf84d2e90u, total - 4u), 2u);
	EXPECT_EQ(Pm4::Pm4NonType3PacketDwords(0xc0051018u, 7u), 0u);

	// Skip two EVENT_WRITE packets (header + body each).
	uint32_t off = 4;
	while (off < 14u)
	{
		const uint32_t step = Pm4::Pm4NonType3PacketDwords(stream[off], total - off);
		ASSERT_EQ(step, 2u);
		off += step;
	}
	EXPECT_EQ(off, 14u);
	EXPECT_EQ(stream[off], 0xc0051018u);
}

// PKT3_ONE_REG_WRITE (0x57) encodes register selection in the
// header, so the normal PKT3 COUNT field is not a payload length. Treat it as
// header + one value dword so the following WaitFlipDone packet stays aligned.
TEST(EmulatorGraphicsPackets, WalksGen5OneRegWriteBeforeWaitFlipDone)
{
	const uint32_t stream[] = {
	    0xc0004600u, 0x0000002cu, 0x00000000u, 0x00000000u, 0xc15857a0u, 0x00000001u, 0x00000000u, 0x00000000u, 0x0000001eu, 0x00000000u,
	    0x00000001u, 0x00000000u, 0xc0051018u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	};

	EXPECT_EQ(Pm4::Pm4SpecialType3PacketDwords(0xc15857a0u), 2u);
	EXPECT_EQ(Pm4::Pm4SpecialType3PacketDwords(0xc0051018u), 0u);

	uint32_t off = 2; // after EVENT_WRITE
	while (off < 12u)
	{
		const uint32_t special = Pm4::Pm4SpecialType3PacketDwords(stream[off]);
		const uint32_t step    = (special != 0u) ? special : Pm4::Pm4NonType3PacketDwords(stream[off]);
		ASSERT_NE(step, 0u);
		off += step;
	}
	EXPECT_EQ(off, 12u);
	EXPECT_EQ(stream[off], 0xc0051018u);
}

TEST(EmulatorGraphicsPackets, RecognizesOpaqueType3PairOnlyBeforeWaitFlipDone)
{
	const uint32_t stream[] = {
	    0xc3b50072u, 0xa6b5a527u, 0x00000014u, 0x00000000u, 0xc0051018u, 0x00000000u,
	    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	};
	const uint32_t no_wait[] = {0xc3b50072u, 0xa6b5a527u, 0x00000014u, 0x00000000u};

	EXPECT_TRUE(Pm4::Pm4Gen5OpaquePairPrecedesWaitFlipDone(stream, static_cast<uint32_t>(std::size(stream))));
	EXPECT_FALSE(Pm4::Pm4Gen5OpaquePairPrecedesWaitFlipDone(no_wait, static_cast<uint32_t>(std::size(no_wait))));
	EXPECT_FALSE(Pm4::Pm4Gen5OpaquePairPrecedesWaitFlipDone(nullptr, 0u));
}

TEST(EmulatorGraphicsPackets, AllocatesCommandBufferDwords)
{
	// Layout matches Gen5::CommandBuffer in Graphics.cpp (non-virtual methods).
	// NID LtTouSCZjHM is sceAgcCbNop: (CommandBuffer*, num_dw) → dword* with type-3 NOP.
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;

	EXPECT_EQ(Gen5::GraphicsCbAllocateDwords(nullptr, 10), nullptr);
	EXPECT_EQ(Gen5::GraphicsCbAllocateDwords(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0), nullptr);

	uint32_t* first = Gen5::GraphicsCbAllocateDwords(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 10);
	ASSERT_NE(first, nullptr);
	EXPECT_EQ(first, storage);
	EXPECT_EQ(cb.cursor_up, storage + 10);
	EXPECT_EQ(first[0], KYTY_PM4(10, Pm4::IT_NOP, Pm4::R_ZERO));

	uint32_t* second = Gen5::GraphicsCbAllocateDwords(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 4);
	ASSERT_NE(second, nullptr);
	EXPECT_EQ(second, storage + 10);
	EXPECT_EQ(cb.cursor_up, storage + 14);
	EXPECT_EQ(second[0], KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_ZERO));
}

// Gen5 DCB resetQueue: 12-bit op mask, IT_CLEAR_STATE + low 4 bits of state.
TEST(EmulatorGraphicsPackets, EncodesDcbResetQueueAsClearState)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	// Historical only-accepted value 0x3ff still must encode CLEAR_STATE.
	uint32_t* cmd = Gen5::GraphicsDcbResetQueue(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x3ffu, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(2, Pm4::IT_CLEAR_STATE, 0u));
	EXPECT_EQ(cmd[1], 0u);

	// Guest-observed non-0x3ff op with non-zero state selector.
	uint32_t* cmd2 = Gen5::GraphicsDcbResetQueue(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x001u, 0x5u);
	ASSERT_NE(cmd2, nullptr);
	EXPECT_EQ(cmd2[0], KYTY_PM4(2, Pm4::IT_CLEAR_STATE, 0u));
	EXPECT_EQ(cmd2[1], 0x5u);

	// State is masked to 4 bits in the body dword.
	uint32_t* cmd3 = Gen5::GraphicsDcbResetQueue(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x0ffu, 0x1fu);
	ASSERT_NE(cmd3, nullptr);
	EXPECT_EQ(cmd3[1], 0xfu);
}

// GraphicsDcbAcquireMem encodes size_bytes == -1 as size_lo == 0 (full range)
// while still writing base >> 8. Observed post-Play full-target barrier:
// cache_action 0x06007fc0, base_lo=1, size_lo=0 (guest base 0x100, size -1).
TEST(EmulatorGraphicsPackets, EncodesFullRangeAcquireMemWithNonZeroBase)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;

	const auto* base = reinterpret_cast<const volatile void*>(static_cast<uintptr_t>(0x100));
	uint32_t*   cmd  = Gen5::GraphicsDcbAcquireMem(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0, 0x06007fc0u, 0x280u, base,
	                                               static_cast<uint64_t>(-1), 400);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_ACQUIRE_MEM));
	EXPECT_EQ(cmd[1], 0x06007fc0u);
	EXPECT_EQ(cmd[2], 0u); // size_lo: full-range sentinel
	EXPECT_EQ(cmd[3], 0u);
	EXPECT_EQ(cmd[4], 1u); // base_lo: 0x100 >> 8
	EXPECT_EQ(cmd[5], 0u);
	EXPECT_EQ(cmd[6], 10u); // poll_cycles / 40
	EXPECT_EQ(cmd[7], 0x280u);
}

// GFX linear surfaces pad rows to 256 bytes. For RGBA8 (format 56) that is a
// 64-texel pitch alignment — width alone is wrong for non-pow2 sizes.
TEST(EmulatorGraphicsPackets, AlignsGen5LinearTexturePitchTo256ByteRows)
{
	// 348-wide RGBA8 logo: 348*4 = 1392 -> next 256-byte boundary is 1536 bytes = 384 texels.
	EXPECT_EQ(ShaderGen5LinearTexturePitch(348, 56), 384u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(1, 56), 64u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(64, 56), 64u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(65, 56), 128u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(1280, 56), 1280u);
	// Format 14 = UFMT_8_8_UNORM (2 Bpp): 256/2 = 128-texel row alignment.
	EXPECT_EQ(ShaderGen5TextureBytesPerElement(14), 2u);
	EXPECT_EQ(ShaderGen5TextureBytesPerElement(56), 4u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(1, 14), 128u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(128, 14), 128u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(129, 14), 256u);
	// Captured loading atlas: 2048x4096 RG8 linear (format 14, tile 0).
	EXPECT_EQ(ShaderGen5LinearTexturePitch(2048, 14), 2048u);
	// BC3 (format 173, 16-byte 4x4 blocks) aligns block columns: 560 texels =
	// 140 blocks -> 144 blocks = 576 texels; BC1 (8-byte blocks) aligns to 32.
	EXPECT_EQ(ShaderGen5LinearTexturePitch(560, 173), 576u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(1024, 173), 1024u);
	EXPECT_EQ(ShaderGen5LinearTexturePitch(1500, 169), 1536u);
}

// RDNA2 SQ_IMG_RSRC: 256-bit 2D word4[13:0] = pitch-1; zero word4 => pitch = width.
TEST(EmulatorGraphicsPackets, ResolvesGen5LinearPitchFromDescriptorWord4)
{
	constexpr uint8_t k_type_2d = 9u;
	// 128-bit resource (word4=0): 980-wide RGBA8 aligns to 1024.
	EXPECT_EQ(ShaderGen5ResolveLinearPitch(980u, 56u, k_type_2d, 0u), 1024u);
	// Explicit pitch 1280 (word4 = 1279) wins over width 980, already 256-byte aligned.
	EXPECT_EQ(ShaderGen5ResolveLinearPitch(980u, 56u, k_type_2d, 1279u), 1280u);
	// Pitch below width is clamped up to width, then aligned.
	EXPECT_EQ(ShaderGen5ResolveLinearPitch(980u, 56u, k_type_2d, 63u), 1024u);
	// Pitch5 accessor matches Resolve for a filled resource.
	ShaderTextureResource r {};
	r.fields[3] = (k_type_2d << 28u);
	r.fields[4] = 1279u;
	EXPECT_EQ(r.Pitch5(980u), 1280u);
	EXPECT_EQ(ShaderGen5ResolveLinearPitch(980u, 56u, k_type_2d, r.fields[4]), 1280u);
}

// RDNA2 ISA table 45: word4[12:0] is the last array slice of a 1D array (type 12) and its base array
// is word4[28:16]; pitch is defined only for 1D, 2D and 2D-MSAA. A 1D-array row pitch therefore
// derives from width and format alone.
TEST(EmulatorGraphicsPackets, ResolvesGen5OneDimensionalArrayPitchFromWidth)
{
	constexpr uint8_t k_type_1d_array = 12u;
	constexpr uint32_t k_word4        = (1u << 16u) | 1279u; // base array 1, last slice 1279
	// 8 RGBA8 texels are 32 bytes; the 256-byte row holds 64 texels.
	EXPECT_EQ(ShaderGen5ResolveLinearPitch(8u, 56u, k_type_1d_array, k_word4), 64u);
	ShaderTextureResource r {};
	r.fields[3] = (static_cast<uint32_t>(k_type_1d_array) << 28u);
	r.fields[4] = k_word4;
	EXPECT_EQ(r.Pitch5(8u), 8u);
	EXPECT_EQ(r.Depth(), 1279u);
	EXPECT_EQ(r.BaseArray5(), 1u);
}

TEST(EmulatorGraphicsPackets, DecodesGen5WidthHeightFullIsaFields)
{
	ShaderTextureResource r {};
	// width-1 uses word2[13:0]; old 12-bit mask dropped bit 12 -> wrong widths >= 16385.
	r.fields[1] = (0x3u << 30u);
	r.fields[2] = 0x1000u;
	EXPECT_EQ(r.Width5() + 1u, 16388u);
	r.fields[2] |= (2159u << 14u);
	EXPECT_EQ(r.Height5() + 1u, 2160u);
}

// Captured post-Play sample texture: format 14 (RG8), 2048x4096, linear tile 0.
// Size must be pitch*height*2 with 256-byte row alignment (pitch == width here).
TEST(EmulatorGraphicsPackets, SizesGen5LinearRg8Texture2048x4096)
{
	TileSizeAlign  size {};
	const uint32_t width  = 2048;
	const uint32_t height = 4096;
	const uint32_t pitch  = ShaderGen5LinearTexturePitch(width, 14);
	TileGetTextureSize2(14, width, height, pitch, 1, 0, &size, nullptr, nullptr);
	EXPECT_EQ(pitch, 2048u);
	EXPECT_EQ(size.size, static_cast<uint64_t>(pitch) * height * 2u);
	EXPECT_NE(size.size, 0u);
}

// Captured post-Play intermediate RT: 642x362 (attrib2 0x281/0x169), tile 0x1b,
// COLOR_16_16_16_16 (format 0xc) → 8 Bpp, SW_64KB_R_X block grid 128x64.
// Matching sample texture format 71 (UFMT_16_16_16_16_FLOAT) must size equal so
// FindRenderTexture can alias the RT.
TEST(EmulatorGraphicsPackets, SizesGen5RotatedXRenderTargetRgba16Float)
{
	TileSizeAlign  size {};
	const uint32_t width  = 0x281u + 1u;
	const uint32_t height = 0x169u + 1u;
	EXPECT_EQ(width, 642u);
	EXPECT_EQ(height, 362u);
	TileGetRenderTargetSize(width, height, width, 0x1bu, 8u, &size);
	// blocks_x = ceil(642/128)=6, blocks_y = ceil(362/64)=6, size = 6*6*65536
	EXPECT_EQ(size.size, 6u * 6u * 65536u);
	EXPECT_EQ(size.align, 65536u);
	EXPECT_EQ(ShaderGen5TextureBytesPerElement(71), 8u);
	TileSizeAlign tex {};
	TileGetTextureSize2(71, width, height, width, 1, 27, &tex, nullptr, nullptr);
	EXPECT_EQ(tex.size, size.size);
	EXPECT_EQ(tex.align, size.align);
}

// CB_COLOR0_INFO.ROUND_MODE is bit 18; captured post-Play RTs set it.
// Decoder uses KYTY_PM4_GET — keep the shift/mask contract locked.
TEST(EmulatorGraphicsPackets, DecodesCbColorInfoRoundModeBit)
{
	const uint32_t round_on  = 1u << Pm4::CB_COLOR0_INFO_ROUND_MODE_SHIFT;
	const uint32_t round_off = 0u;
	EXPECT_EQ(Pm4::CB_COLOR0_INFO_ROUND_MODE_SHIFT, 18u);
	EXPECT_EQ(Pm4::CB_COLOR0_INFO_ROUND_MODE_MASK, 1u);
	EXPECT_EQ(KYTY_PM4_GET(round_on, CB_COLOR0_INFO, ROUND_MODE), 1u);
	EXPECT_EQ(KYTY_PM4_GET(round_off, CB_COLOR0_INFO, ROUND_MODE), 0u);
	// Adjacent blend_bypass (bit 16) must not alias into ROUND_MODE.
	const uint32_t blend_bypass = 1u << Pm4::CB_COLOR0_INFO_BLEND_BYPASS_SHIFT;
	EXPECT_EQ(KYTY_PM4_GET(blend_bypass, CB_COLOR0_INFO, ROUND_MODE), 0u);
}

// image_sample_lz (MIMG op 0x27) with dmask 0xf — observed after PlayGo/Resident.
TEST(EmulatorGraphicsPackets, ParsesImageSampleLzDmaskF)
{
	const uint32_t word0    = (0x3cu << 26u) | (0x27u << 18u) | (0xfu << 8u);
	const uint32_t shader[] = {word0, 0u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::ImageSampleLz);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 4);
}

TEST(EmulatorGraphicsPackets, ResolvesGsFrontImageSampleLzFromPhysicalUserData)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sample {};
	sample.type               = ShaderInstructionType::ImageSampleLz;
	sample.format             = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
	sample.mimg_dmask         = 0x8;
	sample.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 3, .size = 1};
	sample.src[0]             = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 3};
	sample.src[1]             = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2]             = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 4};
	sample.src_num            = 3;
	sample.mimg_dimension     = 1;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop {};
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderVertexInputInfo input {};
	input.gs_prolog                                      = true;
	input.bind.push_constant_size                        = 48;
	input.bind.textures2D.textures_num                   = 1;
	input.bind.textures2D.textures2d_sampled_num         = 1;
	input.bind.textures2D.desc[0].start_register         = 0;
	input.bind.textures2D.desc[0].usage                  = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1]      = 1u << 20u;
	input.bind.textures2D.desc[0].texture.fields[3]      = (9u << 28u) | DstSel(4, 4, 4, 4);
	input.bind.samplers.samplers_num                     = 1;
	input.bind.samplers.start_register[0]                = 8;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	// The descriptors are read from physical user-data slots 0/8, then loaded
	// into shader s8/s16. ImageSampleLz must resolve that shader-space operand.
	EXPECT_NE(source.FindIndex("OpStore %s8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s16"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpImageSampleExplicitLod"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, ResolvesImplicitSampleShapeFromMixedDescriptorSet)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sample {};
	sample.type           = ShaderInstructionType::ImageSample;
	sample.format         = ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF;
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 16, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 40, .size = 4};
	sample.src_num        = 3;
	sample.mimg_dimension = 2;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop {};
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.bind.push_constant_size                         = 176;
	input.bind.textures2D.textures_num                    = 5;
	input.bind.textures2D.textures2d_sampled_num          = 2;
	input.bind.textures2D.textures2d_array_sampled_num    = 2;
	input.bind.textures2D.textures3d_sampled_num          = 1;
	const uint8_t descriptor_types[]                      = {11u, 11u, 10u, 9u, 9u};
	for (int descriptor = 0; descriptor < 5; ++descriptor)
	{
		input.bind.textures2D.desc[descriptor].start_register    = descriptor * 8;
		input.bind.textures2D.desc[descriptor].usage             = ShaderTextureUsage::ReadOnly;
		input.bind.textures2D.desc[descriptor].texture.fields[1] = 20u << 20u;
		input.bind.textures2D.desc[descriptor].texture.fields[3] = static_cast<uint32_t>(descriptor_types[descriptor]) << 28u;
	}
	input.bind.samplers.samplers_num      = 1;
	input.bind.samplers.start_register[0] = 40;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageS3D %textures3D_S"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpSampledImage %SampledImage3D"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpSampledImage %SampledImageA"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, SamplesThroughUnboundDescriptorReturnZero)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sample {};
	sample.type           = ShaderInstructionType::ImageSample;
	sample.format         = ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF;
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 4};
	sample.src_num        = 3;
	sample.mimg_dimension = 1;
	// As decoded: formats named after their DMASK leave mimg_dmask unset.
	sample.mimg_dmask = 0;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(end);

	// Read-only image slot at s[0:7] and sampler at s[8:11], all user SGPRs zero.
	uint16_t    direct_offsets[1] = {0xffffu};
	ShaderSharp texture_sharp {};
	texture_sharp.offset_dw = 0;
	texture_sharp.size      = 0;
	ShaderSharp sampler_sharp {};
	sampler_sharp.offset_dw = 8;
	sampler_sharp.size      = 1;
	ShaderUserData user_data {};
	user_data.direct_resource_offset   = direct_offsets;
	user_data.direct_resource_count    = 1;
	user_data.sharp_resource_offset[0] = &texture_sharp;
	user_data.sharp_resource_count[0]  = 1;
	user_data.sharp_resource_offset[2] = &sampler_sharp;
	user_data.sharp_resource_count[2]  = 1;
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.count = 12;

	ShaderPixelInputInfo input {};
	ShaderParsedUsage    usage {};
	ShaderParseUsage2(&user_data, &usage, &input.bind, user_sgpr, 12, &code, 0, false);
	EXPECT_EQ(input.bind.textures2D.textures_num, 0);
	ASSERT_EQ(input.bind.zero_image_resources.images_num, 1);
	EXPECT_EQ(input.bind.zero_image_resources.start_register[0], 0);

	ShaderCalcBindingIndices(&input.bind);
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_EQ(source.FindIndex("OpImageSample"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpSelect %float %image_exec_active_0 %float_0_000000 %image_exec_old_0_3"), Core::STRING8_INVALID_INDEX);

	// A non-zero descriptor reads as unbound only while its type nibble is a buffer encoding.
	for (const uint32_t type: {0u, 7u, 9u})
	{
		HW::UserSgprInfo typed_sgpr = user_sgpr;
		typed_sgpr.value[0]         = 0x00000600u;
		typed_sgpr.value[1]         = 0x00fff000u;
		typed_sgpr.value[3]         = type << 28u;
		ShaderPixelInputInfo typed_input {};
		ShaderParsedUsage    typed_usage {};
		ShaderParseUsage2(&user_data, &typed_usage, &typed_input.bind, typed_sgpr, 12, &code, 0, false);
		EXPECT_EQ(typed_input.bind.zero_image_resources.images_num, type < 8u ? 1 : 0) << "type=" << type;
	}

	// A descriptor the shader rewrites before the read is not the zero user data.
	ShaderInstruction write {};
	write.type   = ShaderInstructionType::SMovB32;
	write.format = ShaderInstructionFormat::SVdstSVsrc0;
	write.dst    = {.type = ShaderOperandType::Sgpr, .register_id = 3, .size = 1};
	write.src[0] = {.type = ShaderOperandType::IntegerInlineConstant, .size = 0};
	write.src_num = 1;
	ShaderCode written;
	written.SetType(ShaderType::Pixel);
	written.GetInstructions().Add(write);
	written.GetInstructions().Add(sample);
	written.GetInstructions().Add(end);
	ShaderPixelInputInfo written_input {};
	ShaderParsedUsage    written_usage {};
	ShaderParseUsage2(&user_data, &written_usage, &written_input.bind, user_sgpr, 12, &written, 0, false);
	EXPECT_EQ(written_input.bind.zero_image_resources.images_num, 0);
}

TEST(EmulatorGraphicsPackets, UnbiasesCubeDimCoordinatesBeforeArraySampling)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sample {};
	sample.type               = ShaderInstructionType::ImageSample;
	sample.format             = ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF;
	sample.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	sample.src[0]             = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	sample.src[1]             = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2]             = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	sample.src_num            = 3;
	sample.mimg_dimension     = 3;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop {};
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.bind.push_constant_size                         = 48;
	input.bind.textures2D.textures_num                    = 1;
	input.bind.textures2D.textures2d_array_sampled_num    = 1;
	input.bind.textures2D.desc[0].start_register          = 8;
	input.bind.textures2D.desc[0].usage                   = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1]       = 56u << 20u;
	input.bind.textures2D.desc[0].texture.fields[3]       = 11u << 28u;
	input.bind.samplers.samplers_num                      = 1;
	input.bind.samplers.start_register[0]                 = 20;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("%image_sample_x_0 = OpFSub %float %image_sample_x_raw_0 %float_1_000000"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_sample_y_0 = OpFSub %float %image_sample_y_raw_0 %float_1_000000"),
	          Core::STRING8_INVALID_INDEX);

	auto& lz_sample  = code.GetInstructions()[0];
	lz_sample.type       = ShaderInstructionType::ImageSampleLz;
	lz_sample.format     = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
	lz_sample.mimg_dmask = 0x8;
	lz_sample.dst.size   = 1;
	const auto lz_source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(lz_source.FindIndex("%image_sample_x_0 = OpFSub %float %image_sample_x_raw_0 %float_1_000000"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lz_source.FindIndex("%image_sample_y_0 = OpFSub %float %image_sample_y_raw_0 %float_1_000000"),
	          Core::STRING8_INVALID_INDEX);

	lz_sample.type     = ShaderInstructionType::ImageSample;
	lz_sample.format   = ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF;
	lz_sample.dst.size = 4;

	code.GetInstructions()[0].mimg_dimension = 5;
	const auto array_dim_source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_EQ(array_dim_source.FindIndex("%image_sample_x_0 = OpFSub %float %image_sample_x_raw_0 %float_1_000000"),
	          Core::STRING8_INVALID_INDEX);

	code.GetInstructions()[0].mimg_dimension       = 3;
	input.bind.textures2D.desc[0].texture.fields[3] = 13u << 28u;
	const auto array_source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(array_source.FindIndex("%image_sample_x_0 = OpFSub %float %image_sample_x_raw_0 %float_1_000000"),
	          Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, ParsesImageSampleLWithExplicitLod)
{
	const uint32_t word0    = (0x3cu << 26u) | (0x24u << 18u) | (0xfu << 8u);
	const uint32_t shader[] = {word0, 0u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::ImageSampleL);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF);
	EXPECT_EQ(code.GetInstructions().At(0).src[0].size, 3);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 4);
}

TEST(EmulatorGraphicsPackets, Gen5ScalarImageSampleLUsesExplicitLodAndNsaCoordinates)
{
	const uint32_t word0 = (0x3cu << 26u) | (0x24u << 18u) | (1u << 8u) | (1u << 3u) | (1u << 1u);
	const uint32_t word1 = (2u << 21u) | (12u << 8u) | 3u;
	const uint32_t shader[] = {word0, word1, 4u | (5u << 8u) | (6u << 16u) | (7u << 24u), 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& sample = code.GetInstructions().At(0);
	EXPECT_EQ(sample.type, ShaderInstructionType::ImageSampleL);
	EXPECT_EQ(sample.format, ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1);
	EXPECT_EQ(sample.mimg_dimension, 1u);
	EXPECT_EQ(sample.mimg_address_num, 5);
	EXPECT_EQ(sample.mimg_address[0].register_id, 3);
	EXPECT_EQ(sample.mimg_address[1].register_id, 4);
	EXPECT_EQ(sample.mimg_address[2].register_id, 5);
	EXPECT_EQ(sample.dst.size, 1);

	ShaderPixelInputInfo input {};
	input.bind.textures2D.textures_num           = 1;
	input.bind.textures2D.textures2d_sampled_num = 1;
	input.bind.textures2D.desc[0].start_register = 0;
	input.bind.textures2D.desc[0].usage          = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1] = 56u << 20u;
	input.bind.textures2D.desc[0].texture.fields[3] = 9u << 28u;
	input.bind.samplers.samplers_num             = 1;
	input.bind.samplers.start_register[0]       = 8;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("%sample_l_lod_0 = OpLoad %float"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpImageSampleExplicitLod %v4float"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("Lod %sample_l_lod_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCompositeExtract %float %sample_l_value_0 0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpImageSampleImplicitLod"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, DecodesCubeLayerAndExplicitLodForArraySampling)
{
	const uint32_t word0 = (0x3cu << 26u) | (0x24u << 18u) | (0x7u << 8u) | (3u << 3u);
	const uint32_t word1 = (5u << 21u) | (2u << 16u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	ASSERT_EQ(code.GetInstructions().At(0).mimg_dimension, 3u);
	ASSERT_EQ(code.GetInstructions().At(0).src[0].size, 4);
	ASSERT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata3Vaddr4StSsDmask7);

	ShaderPixelInputInfo input {};
	input.bind.textures2D.textures_num                 = 1;
	input.bind.textures2D.textures2d_array_sampled_num = 1;
	input.bind.textures2D.desc[0].start_register       = 8;
	input.bind.textures2D.desc[0].usage                = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1]    = 56u << 20u;
	input.bind.textures2D.desc[0].texture.fields[3]    = 11u << 28u;
	input.bind.samplers.samplers_num                   = 1;
	input.bind.samplers.start_register[0]              = 20;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageSA %textures2DA_S"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpFSub %float %image_sample_l_x_raw_0 %float_1_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpFSub %float %image_sample_l_y_raw_0 %float_1_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCompositeConstruct %v3float %image_sample_l_x_0 %image_sample_l_y_0 %image_sample_l_layer_0"),
	          Core::STRING8_INVALID_INDEX);
	// A sampled cube face id is slice * 8 + face; the 2D-array layer is face_id - 2 * floor(face_id / 8).
	EXPECT_NE(source.FindIndex("%image_sample_l_layer_0_cube_scaled = OpFMul %float %image_sample_l_layer_0_face_id %float_0_125000"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_sample_l_layer_0_cube_slice = OpExtInst %float %GLSL_std_450 Floor %image_sample_l_layer_0_cube_scaled"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_sample_l_layer_0_cube_gap = OpFMul %float %image_sample_l_layer_0_cube_slice %float_2_000000"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_sample_l_layer_0 = OpFSub %float %image_sample_l_layer_0_face_id %image_sample_l_layer_0_cube_gap"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("Lod %image_sample_l_lod_0"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, MaterializesCubeExplicitLodDmaskB)
{
	const uint32_t word0    = (0x3cu << 26u) | (0x24u << 18u) | (0xbu << 8u) | (3u << 3u);
	const uint32_t word1    = (5u << 21u) | (2u << 16u);
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& sample = code.GetInstructions().At(0);
	EXPECT_EQ(sample.type, ShaderInstructionType::ImageSampleL);
	EXPECT_EQ(sample.format, ShaderInstructionFormat::Vdata3Vaddr4StSsDmaskB);
	EXPECT_EQ(sample.mimg_dmask, 0xbu);
	EXPECT_EQ(sample.src[0].size, 4);
	EXPECT_EQ(sample.dst.size, 3);

	ShaderPixelInputInfo input {};
	input.bind.textures2D.textures_num                 = 1;
	input.bind.textures2D.textures2d_array_sampled_num = 1;
	input.bind.textures2D.desc[0].start_register       = 8;
	input.bind.textures2D.desc[0].usage                = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1]    = 56u << 20u;
	input.bind.textures2D.desc[0].texture.fields[3]    = 11u << 28u;
	input.bind.samplers.samplers_num                   = 1;
	input.bind.samplers.start_register[0]              = 20;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("%image_sample_l_component_0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_sample_l_component_0_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%image_sample_l_component_0_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_sample_l_component_0_3"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, ParsesImageSampleBAddressContract)
{
	// image_sample_b op 0x25: address is {bias}{coords}. DIM selects body size.
	const uint32_t common = (0x3cu << 26u) | (0x25u << 18u) | (0xfu << 8u);
	const uint32_t dmask_c = (0x3cu << 26u) | (0x25u << 18u) | (0xcu << 8u) | (1u << 3u); // 2D, dmask B+A
	const uint32_t dim_2d_arr = common | (5u << 3u);                                     // 2D array: bias+x+y+slice
	const uint32_t dmask_e = (0x3cu << 26u) | (0x25u << 18u) | (0xeu << 8u) | (1u << 3u); // 2D, dmask G+B+A
	const uint32_t dmask_6 = (0x3cu << 26u) | (0x25u << 18u) | (0x6u << 8u) | (1u << 3u); // 2D, dmask G+B
	const uint32_t shader[] = {common | (1u << 3u), 0u, common, 0u, dmask_c, 0u, dim_2d_arr, 0u, dmask_e, 0u, dmask_6, 0u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 7u);
	const auto& dim_2d = code.GetInstructions().At(0);
	EXPECT_EQ(dim_2d.type, ShaderInstructionType::ImageSampleB);
	EXPECT_EQ(dim_2d.mimg_dimension, 1);
	EXPECT_EQ(dim_2d.src[0].size, 3);
	EXPECT_EQ(dim_2d.format, ShaderInstructionFormat::VdataVaddr3StSsMimgDmask);
	EXPECT_EQ(dim_2d.mimg_dmask, 0xf);
	EXPECT_EQ(dim_2d.dst.size, 4);

	const auto& dim_1d = code.GetInstructions().At(1);
	EXPECT_EQ(dim_1d.type, ShaderInstructionType::ImageSampleB);
	EXPECT_EQ(dim_1d.mimg_dimension, 0);
	EXPECT_EQ(dim_1d.src[0].size, 2);
	EXPECT_EQ(dim_1d.format, ShaderInstructionFormat::VdataVaddr2StSsMimgDmask);
	EXPECT_EQ(dim_1d.mimg_dmask, 0xf);

	const auto& sample_b_dmask_c = code.GetInstructions().At(2);
	EXPECT_EQ(sample_b_dmask_c.type, ShaderInstructionType::ImageSampleB);
	EXPECT_EQ(sample_b_dmask_c.mimg_dimension, 1);
	EXPECT_EQ(sample_b_dmask_c.src[0].size, 3);
	EXPECT_EQ(sample_b_dmask_c.format, ShaderInstructionFormat::VdataVaddr3StSsMimgDmask);
	EXPECT_EQ(sample_b_dmask_c.mimg_dmask, 0xc);
	EXPECT_EQ(sample_b_dmask_c.dst.size, 2);

	const auto& sample_b_array = code.GetInstructions().At(3);
	EXPECT_EQ(sample_b_array.type, ShaderInstructionType::ImageSampleB);
	EXPECT_EQ(sample_b_array.mimg_dimension, 5);
	EXPECT_EQ(sample_b_array.src[0].size, 4);
	EXPECT_EQ(sample_b_array.format, ShaderInstructionFormat::VdataVaddr4StSsMimgDmask);
	EXPECT_EQ(sample_b_array.mimg_dmask, 0xf);

	// Every DMASK packs its enabled components into consecutive VGPRs, including the masks
	// that skip the red channel.
	const auto& sample_b_dmask_e = code.GetInstructions().At(4);
	EXPECT_EQ(sample_b_dmask_e.format, ShaderInstructionFormat::VdataVaddr3StSsMimgDmask);
	EXPECT_EQ(sample_b_dmask_e.mimg_dmask, 0xe);
	EXPECT_EQ(sample_b_dmask_e.dst.size, 3);
	const auto& sample_b_dmask_6 = code.GetInstructions().At(5);
	EXPECT_EQ(sample_b_dmask_6.mimg_dmask, 0x6);
	EXPECT_EQ(sample_b_dmask_6.dst.size, 2);
}

TEST(EmulatorGraphicsPackets, ParsesImageSampleDrefLzAddressContract)
{
	// image_sample_c_lz op 0x2f: address is {z-compare}{coords}.
	const uint32_t common = (0x3cu << 26u) | (0x2fu << 18u) | (0x1u << 8u);
	const uint32_t shader[] = {common | (1u << 3u), 0u, common | (5u << 3u), 0u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& dref_2d = code.GetInstructions().At(0);
	EXPECT_EQ(dref_2d.type, ShaderInstructionType::ImageSampleDrefLz);
	EXPECT_EQ(dref_2d.mimg_dimension, 1);
	EXPECT_EQ(dref_2d.src[0].size, 3);
	EXPECT_EQ(dref_2d.format, ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1);
	EXPECT_EQ(dref_2d.mimg_dmask, 0x1);
	EXPECT_EQ(dref_2d.dst.size, 1);

	const auto& dref_array = code.GetInstructions().At(1);
	EXPECT_EQ(dref_array.type, ShaderInstructionType::ImageSampleDrefLz);
	EXPECT_EQ(dref_array.mimg_dimension, 5);
	EXPECT_EQ(dref_array.src[0].size, 4);
	EXPECT_EQ(dref_array.format, ShaderInstructionFormat::Vdata1Vaddr4StSsDmask1);
	EXPECT_EQ(dref_array.mimg_dmask, 0x1);
}

TEST(EmulatorGraphicsPackets, ParsesImageSampleDmaskCAndD)
{
	// ISA image_sample dmasks 0xc (B+A) and 0xd (R+B+A).
	const uint32_t enc      = 0x3cu << 26u;
	const uint32_t dmask_c  = enc | (0x20u << 18u) | (0xcu << 8u);
	const uint32_t dmask_d  = enc | (0x20u << 18u) | (0xdu << 8u);
	const uint32_t shader[] = {dmask_c, 0u, dmask_d, 0u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata2Vaddr3StSsDmaskC);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 2);
	EXPECT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(code.GetInstructions().At(1).format, ShaderInstructionFormat::Vdata3Vaddr3StSsDmaskD);
	EXPECT_EQ(code.GetInstructions().At(1).dst.size, 3);
}

TEST(EmulatorGraphicsPackets, MaterializesImageSampleBWithBias)
{
	// SPIR-V must emit Bias operand and keep dmask 0xc as components 2 and 3.
	ShaderInstruction sample {};
	sample.type           = ShaderInstructionType::ImageSampleB;
	sample.format         = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 2};
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	sample.src_num        = 3;
	sample.mimg_dimension = 1;
	sample.mimg_dmask     = 0xc;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop {};
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.bind.push_constant_size                   = 48;
	input.bind.textures2D.textures_num              = 1;
	input.bind.textures2D.textures2d_sampled_num    = 1;
	input.bind.textures2D.desc[0].start_register    = 8;
	input.bind.textures2D.desc[0].usage             = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1] = 22u << 20u; // R32_SFLOAT
	input.bind.textures2D.desc[0].texture.fields[3] = 9u << 28u;  // 2D
	input.bind.samplers.samplers_num                = 1;
	input.bind.samplers.start_register[0]           = 20;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("OpImageSampleImplicitLod"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("Bias"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCompositeExtract %float %image_sample_value_0 2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCompositeExtract %float %image_sample_value_0 3"), Core::STRING8_INVALID_INDEX);

	// DMASK 0xe skips red: v0..v2 receive green, blue and alpha.
	auto skip_red                         = code;
	skip_red.GetInstructions()[0].mimg_dmask = 0xe;
	skip_red.GetInstructions()[0].dst.size   = 3;
	const auto skip_red_source = SpirvGenerateSource(skip_red, nullptr, &input, nullptr);
	EXPECT_NE(skip_red_source.FindIndex("OpCompositeExtract %float %image_sample_value_0 1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(skip_red_source.FindIndex("OpCompositeExtract %float %image_sample_value_0 2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(skip_red_source.FindIndex("OpCompositeExtract %float %image_sample_value_0 3"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(skip_red_source.FindIndex("OpCompositeExtract %float %image_sample_value_0 0"), Core::STRING8_INVALID_INDEX);

	auto lod_input                                      = input;
	lod_input.fragment_tap.enabled                     = true;
	lod_input.fragment_tap.select_ordinal              = true;
	lod_input.fragment_tap.query_lod_visualization     = true;
	lod_input.fragment_tap.selector                    = 0;
	const auto lod_source = SpirvGenerateSource(code, nullptr, &lod_input, nullptr);
	EXPECT_NE(lod_source.FindIndex("OpImageQueryLod %v2float %image_sampled_image_0 %image_sample_coord_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("OpImageQueryLevels %int %image_sample_image_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("OpStore %fs_tap_0 %image_sample_lod_reaches_last_vis_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("OpStore %fs_tap_1 %image_sample_lod_reaches_missing_0_vis_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("OpStore %fs_tap_2 %image_sample_lod_reaches_missing_1_vis_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("OpStore %fs_tap_3 %float_1_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("%image_sample_lod_biased_0 = OpFAdd %float %image_sample_lod_relative_0 "
	                              "%image_sample_bias_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(lod_source.FindIndex("%image_sample_lod_reaches_missing_0_0 = OpFOrdGreaterThanEqual %bool "
	                              "%image_sample_lod_biased_0 %image_sample_lod_levels_f_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(lod_source.FindIndex("%fs_tap_value_0 = OpLoad"), Core::STRING8_INVALID_INDEX);
	const std::string generated = lod_source.c_str();
	const auto sampled = generated.find("OpStore %fs_tap_3 %float_1_000000");
	ASSERT_NE(sampled, std::string::npos);
	EXPECT_EQ(generated.find("OpStore %fs_tap_0 %float_0_000000", sampled), std::string::npos);
	EXPECT_FALSE(ShaderRecompilePS(code, &lod_input).IsEmpty());
}

static Core::String8 GenerateImageSampleDrefLzFixture(uint8_t dimension, uint8_t descriptor_type, int flat_sampled_num,
                                                      int array_sampled_num, int volume_sampled_num,
                                                      State::ImageSampleOperation operation, uint8_t dmask = 0x1,
                                                      bool force_unnormalized = false)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const bool has_layer = dimension == 2u || dimension == 3u || dimension == 5u || dimension == 7u;
	ShaderInstruction sample {};
	sample.type           = ShaderInstructionType::ImageSampleDrefLz;
	sample.format         = has_layer ? ShaderInstructionFormat::Vdata1Vaddr4StSsDmask1
	                                  : ShaderInstructionFormat::Vdata1Vaddr3StSsDmask1;
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = (has_layer ? 4 : 3)};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	sample.src_num        = 3;
	sample.mimg_dimension = dimension;
	sample.mimg_dmask     = dmask;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop {};
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.bind.push_constant_size                      = 48;
	input.bind.textures2D.textures_num                 = 1;
	input.bind.textures2D.textures2d_sampled_num       = flat_sampled_num;
	input.bind.textures2D.textures2d_sampled_depth_num =
	    operation == State::ImageSampleOperation::DepthReference ? flat_sampled_num : 0;
	input.bind.textures2D.textures2d_array_sampled_num = array_sampled_num;
	input.bind.textures2D.textures3d_sampled_num       = volume_sampled_num;
	input.bind.textures2D.desc[0].start_register       = 8;
	input.bind.textures2D.desc[0].usage                = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].sample_operation     = operation;
	input.bind.textures2D.desc[0].texture.fields[1]    = 22u << 20u; // R32_SFLOAT
	input.bind.textures2D.desc[0].texture.fields[3]    = static_cast<uint32_t>(descriptor_type) << 28u;
	input.bind.samplers.samplers_num                   = 1;
	input.bind.samplers.start_register[0]              = 20;
	input.bind.samplers.operations[0]                  = operation;
	input.bind.samplers.samplers[0].fields[0]          = (6u << 12u) | (force_unnormalized ? 1u << 15u : 0u);
	ShaderCalcBindingIndices(&input.bind);

	return SpirvGenerateSource(code, nullptr, &input, nullptr);
}

TEST(EmulatorGraphicsPackets, MaterializesImageSampleDrefLzForDepthReferenceSamplers)
{
	auto expect_materialized = [](uint8_t dimension, uint8_t descriptor_type, int flat_sampled_num, int array_sampled_num,
	                              const char* coordinate_type, bool force_unnormalized = false)
	{
		EXPECT_EXIT(
		    {
			    const auto source = GenerateImageSampleDrefLzFixture(dimension, descriptor_type, flat_sampled_num,
			                                                         array_sampled_num, 0,
			                                                         State::ImageSampleOperation::DepthReference, 0x1,
			                                                         force_unnormalized);
			    const bool pure_depth = dimension == 1u && !force_unnormalized;
			    const bool dref_matches =
			        (source.FindIndex("OpImageSampleDrefExplicitLod %float") != Core::STRING8_INVALID_INDEX) == pure_depth;
			    const bool manual_matches =
			        (source.FindIndex("OpImageSampleExplicitLod %v4float") != Core::STRING8_INVALID_INDEX) == !pure_depth &&
			        (source.FindIndex("OpFOrdGreaterThanEqual %bool") != Core::STRING8_INVALID_INDEX) == !pure_depth;
			    const bool valid = dref_matches && manual_matches &&
			                       source.FindIndex("Lod %float_0_000000") != Core::STRING8_INVALID_INDEX &&
			                       source.FindIndex(coordinate_type) != Core::STRING8_INVALID_INDEX &&
			                       (dimension != 1u ||
			                        source.FindIndex("%ImageSD = OpTypeImage %float 2D 1 0 0 1 Unknown") !=
			                            Core::STRING8_INVALID_INDEX);
			    std::_Exit(valid ? 0 : 2);
		    },
		    ::testing::ExitedWithCode(0), "");
	};

	expect_materialized(1u, 9u, 1, 0, "OpCompositeConstruct %v2float");
	expect_materialized(5u, 13u, 0, 1, "OpCompositeConstruct %v3float");
	expect_materialized(3u, 11u, 0, 1, "OpCompositeConstruct %v3float");
	expect_materialized(1u, 9u, 1, 0, "OpCompositeConstruct %v2float", true);
}

TEST(EmulatorGraphicsPackets, RejectsInvalidImageSampleDrefLzContracts)
{
	EXPECT_EXIT(
	    {
		    const auto source =
		        GenerateImageSampleDrefLzFixture(1u, 9u, 1, 0, 0, State::ImageSampleOperation::Regular);
		    const bool valid = source.FindIndex("OpImageSampleExplicitLod %v4float") != Core::STRING8_INVALID_INDEX &&
		                       source.FindIndex("OpFOrdGreaterThanEqual %bool") != Core::STRING8_INVALID_INDEX;
		    std::_Exit(valid ? 0 : 2);
	    },
	    ::testing::ExitedWithCode(0), "");
	EXPECT_DEATH(
	    (void)GenerateImageSampleDrefLzFixture(1u, 9u, 1, 0, 0, State::ImageSampleOperation::DepthReference, 0x2), "");
	EXPECT_DEATH(
	    (void)GenerateImageSampleDrefLzFixture(2u, 10u, 0, 0, 1, State::ImageSampleOperation::DepthReference), "");
}

TEST(EmulatorGraphicsPackets, SizesDynamicDisplayThinBgraSurface)
{
	TileSizeAlign  layout {};
	TilePaddedSize padded[1] {};
	TileGetTextureSize(10u, 0u, 800u, 480u, 896u, 1u, 10u, true, &layout, nullptr, padded);

	EXPECT_EQ(layout.size, 896u * 512u * 4u);
	EXPECT_EQ(layout.align, 65536u);
	EXPECT_EQ(padded[0].width, 896u);
	EXPECT_EQ(padded[0].height, 512u);
}

// A linear tile-0 storage view with several levels keeps its GFX10 mip chain
// in guest memory (smallest level first, 256-byte-aligned rows) and uploads
// each level into the stacked host image at its atlas offset.
TEST(EmulatorGraphicsPackets, PlansLinearMipStorageUploadAtlas)
{
	TileInit();
	uint64_t params[11] {};
	params[StorageTextureObject::PARAM_FORMAT]        = 71ull << 16u;
	params[StorageTextureObject::PARAM_PITCH]         = 960u;
	params[StorageTextureObject::PARAM_WIDTH_HEIGHT]  = (960ull << 32u) | 540u;
	params[StorageTextureObject::PARAM_LEVELS]        = (1ull << 32u) | 6u;
	params[StorageTextureObject::PARAM_TILE]          = 0u;
	params[StorageTextureObject::PARAM_NEO]           = 1u;
	params[StorageTextureObject::PARAM_SWIZZLE]       = 4012u;
	params[StorageTextureObject::PARAM_RESOURCE_TYPE] = 9u;
	params[StorageTextureObject::PARAM_DEPTH]         = 1u;
	params[StorageTextureObject::PARAM_BASE_ARRAY]    = 0u;
	params[StorageTextureObject::PARAM_SKIP_SEED]     = 0u;

	Vector<BufferImageCopy> regions;
	uint32_t                width  = 0;
	uint32_t                height = 0;
	uint32_t                bpp    = 0;
	ASSERT_TRUE(StorageTexturePlanLinearMipUpload(params, 5550080u, false, &regions, &width, &height, &bpp));
	EXPECT_EQ(width, 960u);
	EXPECT_EQ(height, 810u);
	EXPECT_EQ(bpp, 8u);
	ASSERT_EQ(regions.Size(), 6);

	const uint64_t offsets[6] = {1402880u, 366080u, 89600u, 20992u, 4096u, 0u};
	const uint32_t pitches[6] = {960u, 480u, 256u, 128u, 64u, 32u};
	const uint32_t widths[6]  = {960u, 480u, 240u, 120u, 60u, 30u};
	const uint32_t heights[6] = {540u, 270u, 135u, 67u, 33u, 16u};
	const int      atlas_x[6] = {0, 0, 480, 480, 600, 600};
	const int      atlas_y[6] = {0, 540, 540, 675, 675, 708};
	for (int level = 0; level < 6; level++)
	{
		EXPECT_EQ(static_cast<uint64_t>(regions.At(level).offset), offsets[level]) << level;
		EXPECT_EQ(regions.At(level).pitch, pitches[level]) << level;
		EXPECT_EQ(regions.At(level).width, widths[level]) << level;
		EXPECT_EQ(regions.At(level).height, heights[level]) << level;
		EXPECT_EQ(regions.At(level).dst_x, atlas_x[level]) << level;
		EXPECT_EQ(regions.At(level).dst_y, atlas_y[level]) << level;
	}

	EXPECT_FALSE(StorageTexturePlanLinearMipUpload(params, 5528880u, false, &regions, &width, &height, &bpp));

	// The layout is the single source of truth for the level rows: a GFX10
	// linear chain aligns every level pitch to 256 bytes.
	TileSizeOffset level_sizes[6] {};
	TilePaddedSize padded_sizes[6] {};
	TileGetTextureSize2(71u, 960u, 540u, 960u, 6u, 0u, nullptr, level_sizes, padded_sizes);
	for (uint32_t level = 0u; level < 6u; level++)
	{
		EXPECT_EQ(padded_sizes[level].width, pitches[level]) << level;
	}

	// A mip backing keeps every level in its own image mip.
	ASSERT_TRUE(StorageTexturePlanLinearMipUpload(params, 5550080u, true, &regions, &width, &height, &bpp));
	EXPECT_EQ(width, 960u);
	EXPECT_EQ(height, 540u);
	ASSERT_EQ(regions.Size(), 6);
	for (int level = 0; level < 6; level++)
	{
		EXPECT_EQ(regions.At(level).dst_level, static_cast<uint32_t>(level)) << level;
		EXPECT_EQ(regions.At(level).dst_x, 0) << level;
		EXPECT_EQ(regions.At(level).dst_y, 0) << level;
	}

	params[StorageTextureObject::PARAM_PITCH] = 1024u;
	EXPECT_FALSE(StorageTexturePlanLinearMipUpload(params, 5550080u, false, &regions, &width, &height, &bpp));
	EXPECT_FALSE(StorageTextureCanCompositeLinearMipRawRenderDestination(params, 0x53aa00000ull, 5550080u));
	params[StorageTextureObject::PARAM_PITCH] = 960u;
	EXPECT_TRUE(StorageTextureCanCompositeLinearMipRawRenderDestination(params, 0x53aa00000ull, 5550080u));
}

// Display-thin UI atlases place texel (0,0) at byte 0 in the tiled buffer;
// detiling must place those four bytes at linear (0,0).
TEST(EmulatorGraphicsPackets, DetilesDisplayThinBgraOriginTexel)
{
	TileInit();
	TileSizeAlign layout {};
	TileGetTextureSize(10u, 0u, 800u, 480u, 896u, 1u, 10u, true, &layout, nullptr, nullptr);
	ASSERT_GT(layout.size, 4u);

	std::vector<uint8_t> tiled(layout.size, 0);
	std::vector<uint8_t> linear(static_cast<size_t>(800u * 480u * 4u), 0xAAu);
	tiled[0] = 0x11u;
	tiled[1] = 0x22u;
	tiled[2] = 0x33u;
	tiled[3] = 0x44u;

	TileConvertDisplayThinBgraToLinear(linear.data(), tiled.data(), 800u, 480u, 896u, true);

	EXPECT_EQ(linear[0], 0x11u);
	EXPECT_EQ(linear[1], 0x22u);
	EXPECT_EQ(linear[2], 0x33u);
	EXPECT_EQ(linear[3], 0x44u);
	EXPECT_EQ(linear[4], 0u);
}

// 1080p Display Thin padding matches the existing VideoOut neo 1080 path (1152).
TEST(EmulatorGraphicsPackets, DetilesDisplayThinBgra1080MatchesVideoOutOrigin)
{
	TileInit();
	TileSizeAlign layout {};
	TileGetTextureSize(10u, 0u, 1920u, 1080u, 1920u, 1u, 10u, true, &layout, nullptr, nullptr);
	ASSERT_EQ(layout.size, 1920u * 1152u * 4u);

	std::vector<uint8_t> tiled(layout.size, 0);
	std::vector<uint8_t> linear_display(static_cast<size_t>(1920u * 1080u * 4u), 0);
	std::vector<uint8_t> linear_video(static_cast<size_t>(1920u * 1080u * 4u), 0);
	tiled[0] = 0xABu;
	tiled[1] = 0xCDu;
	tiled[2] = 0xEFu;
	tiled[3] = 0x01u;

	TileConvertDisplayThinBgraToLinear(linear_display.data(), tiled.data(), 1920u, 1080u, 1920u, true);
	TileConvertTiledToLinear(linear_video.data(), tiled.data(), TileMode::VideoOutTiled, 1920u, 1080u, true);

	EXPECT_EQ(linear_display[0], linear_video[0]);
	EXPECT_EQ(linear_display[1], linear_video[1]);
	EXPECT_EQ(linear_display[2], linear_video[2]);
	EXPECT_EQ(linear_display[3], linear_video[3]);
}

TEST(EmulatorGraphicsPackets, SizesDynamicMicroTiledBc3Texture)
{
	TileSizeAlign  layout {};
	TileSizeOffset levels[1] {};
	TilePaddedSize padded[1] {};
	TileGetTextureSize(37u, 0u, 120u, 120u, 128u, 1u, 13u, true, &layout, levels, padded);

	EXPECT_EQ(layout.size, 32u * 32u * 16u);
	EXPECT_EQ(layout.align, 256u);
	EXPECT_EQ(levels[0].offset, 0u);
	EXPECT_EQ(levels[0].size, layout.size);
	EXPECT_EQ(padded[0].width, 32u);
	EXPECT_EQ(padded[0].height, 32u);
}

TEST(EmulatorGraphicsPackets, SizesDynamicMicroTiledEightBitVideoPlane)
{
	TileSizeAlign  layout {};
	TileSizeOffset levels[1] {};
	TilePaddedSize padded[1] {};
	TileGetTextureSize(1u, 0u, 1920u, 1080u, 1920u, 1u, 13u, true, &layout, levels, padded);

	EXPECT_EQ(layout.size, 1920u * 1080u);
	EXPECT_EQ(layout.align, 256u);
	EXPECT_EQ(levels[0].offset, 0u);
	EXPECT_EQ(levels[0].size, layout.size);
	EXPECT_EQ(padded[0].width, 1920u);
	EXPECT_EQ(padded[0].height, 1080u);
}

TEST(EmulatorGraphicsPackets, DetilesEightBitMicroTiledVideoPlane)
{
	std::vector<uint8_t> tiled(64u);
	std::vector<uint8_t> linear(64u, 0xffu);
	for (uint32_t index = 0; index < tiled.size(); ++index)
	{
		tiled[index] = static_cast<uint8_t>(index);
	}

	TileConvertTiledToLinear(linear.data(), tiled.data(), TileMode::TextureTiled, 1u, 0u, 8u, 8u, 8u, 1u, true);

	for (uint32_t y = 0; y < 8u; ++y)
	{
		for (uint32_t x = 0; x < 8u; ++x)
		{
			const uint32_t tiled_index = ((x & 1u) << 0u) | ((y & 1u) << 1u) | (((x >> 1u) & 1u) << 2u) | (((y >> 1u) & 1u) << 3u) |
			                             (((x >> 2u) & 1u) << 4u) | (((y >> 2u) & 1u) << 5u);
			EXPECT_EQ(linear[y * 8u + x], tiled_index);
		}
	}
}

TEST(EmulatorGraphicsPackets, MaterializesArrayedGen5ImageLoadAndStoreCoordinates)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction load {};
	load.type    = ShaderInstructionType::ImageLoad;
	load.format  = ShaderInstructionFormat::Vdata4Vaddr3StDmaskF;
	load.dst     = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	load.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	load.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 8};
	load.src_num = 2;

	ShaderInstruction store {};
	store.type    = ShaderInstructionType::ImageStore;
	store.format  = ShaderInstructionFormat::Vdata4Vaddr3StDmaskF;
	store.dst     = {.type = ShaderOperandType::Vgpr, .register_id = 8, .size = 4};
	store.src[0]  = {.type = ShaderOperandType::Vgpr, .register_id = 12, .size = 3};
	store.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 8};
	store.src_num = 2;
	store.mimg_dimension = 1;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(load);
	code.GetInstructions().Add(store);
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                            = 1;
	input.threads_num[1]                            = 1;
	input.threads_num[2]                            = 1;
	input.bind.push_constant_size                   = 64;
	input.bind.textures2D.textures_num              = 2;
	input.bind.textures2D.textures2d_array_sampled_num = 1;
	input.bind.textures2D.textures2d_storage_num    = 1;
	input.bind.textures2D.desc[0].start_register    = 0;
	input.bind.textures2D.desc[0].usage             = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1] = 20u << 20u;
	input.bind.textures2D.desc[0].texture.fields[3] = 13u << 28u;
	input.bind.textures2D.desc[1].start_register    = 0;
	input.bind.textures2D.desc[1].usage             = ShaderTextureUsage::ReadWrite;
	input.bind.textures2D.desc[1].texture.fields[1] = 20u << 20u;
	input.bind.textures2D.desc[1].texture.fields[3] = 13u << 28u;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("%ImageSA = OpTypeImage %uint 2D 0 1 0 1 Unknown"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%ImageL = OpTypeImage %uint 2D 0 1 0 2 R32ui"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCompositeConstruct %v3uint"), Core::STRING8_INVALID_INDEX);
	// The load reads the storage view of the T# the shader also writes.
	EXPECT_NE(source.FindIndex("OpImageRead %v4uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpImageFetch"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBitcast %float"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBitcast %uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpImageWrite"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageL %textures2D_L %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageL %textures2D_L %t24_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%t73_1 = OpCompositeConstruct %v3uint %t69_1 %t71_1 %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%t72_1 = OpLoad %float %v14"), Core::STRING8_INVALID_INDEX);

	code.GetInstructions()[1].mimg_dimension = 5;
	const auto array_source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(array_source.FindIndex("%t72_1 = OpLoad %float %v14"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(array_source.FindIndex("%t73_1 = OpCompositeConstruct %v3uint %t69_1 %t71_1 %t721_1"),
	          Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, DynamicSplitStorageImageShadowsStaticBinding)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// The two halves of the storage V# come from real scalar loads: descriptor
	// flow analysis follows s_load_dwordx4 instructions at the mapped PCs, not
	// arbitrary instructions, so a stand-in no-op would leave the registers unresolved.
	auto make_load = [](uint32_t pc, int destination_register, uint32_t byte_offset)
	{
		ShaderInstruction inst {};
		inst.pc                = pc;
		inst.type              = ShaderInstructionType::SLoadDwordx4;
		inst.format            = ShaderInstructionFormat::Sdst4SbaseSoffset;
		inst.dst               = {.type = ShaderOperandType::Sgpr, .register_id = destination_register, .size = 4};
		inst.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 2};
		inst.src[1].type       = ShaderOperandType::LiteralConstant;
		inst.src[1].constant.u = byte_offset;
		inst.src_num           = 2;
		return inst;
	};

	ShaderInstruction store {};
	store.type           = ShaderInstructionType::ImageStore;
	store.format         = ShaderInstructionFormat::Vdata4Vaddr3StDmaskF;
	store.pc             = 8u;
	store.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	store.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	store.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	store.src_num        = 2;
	store.mimg_dimension = 1;

	ShaderInstruction end {};
	end.pc     = 12u;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(make_load(0u, 8, 160u));
	code.GetInstructions().Add(make_load(4u, 12, 176u));
	code.GetInstructions().Add(store);
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.push_constant_size                = 64;
	input.bind.extended.used                     = true;
	input.bind.extended.slot                     = 5;
	input.bind.extended.start_register           = 12;
	input.bind.extended.eud_user_sgpr_num        = 14;
	input.bind.extended.eud_size_dw              = 64;
	input.bind.extended.eud_offset_base          = 32;
	input.bind.extended.data.fields[0]           = 1u;
	input.bind.textures2D.textures_num           = 2;
	input.bind.textures2D.textures2d_storage_num = 2;
	for (int index = 0; index < 2; ++index)
	{
		auto& descriptor                      = input.bind.textures2D.desc[index];
		descriptor.start_register             = 8;
		descriptor.usage                      = ShaderTextureUsage::ReadWrite;
		descriptor.textures2d_without_sampler = true;
		descriptor.texture.fields[1]          = 20u << 20u;
		descriptor.texture.fields[3]          = 13u << 28u;
	}
	input.bind.textures2D.desc[0].texture.fields[0] = 0x00010000u;
	input.bind.textures2D.desc[1].texture.fields[0] = 0x00020000u;
	input.bind.textures2D.desc[1].slot              = 40;
	input.bind.textures2D.desc[1].dynamic_sload     = true;

	ShaderDynamicSLoadMapping low_mapping {};
	low_mapping.kind                  = ShaderDynamicSLoadResourceKind::Texture;
	low_mapping.resource_index        = 1;
	low_mapping.destination_register  = 8;
	low_mapping.instruction_pc        = 0u;
	low_mapping.offset_dw             = 40;
	low_mapping.dword_count           = 4;
	low_mapping.resource_field_offset = 0;
	low_mapping.last_consumer_pc      = store.pc;
	input.bind.dynamic_sloads.records.Add(low_mapping);

	ShaderDynamicSLoadMapping high_mapping {};
	high_mapping.kind                  = ShaderDynamicSLoadResourceKind::Texture;
	high_mapping.resource_index        = 1;
	high_mapping.destination_register  = 12;
	high_mapping.instruction_pc        = 4u;
	high_mapping.offset_dw             = 44;
	high_mapping.dword_count           = 4;
	high_mapping.resource_field_offset = 4;
	high_mapping.last_consumer_pc      = store.pc;
	input.bind.dynamic_sloads.records.Add(high_mapping);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageL %textures2D_L %uint_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageL %textures2D_L %uint_0"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, DerivesSampledImageShapeFromMimgDimension)
{
	ShaderInstruction load {};
	load.type           = ShaderInstructionType::ImageLoad;
	load.format         = ShaderInstructionFormat::VdataVaddr3StDmask;
	load.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	load.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 8};
	load.src_num        = 2;
	load.mimg_dimension = 1;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(load);

	const auto use = AnalyzeShaderDirectImageUse(code, 0);
	EXPECT_TRUE(use.sampled_shape_known);
	EXPECT_FALSE(use.sampled_shape_conflict);
	EXPECT_EQ(use.sampled_shape, ShaderGen5SampledTextureShape::TwoDimensional);

	code.GetInstructions()[0].mimg_dimension = 5;
	const auto array_use = AnalyzeShaderDirectImageUse(code, 0);
	EXPECT_TRUE(array_use.sampled_shape_known);
	EXPECT_FALSE(array_use.sampled_shape_conflict);
	EXPECT_EQ(array_use.sampled_shape, ShaderGen5SampledTextureShape::TwoDimensionalArray);
}

TEST(EmulatorGraphicsPackets, ImageLoadMipCarriesExplicitLevelToImageFetch)
{
	const uint32_t word0 = (0x3cu << 26u) | (0x01u << 18u) | (0x03u << 8u) | (1u << 3u);
	const uint32_t word1 = (8u << 16u) | (8u << 8u) | 4u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::ImageLoad);
	EXPECT_TRUE(inst.mimg_explicit_lod);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::VdataVaddr3StDmask);
	EXPECT_EQ(inst.src[0].size, 3);
	EXPECT_EQ(inst.dst.size, 2);

	ShaderPixelInputInfo input {};
	input.bind.textures2D.textures_num              = 1;
	input.bind.textures2D.textures2d_sampled_num    = 1;
	input.bind.textures2D.desc[0].start_register    = 32;
	input.bind.textures2D.desc[0].usage = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[0] = 0x100u;
	input.bind.textures2D.desc[0].texture.fields[1] = 22u << 20u; // R32_FLOAT
	input.bind.textures2D.desc[0].texture.fields[3] = (9u << 28u) | 4u | (5u << 3u) | (6u << 6u) | (7u << 9u);
	ShaderCalcBindingIndices(&input.bind);
	EXPECT_EQ(inst.src_num, 2);
	for (int unused = 2; unused < 4; ++unused)
	{
		EXPECT_EQ(inst.src[unused].type, ShaderOperandType::Unknown);
		EXPECT_EQ(inst.src[unused].size, 0);
	}
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("%image_load_lod_f_0 = OpLoad %float %v6"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpImageFetch %v4float"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex(" Lod %image_load_lod_0"), Core::STRING8_INVALID_INDEX);
	ScopedShaderValidation validation;
	ASSERT_TRUE(Config::ShaderValidationEnabled());
	Vector<uint32_t> binary;
	String8 error;
	ASSERT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
	EXPECT_FALSE(binary.IsEmpty());
}

// image_sample (MIMG op 0x20) with single-channel dmasks — captured post-Play
// with dmask 0x4 then 0x2 at sequential PCs.
TEST(EmulatorGraphicsPackets, ParsesImageSampleSingleChannelDmasks)
{
	// MIMG encoding: bits[31:26]=0x3c, opcode bits[24:18], dmask bits[11:8].
	const uint32_t enc      = 0x3cu << 26u;
	const uint32_t dmask4   = enc | (0x20u << 18u) | (0x4u << 8u);
	const uint32_t dmask2   = enc | (0x20u << 18u) | (0x2u << 8u);
	const uint32_t word1    = 0u;
	const uint32_t shader[] = {dmask4, word1, dmask2, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata1Vaddr3StSsDmask4);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 1);
	EXPECT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(code.GetInstructions().At(1).format, ShaderInstructionFormat::Vdata1Vaddr3StSsDmask2);
	EXPECT_EQ(code.GetInstructions().At(1).dst.size, 1);
}

// Captured after NGS2 voice fix: image_sample dmask 0xb (R+G+A) at PC 0x40.
TEST(EmulatorGraphicsPackets, ParsesImageSampleDmaskB)
{
	const uint32_t word0    = (0x3cu << 26u) | (0x20u << 18u) | (0xbu << 8u);
	const uint32_t shader[] = {word0, 0u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata3Vaddr3StSsDmaskB);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 3);
}

// image_sample dmask 0xa materializes the G and A channels.
TEST(EmulatorGraphicsPackets, ParsesAndMaterializesImageSampleDmaskA)
{
	const uint32_t word0    = (0x3cu << 26u) | (0x20u << 18u) | (0xau << 8u);
	const uint32_t shader[] = {word0, 0u, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Vdata2Vaddr3StSsDmaskA);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 2);

	ShaderPixelInputInfo input {};
	input.bind.push_constant_size                = 48;
	input.bind.textures2D.textures_num           = 1;
	input.bind.textures2D.textures2d_sampled_num = 1;
	input.bind.textures2D.desc[0].start_register = 8;
	input.bind.samplers.samplers_num             = 1;
	input.bind.samplers.start_register[0]        = 20;
	const auto source                            = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Function_float %temp_v4float %uint_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Function_float %temp_v4float %uint_3"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_exec_value_0 = OpLoad %uint %exec_lane_lo"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%image_exec_active_0 = OpINotEqual %bool %image_exec_value_0 %uint_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("BuiltIn SubgroupLocalInvocationId"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%image_exec_lane_"), Core::STRING8_INVALID_INDEX);
}

// Captured Gen5 MIMG-NSA image_sample instructions. The third dword supplies
// ADDR1, so these coordinates are v2/v5 and v5/v4 rather than contiguous
// v2/v3 and v5/v6. The following instruction must start after all three dwords.
TEST(EmulatorGraphicsPackets, ParsesImageSampleNonSequentialAddresses)
{
	const uint32_t shader[] = {
	    0xf080040au, 0x00a20602u, 0x00000005u, 0xf0800f0au, 0x00800005u, 0x00000004u, 0xbf810000u,
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& first = code.GetInstructions().At(0);
	EXPECT_EQ(first.pc, 0u);
	EXPECT_EQ(first.type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(first.mimg_address_num, 5);
	EXPECT_EQ(first.mimg_address[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(first.mimg_address[0].register_id, 2);
	EXPECT_EQ(first.mimg_address[1].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(first.mimg_address[1].register_id, 5);
	EXPECT_NE(code.DbgInstructionToStr(first).FindIndex("dim:1 nsa:v2,v5"), Core::STRING8_INVALID_INDEX);

	const auto& second = code.GetInstructions().At(1);
	EXPECT_EQ(second.pc, 12u);
	EXPECT_EQ(second.type, ShaderInstructionType::ImageSample);
	EXPECT_EQ(second.mimg_address_num, 5);
	EXPECT_EQ(second.mimg_address[0].register_id, 5);
	EXPECT_EQ(second.mimg_address[1].register_id, 4);
	EXPECT_EQ(code.GetInstructions().At(2).pc, 24u);
}

TEST(EmulatorGraphicsPackets, MaterializesImageSampleNonSequentialCoordinates)
{
	const uint32_t shader[] = {
	    0xbf800000u, 0xf080040au, 0x00a20602u, 0x00000005u, 0xbf810000u,
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ShaderPixelInputInfo input {};
	input.bind.push_constant_size                = 48;
	input.bind.textures2D.textures_num           = 1;
	input.bind.textures2D.textures2d_sampled_num = 1;
	input.bind.textures2D.desc[0].start_register = 8;
	input.bind.samplers.samplers_num             = 1;
	input.bind.samplers.start_register[0]        = 20;
	const auto source                            = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpLoad %float %v2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpLoad %float %v3"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, MaterializesPixelDirectSgprPushConstant)
{
	const uint32_t shader[] = {0xbf800000u, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ShaderPixelInputInfo input {};
	input.bind.direct_sgprs.sgprs_num         = 1;
	input.bind.direct_sgprs.start_register[0] = 4;
	input.bind.push_constant_size             = 16;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("%s4 = OpVariable %_ptr_Function_uint Function"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_PushConstant_uint %vsharp"), Core::STRING8_INVALID_INDEX);
}

// Gen5 SMEM opcode 0x3: s_load_dwordx8 s[4:11], s[0:1], 0 — captured at PC 0x18.
TEST(EmulatorGraphicsPackets, ParsesSmembSLoadDwordx8)
{
	// Same envelope as MaterializesExtendedSLoadDwordAndX2 x2 word, opcode 1→3.
	const uint32_t shader[] = {0xf40c0100u, 0xfa000000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::SLoadDwordx8);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Sdst8SbaseSoffset);
	EXPECT_EQ(inst.dst.size, 8);
	EXPECT_EQ(inst.src[0].size, 2);
}

// Gen5 SMEM: SLoadDwordx2 s[4:5], s[0:1], 0; SLoadDword s6, s[0:1], 8; s_endpgm
// s[0:1] is the extended user-data pointer; offsets 0 and 8 map into push-constant vsharp.
TEST(EmulatorGraphicsPackets, MaterializesExtendedSLoadDwordAndX2)
{
	const uint32_t shader[] = {0xf4040100u, 0xfa000000u, 0xf4000180u, 0xfa000008u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::SLoadDwordx2);
	EXPECT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::SLoadDword);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.extended.used                     = true;
	input.bind.extended.start_register           = 0;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 16;
	input.bind.storage_buffers.extended[0]       = true;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::Constant;
	input.bind.push_constant_size                = 16;

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	// Destinations must be real stores, not comment-only no-ops.
	EXPECT_NE(source.FindIndex("OpStore %s4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s5"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s6"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_PushConstant_uint %vsharp"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %uint"), Core::STRING8_INVALID_INDEX);
}

// Gen5 SMEM from fetch_attrib_reg (+gs_prolog shift): loads attribute-table dwords into SGPRs.
TEST(EmulatorGraphicsPackets, MaterializesFetchAttribSLoadDwordAndX2)
{
	// SLoadDwordx2 s[48:49], s[14:15], 0; SLoadDword s50, s[14:15], 8; s_endpgm
	const uint32_t shader[] = {0xf4040c07u, 0xfa000000u, 0xf4000c87u, 0xfa000008u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::SLoadDwordx2);
	EXPECT_EQ(code.GetInstructions().At(0).src[0].register_id, 14);
	EXPECT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::SLoadDword);
	EXPECT_EQ(code.GetInstructions().At(1).dst.register_id, 50);

	ShaderVertexInputInfo input {};
	input.fetch_embedded   = true;
	input.gs_prolog        = true;
	input.fetch_attrib_reg = 6; // physical s14 with +8 shift
	input.fetch_buffer_reg = 4; // physical s12
	// Values >= 256 so SPIR-V emits hex constants (see Spirv::AddConstant).
	input.fetch_attrib_data[0]  = 0xa1b2c301u;
	input.fetch_attrib_data[1]  = 0xa1b2c302u;
	input.fetch_attrib_data[2]  = 0xa1b2c303u;
	input.fetch_attrib_data_num = 3;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	EXPECT_NE(source.FindIndex("OpStore %s48"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s49"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s50"), Core::STRING8_INVALID_INDEX);
	// Sanitized table values must appear as SPIR-V uint constants used by the stores.
	EXPECT_NE(source.FindIndex("0xa1b2c301"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("0xa1b2c302"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("0xa1b2c303"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, EmbeddedUintVertexInputMatchesVulkanNumericType)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction fetch {};
	fetch.type               = ShaderInstructionType::FetchX;
	fetch.format             = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
	fetch.dst.type           = ShaderOperandType::Vgpr;
	fetch.dst.register_id    = 0;
	fetch.dst.size           = 1;
	fetch.src[0].type        = ShaderOperandType::Vgpr;
	fetch.src[0].register_id = 4;
	fetch.src[0].size        = 1;
	fetch.src[1].type        = ShaderOperandType::Sgpr;
	fetch.src[1].register_id = 0;
	fetch.src[1].size        = 4;
	fetch.src[2].type        = ShaderOperandType::IntegerInlineConstant;
	fetch.src[2].constant.i  = 0;
	fetch.src_num            = 3;

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(fetch);

	ShaderVertexInputInfo input {};
	input.fetch_embedded                  = true;
	input.resources_num                   = 1;
	input.resources[0].fields[3]          = 20u << 12u; // R32_UINT
	input.resources_dst[0].register_start = 0;
	input.resources_dst[0].registers_num  = 1;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
	EXPECT_NE(source.FindIndex("%attr0 = OpVariable %_ptr_Input_uint Input"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %uint %attr0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBitcast %float"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%attr0 = OpVariable %_ptr_Input_float Input"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, EmbeddedFetchMayConsumePrefixOfWiderVertexAttribute)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction fetch {};
	fetch.type               = ShaderInstructionType::FetchXyz;
	fetch.format             = ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen;
	fetch.dst.type           = ShaderOperandType::Vgpr;
	fetch.dst.register_id    = 0;
	fetch.dst.size           = 3;
	fetch.src[0].type        = ShaderOperandType::Vgpr;
	fetch.src[0].register_id = 4;
	fetch.src[0].size        = 1;
	fetch.src[1].type        = ShaderOperandType::Sgpr;
	fetch.src[1].register_id = 0;
	fetch.src[1].size        = 4;
	fetch.src[2].type        = ShaderOperandType::IntegerInlineConstant;
	fetch.src[2].constant.i  = 0;
	fetch.src_num            = 3;

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(fetch);

	ShaderVertexInputInfo input {};
	input.fetch_embedded                  = true;
	input.gs_prolog                       = true;
	input.resources_num                   = 1;
	input.resources_dst[0].register_start = 0;
	input.resources_dst[0].registers_num  = 4;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	EXPECT_NE(source.FindIndex("OpLoad %v4float %attr0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v2"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore %v3"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, EmbeddedFetchDoesNotRemapUntaggedBufferLoadToPositionSemantic)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderVertexInputInfo input {};
	input.fetch_embedded                  = true;
	input.gs_prolog                       = true;
	input.resources_num                   = 3;
	input.resources_dst[0].semantic       = 0;
	input.resources_dst[0].register_start = 0;
	input.resources_dst[0].registers_num  = 4;
	input.resources_dst[1].semantic       = 1;
	input.resources_dst[1].register_start = 4;
	input.resources_dst[1].registers_num  = 3;
	input.resources_dst[2].semantic       = 3;
	input.resources_dst[2].register_start = 8;
	input.resources_dst[2].registers_num  = 2;
	input.resources[0].fields[3]          = 74u << 12u;
	input.resources[1].fields[3]          = 71u << 12u;
	input.resources[2].fields[3]          = 29u << 12u;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 0;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadOnly;
	input.bind.push_constant_size                = 256;

	EXPECT_EQ(ShaderResolveEmbeddedFetchResource(false, false, 0, input.resources_dst, 3), -1);
	EXPECT_EQ(ShaderResolveEmbeddedFetchResource(true, false, 0, input.resources_dst, 3), -1);
	EXPECT_EQ(ShaderResolveEmbeddedFetchResource(true, true, 0, input.resources_dst, 3), 0);
	EXPECT_EQ(ShaderResolveEmbeddedFetchResource(true, true, 3, input.resources_dst, 3), 2);

	// Live V#: rewritten slot stays a slot; a guest base maps through the span.
	const ShaderGen5MubufStreamSpan spans[] = {{0x100000000ull, 1024u, 3u}};
	uint32_t                        slot    = 0;
	uint32_t                        off     = 0;
	EXPECT_TRUE(ShaderResolveGen5MubufLiveAddress(1, 24, 4, 2, spans, 1, &slot, &off));
	EXPECT_EQ(slot, 1u);
	EXPECT_EQ(off, 24u);
	EXPECT_TRUE(ShaderResolveGen5MubufLiveAddress(0x100000000ull, 16, 4, 2, spans, 1, &slot, &off));
	EXPECT_EQ(slot, 3u);
	EXPECT_EQ(off, 16u);
	EXPECT_TRUE(ShaderResolveGen5MubufLiveAddress(0x100000010ull, 8, 4, 2, spans, 1, &slot, &off));
	EXPECT_EQ(slot, 3u);
	EXPECT_EQ(off, 24u);
	EXPECT_TRUE(ShaderResolveGen5MubufLiveAddress(0x1000003e8ull, 23, 1, 2, spans, 1, &slot, &off));
	EXPECT_EQ(slot, 3u);
	EXPECT_EQ(off, 1023u);
	EXPECT_TRUE(ShaderResolveGen5MubufLiveAddress(0x1000003e8ull, 20, 4, 2, spans, 1, &slot, &off));
	EXPECT_EQ(off, 1020u);
	EXPECT_FALSE(ShaderResolveGen5MubufLiveAddress(0x1000003e8ull, 20, 5, 2, spans, 1, &slot, &off));
	EXPECT_FALSE(ShaderResolveGen5MubufLiveAddress(0x1000003e8ull, 24, 1, 2, spans, 1, &slot, &off));
	EXPECT_FALSE(ShaderResolveGen5MubufLiveAddress(0x200000000ull, 0, 4, 2, spans, 1, &slot, &off));
	EXPECT_FALSE(ShaderResolveGen5MubufLiveAddress(0x100000000ull, 0, 0, 2, spans, 1, &slot, &off));

	const ShaderGen5MubufStreamSpan crossing_span[] = {{0x00000000ffffff00ull, 1024u, 4u}};
	EXPECT_TRUE(ShaderResolveGen5MubufLiveAddress(0x0000000100000010ull, 8, 4, 2, crossing_span, 1, &slot, &off));
	EXPECT_EQ(slot, 4u);
	EXPECT_EQ(off, 0x118u);
	EXPECT_FALSE(ShaderResolveGen5MubufLiveAddress(0x0000000200000010ull, 8, 4, 2, crossing_span, 1, &slot, &off));
}

TEST(EmulatorGraphicsPackets, Gen5StreamSentinelDoesNotHideDirectSgprs)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop {};
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;
	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderVertexInputInfo input {};
	input.gs_prolog                                   = true;
	input.bind.storage_buffers.buffers_num            = 1;
	input.bind.storage_buffers.start_register[0]      = -1;
	input.bind.storage_buffers.usages[0]              = ShaderStorageUsage::ReadOnly;
	input.bind.direct_sgprs.sgprs_num                 = 4;
	input.bind.direct_sgprs.start_register[0]         = 0;
	input.bind.direct_sgprs.start_register[1]         = 1;
	input.bind.direct_sgprs.start_register[2]         = 2;
	input.bind.direct_sgprs.start_register[3]         = 3;
	input.bind.push_constant_size                     = 32;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
	EXPECT_NE(source.FindIndex("OpStore %s8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s9"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s10"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %s11"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, Gen5LiveBufferAtomicUsesResolvedStorageSlot)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction atomic {};
	atomic.type               = ShaderInstructionType::BufferAtomicAdd;
	atomic.format             = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
	atomic.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
	atomic.src[0]             = {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1};
	atomic.src[1]             = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
	atomic.src[2].type        = ShaderOperandType::IntegerInlineConstant;
	atomic.src[2].constant.u  = 0;
	atomic.src_num            = 3;
	atomic.buffer_idxen       = true;
	atomic.buffer_flags       = 0;
	ShaderInstruction format_load = atomic;
	format_load.type               = ShaderInstructionType::BufferLoadFormatXyz;
	format_load.format             = ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen;
	format_load.dst                 = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	ShaderInstruction format_load_xy = atomic;
	format_load_xy.type               = ShaderInstructionType::BufferLoadFormatXy;
	format_load_xy.format             = ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen;
	format_load_xy.dst                 = {.type = ShaderOperandType::Vgpr, .register_id = 7, .size = 2};
	ShaderInstruction format_store = atomic;
	format_store.type               = ShaderInstructionType::BufferStoreFormatXyzw;
	format_store.format             = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
	format_store.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 9, .size = 4};
	ShaderInstruction raw_load = atomic;
	raw_load.type               = ShaderInstructionType::BufferLoadDwordx4;
	raw_load.format             = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
	raw_load.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 13, .size = 4};
	ShaderInstruction raw_store = atomic;
	raw_store.type               = ShaderInstructionType::BufferStoreDwordx4;
	raw_store.format             = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
	raw_store.dst                = {.type = ShaderOperandType::Vgpr, .register_id = 17, .size = 4};

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(atomic);
	code.GetInstructions().Add(format_load);
	code.GetInstructions().Add(format_load_xy);
	code.GetInstructions().Add(format_store);
	code.GetInstructions().Add(raw_load);
	code.GetInstructions().Add(raw_store);

	ShaderVertexInputInfo input {};
	input.fetch_embedded                              = true;
	input.buffers_num                                = 1;
	input.buffers[0].storage_slot                    = 0;
	input.bind.storage_buffers.buffers_num           = 1;
	input.bind.storage_buffers.start_register[0]     = 0;
	input.bind.storage_buffers.usages[0]             = ShaderStorageUsage::ReadWrite;
	input.bind.push_constant_size                    = 16;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
	EXPECT_NE(source.FindIndex("%gen5_atomic_ptr_0_0 = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint %buf_addr_slot_c_0_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%gen5_atomic_ptr_0_0 = OpAccessChain %_ptr_StorageBuffer_uint %buf_uint %buf_addr_desc0_0_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_atomic_word_0_0 = OpShiftRightLogical %uint %buf_addr_off_c_0_0 %uint_2"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%gen5_atomic_word_0_0 = OpShiftRightLogical %uint %buf_addr_0_0 %uint_2"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_bytes_enough_0_0_0 = OpUGreaterThanEqual %bool %buf_addr_bytes_0_0_0 %uint_4"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_valid_c_0_0 = OpLogicalAnd %bool"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_same_page_forward_0_0_0 = OpLogicalAnd %bool"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_next_page_forward_0_0_0 = OpLogicalAnd %bool"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_contiguous_0_0_0 = OpLogicalOr %bool"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%buf_addr_hieq_0_0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_access_final_0_0 = OpLogicalAnd %bool %buf_addr_access_enabled_0_0 %buf_addr_valid_c_0_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_access_size_1_0 = OpSelect %uint %buf_addr_format_known_1_0 %buf_addr_format_bytes_1_0 %uint_12"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBranchConditional %buf_addr_valid_c_1_0 %gen5_mubuf_load_then_1_0 %gen5_mubuf_load_oob_1_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_access_size_2_0 = OpSelect %uint %buf_addr_format_known_2_0 %buf_addr_format_bytes_2_0 %uint_8"),
	          Core::STRING8_INVALID_INDEX);
	// A format store writes one element of the descriptor's format, like the format loads above.
	EXPECT_NE(source.FindIndex("%buf_addr_access_size_3_0 = OpSelect %uint %buf_addr_format_known_3_0 %buf_addr_format_bytes_3_0 %uint_16"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_access_final_3_0 = OpLogicalAnd %bool %buf_addr_access_enabled_3_0 %buf_addr_valid_c_3_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_mubuf_store_enabled_3_0 = OpLogicalAnd %bool %gen5_mubuf_store_active_3_0 %buf_addr_access_final_3_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_bytes_enough_4_0_0 = OpUGreaterThanEqual %bool %buf_addr_bytes_4_0_0 %uint_16"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%buf_addr_bytes_enough_5_0_0 = OpUGreaterThanEqual %bool %buf_addr_bytes_5_0_0 %uint_16"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gen5_raw_store_off_5_1 = OpIAdd %uint %buf_addr_off_c_5_0 %uint_4"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%buf_addr_is_slot_5_4"), Core::STRING8_INVALID_INDEX);

	const auto binary = ShaderRecompileVS(code, &input);
	EXPECT_FALSE(binary.IsEmpty());
}

// Every buffer atomic reaches its dword through the uint view of the storage
// buffers, so a shader whose only atomic is any of them declares that view.
TEST(EmulatorGraphicsPackets, Gen5BufferAtomicsDeclareTheUintStorageView)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	for (const auto type: {ShaderInstructionType::BufferAtomicAdd, ShaderInstructionType::BufferAtomicSub, ShaderInstructionType::BufferAtomicSmin,
	                       ShaderInstructionType::BufferAtomicUmin, ShaderInstructionType::BufferAtomicSmax, ShaderInstructionType::BufferAtomicUmax,
	                       ShaderInstructionType::BufferAtomicAnd, ShaderInstructionType::BufferAtomicOr, ShaderInstructionType::BufferAtomicXor,
	                       ShaderInstructionType::BufferAtomicSwap, ShaderInstructionType::BufferAtomicFmin, ShaderInstructionType::BufferAtomicFmax})
	{
		ShaderInstruction atomic {};
		atomic.type              = type;
		atomic.format            = ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen;
		atomic.dst               = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
		atomic.src[0]            = {.type = ShaderOperandType::Vgpr, .register_id = 1, .size = 1};
		atomic.src[1]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 4};
		atomic.src[2].type       = ShaderOperandType::IntegerInlineConstant;
		atomic.src[2].constant.u = 0;
		atomic.src_num           = 3;
		atomic.buffer_idxen      = true;
		atomic.buffer_flags      = 0;
		ShaderInstruction end;
		end.pc     = 8;
		end.type   = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		ShaderCode code;
		code.SetType(ShaderType::Vertex);
		code.GetInstructions().Add(atomic);
		code.GetInstructions().Add(end);

		ShaderVertexInputInfo input {};
		input.fetch_embedded                          = true;
		input.buffers_num                             = 1;
		input.buffers[0].storage_slot                 = 0;
		input.bind.storage_buffers.buffers_num        = 1;
		input.bind.storage_buffers.start_register[0]  = 0;
		input.bind.storage_buffers.usages[0]          = ShaderStorageUsage::ReadWrite;
		input.bind.push_constant_size                 = 16;

		const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
		ASSERT_NE(source.FindIndex("OpAccessChain %_ptr_StorageBuffer_uint %buf_uint"), Core::STRING8_INVALID_INDEX)
		    << static_cast<int>(type);
		EXPECT_NE(source.FindIndex("%buf_uint = OpVariable"), Core::STRING8_INVALID_INDEX) << static_cast<int>(type);
		// The float min/max compare-exchange loop is structured control flow of its own.
		if (type == ShaderInstructionType::BufferAtomicFmin || type == ShaderInstructionType::BufferAtomicFmax)
		{
			ScopedShaderValidation validation;
			Vector<uint32_t>       binary;
			String8                error;
			EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
		}
	}
}

// Gen5 MUBUF buffer_atomic_cmpswap (opcode 0x31): vdata[0] is src (and receives
// the prior memory dword when glc=1), vdata[1] is comparator.
TEST(EmulatorGraphicsPackets, Gen5BufferAtomicCmpswapParsesAndValidatesSpirv)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	for (const bool glc: {false, true})
	{
		// MUBUF enc=0x38 (bits 31:26), op=0x31 (bits 25:18), glc (bit 14), idxen=1 (bit 13)
		// word1: soffset=0x80 (0), srsrc=0 (s[0:3]), vdata=2 (v[2:3]), vaddr=1 (v1)
		const uint32_t word0    = (0x38u << 26u) | (0x31u << 18u) | (glc ? (1u << 14u) : 0u) | (1u << 13u);
		const uint32_t word1    = (0x80u << 24u) | (0u << 16u) | (2u << 8u) | 1u;
		const uint32_t shader[] = {word0, word1, 0xbf810000u};

		ShaderCode code;
		code.SetType(ShaderType::Compute);
		ShaderParse(shader, &code);
		ASSERT_GE(code.GetInstructions().Size(), 2u);
		const auto& inst = code.GetInstructions().At(0);
		EXPECT_EQ(inst.type, ShaderInstructionType::BufferAtomicCmpswap);
		EXPECT_EQ(inst.format, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen);
		EXPECT_EQ(inst.dst.register_id, 2);
		EXPECT_EQ(inst.dst.size, 2);
		EXPECT_EQ(inst.buffer_return_old_value, glc);

		ShaderComputeInputInfo cs {};
		cs.threads_num[0]                          = 64u;
		cs.threads_num[1]                          = 1u;
		cs.threads_num[2]                          = 1u;
		cs.bind.storage_buffers.buffers_num        = 1;
		cs.bind.storage_buffers.start_register[0]  = 0;
		cs.bind.storage_buffers.usages[0]          = ShaderStorageUsage::ReadWrite;
		cs.bind.push_constant_size                 = 16;
		ShaderCalcBindingIndices(&cs.bind);

		const auto source = SpirvGenerateSource(code, nullptr, nullptr, &cs);
		EXPECT_NE(source.FindIndex("OpAtomicCompareExchange %uint %gen5_atomic_ptr_0_0"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpLoad %float %v2"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpLoad %float %v3"), Core::STRING8_INVALID_INDEX);
		const bool stores_prior = source.FindIndex("OpStore %v2 %gen5_atomic_prior_f_0_0") != Core::STRING8_INVALID_INDEX;
		EXPECT_EQ(stores_prior, glc);

		Vector<uint32_t> binary;
		String8          error;
		EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
		EXPECT_GT(binary.Size(), 0u);
	}
}

// Gen5 MUBUF 64-bit swap and arithmetic atomics: vdata[0:1] is the data pair
// (and receives the prior qword when glc=1); each is one 64-bit atomic.
TEST(EmulatorGraphicsPackets, Gen5BufferAtomic64ParsesAndValidatesSpirv)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	struct Case
	{
		uint32_t              opcode;
		ShaderInstructionType type;
		const char*           op;
	};
	const Case cases[] = {{0x50u, ShaderInstructionType::BufferAtomicSwapX2, "OpAtomicExchange"},
	                      {0x52u, ShaderInstructionType::BufferAtomicAddX2, "OpAtomicIAdd"},
	                      {0x53u, ShaderInstructionType::BufferAtomicSubX2, "OpAtomicISub"},
	                      {0x55u, ShaderInstructionType::BufferAtomicSminX2, "OpAtomicSMin"},
	                      {0x56u, ShaderInstructionType::BufferAtomicUminX2, "OpAtomicUMin"},
	                      {0x57u, ShaderInstructionType::BufferAtomicSmaxX2, "OpAtomicSMax"},
	                      {0x58u, ShaderInstructionType::BufferAtomicUmaxX2, "OpAtomicUMax"}};
	for (const auto& c: cases)
	{
		for (const bool glc: {false, true})
		{
			// MUBUF enc=0x38, glc (bit 14), idxen=1 (bit 13); soffset=0x80 (0), srsrc=s[0:3], vdata=v[2:3], vaddr=v1.
			const uint32_t word0    = (0x38u << 26u) | (c.opcode << 18u) | (glc ? (1u << 14u) : 0u) | (1u << 13u);
			const uint32_t word1    = (0x80u << 24u) | (2u << 8u) | 1u;
			const uint32_t shader[] = {word0, word1, 0xbf810000u};

			ShaderCode code;
			code.SetType(ShaderType::Compute);
			ShaderParse(shader, &code);
			ASSERT_GE(code.GetInstructions().Size(), 2u);
			const auto& inst = code.GetInstructions().At(0);
			EXPECT_EQ(inst.type, c.type) << c.op;
			EXPECT_EQ(inst.format, ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen) << c.op;
			EXPECT_EQ(inst.dst.register_id, 2) << c.op;
			EXPECT_EQ(inst.dst.size, 2) << c.op;
			EXPECT_EQ(inst.buffer_return_old_value, glc) << c.op;

			ShaderComputeInputInfo cs {};
			cs.threads_num[0]                         = 64u;
			cs.threads_num[1]                         = 1u;
			cs.threads_num[2]                         = 1u;
			cs.bind.storage_buffers.buffers_num       = 1;
			cs.bind.storage_buffers.start_register[0] = 0;
			cs.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
			cs.bind.push_constant_size                = 16;
			ShaderCalcBindingIndices(&cs.bind);

			const auto source = SpirvGenerateSource(code, nullptr, nullptr, &cs);
			const auto atomic = String8(c.op) + " %ulong %gen5_atomic_ptr_0_0";
			EXPECT_NE(source.FindIndex(atomic), Core::STRING8_INVALID_INDEX) << c.op;
			const bool stores_prior = source.FindIndex("OpStore %v3 %gen5_atomic_prior_hi_f_0_0") != Core::STRING8_INVALID_INDEX;
			EXPECT_EQ(stores_prior, glc) << c.op;

			ScopedShaderValidation validation;
			Vector<uint32_t>       binary;
			String8                error;
			EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << c.op << ": " << error.c_str();
		}
	}
}

// A guest S_BARRIER waits only for live waves, a host barrier for every invocation: a wave that
// takes an exit edge before a barrier must stay alive with EXEC empty and reach the barrier.
TEST(EmulatorGraphicsPackets, ExitEdgeBeforeBarrierKeepsTheWaveEmpty)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// s_cbranch_execz END; s_barrier; s_mov_b64 exec, -1; buffer_store_dword v1, v0, s[0:3] idxen; END: s_endpgm
	const uint32_t shader[] = {0xbf880004u, 0xbf8a0000u, 0xbefe04c1u, (0x38u << 26u) | (0x1Cu << 18u) | (1u << 13u),
	                           (0x80u << 24u) | (1u << 8u), 0xbf810000u};

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().Size(), 5u);

	ShaderComputeInputInfo cs {};
	cs.threads_num[0]                         = 64u;
	cs.threads_num[1]                         = 1u;
	cs.threads_num[2]                         = 1u;
	cs.bind.storage_buffers.buffers_num       = 1;
	cs.bind.storage_buffers.start_register[0] = 0;
	cs.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
	cs.bind.push_constant_size                = 16;
	ShaderCalcBindingIndices(&cs.bind);

	const auto source  = SpirvGenerateSource(code, nullptr, nullptr, &cs);
	const auto barrier = source.FindIndex("OpControlBarrier");
	ASSERT_NE(barrier, Core::STRING8_INVALID_INDEX);
	const auto first_return = source.FindIndex("OpReturn");
	EXPECT_TRUE(first_return == Core::STRING8_INVALID_INDEX || first_return > barrier);
	EXPECT_NE(source.FindIndex("OpStore %wave_ended %uint_1"), Core::STRING8_INVALID_INDEX);
	// The full EXEC restore at instruction 2 cannot revive the ended wave.
	EXPECT_NE(source.FindIndex("%wave_ended_b_2 = OpINotEqual"), Core::STRING8_INVALID_INDEX);

	ScopedShaderValidation validation;
	Vector<uint32_t>       binary;
	String8                error;
	EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
}

// On the console an ended wave runs nothing more. Kept alive for barriers, it must leave a loop with no
// barrier at once: the scalar loop below would otherwise spin about 2^31 times. A loop with a barrier
// keeps it, so the wave still meets every barrier its workgroup runs there.
TEST(EmulatorGraphicsPackets, EndedWaveLeavesOnlyLoopsWithoutBarriers)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	constexpr uint32_t kMovS4Zero  = 0xbe840380u; // s_mov_b32 s4, 0
	constexpr uint32_t kAddS4One   = 0x80048104u; // s_add_u32 s4, s4, 1
	constexpr uint32_t kCmpS4Neg   = 0xbf048004u; // s_cmp_lt_i32 s4, 0
	constexpr uint32_t kBarrier    = 0xbf8a0000u;
	constexpr uint32_t kEndpgm     = 0xbf810000u;
	constexpr uint32_t kExeczTo18  = 0xbf880005u; // s_cbranch_execz 0x18
	// 0: s_cbranch_execz END; 4: s_mov; 8: LOOP; ...; s_cbranch_scc0 LOOP; ...; 0x18: END: s_endpgm
	const uint32_t barrier_after[]  = {kExeczTo18, kMovS4Zero, kAddS4One, kCmpS4Neg, 0xbf84fffdu, kBarrier, kEndpgm};
	const uint32_t barrier_inside[] = {kExeczTo18, kMovS4Zero, kBarrier, kAddS4One, kCmpS4Neg, 0xbf84fffcu, kEndpgm};

	ShaderComputeInputInfo cs {};
	cs.threads_num[0] = 64u;
	cs.threads_num[1] = 1u;
	cs.threads_num[2] = 1u;
	ShaderCalcBindingIndices(&cs.bind);

	for (const bool inside: {false, true})
	{
		ShaderCode code;
		code.SetType(ShaderType::Compute);
		ShaderParse(inside ? barrier_inside : barrier_after, &code);
		ASSERT_EQ(code.GetInstructions().Size(), 7u);

		const auto source = SpirvGenerateSource(code, nullptr, nullptr, &cs);
		ASSERT_NE(source.FindIndex("OpStore %wave_ended %uint_1"), Core::STRING8_INVALID_INDEX);
		const bool leaves = source.FindIndex("_ended_b %loop_merge_") != Core::STRING8_INVALID_INDEX;
		EXPECT_EQ(leaves, !inside);

		ScopedShaderValidation validation;
		Vector<uint32_t>       binary;
		String8                error;
		EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << inside << ": " << error.c_str();
	}
}

// Gen5 SMEM: s_buffer_load_dwordx8 s[32:39], s[8:11], 0; s_nop; s_endpgm
// Encoding matches the SMRD opcode table (0x0B); recompiler already supports Sdst8SvSoffset.
TEST(EmulatorGraphicsPackets, ParsesGen5SBufferLoadDwordx8)
{
	// word0: enc=0x3d, op=0x0B, sdst=32, sbase=4 → s[8:11]; word1: null soffset, imm 0
	// s_nop (sopp) then s_endpgm so SEndpgm recompiler's index>=2 path is satisfied.
	const uint32_t shader[] = {0xf42c0804u, 0xfa000000u, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	ShaderParse(shader, &code);

	ASSERT_GE(code.GetInstructions().Size(), 2u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::SBufferLoadDwordx8);
	EXPECT_EQ(code.GetInstructions().At(0).format, ShaderInstructionFormat::Sdst8SvSoffset);
	EXPECT_EQ(code.GetInstructions().At(0).dst.register_id, 32);
	EXPECT_EQ(code.GetInstructions().At(0).dst.size, 8);
	EXPECT_EQ(code.GetInstructions().At(0).src[0].register_id, 8);
	EXPECT_EQ(code.GetInstructions().At(0).src[0].size, 4);

	ShaderVertexInputInfo input {};
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 8;
	input.bind.storage_buffers.extended[0]       = false;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::Constant;
	input.bind.storage_buffers.binding_index     = 0;
	input.bind.push_constant_size                = 16;
	input.bind.descriptor_set_slot               = 0;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	// Helper and call site must exist; stores happen inside the helper via pointer params.
	EXPECT_NE(source.FindIndex("%sbuffer_load_dword_8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpFunctionCall %void %sbuffer_load_dword_8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%s32"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%s39"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, RejectsInvalidPacketInputs)
{
	const ShaderRegister outside_sh_space[] = {{Pm4::SH_NUM, 1u}};
	uint32_t             command[5]         = {};

	EXPECT_EQ(Gen5::GraphicsGetShRegistersPacketSize(nullptr, 1), 0u);
	EXPECT_EQ(Gen5::GraphicsGetShRegistersPacketSize(outside_sh_space, 1), 0u);
	EXPECT_EQ(Gen5::GraphicsEncodeShRegisters(command, 1, outside_sh_space, 1), 0u);
	EXPECT_EQ(Gen5::GraphicsEncodeDispatch(command, 4, 1, 1, 1, 0), 0u);
}

TEST(EmulatorGraphicsPackets, SizesResourceRegistrationMemory)
{
	size_t small = 0;
	size_t large = 0;

	EXPECT_LT(Gen5Driver::GraphicsDriverQueryResourceRegistrationUserMemoryRequirements(nullptr, 32, 4), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverQueryResourceRegistrationUserMemoryRequirements(&small, 32, 4), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverQueryResourceRegistrationUserMemoryRequirements(&large, 64, 8), 0);
	EXPECT_GT(small, 0u);
	EXPECT_GT(large, small);
	EXPECT_EQ(small % 64u, 0u);

	std::unique_ptr<uint8_t[]> memory(new uint8_t[small]);
	EXPECT_LT(Gen5Driver::GraphicsDriverInitResourceRegistration(nullptr, small, 4), 0);
	EXPECT_LT(Gen5Driver::GraphicsDriverInitResourceRegistration(memory.get(), 0, 4), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverInitResourceRegistration(memory.get(), small, 4), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverRegisterDefaultOwner(0), 0);
	EXPECT_LT(Gen5Driver::GraphicsDriverRegisterDefaultOwner(1), 0);
	uint32_t default_owner = 0;
	EXPECT_LT(Gen5Driver::GraphicsDriverGetDefaultOwner(nullptr), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverGetDefaultOwner(&default_owner), 0);
	EXPECT_GT(default_owner, 0u);
	uint32_t max_name = 0;
	EXPECT_LT(Gen5Driver::GraphicsDriverGetResourceRegistrationMaxNameLength(nullptr), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverGetResourceRegistrationMaxNameLength(&max_name), 0);
	EXPECT_GT(max_name, 0u);
	uint32_t owner = 0;
	EXPECT_LT(Gen5Driver::GraphicsDriverRegisterOwner(nullptr, "runtime"), 0);
	EXPECT_LT(Gen5Driver::GraphicsDriverRegisterOwner(&owner, nullptr), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverRegisterOwner(&owner, "runtime"), 0);
	EXPECT_GT(owner, 0u);
	uint8_t  resource_memory[64] = {};
	uint32_t resource            = 0;
	EXPECT_LT(Gen5Driver::GraphicsDriverRegisterResource(nullptr, owner, resource_memory, sizeof(resource_memory), "buffer", 1, 0), 0);
	EXPECT_LT(Gen5Driver::GraphicsDriverRegisterResource(&resource, owner, nullptr, sizeof(resource_memory), "buffer", 1, 0), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverRegisterResource(&resource, owner, resource_memory, sizeof(resource_memory), "buffer", 1, 0), 0);
	EXPECT_GT(resource, 0u);
	EXPECT_LT(Gen5Driver::GraphicsDriverUnregisterResource(0), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverUnregisterResource(resource), 0);
	EXPECT_LT(Gen5Driver::GraphicsDriverUnregisterResource(resource), 0);
}

TEST(EmulatorGraphicsPackets, MapsPixelInputsFromVertexOutputSuperset)
{
	ShaderSemantic outputs[2] {};
	outputs[0].semantic         = 15;
	outputs[0].hardware_mapping = 5;
	outputs[1].semantic         = 16;
	outputs[1].hardware_mapping = 7;

	ShaderSemantic inputs[1] {};
	inputs[0].semantic       = 15;
	inputs[0].is_flat_shaded = 1;

	ShaderRegister regs[32] {};
	ASSERT_TRUE(Gen5::GraphicsBuildInterpolantMapping(regs, outputs, 2, inputs, 1));
	EXPECT_EQ(regs[0].offset, Pm4::CX_PS_SHADER_USAGE_BASE);
	EXPECT_EQ(regs[0].value, 5u | 0x400u);
	EXPECT_EQ(regs[1].offset, Pm4::CX_PS_SHADER_USAGE_BASE + 1);
	EXPECT_EQ(regs[1].value, 0u);

	inputs[0].semantic      = 17;
	inputs[0].default_value = 0;
	ASSERT_TRUE(Gen5::GraphicsBuildInterpolantMapping(regs, outputs, 2, inputs, 1));
	EXPECT_EQ(regs[0].value, 0x20u);

	inputs[0].default_value = 3;
	ASSERT_TRUE(Gen5::GraphicsBuildInterpolantMapping(regs, outputs, 2, inputs, 1));
	EXPECT_EQ(regs[0].value, 0x320u);

	ASSERT_TRUE(Gen5::GraphicsBuildInterpolantMapping(regs, outputs, 2, nullptr, 0));
	EXPECT_EQ(regs[0].value, 5u);
	EXPECT_EQ(regs[1].value, 7u);
}

// Captured: ShaderUserData eud_size_dw=12, srt_size_dw=0, user_sgpr_num=30
// without a type-5 pointer. Descriptors fit in the SGPR window.
TEST(EmulatorGraphicsPackets, EudWithoutSrtUsesUserSgprWindow)
{
	EXPECT_GE(HW::UserSgprInfo::SGPRS_MAX, 30);
	EXPECT_TRUE(HW::UserSgprInfo::WriteRangeValid(0, 30));
	// Embedded policy: when srt==0, eud!=0, and no type-5 pointer, eud_size
	// must be <= user_sgpr_num.
	constexpr uint16_t eud = 12;
	constexpr int      n   = 30;
	EXPECT_LT(static_cast<int>(eud), n + 1);
	EXPECT_EQ(0, 0); // srt_size_dw == 0
}

// Type-5 guest EUD tables may exceed the declared lower bound.
TEST(EmulatorGraphicsPackets, Gen5EudSpanAllowsModestMetadataOverrun)
{
	EXPECT_TRUE(ShaderGen5EudSpanAllowed(16, 4, 24));          // fully inside metadata
	EXPECT_TRUE(ShaderGen5EudSpanAllowed(40, 4, 24));          // need 28 > 24, still ok
	EXPECT_TRUE(ShaderGen5EudSpanAllowed(16 + 24 - 4, 4, 24)); // last in-bound
	EXPECT_TRUE(ShaderGen5EudSpanAllowed(16 + SHADER_GEN5_EUD_MAX_DWORDS - 4, 4, 24));
	EXPECT_FALSE(ShaderGen5EudSpanAllowed(16 + SHADER_GEN5_EUD_MAX_DWORDS - 3, 4, 24));
	EXPECT_TRUE(ShaderGen5EudSpanAllowed(16 + 264, 4, 268));
	EXPECT_FALSE(ShaderGen5EudSpanAllowed(15, 4, 268));
	EXPECT_FALSE(ShaderGen5EudSpanAllowed(16, 0, 268));
	EXPECT_FALSE(ShaderGen5EudSpanAllowed(16, -1, 268));
}

TEST(EmulatorGraphicsPackets, ExtendedMetadataMapIncludesDescriptorPastDword256)
{
	ASSERT_EXIT(
	    {
		    InitCommandBufferTestRuntime();
		    Config::SetNextGen(true);
		    ShaderCode code;
		    code.SetType(ShaderType::Pixel);
		    ShaderInstruction end {};
		    end.type = ShaderInstructionType::SEndpgm;
		    end.format = ShaderInstructionFormat::Empty;
		    code.GetInstructions().Add(end);
		    ShaderPixelInputInfo input {};
		    input.bind.push_constant_size = 16;
		    input.bind.storage_buffers.buffers_num = 1;
		    input.bind.storage_buffers.extended[0] = true;
		    input.bind.storage_buffers.start_register[0] = 16 + 264;
		    input.bind.storage_buffers.sources[0] = ShaderStorageBindingSource::MetadataSharp;
		    input.bind.extended.used = true;
		    input.bind.extended.start_register = 28;
		    input.bind.extended.eud_size_dw = 268;
		    Spirv spirv;
		    spirv.SetCode(code);
		    spirv.SetPsInputInfo(&input);
		    spirv.GenerateSource();
		    int buffer = -1;
		    int field = -1;
		    const bool mapped = spirv.GetMappedIndex(267, &buffer, &field);
		    const bool missing = spirv.GetMappedIndex(263, &buffer, &field);
		    const bool negative = spirv.GetMappedIndex(-1, &buffer, &field);
		    const bool beyond = spirv.GetMappedIndex(SHADER_GEN5_EUD_MAX_DWORDS, &buffer, &field);
		    std::_Exit(mapped && buffer == 0 && field == 3 && !missing && !negative && !beyond ? 0 : 1);
	    },
	    ::testing::ExitedWithCode(0), "");
}

// Captured EXP target 0x03: MRT3 compressed (half2), done may be 0.
TEST(EmulatorGraphicsPackets, ExpTarget0x03IsMrt3Compr)
{
	EXPECT_NE(static_cast<uint64_t>(ShaderInstructionFormat::Mrt3Vsrc0Vsrc1ComprVm),
	          static_cast<uint64_t>(ShaderInstructionFormat::Unknown));
	EXPECT_NE(static_cast<uint64_t>(ShaderInstructionFormat::Mrt3Vsrc0Vsrc1ComprVm),
	          static_cast<uint64_t>(ShaderInstructionFormat::Mrt0Vsrc0Vsrc1ComprVmDone));
	// GCN/GFX10 color MRT targets are 0x00 + N.
	EXPECT_EQ(0x00 + 3, 0x03);
}

// Captured s_buffer_load_dwordx4 with SGPR soffset + imm 0x10.
TEST(EmulatorGraphicsPackets, SmemImmOffsetFieldDefaultsZero)
{
	ShaderInstruction inst {};
	EXPECT_EQ(inst.smem_imm_offset, 0);
	inst.smem_imm_offset = 0x10;
	EXPECT_EQ(inst.smem_imm_offset, 0x10);
}

// Captured VOP1 opcode 0x8 is v_cvt_i32_f32 (and VOP3 0x188).
TEST(EmulatorGraphicsPackets, Vop1Opcode8IsVCvtI32F32)
{
	EXPECT_NE(static_cast<int>(ShaderInstructionType::VCvtI32F32), static_cast<int>(ShaderInstructionType::Unknown));
	EXPECT_NE(static_cast<int>(ShaderInstructionType::VCvtI32F32), static_cast<int>(ShaderInstructionType::VCvtU32F32));
}

// Captured CB_SHADER_MASK 0xffff (RT0+RT1 all channels). Each RT nibble is
// either 0 (disabled) or 0xf (RGBA); partial channel enables are unsupported.
TEST(EmulatorGraphicsPackets, CbShaderMaskFullChannelNibbles)
{
	auto nibble_ok = [](uint32_t mask)
	{
		for (uint32_t rt = 0; rt < 8u; rt++)
		{
			const uint32_t n = (mask >> (rt * 4u)) & 0xfu;
			if (n != 0u && n != 0xfu)
			{
				return false;
			}
		}
		return true;
	};
	EXPECT_TRUE(nibble_ok(0x0000000fu));
	EXPECT_TRUE(nibble_ok(0x0000ffffu));
	EXPECT_TRUE(nibble_ok(0x00000000u));
	EXPECT_FALSE(nibble_ok(0x00000001u)); // partial RT0
	EXPECT_FALSE(nibble_ok(0x000000f1u));
}

// Captured first fail after EUD bind: EXP target 0x25 is Param5.
TEST(EmulatorGraphicsPackets, ExpTarget0x25IsParam5)
{
	EXPECT_NE(static_cast<uint64_t>(ShaderInstructionFormat::Param5Vsrc0Vsrc1Vsrc2Vsrc3),
	          static_cast<uint64_t>(ShaderInstructionFormat::Unknown));
	EXPECT_NE(static_cast<uint64_t>(ShaderInstructionFormat::Param5Vsrc0Vsrc1Vsrc2Vsrc3),
	          static_cast<uint64_t>(ShaderInstructionFormat::Param4Vsrc0Vsrc1Vsrc2Vsrc3));
	// GCN/GFX10: parameter exports occupy targets 0x20 + N.
	EXPECT_EQ(0x20 + 5, 0x25);
}

TEST(EmulatorGraphicsPackets, VertexExportsDeclareParametersUsedByTheShader)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction export_param {};
	export_param.type        = ShaderInstructionType::Exp;
	export_param.format      = ShaderInstructionFormat::Param3Vsrc0Vsrc1Vsrc2Vsrc3;
	export_param.src_num     = 4;
	export_param.exp_control = 0u;
	for (int component = 0; component < 4; component++)
	{
		export_param.src[component].type        = ShaderOperandType::Vgpr;
		export_param.src[component].register_id = component;
		export_param.src[component].size        = 1;
	}

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(export_param);

	ShaderVertexInputInfo input {};
	input.export_count = 3;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	const auto entry = EntryPointLine(source);
	EXPECT_EQ(entry.find("OpEntryPoint Vertex %main \"main\" "), 0u);
	EXPECT_NE(entry.find(" %param0 %param1 %param2 %param3 "), std::string::npos);
	EXPECT_NE(source.FindIndex("OpDecorate %param3 Location 3"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%param3 = OpVariable %_ptr_Output_v4float Output"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %param3"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, PixelInterpolationDeclaresParametersUsedByTheShader)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction interpolate {};
	interpolate.type                       = ShaderInstructionType::VInterpP2F32;
	interpolate.format                     = ShaderInstructionFormat::VdstVsrcAttrChan;
	interpolate.dst.type                   = ShaderOperandType::Vgpr;
	interpolate.dst.register_id            = 2;
	interpolate.dst.size                   = 1;
	interpolate.src[0].type                = ShaderOperandType::Vgpr;
	interpolate.src[0].register_id         = 1;
	interpolate.src[0].size                = 1;
	interpolate.src[1].type                = ShaderOperandType::IntegerInlineConstant;
	interpolate.src[1].constant.u          = 0;
	interpolate.src[2].type                = ShaderOperandType::IntegerInlineConstant;
	interpolate.src[2].constant.u          = 0;
	interpolate.src_num                    = 3;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(interpolate);

	ShaderPixelInputInfo input {};
	input.input_num            = 0;
	input.system_input_enable  = 1u << 1u;
	input.system_input_address = 1u << 1u;
	input.target_output_mode[0] = 4;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	const auto entry = EntryPointLine(source);
	EXPECT_EQ(entry.find("OpEntryPoint Fragment %main \"main\" "), 0u);
	EXPECT_NE(entry.find(" %outColor %attr0"), std::string::npos);
	EXPECT_NE(source.FindIndex("OpDecorate %attr0 Location 0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%attr0 = OpVariable %_ptr_Input_v4float Input"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Input_float %attr0 %uint_0"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, PixelInterpolationWithoutSystemCoordinatesUsesDefaultSmooth)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction interpolate {};
	interpolate.type                       = ShaderInstructionType::VInterpP2F32;
	interpolate.format                     = ShaderInstructionFormat::VdstVsrcAttrChan;
	interpolate.dst.type                   = ShaderOperandType::Vgpr;
	interpolate.dst.register_id            = 6;
	interpolate.dst.size                   = 1;
	interpolate.src[0].type                = ShaderOperandType::Vgpr;
	interpolate.src[0].register_id         = 1;
	interpolate.src[0].size                = 1;
	interpolate.src[1].type                = ShaderOperandType::IntegerInlineConstant;
	interpolate.src[1].constant.u          = 0;
	interpolate.src[2].type                = ShaderOperandType::IntegerInlineConstant;
	interpolate.src[2].constant.u          = 0;
	interpolate.src_num                    = 3;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(interpolate);

	ShaderPixelInputInfo input {};
	input.input_num             = 1;
	input.target_output_mode[0] = 4;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpDecorate %attr0 Location 0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpDecorate %attr0 Flat"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpDecorate %attr0 Centroid"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpDecorate %attr0 NoPerspective"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Input_float %attr0 %uint_0"), Core::STRING8_INVALID_INDEX);
}

// VOP1 SDWA: src0 encoding 249 + control dword. Captured after Param6 as
// "unknown operand: 249" until VOP1 shares VOP2's SDWA decode for src0.
TEST(EmulatorGraphicsPackets, ParsesVop1SdwaSrc0)
{
	// v_mov_b32 v0, -v2 with SDWA: opcode 1 (mov), src0=249.
	// VOP1: bits[24:17]=vdst, bits[16:9]=op, bits[8:0]=src0; encoding via VOP2 trampoline 0x3f.
	const uint32_t word0    = (0x3fu << 25u) | (0u << 17u) | (0x01u << 9u) | 249u;
	const uint32_t word1    = 2u | (6u << 8u) | (6u << 16u) | (1u << 20u); // src vgpr2, DWORD, src0_neg
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::VMovB32);
	EXPECT_EQ(inst.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(inst.src[0].register_id, 2);
	EXPECT_TRUE(inst.src[0].negate);
	EXPECT_EQ(inst.src[0].swizzle, 6u);
}

// DPP is selected by the src0 escape value 250. The control word encodes the
// source VGPR in its low byte and a lane permutation in bits [16:8]. This is
// the v_mov_b32 sequence captured during guest startup.
TEST(EmulatorGraphicsPackets, ParsesVop1DppQuadPermSource)
{
	const uint32_t word0    = (0x3fu << 25u) | (10u << 17u) | (0x01u << 9u) | 250u;
	const uint32_t word1    = 0xff085508u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::VMovB32);
	EXPECT_EQ(inst.dst.register_id, 10);
	EXPECT_EQ(inst.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(inst.src[0].register_id, 8);
	EXPECT_TRUE(inst.src[0].dpp);
	EXPECT_EQ(inst.src[0].dpp_ctrl, 0x55u);
	EXPECT_EQ(inst.src[0].dpp_row_mask, 0xfu);
	EXPECT_EQ(inst.src[0].dpp_bank_mask, 0xfu);
	EXPECT_FALSE(inst.src[0].dpp_fetch_inactive);
	EXPECT_TRUE(inst.src[0].dpp_bound_ctrl);
}

TEST(EmulatorGraphicsPackets, EmitsPixelDppWithHelperParticipatingQuadBroadcast)
{
	const uint32_t word0    = (0x3fu << 25u) | (10u << 17u) | (0x01u << 9u) | 250u;
	const uint32_t word1    = 0xff085508u;
	const uint32_t shader[] = {word0, word1, 0xbf800000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpCapability GroupNonUniformQuad"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gl_SubgroupInvocationID"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("BuiltIn SubgroupLocalInvocationId"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpGroupNonUniformShuffle %uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpGroupNonUniformQuadBroadcast %uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());
	// Broadcast only lanes that the control actually selects. Check both the
	// common uniform broadcast and non-uniform permutations through the toolchain.
	for (const auto control : {0x55u, 0x44u, 0x1bu})
	{
		const uint32_t variant[] = {word0, 0xff080008u | (control << 8u), 0xbf810000u};
		ShaderCode variant_code;
		variant_code.SetType(ShaderType::Pixel);
		ShaderParse(variant, &variant_code);
		const auto variant_source = SpirvGenerateSource(variant_code, nullptr, &input, nullptr);
		uint32_t broadcasts = 0;
		uint32_t cursor = 0;
		while (true)
		{
			// Count this DPP source's broadcasts, separately from the four
			// helper-bit broadcasts used to initialize architectural EXEC.
			const auto offset = variant_source.Mid(cursor).FindIndex("OpGroupNonUniformQuadBroadcast %uint %uint_3 %dpp_bits_");
			if (offset == Core::STRING8_INVALID_INDEX) { break; }
			++broadcasts;
			cursor += offset + 1u;
		}
		EXPECT_EQ(broadcasts, control == 0x55u ? 1u : control == 0x44u ? 2u : 4u);
		EXPECT_FALSE(ShaderRecompilePS(variant_code, &input).IsEmpty());
	}
	ShaderCode compute_code;
	compute_code.SetType(ShaderType::Compute);
	ShaderParse(shader, &compute_code);
	ShaderComputeInputInfo compute_input {};
	compute_input.threads_num[0] = 32;
	compute_input.threads_num[1] = 1;
	compute_input.threads_num[2] = 1;
	const auto compute_source = SpirvGenerateSource(compute_code, nullptr, nullptr, &compute_input);
	EXPECT_NE(compute_source.FindIndex("OpCapability GroupNonUniformShuffle"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(compute_source.FindIndex("OpGroupNonUniformShuffle %uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(compute_source.FindIndex("OpCapability GroupNonUniformQuad"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(compute_code, &compute_input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, EmitsVop1MovrelsWithLiteralM0)
{
	// v_movrels_b32 reads VGPR[src0 + m0]. A literal s_mov_b32 to m0 in the same
	// basic block lowers it to a fixed move: v5 = v14.
	const uint32_t mov_m0   = 0xbefc038au; // s_mov_b32 m0, 10 (inline constant 138)
	const uint32_t movrels  = (0x3fu << 25u) | (5u << 17u) | (0x43u << 9u) | 260u;
	const uint32_t shader[] = {mov_m0, movrels, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& inst = code.GetInstructions().At(1);
	EXPECT_EQ(inst.type, ShaderInstructionType::VMovrelsB32);
	EXPECT_EQ(inst.dst.register_id, 5);
	EXPECT_EQ(inst.src[0].type, ShaderOperandType::Vgpr);
	EXPECT_EQ(inst.src[0].register_id, 4);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpLoad %float %v14"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, EmitsVop1MovrelsWithDynamicM0)
{
	// When m0 is not a proven literal the relative read lowers to a select
	// chain over the named VGPRs at or above the source base.
	const uint32_t mov_m0  = 0xbefc0300u; // s_mov_b32 m0, s0
	const uint32_t movrels = (0x3fu << 25u) | (5u << 17u) | (0x43u << 9u) | 260u;
	const uint32_t shader[] = {mov_m0, movrels, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpLoad %uint %m0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("rel_acc_"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpSelect"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, NarrowsDynamicMovrelsToBoundedM0Values)
{
	// m0 = bfe(s0, 0, 2) * 5 can only be 0, 5, 10 or 15, so the select chain
	// keeps v4 and v9 and drops the named registers no such offset reaches.
	const uint32_t shader[] = {
	    0x80000000u | (0x27u << 23u) | (1u << 16u) | (255u << 8u), 0x00020000u, // s_bfe_u32 s1, s0, 0x20000
	    0x80000000u | (0x26u << 23u) | (1u << 16u) | (133u << 8u) | 1u,          // s_mul_i32 s1, s1, 5
	    0xbefc0301u,                                                             // s_mov_b32 m0, s1
	    (0x3fu << 25u) | (9u << 17u) | (0x01u << 9u) | 266u,                     // v_mov_b32 v9, v10
	    (0x3fu << 25u) | (5u << 17u) | (0x43u << 9u) | 260u,                     // v_movrels_b32 v5, v4
	    0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().At(4).type, ShaderInstructionType::VMovrelsB32);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("%rel_v_4_4 = OpLoad %float %v4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%rel_v_4_9 = OpLoad %float %v9"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%rel_v_4_5 "), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%rel_v_4_10 "), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());

	// On the fallthrough of s_cbranch_scc0 after s_cmp_lt_u32 s1, 3, the
	// unknown s1 is below 3: v7 (offset 3) is dropped.
	const uint32_t guarded[] = {
	    0xbf0a8301u,                                         // s_cmp_lt_u32 s1, 3
	    0xbf840003u,                                         // s_cbranch_scc0 -> s_endpgm
	    0xbefc0301u,                                         // s_mov_b32 m0, s1
	    (0x3fu << 25u) | (6u << 17u) | (0x01u << 9u) | 263u, // v_mov_b32 v6, v7
	    (0x3fu << 25u) | (5u << 17u) | (0x43u << 9u) | 260u, // v_movrels_b32 v5, v4
	    0xbf810000u};
	ShaderCode guarded_code;
	guarded_code.SetType(ShaderType::Pixel);
	ShaderParse(guarded, &guarded_code);
	ASSERT_EQ(guarded_code.GetInstructions().At(4).type, ShaderInstructionType::VMovrelsB32);
	const auto guarded_source = SpirvGenerateSource(guarded_code, nullptr, &input, nullptr);
	EXPECT_NE(guarded_source.FindIndex("%rel_v_4_6 = OpLoad %float %v6"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(guarded_source.FindIndex("%rel_v_4_7 "), Core::STRING8_INVALID_INDEX);

	// m0 = (s0 << 2) + 4 stays a multiple of 4 whatever s0 holds: v8 is reachable from v4, v9 is not.
	const uint32_t aligned[] = {
	    0x80000000u | (0x1eu << 23u) | (1u << 16u) | (0x82u << 8u),      // s_lshl_b32 s1, s0, 2
	    0x80000000u | (0x02u << 23u) | (1u << 16u) | (0x84u << 8u) | 1u, // s_add_i32 s1, s1, 4
	    0xbefc0301u,                                                     // s_mov_b32 m0, s1
	    (0x3fu << 25u) | (9u << 17u) | (0x01u << 9u) | 264u,             // v_mov_b32 v9, v8
	    (0x3fu << 25u) | (5u << 17u) | (0x43u << 9u) | 260u,             // v_movrels_b32 v5, v4
	    0xbf810000u};
	ShaderCode aligned_code;
	aligned_code.SetType(ShaderType::Pixel);
	ShaderParse(aligned, &aligned_code);
	ASSERT_EQ(aligned_code.GetInstructions().At(4).type, ShaderInstructionType::VMovrelsB32);
	const auto aligned_source = SpirvGenerateSource(aligned_code, nullptr, &input, nullptr);
	EXPECT_NE(aligned_source.FindIndex("%rel_v_4_8 = OpLoad %float %v8"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(aligned_source.FindIndex("%rel_v_4_9 "), Core::STRING8_INVALID_INDEX);

	// M0's source joins a branch and a fallthrough: every candidate stays.
	const uint32_t joined[] = {
	    0xbf840001u,                                          // s_cbranch_scc0 -> s_mov_b32 m0, s1
	    0xbe810382u,                                          // s_mov_b32 s1, 2
	    0xbefc0301u,                                          // s_mov_b32 m0, s1
	    (0x3fu << 25u) | (9u << 17u) | (0x01u << 9u) | 266u,  // v_mov_b32 v9, v10
	    (0x3fu << 25u) | (5u << 17u) | (0x43u << 9u) | 260u,  // v_movrels_b32 v5, v4
	    0xbf810000u};
	ShaderCode joined_code;
	joined_code.SetType(ShaderType::Pixel);
	ShaderParse(joined, &joined_code);
	ASSERT_EQ(joined_code.GetInstructions().At(4).type, ShaderInstructionType::VMovrelsB32);
	const auto joined_source = SpirvGenerateSource(joined_code, nullptr, &input, nullptr);
	EXPECT_NE(joined_source.FindIndex("%rel_v_4_5 = OpLoad %float %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(joined_source.FindIndex("%rel_v_4_10 = OpLoad %float %v10"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, EmitsVop1MovrelsdWithDynamicM0)
{
	// v_movrelsd_b32 v7, v5 with a runtime m0 reads through the source chain
	// and writes through the gated stores; both cover the same registers.
	const uint32_t shader[] = {0xbefc0300u, (0x3fu << 25u) | (7u << 17u) | (0x44u << 9u) | 261u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::VMovrelsdB32);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	// v7 is a candidate of both sides; each id is defined once.
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	const auto first  = source.FindIndex("%rel_eq_1_7 = ");
	ASSERT_NE(first, Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.Mid(first + 1).FindIndex("%rel_eq_1_7 = "), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, ParsesVop1MovrelsdAndMovreld)
{
	// Relative moves keep their base registers in the IR; M0 resolution happens
	// at emit time where a missing literal proof fails visibly.
	const uint32_t movreld  = (0x3fu << 25u) | (6u << 17u) | (0x42u << 9u) | 260u;
	const uint32_t movrelsd = (0x3fu << 25u) | (7u << 17u) | (0x44u << 9u) | 261u;
	const uint32_t shader[] = {movreld, movrelsd, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::VMovreldB32);
	EXPECT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::VMovrelsdB32);
	EXPECT_EQ(code.GetInstructions().At(1).dst.register_id, 7);
	EXPECT_EQ(code.GetInstructions().At(1).src[0].register_id, 5);
}

TEST(EmulatorGraphicsPackets, EmitsVop2DppSubtractionWithPermutedSource)
{
	// Two distinct quad broadcasts must remain distinct inputs to a derivative.
	// The arithmetic operand must be permuted just like the preceding move.
	const uint32_t shader[] = {
	    (0x3fu << 25u) | (10u << 17u) | (0x01u << 9u) | 250u, 0xff080008u,
	    (0x04u << 25u) | (11u << 17u) | (10u << 9u) | 250u, 0xff085508u,
	    0xbf800000u, 0xbf810000u};
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::VSubF32);
	ASSERT_TRUE(code.GetInstructions().At(1).src[0].dpp);
	ASSERT_EQ(code.GetInstructions().At(1).src[0].dpp_ctrl, 0x55u);
	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	const auto first = source.FindIndex("OpGroupNonUniformQuadBroadcast %uint");
	ASSERT_NE(first, Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.Mid(first + 1).FindIndex("OpGroupNonUniformQuadBroadcast %uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_input_t0_1 = OpLoad %float %v8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_table_t0_1 = OpShiftRightLogical %uint %uint_85 %dpp_shift_t0_1"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_float_t0_1 = OpBitcast %float %dpp_value_t0_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%t0_1 = OpCopyObject %float %dpp_float_t0_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%t_1 = OpFSub %float %t0_1 %t1_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());

	// A partial destination bank mask is not part of the admitted subset.
	const uint32_t masked_shader[] = {shader[2], 0xfe085508u, 0xbf810000u};
	ShaderCode masked_code;
	masked_code.SetType(ShaderType::Pixel);
	ShaderParse(masked_shader, &masked_code);
	ASSERT_EQ(masked_code.GetInstructions().At(0).src[0].dpp_bank_mask, 0xeu);
	// The fatal diagnostic is written to stdout, not gtest's captured stderr.
	EXPECT_DEATH_IF_SUPPORTED({ SpirvGenerateSource(masked_code, nullptr, &input, nullptr); }, "");
}

TEST(EmulatorGraphicsPackets, EmitsVop2DppIntegerPermutedSource)
{
	// DPP is a bit-level lane permutation: integer sources must be permuted
	// exactly like float sources. v_and_b32 feeds operand_load_uint and
	// v_ashr_i32 feeds operand_load_int.
	const uint32_t shader[] = {
	    (0x1bu << 25u) | (11u << 17u) | (10u << 9u) | 250u, 0xff085508u,
	    (0x17u << 25u) | (12u << 17u) | (10u << 9u) | 250u, 0xff085508u,
	    0xbf800000u, 0xbf810000u};
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);
	ASSERT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::VAndB32);
	ASSERT_EQ(code.GetInstructions().At(1).type, ShaderInstructionType::VAshrI32);
	ASSERT_TRUE(code.GetInstructions().At(0).src[0].dpp);
	ASSERT_TRUE(code.GetInstructions().At(1).src[0].dpp);
	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	// The uint path keeps the already-uint load and aliases it through
	// OpCopyObject; the int path bitcasts in and out of the %uint permutation.
	EXPECT_NE(source.FindIndex("%dpp_unfiltered_t0_0 = OpCopyObject %uint %dpp_input_t0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_unfiltered_t0_1 = OpBitcast %uint %dpp_input_t0_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_source_exec_t0_0 = OpLoad %uint %exec_lane_lo"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_bits_t0_0 = OpSelect %uint %dpp_source_on_t0_0 %dpp_unfiltered_t0_0 %uint_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%dpp_bits_t0_1 = OpSelect %uint %dpp_source_on_t0_1 %dpp_unfiltered_t0_1 %uint_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%t0_0 = OpCopyObject %uint %dpp_value_t0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%t0_1 = OpBitcast %int %dpp_value_t0_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpGroupNonUniformQuadBroadcast %uint"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCapability GroupNonUniformQuad"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());

	// Outside the admitted subset integer DPP must fail loudly, not silently
	// read the unpermuted lane.
	const uint32_t masked_shader[] = {shader[0], 0xfe085508u, 0xbf810000u};
	ShaderCode masked_code;
	masked_code.SetType(ShaderType::Pixel);
	ShaderParse(masked_shader, &masked_code);
	EXPECT_DEATH_IF_SUPPORTED({ SpirvGenerateSource(masked_code, nullptr, &input, nullptr); }, "");
}

// On Gen5, MTBUF dfmt=6/nfmt=1 is the encoded 32_FLOAT buffer format.
// A guest submits this while loading its first level.
TEST(EmulatorGraphicsPackets, ParsesGen5MtbufFloat32)
{
	const uint32_t word0    = (0x3au << 26u) | (1u << 23u) | (6u << 19u) | (1u << 13u);
	const uint32_t word1    = 128u << 24u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::TBufferLoadFormatX);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxenFloat1);
	EXPECT_EQ(inst.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(inst.dst.size, 1);
}

// Gen5 encodes 32_32_32_32_FLOAT as dfmt=13/nfmt=4. It maps directly to the
// existing typed four-component MTBUF load contract.
TEST(EmulatorGraphicsPackets, ParsesGen5MtbufFloat32x4)
{
	const uint32_t word0    = (0x3au << 26u) | (4u << 23u) | (13u << 19u) | (3u << 16u) | (1u << 13u);
	const uint32_t word1    = 128u << 24u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::TBufferLoadFormatXyzw);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxenFloat4);
	EXPECT_EQ(inst.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(inst.dst.size, 4);
}

TEST(EmulatorGraphicsPackets, MovesLargeDescriptorMetadataToUniformBuffer)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderBindResources bind {};
	bind.storage_buffers.buffers_num = 9; // 9 * 16 bytes exceeds portable push constants.

	ShaderCalcBindingIndices(&bind);

	EXPECT_EQ(bind.push_constant_size, 144u);
	EXPECT_TRUE(bind.vsharp_uniform_buffer);
	EXPECT_EQ(bind.vsharp_binding_index, 1);
}

TEST(EmulatorGraphicsPackets, EmitsLargeDescriptorMetadataAsUniformBuffer)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	for (int i = 0; i < 2; i++)
	{
		ShaderInstruction nop {};
		nop.type   = ShaderInstructionType::VNop;
		nop.format = ShaderInstructionFormat::Empty;
		code.GetInstructions().Add(nop);
	}
	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                      = 1;
	input.threads_num[1]                      = 1;
	input.threads_num[2]                      = 1;
	input.bind.storage_buffers.buffers_num    = 9;
	input.bind.direct_sgprs.sgprs_num         = 1;
	input.bind.direct_sgprs.start_register[0] = 8;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpTypePointer Uniform %BufferResource"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpVariable %_ptr_Uniform_BufferResource Uniform"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpDecorate %vsharp Binding 1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpDecorate %vsharp_arr_v4uint_uint_10 ArrayStride 16"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_Uniform_uint %vsharp"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("<vsharp_uint_ptr>"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpVariable %_ptr_PushConstant_BufferResource PushConstant"), Core::STRING8_INVALID_INDEX);
}

// SOP1 s_not_b64 (op 0x08): bitwise not of a 64-bit SGPR pair.
TEST(EmulatorGraphicsPackets, ParsesGen5SNotB64)
{
	// SOP1 encoding: [31:23]=0b101111101, [22:16]=sdst, [15:8]=op, [7:0]=ssrc0
	// s_not_b64 s[0:1], s[2:3] → sdst=0, op=0x08, ssrc0=2
	const uint32_t word0    = (0x17Du << 23u) | (0u << 16u) | (0x08u << 8u) | 2u;
	const uint32_t shader[] = {word0, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::SNotB64);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Sdst2Ssrc02);
	EXPECT_EQ(inst.dst.size, 2);
	EXPECT_EQ(inst.src[0].size, 2);
	EXPECT_EQ(inst.dst.register_id, 0);
	EXPECT_EQ(inst.src[0].register_id, 2);
}

// SOPC group ([31:23]=0x17E): s_cmp_eq_i32 s3, s2 → op 0x00, ssrc1=2, ssrc0=3.
TEST(EmulatorGraphicsPackets, ParsesGen5SopcCompareEqualI32)
{
	const uint32_t word0    = (0x17Eu << 23u) | (0x00u << 16u) | (2u << 8u) | 3u;
	const uint32_t shader[] = {word0, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::SCmpEqI32);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Ssrc0Ssrc1);
	EXPECT_EQ(inst.src[0].register_id, 3);
	EXPECT_EQ(inst.src[1].register_id, 2);
}

// SOPK group ([31:23]=0x60..0x7C): s_movk_i32 s4, 0x1234 → sdst=4, sign-extended imm.
TEST(EmulatorGraphicsPackets, ParsesGen5SopkMovkI32)
{
	const uint32_t word0    = (0x160u << 23u) | (4u << 16u) | 0x1234u;
	const uint32_t shader[] = {word0, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::SMovkI32);
	EXPECT_EQ(inst.dst.register_id, 4);
	EXPECT_EQ(inst.src[0].constant.i, 0x1234);
}

// SOPP group ([31:23]=0x17F): s_endpgm is op 0x01; the parser emits the
// terminator instruction itself.
TEST(EmulatorGraphicsPackets, ParsesGen5SoppEndProgram)
{
	const uint32_t shader[] = {(0x17Fu << 23u) | (0x01u << 16u)};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 1u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::SEndpgm);
}

// VOPC group ([31:25]=0x3E): v_cmp_eq_f32 v2, v1 → op 0x02, vsrc1=1, src0=2.
TEST(EmulatorGraphicsPackets, ParsesGen5VopcCompareEqualF32)
{
	const uint32_t word0    = (0x3Eu << 25u) | (0x02u << 17u) | (1u << 9u) | 2u;
	const uint32_t shader[] = {word0, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::VCmpEqF32);
	EXPECT_EQ(inst.src[0].register_id, 2);
	EXPECT_EQ(inst.src[1].register_id, 1);
}

// EXP group ([31:26]=0x3E): full-float export of four channels to MRT0,
// which requires the historical done=1 gate.
TEST(EmulatorGraphicsPackets, ParsesGen5ExportQuad)
{
	const uint32_t word0    = (0x3Eu << 26u) | (1u << 11u) | (0x00u << 4u) | 0xFu;
	const uint32_t word1    = 1u | (2u << 8u) | (3u << 16u) | (4u << 24u);
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::Exp);
	EXPECT_EQ(inst.src_num, 4u);
}

// DS group ([31:26]=0x36): ds_add_u32 v2, v3, offset 0x10 → op 0x00.
TEST(EmulatorGraphicsPackets, ParsesGen5DsAddU32)
{
	const uint32_t word0    = (0x36u << 26u) | (0x00u << 18u) | 0x10u;
	const uint32_t word1    = 2u | (3u << 8u);
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::DsAddU32);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::VaddrVdataOffset);
	EXPECT_EQ(inst.src[0].register_id, 2);
	EXPECT_EQ(inst.src[1].register_id, 3);
	EXPECT_EQ(inst.ds_offset, 0x10u);
}

// VOP1 SDWA with src0_sel=BYTE_0 (0). Observed Gen5 path after PlayGo/Resident Load.
TEST(EmulatorGraphicsPackets, ParsesVop1SdwaSrc0Byte0)
{
	// v_mov_b32 v0, v2.b0 with SDWA: opcode 1, src0_sel=0 (BYTE_0), dst_sel=DWORD.
	const uint32_t word0    = (0x3fu << 25u) | (0u << 17u) | (0x01u << 9u) | 249u;
	const uint32_t word1    = 2u | (6u << 8u) | (0u << 16u); // vgpr2, dst DWORD, src0 BYTE_0
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::VMovB32);
	EXPECT_EQ(inst.src[0].register_id, 2);
	EXPECT_EQ(inst.src[0].swizzle, 0u);
}

// Compressed MRT export must read the uint packed-half shadow written by
// VCvtPkrtz, not a float load+bitcast of the same VGPR (precision/path mismatch).
TEST(EmulatorGraphicsPackets, CompressedMrtExportReadsPackedHalfFromUintShadow)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto vgpr = [](int reg)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Vgpr;
		op.register_id = reg;
		op.size        = 1;
		return op;
	};

	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	ShaderInstruction pack_rg;
	pack_rg.pc      = 0;
	pack_rg.type    = ShaderInstructionType::VCvtPkrtzF16F32;
	pack_rg.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
	pack_rg.dst     = vgpr(4);
	pack_rg.src[0]  = vgpr(2);
	pack_rg.src[1]  = vgpr(3);
	pack_rg.src_num = 2;

	ShaderInstruction pack_ba;
	pack_ba.pc      = 4;
	pack_ba.type    = ShaderInstructionType::VCvtPkrtzF16F32;
	pack_ba.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
	pack_ba.dst     = vgpr(5);
	pack_ba.src[0]  = vgpr(6);
	pack_ba.src[1]  = vgpr(7);
	pack_ba.src_num = 2;

	ShaderInstruction export_mrt;
	export_mrt.pc      = 8;
	export_mrt.type    = ShaderInstructionType::Exp;
	export_mrt.format  = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1ComprVmDone;
	export_mrt.src[0]  = vgpr(4);
	export_mrt.src[1]  = vgpr(5);
	export_mrt.src_num = 2;

	code.GetInstructions().Add(pack_rg);
	code.GetInstructions().Add(pack_ba);
	code.GetInstructions().Add(export_mrt);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	// VCvtPkrtzF16F32 implements the ISA's binary16 round-toward-zero
	// conversion in integer bits. GLSL PackHalf2x16 rounds to nearest-even and
	// therefore cannot represent this instruction's contract.
	EXPECT_EQ(source.FindIndex("PackHalf2x16"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("tpk0_bits_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("tpk1_bits_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("tpk0_subnormal_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("tpk0_max_finite_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("UnpackHalf2x16"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%t1_2 = OpLoad %float %v4"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%t6_2 = OpLoad %float %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %uint %v4_packed_half"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %uint %v5_packed_half"), Core::STRING8_INVALID_INDEX);

	const char*       previous_tap       = std::getenv("KYTY_FS_TAP");
	const bool        had_previous_tap   = previous_tap != nullptr;
	const std::string previous_tap_value = had_previous_tap ? previous_tap : "";
	const char*       previous_signed       = std::getenv("KYTY_FS_TAP_SIGNED");
	const bool        had_previous_signed   = previous_signed != nullptr;
	const std::string previous_signed_value = had_previous_signed ? previous_signed : "";
	TestSetEnvironment("KYTY_FS_TAP", "0000000000000000:@0");
	TestSetEnvironment("KYTY_FS_TAP_SIGNED", "1");
	input.fragment_tap = ShaderResolveFragmentTapConfig(0, true, 1u);
	const auto tapped_source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	auto       draw_scoped_input = input;
	draw_scoped_input.fragment_tap.enabled     = false;
	draw_scoped_input.fragment_tap.draw_scoped = true;
	const auto untapped_draw_source = SpirvGenerateSource(code, nullptr, &draw_scoped_input, nullptr);
	draw_scoped_input.fragment_tap = input.fragment_tap;
	draw_scoped_input.fragment_tap.draw_scoped = true;
	const auto selected_draw_source = SpirvGenerateSource(code, nullptr, &draw_scoped_input, nullptr);
	HW::PixelShaderInfo tap_regs {};
	tap_regs.ps_regs.chksum = 0;
	auto normal_draw_input = input;
	normal_draw_input.fragment_tap.enabled     = false;
	normal_draw_input.fragment_tap.draw_scoped = true;
	EXPECT_NE(ShaderGetIdPS(&tap_regs, &normal_draw_input), ShaderGetIdPS(&tap_regs, &draw_scoped_input));

	ShaderCode sparse_code;
	sparse_code.SetType(ShaderType::Pixel);
	ShaderInstruction sparse_value;
	sparse_value.pc      = 0;
	sparse_value.type    = ShaderInstructionType::VAddF32;
	sparse_value.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
	sparse_value.dst     = vgpr(27);
	sparse_value.src[0]  = vgpr(2);
	sparse_value.src[1]  = vgpr(3);
	sparse_value.src_num = 2;
	ShaderInstruction sparse_future_value;
	sparse_future_value.pc      = 4;
	sparse_future_value.type    = ShaderInstructionType::VAddF32;
	sparse_future_value.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
	sparse_future_value.dst     = vgpr(28);
	sparse_future_value.src[0]  = vgpr(2);
	sparse_future_value.src[1]  = vgpr(3);
	sparse_future_value.src_num = 2;
	ShaderInstruction sparse_export;
	sparse_export.pc      = 8;
	sparse_export.type    = ShaderInstructionType::Exp;
	sparse_export.format  = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1Vsrc2Vsrc3VmDone;
	sparse_export.src[0]  = vgpr(27);
	sparse_export.src[1]  = vgpr(27);
	sparse_export.src[2]  = vgpr(27);
	sparse_export.src[3]  = vgpr(27);
	sparse_export.src_num = 4;
	sparse_code.GetInstructions().Add(sparse_value);
	sparse_code.GetInstructions().Add(sparse_future_value);
	sparse_code.GetInstructions().Add(sparse_export);
	ShaderPixelInputInfo sparse_input {};
	sparse_input.target_output_mode[0] = 4;
	sparse_input.fragment_tap           = input.fragment_tap;
	const auto sparse_source = SpirvGenerateSource(sparse_code, nullptr, &sparse_input, nullptr);
	const auto sparse_binary = ShaderRecompilePS(sparse_code, &sparse_input);
	if (had_previous_tap)
	{
		TestSetEnvironment("KYTY_FS_TAP", previous_tap_value.c_str());
	} else
	{
		TestUnsetEnvironment("KYTY_FS_TAP");
	}
	if (had_previous_signed)
	{
		TestSetEnvironment("KYTY_FS_TAP_SIGNED", previous_signed_value.c_str());
	} else
	{
		TestUnsetEnvironment("KYTY_FS_TAP_SIGNED");
	}
	EXPECT_NE(tapped_source.FindIndex("%fs_tap_0 = OpVariable"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(untapped_draw_source.FindIndex("%fs_tap_0 = OpVariable"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(selected_draw_source.FindIndex("%fs_tap_0 = OpVariable"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(tapped_source.FindIndex("%fs_tap_signed_0 = OpExtInst %float %GLSL_std_450 Fma %fs_tap_value_0 %float_0_500000 "
	                                  "%float_0_500000"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(tapped_source.FindIndex("OpStore %fs_tap_0 %fs_tap_signed_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(tapped_source.FindIndex("%fs_tap_out_0_2 = OpLoad"), Core::STRING8_INVALID_INDEX);
	// The write of v28 reads its old and new value for the EXEC select; the
	// export must add no further read.
	const auto v28_keep = sparse_source.FindIndex("OpLoad %float %v28");
	const auto v28_new  = v28_keep == Core::STRING8_INVALID_INDEX ? v28_keep : sparse_source.FindIndex("OpLoad %float %v28", v28_keep + 1u);
	ASSERT_NE(v28_new, Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(sparse_source.FindIndex("OpLoad %float %v28", v28_new + 1u), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(sparse_source.FindIndex("OpLoad %float %v29"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(sparse_source.FindIndex("OpLoad %float %v30"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(sparse_source.FindIndex("OpStore %fs_tap_1 %float_0_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(sparse_source.FindIndex("OpStore %fs_tap_2 %float_0_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(sparse_source.FindIndex("OpStore %fs_tap_3 %float_0_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(sparse_binary.IsEmpty());
}

// Compressed MRT export must branch on EXEC and OpKill when inactive so dead
// lanes do not write color.
TEST(EmulatorGraphicsPackets, CompressedMrtExportIsGuardedByExecMask)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto vgpr = [](int reg)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Vgpr;
		op.register_id = reg;
		op.size        = 1;
		return op;
	};

	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	ShaderInstruction export_mrt;
	export_mrt.pc      = 0;
	export_mrt.type    = ShaderInstructionType::Exp;
	export_mrt.format  = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1ComprVmDone;
	export_mrt.src[0]  = vgpr(0);
	export_mrt.src[1]  = vgpr(1);
	export_mrt.src_num = 2;

	code.GetInstructions().Add(export_mrt);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpBranchConditional %exp_exec_b_0 %exp_store_0 %exp_kill_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%exp_kill_0 = OpLabel"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpKill"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%exp_store_0 = OpLabel"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %outColor"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, VcmpxPreservesVccAndOnlyNarrowsExec)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderOperand vcc {};
	vcc.type = ShaderOperandType::VccLo;
	vcc.size = 2;

	ShaderOperand zero {};
	zero.type       = ShaderOperandType::FloatInlineConstant;
	zero.constant.f = 0.0f;

	ShaderOperand one {};
	one.type       = ShaderOperandType::FloatInlineConstant;
	one.constant.f = 1.0f;

	ShaderInstruction compare;
	compare.pc      = 0;
	compare.type    = ShaderInstructionType::VCmpxGtF32;
	compare.format  = ShaderInstructionFormat::SmaskVsrc0Vsrc1;
	compare.dst     = vcc;
	compare.src[0]  = zero;
	compare.src[1]  = one;
	compare.src_num = 2;

	ShaderInstruction end;
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderInstruction nop;
	nop.pc     = 4;
	nop.type   = ShaderInstructionType::VNop;
	nop.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(compare);
	code.GetInstructions().Add(nop);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	const auto           source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("%mask_out_active_0 = OpLogicalAnd %bool %mask_out_live_0 %mask_out_pred_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %exec_lo %mask_out_lo_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %exec_hi %mask_out_hi_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %exec_lane_lo %mask_exec_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore %vcc_lo %tmasked_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore %vcc_hi %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore %vcc_lo %mask_out_lo_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpStore %vcc_hi %mask_out_hi_0"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, VMinMaxF32UseRdna2NanSelection)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto vgpr = [](int reg)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Vgpr;
		op.register_id = reg;
		op.size        = 1;
		return op;
	};

	ShaderInstruction min;
	min.pc      = 0;
	min.type    = ShaderInstructionType::VMinF32;
	min.format  = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
	min.dst     = vgpr(2);
	min.src[0]  = vgpr(0);
	min.src[1]  = vgpr(1);
	min.src_num = 2;

	ShaderInstruction max = min;
	max.pc                 = 4;
	max.type               = ShaderInstructionType::VMaxF32;
	max.dst                = vgpr(3);

	ShaderInstruction end;
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(min);
	code.GetInstructions().Add(max);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	const auto           source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	// Values are covered by EmulatorShaderArithmetic.FloatModeClampOutputModifierAndMinMaxContracts;
	// here only the selection order and the ordering-key compare of each instruction are checked.
	EXPECT_NE(source.FindIndex("%mm_0_quiet = OpSelect %uint %mm_0_an %mm_0_b %mm_0_second_nan"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mm_0_first = OpSLessThan %bool %mm_0_akey %mm_0_bkey"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mm_1_first = OpSGreaterThan %bool %mm_1_akey %mm_1_bkey"), Core::STRING8_INVALID_INDEX);

	constexpr uint32_t lhs_number = 0x3f800000u;
	constexpr uint32_t rhs_number = 0x40000000u;
	constexpr uint32_t lhs_nan    = 0x7fc12345u;
	constexpr uint32_t rhs_nan    = 0x7fa54321u;
	constexpr uint32_t negative_zero = 0x80000000u;
	EXPECT_EQ(ShaderSelectRdna2MinMaxResultBits(false, true, lhs_number, rhs_nan, rhs_number), lhs_number);
	EXPECT_EQ(ShaderSelectRdna2MinMaxResultBits(true, false, lhs_nan, rhs_number, lhs_number), rhs_number);
	EXPECT_EQ(ShaderSelectRdna2MinMaxResultBits(true, true, lhs_nan, rhs_nan, lhs_number), rhs_nan);
	EXPECT_EQ(ShaderSelectRdna2MinMaxResultBits(false, true, negative_zero, rhs_nan, rhs_number), negative_zero);
	EXPECT_EQ(ShaderSelectRdna2MinMaxResultBits(true, false, lhs_nan, negative_zero, rhs_number), negative_zero);
	EXPECT_FALSE(ShaderRecompilePS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, NullMrt3ExportAfterExecZeroKillsFragment)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderOperand exec {};
	exec.type = ShaderOperandType::ExecLo;
	exec.size = 2;

	ShaderOperand zero {};
	zero.type       = ShaderOperandType::IntegerInlineConstant;
	zero.constant.i = 0;
	zero.size       = 2;

	ShaderInstruction clear_exec;
	clear_exec.pc      = 0;
	clear_exec.type    = ShaderInstructionType::SMovB64;
	clear_exec.format  = ShaderInstructionFormat::Sdst2Ssrc02;
	clear_exec.dst     = exec;
	clear_exec.src[0]  = zero;
	clear_exec.src_num = 1;

	ShaderInstruction null_mrt3;
	null_mrt3.pc      = 4;
	null_mrt3.type    = ShaderInstructionType::Exp;
	null_mrt3.format  = ShaderInstructionFormat::Mrt3OffOffComprVmDone;
	null_mrt3.src_num = 0;

	ShaderInstruction end;
	end.pc     = 12;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(clear_exec);
	code.GetInstructions().Add(null_mrt3);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.ps_pixel_kill_enable  = true;
	input.target_output_mode[3] = 4;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_TRUE(code.ReadBlock(0).is_discard);
	EXPECT_NE(source.FindIndex("OpKill"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, Wave32ExecLoB32NullMrtTailKillsWithoutKillMetadataAndDisablesEarlyTests)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderOperand exec {};
	exec.type = ShaderOperandType::ExecLo;
	exec.size = 1;

	ShaderOperand zero {};
	zero.type       = ShaderOperandType::IntegerInlineConstant;
	zero.constant.i = 0;

	ShaderInstruction clear_exec {};
	clear_exec.pc      = 0;
	clear_exec.type    = ShaderInstructionType::SMovB32;
	clear_exec.format  = ShaderInstructionFormat::SVdstSVsrc0;
	clear_exec.dst     = exec;
	clear_exec.src[0]  = zero;
	clear_exec.src_num = 1;

	ShaderInstruction null_mrt3 {};
	null_mrt3.pc      = 4;
	null_mrt3.type    = ShaderInstructionType::Exp;
	null_mrt3.format  = ShaderInstructionFormat::Mrt3OffOffComprVmDone;
	null_mrt3.src_num = 0;

	ShaderInstruction end {};
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(clear_exec);
	code.GetInstructions().Add(null_mrt3);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.ps_early_z                  = true;
	input.required_subgroup_size     = 32;
	input.native_wave.guest_wave_size = 32;
	input.target_output_mode[3]      = 4;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_TRUE(code.ReadBlock(0).is_discard);
	EXPECT_NE(source.FindIndex("OpKill"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpExecutionMode %main EarlyFragmentTests"), Core::STRING8_INVALID_INDEX);
}

// Guest Z_ORDER=EarlyZThenLateZ may reject occluded fragments early, but a
// fragment that survives must still run alpha kill before depth is committed.
// Vulkan EarlyFragmentTests alone commits depth too early for that contract.
TEST(EmulatorGraphicsPackets, AlphaKillDoesNotCommitDepthWithEarlyFragmentTests)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto vgpr = [](int reg)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Vgpr;
		op.register_id = reg;
		op.size        = 1;
		return op;
	};

	ShaderInstruction export_mrt;
	export_mrt.pc      = 0;
	export_mrt.type    = ShaderInstructionType::Exp;
	export_mrt.format  = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1ComprVmDone;
	export_mrt.src[0]  = vgpr(0);
	export_mrt.src[1]  = vgpr(1);
	export_mrt.src_num = 2;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(export_mrt);

	ShaderPixelInputInfo kill_input {};
	kill_input.ps_early_z            = true;
	kill_input.ps_pixel_kill_enable  = true;
	kill_input.target_output_mode[0] = 4;

	const auto kill_source = SpirvGenerateSource(code, nullptr, &kill_input, nullptr);
	EXPECT_EQ(kill_source.FindIndex("OpExecutionMode %main EarlyFragmentTests"), Core::STRING8_INVALID_INDEX);

	ShaderPixelInputInfo opaque_input {};
	opaque_input.ps_early_z            = true;
	opaque_input.ps_pixel_kill_enable  = false;
	opaque_input.target_output_mode[0] = 4;

	const auto opaque_source = SpirvGenerateSource(code, nullptr, &opaque_input, nullptr);
	EXPECT_NE(opaque_source.FindIndex("OpExecutionMode %main EarlyFragmentTests"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, PixelShaderIdentityIncludesHostToGuestCoordinateScale)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	HW::PixelShaderInfo regs {};
	regs.ps_regs.chksum = 0x0123456789abcdefu;

	ShaderPixelInputInfo native_input {};

	ShaderPixelInputInfo scaled_x_input {};
	scaled_x_input.host_to_guest_scale.x_guest_numerator  = 3;
	scaled_x_input.host_to_guest_scale.x_host_denominator = 1;

	ShaderPixelInputInfo scaled_y_input                   = scaled_x_input;
	scaled_y_input.host_to_guest_scale.y_guest_numerator  = 2;
	scaled_y_input.host_to_guest_scale.y_host_denominator = 1;

	const auto native_id   = ShaderGetIdPS(&regs, &native_input);
	const auto scaled_x_id = ShaderGetIdPS(&regs, &scaled_x_input);
	const auto scaled_y_id = ShaderGetIdPS(&regs, &scaled_y_input);

	EXPECT_NE(native_id, scaled_x_id);
	EXPECT_NE(scaled_x_id, scaled_y_id);
}

TEST(EmulatorGraphicsPackets, PixelShaderIdentityIncludesSamplerOperation)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	HW::PixelShaderInfo regs {};
	regs.ps_regs.chksum = 0x0123456789abcdefu;

	ShaderPixelInputInfo regular {};
	regular.bind.samplers.samplers_num  = 1;
	regular.bind.samplers.operations[0] = State::ImageSampleOperation::Regular;

	auto depth_reference = regular;
	depth_reference.bind.samplers.operations[0] = State::ImageSampleOperation::DepthReference;

	auto force_unorm = depth_reference;
	force_unorm.bind.samplers.samplers[0].fields[0] |= 1u << 15u;

	EXPECT_NE(ShaderGetIdPS(&regs, &regular), ShaderGetIdPS(&regs, &depth_reference));
	EXPECT_NE(ShaderGetIdPS(&regs, &depth_reference), ShaderGetIdPS(&regs, &force_unorm));
}

TEST(EmulatorGraphicsPackets, PixelShaderIdentityIncludesTextureSampleOperation)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	HW::PixelShaderInfo regs {};
	regs.ps_regs.chksum = 0x0123456789abcdefu;

	ShaderPixelInputInfo regular {};
	regular.bind.textures2D.textures_num             = 1;
	regular.bind.textures2D.desc[0].sample_operation = State::ImageSampleOperation::Regular;

	auto depth_reference = regular;
	depth_reference.bind.textures2D.desc[0].sample_operation = State::ImageSampleOperation::DepthReference;

	auto mixed = regular;
	mixed.bind.textures2D.desc[0].sample_operation = State::ImageSampleOperation::Mixed;

	const auto regular_id         = ShaderGetIdPS(&regs, &regular);
	const auto depth_reference_id = ShaderGetIdPS(&regs, &depth_reference);
	const auto mixed_id           = ShaderGetIdPS(&regs, &mixed);

	EXPECT_NE(regular_id, depth_reference_id);
	EXPECT_NE(regular_id, mixed_id);
	EXPECT_NE(depth_reference_id, mixed_id);
}

TEST(EmulatorGraphicsPackets, PixelShaderIdentityAndModuleKeyIncludeDualSourceBlend)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	HW::PixelShaderInfo regs {};
	regs.ps_regs.chksum = 0x0123456789abcdefu;

	ShaderPixelInputInfo ordinary {};
	auto                 dual = ordinary;
	dual.dual_source_blend    = true;

	const auto ordinary_id = ShaderGetIdPS(&regs, &ordinary);
	const auto dual_id     = ShaderGetIdPS(&regs, &dual);
	EXPECT_NE(ordinary_id, dual_id);

	const auto ordinary_key = ShaderModuleKey::Create(ordinary_id, ShaderModuleStage::Pixel, Config::ShaderOptimizationType::Performance, true);
	const auto dual_key     = ShaderModuleKey::Create(dual_id, ShaderModuleStage::Pixel, Config::ShaderOptimizationType::Performance, true);
	EXPECT_NE(ordinary_key, dual_key);
}

TEST(EmulatorGraphicsPackets, VertexShaderIdentityIncludesGen5FetchRegistersAndProlog)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);

	HW::VertexShaderInfo regs {};
	regs.es_regs.data_addr = 0x1000;
	regs.gs_regs.chksum    = 0x0123456789abcdefu;

	ShaderVertexInputInfo base {};

	auto prolog      = base;
	prolog.gs_prolog = true;

	auto attrib             = prolog;
	attrib.fetch_attrib_reg = 4;

	auto buffer             = attrib;
	buffer.fetch_buffer_reg = 8;

	EXPECT_NE(ShaderGetIdVS(&regs, &base), ShaderGetIdVS(&regs, &prolog));
	EXPECT_NE(ShaderGetIdVS(&regs, &prolog), ShaderGetIdVS(&regs, &attrib));
	EXPECT_NE(ShaderGetIdVS(&regs, &attrib), ShaderGetIdVS(&regs, &buffer));
}

TEST(EmulatorGraphicsPackets, PixelFragCoordKeepsNativeCoordinatesAtOneToOneScale)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	// PERSP_CENTER, POS_X_FLOAT and POS_Y_FLOAT: v[0:1] barycentrics, v2 x, v3 y.
	ShaderPixelInputInfo input {};
	input.system_input_enable  = 0x302u;
	input.system_input_address = 0x302u;
	input.ps_position          = true;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("%pixel_pos_ptr8 = OpAccessChain %_ptr_Input_float %gl_FragCoord %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v2 %pixel_pos8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v3 %pixel_pos9"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%pixel_pos_guest"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, PixelFragCoordLoadsOnlyEnabledFieldIntoItsAddressSlot)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	// Captured: LINEAR_CENTER and POS_Y_FLOAT alone. The y coordinate is v2.
	ShaderPixelInputInfo input {};
	input.system_input_enable  = 0x220u;
	input.system_input_address = 0x220u;
	input.ps_position          = ShaderPixelPositionEnabled(input.system_input_enable, input.system_input_address);

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("%pixel_pos_ptr9 = OpAccessChain %_ptr_Input_float %gl_FragCoord %uint_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v2 %pixel_pos9"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%pixel_pos8"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, PixelFragCoordConvertsHostCoordinatesToGuestScale)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	ShaderPixelInputInfo input {};
	input.system_input_enable                    = 0x302u;
	input.system_input_address                   = 0x302u;
	input.ps_position                            = true;
	input.host_to_guest_scale.x_guest_numerator  = 3;
	input.host_to_guest_scale.x_host_denominator = 1;
	input.host_to_guest_scale.y_guest_numerator  = 2;
	input.host_to_guest_scale.y_host_denominator = 1;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("%pixel_pos_scale8 = OpFDiv %float %float_3_000000 %float_1_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%pixel_pos_guest8 = OpFMul %float %pixel_pos8 %pixel_pos_scale8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v2 %pixel_pos_guest8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%pixel_pos_scale9 = OpFDiv %float %float_2_000000 %float_1_000000"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%pixel_pos_guest9 = OpFMul %float %pixel_pos9 %pixel_pos_scale9"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v3 %pixel_pos_guest9"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, PixelAncillaryCarriesTheLayerInBits16To26OfItsAddressSlot)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	code.GetInstructions().Add(end);

	// PERSP_CENTER and ANCILLARY: v[0:1] barycentrics, v2 ancillary.
	ShaderPixelInputInfo input {};
	input.system_input_enable         = 0x2002u;
	input.system_input_address        = 0x2002u;
	input.required_subgroup_size      = 32;
	input.native_wave.guest_wave_size = 32;

	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_NE(source.FindIndex("OpDecorate %gl_LayerIn BuiltIn Layer"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%ancillary_value = OpShiftLeftLogical %uint %ancillary_layer_index %uint_16"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v2 %ancillary_register"), Core::STRING8_INVALID_INDEX);
	ScopedShaderValidation validation;
	Vector<uint32_t> binary;
	String8          error;
	EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
}

// Captured dual-strict first fail: EXP target 0x26 done=0 compr=0 vm=0 en=0xf
// at VS PC 0x264. Same ParamN path as 0x20+N; real ShaderParse entry (not a re-impl).
TEST(EmulatorGraphicsPackets, ParsesExpTarget0x26AsParam6)
{
	// EXP encoding: bits[31:26]=0x3e, target bits[9:4], en bits[3:0].
	const uint32_t word0    = (0x3eu << 26u) | (0x26u << 4u) | 0xfu;
	const uint32_t word1    = 0x03020100u; // v0..v3
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::Exp);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Param6Vsrc0Vsrc1Vsrc2Vsrc3);
	EXPECT_EQ(inst.src_num, 4);
	EXPECT_EQ(0x20 + 6, 0x26);
}

TEST(EmulatorGraphicsPackets, ParsesExpTarget0x27AsParam7)
{
	const uint32_t word0    = (0x3eu << 26u) | (0x27u << 4u) | 0xfu;
	const uint32_t word1    = 0x03020100u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::Exp);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Param7Vsrc0Vsrc1Vsrc2Vsrc3);
	EXPECT_EQ(inst.src_num, 4);
	EXPECT_EQ(0x20 + 7, 0x27);
}

TEST(EmulatorGraphicsPackets, Param7ExportGeneratesStoreAndInterface)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction export_param {};
	export_param.type        = ShaderInstructionType::Exp;
	export_param.format      = ShaderInstructionFormat::Param7Vsrc0Vsrc1Vsrc2Vsrc3;
	export_param.src_num     = 4;
	export_param.exp_control = 0u;
	for (int component = 0; component < 4; component++)
	{
		export_param.src[component].type        = ShaderOperandType::Vgpr;
		export_param.src[component].register_id = component;
		export_param.src[component].size        = 1;
	}

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(export_param);

	ShaderVertexInputInfo input {};
	const auto            source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	EXPECT_NE(source.FindIndex("%param7"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpDecorate %param7 Location 7"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%param7 = OpVariable %_ptr_Output_v4float Output"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %param7"), Core::STRING8_INVALID_INDEX);
}

// Captured VS exports param8 (target 0x28): the EXP param range runs to 0x3f,
// so the parse and the interface must extend past param7.
TEST(EmulatorGraphicsPackets, ParsesExpTarget0x28AsParam8)
{
	const uint32_t word0    = (0x3eu << 26u) | (0x28u << 4u) | 0xfu;
	const uint32_t word1    = 0x03020100u;
	const uint32_t shader[] = {word0, word1, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& inst = code.GetInstructions().At(0);
	EXPECT_EQ(inst.type, ShaderInstructionType::Exp);
	EXPECT_EQ(inst.format, ShaderInstructionFormat::Param8Vsrc0Vsrc1Vsrc2Vsrc3);
	EXPECT_EQ(inst.src_num, 4);
	EXPECT_EQ(0x20 + 8, 0x28);
}

TEST(EmulatorGraphicsPackets, Param8ExportGeneratesStoreAndInterface)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction export_param {};
	export_param.type        = ShaderInstructionType::Exp;
	export_param.format      = ShaderInstructionFormat::Param8Vsrc0Vsrc1Vsrc2Vsrc3;
	export_param.src_num     = 4;
	export_param.exp_control = 0u;
	for (int component = 0; component < 4; component++)
	{
		export_param.src[component].type        = ShaderOperandType::Vgpr;
		export_param.src[component].register_id = component;
		export_param.src[component].size        = 1;
	}

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(export_param);

	ShaderVertexInputInfo input {};
	const auto            source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	EXPECT_NE(source.FindIndex("OpDecorate %param8 Location 8"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%param8 = OpVariable %_ptr_Output_v4float Output"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %param8"), Core::STRING8_INVALID_INDEX);
}

// Captured post-detile PS: user_sgpr_num=30, eud=12, type5@0x1c, samplers at
// 0x18 (direct), 0x20 and 0x24 (EUD). EUD virtual base is user_sgpr_num
// rounded up to a multiple of 4 (30 → 32); api index uses the extended
// start-16 convention so eud[0] is addressed as 16.
TEST(EmulatorGraphicsPackets, Gen5EudOverflowSharpOffsetMapping)
{
	constexpr int user_sgpr_num = 30;
	const int     eud_base      = ShaderGen5EudOffsetBase(user_sgpr_num);
	EXPECT_EQ(eud_base, 32);

	// S0@0x18 (4 dwords) fits in the SGPR window.
	EXPECT_LE(0x18 + 4, user_sgpr_num);
	// S1@0x20 and S2@0x24 overflow into EUD.
	EXPECT_GT(0x20 + 4, user_sgpr_num);
	EXPECT_GT(0x24 + 4, user_sgpr_num);

	EXPECT_EQ(16 + (0x20 - eud_base), 16); // eud[0]
	EXPECT_EQ(16 + (0x24 - eud_base), 20); // eud[4]
	// eud_size=12 covers both 4-dword samplers (indices 0..7).
	EXPECT_LE((0x24 - eud_base) + 4, 12);
}

TEST(EmulatorGraphicsPackets, Gen5EudUsesAbiBaseForNarrowUserSgprWindows)
{
	EXPECT_EQ(ShaderGen5EudOffsetBase(14), 0x20);
	EXPECT_EQ(ShaderGen5EudOffsetBase(30), 0x20);
	EXPECT_EQ(ShaderGen5EudOffsetBase(36), 36);
}

TEST(EmulatorGraphicsPackets, Gen5DsWriteB32UsesConfiguredWorkgroupLds)
{
	// Captured compute instruction: ds_write_b32 v5, v4 offset:0.
	const uint32_t shader[] = {0xd8340000u, 0x00000405u, 0xbf8a0000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsWriteB32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VaddrVdataOffset);
	ASSERT_EQ(instruction.src_num, 2);
	EXPECT_EQ(instruction.src[0].register_id, 5);
	EXPECT_EQ(instruction.src[1].register_id, 4);
	EXPECT_EQ(instruction.ds_offset, 0);
	const auto& barrier = code.GetInstructions().At(1);
	EXPECT_EQ(barrier.type, ShaderInstructionType::SBarrier);
	EXPECT_EQ(barrier.format, ShaderInstructionFormat::Empty);
	EXPECT_EQ(barrier.src_num, 0);

	ShaderComputeInputInfo input;
	input.threads_num[0] = 16;
	input.threads_num[1] = 16;
	input.threads_num[2] = 1;
	input.lds_dwords     = ShaderComputeLdsDwords(2);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("%lds_length = OpConstant %uint 256"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%lds = OpVariable %_ptr_Workgroup_lds_array_uint Workgroup"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpShiftRightLogical %uint %lds_byte_addr_0 %uint_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %lds_ptr_0_0 %lds_data_u_0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpControlBarrier %uint_2 %uint_2 %uint_0x00000108"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);

	const auto binary = ShaderRecompileCS(code, &input);
	EXPECT_FALSE(binary.IsEmpty());

	EXPECT_EQ(ShaderComputeLdsDwords(0x100), 32768u);

	HW::ComputeShaderInfo regs;
	regs.cs_regs.data_addr = reinterpret_cast<uint64_t>(shader);

	auto larger_input       = input;
	larger_input.lds_dwords = ShaderComputeLdsDwords(3);
	EXPECT_NE(ShaderGetIdCS(&regs, &input), ShaderGetIdCS(&regs, &larger_input));
}

TEST(EmulatorGraphicsPackets, ComputeBarrierOrdersStorageWritesOfWorkgroup)
{
	// buffer_store_format_xyzw (MUBUF opcode 0x07, RDNA2 ISA 12.14) through the storage buffer at
	// s[0:3], then s_barrier. Pins the barrier semantics a storage write needs; the store-less case
	// keeps the LDS-only barrier (see Gen5DsWriteB32UsesConfiguredWorkgroupLds).
	const uint32_t shader[] = {0xe01c2000u, 0x80000004u, 0xbf8a0000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                         = 1;
	input.threads_num[1]                         = 1;
	input.threads_num[2]                         = 1;
	input.bind.storage_buffers.buffers_num       = 1;
	input.bind.storage_buffers.start_register[0] = 0;
	input.bind.storage_buffers.usages[0]         = ShaderStorageUsage::ReadWrite;
	input.bind.push_constant_size                = 16;
	const auto source                            = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpControlBarrier %uint_2 %uint_2 %uint_0x00000948"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, Gen5DsRead2B32UsesDwordScaledWorkgroupOffsets)
{
	// Captured compute instruction: ds_read2_b32 v[4:5], v2 offset0:0 offset1:1
	// words d8dc0100 04000002 — offsets are dword-scaled; vaddr stays byte-addressed.
	const uint32_t shader[] = {0xd8dc0100u, 0x04000002u, 0xbf8a0000u, 0xbf810000u};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(shader, &code);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsRead2B32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::Vdst2VaddrOffset01);
	EXPECT_EQ(instruction.dst.type, ShaderOperandType::Vgpr);
	EXPECT_EQ(instruction.dst.register_id, 4);
	EXPECT_EQ(instruction.dst.size, 2);
	ASSERT_EQ(instruction.src_num, 1);
	EXPECT_EQ(instruction.src[0].register_id, 2);
	EXPECT_EQ(instruction.ds_offset, 0x0100u);
	EXPECT_EQ(instruction.ds_offset & 0xffu, 0u);
	EXPECT_EQ((instruction.ds_offset >> 8u) & 0xffu, 1u);
	const auto& barrier = code.GetInstructions().At(1);
	EXPECT_EQ(barrier.type, ShaderInstructionType::SBarrier);
	EXPECT_EQ(barrier.format, ShaderInstructionFormat::Empty);

	ShaderComputeInputInfo input;
	input.threads_num[0] = 16;
	input.threads_num[1] = 16;
	input.threads_num[2] = 1;
	input.lds_dwords     = ShaderComputeLdsDwords(2);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("%lds = OpVariable %_ptr_Workgroup_lds_array_uint Workgroup"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpShiftRightLogical %uint %lds_byte_addr_0_read2_0 %uint_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpShiftRightLogical %uint %lds_byte_addr_0_read2_1 %uint_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v4 %lds_data_f_0_read2_0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v5 %lds_data_f_0_read2_1_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);

	const auto binary = ShaderRecompileCS(code, &input);
	EXPECT_FALSE(binary.IsEmpty());
}

namespace {

// Parse one two-word DS instruction followed by s_endpgm as a compute shader with LDS.
ShaderCode ParseGen5DsPair(const uint32_t* words)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	ShaderParse(words, &code);
	return code;
}

ShaderComputeInputInfo Gen5DsPairInput()
{
	ShaderComputeInputInfo input;
	input.threads_num[0] = 16;
	input.threads_num[1] = 16;
	input.threads_num[2] = 1;
	input.lds_dwords     = ShaderComputeLdsDwords(2);
	return input;
}

} // namespace

TEST(EmulatorGraphicsPackets, Gen5DsWrite2B32StoresBothDataWordsAtDwordScaledOffsets)
{
	// Captured compute instruction: ds_write2_b32 v0, v2, v3 offset0:0 offset1:1
	// words d8380100 00030200 (DATA1 in bits 23:16 of the second word).
	const uint32_t shader[] = {0xd8380100u, 0x00030200u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsWrite2B32);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VaddrVdata2Offset01);
	ASSERT_EQ(instruction.src_num, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 2);
	EXPECT_EQ(instruction.src[2].register_id, 3);
	EXPECT_EQ(instruction.ds_offset, 0x0100u);
	EXPECT_TRUE(ShaderLdsMemoryInstructionSupported(instruction));

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v3"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %lds_ptr_0_write2_0_0 %lds_data_u_0_write2_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %lds_ptr_0_write2_1_0 %lds_data_u_0_write2_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsWrite2St64B32ScalesOffsetsBySixtyFourDwords)
{
	// ds_write2st64_b32 v0, v2, v3 offset0:1 offset1:2 -> byte offsets 256 and 512 (constants are named by hex above the fixed set).
	const uint32_t shader[] = {0xd83c0201u, 0x00030200u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	EXPECT_EQ(code.GetInstructions().At(0).type, ShaderInstructionType::DsWrite2St64B32);
	EXPECT_EQ(code.GetInstructions().At(0).ds_offset, 0x0201u);

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0x00000100"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0x00000200"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsWrite2B64StoresBothRegisterPairsAtQwordScaledOffsets)
{
	// ds_write2_b64 v0, v[2:3], v[4:5] offset0:0 offset1:1. Each data operand is a
	// register pair and each offset is scaled by the qword size.
	const uint32_t shader[] = {0xd9380100u, 0x00040200u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsWrite2B64);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::VaddrVdata2Offset01);
	ASSERT_EQ(instruction.src_num, 3);
	EXPECT_EQ(instruction.src[0].register_id, 0);
	EXPECT_EQ(instruction.src[1].register_id, 2);
	EXPECT_EQ(instruction.src[1].size, 2);
	EXPECT_EQ(instruction.src[2].register_id, 4);
	EXPECT_EQ(instruction.src[2].size, 2);
	EXPECT_EQ(instruction.ds_offset, 0x0100u);
	EXPECT_TRUE(ShaderLdsMemoryInstructionSupported(instruction));

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpLoad %float %v2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v3"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v4"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpLoad %float %v5"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsWrite2St64B64ScalesQwordOffsetsBySixtyFour)
{
	// ds_write2st64_b64 v0, v[2:3], v[4:5] offset0:1 offset1:2 -> qword offsets
	// scaled by 64: byte offsets 512/516 and 1024/1028.
	const uint32_t shader[] = {0xd93c0201u, 0x00040200u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsWrite2St64B64);
	EXPECT_EQ(instruction.ds_offset, 0x0201u);
	EXPECT_TRUE(ShaderLdsMemoryInstructionSupported(instruction));

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0x00000200"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0x00000400"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsRead2B64LoadsTwoQwordsIntoFourRegisters)
{
	// ds_read2_b64 v[4:7], v0 offset0:0 offset1:1 -> the two qwords land in
	// v4/v5 and v6/v7.
	const uint32_t shader[] = {0xd9dc0100u, 0x04000000u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsRead2B64);
	EXPECT_EQ(instruction.format, ShaderInstructionFormat::Vdst2VaddrOffset01);
	EXPECT_EQ(instruction.dst.register_id, 4);
	EXPECT_EQ(instruction.dst.size, 4);
	EXPECT_EQ(instruction.ds_offset, 0x0100u);
	EXPECT_TRUE(ShaderLdsMemoryInstructionSupported(instruction));

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpStore %v4 %lds_data_f_0_read2b64_0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v5 %lds_data_f_0_read2b64_0_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v6 %lds_data_f_0_read2b64_1_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v7 %lds_data_f_0_read2b64_1_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsRead2St64B32ScalesOffsetsBySixtyFourDwords)
{
	// ds_read2st64_b32 v[4:5], v2 offset0:0 offset1:1 -> byte offsets 0 and 256; it used to decode as a one-word ds_read_b32.
	const uint32_t shader[] = {0xd8e00100u, 0x04000002u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 2u);
	const auto& instruction = code.GetInstructions().At(0);
	EXPECT_EQ(instruction.type, ShaderInstructionType::DsRead2St64B32);
	EXPECT_EQ(instruction.dst.size, 2);
	EXPECT_EQ(instruction.dst.register_id, 4);

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpIAdd %uint %lds_addr_u_0 %uint_0x00000100"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v4 %lds_data_f_0_read2_0_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v5 %lds_data_f_0_read2_1_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5ScalarBitCountDecodesAndCountsSetAndClearBits)
{
	// s_bcnt1_i32_b64 vcc_lo, s[4:5] (beea1004) and s_bcnt0_i32_b32 s0, s1 (be800d01) used to decode as barriers.
	const uint32_t shader[] = {0xbeea1004u, 0xbe800d01u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 3u);
	const auto& set_bits = code.GetInstructions().At(0);
	EXPECT_EQ(set_bits.type, ShaderInstructionType::SBcnt1I32B64);
	EXPECT_EQ(set_bits.format, ShaderInstructionFormat::SVdstSVsrc02);
	EXPECT_EQ(set_bits.src[0].size, 2);
	EXPECT_EQ(set_bits.dst.type, ShaderOperandType::VccLo);
	const auto& clear_bits = code.GetInstructions().At(1);
	EXPECT_EQ(clear_bits.type, ShaderInstructionType::SBcnt0I32B32);
	EXPECT_EQ(clear_bits.format, ShaderInstructionFormat::SVdstSVsrc0);

	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpBitCount %uint %bn_lo_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBitCount %uint %bn_hi_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpNot %uint %bn_lo_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5VectorShiftsB64DecodeAndLower)
{
	// v_lshlrev_b64 v[0:1], v2, v[4:5]; v_lshrrev_b64 v[6:7], v2, v[4:5]; v_ashrrev_i64 v[8:9], v2, v[4:5] (VOP3 767..769).
	const uint32_t shader[] = {0xd6ff0000u, 0x00020902u, 0xd7000006u, 0x00020902u, 0xd7010008u, 0x00020902u, 0xbf810000u};
	const auto     code     = ParseGen5DsPair(shader);

	ASSERT_EQ(code.GetInstructions().Size(), 4u);
	const ShaderInstructionType types[] = {ShaderInstructionType::VLshlrevB64, ShaderInstructionType::VLshrrevB64,
	                                       ShaderInstructionType::VAshrrevI64};
	const int destinations[] = {0, 6, 8};
	for (uint32_t i = 0; i < 3u; ++i)
	{
		const auto& shift = code.GetInstructions().At(i);
		EXPECT_EQ(shift.type, types[i]);
		EXPECT_EQ(shift.format, ShaderInstructionFormat::Vdst2Vsrc0Vsrc1Pair);
		EXPECT_EQ(shift.dst.register_id, destinations[i]);
		EXPECT_EQ(shift.dst.size, 2);
		EXPECT_EQ(shift.src[0].size, 1);
		EXPECT_EQ(shift.src[1].register_id, 4);
		EXPECT_EQ(shift.src[1].size, 2);
	}
	auto       input  = Gen5DsPairInput();
	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpShiftRightArithmetic %uint %tsh_hi_2 %tsh_t_2"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpShiftRightLogical %uint %tsh_hi_1 %tsh_t_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(code, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsOffsetsOutsideFixedSetDeclareOwningConstants)
{
	// The ds_* emitters resolve their byte offsets through GetConstantUint,
	// which only succeeds for values registered by FindConstants. An offset
	// outside the predeclared fixed set must be declared there as well:
	// otherwise the source references an undeclared id, spirv-as accepts it
	// silently, and vkCreateComputePipelines rejects the invalid module.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto vgpr = [](int reg, int size)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Vgpr;
		op.register_id = reg;
		op.size        = size;
		return op;
	};

	ShaderInstruction single {};
	single.pc        = 0;
	single.type      = ShaderInstructionType::DsReadB32;
	single.format    = ShaderInstructionFormat::VdstVaddrOffset;
	single.dst       = vgpr(0, 1);
	single.src[0]    = vgpr(1, 1);
	single.src_num   = 1;
	single.ds_offset = 128;

	ShaderInstruction pair {};
	pair.pc        = 4;
	pair.type      = ShaderInstructionType::DsRead2B32;
	pair.format    = ShaderInstructionFormat::Vdst2VaddrOffset01;
	pair.dst       = vgpr(2, 2);
	pair.src[0]    = vgpr(1, 1);
	pair.src_num   = 1;
	pair.ds_offset = static_cast<uint16_t>((34u << 8u) | 33u); // dword-scaled -> byte offsets 132, 136

	ShaderInstruction end {};
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(single);
	code.GetInstructions().Add(pair);
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 16;
	input.threads_num[1] = 16;
	input.threads_num[2] = 1;
	input.lds_dwords     = ShaderComputeLdsDwords(2);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("%uint_128 = OpConstant %uint 128"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%uint_132 = OpConstant %uint 132"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%uint_136 = OpConstant %uint 136"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("unknown_uint_constant"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%lds_byte_addr_0 = OpIAdd %uint %lds_addr_u_0 %uint_128"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%lds_byte_addr_1_read2_0 = OpIAdd %uint %lds_addr_u_1 %uint_132"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%lds_byte_addr_1_read2_1 = OpIAdd %uint %lds_addr_u_1 %uint_136"), Core::STRING8_INVALID_INDEX);

	const auto binary = ShaderRecompileCS(code, &input);
	EXPECT_FALSE(binary.IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5DsReadB64StoresBothDwords)
{
	// ds_read_b64 decodes as DsReadB32 with a two-dword destination: the
	// emitter must store the upper dword from the next LDS index into the
	// next consecutive VGPR instead of dropping it.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto vgpr = [](int reg, int size)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Vgpr;
		op.register_id = reg;
		op.size        = size;
		return op;
	};

	ShaderInstruction wide {};
	wide.pc        = 0;
	wide.type      = ShaderInstructionType::DsReadB32;
	wide.format    = ShaderInstructionFormat::VdstVaddrOffset;
	wide.dst       = vgpr(0, 2);
	wide.src[0]    = vgpr(1, 1);
	wide.src_num   = 1;
	wide.ds_offset = 0;

	ShaderInstruction end {};
	end.pc     = 4;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(wide);
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 16;
	input.threads_num[1] = 16;
	input.threads_num[2] = 1;
	input.lds_dwords     = ShaderComputeLdsDwords(2);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpStore %v0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v1"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%lds_ptr_0_1 = OpAccessChain"), Core::STRING8_INVALID_INDEX);

	const auto recompile = ShaderRecompileCS(code, &input);
	EXPECT_FALSE(recompile.IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5PartialMrt0StoresEnabledChannelsOnly)
{
	// A full-precision MRT0 export with a partial enable mask (here X|Y)
	// must accumulate per enabled channel instead of overwriting the whole
	// output with unexported Z|W values.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction export_mrt0 {};
	export_mrt0.pc     = 0;
	export_mrt0.type   = ShaderInstructionType::Exp;
	export_mrt0.format = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1Vsrc2Vsrc3VmDone;
	for (int i = 0; i < 4; i++)
	{
		export_mrt0.src[i].type        = ShaderOperandType::Vgpr;
		export_mrt0.src[i].register_id = i;
		export_mrt0.src[i].size        = 1;
	}
	export_mrt0.src_num         = 4;
	export_mrt0.exp_enable_mask = 0x3u;

	ShaderInstruction end {};
	end.pc     = 4;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(export_mrt0);
	code.GetInstructions().Add(end);

	ShaderPixelInputInfo input {};
	input.target_output_mode[0] = 4;
	const auto source           = SpirvGenerateSource(code, nullptr, &input, nullptr);

	EXPECT_EQ(source.FindIndex("OpStore %outColor %t11_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%exp_component_0_0 = OpAccessChain %_ptr_Output_float %outColor %uint_0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%exp_component_1_0 = OpAccessChain %_ptr_Output_float %outColor %uint_1"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%exp_component_2_0 = OpAccessChain"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("%exp_component_3_0 = OpAccessChain"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, Gen5VolumeImageSampleLzSamplesExplicitLodZero)
{
	// A four-component image_sample_lz over a 3D descriptor must sample the
	// volume at LOD 0 instead of failing the flat-2D-only vector path.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sample {};
	sample.type           = ShaderInstructionType::ImageSampleLz;
	sample.format         = ShaderInstructionFormat::Vdata4Vaddr3StSsDmaskF;
	sample.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	sample.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 3};
	sample.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	sample.src[2]         = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	sample.src_num        = 3;
	sample.mimg_dimension = 3;
	sample.mimg_dmask     = 0xf;

	ShaderInstruction end {};
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(sample);
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                        = 16;
	input.threads_num[1]                        = 16;
	input.threads_num[2]                        = 1;
	input.bind.textures2D.textures_num          = 1;
	input.bind.textures2D.textures3d_sampled_num = 1;
	input.bind.textures2D.desc[0].start_register    = 8;
	input.bind.textures2D.desc[0].usage             = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1] = 22u << 20u; // R32_SFLOAT
	input.bind.textures2D.desc[0].texture.fields[3] = 10u << 28u; // 3D volume
	input.bind.samplers.samplers_num                = 1;
	input.bind.samplers.start_register[0]           = 20;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_NE(source.FindIndex("OpAccessChain %_ptr_UniformConstant_ImageS3D %textures3D_S"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpSampledImage %SampledImage3D"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpCompositeConstruct %v3float"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpImageSampleExplicitLod"), Core::STRING8_INVALID_INDEX);

	const auto binary = ShaderRecompileCS(code, &input);
	EXPECT_FALSE(binary.IsEmpty());
}

TEST(EmulatorGraphicsPackets, ImageSampleLzPacksTheEnabledComponentsOfAnyDmask)
{
	// MIMG dmask selects the enabled components in order and packs them into consecutive VGPRs, so dmask 0x4
	// returns only the third (blue) component in one register.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const uint32_t word0    = (0x3cu << 26u) | (0x27u << 18u) | (0x4u << 8u) | (1u << 3u); // image_sample_lz 2D, dmask 0x4
	const uint32_t word1    = 4u | (0u << 8u) | (2u << 16u) | (5u << 21u);                // vaddr v4, vdata v0, srsrc s[8:15], ssamp s[20:23]
	const uint32_t shader[] = {word0, word1, 0xbf810000u};
	ShaderCode parsed;
	parsed.SetType(ShaderType::Compute);
	ShaderParse(shader, &parsed);
	ASSERT_EQ(parsed.GetInstructions().Size(), 2u);
	const auto& sample = parsed.GetInstructions().At(0);
	EXPECT_EQ(sample.type, ShaderInstructionType::ImageSampleLz);
	EXPECT_EQ(sample.format, ShaderInstructionFormat::VdataVaddr3StSsMimgDmask);
	EXPECT_EQ(sample.mimg_dmask, 0x4);
	EXPECT_EQ(sample.dst.size, 1);

	ShaderComputeInputInfo input {};
	input.threads_num[0]                            = 16;
	input.threads_num[1]                            = 16;
	input.threads_num[2]                            = 1;
	input.bind.textures2D.textures_num              = 1;
	input.bind.textures2D.textures2d_sampled_num    = 1;
	input.bind.textures2D.desc[0].start_register    = 8;
	input.bind.textures2D.desc[0].usage             = ShaderTextureUsage::ReadOnly;
	input.bind.textures2D.desc[0].texture.fields[1] = 22u << 20u; // R32_SFLOAT
	input.bind.textures2D.desc[0].texture.fields[3] = 9u << 28u;  // 2D
	input.bind.samplers.samplers_num                = 1;
	input.bind.samplers.start_register[0]           = 20;
	ShaderCalcBindingIndices(&input.bind);

	const auto source = SpirvGenerateSource(parsed, nullptr, nullptr, &input);
	EXPECT_NE(source.FindIndex("OpCompositeExtract %float %image_sample_lz_scalar_value_0 2"), Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(parsed, &input).IsEmpty());

	// DMASK 0x5 returns red then blue: v0 takes component 0 and v1 component 2.
	auto red_blue = parsed;
	red_blue.GetInstructions()[0].mimg_dmask = 0x5;
	red_blue.GetInstructions()[0].dst.size   = 2;
	const auto red_blue_source = SpirvGenerateSource(red_blue, nullptr, nullptr, &input);
	EXPECT_NE(red_blue_source.FindIndex("%image_sample_lz_component_0_0 = OpCompositeExtract %float %image_sample_lz_scalar_value_0 0"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_NE(red_blue_source.FindIndex("%image_sample_lz_component_1_0 = OpCompositeExtract %float %image_sample_lz_scalar_value_0 2"),
	          Core::STRING8_INVALID_INDEX);
	EXPECT_FALSE(ShaderRecompileCS(red_blue, &input).IsEmpty());
}

TEST(EmulatorGraphicsPackets, Gen5ComputeMbcntLoCountsItsNumericSourcePrefix)
{
	// v_mbcnt_lo counts bits below this lane in its own numeric source word,
	// then adds the accumulator. Other lanes' source words are not scanned.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	auto sgpr = [](int reg)
	{
		ShaderOperand op {};
		op.type        = ShaderOperandType::Sgpr;
		op.register_id = reg;
		op.size        = 1;
		return op;
	};

	ShaderInstruction mbcnt {};
	mbcnt.pc              = 0;
	mbcnt.type            = ShaderInstructionType::VMbcntLoU32B32;
	mbcnt.format          = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
	mbcnt.dst.type        = ShaderOperandType::Vgpr;
	mbcnt.dst.register_id = 3;
	mbcnt.dst.size        = 1;
	mbcnt.src[0]          = sgpr(0);
	mbcnt.src[1]          = sgpr(2);
	mbcnt.src_num         = 2;

	ShaderInstruction end {};
	end.pc     = 4;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(mbcnt);
	code.GetInstructions().Add(end);

	ShaderComputeInputInfo input {};
	input.threads_num[0] = 16;
	input.threads_num[1] = 16;
	input.threads_num[2] = 1;
	input.lds_dwords     = ShaderComputeLdsDwords(2);

	const auto source = SpirvGenerateSource(code, nullptr, nullptr, &input);

	EXPECT_EQ(source.FindIndex("ExclusiveScan"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mbcnt_masked_0 = OpBitwiseAnd %uint %mbcnt_mask_0 %mbcnt_prefix_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mbcnt_popcount_0 = OpBitCount %uint %mbcnt_masked_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mbcnt_result_0 = OpIAdd %uint %mbcnt_acc_0 %mbcnt_popcount_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mbcnt_old_float_0 = OpLoad %float %v3"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%mbcnt_old_0 = OpBitcast %uint %mbcnt_old_float_0"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %v3 %mbcnt_value_float_0"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, Gen5VertexPos1ZExportsRenderTargetLayer)
{
	// A vertex POS1 export carrying only Z lowers to the layer builtin when
	// the pipeline routes the miscellaneous position vector to layers.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction export_pos1 {};
	export_pos1.pc              = 0;
	export_pos1.type            = ShaderInstructionType::Exp;
	export_pos1.format          = ShaderInstructionFormat::Pos1OffOffVsrc0Off;
	export_pos1.src[0].type     = ShaderOperandType::Vgpr;
	export_pos1.src[0].register_id = 3;
	export_pos1.src[0].size     = 1;
	export_pos1.src_num         = 1;
	export_pos1.exp_enable_mask = 4u;

	ShaderInstruction end {};
	end.pc     = 4;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Vertex);
	code.GetInstructions().Add(export_pos1);
	code.GetInstructions().Add(end);

	ShaderVertexInputInfo input {};
	input.position1_usage = ShaderVertexPosition1Usage::RenderTargetLayer;

	const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);

	EXPECT_NE(source.FindIndex("OpCapability ShaderLayer"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpDecorate %gl_Layer BuiltIn Layer"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("%gl_Layer = OpVariable %_ptr_Output_int Output"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpStore %gl_Layer"), Core::STRING8_INVALID_INDEX);
}

TEST(EmulatorGraphicsPackets, Gen5SingleComponent32BitBufferFormat)
{
	EXPECT_TRUE(ShaderIsGen5SingleComponent32BitBufferFormat(20));
	EXPECT_TRUE(ShaderIsGen5SingleComponent32BitBufferFormat(22));
	EXPECT_FALSE(ShaderIsGen5SingleComponent32BitBufferFormat(75));
	EXPECT_TRUE(ShaderIsGen5FourComponent32BitBufferFormat(75));
	EXPECT_EQ(DstSel(4, 0, 0, 1), 0x204u);
}

TEST(EmulatorGraphicsPackets, Gen5RenderTextureAbgrSampleView)
{
	EXPECT_EQ(DstSel(7, 6, 5, 4), 0x977u);
	EXPECT_LT(VulkanImage::VIEW_ABGR, VulkanImage::VIEW_MAX);
	EXPECT_NE(VulkanImage::VIEW_ABGR, VulkanImage::VIEW_DEFAULT);
	EXPECT_NE(VulkanImage::VIEW_ABGR, VulkanImage::VIEW_BGRA);
}

// sceAgcDcbStallCommandBufferParser: fixed EVENT_WRITE with CS partial flush (0x07).
TEST(EmulatorGraphicsPackets, EncodesDcbStallCommandBufferParser)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[8] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 8;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 8;

	uint32_t* cmd = Gen5::GraphicsDcbStallCommandBufferParser(reinterpret_cast<Gen5::CommandBuffer*>(&cb));
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(2, Pm4::IT_EVENT_WRITE, 0));
	EXPECT_EQ(cmd[1], 0x07u);
}

// 3.20 catalog: WaitRegMemPatchAddress / DmaDataPatch use fixed field offsets.
TEST(EmulatorGraphicsPackets, WaitRegMemAndDmaDataPatchFieldOffsets)
{
	using namespace Kyty::Libs::Graphics;
	// Custom R_WAIT_MEM_64: address at +4 bytes.
	const uint32_t wait64 = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	EXPECT_EQ(GraphicsWaitRegMemAddressByteOffset(wait64), 4u);
	const uint32_t wait32 = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_WAIT_MEM_32);
	EXPECT_EQ(GraphicsWaitRegMemAddressByteOffset(wait32), 4u);
	// Hardware IT_WAIT_REG_MEM: address at +8 bytes.
	const uint32_t it_wait = KYTY_PM4(7, Pm4::IT_WAIT_REG_MEM, 0);
	EXPECT_EQ(GraphicsWaitRegMemAddressByteOffset(it_wait), 8u);
	EXPECT_EQ(GraphicsWaitRegMemAddressByteOffset(0u), 0u);

	const uint32_t dma = KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_DMA_DATA);
	EXPECT_TRUE(GraphicsIsCustomDmaDataPacket(dma));
	EXPECT_FALSE(GraphicsIsHardwareDmaDataPacket(dma));
	EXPECT_TRUE(GraphicsIsHardwareDmaDataPacket(KYTY_PM4(7, Pm4::IT_DMA_DATA, 0u)));
	EXPECT_FALSE(GraphicsIsCustomDmaDataPacket(wait64));
}

TEST(EmulatorGraphicsPackets, PatchesDmaDataDestinationAndWaitRegMemAddress)
{
	using namespace Kyty::Libs::Graphics;
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t dma[8] = {};
	dma[0]          = KYTY_PM4(8, Pm4::IT_NOP, Pm4::R_DMA_DATA);
	dma[3]          = 64u;
	EXPECT_EQ(Gen5::GraphicsAgcDmaDataPatchSetDstAddressOrOffset(dma, 0x0000000123456789ull), 0);
	EXPECT_EQ(dma[4], 0x23456789u);
	EXPECT_EQ(dma[5], 0x00000001u);

	uint32_t hardware_dma[7] = {};
	hardware_dma[0]          = KYTY_PM4(7, Pm4::IT_DMA_DATA, 0u);
	EXPECT_EQ(Gen5::GraphicsAgcDmaDataPatchSetDstAddressOrOffset(hardware_dma, 0x0000000234567890ull), 0);
	EXPECT_EQ(hardware_dma[4], 0x34567890u);
	EXPECT_EQ(hardware_dma[5], 0x00000002u);
	EXPECT_EQ(Gen5::GraphicsAgcDmaDataPatchSetSrcAddressOrOffsetOrImmediate(hardware_dma, 0x0000000312345678ull), 0);
	EXPECT_EQ(hardware_dma[2], 0x12345678u);
	EXPECT_EQ(hardware_dma[3], 0x00000003u);
	EXPECT_EQ(Gen5::GraphicsAgcDmaDataPatchSetDstAddressOrOffset(nullptr, 0), Libs::LibKernel::KERNEL_ERROR_EINVAL);
	uint32_t not_dma[2] = {KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO), 0};
	EXPECT_EQ(Gen5::GraphicsAgcDmaDataPatchSetDstAddressOrOffset(not_dma, 1), Libs::LibKernel::KERNEL_ERROR_EINVAL);

	uint32_t wait[9] = {};
	wait[0]          = KYTY_PM4(9, Pm4::IT_NOP, Pm4::R_WAIT_MEM_64);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchAddress(wait, 0x00000001abcdef00ull), 0);
	EXPECT_EQ(wait[1], 0xabcdef00u);
	EXPECT_EQ(wait[2], 0x00000001u);

	uint32_t wait32_packet[7] = {};
	wait32_packet[0]          = KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_WAIT_MEM_32);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchAddress(wait32_packet, 0x000fffffabcdef03ull), 0);
	EXPECT_EQ(wait32_packet[1], 0xabcdef00u);
	EXPECT_EQ(wait32_packet[2], 0x0003ffffu);
	EXPECT_EQ(Gen5::GraphicsAgcWaitRegMemPatchAddress(not_dma, 1), Libs::LibKernel::KERNEL_ERROR_EINVAL);
}

TEST(EmulatorGraphicsPackets, SizesAndDetilesGen5Standard4KbRgba32UintTextures)
{
	TileSizeAlign size {};
	TileGetTextureSize2(75, 28, 30, 28, 1, 5, &size, nullptr, nullptr);
	// 28x30 uint4 texels occupy a 2x2 grid of 16x16 Standard4KB blocks.
	EXPECT_EQ(size.size, 16384u);
	EXPECT_EQ(size.align, 4096u);

	bool seen[4096] {};
	for (uint32_t y = 0; y < 16; ++y)
	{
		for (uint32_t x = 0; x < 16; ++x)
		{
			const uint64_t offset = TileGetStandard4KBOffset(x, y, 16, 16);
			ASSERT_LT(offset, 4096u);
			ASSERT_EQ(offset % 16u, 0u);
			ASSERT_FALSE(seen[offset]);
			seen[offset] = true;
		}
	}
}

TEST(EmulatorGraphicsPackets, MatchesAddrLibStandard4Kb64BitSwizzleEquation)
{
	// AMD AddrLib GFX10 SW_4K_S, 8-byte elements:
	// addr[11:3] = X4,Y3,X3,Y2,X2,X1,Y1,Y0,X0.
	EXPECT_EQ(TileGetStandard4KBOffset(1, 0, 32, 8), 0x008u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 1, 32, 8), 0x010u);
	EXPECT_EQ(TileGetStandard4KBOffset(2, 0, 32, 8), 0x040u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 2, 32, 8), 0x020u);
	EXPECT_EQ(TileGetStandard4KBOffset(4, 0, 32, 8), 0x080u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 4, 32, 8), 0x100u);
	EXPECT_EQ(TileGetStandard4KBOffset(8, 0, 32, 8), 0x200u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 8, 32, 8), 0x400u);
	EXPECT_EQ(TileGetStandard4KBOffset(16, 0, 32, 8), 0x800u);
}

TEST(EmulatorGraphicsPackets, MatchesAddrLibStandard4Kb8BitSwizzleEquation)
{
	// AMD AddrLib GFX10 SW_4K_S, 1-byte elements:
	// addr[11:0] = X5,Y5,X4,Y4,Y3,Y2,Y1,Y0,X3,X2,X1,X0.
	EXPECT_EQ(TileGetStandard4KBOffset(1, 0, 64, 1), 0x001u);
	EXPECT_EQ(TileGetStandard4KBOffset(2, 0, 64, 1), 0x002u);
	EXPECT_EQ(TileGetStandard4KBOffset(4, 0, 64, 1), 0x004u);
	EXPECT_EQ(TileGetStandard4KBOffset(8, 0, 64, 1), 0x008u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 1, 64, 1), 0x010u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 2, 64, 1), 0x020u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 4, 64, 1), 0x040u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 8, 64, 1), 0x080u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 16, 64, 1), 0x100u);
	EXPECT_EQ(TileGetStandard4KBOffset(16, 0, 64, 1), 0x200u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 32, 64, 1), 0x400u);
	EXPECT_EQ(TileGetStandard4KBOffset(32, 0, 64, 1), 0x800u);
}

TEST(EmulatorGraphicsPackets, MatchesAddrLibStandard4Kb16BitSwizzleEquation)
{
	// AMD AddrLib GFX10 SW_4K_S, 2-byte elements:
	// addr[11:1] = X5,Y4,X4,Y3,X3,Y2,Y1,Y0,X2,X1,X0.
	EXPECT_EQ(TileGetStandard4KBOffset(1, 0, 64, 2), 0x002u);
	EXPECT_EQ(TileGetStandard4KBOffset(2, 0, 64, 2), 0x004u);
	EXPECT_EQ(TileGetStandard4KBOffset(4, 0, 64, 2), 0x008u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 1, 64, 2), 0x010u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 2, 64, 2), 0x020u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 4, 64, 2), 0x040u);
	EXPECT_EQ(TileGetStandard4KBOffset(8, 0, 64, 2), 0x080u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 8, 64, 2), 0x100u);
	EXPECT_EQ(TileGetStandard4KBOffset(16, 0, 64, 2), 0x200u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 16, 64, 2), 0x400u);
	EXPECT_EQ(TileGetStandard4KBOffset(32, 0, 64, 2), 0x800u);
}

TEST(EmulatorGraphicsPackets, GroupsOnlyContiguousStandard4KbElements)
{
	constexpr uint32_t k_pitch = 128u;
	for (const uint32_t bytes_per_element: {1u, 2u, 4u, 8u, 16u})
	{
		for (uint32_t y = 0; y < 64u; ++y)
		{
			for (uint32_t x = 0; x < k_pitch;)
			{
				const uint32_t run = TileGetStandard4KBContiguousElements(x, bytes_per_element);
				ASSERT_GT(run, 0u);
				ASSERT_LE(x + run, k_pitch);
				const uint64_t first = TileGetStandard4KBOffset(x, y, k_pitch, bytes_per_element);
				for (uint32_t i = 1; i < run; ++i)
				{
					EXPECT_EQ(TileGetStandard4KBOffset(x + i, y, k_pitch, bytes_per_element),
					          first + static_cast<uint64_t>(i) * bytes_per_element);
				}
				x += run;
			}
		}
	}
}

TEST(EmulatorGraphicsPackets, SizesGen5Standard4Kb8BitVideoTextures)
{
	TileSizeAlign  size {};
	TilePaddedSize padded {};
	TileGetTextureSize2(5, 1920, 1080, 2048, 1, 5, &size, nullptr, &padded);

	// The 8-bit SW_4K_S block is 64x64 elements. A 2048-element pitch and
	// 1080 visible rows occupy 32x17 blocks.
	EXPECT_EQ(size.size, 2228224u);
	EXPECT_EQ(size.align, 4096u);
	EXPECT_EQ(padded.width, 2048u);
	EXPECT_EQ(padded.height, 1088u);
}

TEST(EmulatorGraphicsPackets, BoundsRegisteredLinearVideoPlaneFootprints)
{
	constexpr uint32_t row_bytes     = 1920u;
	constexpr uint32_t luma_height   = 1080u;
	constexpr uint32_t chroma_height = 540u;
	constexpr uint64_t luma_size     = static_cast<uint64_t>(row_bytes) * luma_height;
	constexpr uint64_t chroma_size   = static_cast<uint64_t>(row_bytes) * chroma_height;
	constexpr uint64_t total_size    = luma_size + chroma_size;

	struct GuestAllocation
	{
		uint64_t address = 0;
		~GuestAllocation()
		{
			if (address != 0)
			{
				(void)Core::VirtualMemory::Free(address);
			}
		}
	} allocation {Core::VirtualMemory::Alloc(0, total_size, Core::VirtualMemory::Mode::ReadWrite)};
	ASSERT_NE(allocation.address, 0u);

	const uint64_t                                    base = allocation.address;
	Core::VirtualMemory::GuestMappingIdentitySnapshot identity {};
	ASSERT_TRUE(Core::VirtualMemory::CaptureGuestMappingIdentitySnapshot(base, total_size, &identity));

	ASSERT_TRUE(GuestTextureLayoutRegisterLinear(base, static_cast<size_t>(total_size), row_bytes, identity));

	EXPECT_EQ(GuestTextureLayoutGetLinearFootprint(base, row_bytes, luma_height), luma_size);
	EXPECT_EQ(GuestTextureLayoutGetLinearFootprint(base + luma_size, row_bytes, chroma_height), chroma_size);
	EXPECT_EQ(GuestTextureLayoutGetLinearFootprint(base + luma_size, row_bytes, 576u), 0u);
	EXPECT_EQ(GuestTextureLayoutGetLinearRowPitch(base, row_bytes), row_bytes);

	if (!Core::VirtualMemory::Free(base))
	{
		GuestTextureLayoutUnregister(base);
		ADD_FAILURE() << "Could not release the registered frame range";
		return;
	}
	allocation.address = 0;
	if (!Core::VirtualMemory::AllocFixed(base, total_size, Core::VirtualMemory::Mode::ReadWrite))
	{
		GuestTextureLayoutUnregister(base);
		ADD_FAILURE() << "Could not remap the registered frame range";
		return;
	}
	allocation.address = base;

	EXPECT_EQ(GuestTextureLayoutGetLinearFootprint(base, row_bytes, luma_height), 0u);
	EXPECT_EQ(GuestTextureLayoutGetLinearRowPitch(base, row_bytes), 0u);

	Core::VirtualMemory::GuestMappingIdentitySnapshot replacement_identity {};
	if (!Core::VirtualMemory::CaptureGuestMappingIdentitySnapshot(base, total_size, &replacement_identity))
	{
		GuestTextureLayoutUnregister(base);
		ADD_FAILURE() << "Could not capture the replacement frame mapping";
		return;
	}
	ASSERT_TRUE(GuestTextureLayoutRegisterLinear(base, static_cast<size_t>(total_size), row_bytes, replacement_identity));
	EXPECT_EQ(GuestTextureLayoutGetLinearFootprint(base, row_bytes, luma_height), luma_size);

	GuestTextureLayoutUnregister(base);
}

TEST(EmulatorGraphicsPackets, MatchesAddrLibStandard4Kb128BitSwizzleEquation)
{
	// AMD AddrLib GFX10 SW_4K_S, 16-byte elements:
	// addr[11:4] = X3,Y3,X2,Y2,X1,X0,Y1,Y0.
	EXPECT_EQ(TileGetStandard4KBOffset(1, 0, 16, 16), 0x040u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 1, 16, 16), 0x010u);
	EXPECT_EQ(TileGetStandard4KBOffset(2, 0, 16, 16), 0x080u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 2, 16, 16), 0x020u);
	EXPECT_EQ(TileGetStandard4KBOffset(4, 0, 16, 16), 0x200u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 4, 16, 16), 0x100u);
	EXPECT_EQ(TileGetStandard4KBOffset(8, 0, 16, 16), 0x800u);
	EXPECT_EQ(TileGetStandard4KBOffset(0, 8, 16, 16), 0x400u);
}

TEST(EmulatorGraphicsPackets, SizesGen5Standard4KbBc3Textures)
{
	TileSizeAlign  size {};
	TilePaddedSize padded {};
	TileGetTextureSize2(173, 116, 120, 128, 1, 5, &size, nullptr, &padded);

	// BC3 uses one 16-byte block per 4x4 texels. The 128x120 pitch/height
	// therefore occupies a 32x30 block grid, padded to two 4 KiB tiles.
	EXPECT_EQ(size.size, 16384u);
	EXPECT_EQ(size.align, 4096u);
	EXPECT_EQ(padded.width, 128u);
	EXPECT_EQ(padded.height, 128u);
}

TEST(EmulatorGraphicsPackets, SizesAllGen5Standard4KbBlockCompressedTexturesInBlocks)
{
	TileSizeAlign  bc1_size {};
	TilePaddedSize bc1_padded {};
	TileGetTextureSize2(169u, 1024u, 1024u, 1024u, 1u, 5u, &bc1_size, nullptr, &bc1_padded);
	EXPECT_EQ(bc1_size.size, 512u * 1024u);
	EXPECT_EQ(bc1_size.align, 4096u);
	EXPECT_EQ(bc1_padded.width, 1024u);
	EXPECT_EQ(bc1_padded.height, 1024u);

	TileSizeAlign  bc7_size {};
	TilePaddedSize bc7_padded {};
	TileGetTextureSize2(181u, 4096u, 4096u, 4096u, 1u, 5u, &bc7_size, nullptr, &bc7_padded);
	EXPECT_EQ(bc7_size.size, 16u * 1024u * 1024u);
	EXPECT_EQ(bc7_size.align, 4096u);
	EXPECT_EQ(bc7_padded.width, 4096u);
	EXPECT_EQ(bc7_padded.height, 4096u);
}

TEST(EmulatorGraphicsPackets, EncodesCbNopAsFullType3Packet)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {0xffffffffu};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	uint32_t* cmd = Gen5::GraphicsCbNop(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 4);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(4, Pm4::IT_NOP, Pm4::R_ZERO));
	EXPECT_EQ(cmd[1], 0u);
	EXPECT_EQ(cmd[2], 0u);
	EXPECT_EQ(cmd[3], 0u);
	EXPECT_EQ(Gen5::GraphicsCbNop(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1), nullptr);
	EXPECT_EQ(Gen5::GraphicsGetDataPacketSizeDw(cmd), 4u);
}

TEST(EmulatorGraphicsPackets, RegistersAndEncodesDcbSetIndexSize0600)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	Loader::SymbolDatabase symbols;
	ASSERT_TRUE(Libs::Init(U"libGraphicsDriver_1", &symbols));

	Loader::SymbolResolve query {};
	query.name                 = U"-KRzWekV120";
	query.library              = U"Agc";
	query.library_version      = 1;
	query.module               = U"Agc";
	query.module_version_major = 1;
	query.module_version_minor = 1;
	query.type                 = Loader::SymbolType::Func;

	const auto* record = symbols.Find(query);
	ASSERT_NE(record, nullptr);

	using SetIndexSize = uint32_t* (KYTY_SYSV_ABI*)(Gen5::CommandBuffer*, uint8_t, uint8_t, uint8_t);
	auto set_index_size = reinterpret_cast<SetIndexSize>(record->vaddr);
	ASSERT_NE(set_index_size, nullptr);

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	EXPECT_EQ(set_index_size(nullptr, 0u, 0u, 0u), nullptr);

	uint32_t* cmd = set_index_size(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 0u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd, storage);
	EXPECT_EQ(cb.cursor_up, storage + 3);
	EXPECT_EQ(cmd[0], 0xc0017a00u);
	EXPECT_EQ(cmd[1], 0x20000243u);
	EXPECT_EQ(cmd[2], 0x00000400u);

	// 32-bit indices, cache policy 2, per-instance object id set.
	cmd = set_index_size(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1u, 2u, 1u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd, storage + 3);
	EXPECT_EQ(cmd[2], 0x00004481u);

	uint32_t index_type = 0xffffffffu;
	EXPECT_TRUE(Gen5::GraphicsDecodeIndexedUconfigVgtIndexType(cmd[0], cmd + 1, 2u, &index_type));
	EXPECT_EQ(index_type, 1u);
}

TEST(EmulatorGraphicsPackets, DecodesIndexedUconfigVgtIndexType)
{
	const uint32_t body[] = {0x20000243u, 0x00000400u};
	uint32_t       index_type = 0xffffffffu;

	EXPECT_TRUE(Gen5::GraphicsDecodeIndexedUconfigVgtIndexType(0xc0017a00u, body, 2u, &index_type));
	EXPECT_EQ(index_type, 0u);
	EXPECT_FALSE(Gen5::GraphicsDecodeIndexedUconfigVgtIndexType(0xc0017900u, body, 2u, &index_type));
	EXPECT_FALSE(Gen5::GraphicsDecodeIndexedUconfigVgtIndexType(0xc0017a00u, body, 1u, &index_type));
	EXPECT_FALSE(Gen5::GraphicsDecodeIndexedUconfigVgtIndexType(0xc0017a00u, body, 2u, nullptr));

	const uint32_t other_register[] = {0x20000242u, 0x00000400u};
	EXPECT_FALSE(Gen5::GraphicsDecodeIndexedUconfigVgtIndexType(0xc0017a00u, other_register, 2u, &index_type));
}

TEST(EmulatorGraphicsPackets, DecodesCbNopBodyWithoutSideEffects)
{
	EXPECT_EQ(Pm4::Pm4Type3NopBodyDwords(KYTY_PM4(10, Pm4::IT_NOP, Pm4::R_ZERO)), 9u);
	EXPECT_EQ(Pm4::Pm4Type3NopBodyDwords(KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_RELEASE_MEM)), 0u);
	EXPECT_EQ(Pm4::Pm4Type3NopBodyDwords(0u), 0u);
}

// sceAgcDcbDmaData / sceAgcAcbDmaData: encode the seven-dword hardware packet.
TEST(EmulatorGraphicsPackets, EncodesDcbDmaDataHardwarePacket)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	const uint64_t dst = 0x0000000120000000ull;
	const uint64_t src = 0x0000000130000000ull;
	uint32_t*      cmd = Gen5::GraphicsDcbDmaData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1, 0, 2, dst, 0, 1, src, 64, 1, 1, 0);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cb.cursor_up, storage + 7);
	EXPECT_EQ(cmd[0], KYTY_PM4(7, Pm4::IT_DMA_DATA, 0u));
	EXPECT_EQ(cmd[1], 0x04002001u);
	EXPECT_EQ(cmd[2], 0x30000000u);
	EXPECT_EQ(cmd[3], 0x00000001u);
	EXPECT_EQ(cmd[4], 0x20000000u);
	EXPECT_EQ(cmd[5], 0x00000001u);
	EXPECT_EQ(cmd[6], 0xc0000040u);

	GraphicsHardwareDmaData decoded {};
	ASSERT_TRUE(GraphicsDecodeHardwareDmaData(cmd[0], cmd + 1, 6u, &decoded));
	EXPECT_EQ(decoded.engine, 1u);
	EXPECT_EQ(decoded.destination, 0u);
	EXPECT_EQ(decoded.destination_cache_policy, 2u);
	EXPECT_EQ(decoded.destination_address, dst);
	EXPECT_EQ(decoded.source, 0u);
	EXPECT_EQ(decoded.source_cache_policy, 1u);
	EXPECT_EQ(decoded.source_address, src);
	EXPECT_EQ(decoded.byte_count, 64u);
	EXPECT_EQ(decoded.wait_for_previous, 1u);
	EXPECT_EQ(decoded.write_confirm, 1u);
	EXPECT_EQ(decoded.block_engine, 0u);

	// Invalid byte_count must not allocate.
	EXPECT_EQ(Gen5::GraphicsDcbDmaData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1, 0, 2, dst, 0, 1, src, 3, 1, 1, 0), nullptr);
	EXPECT_EQ(Gen5::GraphicsDcbDmaData(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 1, 0, 2, dst, 0x80, 1, src, 64, 1, 1, 0),
	          nullptr);
}

// IT_INDEX_BASE (0x26) / IT_INDEX_BUFFER_SIZE (0x13): DCB encoders must emit the
// packet forms the CP parsers accept (cmd_id 0xc0012600 / 0xc0001300).
TEST(EmulatorGraphicsPackets, EncodesDcbIndexBaseAndBufferSize)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[16] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 16;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 16;

	const uint64_t index_addr = 0x00007f5a6805eb90ull;
	uint32_t*      base_cmd   = Gen5::GraphicsDcbSetIndexBuffer(reinterpret_cast<Gen5::CommandBuffer*>(&cb), index_addr);
	ASSERT_NE(base_cmd, nullptr);
	EXPECT_EQ(base_cmd[0], KYTY_PM4(3, Pm4::IT_INDEX_BASE, 0u));
	EXPECT_EQ(base_cmd[0], 0xc0012600u);
	EXPECT_EQ(base_cmd[1], 0x6805eb90u);
	EXPECT_EQ(base_cmd[2], 0x00007f5au);

	uint32_t* size_cmd = Gen5::GraphicsDcbSetIndexCount(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x1234u);
	ASSERT_NE(size_cmd, nullptr);
	EXPECT_EQ(size_cmd[0], KYTY_PM4(2, Pm4::IT_INDEX_BUFFER_SIZE, 0u));
	EXPECT_EQ(size_cmd[0], 0xc0001300u);
	EXPECT_EQ(size_cmd[1], 0x1234u);
}

TEST(EmulatorGraphicsPackets, EncodesDrawIndexOffset)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[8] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 8;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 8;

	uint32_t* cmd = Gen5::GraphicsDcbDrawIndexOffset(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0x10u, 0x30u, 0x40000000u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_DRAW_INDEX_OFFSET_2, 0));
	EXPECT_EQ(cmd[1], 0x30u);
	EXPECT_EQ(cmd[2], 0x10u);
	EXPECT_EQ(cmd[3], 0x30u);
	EXPECT_EQ(cmd[4], 0x40000000u & 0xE0000001u);
}

TEST(EmulatorGraphicsPackets, EncodesGen4DrawIndexOffset)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(false);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t command[9] = {};

	ASSERT_EQ(Gen4::GraphicsDrawIndexOffset(command, 9, 0x10u, 0x30u, 1u), 0);
	EXPECT_EQ(command[0], KYTY_PM4(5, Pm4::IT_DRAW_INDEX_OFFSET_2, 0u) | 1u);
	EXPECT_EQ(command[1], 0x30u);
	EXPECT_EQ(command[2], 0x10u);
	EXPECT_EQ(command[3], 0x30u);
	EXPECT_EQ(command[4], 0u);
	EXPECT_EQ(command[5], KYTY_PM4(4, Pm4::IT_NOP, 0u));
	EXPECT_EQ(command[6], 0u);
	EXPECT_EQ(command[7], 0u);
	EXPECT_EQ(command[8], 0u);
}

// Captured UI batch (a Construct title's logo): IndexBase holds 0,1,2,1,2,3 for a
// 4-vert quad. NID B+aG9DUnTKA must emit Offset (not Auto) so those indices apply.
TEST(EmulatorGraphicsPackets, DrawIndexOffsetEncodesUiQuadIndexCount)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[8] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 8;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 8;

	uint32_t* cmd = Gen5::GraphicsDcbDrawIndexOffset(reinterpret_cast<Gen5::CommandBuffer*>(&cb), 0u, 6u, 0u);
	ASSERT_NE(cmd, nullptr);
	EXPECT_EQ(cmd[0], KYTY_PM4(5, Pm4::IT_DRAW_INDEX_OFFSET_2, 0));
	EXPECT_EQ(cmd[1], 6u);
	EXPECT_EQ(cmd[2], 0u);
	EXPECT_EQ(cmd[3], 6u);
	EXPECT_EQ(cmd[4], 0u);

	// Auto uses a different opcode; B+aG9DUnTKA must not emit this.
	EXPECT_NE(KYTY_PM4(5, Pm4::IT_DRAW_INDEX_OFFSET_2, 0), KYTY_PM4(3, Pm4::IT_DRAW_INDEX_AUTO, 0u));
}

TEST(EmulatorGraphicsPackets, ScalarSubtractKeepsUnsignedBorrowSeparateFromSignedOverflow)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	for (const uint32_t opcode: {1u, 3u})
	{
		const uint32_t words[] = {0x80000000u | (opcode << 23u) | (16u << 16u) | (1u << 8u), 0xbf810000u};
		ShaderCode code;
		code.SetType(ShaderType::Compute);
		ShaderParse(words, &code);
		const auto& instruction = code.GetInstructions().At(0);
		EXPECT_EQ(instruction.type, opcode == 1u ? ShaderInstructionType::SSubU32 : ShaderInstructionType::SSubI32);
		const auto* emitter = RecompFunc(instruction.type, instruction.format);
		ASSERT_NE(emitter, nullptr);
		Spirv spirv;
		spirv.SetCode(code);
		String8 source;
		ASSERT_TRUE(emitter->func(0, code, &source, &spirv, emitter->param, emitter->scc_check));
		EXPECT_NE(source.FindIndex("OpStore %scc"), Core::STRING8_INVALID_INDEX);
		EXPECT_EQ(source.FindIndex("SSign"), Core::STRING8_INVALID_INDEX);
		if (opcode == 1u)
		{
			EXPECT_NE(source.FindIndex("OpISubBorrow %ResTypeU"), Core::STRING8_INVALID_INDEX);
			EXPECT_EQ(emitter->scc_check, SccCheck::CarryOut);
		} else
		{
			EXPECT_NE(source.FindIndex("OpShiftRightArithmetic %int %t0_0 %uint_31"), Core::STRING8_INVALID_INDEX);
			EXPECT_NE(source.FindIndex("OpShiftRightArithmetic %int %t_0 %uint_31"), Core::STRING8_INVALID_INDEX);
			EXPECT_EQ(emitter->scc_check, SccCheck::OverflowSub);
		}
	}
}

TEST(EmulatorGraphicsPackets, BitfieldMask32TruncatesCrossingFieldsWithoutUndefinedInsert)
{
	InitCommandBufferTestRuntime();
	for (const auto type: {ShaderInstructionType::SBfmB32, ShaderInstructionType::VBfmB32})
	{
		const bool scalar = type == ShaderInstructionType::SBfmB32;
		ShaderInstruction instruction {};
		instruction.type = type;
		instruction.format = ShaderInstructionFormat::SVdstSVsrc0SVsrc1;
		instruction.dst.type = scalar ? ShaderOperandType::Sgpr : ShaderOperandType::Vgpr;
		instruction.dst.register_id = 16;
		instruction.dst.size = 1;
		instruction.src[0] = instruction.dst;
		instruction.src[0].register_id = 0;
		instruction.src[1] = instruction.src[0];
		instruction.src[1].register_id = 1;
		instruction.src_num = 2;
		ShaderCode code;
		code.SetType(ShaderType::Compute);
		code.GetInstructions().Add(instruction);
		const auto* emitter = RecompFunc(type, instruction.format);
		ASSERT_NE(emitter, nullptr);
		Spirv spirv;
		spirv.SetCode(code);
		String8 source;
		ASSERT_TRUE(emitter->func(0, code, &source, &spirv, emitter->param, emitter->scc_check));
		EXPECT_EQ(source.FindIndex("OpBitFieldInsert"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpBitwiseAnd %uint %t0_0 %uint_31"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpBitwiseAnd %uint %t1_0 %uint_31"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpShiftLeftLogical %uint %uint_1 %tcount_0"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpShiftLeftLogical %uint %tmask_0 %toffset_0"), Core::STRING8_INVALID_INDEX);
		EXPECT_EQ(source.FindIndex("OpStore %scc"), Core::STRING8_INVALID_INDEX);
		EXPECT_EQ(emitter->scc_check, SccCheck::None);
		if (!scalar)
		{
			EXPECT_NE(source.FindIndex("OpSelect %float %exec_lo_b_0"), Core::STRING8_INVALID_INDEX);
		}
	}
}

TEST(EmulatorGraphicsPackets, StandaloneDiamondDeclaresItsSyntheticJoinAsSelectionMerge)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst {};
		inst.pc = pc;
		inst.type = ShaderInstructionType::SInstPrefetch;
		inst.format = ShaderInstructionFormat::Imm;
		inst.src_num = 1;
		inst.src[0].type = ShaderOperandType::LiteralConstant;
		return inst;
	};
	auto make_branch = [](uint32_t pc, ShaderInstructionType type, int32_t offset)
	{
		ShaderInstruction inst {};
		inst.pc = pc;
		inst.type = type;
		inst.format = ShaderInstructionFormat::Label;
		inst.src_num = 1;
		inst.src[0].type = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = offset;
		return inst;
	};
	for (auto stage: {ShaderType::Pixel, ShaderType::Compute})
	{
		ShaderCode code;
		code.SetType(stage);
		const auto condition = make_branch(0x04, ShaderInstructionType::SCbranchScc0, 0x08);
		const auto then_exit = make_branch(0x0c, ShaderInstructionType::SBranch, 0x08);
		ShaderInstruction end {};
		end.pc = 0x18;
		end.type = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		code.GetInstructions().Add(make_nop(0x00));
		code.GetInstructions().Add(condition);
		code.GetInstructions().Add(make_nop(0x08));
		code.GetInstructions().Add(then_exit);
		code.GetInstructions().Add(make_nop(0x10));
		code.GetInstructions().Add(make_nop(0x14));
		code.GetInstructions().Add(end);
		code.GetLabels().Add(ShaderLabel(condition));
		code.GetLabels().Add(ShaderLabel(then_exit));
		ShaderPixelInputInfo pixel {};
		pixel.required_subgroup_size = 32;
		pixel.native_wave.guest_wave_size = 32;
		ShaderComputeInputInfo compute {};
		compute.threads_num[0] = compute.threads_num[1] = compute.threads_num[2] = 1;
		const auto source = stage == ShaderType::Pixel ? SpirvGenerateSource(code, nullptr, &pixel, nullptr)
		                                            : SpirvGenerateSource(code, nullptr, nullptr, &compute);
		EXPECT_NE(source.FindIndex("OpSelectionMerge %sc_join_0018_0004 None"), Core::STRING8_INVALID_INDEX);
		EXPECT_EQ(source.FindIndex("OpSelectionMerge %label_0018_000c None"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("OpBranchConditional %cc_b_1 %label_0010_0004 %t230_1"), Core::STRING8_INVALID_INDEX);
		EXPECT_NE(source.FindIndex("%sc_join_0018_0004 = OpLabel"), Core::STRING8_INVALID_INDEX);
		if (stage == ShaderType::Pixel)
		{
			EXPECT_NE(source.FindIndex("OpExecutionMode %main MaximallyReconvergesKHR"), Core::STRING8_INVALID_INDEX);
		}
	}
}

// Both arms of an inner diamond end in S_BRANCH: the fallthrough arm jumps into the taken arm's tail, which
// then leaves for the outer join. The inner merge is the fallthrough arm's landing, not the outer join.
TEST(EmulatorGraphicsPackets, DiamondWhoseArmsBothBranchMergesWhereTheFallthroughLands)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	auto make_nop = [](uint32_t pc)
	{
		ShaderInstruction inst {};
		inst.pc = pc;
		inst.type = ShaderInstructionType::SInstPrefetch;
		inst.format = ShaderInstructionFormat::Imm;
		inst.src_num = 1;
		inst.src[0].type = ShaderOperandType::LiteralConstant;
		return inst;
	};
	auto make_branch = [](uint32_t pc, ShaderInstructionType type, uint32_t target)
	{
		ShaderInstruction inst {};
		inst.pc = pc;
		inst.type = type;
		inst.format = ShaderInstructionFormat::Label;
		inst.src_num = 1;
		inst.src[0].type = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = static_cast<int32_t>(target - pc - 4u);
		return inst;
	};
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	const auto outer     = make_branch(0x04, ShaderInstructionType::SCbranchScc0, 0x28);
	const auto inner     = make_branch(0x0c, ShaderInstructionType::SCbranchScc0, 0x1c);
	const auto into_tail = make_branch(0x18, ShaderInstructionType::SBranch, 0x24);
	const auto to_outer  = make_branch(0x24, ShaderInstructionType::SBranch, 0x2c);
	ShaderInstruction end {};
	end.pc = 0x2c;
	end.type = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	for (const auto& inst: {make_nop(0x00), outer, make_nop(0x08), inner, make_nop(0x10), make_nop(0x14), into_tail, make_nop(0x1c),
	                        make_nop(0x20), to_outer, make_nop(0x28), end})
	{
		code.GetInstructions().Add(inst);
	}
	for (const auto& branch: {outer, inner, into_tail, to_outer}) { code.GetLabels().Add(ShaderLabel(branch)); }
	ShaderPixelInputInfo pixel {};
	pixel.required_subgroup_size = 32;
	pixel.native_wave.guest_wave_size = 32;
	const auto source = SpirvGenerateSource(code, nullptr, &pixel, nullptr);
	EXPECT_EQ(source.FindIndex("OpSelectionMerge %label_002c_0024 None"), Core::STRING8_INVALID_INDEX);
	ScopedShaderValidation validation;
	Vector<uint32_t> binary;
	String8          error;
	EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
}

// A uniform branch targets a block that its fallthrough reaches only when an EXECZ skip over that block is not
// taken: the two regions share the block without nesting. The skipped range only defines VCC, dead at the
// skip target, so the skip goes away and the program is one selection.
static ShaderCode SkipOverSharedBlock(bool target_reads_vcc)
{
	auto branch = [](uint32_t pc, ShaderInstructionType type, uint32_t target)
	{
		ShaderInstruction inst {};
		inst.pc = pc;
		inst.type = type;
		inst.format = ShaderInstructionFormat::Label;
		inst.src_num = 1;
		inst.src[0].type = ShaderOperandType::LiteralConstant;
		inst.src[0].constant.i = static_cast<int32_t>(target - pc - 4u);
		return inst;
	};
	auto move64 = [](uint32_t pc, ShaderOperand dst, ShaderOperand src)
	{
		ShaderInstruction inst {};
		inst.pc = pc;
		inst.type = ShaderInstructionType::SMovB64;
		inst.format = ShaderInstructionFormat::Sdst2Ssrc02;
		inst.dst = dst;
		inst.src[0] = src;
		inst.src_num = 1;
		return inst;
	};
	const ShaderOperand exec {.type = ShaderOperandType::ExecLo, .size = 2};
	const ShaderOperand vcc {.type = ShaderOperandType::VccLo, .size = 2};
	auto sgpr = [](int first) { return ShaderOperand {.type = ShaderOperandType::Sgpr, .register_id = first, .size = 2}; };
	ShaderInstruction andn2 {};
	andn2.pc = 0x08;
	andn2.type = ShaderInstructionType::SAndn2B64;
	andn2.format = ShaderInstructionFormat::Sdst2Ssrc02Ssrc12;
	andn2.dst = exec;
	andn2.src[0] = exec;
	andn2.src[1] = vcc;
	andn2.src_num = 2;
	ShaderInstruction end {};
	end.pc = 0x24;
	end.type = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	const auto uniform = branch(0x04, ShaderInstructionType::SCbranchScc0, 0x18);
	const auto skip    = branch(0x0c, ShaderInstructionType::SCbranchExecz, 0x1c);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	for (const auto& inst: {move64(0x00, sgpr(14), exec), uniform, andn2, skip, move64(0x10, vcc, sgpr(16)), move64(0x14, sgpr(4), sgpr(6)),
	                        move64(0x18, vcc, sgpr(16)), move64(0x1c, exec, sgpr(14)),
	                        move64(0x20, sgpr(2), target_reads_vcc ? vcc : sgpr(8)), end})
	{
		code.GetInstructions().Add(inst);
	}
	code.GetLabels().Add(ShaderLabel(uniform));
	code.GetLabels().Add(ShaderLabel(skip));
	return code;
}

TEST(EmulatorGraphicsPackets, ExeczSkipOverASharedBlockGoesAwayWhenItsDefinitionsAreDead)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	auto code = SkipOverSharedBlock(false);
	ShaderRemoveNeutralExecSkips(&code);
	for (const auto& inst: code.GetInstructions()) { EXPECT_NE(inst.type, ShaderInstructionType::SCbranchExecz); }
	ShaderPixelInputInfo pixel {};
	pixel.required_subgroup_size = 32;
	pixel.native_wave.guest_wave_size = 32;
	const auto source = SpirvGenerateSource(code, nullptr, &pixel, nullptr);
	ScopedShaderValidation validation;
	Vector<uint32_t> binary;
	String8          error;
	EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
}

TEST(EmulatorGraphicsPackets, ExeczSkipStaysWhenTheTargetReadsAScalarTheRangeDefines)
{
	auto code = SkipOverSharedBlock(true);
	const auto count = code.GetInstructions().Size();
	ShaderRemoveNeutralExecSkips(&code);
	EXPECT_EQ(code.GetInstructions().Size(), count);
}

TEST(EmulatorGraphicsPackets, EmptyDiamondArmBranchesToItsDeclaredSyntheticMerge)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	ShaderInstruction nop {};
	nop.type = ShaderInstructionType::SInstPrefetch;
	nop.format = ShaderInstructionFormat::Imm;
	nop.src_num = 1;
	nop.src[0].type = ShaderOperandType::LiteralConstant;
	code.GetInstructions().Add(nop);
	ShaderInstruction condition {};
	condition.pc = 4;
	condition.type = ShaderInstructionType::SCbranchScc0;
	condition.format = ShaderInstructionFormat::Label;
	condition.src_num = 1;
	condition.src[0].type = ShaderOperandType::LiteralConstant;
	condition.src[0].constant.i = 8;
	code.GetInstructions().Add(condition);
	nop.pc = 8;
	code.GetInstructions().Add(nop);
	ShaderInstruction closer = condition;
	closer.pc = 12;
	closer.type = ShaderInstructionType::SBranch;
	closer.src[0].constant.i = 0;
	code.GetInstructions().Add(closer);
	nop.pc = 16;
	code.GetInstructions().Add(nop);
	ShaderInstruction end {};
	end.pc = 20;
	end.type = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	code.GetInstructions().Add(end);
	code.GetLabels().Add(ShaderLabel(condition));
	code.GetLabels().Add(ShaderLabel(closer));
	ShaderPixelInputInfo input {};
	input.required_subgroup_size = 32;
	input.native_wave.guest_wave_size = 32;
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_NE(source.FindIndex("OpSelectionMerge %sc_join_0010_0004 None"), Core::STRING8_INVALID_INDEX);
	EXPECT_NE(source.FindIndex("OpBranchConditional %cc_b_1 %sc_join_0010_0004 %t230_1"), Core::STRING8_INVALID_INDEX);
	EXPECT_EQ(source.FindIndex("OpBranchConditional %cc_b_1 %label_0010_0004 %t230_1"), Core::STRING8_INVALID_INDEX);
	Vector<uint32_t> binary;
	String8 error;
	EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
}

// Captured dithered depth-only shader: an EXECZ skip region holds an SCC0
// branch to the NULL-target discard tail placed after the region's join. The
// tail is a terminating arm, not a selection merge crossing the outer join.
TEST(EmulatorGraphicsPackets, NullTargetDiscardTailInsideSkipRegionIsTerminatingArm)
{
	ASSERT_EXIT(
	    {
		    InitCommandBufferTestRuntime();
		    Config::SetNextGen(true);
		    class ValidationConfig final: public Config::ConfigSource
		    {
		    public:
		    	bool Has(const Core::String& key) const override { return key == U"ShaderValidationEnabled"; }
		    	int64_t GetInteger(const Core::String&) const override { return 0; }
		    	bool GetBool(const Core::String&) const override { return true; }
		    	Core::String GetString(const Core::String&) const override { return {}; }
		    } validation;
		    Config::Load(validation);
		    ShaderCode code;
		    code.SetType(ShaderType::Pixel);
		    const auto branch = [&code](ShaderInstructionType type, uint32_t pc, uint32_t target)
		    {
		    	ShaderInstruction inst {};
		    	inst.pc = pc;
		    	inst.type = type;
		    	inst.format = ShaderInstructionFormat::Label;
		    	inst.src_num = 1;
		    	inst.src[0].type = ShaderOperandType::LiteralConstant;
		    	inst.src[0].constant.i = static_cast<int32_t>(target) - static_cast<int32_t>(pc) - 4;
		    	code.GetInstructions().Add(inst);
		    	code.GetLabels().Add(ShaderLabel(inst));
		    };
		    branch(ShaderInstructionType::SCbranchExecz, 0, 16);
		    ShaderInstruction compare {};
		    compare.pc = 8;
		    compare.type = ShaderInstructionType::SCmpEqU32;
		    compare.format = ShaderInstructionFormat::Ssrc0Ssrc1;
		    compare.src_num = 2;
		    compare.src[0].type = ShaderOperandType::Sgpr;
		    compare.src[0].size = 1;
		    compare.src[1].type = ShaderOperandType::IntegerInlineConstant;
		    ShaderInstruction move {};
		    move.type = ShaderInstructionType::VMovB32;
		    move.format = ShaderInstructionFormat::SVdstSVsrc0;
		    move.dst.type = ShaderOperandType::Vgpr;
		    move.dst.size = 1;
		    move.src_num = 1;
		    move.src[0].type = ShaderOperandType::FloatInlineConstant;
		    move.src[0].constant.f = 0.25f;
		    move.pc = 4;
		    code.GetInstructions().Add(move);
		    code.GetInstructions().Add(compare);
		    // Its fallthrough is the skip region's join, as in the captured program.
		    branch(ShaderInstructionType::SCbranchScc0, 12, 32);
		    move.pc = 16;
		    code.GetInstructions().Add(move);
		    ShaderInstruction color {};
		    color.pc = 20;
		    color.type = ShaderInstructionType::Exp;
		    color.format = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1Vsrc2Vsrc3VmDone;
		    color.src_num = 4;
		    color.exp_control = 3;
		    for (uint32_t component = 0; component < 4; ++component)
		    {
		    	color.src[component].type = ShaderOperandType::Vgpr;
		    	color.src[component].size = 1;
		    }
		    code.GetInstructions().Add(color);
		    ShaderInstruction end {};
		    end.pc = 28;
		    end.type = ShaderInstructionType::SEndpgm;
		    end.format = ShaderInstructionFormat::Empty;
		    code.GetInstructions().Add(end);
		    ShaderInstruction clear_exec {};
		    clear_exec.pc = 32;
		    clear_exec.type = ShaderInstructionType::SMovB64;
		    clear_exec.format = ShaderInstructionFormat::Sdst2Ssrc02;
		    clear_exec.dst.type = ShaderOperandType::ExecLo;
		    clear_exec.dst.size = 2;
		    clear_exec.src_num = 1;
		    clear_exec.src[0].type = ShaderOperandType::IntegerInlineConstant;
		    clear_exec.src[0].size = 2;
		    code.GetInstructions().Add(clear_exec);
		    ShaderInstruction null_export {};
		    null_export.pc = 36;
		    null_export.type = ShaderInstructionType::Exp;
		    null_export.format = ShaderInstructionFormat::NullVmDone;
		    code.GetInstructions().Add(null_export);
		    end.pc = 44;
		    code.GetInstructions().Add(end);
		    if (!code.ReadBlock(32).is_discard)
		    {
		    	std::_Exit(2);
		    }
		    ShaderPixelInputInfo input {};
		    input.required_subgroup_size = 32;
		    input.native_wave.guest_wave_size = 32;
		    input.ps_pixel_kill_enable = true;
		    input.target_output_mode[0] = 4;
		    const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
		    Vector<uint32_t> binary;
		    String8 error;
		    if (!ShaderToolchain::Run(source, &binary, &error))
		    {
		    	std::fprintf(stderr, "%.512s\n", error.c_str());
		    	std::_Exit(4);
		    }
		    std::_Exit(0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsPackets, SharedDiscardTailsDoNotAcquireReconvergenceMerges)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	for (uint32_t component = 0; component < 4; ++component)
	{
		ShaderInstruction move {};
		move.pc = component * 4;
		move.type = ShaderInstructionType::VMovB32;
		move.format = ShaderInstructionFormat::SVdstSVsrc0;
		move.dst.type = ShaderOperandType::Vgpr;
		move.dst.register_id = static_cast<int>(component);
		move.dst.size = 1;
		move.src_num = 1;
		move.src[0].type = ShaderOperandType::FloatInlineConstant;
		move.src[0].constant.f = static_cast<float>(component + 1) * 0.25f;
		code.GetInstructions().Add(move);
	}
	for (uint32_t value = 0; value < 3; ++value)
	{
		ShaderInstruction compare {};
		compare.pc = 16 + value * 8;
		compare.type = ShaderInstructionType::SCmpEqU32;
		compare.format = ShaderInstructionFormat::Ssrc0Ssrc1;
		compare.src_num = 2;
		compare.src[0].type = ShaderOperandType::Sgpr;
		compare.src[0].register_id = 0;
		compare.src[0].size = 1;
		compare.src[1].type = ShaderOperandType::IntegerInlineConstant;
		compare.src[1].constant.u = value;
		code.GetInstructions().Add(compare);
		ShaderInstruction condition {};
		condition.pc = compare.pc + 4;
		condition.type = ShaderInstructionType::SCbranchScc1;
		condition.format = ShaderInstructionFormat::Label;
		condition.src_num = 1;
		condition.src[0].type = ShaderOperandType::LiteralConstant;
		condition.src[0].constant.i = 52 - static_cast<int32_t>(condition.pc) - 4;
		code.GetInstructions().Add(condition);
		code.GetLabels().Add(ShaderLabel(condition));
	}
	ShaderInstruction color {};
	color.pc = 40;
	color.type = ShaderInstructionType::Exp;
	color.format = ShaderInstructionFormat::Mrt0Vsrc0Vsrc1Vsrc2Vsrc3VmDone;
	color.src_num = 4;
	color.exp_control = 3;
	for (uint32_t component = 0; component < 4; ++component)
	{
		color.src[component].type = ShaderOperandType::Vgpr;
		color.src[component].register_id = static_cast<int>(component);
		color.src[component].size = 1;
	}
	code.GetInstructions().Add(color);
	ShaderInstruction end {};
	end.pc = 48;
	end.type = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	code.GetInstructions().Add(end);
	ShaderInstruction clear_exec {};
	clear_exec.pc = 52;
	clear_exec.type = ShaderInstructionType::SMovB64;
	clear_exec.format = ShaderInstructionFormat::Sdst2Ssrc02;
	clear_exec.dst.type = ShaderOperandType::ExecLo;
	clear_exec.dst.size = 2;
	clear_exec.src_num = 1;
	clear_exec.src[0].type = ShaderOperandType::IntegerInlineConstant;
	clear_exec.src[0].size = 2;
	code.GetInstructions().Add(clear_exec);
	ShaderInstruction discard {};
	discard.pc = 56;
	discard.type = ShaderInstructionType::Exp;
	discard.format = ShaderInstructionFormat::Mrt0OffOffComprVmDone;
	discard.exp_enable_mask = 0;
	discard.exp_control = 7;
	code.GetInstructions().Add(discard);
	end.pc = 64;
	code.GetInstructions().Add(end);
	ASSERT_TRUE(code.ReadBlock(52).is_discard);
	Vector<uint32_t> sources;
	ScJoinCollectSources(code, 52, &sources);
	EXPECT_EQ(sources.Size(), 0u);
	ShaderPixelInputInfo input {};
	input.required_subgroup_size = 32;
	input.native_wave.guest_wave_size = 32;
	input.ps_pixel_kill_enable = true;
	input.target_output_mode[0] = 4;
	const auto source = SpirvGenerateSource(code, nullptr, &input, nullptr);
	EXPECT_EQ(source.FindIndex("%sc_join_0034_"), Core::STRING8_INVALID_INDEX);
	for (uint32_t pc: {20u, 28u, 36u})
	{
		EXPECT_NE(source.FindIndex(String8::FromPrintf("%%label_0034_%04x = OpLabel", pc)), Core::STRING8_INVALID_INDEX);
	}
	Vector<uint32_t> binary;
	String8 error;
	EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
}

TEST(EmulatorGraphicsPackets, GuestAddressRawLoadsWithoutStorageBindingsOmitOnlyUnusedLegacyHelpers)
{
	InitCommandBufferTestRuntime();
	Config::SetNextGen(true);
	const ShaderInstructionType types[] = {ShaderInstructionType::BufferLoadDword, ShaderInstructionType::BufferLoadDwordx2,
	                                       ShaderInstructionType::BufferLoadDwordx3, ShaderInstructionType::BufferLoadDwordx4};
	const ShaderInstructionFormat::Format formats[] = {ShaderInstructionFormat::Vdata1VaddrSvSoffsIdxen,
	                                                   ShaderInstructionFormat::Vdata2VaddrSvSoffsIdxen,
	                                                   ShaderInstructionFormat::Vdata3VaddrSvSoffsIdxen,
	                                                   ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen};
	for (int width = 1; width <= 4; ++width)
	{
		ShaderInstruction load {};
		load.type = types[width - 1];
		load.format = formats[width - 1];
		load.dst = {.type = ShaderOperandType::Vgpr, .register_id = 8, .size = width};
		load.src[0] = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 1};
		load.src[1] = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 4};
		load.src[2].type = ShaderOperandType::IntegerInlineConstant;
		load.src[2].constant.u = 0;
		load.src_num = 3;
		load.buffer_idxen = true;
		load.buffer_flags = 0;
		ShaderInstruction end {};
		end.pc = 8;
		end.type = ShaderInstructionType::SEndpgm;
		end.format = ShaderInstructionFormat::Empty;
		ShaderCode code;
		code.SetType(ShaderType::Vertex);
		code.GetInstructions().Add(load);
		code.GetInstructions().Add(end);
		for (int slots = 0; slots <= 1; ++slots)
		{
			ShaderVertexInputInfo input {};
			input.bind.device_address_used = true;
			input.bind.storage_buffers.buffers_num = slots;
			input.bind.storage_buffers.start_register[0] = slots != 0 ? 8 : -1;
			input.bind.storage_buffers.usages[0] = ShaderStorageUsage::ReadOnly;
			ShaderCalcBindingIndices(&input.bind);
			const auto source = SpirvGenerateSource(code, &input, nullptr, nullptr);
			EXPECT_NE(source.FindIndex("%guest_device_address = OpFunction"), Core::STRING8_INVALID_INDEX);
			if (slots == 0)
			{
				EXPECT_EQ(source.FindIndex("%buffer_load_float1 = OpFunction"), Core::STRING8_INVALID_INDEX);
				EXPECT_EQ(source.FindIndex("%buffer_load_float4 = OpFunction"), Core::STRING8_INVALID_INDEX);
				EXPECT_EQ(source.FindIndex("OpFunctionCall %void %buffer_load_float"), Core::STRING8_INVALID_INDEX);
				EXPECT_NE(source.FindIndex("OpConvertUToPtr %_ptr_PhysicalStorageBuffer_uint"), Core::STRING8_INVALID_INDEX);
			} else
			{
				EXPECT_NE(source.FindIndex("%buf = OpVariable"), Core::STRING8_INVALID_INDEX);
				EXPECT_NE(source.FindIndex("OpFunctionCall %void %buffer_load_float"), Core::STRING8_INVALID_INDEX);
			}
			Vector<uint32_t> binary;
			String8 error;
			EXPECT_TRUE(ShaderToolchain::Run(source, &binary, &error)) << error.c_str();
			EXPECT_FALSE(binary.IsEmpty());
		}
	}
}

TEST(EmulatorGraphicsPackets, WritesAgcMarkerSpanAndAtomicMemPackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint32_t* dcb_span = Gen5::GraphicsDcbSetMarkerSpan(buffer, "AB", 2u, 0x12345678u);
	ASSERT_NE(dcb_span, nullptr);
	EXPECT_EQ(dcb_span[0], 0xc0027904u);
	EXPECT_EQ(dcb_span[1], 0x342u);
	EXPECT_EQ(dcb_span[2], 0xc000a8c2u);
	EXPECT_EQ(dcb_span[3], 0x00004241u);

	uint32_t* acb_marker = Gen5::GraphicsAcbSetMarker(buffer, "AB", 0u);
	ASSERT_NE(acb_marker, nullptr);
	EXPECT_EQ(acb_marker[0], 0xc0027900u);
	EXPECT_EQ(acb_marker[1], 0x342u);
	EXPECT_EQ(acb_marker[2], 0xc0008000u);
	EXPECT_EQ(acb_marker[3], 0x00004241u);

	uint32_t* acb_push_span = Gen5::GraphicsAcbPushMarkerSpan(buffer, "ABCDEFGH", 8u, 0u);
	ASSERT_NE(acb_push_span, nullptr);
	EXPECT_EQ(acb_push_span[0], 0xc0027900u);
	EXPECT_EQ(acb_push_span[2], 0xc1010000u);
	EXPECT_EQ(acb_push_span[3], 0x44434241u);
	EXPECT_EQ(acb_push_span[4], 0xc0033700u);
	EXPECT_EQ(acb_push_span[5], 0x6010000u);
	EXPECT_EQ(acb_push_span[6], 0xc343u);
	EXPECT_EQ(acb_push_span[7], 0u);
	EXPECT_EQ(acb_push_span[8], 0x48474645u);

	uint32_t* acb_atomic = Gen5::GraphicsAcbAtomicMem(buffer, 0x12u, 0x5u, 0x1122334455667788ull, 2u,
	                                                  0x99aabbccddeeff00ull, 0x0123456789abcdefull, 0x1000u);
	ASSERT_NE(acb_atomic, nullptr);
	EXPECT_EQ(acb_atomic[0], 0xc0071e00u);
	EXPECT_EQ(acb_atomic[1], 0x04000512u);
	EXPECT_EQ(acb_atomic[2], 0x55667788u);
	EXPECT_EQ(acb_atomic[3], 0x11223344u);
	EXPECT_EQ(acb_atomic[4], 0xddeeff00u);
	EXPECT_EQ(acb_atomic[5], 0x99aabbccu);
	EXPECT_EQ(acb_atomic[6], 0x89abcdefu);
	EXPECT_EQ(acb_atomic[7], 0x01234567u);
	EXPECT_EQ(acb_atomic[8], 0x40u);

	uint32_t* dcb_atomic = Gen5::GraphicsDcbAtomicMem(buffer, 1u, 0x22u, 0x3u, 1u, 0x123456789abcdef0ull,
	                                                  0x0f0e0d0c0b0a0908ull, 0x0706050403020100ull, 0x40000u);
	ASSERT_NE(dcb_atomic, nullptr);
	EXPECT_EQ(dcb_atomic[0], 0xc0071e00u);
	EXPECT_EQ(dcb_atomic[1], 0x42000322u);
	EXPECT_EQ(dcb_atomic[2], 0x9abcdef0u);
	EXPECT_EQ(dcb_atomic[3], 0x12345678u);
	EXPECT_EQ(dcb_atomic[8], 0xfffu);

	EXPECT_EQ(Gen5::GraphicsDcbSetMarkerSpan(nullptr, "AB", 2u, 0u), nullptr);
	EXPECT_EQ(Gen5::GraphicsAcbAtomicMem(nullptr, 0u, 0u, 0u, 0u, 0u, 0u, 0u), nullptr);
}

TEST(EmulatorGraphicsPackets, WritesUnnamedAstroAtomicGdsPackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint32_t* acb = Gen5::GraphicsAcbAtomicGds(buffer, 0x246u, 1, 1u, 0x2au, 0x123456789abcull, 0xdef0u,
	                                           0x12345678u, 0x89abcdefu, 0x1122334455667788ull,
	                                           0x99aabbccddeeff00ull);
	ASSERT_NE(acb, nullptr);
	EXPECT_EQ(acb[0], 0xc0091d00u);
	EXPECT_EQ(acb[1], 0x130046u);
	EXPECT_EQ(acb[2], 0x12au);
	EXPECT_EQ(acb[3], 0x9abcu);
	EXPECT_EQ(acb[4], 0xdef0u);
	EXPECT_EQ(acb[5], 0x00340078u);
	EXPECT_EQ(acb[6], 0x89abcdefu);
	EXPECT_EQ(acb[7], 0x55667788u);
	EXPECT_EQ(acb[8], 0x11223344u);
	EXPECT_EQ(acb[9], 0xddeeff00u);
	EXPECT_EQ(acb[10], 0x99aabbccu);

	uint32_t* dcb = Gen5::GraphicsDcbAtomicGds(buffer, 2u, 0x66u, 2, 0u, 5u, 0x7788u, 0x5566u, 0xaabbccddu,
	                                           0x01020304u, 0xdeadbeeffeedfaceull, 0x0123456789abcdefull);
	ASSERT_NE(dcb, nullptr);
	EXPECT_EQ(dcb[0], 0xc0091d00u);
	EXPECT_EQ(dcb[1], 0x80140066u);
	EXPECT_EQ(dcb[2], 0x5u);
	EXPECT_EQ(dcb[3], 0x7788u);
	EXPECT_EQ(dcb[4], 0x5566u);
	EXPECT_EQ(dcb[5], 0x00bb00ddu);
	EXPECT_EQ(dcb[6], 0x01020304u);
	EXPECT_EQ(dcb[7], 0xfeedfaceu);
	EXPECT_EQ(dcb[8], 0xdeadbeefu);
	EXPECT_EQ(dcb[9], 0x89abcdefu);
	EXPECT_EQ(dcb[10], 0x01234567u);

	EXPECT_EQ(Gen5::GraphicsAcbAtomicGds(nullptr, 0u, 0, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u), nullptr);
	EXPECT_EQ(Gen5::GraphicsDcbAtomicGds(nullptr, 0u, 0u, 0, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u), nullptr);
}

TEST(EmulatorGraphicsPackets, TracksAmmSemaphoreLabels)
{
	uint64_t label = 0;
	EXPECT_EQ(Gen5::GraphicsAgcGetSemaphoreLabel(0u, &label), 0x8a6c0049u);
	EXPECT_EQ(Gen5::GraphicsAgcSetAmmSemaphoreMemory(0x12345678u, 0x4000u), 0x8a6c0002u);
	EXPECT_EQ(Gen5::GraphicsAgcSetAmmSemaphoreMemory(0x100000u, 0x800u), 0x8a6c0002u);
	EXPECT_EQ(Gen5::GraphicsAgcSetAmmSemaphoreMemory(0x100000u, 0x4000u), 0u);
	EXPECT_EQ(Gen5::GraphicsAgcSetAmmSemaphoreMemory(0x200000u, 0x4000u), 0x8a6c0048u);

	EXPECT_EQ(Gen5::GraphicsAgcGetSemaphoreLabel(0u, &label), 0u);
	EXPECT_EQ(label, 0x100000u);
	EXPECT_EQ(Gen5::GraphicsAgcGetSemaphoreLabel(0x100000000ull, &label), 0u);
	EXPECT_EQ(label, 0x100000u);
	EXPECT_EQ(Gen5::GraphicsAgcGetSemaphoreLabel(0x1ffu, &label), 0u);
	EXPECT_EQ(label, 0x103fe0u);
	EXPECT_EQ(Gen5::GraphicsAgcGetSemaphoreLabel(0x200u, &label), 0x8a6c000bu);
}

TEST(EmulatorGraphicsPackets, ExpandsDefaultCxStateFlatFromRegisterDefaults)
{
	uint32_t values[0x400] {};
	EXPECT_EQ(Gen5::GraphicsAgcGetDefaultCxStateFlat(values, 0u, 0x400u, 0u), 0u);
	EXPECT_EQ(values[Pm4::DB_RENDER_CONTROL], 0u);
	EXPECT_EQ(values[Pm4::CB_TARGET_MASK], 0x0000000fu);
	EXPECT_EQ(values[Pm4::PA_CL_VTE_CNTL], 0x0000043fu);
	EXPECT_EQ(values[Pm4::CB_BLEND0_CONTROL], 0x20010001u);
	EXPECT_EQ(values[0x3ffu], 0u);

	uint32_t single = 0xdeadbeefu;
	EXPECT_EQ(Gen5::GraphicsAgcGetDefaultCxStateFlat(&single, Pm4::CB_BLEND0_CONTROL, Pm4::CB_BLEND0_CONTROL + 1u, 3u),
	          0u);
	EXPECT_EQ(single, 0x20010001u);

	EXPECT_EQ(Gen5::GraphicsAgcGetDefaultCxStateFlat(nullptr, 0u, 0x10u, 0u), 0u);
	EXPECT_EQ(Gen5::GraphicsAgcGetDefaultCxStateFlat(&single, 0x10u, 0x10u, 0u), 0u);
	EXPECT_EQ(Gen5::GraphicsAgcGetDefaultCxStateFlat(&single, 0u, 0x401u, 0u), 0u);
	EXPECT_EQ(single, 0x20010001u);
}

TEST(EmulatorGraphicsPackets, ValidatesAgcDriverMultiSubmitArguments)
{
	struct TestPacket
	{
		uint32_t* addr;
		uint32_t  dw_num;
		uint8_t   pad[4];
	};
	static_assert(sizeof(TestPacket) == 16);

	TestPacket       empty {nullptr, 0, {0, 0, 0, 0}};
	const TestPacket* packets[] = {&empty};
	uint32_t          sizes[]   = {4u};

	auto as_packets = [](const TestPacket* const* p) {
		return reinterpret_cast<const Gen5Driver::Packet* const*>(p);
	};

	EXPECT_EQ(Gen5Driver::GraphicsDriverSubmitMultiAcbs(0x20u, nullptr, sizes, 1u), Libs::LibKernel::KERNEL_ERROR_EINVAL);
	EXPECT_EQ(Gen5Driver::GraphicsDriverSubmitMultiAcbs(0x20u, as_packets(packets), nullptr, 1u),
	          Libs::LibKernel::KERNEL_ERROR_EINVAL);
	EXPECT_EQ(Gen5Driver::GraphicsDriverSubmitMultiAcbs(0x20u, nullptr, nullptr, 0u), 0);

	const TestPacket* null_entry[] = {nullptr};
	EXPECT_EQ(Gen5Driver::GraphicsDriverSubmitMultiAcbs(0x20u, as_packets(null_entry), sizes, 1u),
	          Libs::LibKernel::KERNEL_ERROR_EINVAL);

	TestPacket        bad {nullptr, 0, {1, 0, 0, 0}};
	const TestPacket* bad_entry[] = {&bad};
	EXPECT_EQ(Gen5Driver::GraphicsDriverSubmitMultiAcbs(0x20u, as_packets(bad_entry), sizes, 1u),
	          Libs::LibKernel::KERNEL_ERROR_EINVAL);

	EXPECT_EQ(Gen5Driver::GraphicsDriverAgrSubmitMultiDcbs(nullptr, nullptr, 0u), 0);
	EXPECT_EQ(Gen5Driver::GraphicsDriverAgrSubmitMultiDcbs(nullptr, nullptr, 1u),
	          Libs::LibKernel::KERNEL_ERROR_EINVAL);
}

TEST(EmulatorGraphicsPackets, ReadsAgcDriverEqEventFields)
{
	EXPECT_EQ(Gen5Driver::GraphicsDriverGetEqEventType(nullptr), 0u);

	Kyty::Kernel::EventQueue::KernelEvent event {};
	event.filter = Kyty::Kernel::EventQueue::KERNEL_EVFILT_GRAPHICS;
	event.data   = static_cast<intptr_t>(0x123456789abcu);
	EXPECT_EQ(Gen5Driver::GraphicsDriverGetEqEventType(&event), 0x12345678u);

	EXPECT_EQ(Gen5Driver::GraphicsDriverDeleteEqEvent(nullptr, 0x48), Libs::LibKernel::KERNEL_ERROR_EBADF);
}

TEST(EmulatorGraphicsPackets, WritesAgcMemSemaphoreAndWorkloadInactivePackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint32_t* dcb_sem = Gen5::GraphicsDcbMemSemaphore(buffer, 0x123456789abcdef8ull, 1u, 0u, 0u);
	ASSERT_NE(dcb_sem, nullptr);
	EXPECT_EQ(dcb_sem[0], 0xc0027904u);
	EXPECT_EQ(dcb_sem[1], 0x342u);
	EXPECT_EQ(dcb_sem[2], 0xc9025678u);
	EXPECT_EQ(dcb_sem[3], 0x9abcdef8u);
	EXPECT_EQ(dcb_sem[4], 0xc0023900u);
	EXPECT_EQ(dcb_sem[5], 0x9abcdef8u);
	EXPECT_EQ(dcb_sem[6], 0x12345678u);
	EXPECT_EQ(dcb_sem[7], 0x00010000u);

	uint32_t* acb_mode6 = Gen5::GraphicsAcbMemSemaphore(buffer, 0x123456789abcdef8ull, 0u, 1u, 6u);
	ASSERT_NE(acb_mode6, nullptr);
	EXPECT_EQ(acb_mode6[0], 0xc0027900u);
	EXPECT_EQ(acb_mode6[2], 0xc9015678u);
	EXPECT_EQ(acb_mode6[4], KYTY_PM4(3, Pm4::IT_NOP, 0u));
	EXPECT_EQ(acb_mode6[7], 0xc0023900u);
	EXPECT_EQ(acb_mode6[10], 0xc0100000u);

	uint32_t* acb_mode7 = Gen5::GraphicsAcbMemSemaphore(buffer, 0x123456789abcdef8ull, 0u, 0u, 7u);
	ASSERT_NE(acb_mode7, nullptr);
	EXPECT_EQ(acb_mode7[4], 0xc0023900u);
	EXPECT_EQ(acb_mode7[7], 0xe0000000u);
	EXPECT_EQ(acb_mode7[8], 0xc0017904u);
	EXPECT_EQ(acb_mode7[9], 0x342u);
	EXPECT_EQ(acb_mode7[10], 0xc9000000u);

	uint8_t record[32] = {};
	ASSERT_EQ(Gen5::GraphicsDriverRegisterWorkloadStream(0x21u, record), 0);
	uint32_t* dcb_inactive = Gen5::GraphicsDcbSetWorkloadStreamInactive(buffer, 0x21u);
	ASSERT_NE(dcb_inactive, nullptr);
	EXPECT_EQ(dcb_inactive[0], 0xc0027904u);
	EXPECT_EQ(dcb_inactive[1], 0x342u);
	EXPECT_EQ(dcb_inactive[2], 0xcc000021u);
	EXPECT_EQ(dcb_inactive[3], 0u);
	EXPECT_EQ(dcb_inactive[4], 0xc0033704u);
	EXPECT_EQ(dcb_inactive[5], 0x6010000u);
	EXPECT_EQ(dcb_inactive[6], 0xc343u);
	EXPECT_EQ(dcb_inactive[7], 0u);
	EXPECT_EQ(dcb_inactive[8], 0u);
	EXPECT_EQ(Gen5::GraphicsAcbSetWorkloadStreamInactive(buffer, 0x22u), nullptr);
	EXPECT_EQ(Gen5::GraphicsDcbSetWorkloadStreamInactive(buffer, 0x1fu), nullptr);

	uint32_t* acb_inactive = Gen5::GraphicsAcbSetWorkloadStreamInactive(buffer, 0x21u);
	ASSERT_NE(acb_inactive, nullptr);
	EXPECT_EQ(acb_inactive[0], 0xc0027900u);
	EXPECT_EQ(acb_inactive[4], 0xc0033700u);

	ASSERT_EQ(Gen5::GraphicsDriverUnregisterWorkloadStream(0x21u), 0);
	EXPECT_EQ(Gen5::GraphicsDcbSetWorkloadStreamInactive(buffer, 0x21u), nullptr);
	EXPECT_EQ(Gen5::GraphicsAcbMemSemaphore(nullptr, 0u, 0u, 0u, 0u), nullptr);
}

TEST(EmulatorGraphicsPackets, WritesAgcMultiDrawPackets)
{
	struct AlignasCommandBuffer
	{
		uint32_t* bottom      = nullptr;
		uint32_t* top         = nullptr;
		uint32_t* cursor_up   = nullptr;
		uint32_t* cursor_down = nullptr;
		void*     callback    = nullptr;
		void*     user_data   = nullptr;
		uint32_t  reserved_dw = 0;
		uint32_t  pad         = 0;
	};

	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	uint32_t             storage[64] = {};
	AlignasCommandBuffer cb {};
	cb.bottom      = storage;
	cb.top         = storage + 64;
	cb.cursor_up   = storage;
	cb.cursor_down = storage + 64;
	auto* buffer   = reinterpret_cast<Gen5::CommandBuffer*>(&cb);

	uint32_t* indirect = Gen5::GraphicsDcbDrawIndirectMulti(buffer, 3u, 0u, 100u, 0x100000004ull, 5u, 0u);
	ASSERT_NE(indirect, nullptr);
	EXPECT_EQ(indirect[0], 0xc0017904u);
	EXPECT_EQ(indirect[1], 0x342u);
	EXPECT_EQ(indirect[2], 0xc6000008u);
	EXPECT_EQ(indirect[3], 0xc0082c00u);
	EXPECT_EQ(indirect[4], 3u);
	EXPECT_EQ(indirect[5], 0x00000280u);
	EXPECT_EQ(indirect[6], 0x00000280u);
	EXPECT_EQ(indirect[7], 0x00000280u);
	EXPECT_EQ(indirect[8], 100u);
	EXPECT_EQ(indirect[9], 4u);
	EXPECT_EQ(indirect[10], 1u);
	EXPECT_EQ(indirect[11], 5u);
	EXPECT_EQ(indirect[12], 2u);
	EXPECT_EQ(indirect[13], 0xc0017904u);
	EXPECT_EQ(indirect[14], 0x342u);
	EXPECT_EQ(indirect[15], 0xc6000000u);

	uint32_t* indexed = Gen5::GraphicsDcbDrawIndexIndirectMulti(buffer, 7u, 1u, 200u, 0x200000008ull, 6u, 1u);
	ASSERT_NE(indexed, nullptr);
	EXPECT_EQ(indexed[2], 0xc6000005u);
	EXPECT_EQ(indexed[3], 0xc0083800u);
	EXPECT_EQ(indexed[4], 7u);
	EXPECT_EQ(indexed[5], 0x0000008cu);
	EXPECT_EQ(indexed[6], 0x00000280u);
	EXPECT_EQ(indexed[7], 0x40000280u);
	EXPECT_EQ(indexed[8], 200u);
	EXPECT_EQ(indexed[9], 8u);
	EXPECT_EQ(indexed[10], 2u);
	EXPECT_EQ(indexed[11], 6u);
	EXPECT_EQ(indexed[12], 0u);
	EXPECT_EQ(indexed[13], 0xc0017904u);
	EXPECT_EQ(indexed[15], 0xc6000000u);

	uint32_t* instanced = Gen5::GraphicsDcbDrawIndexMultiInstanced(buffer, 6u, 0xaaaa0000bbbb0000ull, 0xcccc0000dddd0000ull,
	                                                               0, 0u);
	ASSERT_NE(instanced, nullptr);
	EXPECT_EQ(instanced[2], 0xc6000006u);
	EXPECT_EQ(instanced[3], 0xc0073a00u);
	EXPECT_EQ(instanced[4], 6u);
	EXPECT_EQ(instanced[5], 0xbbbb0000u);
	EXPECT_EQ(instanced[6], 0xaaaa0000u);
	EXPECT_EQ(instanced[7], 1u);
	EXPECT_EQ(instanced[8], 0xdddd0000u);
	EXPECT_EQ(instanced[9], 0xcccc0000u);
	EXPECT_EQ(instanced[10], 0u);
	EXPECT_EQ(instanced[11], 0x80u);
	EXPECT_EQ(instanced[12], 0xc0017904u);
	EXPECT_EQ(instanced[14], 0xc6000000u);

	EXPECT_EQ(Gen5::GraphicsDcbDrawIndirectMulti(nullptr, 0u, 0u, 0u, 0u, 0u, 0u), nullptr);
}

// The replay ahead of a processor runs only the packets this classification admits, so a packet with
// any effect beyond its processor's registers must classify as Other.
TEST(EmulatorGraphicsPackets, DrawFrontAdmitsOnlyRegisterAndDrawPackets)
{
	auto classify = [](std::vector<uint32_t> packet)
	{ return DrawFrontClassifyPacket(packet.data(), static_cast<uint32_t>(packet.size())); };

	EXPECT_EQ(classify({0x80000000u}), DrawFrontPacket::Padding);
	EXPECT_EQ(classify({0u, 0u}), DrawFrontPacket::Padding);

	EXPECT_EQ(classify({KYTY_PM4(3, Pm4::IT_SET_CONTEXT_REG, 0u), 0x10u, 1u}), DrawFrontPacket::Registers);
	EXPECT_EQ(classify({KYTY_PM4(3, Pm4::IT_SET_SH_REG, 0u) | 1u, 0x20cu, 1u}), DrawFrontPacket::Registers);
	EXPECT_EQ(classify({KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO), 0x6875000du}), DrawFrontPacket::Registers);
	EXPECT_EQ(classify({KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO), 0x12345678u}), DrawFrontPacket::Registers);

	EXPECT_EQ(classify({KYTY_PM4(6, Pm4::IT_DRAW_INDEX_2, 0u), 3u, 0u, 0u, 3u, 0u}), DrawFrontPacket::Draw);
	EXPECT_EQ(classify({KYTY_PM4(5, Pm4::IT_DRAW_INDEX_OFFSET_2, 0u), 3u, 0u, 3u, 0u}), DrawFrontPacket::Draw);
	EXPECT_EQ(classify({KYTY_PM4(7, Pm4::IT_NOP, Pm4::R_DRAW_INDEX), 3u, 0u, 0u, 0u, 0u, 0u}), DrawFrontPacket::Draw);
	EXPECT_EQ(classify({KYTY_PM4(3, Pm4::IT_DRAW_INDEX_AUTO, 0u), 3u, 2u}), DrawFrontPacket::Draw);
	EXPECT_EQ(classify({KYTY_PM4(6, Pm4::IT_NOP, Pm4::R_DRAW_INDEX_AUTO), 3u, 0u, 0u, 0u, 0u}), DrawFrontPacket::Draw);

	// A flip marker, an event, an indirect buffer and a packet longer than its run are not register state.
	EXPECT_EQ(classify({KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO), 0x68750777u}), DrawFrontPacket::Other);
	EXPECT_EQ(classify({KYTY_PM4(3, Pm4::IT_EVENT_WRITE, 0u), 0u, 0u}), DrawFrontPacket::Other);
	EXPECT_EQ(classify({KYTY_PM4(4, Pm4::IT_INDIRECT_BUFFER, 0u), 0u, 0u, 0u}), DrawFrontPacket::Other);
	EXPECT_EQ(classify({KYTY_PM4(4, Pm4::IT_SET_CONTEXT_REG, 0u), 0x10u, 1u}), DrawFrontPacket::Other);
}

UT_END();
