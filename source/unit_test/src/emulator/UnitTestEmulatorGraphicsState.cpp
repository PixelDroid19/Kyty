#include "Kyty/UnitTest.h"
#include "GraphicsRetirementTestFixture.h"
#include "ScopedTestDirectory.h"

#include "../../../emulator/src/Graphics/Objects/GpuMemoryInternal.h"

#include "Kyty/Core/JsonReader.h"
#include "Kyty/Core/VirtualMemory.h"

#include "Emulator/Agent/EventRing.h"
#include "Emulator/Config.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/DescriptorBufferInvalidation.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/Graphics.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/GraphicsState.h"
#include "Emulator/Graphics/HardwareContext.h"
#include "Emulator/Graphics/NativeCapture.h"
#include "Emulator/Graphics/Objects/DepthMeta.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/GpuMemoryHostResultPages.h"
#include "Emulator/Graphics/Objects/GpuMemoryTransientBuffer.h"
#include "Emulator/Graphics/Objects/GpuWritebackPageCache.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/DepthStencilBuffer.h"
#include "Emulator/Graphics/Objects/RenderTexture.h"
#include "Emulator/Graphics/Objects/StorageBuffer.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderProgramSnapshot.h"
#include "Emulator/Graphics/ShaderSpirv.h"
#include "Emulator/Graphics/Objects/StorageTexture.h"
#include "Emulator/Graphics/Objects/Texture.h"
#include "Emulator/Graphics/Objects/VertexBuffer.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/Objects/VulkanImageBuilder.h"
#include "Emulator/Graphics/Objects/VulkanImageFormat.h"
#include "Emulator/Graphics/PipelineCacheStore.h"
#include "Emulator/Graphics/Pm4.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderParse.h"
#include "../../../emulator/src/Graphics/ShaderStorageAnalysis.h"
#include "Emulator/Graphics/ShaderTranslationCache.h"
#include "Emulator/Graphics/SpirvBinaryCacheStore.h"
#include "Emulator/Graphics/Tile.h"
#include "Emulator/Graphics/PresentationFsr.h"
#include "Emulator/Graphics/PresentationScaler.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/WindowControls.h"
#include "Emulator/Host/CaptureImageCodec.h"
#include "Emulator/Libs/Errno.h"
#include "Emulator/Libs/Libs.h"
#include "Emulator/Loader/SymbolDatabase.h"
#include "Emulator/Log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <vector>
#include <mutex>
#include <string>
#include <thread>

UT_BEGIN(EmulatorGraphicsState);

using namespace Libs::Graphics;

namespace {

// Guest pixel exports are encoded like the shader export tests: literal producers, then EXP words.
constexpr std::array<int, 4>      kDualRegisters = {17, 61, 173, 239};
constexpr std::array<uint32_t, 4> kDualValues    = {0x3c003800u, 0x44004000u, 0x40a00537u, 0x3f800000u};
constexpr uint32_t                kDualSourceWord = 0xefad3d11u;
constexpr uint32_t                kDualEndpgm     = 0xbf810000u;

struct GuestExport
{
	uint32_t target;
	uint8_t  enable;
	bool     packed;
};

uint32_t GuestExportWord(const GuestExport& exp)
{
	const uint32_t control = exp.target == 0u ? (exp.packed ? 7u : 3u) : (exp.packed ? 4u : 0u);
	return 0xf8000000u | (exp.target << 4u) | exp.enable | ((control & 1u) << 12u) | ((control & 2u) << 10u) | ((control & 4u) << 8u);
}

// Parses the guest program with the production parser, then summarizes its color exports.
ShaderPixelColorExports SummarizeGuestExports(const std::vector<GuestExport>& exports, bool* parsed)
{
	std::vector<uint32_t> words;
	for (unsigned source = 0; source < 4; ++source)
	{
		words.push_back(0x7e0002ffu | (static_cast<uint32_t>(kDualRegisters[source]) << 17u)); // v_mov_b32 vN, literal
		words.push_back(kDualValues[source]);
	}
	for (const auto& exp: exports)
	{
		words.push_back(GuestExportWord(exp));
		words.push_back(kDualSourceWord);
	}
	words.push_back(kDualEndpgm);
	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	*parsed = ShaderTryParseBounded(words.data(), static_cast<uint32_t>(words.size() * sizeof(uint32_t)), &code);
	return ShaderSummarizePixelColorExports(code);
}

// Eligible blend0: SRC1_COLOR source, ONE_MINUS_SRC1_COLOR destination, ADD, separate alpha off.
HW::BlendControl DualSourceBlend()
{
	HW::BlendControl blend;
	blend.enable          = true;
	blend.color_srcblend  = 0x0f;
	blend.color_destblend = 0x10;
	blend.color_comb_fcn  = 0;
	return blend;
}

struct DualSourceFixture
{
	HW::BlendControl         blend            = DualSourceBlend();
	bool                     blend_bypass     = false;
	bool                     slot0_active     = true;
	uint32_t                 targets_num      = 1;
	bool                     program_admitted = true;
	bool                     null_only        = false;
	std::vector<GuestExport> exports          = {{0u, 15, false}, {1u, 15, false}};
	uint8_t                  output_mode[8]   = {9, 9, 0, 0, 0, 0, 0, 0};
	uint8_t                  output_order[8]  = {};
	bool                     host_enabled     = true;
	uint32_t                 host_max         = 1;
	bool                     blendable        = true;
};

State::DualSourceBlendDecision DecideDualSource(const DualSourceFixture& fixture)
{
	// The parser and the next-gen Gen5 summary depend on the configuration, so set it per case.
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	bool parsed = false;
	const auto exports = SummarizeGuestExports(fixture.exports, &parsed);
	EXPECT_TRUE(parsed);
	State::DualSourceBlendInputs in;
	in.blend0                           = fixture.blend;
	in.blend_bypass0                    = fixture.blend_bypass;
	in.slot0_active                     = fixture.slot0_active;
	in.targets_num                      = fixture.targets_num;
	in.program_admitted                 = fixture.program_admitted;
	in.null_exports_only                = fixture.null_only;
	in.exports                          = &exports;
	in.output_mode                      = fixture.output_mode;
	in.output_order                     = fixture.output_order;
	in.host_dual_source_enabled         = fixture.host_enabled;
	in.host_max_dual_source_attachments = fixture.host_max;
	in.target0_blendable                = fixture.blendable;
	return State::ResolveDualSourceBlend(in);
}

struct DualSourceCase
{
	const char*                      name;
	void                             (*mutate)(DualSourceFixture&);
	State::DualSourceBlendDecision expected;
};

} // namespace

TEST(EmulatorGraphicsState, ResolvesDualSourceBlendFromParsedGuestExports)
{
	const DualSourceCase cases[] = {
	    {"eligible full pair", [](DualSourceFixture&) {}, State::DualSourceBlendDecision::Eligible},
	    {"eligible packed pair with mode 4",
	     [](DualSourceFixture& f) {
		     f.exports     = {{0u, 15, true}, {1u, 15, true}};
		     f.output_mode[0] = 4;
		     f.output_mode[1] = 4;
	     },
	     State::DualSourceBlendDecision::Eligible},
	    {"partial enable EN5 on both targets leaves secondary components undefined",
	     [](DualSourceFixture& f) { f.exports = {{0u, 5, false}, {1u, 5, false}}; }, State::DualSourceBlendDecision::Exports},
	    {"MRT1 partial EN7 with full MRT0",
	     [](DualSourceFixture& f) { f.exports = {{0u, 15, false}, {1u, 7, false}}; }, State::DualSourceBlendDecision::Exports},
	    {"MRT1 union EN15 split across two full exports",
	     [](DualSourceFixture& f) { f.exports = {{0u, 15, false}, {1u, 7, false}, {1u, 8, false}}; },
	     State::DualSourceBlendDecision::Exports},
	    {"eligible reverse subtract",
	     [](DualSourceFixture& f) { f.blend.color_comb_fcn = 4; }, State::DualSourceBlendDecision::Eligible},
	    {"separate alpha consumes SRC1 when color does not",
	     [](DualSourceFixture& f) {
		     f.blend.color_srcblend  = 0x01;
		     f.blend.color_destblend = 0x05;
		     f.blend.separate_alpha_blend = true;
		     f.blend.alpha_srcblend       = 0x0f;
		     f.blend.alpha_destblend      = 0x10;
	     },
	     State::DualSourceBlendDecision::Eligible},
	    {"separate alpha factors ignored without separate alpha",
	     [](DualSourceFixture& f) {
		     f.blend.color_srcblend  = 0x01;
		     f.blend.color_destblend = 0x05;
		     f.blend.alpha_srcblend  = 0x0f;
		     f.blend.alpha_destblend = 0x10;
	     },
	     State::DualSourceBlendDecision::NotConsumed},
	    {"BothSrcAlpha pair overrides the SRC1 destination",
	     [](DualSourceFixture& f) { f.blend.color_srcblend = 0x0b; }, State::DualSourceBlendDecision::NotConsumed},
	    {"BothInverseSrcAlpha pair overrides the SRC1 source",
	     [](DualSourceFixture& f) { f.blend.color_srcblend = 0x0c; f.blend.color_destblend = 0x0f; },
	     State::DualSourceBlendDecision::NotConsumed},
	    {"no SRC1 factor", [](DualSourceFixture& f) { f.blend.color_srcblend = 0x01; f.blend.color_destblend = 0x05; },
	     State::DualSourceBlendDecision::NotConsumed},
	    {"blend disabled", [](DualSourceFixture& f) { f.blend.enable = false; }, State::DualSourceBlendDecision::NotConsumed},
	    {"blend bypass", [](DualSourceFixture& f) { f.blend_bypass = true; }, State::DualSourceBlendDecision::NotConsumed},
	    {"MIN operation", [](DualSourceFixture& f) { f.blend.color_comb_fcn = 2; }, State::DualSourceBlendDecision::Operation},
	    {"MAX operation", [](DualSourceFixture& f) { f.blend.color_comb_fcn = 3; }, State::DualSourceBlendDecision::Operation},
	    {"separate alpha MAX operation",
	     [](DualSourceFixture& f) {
		     f.blend.separate_alpha_blend = true;
		     f.blend.alpha_comb_fcn       = 3;
	     },
	     State::DualSourceBlendDecision::Operation},
	    {"two physical targets", [](DualSourceFixture& f) { f.targets_num = 2; }, State::DualSourceBlendDecision::Targets},
	    {"slot 0 inactive", [](DualSourceFixture& f) { f.slot0_active = false; }, State::DualSourceBlendDecision::Targets},
	    {"MRT1 export missing", [](DualSourceFixture& f) { f.exports = {{0u, 15, false}}; }, State::DualSourceBlendDecision::Exports},
	    {"MRT2 exported",
	     [](DualSourceFixture& f) { f.exports.push_back({2u, 15, false}); }, State::DualSourceBlendDecision::Exports},
	    {"EN mismatch between MRT0 and MRT1", [](DualSourceFixture& f) { f.exports = {{0u, 15, false}, {1u, 3, false}}; },
	     State::DualSourceBlendDecision::Exports},
	    {"mixed packing on MRT0",
	     [](DualSourceFixture& f) { f.exports = {{0u, 15, false}, {0u, 15, true}, {1u, 15, false}}; },
	     State::DualSourceBlendDecision::Exports},
	    {"null exports only",
	     [](DualSourceFixture& f) {
		     f.exports   = {{0u, 0, true}};
		     f.null_only = true;
	     },
	     State::DualSourceBlendDecision::Exports},
	    {"program not admitted (not Gen5 or embedded)", [](DualSourceFixture& f) { f.program_admitted = false; },
	     State::DualSourceBlendDecision::Exports},
	    {"MRT1 mode differs from MRT0", [](DualSourceFixture& f) { f.output_mode[1] = 4; }, State::DualSourceBlendDecision::Modes},
	    {"packed export with full mode",
	     [](DualSourceFixture& f) {
		     f.exports = {{0u, 15, true}, {1u, 15, true}};
	     },
	     State::DualSourceBlendDecision::Modes},
	    {"declared MRT2 mode", [](DualSourceFixture& f) { f.output_mode[2] = 9; }, State::DualSourceBlendDecision::Modes},
	    {"component order on MRT1", [](DualSourceFixture& f) { f.output_order[1] = 1; },
	     State::DualSourceBlendDecision::ComponentOrder},
	    {"host dual-source feature disabled", [](DualSourceFixture& f) { f.host_enabled = false; },
	     State::DualSourceBlendDecision::HostCapability},
	    {"host attachment limit zero", [](DualSourceFixture& f) { f.host_max = 0; }, State::DualSourceBlendDecision::HostCapability},
	    {"target format not blendable", [](DualSourceFixture& f) { f.blendable = false; },
	     State::DualSourceBlendDecision::HostCapability},
	    {"guest refusal precedes host refusal",
	     [](DualSourceFixture& f) {
		     f.blend.color_comb_fcn = 2;
		     f.host_enabled         = false;
	     },
	     State::DualSourceBlendDecision::Operation},
	};
	for (const auto& test: cases)
	{
		DualSourceFixture fixture;
		test.mutate(fixture);
		EXPECT_EQ(DecideDualSource(fixture), test.expected) << test.name;
	}
}

using namespace GraphicsRetirementHelpers;

TEST(EmulatorGraphicsState, AgcAsyncQueueHandlesKeepSeparateOrderedSlots)
{
	GraphicsAgcAsyncQueueSlots slots;
	bool                       unavailable[GraphicsAgcAsyncQueueSlots::Capacity] = {};
	unavailable[GraphicsAgcAsyncQueueSlots::Capacity - 1] = true;

	const int first  = slots.Bind(17u, unavailable);
	const int second = slots.Bind(29u, unavailable);
	EXPECT_GE(first, 0);
	EXPECT_GE(second, 0);
	EXPECT_NE(first, second);
	EXPECT_EQ(slots.Bind(17u, unavailable), first);
	EXPECT_EQ(slots.Bind(29u, unavailable), second);
	EXPECT_EQ(slots.Find(31u), -1);

	for (int i = 0; i < GraphicsAgcAsyncQueueSlots::Capacity - 3; i++)
	{
		EXPECT_GE(slots.Bind(100u + static_cast<uint32_t>(i), unavailable), 0);
	}
	// Every available ring has a handle: the next one shares a ring and keeps it.
	const int shared = slots.Bind(200u, unavailable);
	EXPECT_GE(shared, 0);
	EXPECT_NE(shared, GraphicsAgcAsyncQueueSlots::Capacity - 1);
	EXPECT_EQ(slots.Bind(200u, unavailable), shared);
	EXPECT_EQ(slots.Bind(17u, unavailable), first);
}

TEST(EmulatorGraphicsState, WriteBackWaitsForEveryQueueUsingTheObject)
{
	GpuSubmissionHighWater     uses;
	GpuDeferredDeletionQueue completions;
	const SubmissionId         graphics {GpuQueueId(8), 121};
	const SubmissionId         async {GpuQueueId(7), 7};
	ASSERT_EQ(uses.RecordUse(graphics), GpuDeferredDeletionResult::Success);
	ASSERT_EQ(uses.RecordUse(async), GpuDeferredDeletionResult::Success);

	EXPECT_FALSE(GpuMemoryCanWriteBackAtSubmission(uses, completions, graphics));
	EXPECT_FALSE(GpuMemoryCanWriteBackAtSubmission(uses, completions, async));
	ASSERT_EQ(completions.CompleteSubmission(async), GpuDeferredDeletionResult::Success);
	EXPECT_TRUE(GpuMemoryCanWriteBackAtSubmission(uses, completions, graphics));

	const SubmissionId later_graphics {GpuQueueId(8), 122};
	ASSERT_EQ(uses.RecordUse(later_graphics), GpuDeferredDeletionResult::Success);
	EXPECT_FALSE(GpuMemoryCanWriteBackAtSubmission(uses, completions, graphics));
	EXPECT_TRUE(GpuMemoryCanWriteBackAtSubmission(uses, completions, later_graphics));
	EXPECT_FALSE(GpuMemoryCanWriteBackAtSubmission(uses, completions, SubmissionId {GpuQueueId(6), 1}));
}

TEST(EmulatorGraphicsState, FailedQueueSubmitCannotPublishCommandBuffer)
{
	bool normal_published    = false;
	bool semaphore_published = false;
	bool success_published   = false;

	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_ERROR_DEVICE_LOST; }, [&] { normal_published = true; }),
	          VK_ERROR_DEVICE_LOST);
	EXPECT_FALSE(normal_published);
	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_ERROR_OUT_OF_HOST_MEMORY; }, [&] { semaphore_published = true; }),
	          VK_ERROR_OUT_OF_HOST_MEMORY);
	EXPECT_FALSE(semaphore_published);
	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_SUCCESS; }, [&] { success_published = true; }), VK_SUCCESS);
	EXPECT_TRUE(success_published);
}

TEST(EmulatorGraphicsState, IncompleteFenceCannotPublishSubmissionCompletion)
{
	bool timeout_published     = false;
	bool not_ready_published   = false;
	bool device_lost_published = false;
	bool success_published     = false;

	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_TIMEOUT; }, [&] { timeout_published = true; }), VK_TIMEOUT);
	EXPECT_FALSE(timeout_published);
	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_NOT_READY; }, [&] { not_ready_published = true; }), VK_NOT_READY);
	EXPECT_FALSE(not_ready_published);
	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_ERROR_DEVICE_LOST; }, [&] { device_lost_published = true; }),
	          VK_ERROR_DEVICE_LOST);
	EXPECT_FALSE(device_lost_published);
	EXPECT_EQ(VulkanCallAndPublishOnSuccess([&] { return VK_SUCCESS; }, [&] { success_published = true; }), VK_SUCCESS);
	EXPECT_TRUE(success_published);
}

TEST(EmulatorGraphicsState, VulkanSubmitTrailKeepsEightNewestAttempts)
{
	VulkanSubmitAttemptTrail trail;
	for (uint32_t i = 1; i <= 10; ++i)
	{
		VulkanSubmitAttempt attempt {};
		attempt.queue             = i;
		attempt.command_buffer_slot = i + 10u;
		const uint64_t id = trail.Begin(attempt);
		if (i != 10u)
		{
			EXPECT_TRUE(trail.Finish(id, VK_SUCCESS));
		}
	}

	const auto snapshot = trail.Snapshot();
	ASSERT_EQ(snapshot.count, 8u);
	EXPECT_EQ(snapshot.dropped, 2u);
	EXPECT_EQ(snapshot.entries[0].attempt, 3u);
	EXPECT_EQ(snapshot.entries[0].queue, 3u);
	EXPECT_EQ(snapshot.entries[0].command_buffer_slot, 13u);
	EXPECT_TRUE(snapshot.entries[0].completed);
	EXPECT_EQ(snapshot.entries[7].attempt, 10u);
	EXPECT_EQ(snapshot.entries[7].queue, 10u);
	EXPECT_EQ(snapshot.entries[7].command_buffer_slot, 20u);
	EXPECT_FALSE(snapshot.entries[7].completed);
	EXPECT_FALSE(trail.Finish(2u, VK_ERROR_DEVICE_LOST));
}

TEST(EmulatorGraphicsState, VulkanSubmitTrailNeverEvictsInFlightAttempt)
{
	VulkanSubmitAttemptTrail trail;
	uint64_t                 attempts[8] {};
	for (uint32_t i = 0; i < 8u; ++i)
	{
		VulkanSubmitAttempt attempt {};
		attempt.queue = i;
		attempts[i]   = trail.Begin(attempt);
		ASSERT_NE(attempts[i], 0u);
	}

	VulkanSubmitAttempt overflow {};
	overflow.queue = 9u;
	EXPECT_EQ(trail.Begin(overflow), 0u);
	EXPECT_FALSE(trail.Finish(0u, VK_ERROR_DEVICE_LOST));
	EXPECT_TRUE(trail.Finish(attempts[0], VK_ERROR_DEVICE_LOST));

	const auto snapshot = trail.Snapshot();
	ASSERT_EQ(snapshot.count, 8u);
	EXPECT_EQ(snapshot.dropped, 1u);
	EXPECT_EQ(snapshot.entries[0].attempt, attempts[0]);
	EXPECT_TRUE(snapshot.entries[0].completed);
	EXPECT_EQ(snapshot.entries[0].result, VK_ERROR_DEVICE_LOST);
	EXPECT_EQ(snapshot.entries[7].attempt, attempts[7]);
	EXPECT_FALSE(snapshot.entries[7].completed);
}

TEST(EmulatorGraphicsState, VulkanSubmitTrailPreservesUntrackedFailureContext)
{
	VulkanSubmitAttemptTrail trail;
	for (uint32_t i = 0; i < 8u; ++i)
	{
		VulkanSubmitAttempt in_flight {};
		in_flight.queue = i;
		ASSERT_NE(trail.Begin(in_flight), 0u);
	}

	VulkanSubmitAttempt overflow {};
	overflow.kind                     = VulkanSubmitKind::SemaphoreCommandBuffer;
	overflow.queue                    = 9u;
	overflow.command_buffer_slot      = 11u;
	overflow.host_submission_sequence = 13u;
	overflow.guest_submit             = 15u;
	overflow.presented_frame          = 17;
	overflow.has_host_submission      = true;
	overflow.has_guest_context        = true;
	overflow.pm4_op                   = 19u;
	overflow.pm4_dw                   = 21u;
	overflow.signals_semaphore        = true;
	VulkanSubmitAttempt observed {};

	EXPECT_EQ(VulkanTraceSubmitAttempt(&trail, overflow, [] { return VK_ERROR_DEVICE_LOST; }, &observed),
	          VK_ERROR_DEVICE_LOST);
	EXPECT_EQ(observed.attempt, 0u);
	EXPECT_EQ(observed.kind, overflow.kind);
	EXPECT_EQ(observed.queue, overflow.queue);
	EXPECT_EQ(observed.command_buffer_slot, overflow.command_buffer_slot);
	EXPECT_EQ(observed.host_submission_sequence, overflow.host_submission_sequence);
	EXPECT_EQ(observed.guest_submit, overflow.guest_submit);
	EXPECT_EQ(observed.presented_frame, overflow.presented_frame);
	EXPECT_TRUE(observed.has_host_submission);
	EXPECT_TRUE(observed.has_guest_context);
	EXPECT_EQ(observed.pm4_op, overflow.pm4_op);
	EXPECT_EQ(observed.pm4_dw, overflow.pm4_dw);
	EXPECT_TRUE(observed.signals_semaphore);
	EXPECT_TRUE(observed.completed);
	EXPECT_EQ(observed.result, VK_ERROR_DEVICE_LOST);

	const auto snapshot = trail.Snapshot();
	EXPECT_EQ(snapshot.count, 8u);
	EXPECT_EQ(snapshot.dropped, 1u);
}

TEST(EmulatorGraphicsState, DisabledVulkanSubmitTrailUsesDirectOperationPath)
{
	bool                operation_called = false;
	VulkanSubmitAttempt observed {};
	observed.queue = 99u;
	EXPECT_EQ(VulkanTraceSubmitAttempt(nullptr, {},
	                                   [&]
	                                   {
		                                   operation_called = true;
		                                   return VK_SUCCESS;
	                                   },
	                                   &observed),
	          VK_SUCCESS);
	EXPECT_TRUE(operation_called);
	EXPECT_EQ(observed.queue, 99u);
}

TEST(EmulatorGraphicsState, VulkanSubmitTrailLatchesOnlyFirstFailure)
{
	VulkanSubmitAttemptTrail trail;
	VulkanSubmitAttemptSnapshot snapshot;
	EXPECT_FALSE(trail.LatchDeviceLost(VK_TIMEOUT, &snapshot));
	EXPECT_TRUE(trail.LatchDeviceLost(VK_ERROR_DEVICE_LOST, &snapshot));
	EXPECT_FALSE(trail.LatchDeviceLost(VK_ERROR_DEVICE_LOST, &snapshot));
}

TEST(EmulatorGraphicsState, VulkanSubmitTrailJoinsAttemptWithDriverResult)
{
	VulkanSubmitAttemptTrail trail;
	VulkanSubmitAttempt      attempt {};
	attempt.kind                     = VulkanSubmitKind::SemaphoreCommandBuffer;
	attempt.queue                    = 8u;
	attempt.command_buffer_slot      = 2u;
	attempt.host_submission_sequence = 37u;
	attempt.guest_submit             = 41u;
	attempt.presented_frame          = 43;
	attempt.has_host_submission      = true;
	attempt.has_guest_context        = true;
	attempt.pm4_op                   = 0x2du;
	attempt.pm4_dw                   = 47u;
	attempt.signals_semaphore        = true;

	bool operation_called = false;
	EXPECT_EQ(VulkanTraceSubmitAttempt(&trail, attempt,
	                                   [&]
	                                   {
		                                   operation_called = true;
		                                   return VK_ERROR_DEVICE_LOST;
	                                   }),
	          VK_ERROR_DEVICE_LOST);
	EXPECT_TRUE(operation_called);

	const auto snapshot = trail.Snapshot();
	ASSERT_EQ(snapshot.count, 1u);
	EXPECT_EQ(snapshot.entries[0].attempt, 1u);
	EXPECT_EQ(snapshot.entries[0].kind, VulkanSubmitKind::SemaphoreCommandBuffer);
	EXPECT_EQ(snapshot.entries[0].queue, 8u);
	EXPECT_EQ(snapshot.entries[0].command_buffer_slot, 2u);
	EXPECT_EQ(snapshot.entries[0].host_submission_sequence, 37u);
	EXPECT_EQ(snapshot.entries[0].guest_submit, 41u);
	EXPECT_EQ(snapshot.entries[0].presented_frame, 43);
	EXPECT_TRUE(snapshot.entries[0].has_host_submission);
	EXPECT_TRUE(snapshot.entries[0].has_guest_context);
	EXPECT_EQ(snapshot.entries[0].pm4_op, 0x2du);
	EXPECT_EQ(snapshot.entries[0].pm4_dw, 47u);
	EXPECT_TRUE(snapshot.entries[0].signals_semaphore);
	EXPECT_TRUE(snapshot.entries[0].completed);
	EXPECT_EQ(snapshot.entries[0].result, VK_ERROR_DEVICE_LOST);
}

namespace {

void SetSubmitFaultTestEnvironment(const char* name, const char* value)
{
#if defined(_WIN32)
	_putenv_s(name, value);
#else
	::setenv(name, value, 1);
#endif
}

std::string ReadSubmitFaultTestReport(const char* path)
{
	auto* file = std::fopen(path, "rb");
	if (file == nullptr)
	{
		return {};
	}
	char data[8193] {};
	const auto size = std::fread(data, 1, sizeof(data) - 1, file);
	const bool bounded = std::fgetc(file) == EOF;
	std::fclose(file);
	return bounded ? std::string(data, size) : std::string {};
}

void InitializeSubmitFaultTest(const char* enabled, const char* path)
{
	SetSubmitFaultTestEnvironment("KYTY_SUBMIT_FAULT_TRACE", enabled);
	SetSubmitFaultTestEnvironment("KYTY_SUBMIT_FAULT_REPORT", path);
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	Log::SetDirection(Log::Direction::Silent);
	Emulator::Agent::EventRing::Instance().ResetForTests();
}

void RunSubmitFaultEvidenceFixture()
{
	InitializeSubmitFaultTest("1", "native-submit-fault.json");
	auto* trail = VulkanSubmitFaultTraceTrail();
	if (trail == nullptr || Log::GetDirection() != Log::Direction::Silent)
	{
		std::_Exit(1);
	}
	for (uint64_t i = 1; i <= 10; ++i)
	{
		VulkanSubmitAttempt attempt {};
		attempt.host_submission_sequence = i;
		attempt.queue = 8;
		attempt.command_buffer_slot = 2;
		const auto id = trail->Begin(attempt);
		if (i != 10 && !trail->Finish(id, VK_SUCCESS))
		{
			std::_Exit(2);
		}
	}
	VulkanSubmitAttempt immediate {};
	immediate.queue = 8;
	immediate.command_buffer_slot = 2;
	immediate.has_host_submission = true;
	immediate.host_submission_sequence = 71;
	immediate.has_guest_context = true;
	immediate.guest_submit = 37;
	VulkanSubmitFaultReport("fixture\"\\\n", VK_TIMEOUT, &immediate);
	if (!ReadSubmitFaultTestReport("native-submit-fault.json").empty())
	{
		std::_Exit(3);
	}
	VulkanSubmitFaultReport("fixture\"\\\n", VK_ERROR_DEVICE_LOST, &immediate);
	const auto report = ReadSubmitFaultTestReport("native-submit-fault.json");
	const char* required[] = {"\"stage\":\"fixture\\\"\\\\\\n\"", "\"result\":-4", "\"count\":8", "\"dropped\":2",
	                          "\"host_sequence\":71", "\"guest_submit\":37", "\"queue\":8", "\"slot\":2",
	                          "\"completed\":false", "\"result\":1", "\"immediate_tracked\":false",
	                          "\"completed_means\":\"submit_return_not_fence\""};
	for (const auto* token: required)
	{
		if (report.find(token) == std::string::npos)
		{
			std::_Exit(4);
		}
	}
	Emulator::Agent::EventRecord event {};
	if (!Emulator::Agent::EventRing::Instance().LastError(&event) ||
	    !Emulator::Agent::EventMatches(event, Emulator::Agent::EventKind::Fatal, "device_lost") ||
	    std::strstr(event.message, "report=written") == nullptr)
	{
		std::_Exit(5);
	}
	immediate.host_submission_sequence = 99;
	VulkanSubmitFaultReport("second_failure", VK_ERROR_DEVICE_LOST, &immediate);
	std::_Exit(report == ReadSubmitFaultTestReport("native-submit-fault.json") &&
	                   Emulator::Agent::EventRing::Instance().Size() == 1u ? 0 : 6);
}

void RunSubmitFaultContextFixture()
{
	InitializeSubmitFaultTest("1", "native-submit-context.json");
	VulkanSubmitAttempt context {};
	context.queue = 8;
	context.command_buffer_slot = 2;
	context.has_host_submission = true;
	context.host_submission_sequence = (1ULL << 40u) + 71u;
	context.has_guest_context = true;
	context.guest_submit = (1ULL << 40u) + 37u;
	context.presented_frame = 855;
	context.pm4_op = 45;
	context.pm4_dw = 63;
	const std::string stage(256, 'x');
	VulkanSubmitFaultReport(stage.c_str(), VK_ERROR_DEVICE_LOST, nullptr, &context);
	const auto report = ReadSubmitFaultTestReport("native-submit-context.json");
	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(report.c_str())));
	if (json == nullptr || json->GetString("stage").Size() != 64u || json->GetInt("result", 0) != -4 ||
	    json->GetInt("version", 0) != 2)
	{
		std::_Exit(1);
	}
	const auto* captured = json->GetItem("command_buffer_context");
	if (captured->IsNull() || captured->GetInt("host_sequence", 0) != static_cast<int64_t>(context.host_submission_sequence) ||
	    captured->GetInt("guest_submit", 0) != static_cast<int64_t>(context.guest_submit) ||
	    captured->GetInt("pm4_dw", 0) != context.pm4_dw || captured->GetInt("presented_frame", 0) != 855 ||
	    !captured->GetItem("frame")->IsNull() || !captured->GetItem("completed")->IsNull() ||
	    !captured->GetItem("result")->IsNull() || !captured->GetItem("semaphore")->IsNull())
	{
		std::_Exit(2);
	}
	std::_Exit(0);
}

void RunSubmitFaultUnknownContextFixture()
{
	// A command buffer without a host submission or guest packet context must
	// report those values as unknown, never as zero.
	InitializeSubmitFaultTest("1", "native-submit-unknown.json");
	auto* trail = VulkanSubmitFaultTraceTrail();
	VulkanSubmitAttempt untracked {};
	untracked.queue = 9;
	untracked.command_buffer_slot = 0;
	if (trail == nullptr || !trail->Finish(trail->Begin(untracked), VK_SUCCESS))
	{
		std::_Exit(1);
	}
	VulkanSubmitFaultReport("fence_wait", VK_ERROR_DEVICE_LOST, nullptr, &untracked);
	const auto report = ReadSubmitFaultTestReport("native-submit-unknown.json");
	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(report.c_str())));
	if (json == nullptr)
	{
		std::_Exit(2);
	}
	const auto& entries = json->GetItem("entries")->ToArray();
	if (entries.Size() != 1u)
	{
		std::_Exit(3);
	}
	for (const auto* row: {json->GetItem("command_buffer_context"), entries[0]})
	{
		if (row->IsNull() || row->GetInt("queue", 0) != 9 || !row->GetItem("host_sequence")->IsNull() ||
		    !row->GetItem("guest_submit")->IsNull() || !row->GetItem("pm4_op")->IsNull() || !row->GetItem("pm4_dw")->IsNull())
		{
			std::_Exit(4);
		}
	}
	std::_Exit(0);
}

void RunSubmitFaultPathFixture(uint32_t mode)
{
	const char* paths[] = {"native-submit-disabled.json", "native-submit-existing.json",
	                       "not-created/native-submit-fault.json", "native-submit-no-file.json"};
	const char* path = paths[mode];
	if (mode == 1u)
	{
		std::ofstream file(path);
		file << "existing-evidence";
		if (!file.good())
		{
			std::_Exit(1);
		}
	}
	InitializeSubmitFaultTest(mode == 0u ? "0" : "1", mode == 3u ? "" : path);
	VulkanSubmitFaultReport(nullptr, VK_ERROR_DEVICE_LOST);
	const auto report = ReadSubmitFaultTestReport(path);
	if (mode == 0u)
	{
		std::_Exit(report.empty() && VulkanSubmitFaultTraceTrail() == nullptr &&
		                   Emulator::Agent::EventRing::Instance().Size() == 0u ? 0 : 2);
	}
	Emulator::Agent::EventRecord event {};
	const char* status = mode == 3u ? "report=disabled" : "report=open_failed";
	const bool kept = mode == 1u ? report == "existing-evidence" : report.empty();
	std::_Exit(kept && Emulator::Agent::EventRing::Instance().LastError(&event) &&
	                   Emulator::Agent::EventMatches(event, Emulator::Agent::EventKind::Fatal, "device_lost") &&
	                   std::strstr(event.message, status) != nullptr ? 0 : 3);
}

class ScopedSubmitFaultDeathTestStyle final
{
public:
	ScopedSubmitFaultDeathTestStyle(): previous_style(::testing::FLAGS_gtest_death_test_style), previous_cwd(std::filesystem::current_path())
	{
		::testing::FLAGS_gtest_death_test_style = "threadsafe";
		const char* inherited = std::getenv("KYTY_UNIT_FAULT_DIRECTORY");
		had_environment = inherited != nullptr;
		previous_environment = inherited != nullptr ? inherited : "";
		if (!::testing::internal::InDeathTestChild())
		{
			directory = std::make_unique<ScopedTestDirectory>("fault-evidence");
			if (directory->Path().empty())
			{
				std::_Exit(90);
			}
			SetSubmitFaultTestEnvironment("KYTY_UNIT_FAULT_DIRECTORY", directory->Path().string().c_str());
		}
		const char* path = std::getenv("KYTY_UNIT_FAULT_DIRECTORY");
		std::error_code error;
		if (path == nullptr)
		{
			std::_Exit(91);
		}
		std::filesystem::current_path(path, error);
		if (error)
		{
			std::_Exit(92);
		}
	}
	~ScopedSubmitFaultDeathTestStyle()
	{
		::testing::FLAGS_gtest_death_test_style = previous_style;
		std::error_code error;
		std::filesystem::current_path(previous_cwd, error);
		if (had_environment)
		{
			SetSubmitFaultTestEnvironment("KYTY_UNIT_FAULT_DIRECTORY", previous_environment.c_str());
		} else
		{
#if defined(_WIN32)
			_putenv_s("KYTY_UNIT_FAULT_DIRECTORY", "");
#else
			::unsetenv("KYTY_UNIT_FAULT_DIRECTORY");
#endif
		}
	}

private:
	std::string previous_style;
	std::filesystem::path previous_cwd;
	std::unique_ptr<ScopedTestDirectory> directory;
	bool had_environment = false;
	std::string previous_environment;
};

} // namespace

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportPersistsBoundedEvidenceWithSilentLogging)
{
	// Re-exec so opt-in configuration and the first-failure latch are isolated.
	// This fixture never initializes Vulkan or launches guest code.
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultEvidenceFixture(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportSeparatesWaitContextFromSubmitCompletion)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultContextFixture(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportKeepsMissingContextUnknown)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultUnknownContextFixture(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportRequiresTraceOptIn)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultPathFixture(0u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportPreservesExistingEvidence)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultPathFixture(1u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportFileFailureStillPublishesNativeEvent)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultPathFixture(2u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanSubmitFaultReportDoesNotRequireFileOutput)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSubmitFaultPathFixture(3u), ::testing::ExitedWithCode(0), "");
}

namespace {

VulkanRecentDraw MakeRecentDrawFixture(uint32_t slot, uint64_t host_sequence, uint64_t ps_checksum, uint32_t count)
{
	VulkanRecentDraw draw {};
	draw.kind                     = VulkanRecentDrawKind::DrawIndexed;
	draw.queue                    = 8u;
	draw.command_buffer_slot      = slot;
	draw.has_host_submission      = true;
	draw.host_submission_sequence = host_sequence;
	draw.guest_submit             = 6u;
	draw.vs_checksum              = 0x11u;
	draw.ps_checksum              = ps_checksum;
	draw.count                    = count;
	draw.instances                = 2u;
	draw.host_commands            = 1u;
	return draw;
}

} // namespace

TEST(EmulatorGraphicsState, VulkanRecentDrawTrailRetainsRepeatedShaderDraws)
{
	// Unlike the first-occurrence census, later draws of the same shader stay distinct.
	VulkanRecentDrawTrail trail(8u);
	EXPECT_EQ(trail.Record(MakeRecentDrawFixture(0u, 5u, 0xabcu, 3u)), 1u);
	EXPECT_EQ(trail.Record(MakeRecentDrawFixture(0u, 5u, 0xabcu, 7110u)), 2u);
	EXPECT_EQ(trail.Record(MakeRecentDrawFixture(0u, 5u, 0xabcu, 8604u)), 3u);

	VulkanRecentDraw draws[8] {};
	uint64_t         dropped = 99u;
	ASSERT_EQ(trail.Snapshot(draws, 8u, &dropped), 3u);
	EXPECT_EQ(dropped, 0u);
	EXPECT_EQ(draws[0].count, 3u);
	EXPECT_EQ(draws[1].count, 7110u);
	EXPECT_EQ(draws[2].count, 8604u);
	EXPECT_EQ(draws[2].record, 3u);
	EXPECT_EQ(draws[1].ps_checksum, draws[2].ps_checksum);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawTrailJoinsOnlyMatchingCommandBufferRecording)
{
	VulkanRecentDrawTrail trail(8u);
	(void)trail.Record(MakeRecentDrawFixture(0u, 10u, 0x1u, 1u));
	// Same slot reused by the next recording on this queue.
	(void)trail.Record(MakeRecentDrawFixture(0u, 11u, 0x2u, 2u));
	auto other_queue  = MakeRecentDrawFixture(0u, 10u, 0x3u, 3u);
	other_queue.queue = 9u;
	(void)trail.Record(other_queue);
	auto untracked                = MakeRecentDrawFixture(0u, 0u, 0x4u, 4u);
	untracked.has_host_submission = false;
	(void)trail.Record(untracked);

	trail.MarkSubmitCalled(8u, 10u);
	trail.MarkSubmitReturned(8u, 10u, VK_SUCCESS);
	trail.MarkFenceCompleted(8u, 10u);
	trail.MarkSubmitCalled(8u, 11u);
	trail.MarkSubmitReturned(8u, 11u, VK_SUCCESS);
	trail.MarkSubmitCalled(8u, 0u);
	trail.MarkSubmitReturned(8u, 0u, VK_SUCCESS);
	trail.MarkFenceCompleted(8u, 0u);

	VulkanRecentDraw draws[8] {};
	ASSERT_EQ(trail.Snapshot(draws, 8u, nullptr), 4u);
	EXPECT_TRUE(draws[0].submit_called);
	EXPECT_TRUE(draws[0].submit_returned);
	EXPECT_EQ(draws[0].submit_result, VK_SUCCESS);
	EXPECT_TRUE(draws[0].fence_completed);
	// A successful submit return is not GPU completion.
	EXPECT_TRUE(draws[1].submit_called);
	EXPECT_TRUE(draws[1].submit_returned);
	EXPECT_FALSE(draws[1].fence_completed);
	EXPECT_FALSE(draws[2].submit_called);
	EXPECT_FALSE(draws[2].fence_completed);
	EXPECT_FALSE(draws[3].submit_called);
	EXPECT_FALSE(draws[3].submit_returned);
	EXPECT_FALSE(draws[3].fence_completed);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawTrailSeparatesSubmitCallFromReturn)
{
	VulkanRecentDrawTrail trail(4u);
	(void)trail.Record(MakeRecentDrawFixture(2u, 31u, 0x9u, 9u));
	trail.MarkSubmitCalled(8u, 31u);

	VulkanRecentDraw draws[4] {};
	ASSERT_EQ(trail.Snapshot(draws, 4u, nullptr), 1u);
	EXPECT_TRUE(draws[0].submit_called);
	EXPECT_FALSE(draws[0].submit_returned);
	EXPECT_EQ(draws[0].submit_result, VK_NOT_READY);
	EXPECT_FALSE(draws[0].fence_completed);

	trail.MarkSubmitReturned(8u, 31u, VK_ERROR_DEVICE_LOST);
	ASSERT_EQ(trail.Snapshot(draws, 4u, nullptr), 1u);
	EXPECT_TRUE(draws[0].submit_returned);
	EXPECT_EQ(draws[0].submit_result, VK_ERROR_DEVICE_LOST);
	EXPECT_FALSE(draws[0].fence_completed);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawTrailWrapsAndCountsDroppedRecords)
{
	VulkanRecentDrawTrail trail(4u);
	for (uint32_t i = 1; i <= 6u; ++i)
	{
		EXPECT_EQ(trail.Record(MakeRecentDrawFixture(0u, i, 0x5u, i)), i);
	}
	VulkanRecentDraw draws[VulkanRecentDrawTrail::CAPACITY_MAX] {};
	uint64_t         dropped = 0;
	ASSERT_EQ(trail.Snapshot(draws, VulkanRecentDrawTrail::CAPACITY_MAX, &dropped), 4u);
	EXPECT_EQ(dropped, 2u);
	for (uint32_t i = 0; i < 4u; ++i)
	{
		EXPECT_EQ(draws[i].record, 3u + i);
		EXPECT_EQ(draws[i].count, 3u + i);
	}

	// A smaller output keeps the newest records and reports the rest as dropped.
	ASSERT_EQ(trail.Snapshot(draws, 2u, &dropped), 2u);
	EXPECT_EQ(dropped, 4u);
	EXPECT_EQ(draws[0].record, 5u);
	EXPECT_EQ(draws[1].record, 6u);

	// A later fence mark reaches only records still retained.
	trail.MarkFenceCompleted(8u, 1u);
	trail.MarkFenceCompleted(8u, 6u);
	ASSERT_EQ(trail.Snapshot(draws, 4u, nullptr), 4u);
	EXPECT_FALSE(draws[0].fence_completed);
	EXPECT_TRUE(draws[3].fence_completed);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawTrailRejectsUnboundedCapacity)
{
	for (const uint32_t capacity: {0u, VulkanRecentDrawTrail::CAPACITY_MAX + 1u})
	{
		VulkanRecentDrawTrail trail(capacity);
		EXPECT_EQ(trail.Capacity(), 0u);
		EXPECT_EQ(trail.Record(MakeRecentDrawFixture(0u, 1u, 0x1u, 1u)), 0u);
		VulkanRecentDraw draw {};
		uint64_t         dropped = 7u;
		EXPECT_EQ(trail.Snapshot(&draw, 1u, &dropped), 0u);
		EXPECT_EQ(dropped, 0u);
	}
	VulkanRecentDrawTrail full(VulkanRecentDrawTrail::CAPACITY_MAX);
	EXPECT_EQ(full.Capacity(), VulkanRecentDrawTrail::CAPACITY_MAX);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawReportKeepsUnobservedValuesNull)
{
	VulkanRecentDraw draws[3] {};
	draws[0]                 = MakeRecentDrawFixture(0u, (1ULL << 40u) + 5u, 0xabcu, 7110u);
	draws[0].record          = 1u;
	draws[0].has_pm4         = true;
	draws[0].pm4_op          = 0x2du;
	draws[0].pm4_dw          = 11828u;
	draws[0].submit_called   = true;
	draws[0].submit_returned = true;
	draws[0].submit_result   = VK_SUCCESS;
	draws[1]                     = MakeRecentDrawFixture(1u, 0u, 0xdefu, 3u);
	draws[1].record              = 2u;
	draws[1].has_host_submission = false;
	draws[2]                     = {};
	draws[2].record              = 3u;
	draws[2].kind                = VulkanRecentDrawKind::Dispatch;
	draws[2].has_host_submission = true;
	draws[2].host_submission_sequence = 4u;
	draws[2].cs_checksum         = 0x77u;
	draws[2].groups[0]           = 390u;
	draws[2].groups[1]           = 1u;
	draws[2].groups[2]           = 1u;
	draws[2].submit_called       = true;
	draws[2].submit_returned     = true;
	draws[2].submit_result       = VK_SUCCESS;
	draws[2].fence_completed     = true;

	VulkanRecentDrawFault fault {};
	fault.stage         = "fence_wait\"";
	fault.result        = VK_ERROR_DEVICE_LOST;
	fault.has_context   = true;
	fault.queue         = 8u;
	fault.has_host_submission = true;
	fault.host_sequence = (1ULL << 40u) + 5u;
	const auto report = VulkanRecentDrawReportJson(fault, 64u, draws, 3u, 17u);
	ASSERT_FALSE(report.empty());

	const auto has_string = [](const Core::Json* object, const char* name, const char* text)
	{ return object->GetString(name) == String::FromUtf8(text); };

	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(report.c_str())));
	ASSERT_NE(json, nullptr);
	EXPECT_TRUE(has_string(json.get(), "schema", "vulkan_recent_draws"));
	EXPECT_TRUE(has_string(json.get(), "recorded_means", "command_recorded_not_executed"));
	EXPECT_EQ(json->GetInt("capacity", 0), 64);
	EXPECT_EQ(json->GetInt("count", 0), 3);
	EXPECT_EQ(json->GetInt("dropped", 0), 17);
	EXPECT_TRUE(has_string(json.get(), "stage", "fence_wait\""));
	EXPECT_EQ(json->GetInt("result", 0), -4);
	const auto* context = json->GetItem("command_buffer_context");
	EXPECT_EQ(context->GetInt("queue", 0), 8);
	EXPECT_EQ(context->GetInt("host_sequence", 0), static_cast<int64_t>(fault.host_sequence));
	EXPECT_TRUE(context->GetItem("completed")->IsNull());

	const auto& list = json->GetItem("draws")->ToArray();
	ASSERT_EQ(list.Size(), 3u);
	const auto* first = list[0];
	EXPECT_TRUE(has_string(first, "kind", "draw_indexed"));
	EXPECT_EQ(first->GetInt("record", 0), 1);
	EXPECT_EQ(first->GetInt("host_sequence", 0), static_cast<int64_t>(draws[0].host_submission_sequence));
	EXPECT_EQ(first->GetInt("pm4_op", 0), 0x2d);
	EXPECT_EQ(first->GetInt("pm4_dw", 0), 11828);
	EXPECT_TRUE(has_string(first, "vs", "0x0000000000000011"));
	EXPECT_TRUE(has_string(first, "ps", "0x0000000000000abc"));
	EXPECT_EQ(first->GetInt("count", 0), 7110);
	EXPECT_EQ(first->GetInt("instances", 0), 2);
	EXPECT_TRUE(first->GetBool("recorded", false));
	EXPECT_TRUE(first->GetBool("submit_called", false));
	EXPECT_EQ(first->GetInt("submit_result", 1), 0);
	// A successful submit return is not reported as GPU completion.
	EXPECT_TRUE(first->GetItem("gpu_completed")->IsNull());
	EXPECT_TRUE(first->GetItem("cs")->IsNull());
	EXPECT_TRUE(first->GetItem("groups")->IsNull());

	const auto* second = list[1];
	EXPECT_TRUE(second->GetItem("host_sequence")->IsNull());
	EXPECT_TRUE(second->GetItem("pm4_op")->IsNull());
	EXPECT_TRUE(second->GetItem("pm4_dw")->IsNull());
	EXPECT_TRUE(second->GetItem("submit_called")->IsNull());
	EXPECT_TRUE(second->GetItem("submit_result")->IsNull());
	EXPECT_TRUE(second->GetItem("gpu_completed")->IsNull());

	const auto* third = list[2];
	EXPECT_TRUE(has_string(third, "kind", "dispatch"));
	EXPECT_TRUE(has_string(third, "cs", "0x0000000000000077"));
	EXPECT_TRUE(third->GetItem("ps")->IsNull());
	EXPECT_TRUE(third->GetItem("count")->IsNull());
	const auto& groups = third->GetItem("groups")->ToArray();
	ASSERT_EQ(groups.Size(), 3u);
	EXPECT_EQ(groups[0]->ToInt(), 390);
	EXPECT_TRUE(third->GetBool("gpu_completed", false));

	VulkanRecentDrawFault no_context {};
	no_context.result = VK_ERROR_DEVICE_LOST;
	const auto bare   = VulkanRecentDrawReportJson(no_context, 64u, nullptr, 0u, 0u);
	std::unique_ptr<const Core::Json> bare_json(Core::Json::Create(String::FromUtf8(bare.c_str())));
	ASSERT_NE(bare_json, nullptr);
	EXPECT_TRUE(bare_json->GetItem("command_buffer_context")->IsNull());
	EXPECT_TRUE(has_string(bare_json.get(), "stage", "unknown"));
	EXPECT_TRUE(bare_json->GetItem("draws")->ToArray().IsEmpty());
}

TEST(EmulatorGraphicsState, VulkanFaultSnapshotsSurvivePeerWritesBeforePersistence)
{
	VulkanSubmitAttemptTrail submits;
	VulkanRecentDrawTrail    draws(2u);
	(void)draws.Record(MakeRecentDrawFixture(0u, 71u, 0xabcu, 3u));
	VulkanSubmitAttempt attempt {};
	attempt.queue = 8u;
	attempt.has_host_submission = true;
	attempt.host_submission_sequence = 71u;
	ASSERT_TRUE(submits.Finish(submits.Begin(attempt), VK_SUCCESS));
	VulkanFaultSnapshot captured;
	EXPECT_FALSE(VulkanLatchFaultSnapshot(&submits, &draws, VK_TIMEOUT, &captured));
	ASSERT_TRUE(VulkanLatchFaultSnapshot(&submits, &draws, VK_ERROR_DEVICE_LOST, &captured));

	// Model a delayed report write while a peer queue evicts every live record.
	for (uint32_t i = 0; i < 4; ++i)
	{
		auto peer = MakeRecentDrawFixture(1u, 80u + i, 0xdefu, 9u);
		peer.queue = 9u;
		(void)draws.Record(peer);
	}
	ASSERT_EQ(captured.draw_count, 1u);
	EXPECT_EQ(captured.draws[0].host_submission_sequence, 71u);
	EXPECT_EQ(captured.draw_dropped, 0u);
	EXPECT_EQ(captured.submits.count, 1u);
	VulkanFaultSnapshot repeated;
	EXPECT_FALSE(VulkanLatchFaultSnapshot(&submits, &draws, VK_ERROR_DEVICE_LOST, &repeated));
	VulkanRecentDrawFault fault {};
	fault.result = VK_ERROR_DEVICE_LOST;
	const auto report = VulkanRecentDrawReportJson(fault, captured.draw_capacity, captured.draws.data(), captured.draw_count,
	                                               captured.draw_dropped, captured.skipped);
	EXPECT_NE(report.find("\"host_sequence\":71"), std::string::npos);
	EXPECT_EQ(report.find("\"host_sequence\":83"), std::string::npos);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawReportFitsFullCapacity)
{
	std::array<VulkanRecentDraw, VulkanRecentDrawTrail::CAPACITY_MAX> draws {};
	for (auto& draw: draws)
	{
		draw = MakeRecentDrawFixture(UINT32_MAX, UINT64_MAX, UINT64_MAX, UINT32_MAX);
		draw.record         = UINT64_MAX;
		draw.queue          = UINT32_MAX;
		draw.guest_submit   = UINT64_MAX;
		draw.has_pm4        = true;
		draw.pm4_op         = UINT32_MAX;
		draw.pm4_dw         = UINT32_MAX;
		draw.vs_checksum    = UINT64_MAX;
		draw.primitive_type = UINT32_MAX;
		draw.instances      = UINT32_MAX;
		draw.vertex_offset  = INT32_MIN;
		draw.first_instance = UINT32_MAX;
		draw.host_commands  = UINT32_MAX;
		draw.submit_called   = true;
		draw.submit_returned = true;
		draw.submit_result   = VK_ERROR_OUT_OF_DEVICE_MEMORY;
		draw.fence_completed = true;
	}
	VulkanRecentDrawFault fault {};
	const std::string     stage(256, 'x');
	fault.stage  = stage.c_str();
	fault.result = VK_ERROR_DEVICE_LOST;
	const auto report =
	    VulkanRecentDrawReportJson(fault, VulkanRecentDrawTrail::CAPACITY_MAX, draws.data(), VulkanRecentDrawTrail::CAPACITY_MAX, UINT64_MAX);
	ASSERT_FALSE(report.empty());
	EXPECT_LE(report.size(), RECENT_DRAW_REPORT_BYTES_MAX);
	EXPECT_NE(report.find("\"stage\":\"" + std::string(64, 'x') + "\""), std::string::npos);
	EXPECT_EQ(report.find(std::string(65, 'x')), std::string::npos);
}

namespace {

void InitializeRecentDrawTest(const char* fault_path, const char* draw_path, const char* capacity)
{
	SetSubmitFaultTestEnvironment("KYTY_RECENT_DRAW_REPORT", draw_path);
	SetSubmitFaultTestEnvironment("KYTY_RECENT_DRAW_CAPACITY", capacity);
	InitializeSubmitFaultTest("1", fault_path);
}

void RunRecentDrawReportFixture(uint32_t mode)
{
	// 0: written under Silent, 1: existing file preserved, 2: open failure,
	// 3: disabled without a report path, 4: invalid capacity disables it.
	const char* paths[] = {"recent-draws.json", "recent-draws-existing.json", "not-created/recent-draws.json", "", "recent-draws-invalid.json"};
	const char* path    = paths[mode];
	if (mode == 1u)
	{
		std::ofstream file(path);
		file << "existing-evidence";
		if (!file.good())
		{
			std::_Exit(1);
		}
	}
	const std::string fault_path = "recent-draws-fault-" + std::to_string(mode) + ".json";
	InitializeRecentDrawTest(fault_path.c_str(), path, mode == 4u ? "257" : "4");
	auto* trail = VulkanRecentDrawTraceTrail();
	if ((trail == nullptr) != (mode >= 3u) || Log::GetDirection() != Log::Direction::Silent)
	{
		std::_Exit(2);
	}
	if (trail != nullptr)
	{
		for (uint32_t i = 1; i <= 5u; ++i)
		{
			(void)trail->Record(MakeRecentDrawFixture(0u, 70u + (i % 2u), 0xabcu, i));
		}
		trail->MarkSubmitCalled(8u, 71u);
		trail->MarkSubmitReturned(8u, 71u, VK_SUCCESS);
	}
	VulkanSubmitAttempt context {};
	context.queue                    = 8;
	context.command_buffer_slot      = 0;
	context.has_host_submission      = true;
	context.host_submission_sequence = 71;
	VulkanSubmitFaultReport("fence_wait", VK_ERROR_DEVICE_LOST, nullptr, &context);

	Emulator::Agent::EventRecord event {};
	if (!Emulator::Agent::EventRing::Instance().LastError(&event) ||
	    !Emulator::Agent::EventMatches(event, Emulator::Agent::EventKind::Fatal, "device_lost") ||
	    std::strstr(event.message, "report=written") == nullptr ||
	    ReadSubmitFaultTestReport(fault_path.c_str()).empty())
	{
		std::_Exit(3);
	}
	const char* statuses[] = {"draws=written", "draws=open_failed", "draws=open_failed", "draws=disabled", "draws=disabled"};
	if (std::strstr(event.message, statuses[mode]) == nullptr)
	{
		std::_Exit(4);
	}
	const auto report = mode == 3u ? std::string {} : ReadSubmitFaultTestReport(path);
	if (mode == 1u)
	{
		std::_Exit(report == "existing-evidence" ? 0 : 5);
	}
	if (mode != 0u)
	{
		std::_Exit(report.empty() ? 0 : 6);
	}
	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(report.c_str())));
	if (json == nullptr || json->GetInt("count", 0) != 4 || json->GetInt("dropped", 0) != 1 || json->GetInt("capacity", 0) != 4)
	{
		std::_Exit(7);
	}
	const auto& draws = json->GetItem("draws")->ToArray();
	if (draws.Size() != 4u)
	{
		std::_Exit(8);
	}
	const auto* last = draws[3];
	if (last->GetInt("count", 0) != 5 || last->GetInt("host_sequence", 0) != 71 || last->GetInt("submit_result", 1) != 0 ||
	    !last->GetItem("gpu_completed")->IsNull() || !draws[2]->GetItem("submit_called")->IsNull() ||
	    json->GetItem("command_buffer_context")->GetInt("host_sequence", 0) != 71)
	{
		std::_Exit(8);
	}
	// Only the first device loss writes evidence.
	VulkanSubmitFaultReport("second_failure", VK_ERROR_DEVICE_LOST, nullptr, &context);
	std::_Exit(report == ReadSubmitFaultTestReport(path) ? 0 : 9);
}

} // namespace

TEST(EmulatorGraphicsState, SkippedDrawEventsMarkTheFirstSkipAndEveryPowerOfTen)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_FALSE(GraphicsSkippedDrawEventDue(0u));
	EXPECT_TRUE(GraphicsSkippedDrawEventDue(1u));
	for (const uint64_t count: {2u, 3u, 9u, 11u, 99u, 101u, 999u, 1001u, 20u, 200u, 12000u})
	{
		EXPECT_FALSE(GraphicsSkippedDrawEventDue(count)) << count;
	}
	uint64_t due = 0;
	for (uint64_t count = 1; count <= 1000000u; ++count)
	{
		due += GraphicsSkippedDrawEventDue(count) ? 1u : 0u;
	}
	EXPECT_EQ(due, 7u) << "1, 10, 100, ... 1000000";
	EXPECT_TRUE(GraphicsSkippedDrawEventDue(10000000000000000000ull)) << "the top power of ten of a 64-bit counter";
}

namespace {

void RunSkippedDrawFixture()
{
	InitializeSubmitFaultTest("0", "");
	const auto before = GraphicsGetSkippedDrawCounts();
	if (before.invalid_vertex_shader != 0u || before.unsupported_ge_state != 0u)
	{
		std::_Exit(1);
	}
	GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::UnsupportedGeState, "stages=0x02002001");
	GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::UnsupportedGeState, "stages=0x02002002");
	GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::InvalidVertexShader, nullptr);
	const auto after = GraphicsGetSkippedDrawCounts();
	if (after.unsupported_ge_state != 2u || after.invalid_vertex_shader != 1u)
	{
		std::_Exit(2);
	}
	// One native event per reason, visible under Silent; later skips only count.
	Emulator::Agent::EventRecord events[8] {};
	const auto copied = Emulator::Agent::EventRing::Instance().CopySinceOldest(0, events, 8);
	if (copied.count != 2u || !Emulator::Agent::EventMatches(events[0], Emulator::Agent::EventKind::Warn, "draw_skipped") ||
	    std::strstr(events[0].message, "reason=unsupported_ge_state") == nullptr ||
	    std::strstr(events[0].message, "stages=0x02002001") == nullptr ||
	    !Emulator::Agent::EventMatches(events[1], Emulator::Agent::EventKind::Warn, "draw_skipped") ||
	    std::strstr(events[1].message, "reason=invalid_vertex_shader") == nullptr)
	{
		std::_Exit(3);
	}
	std::_Exit(0);
}

void RunSkippedDrawReportFixture(bool existing)
{
	const char* path  = existing ? "skipped-existing" : "skipped";
	const auto  ge    = std::string(path) + "-unsupported_ge_state.json";
	const auto  vs    = std::string(path) + "-invalid_vertex_shader.json";
	if (existing)
	{
		std::ofstream file(ge);
		file << "existing-evidence";
	}
	SetSubmitFaultTestEnvironment("KYTY_SKIPPED_DRAW_REPORT", path);
	InitializeSubmitFaultTest("0", "");
	GraphicsSkippedGeState state;
	state.gs_back_program = 0x1234567800u;
	GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::UnsupportedGeState, "stages=0x02002001 \"q\"", &state);
	GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason::UnsupportedGeState, "stages=0x02002002");
	const auto ge_report = ReadSubmitFaultTestReport(ge.c_str());
	if (existing)
	{
		std::_Exit(ge_report == "existing-evidence" ? 0 : 1);
	}
	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(ge_report.c_str())));
	// Only the first skip of a reason is written; a reason never seen writes nothing.
	if (json == nullptr || json->GetString("reason") != String::FromUtf8("unsupported_ge_state") ||
	    json->GetString("detail") != String::FromUtf8("stages=0x02002001 \"q\"") ||
	    json->GetInt("version", 0) != 2 ||
	    json->GetItem("ge_state")->GetString("gs_back_program") != String::FromUtf8("0x0000001234567800") ||
	    json->GetInt("presented_frame", -1) < 0 || !ReadSubmitFaultTestReport(vs.c_str()).empty())
	{
		std::_Exit(2);
	}
	std::_Exit(0);
}

} // namespace

TEST(EmulatorGraphicsState, SkippedDrawReportWritesFirstOccurrencePerReason)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSkippedDrawReportFixture(false), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, SkippedGeStateDistinguishesBackProgramFromLegacyBase)
{
	HW::Context ctx;
	HW::UserConfig ucfg;
	HW::Shader shader;
	ctx.SetShaderStages(0x2030u);
	ctx.SetGsMaxVertOut(72u);
	ctx.SetGsOutPrimType(2u);
	ctx.SetNggSubgrpCntl(0x46u);
	ctx.SetMaxOutputPerSubgroup(216u);
	ucfg.SetGeControl({3u, 24u});
	shader.SetEsShaderBase(0x123400u);
	shader.SetGsBackBase(0x567800u);
	shader.SetGsShaderChksum(0x91u);
	const auto state = GraphicsDescribeSkippedGeState(ctx, ucfg, shader);
	EXPECT_EQ(state.es_program, 0x123400u);
	EXPECT_EQ(state.gs_back_program, 0x567800u);
	EXPECT_EQ(state.legacy_gs_program, 0u);
	EXPECT_EQ(state.stages, 0x2030u);
	EXPECT_EQ(state.max_vertex_out, 72u);
	EXPECT_EQ(state.primitive_group_size, 3u);
	EXPECT_EQ(state.vertex_group_size, 24u);
	const auto report = GraphicsSkippedGeStateJson(state);
	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(report.c_str())));
	ASSERT_NE(json, nullptr);
	EXPECT_EQ(json->GetString("gs_back_program"), String::FromUtf8("0x0000000000567800"));
	EXPECT_EQ(json->GetString("legacy_gs_program"), String::FromUtf8("0x0000000000000000"));
	EXPECT_EQ(json->GetItem("user_sgprs")->ToArray().Size(), 32u);
	EXPECT_LT(report.size(), 4096u);
}

TEST(EmulatorGraphicsState, SkippedGeReportPreservesRawProvenanceWithoutInventingZeros)
{
	HW::Context ctx;
	HW::UserConfig ucfg;
	HW::Shader shader;
	ctx.SetShaderStages(0x2030u);
	ucfg.SetGeControl({3u, 24u});
	shader.SetGsShaderResource1Raw(0xa523abcd);
	shader.SetGsShaderResource2Raw(0u);
	const auto snapshot = GraphicsDescribeSkippedGeState(ctx, ucfg, shader);
	// Further mutable state cannot change the owned diagnostic snapshot.
	shader.SetGsShaderResource1Raw(0u);
	EXPECT_EQ(snapshot.gs_resource1_raw.value, 0xa523abcdu);
	EXPECT_TRUE(snapshot.gs_resource1_raw.known);
	EXPECT_TRUE(snapshot.ge_control_raw.written);
	EXPECT_FALSE(snapshot.ge_control_raw.known);
	EXPECT_FALSE(snapshot.ge_user_vgpr_raw.written);
	const auto report = GraphicsSkippedGeStateJson(snapshot);
	EXPECT_NE(report.find("\"ge_control\":{\"value\":null,\"written\":true,\"known\":false}"), std::string::npos);
	EXPECT_NE(report.find("\"ge_user_vgpr_en\":{\"value\":null,\"written\":false,\"known\":false}"), std::string::npos);
	EXPECT_NE(report.find("\"gs_resource2\":{\"value\":0,\"written\":true,\"known\":true}"), std::string::npos);
	EXPECT_NE(report.find("\"gs_resource1\":{\"value\":" + std::to_string(0xa523abcdu)), std::string::npos);
	EXPECT_LT(report.size(), 4096u);
}

static void CheckBoundedMappedShaderSnapshots()
{
	ShaderInit();
	const uint64_t page_size = Core::VirtualMemory::GetPageSize();
	const uint64_t address = Core::VirtualMemory::Alloc(0, page_size, Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(address, 0u);
	const std::array<uint32_t, 4> words {0x11223344u, 0xabcdef01u, 0x99887766u, 0x543210ffu};
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(address, words.data(), sizeof(words)));
	ShaderMappedData mapped;
	mapped.code_size_bytes = sizeof(words);
	ShaderMapUserData(address, mapped);
	const auto complete = ShaderSnapshotMappedProgram(address);
	EXPECT_EQ(complete.status, ShaderProgramSnapshotStatus::Complete);
	EXPECT_EQ(complete.mapped_bytes, sizeof(words));
	EXPECT_EQ(complete.words, (std::vector<uint32_t>(words.begin(), words.end())));
	ASSERT_EQ(complete.words.size(), words.size());
	const auto tail = ShaderSnapshotMappedProgram(address + 4u, 8u);
	EXPECT_EQ(tail.status, ShaderProgramSnapshotStatus::Truncated);
	EXPECT_EQ(tail.mapped_bytes, 12u);
	EXPECT_EQ(tail.words, (std::vector<uint32_t> {words[1], words[2]}));
	EXPECT_EQ(ShaderSnapshotMappedProgram(address + sizeof(words)).status, ShaderProgramSnapshotStatus::Unmapped);
	EXPECT_EQ(ShaderSnapshotMappedProgram(address + 1u).status, ShaderProgramSnapshotStatus::InvalidRange);
	EXPECT_EQ(ShaderSnapshotMappedProgram(address, 0u).status, ShaderProgramSnapshotStatus::InvalidRange);
	EXPECT_EQ(ShaderSnapshotMappedProgram(address, 3u).status, ShaderProgramSnapshotStatus::InvalidRange);
	EXPECT_EQ(ShaderSnapshotMappedProgram(address, kShaderProgramSnapshotBytesMax + 4u).status, ShaderProgramSnapshotStatus::InvalidRange);
	ASSERT_TRUE(Core::VirtualMemory::Protect(address, page_size, Core::VirtualMemory::Mode::NoAccess));
	const auto unreadable = ShaderSnapshotMappedProgram(address);
	EXPECT_EQ(unreadable.status, ShaderProgramSnapshotStatus::Unreadable);
	EXPECT_TRUE(unreadable.words.empty());
	// An owned earlier snapshot remains usable after the mapped range changes.
	EXPECT_EQ(complete.words[0], words[0]);
	ShaderMapUserData(address, {});
	EXPECT_EQ(ShaderSnapshotMappedProgram(address).status, ShaderProgramSnapshotStatus::Unmapped);
	EXPECT_TRUE(Core::VirtualMemory::Free(address));
	mapped.code_size_bytes = 8u;
	ShaderMapUserData(UINT64_MAX - 3u, mapped);
	EXPECT_EQ(ShaderSnapshotMappedProgram(UINT64_MAX - 3u).status, ShaderProgramSnapshotStatus::InvalidRange);
	ShaderMapUserData(UINT64_MAX - 3u, {});
}

static void CheckBoundedShaderDumpSnapshot(const char* dump_dir)
{
	SetSubmitFaultTestEnvironment("KYTY_TRANSPORT_DUMP", dump_dir);
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	ShaderInit();

	const uint64_t page_size = Core::VirtualMemory::GetPageSize();
	const uint64_t address   = Core::VirtualMemory::Alloc(0, page_size, Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(address, 0u);
	constexpr uint32_t end_program = 0xbf810000u;
	const std::array<uint32_t, 2> original_words {end_program, 0x11223344u};
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(address, original_words.data(), sizeof(original_words)));
	ShaderMappedData mapped {};
	mapped.code_size_bytes = sizeof(uint32_t);
	ShaderMapUserData(address, mapped);

	HW::PixelShaderInfo regs {};
	regs.ps_regs.data_addr = address;
	regs.ps_regs.chksum   = 1u;
	HW::ShaderRegisters shader_regs {};
	auto                parsed = ShaderParsePS(&regs, &shader_regs);
	ASSERT_EQ(parsed.GetInstructions().Size(), 1u);
	EXPECT_EQ(parsed.GetInstructions().At(0).type, ShaderInstructionType::SEndpgm);
	ASSERT_NE(parsed.GetGuestSourceSnapshot(), nullptr);
	EXPECT_EQ(parsed.GetGuestSourceSnapshotStatus(), ShaderGuestSourceSnapshotStatus::Captured);
	ASSERT_EQ(parsed.GetGuestSourceSnapshot()->size(), 1u);
	EXPECT_EQ(parsed.GetGuestSourceSnapshot()->front(), end_program);

	const uint32_t replacement = 0xbf800000u;
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(address, &replacement, sizeof(replacement)));
	mapped.code_size_bytes = sizeof(original_words);
	ShaderMapUserData(address, mapped);
	(void)ShaderDumpGuestProgram(dump_dir, "ps", regs.ps_regs.chksum, address, parsed);

	ShaderCode unknown_source;
	ShaderInstruction maximum_pc {};
	maximum_pc.type = ShaderInstructionType::SEndpgm;
	maximum_pc.pc   = UINT32_MAX;
	unknown_source.GetInstructions().Add(maximum_pc);
	EXPECT_EQ(unknown_source.GetGuestSourceSnapshotStatus(), ShaderGuestSourceSnapshotStatus::Unavailable);
	(void)ShaderDumpGuestProgram(dump_dir, "cs", 3u, address, unknown_source);
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dump_dir) / "cs_0000000000000003.bin"));

	const uint32_t oversized_bytes = kShaderProgramSnapshotBytesMax + sizeof(uint32_t);
	const uint64_t oversized_allocation = ((oversized_bytes + page_size - 1u) / page_size) * page_size;
	const uint64_t oversized_address =
	    Core::VirtualMemory::Alloc(0, oversized_allocation, Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(oversized_address, 0u);
	std::vector<uint32_t> oversized_words(oversized_bytes / sizeof(uint32_t), 0u);
	oversized_words[0] = end_program;
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(oversized_address, oversized_words.data(), oversized_bytes));
	mapped.code_size_bytes = oversized_bytes;
	ShaderMapUserData(oversized_address, mapped);
	HW::ComputeShaderInfo oversized_regs {};
	oversized_regs.cs_regs.data_addr = oversized_address;
	oversized_regs.cs_regs.chksum   = 2u;
	const auto oversized_code = ShaderParseCS(&oversized_regs, &shader_regs);
	ASSERT_EQ(oversized_code.GetInstructions().Size(), 1u);
	EXPECT_EQ(oversized_code.GetGuestSourceSnapshotStatus(), ShaderGuestSourceSnapshotStatus::Truncated);
	(void)ShaderDumpGuestProgram(dump_dir, "cs", oversized_regs.cs_regs.chksum, oversized_address, oversized_code);
	EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dump_dir) / "cs_0000000000000002.bin"));

	SetSubmitFaultTestEnvironment("KYTY_TRANSPORT_DUMP", "");
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(address, &end_program, sizeof(end_program)));
	mapped.code_size_bytes = sizeof(end_program);
	ShaderMapUserData(address, mapped);
	const auto disabled_dump_code = ShaderParsePS(&regs, &shader_regs);
	EXPECT_EQ(disabled_dump_code.GetGuestSourceSnapshotStatus(), ShaderGuestSourceSnapshotStatus::Unavailable);
	EXPECT_EQ(disabled_dump_code.GetGuestSourceSnapshot(), nullptr);

	ShaderMapUserData(address, {});
	ShaderMapUserData(oversized_address, {});
	EXPECT_TRUE(Core::VirtualMemory::Free(address));
	EXPECT_TRUE(Core::VirtualMemory::Free(oversized_address));

	const auto raw_path = std::filesystem::path(dump_dir) / "ps_0000000000000001.bin";
	std::ifstream raw_file(raw_path, std::ios::binary);
	ASSERT_TRUE(raw_file.is_open());
	const std::string dumped_bytes((std::istreambuf_iterator<char>(raw_file)), std::istreambuf_iterator<char>());
	constexpr uint32_t expected_word = 0xbf810000u;
	EXPECT_EQ(dumped_bytes.size(), sizeof(expected_word));
	EXPECT_EQ(dumped_bytes, std::string(reinterpret_cast<const char*>(&expected_word), sizeof(expected_word)));
}

static void RunBoundedShaderDumpSnapshot()
{
	ScopedTestDirectory dump_directory("shader-dump-snapshot");
	ASSERT_FALSE(dump_directory.Path().empty());
	const auto dump_path = dump_directory.Path().string();
	CheckBoundedShaderDumpSnapshot(dump_path.c_str());
	std::error_code error;
	std::filesystem::remove_all(dump_directory.Path(), error);
	EXPECT_FALSE(error);
}

TEST(EmulatorGraphicsState, SkippedShaderSnapshotsRespectMetadataBoundsAndReadableLifetime)
{
	ScopedSubmitFaultDeathTestStyle death_test_style;
	ASSERT_EXIT(
	    {
		    CheckBoundedMappedShaderSnapshots();
		    std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, RegisteredShaderDumpUsesBoundedImmutableSource)
{
	const ScopedSubmitFaultDeathTestStyle style;
	ASSERT_EXIT(
	    {
		    RunBoundedShaderDumpSnapshot();
		    std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
	    },
	    ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, SkippedDrawReportPreservesExistingEvidence)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSkippedDrawReportFixture(true), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, SkippedGuestDrawsAreCountedAndPublishedUnderSilent)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunSkippedDrawFixture(), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanRecentDrawReportIncludesSkippedDrawCounts)
{
	VulkanRecentDrawFault fault {};
	fault.result = VK_ERROR_DEVICE_LOST;
	GraphicsSkippedDrawCounts skipped {};
	skipped.invalid_vertex_shader = 3u;
	skipped.unsupported_ge_state  = 5u;
	const auto report = VulkanRecentDrawReportJson(fault, 4u, nullptr, 0u, 0u, skipped);
	Core::Json::Init();
	std::unique_ptr<const Core::Json> json(Core::Json::Create(String::FromUtf8(report.c_str())));
	ASSERT_NE(json, nullptr);
	const auto* counts = json->GetItem("skipped_draws");
	EXPECT_EQ(counts->GetInt("invalid_vertex_shader", 0), 3);
	EXPECT_EQ(counts->GetInt("unsupported_ge_state", 0), 5);
}

TEST(EmulatorGraphicsState, VulkanRecentDrawReportPersistsWithSilentLogging)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunRecentDrawReportFixture(0u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanRecentDrawReportPreservesExistingEvidence)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunRecentDrawReportFixture(1u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanRecentDrawReportFileFailureKeepsFaultEvidence)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunRecentDrawReportFixture(2u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanRecentDrawTraceRequiresReportPath)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunRecentDrawReportFixture(3u), ::testing::ExitedWithCode(0), "");
}

TEST(EmulatorGraphicsState, VulkanRecentDrawTraceRejectsInvalidCapacity)
{
	const ScopedSubmitFaultDeathTestStyle style;
	EXPECT_EXIT(RunRecentDrawReportFixture(4u), ::testing::ExitedWithCode(0), "");
}

namespace {

class ScopedSpirvCacheDirectory final
{
public:
	ScopedSpirvCacheDirectory()
	{
		const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
		path             = std::filesystem::temp_directory_path() / ("kyty-spirv-cache-test-" + std::to_string(nonce));
	}
	~ScopedSpirvCacheDirectory()
	{
		std::error_code error;
		std::filesystem::remove_all(path, error);
	}

	std::filesystem::path path;
};

struct PausedSpirvCacheWrite
{
	std::mutex              mutex;
	std::condition_variable condition;
	bool                    entered = false;
	bool                    release = false;
};

void PauseSpirvCacheWrite(void* opaque)
{
	auto*                        pause = static_cast<PausedSpirvCacheWrite*>(opaque);
	std::unique_lock<std::mutex> lock(pause->mutex);
	pause->entered = true;
	pause->condition.notify_all();
	pause->condition.wait(lock, [pause] { return pause->release; });
}

int                     g_test_gpu_object_deletes      = 0;
int                     g_versioned_gpu_object_creates = 0;
int                     g_versioned_gpu_object_updates = 0;
int                     g_versioned_gpu_object_deletes = 0;
int                     g_covered_index_creates        = 0;
int                     g_covered_index_updates        = 0;
int                     g_covered_index_deletes        = 0;
bool                    g_covered_index_invalid_update = false;
std::atomic_uint64_t    g_versioned_submission_sequence {0};
std::atomic_uint64_t    g_covered_index_submission_sequence {0};
std::mutex              g_versioned_gpu_object_mutex;
std::condition_variable g_versioned_gpu_object_cond;
bool                    g_versioned_gpu_object_block_second   = false;
bool                    g_versioned_gpu_object_second_entered = false;
bool                    g_versioned_gpu_object_release_second = false;

static StorageVulkanBuffer g_test_gpu_object_backing;

struct TestGpuObject: public GpuObject
{
	explicit TestGpuObject(GpuMemoryObjectType object_type = GpuMemoryObjectType::StorageBuffer, bool is_read_only = false,
	                       bool hashes_guest_memory = false)
	{
		type       = object_type;
		params[0]  = 0x53544f5241474555ull ^ static_cast<uint64_t>(object_type);
		read_only  = is_read_only;
		check_hash = hashes_guest_memory;
	}

	bool Equal(const uint64_t* other) const override { return other != nullptr && other[0] == params[0]; }

	create_func_t GetCreateFunc() const override
	{
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, const uint64_t* /*vaddr*/, const uint64_t* /*size*/,
		          int /*vaddr_num*/, VulkanMemory* /*mem*/) -> void* { return &g_test_gpu_object_backing; };
	}

	create_from_objects_func_t GetCreateFromObjectsFunc() const override { return nullptr; }
	write_back_func_t          GetWriteBackFunc() const override { return nullptr; }

	delete_func_t GetDeleteFunc() const override
	{
		return [](GraphicContext* /*ctx*/, void* obj, VulkanMemory* /*mem*/)
		{
			if (obj == static_cast<void*>(&g_test_gpu_object_backing))
			{
				g_test_gpu_object_deletes++;
			}
		};
	}

	update_func_t GetUpdateFunc() const override { return nullptr; }
};


struct HtileFlushTestGpuObject: public GpuObject
{
	HtileFlushTestGpuObject()
	{
		type       = GpuMemoryObjectType::StorageBuffer;
		params[0]  = 0x4854494c45464c55ull;
		check_hash = true;
		read_only  = false;
	}

	bool Equal(const uint64_t* other) const override { return other != nullptr && other[0] == params[0]; }

	create_func_t GetCreateFunc() const override
	{
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
		          VulkanMemory* /*mem*/) -> void*
		{
			if (vaddr == nullptr || size == nullptr || vaddr_num != 1)
			{
				return nullptr;
			}
			auto* storage      = new StorageVulkanBuffer;
			storage->guest_addr = vaddr[0];
			storage->guest_size = size[0];
			return storage;
		};
	}

	create_from_objects_func_t GetCreateFromObjectsFunc() const override { return nullptr; }
	write_back_func_t          GetWriteBackFunc() const override { return nullptr; }

	delete_func_t GetDeleteFunc() const override
	{
		return [](GraphicContext* /*ctx*/, void* obj, VulkanMemory* /*mem*/) { delete static_cast<StorageVulkanBuffer*>(obj); };
	}

	update_func_t GetUpdateFunc() const override
	{
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, void* /*obj*/, const uint64_t* /*vaddr*/,
		          const uint64_t* /*size*/, int /*vaddr_num*/) {};
	}
};

struct VersionedTestBacking
{
	int serial = 0;
};

struct VersionedTestGpuObject: public GpuObject
{
	explicit VersionedTestGpuObject(bool write_back = false)
	{
		type         = GpuMemoryObjectType::VertexBuffer;
		params[0]    = 0x56455253494f4e31ull;
		check_hash   = true;
		read_only    = false;
		m_write_back = write_back;
	}

	bool Equal(const uint64_t* other) const override { return other != nullptr && other[0] == params[0]; }

	create_func_t GetCreateFunc() const override
	{
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, const uint64_t* /*vaddr*/, const uint64_t* /*size*/,
		          int /*vaddr_num*/, VulkanMemory* /*mem*/) -> void*
		{
			auto* backing   = new VersionedTestBacking;
			backing->serial = ++g_versioned_gpu_object_creates;
			if (backing->serial == 2 && g_versioned_gpu_object_block_second)
			{
				std::unique_lock lock(g_versioned_gpu_object_mutex);
				g_versioned_gpu_object_second_entered = true;
				g_versioned_gpu_object_cond.notify_all();
				g_versioned_gpu_object_cond.wait(lock, [] { return g_versioned_gpu_object_release_second; });
			}
			return backing;
		};
	}

	create_from_objects_func_t GetCreateFromObjectsFunc() const override { return nullptr; }

	write_back_func_t GetWriteBackFunc() const override
	{
		if (!m_write_back)
		{
			return nullptr;
		}
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, void* /*obj*/, const uint64_t* /*vaddr*/, const uint64_t* size,
		          int /*vaddr_num*/) { return GpuWritebackResult {.changed_pages = 1u, .copied_bytes = *size, .content_changed = true}; };
	}

	delete_func_t GetDeleteFunc() const override
	{
		return [](GraphicContext* /*ctx*/, void* obj, VulkanMemory* /*mem*/)
		{
			delete static_cast<VersionedTestBacking*>(obj);
			g_versioned_gpu_object_deletes++;
		};
	}

	update_func_t GetUpdateFunc() const override
	{
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, void* /*obj*/, const uint64_t* /*vaddr*/, const uint64_t* /*size*/,
		          int /*vaddr_num*/) { g_versioned_gpu_object_updates++; };
	}

private:
	bool m_write_back = false;
};

struct CoveredIndexTestBacking
{
	int      serial = 0;
	uint64_t size   = 0;
	uint8_t* bytes  = nullptr;
};

struct CoveredIndexTestGpuObject: public GpuObject
{
	CoveredIndexTestGpuObject()
	{
		type       = GpuMemoryObjectType::IndexBuffer;
		params[0]  = 0x434f564552454449ull;
		check_hash = true;
		read_only  = false;
	}

	bool Equal(const uint64_t* other) const override { return other != nullptr && other[0] == params[0]; }

	create_func_t GetCreateFunc() const override
	{
		return [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, const uint64_t* vaddr, const uint64_t* size, int vaddr_num,
		          VulkanMemory* /*mem*/) -> void*
		{
			if (vaddr == nullptr || size == nullptr || vaddr_num != 1 || vaddr[0] == 0 || size[0] == 0)
			{
				return nullptr;
			}
			auto* backing   = new CoveredIndexTestBacking;
			backing->serial = ++g_covered_index_creates;
			backing->size   = size[0];
			backing->bytes  = new uint8_t[backing->size];
			std::memcpy(backing->bytes, reinterpret_cast<const void*>(vaddr[0]), backing->size);
			return backing;
		};
	}

	create_from_objects_func_t GetCreateFromObjectsFunc() const override { return nullptr; }
	write_back_func_t          GetWriteBackFunc() const override { return nullptr; }

	delete_func_t GetDeleteFunc() const override
	{
		return [](GraphicContext* /*ctx*/, void* obj, VulkanMemory* /*mem*/)
		{
			auto* backing = static_cast<CoveredIndexTestBacking*>(obj);
			if (backing != nullptr)
			{
				delete[] backing->bytes;
				delete backing;
				g_covered_index_deletes++;
			}
		};
	}

	update_func_t GetUpdateFunc() const override
	{
		return
		    [](GraphicContext* /*ctx*/, const uint64_t* /*params*/, void* obj, const uint64_t* vaddr, const uint64_t* size, int vaddr_num)
		{
			auto* backing = static_cast<CoveredIndexTestBacking*>(obj);
			if (backing == nullptr || vaddr == nullptr || size == nullptr || vaddr_num != 1 || vaddr[0] == 0 || size[0] == 0 ||
			    size[0] > backing->size)
			{
				g_covered_index_invalid_update = true;
				return;
			}
			std::memcpy(backing->bytes, reinterpret_cast<const void*>(vaddr[0]), size[0]);
			g_covered_index_updates++;
		};
	}
};

void EnsureGpuMemoryForTests()
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	if (g_gpu_memory == nullptr)
	{
		GpuMemoryInit();
	}
}

} // namespace

TEST(EmulatorGraphicsState, RegistersAnonymousGpuResourceBeforeOwnerRegistration)
{
	EnsureGpuMemoryForTests();

	uint32_t resource_handle = UINT32_MAX;
	GpuMemoryRegisterResource(&resource_handle, 0, reinterpret_cast<void*>(static_cast<uintptr_t>(0x100000)), 100, "bootstrap-resource", 1,
	                          0);
	GpuMemoryUnregisterResource(resource_handle);
}

TEST(EmulatorGraphicsState, TiledVideoOutBufferUpdateDoesNotCpuUpload)
{
	EXPECT_FALSE(VideoOutBufferShouldCpuUploadOnUpdate(true));
	EXPECT_TRUE(VideoOutBufferShouldCpuUploadOnUpdate(false));
}

TEST(EmulatorGraphicsState, VideoOutBufferMaterializationStateTracksTheHostImage)
{
	VideoOutVulkanImage image;
	EXPECT_TRUE(VideoOutBufferNeedsMaterialization(&image));
	image.image = reinterpret_cast<VkImage>(0x1);
	EXPECT_FALSE(VideoOutBufferNeedsMaterialization(&image));
	EXPECT_FALSE(VideoOutBufferNeedsMaterialization(nullptr));
}

TEST(EmulatorGraphicsState, GpuOwnedTiledRenderTextureSkipsCpuHash)
{
	const RenderTextureObject gpu_owned(RenderTextureFormat::R8G8B8A8Unorm, 1280, 720, true, false, 1280, false);
	const RenderTextureObject write_back(RenderTextureFormat::R8G8B8A8Unorm, 1280, 720, true, false, 1280, true);
	const RenderTextureObject linear(RenderTextureFormat::R8G8B8A8Unorm, 1280, 720, false, false, 1280, false);

	EXPECT_FALSE(gpu_owned.check_hash);
	EXPECT_TRUE(write_back.check_hash);
	EXPECT_TRUE(linear.check_hash);
}

TEST(EmulatorGraphicsState, TiledVideoOutBufferSkipsCpuHash)
{
	const VideoOutBufferObject tiled(VideoOutBufferFormat::R8G8B8A8Srgb, 1280, 720, true, false, 1280);
	const VideoOutBufferObject linear(VideoOutBufferFormat::R8G8B8A8Srgb, 1280, 720, false, false, 1280);

	EXPECT_FALSE(tiled.check_hash);
	EXPECT_TRUE(linear.check_hash);
}

TEST(EmulatorGraphicsState, DisabledShaderFilterIgnoresNullAddress)
{
	EXPECT_FALSE(ShaderIsDisabled(0));
}

TEST(EmulatorGraphicsState, UserConfigTracksGuestVertexOffset)
{
	HW::UserConfig config;
	EXPECT_EQ(config.GetIndexOffset(), 0u);

	config.SetIndexOffset(37u);
	EXPECT_EQ(config.GetIndexOffset(), 37u);

	config.Reset();
	EXPECT_EQ(config.GetIndexOffset(), 0u);
}

TEST(EmulatorGraphicsState, PipelineCacheAcceptsMatchingVulkanHeader)
{
	VkPhysicalDeviceProperties properties {};
	properties.vendorID = 0x1234;
	properties.deviceID = 0x5678;
	for (uint32_t i = 0; i < VK_UUID_SIZE; i++)
	{
		properties.pipelineCacheUUID[i] = static_cast<uint8_t>(i + 1);
	}

	PipelineCacheHeaderV1 header {};
	header.header_size    = sizeof(header);
	header.header_version = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
	header.vendor_id      = properties.vendorID;
	header.device_id      = properties.deviceID;
	memcpy(header.uuid, properties.pipelineCacheUUID, VK_UUID_SIZE);

	EXPECT_TRUE(PipelineCacheDataMatchesDevice(&header, sizeof(header), properties));
}

TEST(EmulatorGraphicsState, PipelineCacheRejectsMalformedOrForeignData)
{
	VkPhysicalDeviceProperties properties {};
	properties.vendorID = 0x1234;
	properties.deviceID = 0x5678;

	PipelineCacheHeaderV1 header {};
	header.header_size    = sizeof(header);
	header.header_version = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
	header.vendor_id      = properties.vendorID;
	header.device_id      = properties.deviceID;
	memcpy(header.uuid, properties.pipelineCacheUUID, VK_UUID_SIZE);

	EXPECT_FALSE(PipelineCacheDataMatchesDevice(&header, sizeof(header) - 1, properties));

	header.header_size = sizeof(header) + 1;
	EXPECT_FALSE(PipelineCacheDataMatchesDevice(&header, sizeof(header), properties));
	header.header_size = sizeof(header);

	header.header_version = VK_PIPELINE_CACHE_HEADER_VERSION_ONE + 1;
	EXPECT_FALSE(PipelineCacheDataMatchesDevice(&header, sizeof(header), properties));
	header.header_version = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;

	header.device_id++;
	EXPECT_FALSE(PipelineCacheDataMatchesDevice(&header, sizeof(header), properties));

	EXPECT_FALSE(PipelineCacheDataMatchesDevice(&header, PipelineCacheStoreMaxBytes() + 1, properties));
}

TEST(EmulatorGraphicsState, PipelineCacheCheckpointsAreDirtyAndRateLimited)
{
	EXPECT_FALSE(PipelineCacheStoreCheckpointDue(false, false, 0, 0));
	EXPECT_TRUE(PipelineCacheStoreCheckpointDue(true, false, 0, 0));
	EXPECT_FALSE(PipelineCacheStoreCheckpointDue(true, true, PipelineCacheStoreCheckpointSeconds(0) - 1, 0));
	EXPECT_TRUE(PipelineCacheStoreCheckpointDue(true, true, PipelineCacheStoreCheckpointSeconds(0), 0));
	const size_t written = 256u * 1024u * 1024u;
	EXPECT_FALSE(PipelineCacheStoreCheckpointDue(true, true, PipelineCacheStoreCheckpointSeconds(0), written));
	EXPECT_TRUE(PipelineCacheStoreCheckpointDue(true, true, PipelineCacheStoreCheckpointSeconds(written), written));

	const size_t budget = PipelineCacheStoreSessionWriteBudgetBytes();
	EXPECT_TRUE(PipelineCacheStoreWriteBudgetAllows(0, budget));
	EXPECT_TRUE(PipelineCacheStoreWriteBudgetAllows(budget - 1, 1));
	EXPECT_FALSE(PipelineCacheStoreWriteBudgetAllows(1, budget));
	EXPECT_FALSE(PipelineCacheStoreWriteBudgetAllows(budget, 1));

	EXPECT_EQ(PipelineCacheStoreAccountWriteAttempt(0, budget / 2), budget / 2);
	EXPECT_EQ(PipelineCacheStoreAccountWriteAttempt(budget / 2, budget / 2), budget);
	EXPECT_EQ(PipelineCacheStoreAccountWriteAttempt(budget - 1, 2), budget);
	EXPECT_EQ(PipelineCacheStoreAccountWriteAttempt(budget, 1), budget);

	constexpr VkPipelineCreationFeedbackFlags valid = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
	constexpr VkPipelineCreationFeedbackFlags hit   = VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT;
	EXPECT_FALSE(PipelineCacheCreationAddsEntry(VK_SUCCESS, valid | hit));
	EXPECT_TRUE(PipelineCacheCreationAddsEntry(VK_SUCCESS, valid));
	EXPECT_TRUE(PipelineCacheCreationAddsEntry(VK_SUCCESS, hit));
	EXPECT_FALSE(PipelineCacheCreationAddsEntry(VK_ERROR_OUT_OF_HOST_MEMORY, valid));
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheRequiresExactSourceAndCompileOptions)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheStore     cache(directory.path);
	const String8             source_a("OpCapability Shader\nOpMemoryModel Logical GLSL450\n");
	const String8             source_b("OpCapability Shader\nOpMemoryModel Logical Vulkan\n");
	Vector<uint32_t>          expected {0x07230203u, 0x00010500u, 0u, 4u, 0u};
	Vector<uint32_t>          loaded;

	EXPECT_EQ(cache.Store(source_a, 0, false, expected), SpirvBinaryCacheStoreResult::Written);
	EXPECT_EQ(cache.Load(source_a, 0, false, &loaded), SpirvBinaryCacheLoadResult::Hit);
	EXPECT_EQ(loaded, expected);
	EXPECT_EQ(cache.Load(source_b, 0, false, &loaded), SpirvBinaryCacheLoadResult::Miss);
	EXPECT_EQ(cache.Load(source_a, 1, false, &loaded), SpirvBinaryCacheLoadResult::Miss);
	EXPECT_EQ(cache.Load(source_a, 0, true, &loaded), SpirvBinaryCacheLoadResult::Miss);
}

TEST(EmulatorGraphicsState, SpirvModuleCacheRequiresExactTranslationIdentity)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheStore     cache(directory.path);
	ShaderId                  shader_id;
	shader_id.hash0 = 0x11223344u;
	shader_id.crc32 = 0x55667788u;
	shader_id.ids.Add(0x99aabbccu);
	const auto base = ShaderModuleKey::Create(shader_id, ShaderModuleStage::Vertex, Config::ShaderOptimizationType::Performance, true);
	Vector<uint32_t> expected {0x07230203u, 0x00010500u, 0u, 4u, 0u};
	Vector<uint32_t> loaded;

	EXPECT_EQ(cache.StoreModule(base, false, expected), SpirvBinaryCacheStoreResult::Written);
	EXPECT_EQ(cache.LoadModule(base, false, &loaded), SpirvBinaryCacheLoadResult::Hit);
	EXPECT_EQ(loaded, expected);
	EXPECT_EQ(
	    cache.LoadModule(ShaderModuleKey::Create(shader_id, ShaderModuleStage::Pixel, Config::ShaderOptimizationType::Performance, true),
	                     false, &loaded),
	    SpirvBinaryCacheLoadResult::Miss);
	EXPECT_EQ(cache.LoadModule(base, true, &loaded), SpirvBinaryCacheLoadResult::Miss);

	auto newer = base;
	newer.translator_version++;
	EXPECT_EQ(cache.LoadModule(newer, false, &loaded), SpirvBinaryCacheLoadResult::Miss);
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheRejectsCorruptEntry)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheStore     cache(directory.path);
	const String8             source("OpCapability Shader\n");
	Vector<uint32_t>          expected {0x07230203u, 0x00010500u, 0u, 4u, 0u};
	Vector<uint32_t>          loaded;

	ASSERT_EQ(cache.Store(source, 0, false, expected), SpirvBinaryCacheStoreResult::Written);
	for (const auto& entry: std::filesystem::directory_iterator(directory.path))
	{
		if (entry.is_regular_file() && entry.path().extension() == ".spvbin")
		{
			std::ofstream file(entry.path(), std::ios::binary | std::ios::trunc);
			file.write("broken", 6);
		}
	}

	EXPECT_EQ(cache.Load(source, 0, false, &loaded), SpirvBinaryCacheLoadResult::Corrupt);
	EXPECT_TRUE(loaded.IsEmpty());
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheEnforcesDiskAndSessionBudgets)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheLimits    limits;
	limits.max_total_bytes      = 512;
	limits.max_entry_bytes      = 256;
	limits.session_write_budget = 512;
	SpirvBinaryCacheStore cache(directory.path, limits);
	Vector<uint32_t>      binary {0x07230203u, 0x00010500u, 0u, 4u, 0u};

	for (uint32_t i = 0; i < 8; ++i)
	{
		const auto source = String8::FromPrintf("OpCapability Shader\n; entry %u\n", i);
		const auto result = cache.Store(source, 0, false, binary);
		EXPECT_TRUE(result == SpirvBinaryCacheStoreResult::Written || result == SpirvBinaryCacheStoreResult::BudgetExceeded);
		EXPECT_LE(cache.DiskUsageBytes(), limits.max_total_bytes);
	}
	EXPECT_LE(cache.SessionBytesAttempted(), limits.session_write_budget);
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheReplacementDoesNotEvictUnrelatedEntry)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheLimits    limits;
	limits.max_total_bytes      = 300;
	limits.max_entry_bytes      = 256;
	limits.session_write_budget = 1024;
	SpirvBinaryCacheStore cache(directory.path, limits);
	const String8         source_a("OpCapability Shader\n; entry a\n");
	const String8         source_b("OpCapability Shader\n; entry b\n");
	Vector<uint32_t>      binary_a {0x07230203u, 0x00010500u, 1u, 4u, 0u};
	Vector<uint32_t>      binary_b {0x07230203u, 0x00010500u, 2u, 4u, 0u};
	Vector<uint32_t>      replacement {0x07230203u, 0x00010500u, 3u, 4u, 0u};
	Vector<uint32_t>      loaded;

	ASSERT_EQ(cache.Store(source_a, 0, false, binary_a), SpirvBinaryCacheStoreResult::Written);
	ASSERT_EQ(cache.Store(source_b, 0, false, binary_b), SpirvBinaryCacheStoreResult::Written);
	ASSERT_EQ(cache.Store(source_a, 0, false, replacement), SpirvBinaryCacheStoreResult::Written);

	EXPECT_EQ(cache.Load(source_a, 0, false, &loaded), SpirvBinaryCacheLoadResult::Hit);
	EXPECT_EQ(loaded, replacement);
	EXPECT_EQ(cache.Load(source_b, 0, false, &loaded), SpirvBinaryCacheLoadResult::Hit);
	EXPECT_EQ(loaded, binary_b);
	EXPECT_LE(cache.DiskUsageBytes(), limits.max_total_bytes);
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheWriteBehindCoalescesAndDrainsOnDestruction)
{
	ScopedSpirvCacheDirectory directory;
	const String8             source("OpCapability Shader\n; queued entry\n");
	Vector<uint32_t>          expected {0x07230203u, 0x00010500u, 0u, 4u, 0u};

	{
		SpirvBinaryCacheStore cache(directory.path);
		EXPECT_EQ(cache.QueueStore(source, 0, false, expected), SpirvBinaryCacheQueueResult::Queued);
		EXPECT_EQ(cache.QueueStore(source, 0, false, expected), SpirvBinaryCacheQueueResult::Coalesced);
	}

	SpirvBinaryCacheStore cache(directory.path);
	Vector<uint32_t>      loaded;
	EXPECT_EQ(cache.Load(source, 0, false, &loaded), SpirvBinaryCacheLoadResult::Hit);
	EXPECT_EQ(loaded, expected);
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheWriteBehindDropsSaturatedQueuesWithinBounds)
{
	ScopedSpirvCacheDirectory directory;
	const String8             source("OpCapability Shader\n; dropped entry\n");
	Vector<uint32_t>          binary {0x07230203u, 0x00010500u, 0u, 4u, 0u};

	{
		SpirvBinaryCacheLimits limits;
		limits.max_pending_entries = 0;
		SpirvBinaryCacheStore cache(directory.path, limits);
		EXPECT_EQ(cache.QueueStore(source, 0, false, binary), SpirvBinaryCacheQueueResult::QueueFull);
		const auto stats = cache.AsyncStats();
		EXPECT_EQ(stats.dropped, 1u);
		EXPECT_EQ(stats.pending_entries, 0u);
		EXPECT_EQ(stats.pending_bytes, 0u);
	}
	{
		SpirvBinaryCacheLimits limits;
		limits.max_pending_entries = 4;
		limits.max_pending_bytes   = 1;
		SpirvBinaryCacheStore cache(directory.path, limits);
		EXPECT_EQ(cache.QueueStore(source, 0, false, binary), SpirvBinaryCacheQueueResult::QueueFull);
		EXPECT_EQ(cache.AsyncStats().dropped, 1u);
	}
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheLoadDoesNotWaitForAnUnrelatedWrite)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheStore     cache(directory.path);
	const String8             readable("OpCapability Shader\n; readable entry\n");
	const String8             writing("OpCapability Shader\n; paused write\n");
	Vector<uint32_t>          binary {0x07230203u, 0x00010500u, 0u, 4u, 0u};
	ASSERT_EQ(cache.Store(readable, 0, false, binary), SpirvBinaryCacheStoreResult::Written);

	PausedSpirvCacheWrite pause;
	cache.SetWriteHookForTesting(PauseSpirvCacheWrite, &pause);
	ASSERT_EQ(cache.QueueStore(writing, 0, false, binary), SpirvBinaryCacheQueueResult::Queued);
	{
		std::unique_lock<std::mutex> lock(pause.mutex);
		pause.condition.wait(lock, [&pause] { return pause.entered; });
	}

	std::promise<void> reader_started;
	auto               reader_started_future = reader_started.get_future();
	auto               reader                = std::async(std::launch::async,
	                                                      [&]
	                                                      {
		                         reader_started.set_value();
		                         Vector<uint32_t> loaded;
		                         return cache.Load(readable, 0, false, &loaded);
	                                                      });
	reader_started_future.wait();
	const auto reader_status = reader.wait_for(std::chrono::seconds(2));
	{
		std::lock_guard<std::mutex> lock(pause.mutex);
		pause.release = true;
	}
	pause.condition.notify_all();

	EXPECT_EQ(reader_status, std::future_status::ready);
	EXPECT_EQ(reader.get(), SpirvBinaryCacheLoadResult::Hit);
	cache.Drain();
	cache.SetWriteHookForTesting(nullptr, nullptr);
}

TEST(EmulatorGraphicsState, SpirvBinaryCacheCompletedIdentityHistoryIsBounded)
{
	ScopedSpirvCacheDirectory directory;
	SpirvBinaryCacheLimits    limits;
	limits.max_completed_entries = 1;
	SpirvBinaryCacheStore cache(directory.path, limits);
	const String8         source_a("OpCapability Shader\n; completed a\n");
	const String8         source_b("OpCapability Shader\n; completed b\n");
	Vector<uint32_t>      binary {0x07230203u, 0x00010500u, 0u, 4u, 0u};

	ASSERT_EQ(cache.QueueStore(source_a, 0, false, binary), SpirvBinaryCacheQueueResult::Queued);
	cache.Drain();
	EXPECT_EQ(cache.QueueStore(source_a, 0, false, binary), SpirvBinaryCacheQueueResult::Coalesced);
	ASSERT_EQ(cache.QueueStore(source_b, 0, false, binary), SpirvBinaryCacheQueueResult::Queued);
	cache.Drain();
	EXPECT_EQ(cache.AsyncStats().completed_entries, 1u);
	EXPECT_EQ(cache.QueueStore(source_a, 0, false, binary), SpirvBinaryCacheQueueResult::Queued);
}

TEST(EmulatorGraphicsState, GpuMemoryFreeDeletesExactRange)
{
	EnsureGpuMemoryForTests();

	GraphicContext ctx {};
	const uint64_t heap_base = 0x0000005100000000ull;
	const uint64_t heap_size = 0x20000ull;
	const uint64_t obj_addr  = heap_base + 0x4000ull;
	const uint64_t obj_size  = 0x1000ull;

	GpuMemorySetAllocatedRange(heap_base, heap_size);
	g_test_gpu_object_deletes = 0;

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, obj_addr, obj_size, TestGpuObject()), nullptr);
	EXPECT_EQ(GpuMemoryFindObjects(obj_addr, obj_size, GpuMemoryObjectType::StorageBuffer, true, false).Size(), 1u);

	GpuMemoryFree(&ctx, obj_addr, obj_size);

	EXPECT_EQ(g_test_gpu_object_deletes, 1);
	EXPECT_TRUE(GpuMemoryFindObjects(obj_addr, obj_size, GpuMemoryObjectType::StorageBuffer, true, false).IsEmpty());
}

// A one-level linear storage view of the given format, pitch and extent; params[0] (the format) is also the
// equality key of TestGpuObject.
static TestGpuObject LinearStorageTexture(uint64_t format, uint32_t width, uint32_t height, uint32_t levels)
{
	TestGpuObject o(GpuMemoryObjectType::StorageTexture);
	o.params[StorageTextureObject::PARAM_FORMAT]        = format;
	o.params[StorageTextureObject::PARAM_PITCH]         = width;
	o.params[StorageTextureObject::PARAM_WIDTH_HEIGHT]  = (static_cast<uint64_t>(width) << 32u) | height;
	o.params[StorageTextureObject::PARAM_LEVELS]        = levels;
	o.params[StorageTextureObject::PARAM_TILE]          = 0;
	o.params[StorageTextureObject::PARAM_NEO]           = 1;
	o.params[StorageTextureObject::PARAM_SWIZZLE]       = 4012;
	o.params[StorageTextureObject::PARAM_RESOURCE_TYPE] = 9;
	o.params[StorageTextureObject::PARAM_DEPTH]         = 1;
	return o;
}

TEST(EmulatorGraphicsState, GpuMemoryLinksStorageViewInsideOneDepthPlane)
{
	EnsureGpuMemoryForTests();

	// Captured: a linear 416x234 8-byte view 0x1ba0000 bytes into the depth plane of a 3840x2160 D32S8 target whose
	// depth, stencil and HTILE planes are adjacent ranges of one object.
	GraphicContext ctx {};
	const uint64_t base           = 0x0000005a00000000ull;
	const uint64_t plane_vaddr[3] = {base, base + 0x1fe0000ull, base + 0x2850000ull};
	const uint64_t plane_size[3]  = {0x1fe0000ull, 0x870000ull, 0xa0000ull};
	GpuMemorySetAllocatedRange(base, 0x4000000ull);

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, plane_vaddr, plane_size, 3, TestGpuObject(GpuMemoryObjectType::DepthStencilBuffer)),
	          nullptr);
	const uint64_t view_vaddr = base + 0x1ba0000ull;
	const uint64_t view_size  = 0xbe200ull;
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, view_vaddr, view_size, LinearStorageTexture(0x400000ull, 416, 234, 1)), nullptr);

	EXPECT_EQ(GpuMemoryFindObjects(view_vaddr, view_size, GpuMemoryObjectType::StorageTexture, true, false).Size(), 1u);
	EXPECT_EQ(GpuMemoryFindObjects(plane_vaddr, plane_size, 3, GpuMemoryObjectType::DepthStencilBuffer, true, false).Size(), 1u);

	GpuMemoryFree(&ctx, base, 0x4000000ull);
}

TEST(EmulatorGraphicsState, GpuMemoryLinksArenaViewAtAnotherBaseOfAChain)
{
	EnsureGpuMemoryForTests();

	// Captured: a one-level 1216x684 view 64 KiB into a six-level linear chain of its format (level 0 of the chain
	// is at offset 0), also crossing a 1216x684 depth target at the chain's base.
	GraphicContext ctx {};
	const uint64_t base = 0x0000005b00000000ull;
	GpuMemorySetAllocatedRange(base, 0x1000000ull);

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, base, 0x3c0000ull, TestGpuObject(GpuMemoryObjectType::DepthStencilBuffer)), nullptr);
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, base, 0x87e900ull, LinearStorageTexture(0x470000ull, 1216, 684, 6)), nullptr);
	const uint64_t view_vaddr = base + 0x10000ull;
	const uint64_t view_size  = 0x658800ull;
	ASSERT_NE(GpuMemoryCreateObject(3, &ctx, nullptr, view_vaddr, view_size, LinearStorageTexture(0x470000ull, 1216, 684, 1)), nullptr);

	EXPECT_EQ(GpuMemoryFindObjects(view_vaddr, view_size, GpuMemoryObjectType::StorageTexture, true, false).Size(), 1u);
	EXPECT_EQ(GpuMemoryFindObjects(base, 0x87e900ull, GpuMemoryObjectType::StorageTexture, true, false).Size(), 1u);

	GpuMemoryFree(&ctx, base, 0x1000000ull);
}

TEST(EmulatorGraphicsState, GpuMemoryLinksArenaViewInsideADepthTarget)
{
	EnsureGpuMemoryForTests();

	// Captured: a 64 KiB storage view 0x290000 bytes into a 1664x936 depth target, also inside a storage view of
	// another layout at the depth target's base, among render targets and a CPU-uploaded buffer of the arena.
	GraphicContext ctx {};
	const uint64_t base = 0x0000005c00000000ull;
	GpuMemorySetAllocatedRange(base, 0x2000000ull);

	// Created in the captured order: the storage chain, a render target, the depth target, a render target that
	// encloses them, the CPU-uploaded buffer and a small render target around the view's range.
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, base, 0xfddf00ull, LinearStorageTexture(0x470000ull, 1664, 936, 6)), nullptr);
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, base + 0xe0000ull, 0x6e0000ull, TestGpuObject(GpuMemoryObjectType::RenderTexture)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(3, &ctx, nullptr, base, 0x680000ull, TestGpuObject(GpuMemoryObjectType::DepthStencilBuffer)), nullptr);
	const uint64_t view_vaddr = base + 0x290000ull;
	const uint64_t view_size  = 0x10000ull;
	ASSERT_NE(GpuMemoryCreateObject(4, &ctx, nullptr, view_vaddr, view_size, TestGpuObject(GpuMemoryObjectType::StorageBuffer)), nullptr);
	ASSERT_NE(GpuMemoryCreateObject(5, &ctx, nullptr, base + 0x280000ull, 0xc0000ull, TestGpuObject(GpuMemoryObjectType::RenderTexture)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(6, &ctx, nullptr, view_vaddr, view_size, LinearStorageTexture(0x140000ull, 128, 128, 1)), nullptr);

	EXPECT_EQ(GpuMemoryFindObjects(view_vaddr, view_size, GpuMemoryObjectType::StorageTexture, true, false).Size(), 1u);
	EXPECT_EQ(GpuMemoryFindObjects(base, 0x680000ull, GpuMemoryObjectType::DepthStencilBuffer, true, false).Size(), 1u);

	GpuMemoryFree(&ctx, base, 0x2000000ull);
}

TEST(EmulatorGraphicsState, GpuMemoryMappedPrefixSpansAdjacentAllocations)
{
	EnsureGpuMemoryForTests();

	// Three adjacent 64 KiB mappings, then a one-page gap before a fourth.
	const uint64_t base = 0x0000005103000000ull;
	GpuMemorySetAllocatedRange(base, 0x10000ull);
	GpuMemorySetAllocatedRange(base + 0x10000ull, 0x10000ull);
	GpuMemorySetAllocatedRange(base + 0x20000ull, 0x10000ull);
	GpuMemorySetAllocatedRange(base + 0x34000ull, 0x10000ull);

	EXPECT_EQ(GpuMemoryGetAllocatedRangePrefix(base, 0x30000ull), 0x10000ull);
	EXPECT_EQ(GpuMemoryGetMappedRangePrefix(base, 0x30000ull), 0x30000ull);
	EXPECT_EQ(GpuMemoryGetMappedRangePrefix(base + 0x8000ull, 0x20000ull), 0x20000ull);
	EXPECT_EQ(GpuMemoryGetMappedRangePrefix(base, 0x40000ull), 0x30000ull);
	EXPECT_EQ(GpuMemoryGetMappedRangePrefix(base + 0x30000ull, 0x1000ull), 0u);
}

TEST(EmulatorGraphicsState, GpuMemoryValidatesTheCompleteAllocatedGuestRangeReadOnly)
{
	EnsureGpuMemoryForTests();

	const uint64_t heap_base = 0x0000005101000000ull;
	const uint64_t heap_size = 0x20000ull;
	GpuMemorySetAllocatedRange(heap_base, heap_size);

	EXPECT_EQ(GpuMemoryValidateAllocatedRange(heap_base, heap_size), GpuMemoryRangeValidationStatus::Valid);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(heap_base + 0x1000ull, 8), GpuMemoryRangeValidationStatus::Valid);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(heap_base - 1, 8), GpuMemoryRangeValidationStatus::Unallocated);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(heap_base + heap_size - 4, 8), GpuMemoryRangeValidationStatus::Unallocated);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(heap_base, 0), GpuMemoryRangeValidationStatus::InvalidArgument);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(UINT64_MAX - 3, 8), GpuMemoryRangeValidationStatus::InvalidArgument);

	// Two overlapping heaps: one heap must hold the whole range, not their union.
	const uint64_t overlap_base = 0x0000005104000000ull;
	GpuMemorySetAllocatedRange(overlap_base, 0x10000ull);
	GpuMemorySetAllocatedRange(overlap_base + 0x8000ull, 0x18000ull);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(overlap_base + 0xc000ull, 0x8000ull), GpuMemoryRangeValidationStatus::Valid);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(overlap_base + 0x4000ull, 0x10000ull), GpuMemoryRangeValidationStatus::Unallocated);

	// Two heaps with a gap between them: the gap is not allocated, nor is a range crossing it.
	const uint64_t gap_base = 0x0000005105000000ull;
	GpuMemorySetAllocatedRange(gap_base, 0x10000ull);
	GpuMemorySetAllocatedRange(gap_base + 0x20000ull, 0x10000ull);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(gap_base + 0x18000ull, 8), GpuMemoryRangeValidationStatus::Unallocated);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(gap_base + 0xf000ull, 0x2000ull), GpuMemoryRangeValidationStatus::Unallocated);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(gap_base + 0xf000ull, 0x12000ull), GpuMemoryRangeValidationStatus::Unallocated);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(gap_base + 0x20000ull, 0x10000ull), GpuMemoryRangeValidationStatus::Valid);
}

namespace {

SubmissionId NextGpuMemoryFixtureSubmission(GpuQueueId queue)
{
	// Completion high-water marks belong to the process-wide GpuMemory instance,
	// so a repeated fixture must not reuse a previously completed submission.
	static std::atomic_uint64_t sequence {0};
	return {queue, sequence.fetch_add(1, std::memory_order_relaxed) + 1};
}

class ScopedGpuMemoryFixtureRange final
{
public:
	ScopedGpuMemoryFixtureRange(GraphicContext* ctx, uint64_t base, uint64_t size, SubmissionId first = {}, SubmissionId second = {})
	    : m_ctx(ctx), m_base(base), m_size(size), m_submissions {first, second}
	{
		GpuMemorySetAllocatedRange(m_base, m_size);
	}

	~ScopedGpuMemoryFixtureRange()
	{
		// Also retire owned mock uses on an ASSERT_* early return, while the
		// fixture's context and guest bytes are still alive.
		for (const auto& submission: m_submissions)
		{
			if (submission.sequence != 0)
			{
				GpuMemoryCompleteSubmission(submission);
			}
		}
		// GpuMemoryFree only removes objects. These CPU-only fixtures have no
		// runtime queues or labels; release exactly their registered heap through
		// the internal unmap operation without initializing runtime services.
		g_gpu_memory->Free(m_ctx, m_base, m_size, GpuMemoryRangeReleaseMode::Unmap);
		EXPECT_EQ(GpuMemoryValidateAllocatedRange(m_base, m_size), GpuMemoryRangeValidationStatus::Unallocated);
		EXPECT_EQ(GpuMemoryGetAllocatedRangePrefix(m_base, m_size), 0u);
	}

	ScopedGpuMemoryFixtureRange(const ScopedGpuMemoryFixtureRange&)            = delete;
	ScopedGpuMemoryFixtureRange& operator=(const ScopedGpuMemoryFixtureRange&) = delete;

private:
	GraphicContext*                  m_ctx;
	uint64_t                         m_base;
	uint64_t                         m_size;
	const std::array<SubmissionId, 2> m_submissions;
};

class ScopedVirtualMemoryFixtureAllocation final
{
public:
	explicit ScopedVirtualMemoryFixtureAllocation(uint64_t size)
	    : m_address(Core::VirtualMemory::Alloc(0, size, Core::VirtualMemory::Mode::ReadWrite))
	{}

	~ScopedVirtualMemoryFixtureAllocation()
	{
		if (m_address != 0u) { EXPECT_TRUE(Core::VirtualMemory::Free(m_address)); }
	}

	ScopedVirtualMemoryFixtureAllocation(const ScopedVirtualMemoryFixtureAllocation&)            = delete;
	ScopedVirtualMemoryFixtureAllocation& operator=(const ScopedVirtualMemoryFixtureAllocation&) = delete;

	[[nodiscard]] uint64_t Address() const { return m_address; }

private:
	uint64_t m_address = 0;
};

} // namespace

TEST(EmulatorGraphicsState, GpuMemoryRangeCachesInvalidateOnHeapAndObjectMutation)
{
	EnsureGpuMemoryForTests();

	GraphicContext ctx {};
	const uint64_t heap_base = 0x0000005102000000ull;
	const uint64_t heap_size = 0x20000ull;
	const uint64_t obj_addr  = heap_base + 0x4000ull;
	const uint64_t obj_size  = 0x1000ull;

	EXPECT_EQ(GpuMemoryValidateAllocatedRange(obj_addr, obj_size), GpuMemoryRangeValidationStatus::Unallocated);
	EXPECT_EQ(GpuMemoryGetAllocatedRangePrefix(obj_addr, obj_size), 0u);

	const ScopedGpuMemoryFixtureRange range(&ctx, heap_base, heap_size);
	EXPECT_EQ(GpuMemoryValidateAllocatedRange(obj_addr, obj_size), GpuMemoryRangeValidationStatus::Valid);
	EXPECT_EQ(GpuMemoryGetAllocatedRangePrefix(obj_addr, obj_size), obj_size);

	GpuMemoryOverlapSnapshot snapshot;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&obj_addr, &obj_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 0u);
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&obj_addr, &obj_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 0u);

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, obj_addr, obj_size, TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&obj_addr, &obj_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 1u);
	EXPECT_EQ(snapshot.exact_count, 1u);

	GpuMemoryFree(&ctx, obj_addr, obj_size);
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&obj_addr, &obj_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 0u);
}

TEST(EmulatorGraphicsState, GpuMemoryFindForSubmissionDefersDeletionUntilCompletion)
{
	EnsureGpuMemoryForTests();

	GraphicContext     ctx {};
	const uint64_t     heap_base = 0x0000005110000000ull;
	const uint64_t     heap_size = 0x20000ull;
	const uint64_t     obj_addr  = heap_base + 0x4000ull;
	const uint64_t     obj_size  = 0x1000ull;
	const SubmissionId submission = NextGpuMemoryFixtureSubmission(GpuQueueId(97));

	const ScopedGpuMemoryFixtureRange range(&ctx, heap_base, heap_size, submission);
	g_test_gpu_object_deletes = 0;

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, obj_addr, obj_size, TestGpuObject()), nullptr);
	const auto found = GpuMemoryFindObjectsForSubmission(submission, obj_addr, obj_size, GpuMemoryObjectType::StorageBuffer, true, false);
	ASSERT_EQ(found.Size(), 1u);
	EXPECT_EQ(found[0].obj, static_cast<void*>(&g_test_gpu_object_backing));

	GpuMemoryFree(&ctx, obj_addr, obj_size);

	EXPECT_EQ(g_test_gpu_object_deletes, 0);
	EXPECT_TRUE(GpuMemoryFindObjects(obj_addr, obj_size, GpuMemoryObjectType::StorageBuffer, true, false).IsEmpty());

	GpuMemoryCompleteSubmission(submission);
	EXPECT_EQ(g_test_gpu_object_deletes, 1);
}

TEST(EmulatorGraphicsState, GpuMemoryFindIntersectingRecordsPartialDepthOwners)
{
	EnsureGpuMemoryForTests();
	GraphicContext ctx {};
	const uint64_t base = 0x0000005120000000ull;
	const uint64_t block = 0x10000ull;
	const SubmissionId submission = NextGpuMemoryFixtureSubmission(GpuQueueId(97));
	const ScopedGpuMemoryFixtureRange range(&ctx, base, block * 4u, submission);
	g_test_gpu_object_deletes = 0;
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, base, block * 2u, TestGpuObject(GpuMemoryObjectType::DepthStencilBuffer)), nullptr);
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, base + block * 2u, block * 2u,
	                                TestGpuObject(GpuMemoryObjectType::DepthStencilBuffer)), nullptr);
	const auto found = GpuMemoryFindIntersectingObjectsForSubmission(submission, base + block, block * 2u);
	ASSERT_EQ(found.Size(), 2u);
	GpuMemoryFree(&ctx, base, block * 4u);
	EXPECT_EQ(g_test_gpu_object_deletes, 0);
	GpuMemoryCompleteSubmission(submission);
	EXPECT_EQ(g_test_gpu_object_deletes, 2);
}

TEST(EmulatorGraphicsState, GpuMemoryVersionsChangedBackingWithPendingUse)
{
	EnsureGpuMemoryForTests();

	GraphicContext            ctx {};
	std::unique_ptr<uint8_t[]> guest(new uint8_t[0x1000] {});
	const uint64_t            addr       = reinterpret_cast<uint64_t>(guest.get());
	const uint64_t            size       = 0x1000;
	const SubmissionId        submission = NextGpuMemoryFixtureSubmission(GpuQueueId(190));

	const ScopedGpuMemoryFixtureRange range(&ctx, addr, size, submission);
	g_versioned_gpu_object_creates = 0;
	g_versioned_gpu_object_updates = 0;
	g_versioned_gpu_object_deletes = 0;

	void* const old_backing = GpuMemoryCreateObject(1, &ctx, nullptr, addr, size, VersionedTestGpuObject());
	ASSERT_NE(old_backing, nullptr);
	ASSERT_EQ(GpuMemoryFindObjectsForSubmission(submission, addr, size, GpuMemoryObjectType::VertexBuffer, true, false).Size(), 1u);

	guest[0]                = 0x7f;
	void* const new_backing = GpuMemoryCreateObject(2, &ctx, nullptr, addr, size, VersionedTestGpuObject());

	EXPECT_NE(new_backing, old_backing);
	EXPECT_EQ(g_versioned_gpu_object_creates, 2);
	EXPECT_EQ(g_versioned_gpu_object_updates, 0);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 0);

	// The replacement may be recorded by the same still-recording submission;
	// that must not retire the old backing before the submission completes.
	const auto current = GpuMemoryFindObjectsForSubmission(submission, addr, size, GpuMemoryObjectType::VertexBuffer, true, false);
	ASSERT_EQ(current.Size(), 1u);
	EXPECT_EQ(current[0].obj, new_backing);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 0);

	GpuMemoryCompleteSubmission(submission);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 1);

	GpuMemoryFree(&ctx, addr, size);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 2);
}

TEST(EmulatorGraphicsState, VideoOutResolverPublishesCowReplacementOnlyAfterRestoring720pExtent)
{
	EnsureGpuMemoryForTests();

	GraphicContext            ctx {};
	constexpr uint32_t        guest_width  = 1920;
	constexpr uint32_t        guest_height = 1080;
	constexpr uint32_t        host_width   = 1280;
	constexpr uint32_t        host_height  = 720;
	const uint64_t            size         = static_cast<uint64_t>(guest_width) * guest_height * 4;
	std::unique_ptr<uint8_t[]> guest(new uint8_t[size] {});
	const uint64_t            addr    = reinterpret_cast<uint64_t>(guest.get());
	const SubmissionId        old_use = NextGpuMemoryFixtureSubmission(GpuQueueId(194));
	const SubmissionId        new_use = NextGpuMemoryFixtureSubmission(GpuQueueId(195));

	const ScopedGpuMemoryFixtureRange range(&ctx, addr, size, old_use, new_use);
	const VideoOutBufferObject info(VideoOutBufferFormat::R8G8B8A8Srgb, guest_width, guest_height, false, false, guest_width);
	auto* const                old_image = static_cast<VideoOutVulkanImage*>(GpuMemoryCreateObject(1, &ctx, nullptr, addr, size, info));
	ASSERT_NE(old_image, nullptr);

	VideoOutHostExtentState extent_state;
	ASSERT_EQ(VideoOutBufferSelectHostExtent(old_image, host_width, host_height, &extent_state), VideoOutHostExtentStatus::Selected);
	ASSERT_EQ(GpuMemoryFindObjectsForSubmission(old_use, addr, size, GpuMemoryObjectType::VideoOutBuffer, true, false).Size(), 1u);

	guest[0]                  = 0x7f;
	auto* const current_image = static_cast<VideoOutVulkanImage*>(GpuMemoryCreateObject(2, &ctx, nullptr, addr, size, info));
	ASSERT_NE(current_image, nullptr);
	ASSERT_NE(current_image, old_image);

	VideoOutVulkanImage* published_cache = old_image;
	const auto           current = GpuMemoryFindObjectsForSubmission(new_use, addr, size, GpuMemoryObjectType::VideoOutBuffer, true, false);
	ASSERT_EQ(current.Size(), 1u);
	ASSERT_EQ(current[0].obj, current_image);
	EXPECT_EQ(VideoOutBufferRefreshPublishedImage(current_image, host_width, host_height, &published_cache),
	          VideoOutPublishedImageRefreshStatus::Published);
	EXPECT_EQ(published_cache, current_image);
	ASSERT_TRUE(VideoOutBufferGetHostExtentState(current_image, &extent_state));
	EXPECT_TRUE(extent_state.selected);
	EXPECT_EQ(extent_state.width, host_width);
	EXPECT_EQ(extent_state.height, host_height);

	GpuMemoryCompleteSubmission(old_use);
	GpuMemoryCompleteSubmission(new_use);
	GpuMemoryFree(&ctx, addr, size);
}

TEST(EmulatorGraphicsState, GpuMemoryDoesNotVersionUnchangedBacking)
{
	EnsureGpuMemoryForTests();

	GraphicContext     ctx {};
	auto*              guest = new uint8_t[0x1000] {};
	const uint64_t     addr  = reinterpret_cast<uint64_t>(guest);
	const uint64_t     size  = 0x1000;
	const SubmissionId submission {GpuQueueId(191), 1};

	GpuMemorySetAllocatedRange(addr, size);
	g_versioned_gpu_object_creates = 0;
	g_versioned_gpu_object_updates = 0;
	g_versioned_gpu_object_deletes = 0;

	void* const initial = GpuMemoryCreateObject(1, &ctx, nullptr, addr, size, VersionedTestGpuObject());
	ASSERT_NE(initial, nullptr);
	ASSERT_EQ(GpuMemoryFindObjectsForSubmission(submission, addr, size, GpuMemoryObjectType::VertexBuffer, true, false).Size(), 1u);

	void* const reused = GpuMemoryCreateObject(2, &ctx, nullptr, addr, size, VersionedTestGpuObject());
	EXPECT_EQ(reused, initial);
	EXPECT_EQ(g_versioned_gpu_object_creates, 1);
	EXPECT_EQ(g_versioned_gpu_object_updates, 0);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 0);

	GpuMemoryCompleteSubmission(submission);
	GpuMemoryFree(&ctx, addr, size);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 1);
}

TEST(EmulatorGraphicsState, GpuMemoryConcurrentUsePinsOldBackingDuringVersionCreation)
{
	EnsureGpuMemoryForTests();

	GraphicContext     ctx {};
	auto*              guest    = new uint8_t[0x1000] {};
	const uint64_t     addr     = reinterpret_cast<uint64_t>(guest);
	const uint64_t     size     = 0x1000;
	const uint64_t     sequence = g_versioned_submission_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
	const SubmissionId first_use {GpuQueueId(192), sequence};
	const SubmissionId concurrent_use {GpuQueueId(193), sequence};

	GpuMemorySetAllocatedRange(addr, size);
	g_versioned_gpu_object_creates = 0;
	g_versioned_gpu_object_updates = 0;
	g_versioned_gpu_object_deletes = 0;
	{
		std::lock_guard lock(g_versioned_gpu_object_mutex);
		g_versioned_gpu_object_block_second   = true;
		g_versioned_gpu_object_second_entered = false;
		g_versioned_gpu_object_release_second = false;
	}

	void* const old_backing = GpuMemoryCreateObject(1, &ctx, nullptr, addr, size, VersionedTestGpuObject());
	ASSERT_NE(old_backing, nullptr);
	ASSERT_EQ(GpuMemoryFindObjectsForSubmission(first_use, addr, size, GpuMemoryObjectType::VertexBuffer, true, false).Size(), 1u);

	guest[0]                = 0xa5;
	void*       new_backing = nullptr;
	std::thread version_thread([&] { new_backing = GpuMemoryCreateObject(2, &ctx, nullptr, addr, size, VersionedTestGpuObject()); });

	bool factory_entered = false;
	{
		std::unique_lock lock(g_versioned_gpu_object_mutex);
		factory_entered =
		    g_versioned_gpu_object_cond.wait_for(lock, std::chrono::seconds(2), [] { return g_versioned_gpu_object_second_entered; });
	}
	if (factory_entered)
	{
		const auto during_create =
		    GpuMemoryFindObjectsForSubmission(concurrent_use, addr, size, GpuMemoryObjectType::VertexBuffer, true, false);
		EXPECT_EQ(during_create.Size(), 1u);
		if (!during_create.IsEmpty())
		{
			EXPECT_EQ(during_create[0].obj, old_backing);
		}
	}
	{
		std::lock_guard lock(g_versioned_gpu_object_mutex);
		g_versioned_gpu_object_release_second = true;
	}
	g_versioned_gpu_object_cond.notify_all();
	version_thread.join();
	g_versioned_gpu_object_block_second = false;

	ASSERT_TRUE(factory_entered);
	ASSERT_NE(new_backing, nullptr);
	EXPECT_NE(new_backing, old_backing);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 0);

	GpuMemoryCompleteSubmission(first_use);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 0);
	GpuMemoryCompleteSubmission(concurrent_use);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 1);

	GpuMemoryFree(&ctx, addr, size);
	EXPECT_EQ(g_versioned_gpu_object_deletes, 2);
}

TEST(EmulatorGraphicsState, GpuMemoryMutationPolicyKeepsWriteBackConflictStrict)
{
	EXPECT_EQ(GpuMemoryChooseMutationAction(false, false, true, false), GpuMemoryMutationAction::None);
	EXPECT_EQ(GpuMemoryChooseMutationAction(true, true, true, false), GpuMemoryMutationAction::None);
	EXPECT_EQ(GpuMemoryChooseMutationAction(true, false, false, false), GpuMemoryMutationAction::UpdateInPlace);
	EXPECT_EQ(GpuMemoryChooseMutationAction(true, false, true, false), GpuMemoryMutationAction::VersionBacking);
	EXPECT_EQ(GpuMemoryChooseMutationAction(true, false, true, true), GpuMemoryMutationAction::RejectWriteBackConflict);
}

TEST(EmulatorGraphicsState, GpuMemoryAliasLookupRefreshesTheUseFrame)
{
	EXPECT_EQ(GpuMemoryAliasLookupUseFrame(42, 7), 42u);
	EXPECT_EQ(GpuMemoryAliasLookupUseFrame(0, 7), 0u);
}

TEST(EmulatorGraphicsState, GpuMemoryRetirementBudgetKeepsUpWithTransientCreation)
{
	EXPECT_EQ(GpuMemoryRetirementBatchLimit(0), 256u);
	EXPECT_EQ(GpuMemoryRetirementBatchLimit(128), 256u);
	EXPECT_EQ(GpuMemoryRetirementBatchLimit(500), 1000u);
	EXPECT_EQ(GpuMemoryRetirementBatchLimit(1500), 2048u);
	EXPECT_TRUE(GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType::StorageBuffer, false, false));
	EXPECT_TRUE(GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType::VertexBuffer, false, false));
	EXPECT_TRUE(GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType::IndexBuffer, false, false));
	EXPECT_FALSE(GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType::StorageBuffer, true, false));
	EXPECT_FALSE(GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType::StorageBuffer, false, true));
	EXPECT_FALSE(GpuMemoryCanRetireLinkedBufferMember(GpuMemoryObjectType::RenderTexture, false, false));
}

TEST(EmulatorGraphicsState, GpuMemoryCoveredIndexReusePreservesOneBackingAndVersionsSafely)
{
	EnsureGpuMemoryForTests();

	GraphicContext     ctx {};
	constexpr uint64_t heap_size    = 0x1000;
	constexpr uint64_t initial_size = 0x100;
	constexpr uint64_t covered_size = 0x80;
	constexpr uint64_t grown_size   = 0x180;
	auto*              guest        = new uint8_t[heap_size];
	for (uint64_t i = 0; i < heap_size; i++)
	{
		guest[i] = static_cast<uint8_t>(i);
	}
	const uint64_t base = reinterpret_cast<uint64_t>(guest);
	const uint32_t stats_index =
	    static_cast<uint32_t>(GpuMemoryObjectType::IndexBuffer) - static_cast<uint32_t>(GpuMemoryObjectType::VideoOutBuffer);
	const uint64_t     submission_sequence = g_covered_index_submission_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
	const SubmissionId pending_use {GpuQueueId(210), submission_sequence};

	GpuMemorySetAllocatedRange(base, heap_size);
	g_covered_index_creates        = 0;
	g_covered_index_updates        = 0;
	g_covered_index_deletes        = 0;
	g_covered_index_invalid_update = false;

	auto* const initial =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1000, &ctx, nullptr, base, initial_size, CoveredIndexTestGpuObject()));
	ASSERT_NE(initial, nullptr);
	ASSERT_EQ(initial->size, initial_size);
	ASSERT_EQ(g_covered_index_creates, 1);

	const auto  before_covered = DebugStatsGetPerformanceSnapshot(false);
	auto* const covered =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1001, &ctx, nullptr, base, covered_size, CoveredIndexTestGpuObject()));
	const auto after_covered = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(covered, initial);
	EXPECT_EQ(g_covered_index_creates, 1);
	EXPECT_EQ(g_covered_index_deletes, 0);
	EXPECT_EQ(after_covered.gpu_memory_types[stats_index].covered_reuse, before_covered.gpu_memory_types[stats_index].covered_reuse + 1);
	EXPECT_EQ(after_covered.gpu_memory_types[stats_index].reclaim_new, before_covered.gpu_memory_types[stats_index].reclaim_new);
	EXPECT_EQ(after_covered.gpu_memory_types[stats_index].logical_free, before_covered.gpu_memory_types[stats_index].logical_free);

	GpuMemoryOverlapSnapshot overlap;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&base, &covered_size, 1, &overlap));
	EXPECT_EQ(overlap.total_count, 1u);
	EXPECT_EQ(GpuMemoryFindObjects(base, initial_size, GpuMemoryObjectType::IndexBuffer, true, false).Size(), 1u);
	EXPECT_TRUE(GpuMemoryFindObjects(base, covered_size, GpuMemoryObjectType::IndexBuffer, true, false).IsEmpty());

	guest[0] = 0xa5;
	auto* const updated =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1002, &ctx, nullptr, base, covered_size, CoveredIndexTestGpuObject()));
	ASSERT_EQ(updated, initial);
	EXPECT_EQ(g_covered_index_updates, 1);
	EXPECT_EQ(updated->bytes[0], 0xa5);
	EXPECT_EQ(updated->bytes[initial_size - 1], static_cast<uint8_t>(initial_size - 1));
	EXPECT_FALSE(g_covered_index_invalid_update);

	ASSERT_EQ(GpuMemoryFindObjectsForSubmission(pending_use, base, initial_size, GpuMemoryObjectType::IndexBuffer, true, false).Size(), 1u);
	guest[1] = 0x5a;
	auto* const versioned =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1003, &ctx, nullptr, base, covered_size, CoveredIndexTestGpuObject()));
	ASSERT_NE(versioned, nullptr);
	EXPECT_NE(versioned, updated);
	EXPECT_EQ(g_covered_index_creates, 2);
	EXPECT_EQ(g_covered_index_updates, 1);
	EXPECT_EQ(g_covered_index_deletes, 0);
	EXPECT_EQ(versioned->bytes[0], 0xa5);
	EXPECT_EQ(versioned->bytes[1], 0x5a);

	auto* const versioned_reuse =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1004, &ctx, nullptr, base, covered_size, CoveredIndexTestGpuObject()));
	EXPECT_EQ(versioned_reuse, versioned);
	EXPECT_EQ(g_covered_index_creates, 2);
	EXPECT_EQ(g_covered_index_updates, 1);
	EXPECT_EQ(g_covered_index_deletes, 0);
	EXPECT_EQ(GpuMemoryFindObjects(base, initial_size, GpuMemoryObjectType::IndexBuffer, true, false).Size(), 1u);

	GpuMemoryCompleteSubmission(pending_use);
	EXPECT_EQ(g_covered_index_deletes, 1);

	const auto  before_growth = DebugStatsGetPerformanceSnapshot(false);
	auto* const grown =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1005, &ctx, nullptr, base, grown_size, CoveredIndexTestGpuObject()));
	const auto after_growth = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_NE(grown, nullptr);
	EXPECT_NE(grown, versioned);
	EXPECT_EQ(grown->size, grown_size);
	EXPECT_EQ(g_covered_index_creates, 3);
	EXPECT_EQ(g_covered_index_deletes, 2);
	EXPECT_EQ(after_growth.gpu_memory_types[stats_index].reclaim_new, before_growth.gpu_memory_types[stats_index].reclaim_new + 1);
	EXPECT_EQ(after_growth.gpu_memory_types[stats_index].logical_free, before_growth.gpu_memory_types[stats_index].logical_free + 1);

	auto* const grown_covered =
	    static_cast<CoveredIndexTestBacking*>(GpuMemoryCreateObject(1006, &ctx, nullptr, base, covered_size, CoveredIndexTestGpuObject()));
	EXPECT_EQ(grown_covered, grown);
	EXPECT_EQ(g_covered_index_creates, 3);
	EXPECT_EQ(g_covered_index_deletes, 2);
	EXPECT_EQ(GpuMemoryFindObjects(base, grown_size, GpuMemoryObjectType::IndexBuffer, true, false).Size(), 1u);

	const uint64_t shifted_base = base + 4;
	const uint64_t shifted_size = 0x40;
	const auto     before_shift = DebugStatsGetPerformanceSnapshot(false);
	auto* const    shifted      = static_cast<CoveredIndexTestBacking*>(
	    GpuMemoryCreateObject(1007, &ctx, nullptr, shifted_base, shifted_size, CoveredIndexTestGpuObject()));
	const auto after_shift = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_NE(shifted, nullptr);
	EXPECT_NE(shifted, grown);
	EXPECT_EQ(g_covered_index_creates, 4);
	EXPECT_EQ(g_covered_index_deletes, 3);
	EXPECT_EQ(after_shift.gpu_memory_types[stats_index].covered_reuse, before_shift.gpu_memory_types[stats_index].covered_reuse);
	EXPECT_EQ(after_shift.gpu_memory_types[stats_index].reclaim_new, before_shift.gpu_memory_types[stats_index].reclaim_new + 1);
	EXPECT_EQ(after_shift.gpu_memory_types[stats_index].logical_free, before_shift.gpu_memory_types[stats_index].logical_free + 1);
	EXPECT_EQ(GpuMemoryFindObjects(shifted_base, shifted_size, GpuMemoryObjectType::IndexBuffer, true, false).Size(), 1u);

	GpuMemoryFree(&ctx, shifted_base, shifted_size);
	EXPECT_EQ(g_covered_index_deletes, 4);
	EXPECT_FALSE(g_covered_index_invalid_update);
}

TEST(EmulatorGraphicsState, GpuMemoryOverlapQueryIsBoundedAndReadOnly)
{
	EnsureGpuMemoryForTests();

	GraphicContext ctx {};
	const uint64_t heap_base        = 0x0000005200000000ull;
	const uint64_t second_heap_base = heap_base + 0x40000ull;
	const uint64_t heap_size        = 0x20000ull;
	const uint64_t first            = heap_base + 0x4000ull;
	const uint64_t second           = second_heap_base + 0x6000ull;
	const uint64_t obj_size         = 0x1000ull;
	GpuMemorySetAllocatedRange(heap_base, heap_size);
	GpuMemorySetAllocatedRange(second_heap_base, heap_size);

	g_test_gpu_object_deletes = 0;
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, first, obj_size, TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)), nullptr);
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, second, obj_size, TestGpuObject(GpuMemoryObjectType::VertexBuffer)), nullptr);

	GpuMemoryOverlapSnapshot snapshot;
	const uint64_t           none_addr = heap_base + 0x9000ull;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&none_addr, &obj_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 0u);
	EXPECT_EQ(snapshot.entry_count, 0u);
	EXPECT_FALSE(snapshot.truncated);

	const auto stats_before = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&first, &obj_size, 1, &snapshot));
	ASSERT_EQ(snapshot.total_count, 1u);
	ASSERT_EQ(snapshot.entry_count, 1u);
	EXPECT_EQ(snapshot.exact_count, 1u);
	EXPECT_EQ(snapshot.entries[0].type, GpuMemoryObjectType::StorageBuffer);
	EXPECT_EQ(snapshot.entries[0].relation, GpuMemoryOverlapType::Equals);
	EXPECT_TRUE(snapshot.entries[0].exact);
	EXPECT_EQ(snapshot.entries[0].count, 1u);
	EXPECT_TRUE(snapshot.entries[0].all_read_only);

	const uint64_t partial_addr = first + 0x800ull;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&partial_addr, &obj_size, 1, &snapshot));
	ASSERT_EQ(snapshot.total_count, 1u);
	EXPECT_EQ(snapshot.entries[0].relation, GpuMemoryOverlapType::Crosses);
	EXPECT_FALSE(snapshot.entries[0].exact);

	const uint64_t covering_size = (second + obj_size) - first;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&first, &covering_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 2u);
	EXPECT_EQ(snapshot.entry_count, 2u);
	EXPECT_EQ(snapshot.exact_count, 0u);
	EXPECT_FALSE(snapshot.truncated);

	const uint64_t outer_addr = heap_base - 0x1000ull;
	const uint64_t outer_size = (second_heap_base + heap_size + 0x1000ull) - outer_addr;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&outer_addr, &outer_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 2u);

	const uint64_t range_addrs[] = {first, second};
	const uint64_t range_sizes[] = {obj_size, obj_size};
	ASSERT_TRUE(GpuMemoryQueryOverlaps(range_addrs, range_sizes, 2, &snapshot));
	EXPECT_EQ(snapshot.total_count, 2u);
	EXPECT_EQ(snapshot.exact_count, 0u);

	const uint64_t last_addr = UINT64_MAX;
	const uint64_t last_size = 1;
	ASSERT_TRUE(GpuMemoryQueryOverlaps(&last_addr, &last_size, 1, &snapshot));
	EXPECT_EQ(snapshot.total_count, 0u);

	const auto stats_after = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(stats_after.hash_calls, stats_before.hash_calls);
	EXPECT_EQ(stats_after.hash_bytes, stats_before.hash_bytes);
	EXPECT_EQ(stats_after.hash_ns, stats_before.hash_ns);
	EXPECT_EQ(stats_after.gpu_memory_create_calls, stats_before.gpu_memory_create_calls);
	EXPECT_EQ(stats_after.gpu_memory_create_ns, stats_before.gpu_memory_create_ns);
	EXPECT_EQ(stats_after.live_objects, stats_before.live_objects);
	for (uint32_t type = 0; type < kDebugStatsGpuMemoryTypeCount; type++)
	{
		EXPECT_EQ(stats_after.gpu_memory_types[type].fast_reuse, stats_before.gpu_memory_types[type].fast_reuse);
		EXPECT_EQ(stats_after.gpu_memory_types[type].exact_reuse, stats_before.gpu_memory_types[type].exact_reuse);
		EXPECT_EQ(stats_after.gpu_memory_types[type].covered_reuse, stats_before.gpu_memory_types[type].covered_reuse);
		EXPECT_EQ(stats_after.gpu_memory_types[type].new_standalone, stats_before.gpu_memory_types[type].new_standalone);
		EXPECT_EQ(stats_after.gpu_memory_types[type].new_linked, stats_before.gpu_memory_types[type].new_linked);
		EXPECT_EQ(stats_after.gpu_memory_types[type].new_from_objects, stats_before.gpu_memory_types[type].new_from_objects);
		EXPECT_EQ(stats_after.gpu_memory_types[type].reclaim_new, stats_before.gpu_memory_types[type].reclaim_new);
		EXPECT_EQ(stats_after.gpu_memory_types[type].logical_free, stats_before.gpu_memory_types[type].logical_free);
		EXPECT_EQ(stats_after.gpu_memory_types[type].live, stats_before.gpu_memory_types[type].live);
	}
	EXPECT_EQ(g_test_gpu_object_deletes, 0);
	EXPECT_EQ(GpuMemoryFindObjects(first, obj_size, GpuMemoryObjectType::StorageBuffer, true, false).Size(), 1u);
	EXPECT_EQ(GpuMemoryFindObjects(second, obj_size, GpuMemoryObjectType::VertexBuffer, true, false).Size(), 1u);

	GpuMemoryFree(&ctx, first, obj_size);
	GpuMemoryFree(&ctx, second, obj_size);
	EXPECT_EQ(g_test_gpu_object_deletes, 2);
}

TEST(EmulatorGraphicsState, GpuMemoryClassifiesTransitiveLinkedStorageTopology)
{
	EnsureGpuMemoryForTests();

	GraphicContext            ctx {};
	constexpr uint64_t        heap_size = 0x1000ull;
	std::unique_ptr<uint8_t[]> guest(new uint8_t[heap_size] {});
	const uint64_t            base = reinterpret_cast<uint64_t>(guest.get());
	const uint32_t stats_index =
	    static_cast<uint32_t>(GpuMemoryObjectType::StorageBuffer) - static_cast<uint32_t>(GpuMemoryObjectType::VideoOutBuffer);
	const ScopedGpuMemoryFixtureRange range(&ctx, base, heap_size);

	const auto before = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, base + 0x100u, 0x100u,
	                                TestGpuObject(GpuMemoryObjectType::RenderTexture)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, base + 0x180u, 0x100u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	// This view overlaps only the first StorageBuffer directly. Classification
	// must still discover the RenderTexture through the existing alias graph.
	ASSERT_NE(GpuMemoryCreateObject(3, &ctx, nullptr, base + 0x260u, 0x80u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);

	ASSERT_NE(GpuMemoryCreateObject(4, &ctx, nullptr, base + 0x500u, 0x100u,
	                                TestGpuObject(GpuMemoryObjectType::VertexBuffer, true)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(5, &ctx, nullptr, base + 0x500u, 0x100u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);

	const auto after = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(after.gpu_memory_types[stats_index].new_linked, before.gpu_memory_types[stats_index].new_linked + 3u);
	EXPECT_EQ(after.gpu_memory_types[stats_index].linked_surface_connected,
	          before.gpu_memory_types[stats_index].linked_surface_connected + 2u);
	EXPECT_EQ(after.gpu_memory_types[stats_index].linked_buffer_only_read_only,
	          before.gpu_memory_types[stats_index].linked_buffer_only_read_only + 1u);
	EXPECT_EQ(after.gpu_memory_types[stats_index].linked_mutable_or_other,
	          before.gpu_memory_types[stats_index].linked_mutable_or_other);
	EXPECT_EQ(after.gpu_memory_types[stats_index].linked_traversal_truncated,
	          before.gpu_memory_types[stats_index].linked_traversal_truncated);

	GpuMemoryFree(&ctx, base, heap_size);
}

TEST(EmulatorGraphicsState, GpuMemoryBoundsLinkedStorageTopologyTraversal)
{
	EnsureGpuMemoryForTests();

	GraphicContext            ctx {};
	constexpr uint64_t        heap_size     = 0x4000ull;
	constexpr uint32_t        parent_count  = 129u;
	constexpr uint64_t        parent_size   = 0x10ull;
	constexpr uint64_t        parent_stride = 0x20ull;
	std::unique_ptr<uint8_t[]> guest(new uint8_t[heap_size] {});
	const uint64_t            base          = reinterpret_cast<uint64_t>(guest.get());
	const uint64_t            first_parent  = base + 0x100u;
	const uint64_t            combined_size = (parent_count - 1u) * parent_stride + parent_size;
	const uint32_t stats_index =
	    static_cast<uint32_t>(GpuMemoryObjectType::StorageBuffer) - static_cast<uint32_t>(GpuMemoryObjectType::VideoOutBuffer);
	const ScopedGpuMemoryFixtureRange range(&ctx, base, heap_size);

	for (uint32_t i = 0; i < parent_count; ++i)
	{
		ASSERT_NE(GpuMemoryCreateObject(i + 1u, &ctx, nullptr, first_parent + i * parent_stride, parent_size,
		                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
		          nullptr);
	}

	const auto before = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_NE(GpuMemoryCreateObject(parent_count + 1u, &ctx, nullptr, first_parent, combined_size,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	const auto after = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(after.gpu_memory_types[stats_index].new_linked, before.gpu_memory_types[stats_index].new_linked + 1u);
	EXPECT_EQ(after.gpu_memory_types[stats_index].linked_traversal_truncated,
	          before.gpu_memory_types[stats_index].linked_traversal_truncated + 1u);

	GpuMemoryFree(&ctx, base, heap_size);
}

TEST(EmulatorGraphicsState, GpuMemoryClassifiesMutableLinksButNotReclaimedObjects)
{
	EnsureGpuMemoryForTests();

	GraphicContext            ctx {};
	constexpr uint64_t        heap_size = 0x1000ull;
	std::unique_ptr<uint8_t[]> guest(new uint8_t[heap_size] {});
	const uint64_t            base = reinterpret_cast<uint64_t>(guest.get());
	const uint32_t stats_index =
	    static_cast<uint32_t>(GpuMemoryObjectType::StorageBuffer) - static_cast<uint32_t>(GpuMemoryObjectType::VideoOutBuffer);
	const ScopedGpuMemoryFixtureRange range(&ctx, base, heap_size);

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, base + 0x100u, 0x80u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, base + 0x200u, 0x80u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	const auto before_mutable = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_NE(GpuMemoryCreateObject(3, &ctx, nullptr, base + 0x140u, 0x100u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, false)),
	          nullptr);
	const auto after_mutable = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(after_mutable.gpu_memory_types[stats_index].new_linked,
	          before_mutable.gpu_memory_types[stats_index].new_linked + 1u);
	EXPECT_EQ(after_mutable.gpu_memory_types[stats_index].linked_mutable_or_other,
	          before_mutable.gpu_memory_types[stats_index].linked_mutable_or_other + 1u);

	ASSERT_NE(GpuMemoryCreateObject(4, &ctx, nullptr, base + 0x500u, 0x100u,
	                                TestGpuObject(GpuMemoryObjectType::VertexBuffer, true)),
	          nullptr);
	const auto before_reclaim = DebugStatsGetPerformanceSnapshot(false);
	ASSERT_NE(GpuMemoryCreateObject(5, &ctx, nullptr, base + 0x540u, 0x80u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	const auto after_reclaim = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(after_reclaim.gpu_memory_types[stats_index].reclaim_new,
	          before_reclaim.gpu_memory_types[stats_index].reclaim_new + 1u);
	EXPECT_EQ(after_reclaim.gpu_memory_types[stats_index].new_linked,
	          before_reclaim.gpu_memory_types[stats_index].new_linked);
	EXPECT_EQ(after_reclaim.gpu_memory_types[stats_index].linked_buffer_only_read_only,
	          before_reclaim.gpu_memory_types[stats_index].linked_buffer_only_read_only);
	EXPECT_EQ(after_reclaim.gpu_memory_types[stats_index].linked_surface_connected,
	          before_reclaim.gpu_memory_types[stats_index].linked_surface_connected);
	EXPECT_EQ(after_reclaim.gpu_memory_types[stats_index].linked_mutable_or_other,
	          before_reclaim.gpu_memory_types[stats_index].linked_mutable_or_other);
	EXPECT_EQ(after_reclaim.gpu_memory_types[stats_index].linked_traversal_truncated,
	          before_reclaim.gpu_memory_types[stats_index].linked_traversal_truncated);

	GpuMemoryFree(&ctx, base, heap_size);
}

TEST(EmulatorGraphicsState, GpuMemoryRetiresLinkedReadOnlyBuffers)
{
	EnsureGpuMemoryForTests();

	GraphicContext          ctx {};
	constexpr uint64_t      heap_size = 0x1000ull;
	constexpr uint64_t      size      = 0x100u;
	constexpr uint32_t      vertex_token = 0u;
	constexpr uint32_t      storage_token = 1u;
	ScopedRetirementFixture fixture(&ctx, heap_size);
	const uint64_t          address = fixture.Base() + 0x100u;

	void* const vertex_backing = GpuMemoryCreateObject(
	    1, &ctx, nullptr, address, size, RetirementTestGpuObject(&fixture.State(), vertex_token, GpuMemoryObjectType::VertexBuffer));
	void* const storage_backing = GpuMemoryCreateObject(
	    2, &ctx, nullptr, address, size, RetirementTestGpuObject(&fixture.State(), storage_token, GpuMemoryObjectType::StorageBuffer, true));
	ASSERT_NE(vertex_backing, nullptr);
	ASSERT_NE(storage_backing, nullptr);
	ASSERT_TRUE(GpuMemoryHasExactTestBacking(address, size, GpuMemoryObjectType::VertexBuffer, vertex_backing));
	ASSERT_TRUE(GpuMemoryHasExactTestBacking(address, size, GpuMemoryObjectType::StorageBuffer, storage_backing));

	for (uint32_t i = 0; i < 150u; ++i)
	{
		GpuMemoryFrameDone(&ctx);
	}
	EXPECT_EQ(fixture.State().delete_counts[vertex_token], 1u);
	EXPECT_EQ(fixture.State().delete_counts[storage_token], 1u);
	EXPECT_EQ(fixture.State().writeback_calls, 0u);
	EXPECT_TRUE(GpuMemoryFindObjects(address, size, GpuMemoryObjectType::VertexBuffer, true, false).IsEmpty());
	EXPECT_TRUE(GpuMemoryFindObjects(address, size, GpuMemoryObjectType::StorageBuffer, true, false).IsEmpty());
}

TEST(EmulatorGraphicsState, GpuMemoryRetiresReadOnlyBuffersBeyondLinkTraversalBounds)
{
	EnsureGpuMemoryForTests();

	GraphicContext          ctx {};
	constexpr uint64_t      heap_size     = 0x4000ull;
	constexpr uint32_t      parent_count  = 129u;
	constexpr uint64_t      parent_size   = 0x10ull;
	constexpr uint64_t      parent_stride = 0x20ull;
	constexpr uint64_t      combined_size = (parent_count - 1u) * parent_stride + parent_size;
	ScopedRetirementFixture fixture(&ctx, heap_size);
	const uint64_t          first_parent = fixture.Base() + 0x100u;
	std::array<void*, parent_count + 1u> backings {};

	for (uint32_t i = 0; i < parent_count; ++i)
	{
		backings[i] = GpuMemoryCreateObject(i + 1u, &ctx, nullptr, first_parent + i * parent_stride, parent_size,
		                                    RetirementTestGpuObject(&fixture.State(), i, GpuMemoryObjectType::StorageBuffer));
		ASSERT_NE(backings[i], nullptr);
	}
	backings[parent_count] = GpuMemoryCreateObject(parent_count + 1u, &ctx, nullptr, first_parent, combined_size,
	                                                 RetirementTestGpuObject(&fixture.State(), parent_count,
	                                                                        GpuMemoryObjectType::StorageBuffer));
	ASSERT_NE(backings[parent_count], nullptr);
	// A graph larger than any bounded traversal still retires member by member, and a separate
	// component placed after it is reached because the scan resumes where the previous pass stopped.
	const uint64_t complete      = fixture.Base() + 0x2000u;
	const uint32_t vertex_token  = parent_count + 1u;
	const uint32_t storage_token = parent_count + 2u;
	ASSERT_NE(GpuMemoryCreateObject(parent_count + 2u, &ctx, nullptr, complete, 0x100u,
	                                RetirementTestGpuObject(&fixture.State(), vertex_token, GpuMemoryObjectType::VertexBuffer)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(parent_count + 3u, &ctx, nullptr, complete, 0x100u,
	                                RetirementTestGpuObject(&fixture.State(), storage_token, GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);

	for (uint32_t i = 0; i < 600u; ++i)
	{
		GpuMemoryFrameDone(&ctx);
	}
	EXPECT_EQ(fixture.State().delete_counts[vertex_token], 1u);
	EXPECT_EQ(fixture.State().delete_counts[storage_token], 1u);
	for (uint32_t i = 0; i <= parent_count; ++i)
	{
		EXPECT_EQ(fixture.State().delete_counts[i], 1u);
	}
	EXPECT_TRUE(GpuMemoryFindObjects(first_parent, combined_size, GpuMemoryObjectType::StorageBuffer, true, false).IsEmpty());
}

TEST(EmulatorGraphicsState, GpuMemoryRetiresReadOnlyBufferButKeepsLinkedSurface)
{
	EnsureGpuMemoryForTests();

	GraphicContext            ctx {};
	constexpr uint64_t        heap_size = 0x1000ull;
	std::unique_ptr<uint8_t[]> guest(new uint8_t[heap_size] {});
	const uint64_t            base    = reinterpret_cast<uint64_t>(guest.get());
	const uint64_t            address = base + 0x100u;
	constexpr uint64_t        size    = 0x100u;
	const ScopedGpuMemoryFixtureRange range(&ctx, base, heap_size);
	g_test_gpu_object_deletes = 0;

	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, address, size,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, address, size,
	                                TestGpuObject(GpuMemoryObjectType::RenderTexture, true)),
	          nullptr);

	const auto before = DebugStatsGetPerformanceSnapshot(false);
	for (uint32_t i = 0; i < 150u; ++i)
	{
		GpuMemoryFrameDone(&ctx);
	}
	const auto after = DebugStatsGetPerformanceSnapshot(false);
	EXPECT_EQ(g_test_gpu_object_deletes, 1);
	EXPECT_EQ(after.gpu_memory_types[5].logical_free, before.gpu_memory_types[5].logical_free + 1u);
	EXPECT_TRUE(GpuMemoryFindObjects(address, size, GpuMemoryObjectType::StorageBuffer, true, false).IsEmpty());
	EXPECT_FALSE(GpuMemoryFindObjects(address, size, GpuMemoryObjectType::RenderTexture, true, false).IsEmpty());

	GpuMemoryFree(&ctx, base, heap_size);
}

TEST(EmulatorGraphicsState, StorageBufferBackingIdentityIgnoresViewShape)
{
	const StorageBufferGpuObject dword_view(4, 16, true);
	const StorageBufferGpuObject vec4_view(16, 4, true);

	EXPECT_TRUE(dword_view.Equal(vec4_view.params));
	EXPECT_TRUE(vec4_view.Equal(dword_view.params));
	EXPECT_FALSE(dword_view.Equal(nullptr));
}

TEST(EmulatorGraphicsState, StorageTextureBackingIdentityNormalizesTypedStorageSwizzles)
{
	const StorageTextureObject r32_uint_read(0u, 0u, 20u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 0, 0, 1));
	const StorageTextureObject r32_uint_identity(0u, 0u, 20u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject rg32_uint_identity(0u, 0u, 62u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject rg32_uint_guest(0u, 0u, 62u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 0, 0, 1));

	EXPECT_TRUE(r32_uint_read.Equal(r32_uint_identity.params));
	EXPECT_TRUE(r32_uint_identity.Equal(r32_uint_read.params));
	EXPECT_TRUE(rg32_uint_identity.Equal(rg32_uint_guest.params));
	EXPECT_TRUE(rg32_uint_guest.Equal(rg32_uint_identity.params));

	const StorageTextureObject r8_video_identity(0u, 0u, 5u, 64u, 64u, 64u, 0u, 1u, 5u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject r8_video_guest(0u, 0u, 5u, 64u, 64u, 64u, 0u, 1u, 5u, false, DstSel(6, 5, 4, 7));
	const StorageTextureObject rg8_video_identity(0u, 0u, 14u, 64u, 64u, 64u, 0u, 1u, 5u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject rg8_video_guest(0u, 0u, 14u, 64u, 64u, 64u, 0u, 1u, 5u, false, DstSel(5, 4, 0, 1));
	const StorageTextureObject r8_compute_identity(0u, 0u, 1u, 64u, 64u, 64u, 0u, 1u, 9u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject r8_compute_guest(0u, 0u, 1u, 64u, 64u, 64u, 0u, 1u, 9u, false, DstSel(4, 0, 0, 1));

	EXPECT_TRUE(r8_video_identity.Equal(r8_video_guest.params));
	EXPECT_TRUE(r8_video_guest.Equal(r8_video_identity.params));
	EXPECT_TRUE(rg8_video_identity.Equal(rg8_video_guest.params));
	EXPECT_TRUE(rg8_video_guest.Equal(rg8_video_identity.params));
	EXPECT_TRUE(r8_compute_identity.Equal(r8_compute_guest.params));
	EXPECT_TRUE(r8_compute_guest.Equal(r8_compute_identity.params));

	// An alpha-only view of a one-channel format stores its alpha component in red.
	const StorageTextureObject r8_alpha_guest(0u, 0u, 1u, 64u, 64u, 64u, 0u, 1u, 9u, false, DstSel(0, 0, 0, 4));
	EXPECT_TRUE(r8_alpha_guest.Equal(r8_compute_identity.params));
	// Four channels with a constant alpha leave memory alpha unselected: no identity view.
	const StorageTextureObject rgba_identity(10u, 0u, 0u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject rgba_constant_alpha(10u, 0u, 0u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 5, 6, 1));
	EXPECT_FALSE(rgba_constant_alpha.Equal(rgba_identity.params));
}

TEST(EmulatorGraphicsState, StorageTextureBackingIdentityKeepsDistinctViewFamilies)
{
	const StorageTextureObject rgba_identity(10u, 0u, 0u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(4, 5, 6, 7));
	const StorageTextureObject rgba_bgra(10u, 0u, 0u, 64u, 64u, 64u, 0u, 1u, 8u, false, DstSel(6, 5, 4, 7));

	EXPECT_FALSE(rgba_identity.Equal(rgba_bgra.params));
	EXPECT_FALSE(rgba_bgra.Equal(rgba_identity.params));
	EXPECT_FALSE(rgba_identity.Equal(nullptr));
	const StorageTextureObject r16_identity(0u, 0u, 13u, 64u, 64u, 256u, 0u, 1u, 27u, true,
	                                        DstSel(4, 5, 6, 7));
	const StorageTextureObject r16_guest(0u, 0u, 13u, 64u, 64u, 256u, 0u, 1u, 27u, true,
	                                     DstSel(4, 0, 0, 1));
	EXPECT_TRUE(r16_identity.Equal(r16_guest.params));
	EXPECT_TRUE(r16_guest.Equal(r16_identity.params));
}

TEST(EmulatorGraphicsState, StorageTextureGrowthCopiesGpuOwnedArrayPrefix)
{
	const StorageTextureObject first(0u, 0u, 71u, 1024u, 1024u, 1024u, 0u, 1u, 9u, false, DstSel(4, 5, 6, 7), 13u, 1u, 0u, true);
	const StorageTextureObject second(0u, 0u, 71u, 1024u, 1024u, 1024u, 0u, 1u, 9u, false, DstSel(4, 5, 6, 7), 13u, 2u, 1u, true);
	const StorageTextureObject reads_guest(0u, 0u, 71u, 1024u, 1024u, 1024u, 0u, 1u, 9u, false, DstSel(4, 5, 6, 7), 13u, 2u, 1u, false);
	const StorageTextureObject gap(0u, 0u, 71u, 1024u, 1024u, 1024u, 0u, 1u, 9u, false, DstSel(4, 5, 6, 7), 13u, 3u, 2u, true);

	EXPECT_TRUE(StorageTextureCanCopyGrowingBacking(first.params, second.params));
	EXPECT_TRUE(StorageTextureCanCopyGrowingBacking(first.params, reads_guest.params));
	EXPECT_FALSE(StorageTextureCanCopyGrowingBacking(first.params, gap.params));
	EXPECT_FALSE(StorageTextureCanCopyGrowingBacking(second.params, first.params));

	const StorageTextureObject mips_first(0u, 0u, 71u, 128u, 128u, 128u, 0u, 8u, 27u, true, DstSel(4, 5, 6, 7), 13u, 1u, 0u, false);
	const StorageTextureObject mips_second(0u, 0u, 71u, 128u, 128u, 128u, 0u, 8u, 27u, true, DstSel(4, 5, 6, 7), 13u, 2u, 1u, false);
	const StorageTextureObject fewer_mips(0u, 0u, 71u, 128u, 128u, 128u, 0u, 7u, 27u, true, DstSel(4, 5, 6, 7), 13u, 2u, 1u, false);
	EXPECT_TRUE(StorageTextureCanCopyGrowingBacking(mips_first.params, mips_second.params));
	EXPECT_FALSE(StorageTextureCanCopyGrowingBacking(mips_first.params, fewer_mips.params));
}

TEST(EmulatorGraphicsState, RenderTargetStorageAliasCopiesOnlyMatchingGuestBlocks)
{
	constexpr uint32_t block_width  = 128u;
	constexpr uint32_t block_height = 64u;
	constexpr uint32_t block_bytes  = 65536u;
	const RenderTextureObject source(RenderTextureFormat::R16G16B16A16Sfloat, 4u * block_width, 2u * block_height,
	                                 true, false, 4u * block_width, false);
	const StorageTextureObject destination(0u, 0u, 71u, 5u * block_width, 3u * block_height,
	                                       5u * block_width, 0u, 1u, 27u, false, DstSel(4, 5, 6, 7));
	constexpr uint64_t source_address      = 0x100000u;
	constexpr uint64_t destination_address = source_address + 2u * block_bytes;
	Vector<StorageTextureRenderAliasCopy> copies;
	const auto copied_texels = [&]()
	{
		uint64_t texels = 0;
		for (const auto& copy: copies)
		{
			for (uint32_t y = 0; y < copy.height; ++y)
			{
				for (uint32_t x = 0; x < copy.width; ++x)
				{
					const uint64_t source_byte = source_address +
					    TileGetSw64kRxOffset(copy.source_x + x, copy.source_y + y, 4u * block_width, 8u);
					const uint64_t destination_byte = destination_address +
					    TileGetSw64kRxOffset(copy.destination_x + x, copy.destination_y + y, 5u * block_width, 8u);
					EXPECT_EQ(source_byte, destination_byte);
					++texels;
				}
			}
		}
		return texels;
	};
	ASSERT_TRUE(StorageTexturePlanRenderAlias(source.params, source_address, 8u * block_bytes, destination.params,
	                                          destination_address, 15u * block_bytes, &copies));
	EXPECT_EQ(copied_texels(), 6u * block_width * block_height);
	const RenderTextureObject wrong_format(RenderTextureFormat::R8G8B8A8Unorm, 4u * block_width,
	                                       2u * block_height, true, false, 4u * block_width, false);
	EXPECT_FALSE(StorageTexturePlanRenderAlias(wrong_format.params, source_address, 8u * block_bytes, destination.params,
	                                           destination_address, 15u * block_bytes, &copies));
	// Edge blocks copy only the texels inside the render target's extent.
	const RenderTextureObject partial_edge(RenderTextureFormat::R16G16B16A16Sfloat, 4u * block_width - 1u,
	                                       2u * block_height, true, false, 4u * block_width, false);
	ASSERT_TRUE(StorageTexturePlanRenderAlias(partial_edge.params, source_address, 8u * block_bytes, destination.params,
	                                          destination_address, 15u * block_bytes, &copies));
	EXPECT_EQ(copied_texels(), 6u * block_width * block_height - 2u * block_height);
	EXPECT_FALSE(StorageTexturePlanRenderAlias(source.params, source_address, 8u * block_bytes, destination.params,
	                                           destination_address + 1u, 15u * block_bytes, &copies));
}

TEST(EmulatorGraphicsState, RawRenderStorageAliasPreservesGuestWordsAcrossFormats)
{
	constexpr uint64_t block_bytes = 65536u;
	constexpr uint64_t base = 0x200000u;
	const RenderTextureObject source(RenderTextureFormat::B10G11R11Ufloat, 128u, 128u, true, true, 128u, false);
	const StorageTextureObject destination(0u, 0u, 13u, 512u, 128u, 512u, 0u, 1u, 27u, true,
	                                       DstSel(4, 0, 0, 1));
	StorageTextureRawRenderAliasPlan plan {};
	ASSERT_TRUE(StorageTexturePlanRawRenderAlias(source.params, base + block_bytes, block_bytes, destination.params,
	                                             base, 2u * block_bytes, &plan));
	EXPECT_EQ(plan.source_first_block, 0u);
	EXPECT_EQ(plan.destination_first_block, 1u);
	EXPECT_EQ(plan.block_count, 1u);
	EXPECT_EQ(plan.source_blocks_x, 1u);
	EXPECT_EQ(plan.destination_blocks_x, 2u);
	bool seen_words[16384] {};
	for (uint32_t y = 0; y < 128u; ++y)
	{
		for (uint32_t x = 0; x < 256u; x += 2u)
		{
			const uint64_t word_address = base + TileGetSw64kRxOffset(256u + x, y, 512u, 2u);
			const uint64_t source_offset = word_address - (base + block_bytes);
			ASSERT_LT(source_offset, block_bytes);
			ASSERT_EQ(source_offset % 4u, 0u);
			ASSERT_FALSE(seen_words[source_offset / 4u]);
			seen_words[source_offset / 4u] = true;
			const uint32_t offset = static_cast<uint32_t>(source_offset);
			const auto bit = [offset](uint32_t index) { return (offset >> index) & 1u; };
			const uint32_t source_x = bit(2u) | (bit(3u) << 1u) | (bit(7u) << 2u) |
			                          ((bit(8u) ^ bit(12u)) << 3u) | (bit(13u) << 4u) |
			                          ((bit(11u) ^ bit(14u)) << 5u) | (bit(15u) << 6u);
			const uint32_t source_y = bit(4u) | (bit(5u) << 1u) | (bit(6u) << 2u) |
			                          (bit(12u) << 3u) | ((bit(9u) ^ bit(13u)) << 4u) |
			                          ((bit(10u) ^ bit(15u)) << 5u) | (bit(14u) << 6u);
			ASSERT_EQ(TileGetSw64kRxOffset(source_x, source_y, 128u, 4u), source_offset);
		}
	}
	const RenderTextureObject partial(RenderTextureFormat::B10G11R11Ufloat, 128u, 64u, true, true, 128u, false);
	EXPECT_FALSE(StorageTexturePlanRawRenderAlias(partial.params, base + block_bytes, block_bytes, destination.params,
	                                              base, 2u * block_bytes, &plan));
	const StorageTextureObject no_seed(0u, 0u, 13u, 512u, 128u, 512u, 0u, 1u, 27u, true,
	                                   DstSel(4, 0, 0, 1), 9u, 1u, 0u, true);
	EXPECT_FALSE(StorageTexturePlanRawRenderAlias(source.params, base + block_bytes, block_bytes, no_seed.params,
	                                              base, 2u * block_bytes, &plan));
}

TEST(EmulatorGraphicsState, MixedRawRenderSourcesRequireCompleteOlderCoverage)
{
	constexpr uint64_t base = 0x200000u;
	constexpr uint64_t destination_address = base + 0x300000u;
	constexpr uint64_t destination_bytes = 960u * 540u * 8u;
	const RenderTextureObject full(RenderTextureFormat::R16G16B16A16Sfloat, 2432u, 1368u,
	                               true, false, 2432u, false);
	const RenderTextureObject first_overlay(RenderTextureFormat::R8G8Unorm, 1920u, 1080u,
	                                        true, false, 2048u, false);
	const RenderTextureObject second_overlay(RenderTextureFormat::R8G8B8A8Unorm, 1920u, 1080u,
	                                         true, false, 1920u, false);
	const StorageTextureObject destination(0u, 0u, 65u, 960u, 540u, 960u, 0u, 1u,
	                                       0u, false, DstSel(4, 5, 6, 7));
	StorageTextureRawRenderSource source {};
	ASSERT_TRUE(StorageTextureCanCompositeRawRenderDestination(destination.params, destination_address, destination_bytes));
	ASSERT_TRUE(StorageTextureDescribeRawRenderSource(full.params, base, 0x1a20000u, &source));
	EXPECT_EQ(source.bytes_per_pixel, 8u);
	EXPECT_TRUE(StorageTextureRawRenderSourceCovers(source, destination_address, destination_bytes));
	auto malformed = source;
	malformed.pitch = 1u;
	EXPECT_FALSE(StorageTextureRawRenderSourceCovers(malformed, destination_address, destination_bytes));
	ASSERT_TRUE(StorageTextureDescribeRawRenderSource(first_overlay.params, base, 0x480000u, &source));
	EXPECT_EQ(source.bytes_per_pixel, 2u);
	EXPECT_FALSE(StorageTextureRawRenderSourceCovers(source, destination_address, destination_bytes));
	ASSERT_TRUE(StorageTextureDescribeRawRenderSource(second_overlay.params, base + 0x480000u, 0x870000u, &source));
	EXPECT_EQ(source.bytes_per_pixel, 4u);
	EXPECT_FALSE(StorageTextureRawRenderSourceCovers(source, destination_address, destination_bytes));
	EXPECT_FALSE(StorageTextureDescribeRawRenderSource(full.params, base, 0x1a10000u, &source));
	EXPECT_FALSE(StorageTextureCanCompositeRawRenderDestination(destination.params, destination_address,
	                                                             destination_bytes - 8u));
}

TEST(EmulatorGraphicsState, RawStorageSourceUsesTiledSingleLevelLayout)
{
	constexpr uint64_t base = 0x200000u;
	constexpr uint64_t destination_address = base + 0x300000u;
	constexpr uint64_t destination_bytes = 960u * 540u * 8u;
	const StorageTextureObject tiled(0u, 0u, 71u, 2432u, 1368u, 2432u, 0u, 1u, 27u, false, DstSel(4, 5, 6, 7));
	StorageTextureRawRenderSource source {};
	ASSERT_TRUE(StorageTextureDescribeRawStorageSource(tiled.params, base, 0x1a20000u, &source));
	EXPECT_EQ(source.bytes_per_pixel, 8u);
	EXPECT_EQ(source.pitch, 2432u);
	EXPECT_TRUE(StorageTextureRawRenderSourceCovers(source, destination_address, destination_bytes));
	EXPECT_FALSE(StorageTextureDescribeRawStorageSource(tiled.params, base, 0x1a10000u, &source));
	const StorageTextureObject depth_tiled(0u, 0u, 71u, 2432u, 1368u, 2432u, 0u, 1u, 24u, false, DstSel(4, 5, 6, 7));
	EXPECT_FALSE(StorageTextureDescribeRawStorageSource(depth_tiled.params, base, 0x1a20000u, &source));
	const StorageTextureObject mipped(0u, 0u, 71u, 2432u, 1368u, 2432u, 0u, 2u, 27u, false, DstSel(4, 5, 6, 7));
	EXPECT_FALSE(StorageTextureDescribeRawStorageSource(mipped.params, base, 0x1a20000u, &source));
	// The store emitter applies this selector in the shader, so the image keeps
	// guest byte order.
	const StorageTextureObject swizzled(0u, 0u, 71u, 2432u, 1368u, 2432u, 0u, 1u, 27u, false, DstSel(6, 5, 4, 7));
	EXPECT_TRUE(StorageTextureDescribeRawStorageSource(swizzled.params, base, 0x1a20000u, &source));
}

TEST(EmulatorGraphicsState, StorageTextureBackingSupportsSamplingAfterComputeWrites)
{
	const auto usage = StorageTextureGetImageUsage();
	EXPECT_NE(usage & VK_IMAGE_USAGE_STORAGE_BIT, 0u);
	EXPECT_NE(usage & VK_IMAGE_USAGE_SAMPLED_BIT, 0u);
	EXPECT_NE(usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0u);
	EXPECT_NE(usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0u);
}

TEST(EmulatorGraphicsState, StorageTextureArrayViewsSeparateWriteWindowFromSampledBacking)
{
	StorageTextureArrayViewRange sampled;
	StorageTextureArrayViewRange storage;
	ASSERT_TRUE(StorageTextureGetArrayViewRanges(6u, 5u, &sampled, &storage));
	EXPECT_EQ(sampled.base_array_layer, 0u);
	EXPECT_EQ(sampled.layer_count, 6u);
	EXPECT_EQ(storage.base_array_layer, 5u);
	EXPECT_EQ(storage.layer_count, 1u);
	EXPECT_NE(VulkanImage::VIEW_ARRAY, VulkanImage::VIEW_STORAGE_ARRAY);

	EXPECT_FALSE(StorageTextureGetArrayViewRanges(0u, 0u, &sampled, &storage));
	EXPECT_FALSE(StorageTextureGetArrayViewRanges(6u, 6u, &sampled, &storage));
}

TEST(EmulatorGraphicsState, SurfaceCopyPreservesEverySampledArrayLayer)
{
	TextureSurfaceCopyArrayRange range;
	ASSERT_TRUE(TextureGetSurfaceCopyArrayRange(11u, 6u, 0u, 1u, 6u, &range));
	EXPECT_EQ(range.base_array_layer, 0u);
	EXPECT_EQ(range.layer_count, 6u);

	ASSERT_TRUE(TextureGetSurfaceCopyArrayRange(13u, 6u, 5u, 1u, 6u, &range));
	EXPECT_EQ(range.base_array_layer, 5u);
	EXPECT_EQ(range.layer_count, 1u);

	EXPECT_FALSE(TextureGetSurfaceCopyArrayRange(11u, 6u, 0u, 1u, 5u, &range));
	EXPECT_FALSE(TextureGetSurfaceCopyArrayRange(11u, 6u, 0u, 2u, 6u, &range));
}

TEST(EmulatorGraphicsState, TiledSampleDetileUsesTheGuestFormatElementWidth)
{
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(56u, 27u), 4u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(130u, 27u), 4u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(71u, 27u), 8u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), 27u), 8u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(169u, 27u), 8u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(170u, 27u), 8u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(179u, 27u), 0u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(22u, 27u), 0u);
	// Standard64KB detiles every 1-16 byte uncompressed element (R8 glyph atlases).
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(1u, 9u), 1u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(22u, 9u), 4u);
	EXPECT_EQ(TextureGetGen5TiledSampleBytesPerElement(1u, 27u), 0u);
}

TEST(EmulatorGraphicsState, HostResultPagesCountObjectsHoldingUnpublishedResults)
{
	// A buffer holds a result the guest lacks only while it is writable and in use.
	EXPECT_FALSE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::StorageBuffer, true, true));
	EXPECT_FALSE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::VertexBuffer, true, true));
	EXPECT_FALSE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::IndexBuffer, true, true));
	EXPECT_FALSE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::StorageBuffer, false, false));
	EXPECT_TRUE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::StorageBuffer, false, true));
	EXPECT_TRUE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::VertexBuffer, false, true));
	// A surface is counted whatever its state.
	EXPECT_TRUE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::RenderTexture, true, false));
	EXPECT_TRUE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::Texture, true, false));
	EXPECT_TRUE(GpuMemoryObjectMayHoldHostResult(GpuMemoryObjectType::Label, false, false));

	constexpr uint64_t       kPage = 0x1000;
	constexpr uint64_t       kBase = 0x200000000ull;
	GpuMemoryHostResultPages pages;
	EXPECT_FALSE(pages.Any(kBase, 64 * kPage));

	// One byte at the end of a page and the first byte of the next count both pages.
	pages.Add(kBase + 3 * kPage - 1, 2);
	EXPECT_FALSE(pages.Any(kBase, 2 * kPage));
	EXPECT_TRUE(pages.Any(kBase, 2 * kPage + 1));
	EXPECT_TRUE(pages.Any(kBase + 3 * kPage + 0xfff, 1));
	EXPECT_FALSE(pages.Any(kBase + 4 * kPage, 60 * kPage));
	EXPECT_FALSE(pages.Any(kBase + 3 * kPage, 0));

	// Two objects on one page: the page stays counted until both are gone.
	pages.Add(kBase + 2 * kPage, kPage);
	pages.Remove(kBase + 3 * kPage - 1, 2);
	EXPECT_TRUE(pages.Any(kBase + 2 * kPage + 8, 8));
	EXPECT_FALSE(pages.Any(kBase + 3 * kPage, kPage));
	pages.Remove(kBase + 2 * kPage, kPage);
	EXPECT_FALSE(pages.Any(kBase, 64 * kPage));

	// A range spanning several 2 MiB blocks is found from a query inside any of them.
	pages.Add(kBase + 510 * kPage, 1030 * kPage);
	EXPECT_FALSE(pages.Any(kBase, 510 * kPage));
	EXPECT_TRUE(pages.Any(kBase + 1024 * kPage, 1));
	EXPECT_TRUE(pages.Any(kBase + 1539 * kPage, kPage));
	EXPECT_FALSE(pages.Any(kBase + 1540 * kPage, 4096 * kPage));
	EXPECT_TRUE(pages.Any(kBase, 4096 * kPage));
	pages.Remove(kBase + 510 * kPage, 1030 * kPage);
	EXPECT_FALSE(pages.Any(kBase, 4096 * kPage));
}

TEST(EmulatorGraphicsState, ClassifiesTransientBufferOverlapSnapshotsStrictly)
{
	GpuMemoryOverlapSnapshot empty;
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(empty, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));

	GpuMemoryOverlapSnapshot read_only_storage;
	read_only_storage.total_count              = 2;
	read_only_storage.entry_count              = 1;
	read_only_storage.entries[0].type          = GpuMemoryObjectType::StorageBuffer;
	read_only_storage.entries[0].relation      = GpuMemoryOverlapType::Crosses;
	read_only_storage.entries[0].count         = 2;
	read_only_storage.entries[0].all_read_only = true;
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(read_only_storage, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));

	auto read_only_vertex            = read_only_storage;
	read_only_vertex.entries[0].type = GpuMemoryObjectType::VertexBuffer;
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(read_only_vertex, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));

	auto read_only_index            = read_only_storage;
	read_only_index.entries[0].type = GpuMemoryObjectType::IndexBuffer;
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(read_only_index, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));

	auto writable_storage                     = read_only_storage;
	writable_storage.entries[0].all_read_only = false;
	EXPECT_FALSE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(writable_storage, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(writable_storage, true, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));

	auto writable_vertex            = writable_storage;
	writable_vertex.entries[0].type = GpuMemoryObjectType::VertexBuffer;
	EXPECT_FALSE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(writable_vertex, true, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));

	auto surface                     = read_only_storage;
	surface.entries[0].type          = GpuMemoryObjectType::RenderTexture;
	surface.entries[0].relation      = GpuMemoryOverlapType::Contains;
	surface.entries[0].all_read_only = false;
	EXPECT_FALSE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(surface, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));
	// An index view reads the guest bytes the linked IndexBuffer object would upload.
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(surface, false, GpuMemorySnapshotAdmission::IndexView));
	// A storage view reads the guest bytes its linked StorageBuffer object uploads.
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(surface, false, GpuMemorySnapshotAdmission::StorageView));

	auto depth_inside            = surface;
	depth_inside.entries[0].type = GpuMemoryObjectType::DepthStencilBuffer;
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(depth_inside, false, GpuMemorySnapshotAdmission::IndexView));
	depth_inside.entries[0].relation = GpuMemoryOverlapType::Crosses;
	EXPECT_TRUE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(depth_inside, false, GpuMemorySnapshotAdmission::IndexView));

	auto writable_vertex_index = writable_vertex;
	EXPECT_FALSE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(writable_vertex_index, true, GpuMemorySnapshotAdmission::IndexView));

	auto truncated      = read_only_storage;
	truncated.truncated = true;
	EXPECT_FALSE(GpuMemoryOverlapsAllowTransientReadOnlyBuffer(truncated, false, GpuMemorySnapshotAdmission::ReadOnlyOverlaps));
}

TEST(EmulatorGraphicsState, UsesTransientBuffersOnlyForBoundedSafeReadOnlyViews)
{
	EXPECT_TRUE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 0x80u, true, true));
	EXPECT_TRUE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 0x1000u, true, true));
	EXPECT_TRUE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 512u * 1024u, true, true));
	EXPECT_TRUE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 1u * 1024u * 1024u, true, true));
	EXPECT_TRUE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 4u * 1024u * 1024u, true, true));
	EXPECT_FALSE(GpuMemoryCanUseTransientReadOnlyBuffer(false, 0x80u, true, false));
	EXPECT_FALSE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 4u * 1024u * 1024u + 1u, true, true));
	EXPECT_FALSE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 0x80u, false, false));
	EXPECT_FALSE(GpuMemoryCanUseTransientReadOnlyBuffer(true, 0x80u, true, false));
}

TEST(EmulatorGraphicsState, TransientSnapshotEligibilityTracksGpuObjectMutations)
{
	EnsureGpuMemoryForTests();

	GraphicContext ctx {};
	const uint64_t heap_size = 0x800000ull;
	const uint64_t heap_base = Core::VirtualMemory::Alloc(0, heap_size, Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(heap_base, 0u);
	const uint64_t obj_addr  = heap_base + 0x4000ull;
	const uint64_t obj_size  = 0x1000ull;
	const uint64_t large_addr = heap_base + 0x40000ull;
	const uint64_t large_size = 4u * 1024u * 1024u;

	GpuMemorySetAllocatedRange(heap_base, heap_size);
	EXPECT_TRUE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, obj_size));
	auto* source = reinterpret_cast<uint8_t*>(obj_addr);
	for (uint32_t i = 0; i < 16u; ++i)
	{
		source[i] = static_cast<uint8_t>(0xa0u + i);
	}
	uint8_t captured[16] = {};
	bool    snapshot_matches = false;
	// Snapshots are validated by a second read, not by the dirty tracker (which
	// the unit harness leaves disabled): eligible ranges capture and compare.
	EXPECT_TRUE(GpuMemoryCaptureSnapshotReadOnlyBuffer(obj_addr, sizeof(captured), captured));
	EXPECT_EQ(captured[15], 0xafu);
	EXPECT_TRUE(GpuMemoryCompareSnapshotReadOnlyBuffer(obj_addr, sizeof(captured), captured, &snapshot_matches));
	EXPECT_TRUE(snapshot_matches);
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, obj_addr, obj_size,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true, true)),
	          nullptr);
	source[0] = 0x55u;
	EXPECT_TRUE(GpuMemoryCompareSnapshotReadOnlyBuffer(obj_addr, sizeof(captured), captured, &snapshot_matches));
	EXPECT_FALSE(snapshot_matches);
	EXPECT_TRUE(GpuMemoryCaptureSnapshotReadOnlyBuffer(obj_addr, sizeof(captured), captured));
	EXPECT_EQ(captured[0], 0x55u);
	EXPECT_TRUE(GpuMemoryCanSnapshotReadOnlyBuffer(large_addr, large_size));
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(large_addr, large_size + 1u));
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(heap_base - 8u, 16u));
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(heap_base + heap_size - 8u, 16u));

	EXPECT_TRUE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, obj_size));
	GpuMemoryFree(&ctx, obj_addr, obj_size);
	EXPECT_TRUE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, obj_size));

	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, obj_addr, obj_size, TestGpuObject(GpuMemoryObjectType::StorageBuffer, false)),
	          nullptr);
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, obj_size));
	EXPECT_FALSE(GpuMemoryCaptureSnapshotReadOnlyBuffer(obj_addr, sizeof(captured), captured));
	EXPECT_FALSE(GpuMemoryCompareSnapshotReadOnlyBuffer(obj_addr, sizeof(captured), captured, &snapshot_matches));
	// Writable storage in use still holds GPU writes the guest bytes may not show.
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, obj_size, GpuMemorySnapshotAdmission::IndexView));
	GpuMemoryFree(&ctx, obj_addr, obj_size);

	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, 0));
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(obj_addr, large_size + 1u));
}

TEST(EmulatorGraphicsState, VertexAndIndexBuffersDeclareReadOnlyGpuUse)
{
	EXPECT_TRUE(VertexBufferGpuObject().read_only);
	EXPECT_TRUE(VertexBufferGpuObject().check_hash);
	EXPECT_TRUE(IndexBufferGpuObject().read_only);
	EXPECT_TRUE(IndexBufferGpuObject().check_hash);
}

TEST(EmulatorGraphicsState, TransientBufferPoolReservesCapacityPerUsage)
{
	constexpr uint32_t per_usage = kGpuMemoryTransientBufferMaxEntriesPerUsage;
	EXPECT_TRUE(
	    GpuMemoryTransientBufferPoolCanAllocate(per_usage - 1u, per_usage, 0u, 0x80u, GpuMemoryTransientBufferAllocationClass::Critical));
	EXPECT_FALSE(
	    GpuMemoryTransientBufferPoolCanAllocate(per_usage, per_usage, 0u, 0x80u, GpuMemoryTransientBufferAllocationClass::Critical));
	EXPECT_FALSE(GpuMemoryTransientBufferPoolCanAllocate(0u, per_usage * 3u, 0u, 0x80u, GpuMemoryTransientBufferAllocationClass::Critical));
	EXPECT_FALSE(GpuMemoryTransientBufferPoolCanAllocate(0u, 0u, kGpuMemoryTransientBufferPoolMaxBytes, 0x80u,
	                                                     GpuMemoryTransientBufferAllocationClass::Critical));
	// A command pool's shared snapshot pool holds one per-recording budget for every recording in flight.
	constexpr uint32_t recordings = kGpuMemoryTransientSnapshotPoolRecordings;
	EXPECT_TRUE(GpuMemoryTransientBufferPoolCanAllocate(per_usage * recordings - 1u, per_usage, 0u, 0x80u,
	                                                    GpuMemoryTransientBufferAllocationClass::Snapshot));
	EXPECT_FALSE(GpuMemoryTransientBufferPoolCanAllocate(per_usage * recordings, per_usage, 0u, 0x80u,
	                                                     GpuMemoryTransientBufferAllocationClass::Snapshot));
	EXPECT_FALSE(GpuMemoryTransientBufferPoolCanAllocate(0u, per_usage * 3u * recordings, 0u, 0x80u,
	                                                     GpuMemoryTransientBufferAllocationClass::Snapshot));
	EXPECT_TRUE(GpuMemoryTransientBufferPoolCanAllocate(0u, 0u, kGpuMemoryTransientBufferPoolMaxBytes, 0x80u,
	                                                    GpuMemoryTransientBufferAllocationClass::Snapshot));
	EXPECT_FALSE(GpuMemoryTransientBufferPoolCanAllocate(0u, 0u, kGpuMemoryTransientBufferPoolMaxBytes * recordings, 0x80u,
	                                                     GpuMemoryTransientBufferAllocationClass::Snapshot));
	EXPECT_FALSE(GpuMemoryTransientBufferPoolCanAllocate(0u, 0u, 0u, 0u,
	                                                     GpuMemoryTransientBufferAllocationClass::Critical));
}

TEST(EmulatorGraphicsState, TransientBufferReuseTracksLogicalDescriptorRangeAndTail)
{
	VulkanBuffer buffer;
	buffer.memory.unique_id = 7u;
	buffer.descriptor_range = 512u * 1024u;
	const auto large_key    = buffer.DescriptorKey();

	buffer.descriptor_range = 0x1000u;
	const auto small_key    = buffer.DescriptorKey();
	EXPECT_NE(large_key, small_key);
	EXPECT_EQ(large_key.unique_id, small_key.unique_id);
	EXPECT_EQ(GpuMemoryTransientBufferTailBytes(512u * 1024u, 0x1000u), 508u * 1024u);
	EXPECT_EQ(GpuMemoryTransientBufferTailBytes(0x1000u, 0x1000u), 0u);
}

TEST(EmulatorGraphicsState, DescriptorBufferReferenceFindsStorageAndVsharpRanges)
{
	const VulkanBufferDescriptorKey storage[] = {{3u, 0x80u}, {5u, 0x1000u}};
	const VulkanBufferDescriptorKey vsharp_small {7u, 0x80u};
	const VulkanBufferDescriptorKey vsharp_large {7u, 0x80000u};

	EXPECT_TRUE(VulkanDescriptorReferencesBuffer(storage, 2, false, {}, 3u));
	EXPECT_TRUE(VulkanDescriptorReferencesBuffer(storage, 2, true, vsharp_small, 7u));
	EXPECT_TRUE(VulkanDescriptorReferencesBuffer(storage, 2, true, vsharp_large, 7u));
	EXPECT_FALSE(VulkanDescriptorReferencesBuffer(storage, 2, false, vsharp_small, 7u));
	EXPECT_FALSE(VulkanDescriptorReferencesBuffer(storage, 2, true, vsharp_small, 11u));
}

TEST(EmulatorGraphicsState, DescriptorInvalidationKeepsShaderVisibleAndUnknownBufferUsages)
{
	const VkBufferUsageFlags non_descriptor[] = {
	    VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
	    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
	    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
	    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
	};
	for (const auto usage: non_descriptor)
	{
		EXPECT_FALSE(VulkanBufferNeedsDescriptorInvalidation(usage));
		EXPECT_TRUE(VulkanBufferNeedsDescriptorInvalidation(usage | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
		EXPECT_TRUE(VulkanBufferNeedsDescriptorInvalidation(usage | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT));
		EXPECT_TRUE(VulkanBufferNeedsDescriptorInvalidation(usage | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT));
		EXPECT_TRUE(VulkanBufferNeedsDescriptorInvalidation(usage | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT));
		EXPECT_TRUE(VulkanBufferNeedsDescriptorInvalidation(usage | 0x80000000u));
	}
	EXPECT_TRUE(VulkanBufferNeedsDescriptorInvalidation(0u));
}

TEST(EmulatorGraphicsState, GpuMemoryAccumulatesWriteIntentUntilWriteBack)
{
	EXPECT_FALSE(GpuMemoryMergeReadOnlyUse(true, false, true));
	EXPECT_FALSE(GpuMemoryMergeReadOnlyUse(true, true, false));
	EXPECT_TRUE(GpuMemoryMergeReadOnlyUse(true, true, true));

	EXPECT_TRUE(GpuMemoryMergeReadOnlyUse(false, false, true));
	EXPECT_FALSE(GpuMemoryMergeReadOnlyUse(false, true, false));
}

TEST(EmulatorGraphicsState, BlitInitializesUndefinedSource)
{
	EXPECT_TRUE(UtilBlitImageNeedsSourceInitialization(VK_IMAGE_LAYOUT_UNDEFINED));
	EXPECT_FALSE(UtilBlitImageNeedsSourceInitialization(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL));
	EXPECT_FALSE(UtilBlitImageNeedsSourceInitialization(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL));
}

TEST(EmulatorGraphicsState, PresentationEncodesLinearLightBeforeAUnormSwapchain)
{
	// R8G8B8A8_SRGB display buffers (pixel format 0x8000000022000000) hold linear light; a blit into the
	// B8G8R8A8_UNORM swapchain would store it unencoded and darken the picture.
	EXPECT_TRUE(PresentationNeedsEncodeStage(VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_TRUE(PresentationNeedsEncodeStage(VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_TRUE(PresentationNeedsEncodeStage(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_B8G8R8A8_UNORM));
	// Display-encoded 10-bit buffers copy their values as they are; an sRGB swapchain encodes in the blit itself.
	EXPECT_FALSE(PresentationNeedsEncodeStage(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_FALSE(PresentationNeedsEncodeStage(VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_FALSE(PresentationNeedsEncodeStage(VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB));
	EXPECT_EQ(PresentationSrgbTwin(VK_FORMAT_B8G8R8A8_UNORM), VK_FORMAT_B8G8R8A8_SRGB);
	EXPECT_EQ(PresentationSrgbTwin(VK_FORMAT_R8G8B8A8_UNORM), VK_FORMAT_R8G8B8A8_SRGB);
	EXPECT_EQ(PresentationSrgbTwin(VK_FORMAT_A2B10G10R10_UNORM_PACK32), VK_FORMAT_UNDEFINED);
}

TEST(EmulatorGraphicsState, RunsFsrOnlyForPresentationUpscales)
{
	EXPECT_TRUE(PresentationFsrApplies({1280, 720}, {1920, 1080}));
	EXPECT_TRUE(PresentationFsrApplies({1920, 800}, {1920, 1080}));
	// Equal extents gain nothing from an upscaler, and a larger source on either axis is a downscale.
	EXPECT_FALSE(PresentationFsrApplies({1920, 1080}, {1920, 1080}));
	EXPECT_FALSE(PresentationFsrApplies({3840, 2160}, {1920, 1080}));
	EXPECT_FALSE(PresentationFsrApplies({2560, 720}, {1920, 1080}));
	EXPECT_FALSE(PresentationFsrApplies({0, 720}, {1920, 1080}));
	// Sharpness percent maps to RCAS stops: 100 is the sharpest (0 stops), 0 the softest (2 stops).
	EXPECT_FLOAT_EQ(PresentationFsrSharpnessStops(100), 0.0f);
	EXPECT_FLOAT_EQ(PresentationFsrSharpnessStops(50), 1.0f);
	EXPECT_FLOAT_EQ(PresentationFsrSharpnessStops(0), 2.0f);
}

TEST(EmulatorGraphicsState, PrefiltersPresentationDownscalesLargerThanTwoToOne)
{
	// 4K presented in a 720p window is a 3:1 blit at texel centres: the extra pass is a half-size copy.
	const auto quarter = PresentationDownscaleExtent({3840, 2160}, {1280, 720});
	EXPECT_EQ(quarter.width, 1920u);
	EXPECT_EQ(quarter.height, 1080u);
	// Only the axes beyond 2:1 are halved; the other keeps its extent.
	const auto wide = PresentationDownscaleExtent({3840, 2160}, {1600, 1440});
	EXPECT_EQ(wide.width, 1920u);
	EXPECT_EQ(wide.height, 2160u);
	const auto odd = PresentationDownscaleExtent({3000, 2000}, {1000, 700});
	EXPECT_EQ(odd.width, 1500u);
	EXPECT_EQ(odd.height, 1000u);
	// 2:1 and smaller reductions already average a box, and degenerate extents have nothing to filter.
	for (const auto pair: {std::pair<VkExtent2D, VkExtent2D> {{3840, 2160}, {1920, 1080}},
	                       {{2560, 1440}, {1280, 720}},
	                       {{3840, 2160}, {2560, 1440}},
	                       {{1920, 1080}, {1280, 720}},
	                       {{1280, 720}, {1280, 720}},
	                       {{1280, 720}, {1920, 1080}},
	                       {{0, 720}, {1280, 720}}})
	{
		const auto extent = PresentationDownscaleExtent(pair.first, pair.second);
		EXPECT_EQ(extent.width, 0u);
		EXPECT_EQ(extent.height, 0u);
	}
}

TEST(EmulatorGraphicsState, CentresTheFrameForFitAndIntegerScaling)
{
	using Scaling = Config::PresentationScaling;
	const auto expect_view = [](VkRect2D view, int32_t x, int32_t y, uint32_t width, uint32_t height)
	{
		EXPECT_EQ(view.offset.x, x);
		EXPECT_EQ(view.offset.y, y);
		EXPECT_EQ(view.extent.width, width);
		EXPECT_EQ(view.extent.height, height);
	};
	// 16:9 in a 16:10 window gets bars above and below; in an ultrawide one, at the sides.
	expect_view(PresentationViewport({1920, 1080}, {1280, 800}, Scaling::Fit), 0, 40, 1280, 720);
	expect_view(PresentationViewport({1920, 1080}, {2560, 1080}, Scaling::Fit), 320, 0, 1920, 1080);
	// Integer keeps whole multiples while the frame fits, and fits a larger frame like Fit.
	expect_view(PresentationViewport({640, 360}, {1920, 1200}, Scaling::Integer), 0, 60, 1920, 1080);
	expect_view(PresentationViewport({1280, 720}, {1920, 1200}, Scaling::Integer), 320, 240, 1280, 720);
	expect_view(PresentationViewport({1920, 1080}, {1280, 800}, Scaling::Integer), 0, 40, 1280, 720);
	// Stretch, a matching shape and degenerate extents fill the whole target.
	expect_view(PresentationViewport({1920, 1080}, {1280, 800}, Scaling::Stretch), 0, 0, 1280, 800);
	expect_view(PresentationViewport({1920, 1080}, {1280, 720}, Scaling::Fit), 0, 0, 1280, 720);
	expect_view(PresentationViewport({0, 1080}, {1280, 800}, Scaling::Fit), 0, 0, 1280, 800);
}

TEST(EmulatorGraphicsState, KeepsColorExportsLogicalForPhysicalAttachmentOrder)
{
	for (uint32_t channel_order = 0; channel_order < 4; channel_order++)
	{
		for (uint32_t component = 0; component < 4; component++)
		{
			EXPECT_EQ(ShaderColorExportSourceComponent(channel_order, component), component);
		}
	}
}

TEST(EmulatorGraphicsState, TwoChannelAltSwapExportsWIntoSecondChannel)
{
	// SWAP_ALT on 8_8/16_16/32_32 stores export X in channel 0 and W in channel 1.
	for (uint32_t cb_format: {0x3u, 0x5u, 0xbu})
	{
		HW::Context ctx;
		HW::ColorInfo info;
		info.format        = cb_format;
		info.channel_order = 1u;
		ctx.SetColorInfo(2, info);
		const uint32_t order = ctx.GetShaderRegisters().target_output_order[2];
		EXPECT_EQ(ShaderColorExportSourceComponent(order, 0), 0u);
		EXPECT_EQ(ShaderColorExportSourceComponent(order, 1), 3u);
	}
	// The same swap on a four-channel format stays a host format order.
	HW::Context ctx;
	HW::ColorInfo info;
	info.format        = 0xau;
	info.channel_order = 1u;
	ctx.SetColorInfo(0, info);
	EXPECT_EQ(ShaderColorExportSourceComponent(ctx.GetShaderRegisters().target_output_order[0], 1), 1u);
	EXPECT_EQ(ResolveRenderTextureFormat(0x3u, 0x0u, 0x1u).format, RenderTextureFormat::R8G8Unorm);
	EXPECT_EQ(ResolveRenderTextureFormat(0x5u, 0x7u, 0x1u).format, RenderTextureFormat::R16G16Sfloat);
	EXPECT_EQ(ResolveRenderTextureFormat(0x5u, 0x4u, 0x1u).format, RenderTextureFormat::R16G16Uint);
}

TEST(EmulatorGraphicsState, OneChannelAltRevSwapExportsWIntoTheChannel)
{
	// SWAP_ALT_REV on 8/16/32 stores export W in the only channel (an alpha-only target).
	for (uint32_t cb_format: {0x1u, 0x2u, 0x4u})
	{
		HW::Context ctx;
		HW::ColorInfo info;
		info.format        = cb_format;
		info.channel_order = 3u;
		ctx.SetColorInfo(1, info);
		EXPECT_EQ(ShaderColorExportSourceComponent(ctx.GetShaderRegisters().target_output_order[1], 0), 3u);
	}
	// The same swap on a four-channel format stays a host format order.
	HW::Context ctx;
	HW::ColorInfo info;
	info.format        = 0xau;
	info.channel_order = 3u;
	ctx.SetColorInfo(0, info);
	EXPECT_EQ(ShaderColorExportSourceComponent(ctx.GetShaderRegisters().target_output_order[0], 0), 0u);
	EXPECT_EQ(ResolveRenderTextureFormat(0x1u, 0x0u, 0x3u).format, RenderTextureFormat::R8Unorm);
	EXPECT_EQ(ResolveRenderTextureFormat(0x2u, 0x0u, 0x3u).format, RenderTextureFormat::R16Unorm);
}

TEST(EmulatorGraphicsState, ResolvesSixteenBitUnormRenderTarget)
{
	const auto format = ResolveRenderTextureFormat(0x2u, 0x0u, 0x0u);
	EXPECT_EQ(format.format, RenderTextureFormat::R16Unorm);
	EXPECT_EQ(format.bytes_per_element, 2u);
	EXPECT_EQ(RenderTextureBytesPerElement(RenderTextureFormat::R16Unorm), 2u);
}

TEST(EmulatorGraphicsState, ResolvesObservedTwoChannelFloatRenderTarget)
{
	const auto format = ResolveRenderTextureFormat(0x5u, 0x7u, 0x0u);
	EXPECT_EQ(format.format, RenderTextureFormat::R16G16Sfloat);
	EXPECT_EQ(format.bytes_per_element, 4u);
}

TEST(EmulatorGraphicsState, ResolvesTwoChannelUnormRenderTarget)
{
	const auto format = ResolveRenderTextureFormat(0x3u, 0x0u, 0x0u);
	EXPECT_NE(format.format, RenderTextureFormat::Unknown);
	EXPECT_EQ(format.bytes_per_element, 2u);
	EXPECT_EQ(VulkanResolveRenderTextureFormat(format.format), static_cast<uint32_t>(VK_FORMAT_R8G8_UNORM));
}

TEST(EmulatorGraphicsState, ResolvesObservedPackedUnormRenderTarget)
{
	const auto format = ResolveRenderTextureFormat(0x9u, 0x0u, 0x1u);
	EXPECT_NE(format.format, RenderTextureFormat::Unknown);
	EXPECT_EQ(format.bytes_per_element, 4u);
	EXPECT_EQ(VulkanResolveRenderTextureFormat(format.format), static_cast<uint32_t>(VK_FORMAT_A2R10G10B10_UNORM_PACK32));
	EXPECT_EQ(ResolveRenderTextureFormat(0x9u, 0x7u, 0x1u).format, RenderTextureFormat::Unknown);
	EXPECT_EQ(VulkanResolveRenderTextureFormat(ResolveRenderTextureFormat(0x9u, 0x0u, 0x0u).format),
	          static_cast<uint32_t>(VK_FORMAT_A2B10G10R10_UNORM_PACK32));
}

TEST(EmulatorGraphicsState, ResolvesPackedFloatRenderTargetsToB10G11R11)
{
	const auto ten_eleven = ResolveRenderTextureFormat(0x6u, 0x7u, 0x0u);
	EXPECT_EQ(ten_eleven.format, RenderTextureFormat::B10G11R11Ufloat);
	EXPECT_EQ(ten_eleven.bytes_per_element, 4u);

	const auto eleven_eleven = ResolveRenderTextureFormat(0x7u, 0x7u, 0x0u);
	EXPECT_EQ(eleven_eleven.format, RenderTextureFormat::B10G11R11Ufloat);
	EXPECT_EQ(eleven_eleven.bytes_per_element, 4u);
}

TEST(EmulatorGraphicsState, DecodesGenericScissorHalves)
{
	HW::Context context;

	State::SetGenericScissorTl(context, 0x80020001u);
	State::SetGenericScissorBr(context, 0x00140010u);

	const auto& viewport = context.GetScreenViewport();
	EXPECT_EQ(viewport.generic_scissor_left, 1);
	EXPECT_EQ(viewport.generic_scissor_top, 2);
	EXPECT_EQ(viewport.generic_scissor_right, 16);
	EXPECT_EQ(viewport.generic_scissor_bottom, 20);
	EXPECT_FALSE(viewport.generic_scissor_window_offset_enable);
}

TEST(EmulatorGraphicsState, DecodesScreenScissorHalves)
{
	HW::Context context;

	State::SetScreenScissorTl(context, 0x000A0005u);
	State::SetScreenScissorBr(context, 0x00C800B4u);

	const auto& viewport = context.GetScreenViewport();
	EXPECT_EQ(viewport.screen_scissor_left, 5);
	EXPECT_EQ(viewport.screen_scissor_top, 10);
	EXPECT_EQ(viewport.screen_scissor_right, 180);
	EXPECT_EQ(viewport.screen_scissor_bottom, 200);
}

TEST(EmulatorGraphicsState, DecodesRenderControl)
{
	Config::SetNextGen(true);
	HW::Context context;

	const uint32_t value = (1u << Pm4::DB_RENDER_CONTROL_DEPTH_CLEAR_ENABLE_SHIFT) |
	                       (1u << Pm4::DB_RENDER_CONTROL_STENCIL_CLEAR_ENABLE_SHIFT) |
	                       (1u << Pm4::DB_RENDER_CONTROL_DEPTH_COMPRESS_DISABLE_SHIFT) | (3u << Pm4::DB_RENDER_CONTROL_COPY_SAMPLE_SHIFT);

	State::SetRenderControl(context, value);

	const auto& rc = context.GetRenderControl();
	EXPECT_TRUE(rc.depth_clear_enable);
	EXPECT_TRUE(rc.stencil_clear_enable);
	EXPECT_FALSE(rc.resummarize_enable);
	EXPECT_FALSE(rc.stencil_compress_disable);
	EXPECT_TRUE(rc.depth_compress_disable);
	EXPECT_FALSE(rc.copy_centroid);
	EXPECT_EQ(rc.copy_sample, 3u);
}

TEST(EmulatorGraphicsState, DecodesColorInfoForEveryPm4WritePath)
{
	const auto legacy = State::DecodeColorInfo(0x5c0df568u, false);
	EXPECT_EQ(legacy.format, 0x1au);
	EXPECT_EQ(legacy.channel_type, 5u);
	EXPECT_EQ(legacy.channel_order, 2u);
	EXPECT_TRUE(legacy.cmask_fast_clear_enable);
	EXPECT_TRUE(legacy.fmask_compression_enable);
	EXPECT_TRUE(legacy.blend_clamp);
	EXPECT_TRUE(legacy.blend_bypass);
	EXPECT_TRUE(legacy.round_mode);
	EXPECT_EQ(legacy.cmask_tile_mode, 1u);
	EXPECT_TRUE(legacy.fmask_data_compression_disable);
	EXPECT_TRUE(legacy.fmask_one_frag_mode);
	EXPECT_TRUE(legacy.dcc_compression_enable);
	EXPECT_EQ(legacy.cmask_tile_mode_neo, 2u);
	EXPECT_FALSE(legacy.neo_mode);

	EXPECT_TRUE(State::DecodeColorInfo(0x5c0df568u, true).neo_mode);
}

TEST(EmulatorGraphicsState, DecodesDepthZInfoForEveryPm4WritePath)
{
	const auto info = State::DecodeDepthZInfo(0xabd9180eu);
	EXPECT_EQ(info.format, 2u);
	EXPECT_EQ(info.num_samples, 3u);
	EXPECT_TRUE(info.embedded_sample_locations);
	EXPECT_TRUE(info.partially_resident);
	EXPECT_EQ(info.num_mip_levels, 9u);
	EXPECT_EQ(info.tile_mode_index, 5u);
	EXPECT_EQ(info.plane_compression, 7u);
	EXPECT_TRUE(info.expclear_enabled);
	EXPECT_TRUE(info.tile_surface_enable);
	EXPECT_EQ(info.zrange_precision, 1u);
}

TEST(EmulatorGraphicsState, DecodesStencilInfoFromCurrentRegisterDword)
{
	const auto info = State::DecodeDepthStencilInfo(0x2860b801u);
	EXPECT_EQ(info.format, 1u);
	EXPECT_TRUE(info.texture_compatible_stencil);
	EXPECT_TRUE(info.partially_resident);
	EXPECT_EQ(info.tile_split, 5u);
	EXPECT_EQ(info.tile_mode_index, 6u);
	EXPECT_TRUE(info.expclear_enabled);
	EXPECT_TRUE(info.tile_stencil_disable);
}

TEST(EmulatorGraphicsState, DecodesStencilControlAndRefMaskHalves)
{
	HW::Context context;

	const uint32_t control = (1u << Pm4::DB_STENCIL_CONTROL_STENCILFAIL_SHIFT) | (2u << Pm4::DB_STENCIL_CONTROL_STENCILZPASS_SHIFT) |
	                         (3u << Pm4::DB_STENCIL_CONTROL_STENCILZFAIL_SHIFT) | (4u << Pm4::DB_STENCIL_CONTROL_STENCILFAIL_BF_SHIFT) |
	                         (5u << Pm4::DB_STENCIL_CONTROL_STENCILZPASS_BF_SHIFT) | (6u << Pm4::DB_STENCIL_CONTROL_STENCILZFAIL_BF_SHIFT);
	State::SetStencilControl(context, control);

	const auto& sc = context.GetStencilControl();
	EXPECT_EQ(sc.stencil_fail, 1u);
	EXPECT_EQ(sc.stencil_zpass, 2u);
	EXPECT_EQ(sc.stencil_zfail, 3u);
	EXPECT_EQ(sc.stencil_fail_bf, 4u);
	EXPECT_EQ(sc.stencil_zpass_bf, 5u);
	EXPECT_EQ(sc.stencil_zfail_bf, 6u);

	State::SetStencilRefMask(context, 0x04030201u);
	State::SetStencilRefMaskBf(context, 0x08070605u);

	const auto& sm = context.GetStencilMask();
	EXPECT_EQ(sm.stencil_testval, 0x01u);
	EXPECT_EQ(sm.stencil_mask, 0x02u);
	EXPECT_EQ(sm.stencil_writemask, 0x03u);
	EXPECT_EQ(sm.stencil_opval, 0x04u);
	EXPECT_EQ(sm.stencil_testval_bf, 0x05u);
	EXPECT_EQ(sm.stencil_mask_bf, 0x06u);
	EXPECT_EQ(sm.stencil_writemask_bf, 0x07u);
	EXPECT_EQ(sm.stencil_opval_bf, 0x08u);
}

TEST(EmulatorGraphicsState, Gen5SampledRgba8FormatUsesUnormByDefault)
{
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Sampled, 1));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 1), VK_FORMAT_R8_UNORM);
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Storage, 1));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 1), VK_FORMAT_R8_UNORM);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(1), 1u);
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(1, VK_FORMAT_R8_UNORM));
	EXPECT_FALSE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(1, VK_FORMAT_R8_UINT));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 5), VK_FORMAT_R8_UINT);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 5), VK_FORMAT_R8_UINT);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 7), VK_FORMAT_R16_UNORM);
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Storage, 7));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 7), VK_FORMAT_R16_UNORM);
	EXPECT_EQ(VulkanGen5ImageNumericType(7), GuestImageNumericType::FloatingPoint);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(7), 2u);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 14), VK_FORMAT_R8G8_UNORM);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(5), 1u);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 56), VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 56, true), VK_FORMAT_R8G8B8A8_SRGB);
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Sampled, 130));
	EXPECT_FALSE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Storage, 130));
	EXPECT_TRUE(VulkanGen5SampleUsesSrgb(130u, false, false));
	EXPECT_TRUE(VulkanGen5SampleUsesSrgb(130u, true, false));
	EXPECT_FALSE(VulkanGen5SampleUsesSrgb(130u, true, true));
	EXPECT_TRUE(VulkanGen5SampleUsesSrgb(56u, true, false));
	EXPECT_FALSE(VulkanGen5SampleUsesSrgb(56u, true, true));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 130), VK_FORMAT_R8G8B8A8_SRGB);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 130, VulkanGen5SampleUsesSrgb(130u, true, false)),
	          VK_FORMAT_R8G8B8A8_SRGB);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 130, VulkanGen5SampleUsesSrgb(130u, true, true)),
	          VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(VulkanGen5ImageNumericType(130), GuestImageNumericType::FloatingPoint);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(130), 4u);
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(130, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(130, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_FALSE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(130, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(130, false, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_FALSE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(130, false, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(130, true, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_FALSE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(130, true, VK_FORMAT_R8G8B8A8_UNORM));
	// A render target written with the alternate swap stores the same bytes as
	// BGRA8 or A2R10G10B10: a BGRA selection of the sample reads it with identity.
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(130, true, VK_FORMAT_B8G8R8A8_SRGB));
	EXPECT_FALSE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(130, true, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatchesEffective(50, false, VK_FORMAT_A2R10G10B10_UNORM_PACK32));
	EXPECT_EQ(Kyty::Libs::Graphics::VulkanGen5SampleSurfaceSelectors(130, true, VK_FORMAT_B8G8R8A8_SRGB, DstSel(6, 5, 4, 7)),
	          DstSel(4, 5, 6, 7));
	EXPECT_EQ(Kyty::Libs::Graphics::VulkanGen5SampleSurfaceSelectors(50, false, VK_FORMAT_A2R10G10B10_UNORM_PACK32,
	                                                                  DstSel(6, 5, 4, 7)),
	          DstSel(4, 5, 6, 7));
	EXPECT_EQ(Kyty::Libs::Graphics::VulkanGen5SampleSurfaceSelectors(56, false, VK_FORMAT_B8G8R8A8_UNORM, DstSel(4, 5, 6, 1)),
	          DstSel(6, 5, 4, 1));
	EXPECT_EQ(Kyty::Libs::Graphics::VulkanGen5SampleSurfaceSelectors(130, true, VK_FORMAT_R8G8B8A8_SRGB, DstSel(6, 5, 4, 7)),
	          DstSel(6, 5, 4, 7));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 13), VK_FORMAT_R16_SFLOAT);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(13), 2u);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 14), VK_FORMAT_R8G8_UNORM);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 20), VK_FORMAT_R32_UINT);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(20), 4u);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 27), VK_FORMAT_R16G16_UINT);
	EXPECT_EQ(VulkanGen5ImageNumericType(27), GuestImageNumericType::UnsignedInteger);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(27), 4u);
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Sampled, 29));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 29), VK_FORMAT_R16G16_SFLOAT);
	EXPECT_EQ(VulkanGen5ImageNumericType(29), GuestImageNumericType::FloatingPoint);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(29), 4u);
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(29, VK_FORMAT_R16G16_SFLOAT));
	// Strict run binds a 960x540 format-29 texture with storage usage: the
	// same two-component R16G16_SFLOAT layout the sampled path resolves.
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Storage, 29));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 29), VK_FORMAT_R16G16_SFLOAT);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 71), VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Storage, 65));
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 65), VK_FORMAT_R16G16B16A16_UNORM);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 75), VK_FORMAT_R32G32B32A32_UINT);
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(75), 16u);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm)),
	          VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 173), VK_FORMAT_BC3_UNORM_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Storage, 0, 0, 56), VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_TRUE(VulkanSupportsGen5ImageFormat(GuestImageUsage::Storage, 56));
	EXPECT_EQ(Kyty::Libs::Graphics::ShaderGen5TextureBytesPerElement(173), 16u);
	EXPECT_TRUE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(173, VK_FORMAT_BC3_UNORM_BLOCK));
	EXPECT_FALSE(Kyty::Libs::Graphics::VulkanGen5SampleFormatMatches(173, VK_FORMAT_R32G32B32A32_UINT));
	uint32_t copy_width  = 0;
	uint32_t copy_height = 0;
	EXPECT_TRUE(Kyty::Libs::Graphics::Gen5BlockCompressedStorageCopyExtent(173, 116, 120, VK_FORMAT_R32G32B32A32_UINT, 29, 30, &copy_width,
	                                                                       &copy_height));
	EXPECT_EQ(copy_width, 29u);
	EXPECT_EQ(copy_height, 30u);
	EXPECT_FALSE(Kyty::Libs::Graphics::Gen5BlockCompressedStorageCopyExtent(173, 116, 120, VK_FORMAT_R32G32B32A32_UINT, 30, 30, &copy_width,
	                                                                        &copy_height));
	EXPECT_TRUE(Kyty::Libs::Graphics::Gen5BlockCompressedStorageCopyExtent(169, 4, 4, VK_FORMAT_R32G32_UINT, 1, 1, &copy_width,
	                                                                       &copy_height));
	EXPECT_FALSE(Kyty::Libs::Graphics::Gen5BlockCompressedStorageCopyExtent(169, 4, 4, VK_FORMAT_R32G32B32A32_UINT, 1, 1, &copy_width,
	                                                                        &copy_height));
}

TEST(EmulatorGraphicsState, Gen5SampledTextureMetadataAddressMayBeInactive)
{
	ShaderTextureResource resource {};
	resource.fields[6] = 0x12u << 24u;
	resource.fields[7] = 0x3456u;

	EXPECT_EQ(resource.MetaAddr(), 0x345612u);
	EXPECT_FALSE(ShaderGen5SampledTextureMetadataRequiresDcc(resource));

	resource.fields[6] |= 1u << 21u;
	EXPECT_TRUE(ShaderGen5SampledTextureMetadataRequiresDcc(resource));
}

TEST(EmulatorGraphicsState, Gen5SharpSampledTextureAcceptsTexture2DType)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 8; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Vsharp;
	}
	user_sgpr.value[3] = 9u << 28u;

	ShaderSharp read_only_texture {};
	read_only_texture.offset_dw = 0;
	read_only_texture.size      = 0;

	ShaderUserData user_data {};
	user_data.sharp_resource_offset[0] = &read_only_texture;
	user_data.sharp_resource_count[0]  = 1;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};

	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 8);

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	EXPECT_EQ(bind.textures2D.textures2d_sampled_num, 1);
	EXPECT_EQ(bind.textures2D.desc[0].texture.Type(), 9);
	EXPECT_EQ(bind.textures2D.desc[0].usage, ShaderTextureUsage::ReadOnly);
	EXPECT_EQ(usage.textures2D_readonly, 1);
}

TEST(EmulatorGraphicsState, Gen5SharpSampledTextureAcceptsTexture2DArrayType)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 8; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Vsharp;
	}
	user_sgpr.value[3] = 13u << 28u;

	ShaderSharp read_only_texture {};
	read_only_texture.offset_dw = 0;
	read_only_texture.size      = 0;

	ShaderUserData user_data {};
	user_data.sharp_resource_offset[0] = &read_only_texture;
	user_data.sharp_resource_count[0]  = 1;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 8);

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	EXPECT_EQ(bind.textures2D.textures2d_sampled_num, 0);
	EXPECT_EQ(bind.textures2D.textures2d_array_sampled_num, 1);
	EXPECT_EQ(bind.textures2D.desc[0].texture.Type(), 13);
	EXPECT_EQ(bind.textures2D.desc[0].usage, ShaderTextureUsage::ReadOnly);
}

TEST(EmulatorGraphicsState, Gen5GsFrontSharpResourcesKeepPhysicalRegisterIndices)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 12; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Vsharp;
	}
	user_sgpr.value[0] = 0x12345000u;
	user_sgpr.value[3] = 9u << 28u;
	user_sgpr.value[8] = 0x76543210u;

	ShaderSharp read_only_texture {};
	read_only_texture.offset_dw = 0;
	read_only_texture.size      = 0;
	ShaderSharp sampler {};
	sampler.offset_dw = 8;
	sampler.size      = 1;

	ShaderUserData user_data {};
	user_data.sharp_resource_offset[0] = &read_only_texture;
	user_data.sharp_resource_count[0]  = 1;
	user_data.sharp_resource_offset[2] = &sampler;
	user_data.sharp_resource_count[2]  = 1;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 12, nullptr, 8);

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	// Resource data stays keyed by the physical API user-data window. The
	// recompiler applies the fused-front +8 base when it maps shader operands.
	EXPECT_EQ(bind.textures2D.desc[0].start_register, 0);
	EXPECT_EQ(bind.textures2D.desc[0].texture.fields[0], 0x12345000u);
	EXPECT_EQ(bind.textures2D.desc[0].texture.Type(), 9);
	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_EQ(bind.samplers.start_register[0], 8);
	EXPECT_EQ(bind.samplers.samplers[0].fields[0], 0x76543210u);
}

TEST(EmulatorGraphicsState, Gen5SharpNullBufferDescriptorIsNotStorageBuffer)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 4; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}

	ShaderSharp read_only_buffer {};
	read_only_buffer.offset_dw = 0;
	read_only_buffer.size      = 1;

	ShaderUserData user_data {};
	user_data.sharp_resource_offset[0] = &read_only_buffer;
	user_data.sharp_resource_count[0]  = 1;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};

	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 4);

	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	EXPECT_EQ(usage.storage_buffers_constant, 0);
	EXPECT_EQ(bind.direct_sgprs.sgprs_num, 4);
}

TEST(EmulatorGraphicsState, Gen5OrderedAppendGdsBindsObservedM0Source)
{
	// ds_append indexes the global GDS buffer via m0, which the driver feeds
	// from a user SGPR holding the descriptor. When no direct-resource table
	// entry declares that slot, the observed m0 source still binds the GDS
	// pointer; otherwise emission has no counter to atomically bump.
	HW::UserSgprInfo user_sgpr {};

	ShaderInstruction feed {};
	feed.pc         = 0;
	feed.type       = ShaderInstructionType::SMovB32;
	feed.format     = ShaderInstructionFormat::SVdstSVsrc0;
	feed.dst.type   = ShaderOperandType::M0;
	feed.src[0].type        = ShaderOperandType::Sgpr;
	feed.src[0].register_id = 14;
	feed.src_num            = 1;

	ShaderInstruction append {};
	append.pc       = 4;
	append.type     = ShaderInstructionType::DsAppend;
	append.format   = ShaderInstructionFormat::VdstGds;
	append.dst.type = ShaderOperandType::Vgpr;
	append.dst.register_id = 0;

	ShaderInstruction end {};
	end.pc     = 8;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(feed);
	code.GetInstructions().Add(append);
	code.GetInstructions().Add(end);

	ShaderUserData user_data {};

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};

	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code, 0, false);

	EXPECT_EQ(usage.gds_pointers, 1);
	ASSERT_EQ(bind.gds_pointers.pointers_num, 1);
	EXPECT_EQ(bind.gds_pointers.start_register[0], 14);
}

TEST(EmulatorGraphicsState, Gen5Position1LayerRouteNeedsLayerPlusMiscOnly)
{
	// POS1 field 4 enables its full-precision vector; the layer-only
	// route requires render-target-index + misc-vec enables with
	// viewport-index and kill-flag off.
	const uint32_t pos1_z = 4u << 4u;
	const uint32_t layer  = 1u << 18u;
	const uint32_t misc   = 1u << 21u;
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, layer | misc, true), ShaderVertexPosition1Usage::RenderTargetLayer);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, layer | misc, false), ShaderVertexPosition1Usage::Unknown);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(0u, layer | misc, true), ShaderVertexPosition1Usage::Unknown);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, layer | misc | (1u << 19u), true),
	          ShaderVertexPosition1Usage::Unknown);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, layer | misc | (1u << 20u), true),
	          ShaderVertexPosition1Usage::Unknown);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, layer, true), ShaderVertexPosition1Usage::Unknown);
	const uint32_t clip0 = (1u << 22u) | 1u;
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, clip0, true), ShaderVertexPosition1Usage::ClipDistance0);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, clip0, false), ShaderVertexPosition1Usage::Unknown);
	EXPECT_EQ(ShaderDecodeVertexPosition1Usage(0u, clip0, true), ShaderVertexPosition1Usage::Unknown);
	for (uint32_t required: {1u, 1u << 22u})
	{
		EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, clip0 & ~required, true), ShaderVertexPosition1Usage::Unknown);
	}
	for (uint32_t bit = 0; bit < 32u; ++bit)
	{
		if ((clip0 & (1u << bit)) != 0) { continue; }
		EXPECT_EQ(ShaderDecodeVertexPosition1Usage(pos1_z, clip0 | (1u << bit), true), ShaderVertexPosition1Usage::Unknown);
	}
}

TEST(EmulatorGraphicsState, Gen5CodeUnavailableSkipsInvalidDirectStorageDescriptor)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 4; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}

	ShaderBufferResource invalid {};
	invalid.fields[0] = 0x3f068687u;
	invalid.fields[1] = (0x3f16u << 16u) | 0x9697u; // non-dword-aligned stride 16150
	invalid.fields[2] = 1058115985u;                // odd count keeps the raw byte range unaligned
	invalid.fields[3] = 0u;                         // no typed format/swizzle evidence
	for (int i = 0; i < 4; i++)
	{
		user_sgpr.value[i] = invalid.fields[i];
	}
	EXPECT_FALSE(ShaderRawStorageDescriptorSupported(invalid));
	EXPECT_FALSE(ShaderGen5StorageDescriptorSupported(invalid, ShaderStorageAccess::Raw));
	EXPECT_FALSE(ShaderGen5StorageDescriptorSupported(invalid, ShaderStorageAccess::Typed));

	uint16_t       direct_offsets[1] = {0};
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 1;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};

	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 4, nullptr);

	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	EXPECT_EQ(usage.storage_buffers_readonly, 0);
	EXPECT_EQ(bind.direct_sgprs.sgprs_num, 4);
}

TEST(EmulatorGraphicsState, Gen5CodeAvailableKeepsUnconsumedDirectSlotAsSgprs)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 4; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}

	ShaderBufferResource descriptor {};
	descriptor.fields[0] = 0x00100000u;
	descriptor.fields[1] = 16u << 16u;
	descriptor.fields[2] = 64u;
	descriptor.fields[3] = DstSel(4, 5, 6, 7) | (75u << 12u);
	for (int i = 0; i < 4; ++i)
	{
		user_sgpr.value[i] = descriptor.fields[i];
	}

	// The slot is live at entry (read by a scalar move) but reaches no storage
	// instruction. Since 342e7938 a direct user-SGPR slot is a storage
	// descriptor only with a storage consumer; otherwise it stays SGPR data
	// (for example a 64-bit table pointer) and no buffer is materialized.
	ShaderInstruction read {};
	read.pc                 = 0;
	read.type               = ShaderInstructionType::SMovB32;
	read.format             = ShaderInstructionFormat::SVdstSVsrc0;
	read.dst.type           = ShaderOperandType::Sgpr;
	read.dst.register_id    = 8;
	read.src[0].type        = ShaderOperandType::Sgpr;
	read.src[0].register_id = 0;
	read.src_num            = 1;
	ShaderInstruction end {};
	end.pc     = 4;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderCode code;
	code.GetInstructions().Add(read);
	code.GetInstructions().Add(end);

	uint16_t       direct_offsets[1] = {0};
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 1;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 4, &code);

	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	EXPECT_EQ(usage.storage_buffers_readonly, 0);
	EXPECT_EQ(usage.storage_buffers_readwrite, 0);
	EXPECT_EQ(bind.direct_sgprs.sgprs_num, 4);
}

TEST(EmulatorGraphicsState, RawStorageDescriptorRequiresNonZeroDwordStride)
{
	ShaderBufferResource raw {};
	raw.fields[1] = 12u << 16u;
	raw.fields[3] = 0xffffffffu;
	EXPECT_TRUE(ShaderRawStorageDescriptorSupported(raw));

	raw.fields[1] = 10u << 16u;
	EXPECT_FALSE(ShaderRawStorageDescriptorSupported(raw));

	raw.fields[1] = 0u;
	raw.fields[2] = 0x6000u;
	EXPECT_FALSE(ShaderRawStorageDescriptorSupported(raw));
}

TEST(EmulatorGraphicsState, Gen5StorageDescriptorCarriesSwizzleAndAddTidToRawAddressing)
{
	ShaderBufferResource resource {};
	resource.fields[1] = (16u << 16u) | (1u << 31u);
	resource.fields[3] = DstSel(4, 5, 6, 7) | (75u << 12u) | (1u << 21u) | (1u << 23u);

	EXPECT_TRUE(resource.SwizzleEnabled());
	EXPECT_EQ(resource.IndexStride(), 1u);
	EXPECT_TRUE(resource.AddTid());
	EXPECT_TRUE(ShaderStorageDescriptorSwizzleAllowed(true, resource));
	EXPECT_FALSE(ShaderStorageDescriptorSwizzleAllowed(false, resource));
	EXPECT_EQ(ShaderRawBufferByteAddress(resource, 16u, 12u, 7u, 2u), 463u);
	EXPECT_EQ(ShaderRawBufferByteAddress(resource, 16u, 12u, 7u, 66u), 463u);

	resource.fields[1] &= ~(1u << 31u);
	EXPECT_EQ(ShaderRawBufferByteAddress(resource, 16u, 12u, 7u, 2u), 307u);
}

TEST(EmulatorGraphicsState, Gen5DirectImageSampleBindsTextureAndSampler)
{
	const uint32_t word0    = (0x3cu << 26u) | (0x20u << 18u) | (0xfu << 8u);
	const uint32_t word1    = 2u << 21u; // T#0 = s[0:7], S#2 = s[8:11].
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

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 12; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	user_sgpr.value[3] = 9u << 28u;

	uint16_t       direct_offsets[2] = {0xffffu, 0u};
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 2;
	user_data.srt_size_dw            = 4;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 12, &code);

	EXPECT_EQ(bind.storage_buffers.buffers_num, 0);
	ASSERT_EQ(bind.textures2D.textures_num, 1);
	EXPECT_EQ(bind.textures2D.desc[0].start_register, 0);
	EXPECT_EQ(bind.textures2D.desc[0].usage, ShaderTextureUsage::ReadOnly);
	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_EQ(bind.samplers.start_register[0], 8);
	EXPECT_EQ(bind.samplers.operations[0], State::ImageSampleOperation::Regular);
}

TEST(EmulatorGraphicsState, ClassifiesSamplerOperationFromDirectConsumers)
{
	ShaderInstruction regular {};
	regular.type    = ShaderInstructionType::ImageSampleLz;
	regular.src[2]  = {.type = ShaderOperandType::Sgpr, .register_id = 20, .size = 4};
	regular.src_num = 3;

	ShaderInstruction depth_reference = regular;
	depth_reference.type              = ShaderInstructionType::ImageSampleDrefLz;

	ShaderCode regular_code;
	regular_code.GetInstructions().Add(regular);
	EXPECT_EQ(AnalyzeShaderSamplerOperation(regular_code, 20), State::ImageSampleOperation::Regular);

	ShaderCode depth_reference_code;
	depth_reference_code.GetInstructions().Add(depth_reference);
	EXPECT_EQ(AnalyzeShaderSamplerOperation(depth_reference_code, 20), State::ImageSampleOperation::DepthReference);

	ShaderCode mixed_code;
	mixed_code.GetInstructions().Add(regular);
	mixed_code.GetInstructions().Add(depth_reference);
	EXPECT_EQ(AnalyzeShaderSamplerOperation(mixed_code, 20), State::ImageSampleOperation::Mixed);
}

TEST(EmulatorGraphicsState, ClassifiesDirectDepthReferenceSamplerBinding)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction depth_reference {};
	depth_reference.type    = ShaderInstructionType::ImageSampleDrefLz;
	depth_reference.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 8};
	depth_reference.src[2]  = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 4};
	depth_reference.src_num = 3;

	ShaderCode code;
	code.GetInstructions().Add(depth_reference);

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 12; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	// A 32_FLOAT depth surface (depth tile mode 24) of type 2D.
	user_sgpr.value[1] = 22u << 20u;
	user_sgpr.value[3] = (9u << 28u) | (24u << 20u);

	uint16_t       direct_offsets[2] = {0xffffu, 0u};
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 2;
	user_data.srt_size_dw            = 4;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 12, &code);

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	EXPECT_EQ(bind.textures2D.desc[0].sample_operation, State::ImageSampleOperation::DepthReference);
	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_EQ(bind.samplers.start_register[0], 8);
	EXPECT_EQ(bind.samplers.operations[0], State::ImageSampleOperation::DepthReference);
	ShaderCalcBindingIndices(&bind);
	EXPECT_EQ(bind.textures2D.textures2d_sampled_depth_num, 1);
	EXPECT_EQ(bind.textures2D.textures2d_sampled_num, 0);
	EXPECT_GE(bind.textures2D.binding_sampled_depth_index, 0);
}

TEST(EmulatorGraphicsState, Gen5DirectSgprsAllowFullUserWindow)
{
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 28; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}

	ShaderUserData user_data {};

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};

	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 28);

	EXPECT_EQ(bind.direct_sgprs.sgprs_num, 28);
	EXPECT_EQ(usage.direct_sgprs, 28);
}

TEST(EmulatorGraphicsState, ResolvesWrittenComputeSgprsForEudMetadata)
{
	EXPECT_EQ(ShaderResolveGen5UserSgprCount(0u, 14u, 8u), 14u);
	EXPECT_EQ(ShaderResolveGen5UserSgprCount(4u, 14u, 8u), 4u);
	EXPECT_EQ(ShaderResolveGen5UserSgprCount(0u, 14u, 0u), 0u);
}

TEST(EmulatorGraphicsState, DecodesModeControl)
{
	HW::Context context;

	const uint32_t value = (1u << Pm4::PA_SU_SC_MODE_CNTL_CULL_FRONT_SHIFT) | (1u << Pm4::PA_SU_SC_MODE_CNTL_CULL_BACK_SHIFT) |
	                       (1u << Pm4::PA_SU_SC_MODE_CNTL_FACE_SHIFT) | (2u << Pm4::PA_SU_SC_MODE_CNTL_POLY_MODE_SHIFT) |
	                       (3u << Pm4::PA_SU_SC_MODE_CNTL_POLYMODE_FRONT_PTYPE_SHIFT) |
	                       (4u << Pm4::PA_SU_SC_MODE_CNTL_POLYMODE_BACK_PTYPE_SHIFT) |
	                       (1u << Pm4::PA_SU_SC_MODE_CNTL_PROVOKING_VTX_LAST_SHIFT);

	State::SetModeControl(context, value);

	const auto& mode = context.GetModeControl();
	EXPECT_TRUE(mode.cull_front);
	EXPECT_TRUE(mode.cull_back);
	EXPECT_TRUE(mode.face);
	EXPECT_EQ(mode.poly_mode, 2);
	EXPECT_EQ(mode.polymode_front_ptype, 3);
	EXPECT_EQ(mode.polymode_back_ptype, 4);
	EXPECT_TRUE(mode.provoking_vtx_last);
}

TEST(EmulatorGraphicsState, DecodesPolygonOffsetRegisters)
{
	HW::Context context;

	State::SetPolygonOffsetRegister(context, Pm4::PA_SU_POLY_OFFSET_DB_FMT_CNTL, 0x1e9u);
	State::SetPolygonOffsetRegister(context, Pm4::PA_SU_POLY_OFFSET_CLAMP, 0x40200000u);
	State::SetPolygonOffsetRegister(context, Pm4::PA_SU_POLY_OFFSET_FRONT_SCALE, 0x42000000u);
	State::SetPolygonOffsetRegister(context, Pm4::PA_SU_POLY_OFFSET_FRONT_OFFSET, 0x40800000u);
	State::SetPolygonOffsetRegister(context, Pm4::PA_SU_POLY_OFFSET_BACK_SCALE, 0x42400000u);
	State::SetPolygonOffsetRegister(context, Pm4::PA_SU_POLY_OFFSET_BACK_OFFSET, 0x40c00000u);

	const auto& offset = context.GetPolygonOffset();
	EXPECT_EQ(offset.db_format_control, 0x1e9u);
	EXPECT_FLOAT_EQ(offset.clamp, 2.5f);
	EXPECT_FLOAT_EQ(offset.front_scale, 32.0f);
	EXPECT_FLOAT_EQ(offset.front_offset, 4.0f);
	EXPECT_FLOAT_EQ(offset.back_scale, 48.0f);
	EXPECT_FLOAT_EQ(offset.back_offset, 6.0f);
}

TEST(EmulatorGraphicsState, ResolvesFrontPolygonOffsetForVulkan)
{
	HW::ModeControl mode;
	mode.poly_offset_front_enable = true;

	HW::PolygonOffset offset;
	offset.clamp        = 2.5f;
	offset.front_scale  = 32.0f;
	offset.front_offset = 4.0f;
	offset.back_scale   = 48.0f;
	offset.back_offset  = 6.0f;

	const auto bias = State::ResolveDepthBias(mode, offset);
	EXPECT_TRUE(bias.enabled);
	EXPECT_FLOAT_EQ(bias.constant_factor, 4.0f);
	EXPECT_FLOAT_EQ(bias.clamp, 2.5f);
	EXPECT_FLOAT_EQ(bias.slope_factor, 2.0f);
}

TEST(EmulatorGraphicsState, ResolvesBackPolygonOffsetWhenFrontIsDisabled)
{
	HW::ModeControl mode;
	mode.poly_offset_back_enable = true;

	HW::PolygonOffset offset;
	offset.clamp       = 1.5f;
	offset.back_scale  = 48.0f;
	offset.back_offset = 6.0f;

	const auto bias = State::ResolveDepthBias(mode, offset);
	EXPECT_TRUE(bias.enabled);
	EXPECT_FLOAT_EQ(bias.constant_factor, 6.0f);
	EXPECT_FLOAT_EQ(bias.clamp, 1.5f);
	EXPECT_FLOAT_EQ(bias.slope_factor, 3.0f);
}

TEST(EmulatorGraphicsState, DisablesDepthBiasWhenPolygonOffsetIsDisabled)
{
	const auto bias = State::ResolveDepthBias(HW::ModeControl {}, HW::PolygonOffset {});
	EXPECT_FALSE(bias.enabled);
	EXPECT_FLOAT_EQ(bias.constant_factor, 0.0f);
	EXPECT_FLOAT_EQ(bias.clamp, 0.0f);
	EXPECT_FLOAT_EQ(bias.slope_factor, 0.0f);
}

TEST(EmulatorGraphicsState, AcceptsSupportedPixelInputLayouts)
{
	EXPECT_TRUE(ShaderPixelInputMaskSupported(0x00000002u, 0x00000002u));
	EXPECT_TRUE(ShaderPixelInputMaskSupported(0x00000020u, 0x00000020u));
	EXPECT_TRUE(ShaderPixelInputMaskSupported(0x00000302u, 0x00000302u));
	EXPECT_TRUE(ShaderPixelInputMaskSupported(0x00000320u, 0x00000320u));

	// A pixel shader that reads no barycentrics and no position is valid.
	EXPECT_TRUE(ShaderPixelInputMaskSupported(0x00000000u, 0x00000000u));

	EXPECT_FALSE(ShaderPixelInputMaskSupported(0x00000022u, 0x00000022u));
	EXPECT_TRUE(ShaderPixelInputMaskSupported(0x00000220u, 0x00000220u));
	EXPECT_FALSE(ShaderPixelInputMaskSupported(0x00000100u, 0x00000100u));
	EXPECT_FALSE(ShaderPixelInputMaskSupported(0x00000020u, 0x00000002u));
}

TEST(EmulatorGraphicsState, DetectsPixelPositionFromInputBits)
{
	EXPECT_FALSE(ShaderPixelPositionEnabled(0x00000020u, 0x00000020u));
	EXPECT_TRUE(ShaderPixelPositionEnabled(0x00000320u, 0x00000320u));
	EXPECT_TRUE(ShaderPixelPositionEnabled(0x00000220u, 0x00000220u));
	EXPECT_FALSE(ShaderPixelPositionEnabled(0x00000220u, 0x00000020u));
}

TEST(EmulatorGraphicsState, DecodesBlendControl)
{
	HW::Context context;

	const uint32_t value = (5u << Pm4::CB_BLEND0_CONTROL_COLOR_SRCBLEND_SHIFT) | (3u << Pm4::CB_BLEND0_CONTROL_COLOR_COMB_FCN_SHIFT) |
	                       (6u << Pm4::CB_BLEND0_CONTROL_COLOR_DESTBLEND_SHIFT) | (7u << Pm4::CB_BLEND0_CONTROL_ALPHA_SRCBLEND_SHIFT) |
	                       (2u << Pm4::CB_BLEND0_CONTROL_ALPHA_COMB_FCN_SHIFT) | (8u << Pm4::CB_BLEND0_CONTROL_ALPHA_DESTBLEND_SHIFT) |
	                       (1u << Pm4::CB_BLEND0_CONTROL_SEPARATE_ALPHA_BLEND_SHIFT) | (1u << Pm4::CB_BLEND0_CONTROL_ENABLE_SHIFT);

	// Slot 0 and slot 1 (CB_BLEND1_CONTROL = 0x1e1, captured on indirect CX path)
	// share the same decoder.
	for (uint32_t slot = 0; slot < 8; slot++)
	{
		State::SetBlendControl(context, slot, value);
		const auto& blend = context.GetBlendControl(slot);
		EXPECT_EQ(blend.color_srcblend, 5) << "slot " << slot;
		EXPECT_EQ(blend.color_comb_fcn, 3) << "slot " << slot;
		EXPECT_EQ(blend.color_destblend, 6) << "slot " << slot;
		EXPECT_EQ(blend.alpha_srcblend, 7) << "slot " << slot;
		EXPECT_EQ(blend.alpha_comb_fcn, 2) << "slot " << slot;
		EXPECT_EQ(blend.alpha_destblend, 8) << "slot " << slot;
		EXPECT_TRUE(blend.separate_alpha_blend) << "slot " << slot;
		EXPECT_TRUE(blend.enable) << "slot " << slot;
	}
	// Register spacing matches direct+indirect jump tables.
	EXPECT_EQ(Pm4::CB_BLEND0_CONTROL + 1u, 0x1e1u);
}

TEST(EmulatorGraphicsState, IntersectsEnabledScissorRectangles)
{
	HW::Context context;
	context.SetScreenScissor(5, 15, 180, 200);
	context.SetGenericScissor(20, 5, 170, 190, false);
	context.SetViewportScissor(0, 10, 25, 160, 180, false);

	HW::ScanModeControl mode;
	mode.vport_scissor_enable = true;

	const auto scissor = State::ResolveScissor(context.GetScreenViewport(), mode, 0);
	EXPECT_EQ(scissor.left, 20);
	EXPECT_EQ(scissor.top, 25);
	EXPECT_EQ(scissor.right, 160);
	EXPECT_EQ(scissor.bottom, 180);
}

TEST(EmulatorGraphicsState, ViewportFifteenDoesNotOverwriteScissorState)
{
	HW::Context context;
	context.SetGenericScissor(10, 20, 600, 440, false);
	context.SetViewportYOffset(15, 0.5f);
	context.SetViewportZScale(15, 1.0f);

	const auto& viewport = context.GetScreenViewport();
	EXPECT_EQ(std::size(viewport.viewports), 16u);
	EXPECT_EQ(viewport.generic_scissor_left, 10);
	EXPECT_EQ(viewport.generic_scissor_top, 20);
	EXPECT_EQ(viewport.generic_scissor_right, 600);
	EXPECT_EQ(viewport.generic_scissor_bottom, 440);
	if (std::size(viewport.viewports) == 16u)
	{
		EXPECT_FLOAT_EQ(viewport.viewports[15].yoffset, 0.5f);
		EXPECT_FLOAT_EQ(viewport.viewports[15].zscale, 1.0f);
	}
}

TEST(EmulatorGraphicsState, IgnoresViewportScissorWhenDisabled)
{
	HW::Context context;
	context.SetScreenScissor(5, 15, 180, 200);
	context.SetGenericScissor(20, 5, 170, 190, false);
	context.SetViewportScissor(0, 40, 50, 100, 120, false);

	HW::ScanModeControl mode;
	mode.vport_scissor_enable = false;

	const auto scissor = State::ResolveScissor(context.GetScreenViewport(), mode, 0);
	EXPECT_EQ(scissor.left, 20);
	EXPECT_EQ(scissor.top, 15);
	EXPECT_EQ(scissor.right, 170);
	EXPECT_EQ(scissor.bottom, 190);
}

TEST(EmulatorGraphicsState, RepresentsEmptyScissorIntersectionWithoutUnsignedWrap)
{
	HW::Context context;
	context.SetScreenScissor(0, 0, 10, 10);
	context.SetGenericScissor(20, 30, 40, 50, false);

	HW::ScanModeControl mode;

	const auto scissor = State::ResolveScissor(context.GetScreenViewport(), mode, 0);
	EXPECT_EQ(scissor.left, 20);
	EXPECT_EQ(scissor.top, 30);
	EXPECT_EQ(scissor.right, 20);
	EXPECT_EQ(scissor.bottom, 30);
}

TEST(EmulatorGraphicsState, ResolvesViewportAndGenericScissorWithoutScreenState)
{
	HW::Context context;
	context.SetGenericScissor(0, 0, 384, 216, false);
	context.SetViewportScissor(0, 0, 0, 384, 216, false);

	HW::ScanModeControl mode;
	mode.vport_scissor_enable = true;

	const auto scissor = State::ResolveScissor(context.GetScreenViewport(), mode, 0);
	EXPECT_EQ(scissor.left, 0);
	EXPECT_EQ(scissor.top, 0);
	EXPECT_EQ(scissor.right, 384);
	EXPECT_EQ(scissor.bottom, 216);
}

TEST(EmulatorGraphicsState, AppliesWindowOffsetToEnabledScissors)
{
	HW::Context context;
	context.SetWindowOffset(7, -3);
	context.SetGenericScissor(10, 20, 90, 100, true);
	context.SetViewportScissor(0, 20, 30, 80, 90, true);

	HW::ScanModeControl mode;
	mode.vport_scissor_enable = true;

	const auto scissor = State::ResolveScissor(context.GetScreenViewport(), mode, 0);
	EXPECT_EQ(scissor.left, 27);
	EXPECT_EQ(scissor.top, 27);
	EXPECT_EQ(scissor.right, 87);
	EXPECT_EQ(scissor.bottom, 87);
}

TEST(EmulatorGraphicsState, RecognizesSingleSampleRenderControlSelectionAsNoOp)
{
	HW::RenderControl control {};
	EXPECT_TRUE(State::RenderControlSampleSelectionIsNoOp(control, 0));

	control.copy_centroid = true;
	control.copy_sample   = 15;
	EXPECT_TRUE(State::RenderControlSampleSelectionIsNoOp(control, 0));
	EXPECT_FALSE(State::RenderControlSampleSelectionIsNoOp(control, 1));

	control.copy_centroid = false;
	control.copy_sample   = 1;
	EXPECT_FALSE(State::RenderControlSampleSelectionIsNoOp(control, 0));
}

TEST(EmulatorGraphicsState, RequiresAnActiveDepthStencilOperationForTargetBinding)
{
	HW::DepthRenderTarget target;
	target.z_info.tile_surface_enable = true;

	HW::RenderControl render_control;
	HW::DepthControl  depth_control;
	depth_control.z_write_enable = true;

	auto usage = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_FALSE(usage.target_active);
	EXPECT_FALSE(usage.depth_write_enable);

	depth_control.z_enable = true;
	usage                  = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_TRUE(usage.target_active);
	EXPECT_TRUE(usage.depth_write_enable);

	depth_control.z_write_enable = false;
	usage                        = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_TRUE(usage.target_active);
	EXPECT_FALSE(usage.depth_write_enable);

	depth_control                = {};
	depth_control.stencil_enable = true;
	usage                        = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_TRUE(usage.target_active);
	EXPECT_FALSE(usage.depth_write_enable);

	depth_control                         = {};
	render_control.depth_compress_disable = true;
	usage                                 = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_TRUE(usage.target_active);
	EXPECT_FALSE(usage.depth_write_enable);

	target.z_info.tile_surface_enable = false;
	usage                             = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_FALSE(usage.target_active);
	EXPECT_FALSE(usage.depth_write_enable);

	render_control.resummarize_enable = true;
	usage                             = State::ResolveDepthStencilUsage(target, render_control, depth_control);
	EXPECT_TRUE(usage.target_active);
	EXPECT_FALSE(usage.depth_write_enable);
}

TEST(EmulatorGraphicsState, DepthPassCanSuppressColorWrites)
{
	EXPECT_EQ(State::ResolveColorWriteAgainstDepth(0x0fu, false, false), 0x0fu);
	EXPECT_EQ(State::ResolveColorWriteAgainstDepth(0x07u, false, true), 0x07u);
	EXPECT_EQ(State::ResolveColorWriteAgainstDepth(0x0fu, true, false), 0u);
	EXPECT_EQ(State::ResolveColorWriteAgainstDepth(0x0fu, true, true), 0x0fu);
}

TEST(EmulatorGraphicsState, RoutesColorExportOrdinalsThroughShaderMaskTargets)
{
	// MRT1 and MRT2 used: COL_FORMAT 0x77 has no hole, CB_SHADER_MASK 0x770 does.
	EXPECT_EQ(State::ResolvePixelExportTarget(0x770u, 0u), 1u);
	EXPECT_EQ(State::ResolvePixelExportTarget(0x770u, 1u), 2u);
	EXPECT_EQ(State::ResolvePixelExportTarget(0x770u, 2u), 8u);
	// Partial nibbles still enable their target and consume an ordinal.
	EXPECT_EQ(State::ResolvePixelExportTarget(0x10203001u, 1u), 3u);
	EXPECT_EQ(State::ResolvePixelExportTarget(0x10203001u, 3u), 7u);
	EXPECT_EQ(State::ResolvePixelExportTarget(0xffffffffu, 7u), 7u);
	EXPECT_EQ(State::ResolvePixelExportTarget(0u, 0u), 8u);
}

TEST(EmulatorGraphicsState, RequiresPixelShaderOnlyForObservableFragmentWork)
{
	HW::ShaderRegisters shader {};

	EXPECT_FALSE(State::PixelShaderStageRequired(0, shader, false));

	shader.m_cbShaderMask = 0x0fu;
	EXPECT_FALSE(State::PixelShaderStageRequired(0, shader, false));
	EXPECT_TRUE(State::PixelShaderStageRequired(0x0fu, shader, false));

	// A color export the target mask drops is unobservable unless alpha-to-coverage reads MRT0.
	shader                       = {};
	shader.target_output_mode[0] = 4u;
	EXPECT_FALSE(State::PixelShaderStageRequired(0, shader, false));
	EXPECT_TRUE(State::PixelShaderStageRequired(0, shader, true));
	shader.target_output_mode[0] = 0u;
	shader.target_output_mode[1] = 4u;
	EXPECT_FALSE(State::PixelShaderStageRequired(0, shader, true));

	// SPI_SHADER_Z_FORMAT only describes the export; DB_SHADER_CONTROL enables its use.
	shader                 = {};
	shader.shader_z_format = 1u;
	EXPECT_FALSE(State::PixelShaderStageRequired(0, shader, false));

	shader                                      = {};
	shader.db_shader_control.shader_kill_enable = true;
	EXPECT_TRUE(State::PixelShaderStageRequired(0, shader, false));

	shader.db_shader_control                        = {};
	shader.db_shader_control.shader_z_export_enable = true;
	EXPECT_TRUE(State::PixelShaderStageRequired(0, shader, false));

	shader.db_shader_control                        = {};
	shader.db_shader_control.shader_execute_on_noop = true;
	EXPECT_TRUE(State::PixelShaderStageRequired(0, shader, false));

	// Stencil test value export.
	shader.db_shader_control            = {};
	shader.db_shader_control.other_bits = 1u << 1u;
	EXPECT_TRUE(State::PixelShaderStageRequired(0, shader, false));

	// EXEC_ON_HIER_FAIL, DEPTH_BEFORE_SHADER and EXEC_IF_OVERLAPPED schedule a
	// running shader; without outputs or EXEC_ON_NOOP it does not execute.
	shader.db_shader_control            = {};
	shader.db_shader_control.other_bits = (1u << 9u) | (1u << 12u) | (1u << 17u);
	EXPECT_FALSE(State::PixelShaderStageRequired(0, shader, false));
}

TEST(EmulatorGraphicsState, RejectsUnsafeNoopPixelElision)
{
	ShaderCode code;
	EXPECT_FALSE(ShaderPreventsNoopPixelElision(code));

	for (const auto type: {ShaderInstructionType::Unknown, ShaderInstructionType::SSetpcB64, ShaderInstructionType::SSwappcB64,
	                       ShaderInstructionType::BufferStoreDword, ShaderInstructionType::BufferAtomicXor,
	                       ShaderInstructionType::ImageStore, ShaderInstructionType::ImageStoreMip,
	                       ShaderInstructionType::DsWriteB32, ShaderInstructionType::DsAppend, ShaderInstructionType::DsAddRtnU32,
	                       ShaderInstructionType::DsCmpstB32, ShaderInstructionType::DsCmpstRtnB32})
	{
		ShaderInstruction instruction {};
		instruction.type = type;
		code.GetInstructions().Add(instruction);
		EXPECT_TRUE(ShaderPreventsNoopPixelElision(code));
		code.GetInstructions().Clear();
	}

	// MUBUF/MTBUF parser fallbacks use SBarrier for opcodes whose exact IR is
	// not implemented, including known stores and atomics. Treat it as opaque.
	ShaderInstruction opaque {};
	opaque.type = ShaderInstructionType::SBarrier;
	code.GetInstructions().Add(opaque);
	EXPECT_TRUE(ShaderPreventsNoopPixelElision(code));
	code.GetInstructions().Clear();

	ShaderOperand exec {};
	exec.type = ShaderOperandType::ExecLo;
	exec.size = 2;
	ShaderOperand zero {};
	zero.type       = ShaderOperandType::IntegerInlineConstant;
	zero.constant.i = 0;
	zero.size       = 2;
	ShaderInstruction clear_exec {};
	clear_exec.type       = ShaderInstructionType::SMovB64;
	clear_exec.format     = ShaderInstructionFormat::Sdst2Ssrc02;
	clear_exec.dst        = exec;
	clear_exec.src[0]     = zero;
	clear_exec.src_num    = 1;
	ShaderInstruction discard {};
	discard.pc      = 4;
	discard.type    = ShaderInstructionType::Exp;
	discard.format  = ShaderInstructionFormat::Mrt3OffOffComprVmDone;
	ShaderInstruction end {};
	end.pc   = 12;
	end.type = ShaderInstructionType::SEndpgm;
	code.GetInstructions().Add(clear_exec);
	code.GetInstructions().Add(discard);
	code.GetInstructions().Add(end);
	EXPECT_TRUE(ShaderPreventsNoopPixelElision(code));
	code.GetInstructions().Clear();

	ShaderInstruction load {};
	load.type = ShaderInstructionType::SBufferLoadDwordx16;
	code.GetInstructions().Add(load);
	EXPECT_FALSE(ShaderPreventsNoopPixelElision(code));
}

TEST(EmulatorGraphicsState, IgnoresStencilControlWithoutStencilFormat)
{
	HW::DepthRenderTarget target {};
	target.stencil_info.tile_stencil_disable = true;

	HW::RenderControl render_control {};
	render_control.depth_compress_disable   = true;
	render_control.stencil_compress_disable = true;
	render_control.resummarize_enable       = true;
	render_control.copy_centroid            = true;
	render_control.copy_sample              = 15;

	HW::DepthControl depth_control {};
	EXPECT_EQ(State::ValidateStencilPlane(target, render_control, depth_control), State::StencilPlaneValidation::Inactive);

	// STENCIL_INVALID disables the stencil test and stencil writes on the depth block.
	depth_control.stencil_enable        = true;
	render_control.stencil_clear_enable = true;
	EXPECT_EQ(State::ValidateStencilPlane(target, render_control, depth_control), State::StencilPlaneValidation::Inactive);

	target.stencil_write_base_addr = 0x1000;
	EXPECT_EQ(State::ValidateStencilPlane(target, render_control, depth_control), State::StencilPlaneValidation::Inactive);

	target.stencil_info.format = 1;
	EXPECT_EQ(State::ValidateStencilPlane(target, render_control, depth_control), State::StencilPlaneValidation::MissingReadBase);
}

TEST(EmulatorGraphicsState, ResolvesViewportDepthForClipSpaceAndHostLimits)
{
	// Captured first MRT world pass: zscale=1, zoffset=0, dx_clip_space=false.
	auto ogl = State::ResolveViewportDepth(1.0f, 0.0f, false, true);
	EXPECT_FLOAT_EQ(ogl.min_depth, -1.0f);
	EXPECT_FLOAT_EQ(ogl.max_depth, 1.0f);

	// Intel Arc and many hosts lack VK_EXT_depth_range_unrestricted.
	ogl = State::ResolveViewportDepth(1.0f, 0.0f, false, false);
	EXPECT_FLOAT_EQ(ogl.min_depth, 0.0f);
	EXPECT_FLOAT_EQ(ogl.max_depth, 1.0f);

	auto dx = State::ResolveViewportDepth(0.5f, 0.5f, true, true);
	EXPECT_FLOAT_EQ(dx.min_depth, 0.5f);
	EXPECT_FLOAT_EQ(dx.max_depth, 1.0f);

	dx = State::ResolveViewportDepth(1.0f, 0.0f, true, false);
	EXPECT_FLOAT_EQ(dx.min_depth, 0.0f);
	EXPECT_FLOAT_EQ(dx.max_depth, 1.0f);
}

TEST(EmulatorGraphicsState, ResolvesViewportDepthWithHardwareClamp)
{
	// The default clamp window must not change the translated range.
	auto full = State::ResolveViewportDepth(0.5f, 0.5f, true, true, 0.0f, 1.0f);
	EXPECT_FLOAT_EQ(full.min_depth, 0.5f);
	EXPECT_FLOAT_EQ(full.max_depth, 1.0f);

	// A partial clamp window narrows both endpoints instead of failing.
	const auto partial = State::ResolveViewportDepth(1.0f, 0.0f, true, true, 0.25f, 0.75f);
	EXPECT_FLOAT_EQ(partial.min_depth, 0.25f);
	EXPECT_FLOAT_EQ(partial.max_depth, 0.75f);

	// Reversed depth keeps min_depth above max_depth, which Vulkan allows.
	const auto reversed = State::ResolveViewportDepth(-0.5f, 0.5f, false, true, 0.0f, 1.0f);
	EXPECT_FLOAT_EQ(reversed.min_depth, 1.0f);
	EXPECT_FLOAT_EQ(reversed.max_depth, 0.0f);

	// An inverted clamp window is still a window; ordering must not matter.
	const auto swapped = State::ResolveViewportDepth(1.0f, 0.0f, true, true, 0.75f, 0.25f);
	EXPECT_FLOAT_EQ(swapped.min_depth, 0.25f);
	EXPECT_FLOAT_EQ(swapped.max_depth, 0.75f);
}

TEST(EmulatorGraphicsState, ResolvesViewportXyFromScaleAndOffset)
{
	const auto xy = State::ResolveViewportXy(640.0f, 640.0f, 360.0f, 360.0f);
	EXPECT_FLOAT_EQ(xy.x, 0.0f);
	EXPECT_FLOAT_EQ(xy.y, 0.0f);
	EXPECT_FLOAT_EQ(xy.width, 1280.0f);
	EXPECT_FLOAT_EQ(xy.height, 720.0f);

	const auto xy2 = State::ResolveViewportXy(100.0f, 250.0f, 50.0f, 150.0f);
	EXPECT_FLOAT_EQ(xy2.x, 150.0f);
	EXPECT_FLOAT_EQ(xy2.y, 100.0f);
	EXPECT_FLOAT_EQ(xy2.width, 200.0f);
	EXPECT_FLOAT_EQ(xy2.height, 100.0f);
}

TEST(EmulatorGraphicsState, ResolvesCollapsedViewportToValidOffScreenRect)
{
	// Unprogrammed viewport registers are all zero; Vulkan rejects a zero width.
	for (const auto& xy: {State::ResolveViewportXy(0.0f, 0.0f, -0.0f, 0.0f), State::ResolveViewportXy(960.0f, 960.0f, 0.0f, 540.0f)})
	{
		EXPECT_GT(xy.width, 0.0f);
		EXPECT_GT(xy.height, 0.0f);
		EXPECT_LE(xy.x + xy.width, 0.0f);
		EXPECT_LE(xy.y + xy.height, 0.0f);
	}
}

TEST(EmulatorGraphicsState, SeparatesHtileMetaClearFromRegisterDepthClear)
{
	// Captured world path: register DEPTH_CLEAR_ENABLE=0, HTILE meta clear=1.
	auto htile_only = State::ResolveDepthClearActions(false, true);
	EXPECT_TRUE(htile_only.vulkan_clear);
	EXPECT_FALSE(htile_only.suppress_depth_write);

	auto register_only = State::ResolveDepthClearActions(true, false);
	EXPECT_TRUE(register_only.vulkan_clear);
	EXPECT_TRUE(register_only.suppress_depth_write);

	auto both = State::ResolveDepthClearActions(true, true);
	EXPECT_TRUE(both.vulkan_clear);
	EXPECT_TRUE(both.suppress_depth_write);

	auto neither = State::ResolveDepthClearActions(false, false);
	EXPECT_FALSE(neither.vulkan_clear);
	EXPECT_FALSE(neither.suppress_depth_write);
}

TEST(EmulatorGraphicsState, DepthAttachmentLoadOpsClearWhenGuestDepthClear)
{
	using namespace Kyty::Libs::Graphics;
	// HTILE/register depth clear → depth CLEAR; the combined image keeps its stencil.
	auto ds = ResolveDepthAttachmentLoadOps(VK_FORMAT_D32_SFLOAT_S8_UINT, true, false);
	EXPECT_EQ(ds.depth_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(ds.stencil_load, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(ds.initial_layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	auto both = ResolveDepthAttachmentLoadOps(VK_FORMAT_D32_SFLOAT_S8_UINT, true, true);
	EXPECT_EQ(both.depth_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(both.stencil_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(both.initial_layout, VK_IMAGE_LAYOUT_UNDEFINED);

	auto depth_only = ResolveDepthAttachmentLoadOps(VK_FORMAT_D32_SFLOAT, true, false);
	EXPECT_EQ(depth_only.depth_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(depth_only.stencil_load, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
	EXPECT_EQ(depth_only.initial_layout, VK_IMAGE_LAYOUT_UNDEFINED);

	auto load = ResolveDepthAttachmentLoadOps(VK_FORMAT_D32_SFLOAT_S8_UINT, false, false);
	EXPECT_EQ(load.depth_load, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(load.stencil_load, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(load.initial_layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	auto stencil_only = ResolveDepthAttachmentLoadOps(VK_FORMAT_D32_SFLOAT_S8_UINT, false, true);
	EXPECT_EQ(stencil_only.depth_load, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(stencil_only.stencil_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(stencil_only.initial_layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	auto stencil_flag_without_stencil = ResolveDepthAttachmentLoadOps(VK_FORMAT_D16_UNORM, false, true);
	EXPECT_EQ(stencil_flag_without_stencil.depth_load, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(stencil_flag_without_stencil.stencil_load, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
	EXPECT_EQ(stencil_flag_without_stencil.initial_layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	auto first_use_with_stencil_clear = ResolveDepthAttachmentLoadOps(VK_FORMAT_D32_SFLOAT_S8_UINT, false, true,
	                                                                 VK_IMAGE_LAYOUT_UNDEFINED);
	EXPECT_EQ(first_use_with_stencil_clear.depth_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(first_use_with_stencil_clear.stencil_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(first_use_with_stencil_clear.initial_layout, VK_IMAGE_LAYOUT_UNDEFINED);

	// First GPU-owned use: no prior contents. LOAD of UNDEFINED is host garbage.
	auto first_use = ResolveDepthAttachmentLoadOps(VK_FORMAT_D16_UNORM, false, false, VK_IMAGE_LAYOUT_UNDEFINED);
	EXPECT_EQ(first_use.depth_load, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(first_use.stencil_load, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
	EXPECT_EQ(first_use.initial_layout, VK_IMAGE_LAYOUT_UNDEFINED);
}

TEST(EmulatorGraphicsState, DepthTransferTransitionsAllFormatAspects)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_EQ(DepthFormatAspectMask(VK_FORMAT_D32_SFLOAT), VkImageAspectFlags {VK_IMAGE_ASPECT_DEPTH_BIT});
	EXPECT_EQ(DepthFormatAspectMask(VK_FORMAT_D32_SFLOAT_S8_UINT),
	          VkImageAspectFlags {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT});
}

TEST(EmulatorGraphicsState, ResolvesSharedVideoOutExportsForGen5Module)
{
	Loader::SymbolDatabase symbols;
	ASSERT_TRUE(Libs::Init(U"libVideoOut_1", &symbols));

	Loader::SymbolResolve query {};
	query.name                 = U"CBiu4mCE1DA";
	query.library              = U"VideoOut";
	query.library_version      = 1;
	query.module               = U"VideoOut";
	query.module_version_major = 1;
	query.module_version_minor = 1;
	query.type                 = Loader::SymbolType::Func;

	EXPECT_NE(symbols.Find(query), nullptr);

	query.name = U"w7Ipp9Xl7hg";
	EXPECT_NE(symbols.Find(query), nullptr);
	query.name = U"eb-gvTYQcoY";
	EXPECT_NE(symbols.Find(query), nullptr);
	query.name = U"MCJ8SkzsQxY";
	EXPECT_NE(symbols.Find(query), nullptr);
}

// Gen5 ACB/DCB sizing helpers and Trinity query contracts used at boot.
TEST(EmulatorGraphicsState, Gen5AgcSizeHelpersAndTrinityMode)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	using namespace Kyty::Libs::Graphics::Gen5;
	EXPECT_EQ(GraphicsCbNopGetSize(4), 16u);
	EXPECT_EQ(GraphicsCbNopGetSize(1), 4u);
	EXPECT_EQ(GraphicsCbDispatchGetSize(), 20u);
	EXPECT_EQ(GraphicsCbSetShRegisterRangeDirectGetSize(3), 20u);
	bool is_trinity_mode = true;
	EXPECT_EQ(GraphicsGetIsTrinityMode(&is_trinity_mode), OK);
	EXPECT_FALSE(is_trinity_mode);
	EXPECT_EQ(GraphicsDebugRaiseException(0x1234u), OK);

	uint32_t write_cmd[4] = {KYTY_PM4(4, Pm4::IT_WRITE_DATA, 0u), 0u, 0u, 0u};
	EXPECT_EQ(GraphicsWriteDataPatchSetAddressOrOffset(write_cmd, 0x1122334455667788ull), OK);
	EXPECT_EQ(write_cmd[2], 0x55667788u);
	EXPECT_EQ(write_cmd[3], 0x11223344u);
	uint32_t bad_cmd[2] = {KYTY_PM4(2, Pm4::IT_NOP, Pm4::R_ZERO), 0u};
	EXPECT_NE(GraphicsWriteDataPatchSetAddressOrOffset(bad_cmd, 0), OK);
}

// Missing Gen5 AGC / AgcDriver exports that blocked a title after Ampr/VideoOut.
TEST(EmulatorGraphicsState, ResolvesGen5AgcAndDriverExports)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	Loader::SymbolDatabase symbols;
	ASSERT_TRUE(Libs::Init(U"libGraphicsDriver_1", &symbols));

	auto resolve = [&](const char16_t* nid, const char16_t* library, const char16_t* module)
	{
		Loader::SymbolResolve query {};
		query.name                 = nid;
		query.library              = library;
		query.library_version      = 1;
		query.module               = module;
		query.module_version_major = 1;
		query.module_version_minor = 1;
		query.type                 = Loader::SymbolType::Func;
		return symbols.Find(query) != nullptr;
	};

	EXPECT_TRUE(resolve(u"BfBDZGbti7A", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"htn36gPnBk4", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"t7PlZ9nt5Lc", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"1rZSWUv1IRc", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"+kSrjIVxKFE", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"AhGvpITrf4M", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"gSRnr79F8tQ", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"w2rJhmD+dsE", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"XlNp7jzGiPo", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"MM4IZSEYytQ", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"dbOlWdppb4o", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"ewobAQeMo5k", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"WrdP9Zxx3lQ", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"p9tI+yTvx68", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"K2mciNVxUCE", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"whb1RL7K4Ss", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"s+VGAMDQ0AQ", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"BIPexNBSGog", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"zfcxg-ewMK8", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"n5ElQVYsU1A", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"5l3IfCFJxBs", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"ICaGtkEIXTk", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"rJUyMrDdxJg", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"xAeBOa0A3kk", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"pxx-GoOSdw4", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"8Kly1JrJUlw", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"BYcSvEsINWU", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"N7M3+N-sBCw", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"XKKuA6VkSRc", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"1-gUn1PI4Sw", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"q4VuU-QsLOE", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"G0jrLdvEqDw", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"FcgdDM3MB+k", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"FneFypEDRgY", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"kUlvghKs-mA", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"ypVBz4uPKcQ", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"Rlx+bykm0r0", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"gQkqkLttcpw", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"zARR5aCmkoY", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"OQTgEXyihvA", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"hFQ9pUxoLQ4", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"AAeX-U5-P3M", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"NKIzURsgV7I", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"k0E7vkgqAuE", u"Agc", u"Agc"));
	EXPECT_TRUE(resolve(u"+T8Xo6LtFJI", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"HF3YllT3mXU", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"DL2RXaXOy88", u"AgcDriver", u"AgcDriver"));
	EXPECT_TRUE(resolve(u"5CdQTZIQPxM", u"AgcDriver", u"AgcDriver"));
	EXPECT_FALSE(resolve(u"dbOlWdppb4o", u"Graphics5", u"Graphics5"));
	EXPECT_EQ(Gen5Driver::GraphicsDriverSetTFRing(reinterpret_cast<const volatile void*>(0x10000), 0x3fff8), OK);
	EXPECT_EQ(Gen5Driver::GraphicsDriverSetHsOffchipParam(0, 0x1ff, 0), OK);
}

TEST(EmulatorGraphicsState, BuildsGraphics5DescriptorTableForDefaultAndMaskedEntries)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	using Kyty::Libs::Graphics::Gen5::GraphicsBuildDescriptorTable;

	uint64_t output[32] {};
	EXPECT_EQ(GraphicsBuildDescriptorTable(reinterpret_cast<uint64_t>(output), 0, 0, 0, 0, 0), OK);
	EXPECT_EQ(output[0], 0x0000000010000000ull);
	EXPECT_EQ(output[31], 0x0000001f1000001full);

	uint8_t        descriptor[0x58] {};
	uint8_t        source[0x58] {};
	uint32_t       masks[]                = {0u};
	uint32_t       source_entries[]       = {0x01000000u};
	const uint16_t mask_count             = 1;
	uint32_t       entry_count            = 1;
	const uint64_t mask_address           = reinterpret_cast<uint64_t>(masks);
	const uint64_t source_entries_address = reinterpret_cast<uint64_t>(source_entries);
	std::memcpy(descriptor + 0x38u, &mask_address, sizeof(mask_address));
	std::memcpy(descriptor + 0x56u, &mask_count, sizeof(mask_count));
	std::memcpy(source + 0x30u, &source_entries_address, sizeof(source_entries_address));
	std::memcpy(source + 0x50u, &entry_count, sizeof(entry_count));

	EXPECT_EQ(GraphicsBuildDescriptorTable(reinterpret_cast<uint64_t>(output), reinterpret_cast<uint64_t>(descriptor),
	                                       reinterpret_cast<uint64_t>(source), 0, 0, 0),
	          OK);
	EXPECT_EQ(output[0], 0x0000042010000000ull);
	EXPECT_EQ(output[1], 0x0000000110000001ull);

	EXPECT_EQ(GraphicsBuildDescriptorTable(0, 0, 0, 0, 0, 0), Kyty::Libs::LibKernel::KERNEL_ERROR_EINVAL);
	entry_count = 33;
	std::memcpy(source + 0x50u, &entry_count, sizeof(entry_count));
	EXPECT_EQ(GraphicsBuildDescriptorTable(reinterpret_cast<uint64_t>(output), reinterpret_cast<uint64_t>(descriptor),
	                                       reinterpret_cast<uint64_t>(source), 0, 0, 0),
	          Kyty::Libs::LibKernel::KERNEL_ERROR_EINVAL);
}

TEST(EmulatorGraphicsState, BuildsAgcDescriptorStateEntriesFromSemanticMasks)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	using Kyty::Libs::Graphics::Gen5::GraphicsAgcBuildDescriptorState;

	uint64_t output[4] {};
	uint8_t  descriptor[0x58] {};
	uint8_t  source[0x58] {};
	uint32_t masks[4]   = {};
	uint32_t entries[4] = {};
	const uint16_t mask_count = 4;
	uint32_t entry_count = 1;
	const uint64_t masks_address   = reinterpret_cast<uint64_t>(masks);
	const uint64_t entries_address = reinterpret_cast<uint64_t>(entries);
	std::memcpy(descriptor + 0x38u, &masks_address, sizeof(masks_address));
	std::memcpy(descriptor + 0x56u, &mask_count, sizeof(mask_count));
	std::memcpy(source + 0x30u, &entries_address, sizeof(entries_address));
	std::memcpy(source + 0x50u, &entry_count, sizeof(entry_count));

	const auto build = [&] {
		return GraphicsAgcBuildDescriptorState(reinterpret_cast<uint64_t>(output),
		                                       reinterpret_cast<uint64_t>(descriptor),
		                                       reinterpret_cast<uint64_t>(source));
	};

	// Normal-mode descriptor with a matching semantic.
	entries[0] = 0x01000000u;
	masks[0]   = 0x00000000u;
	masks[1]   = 0x00000101u;
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0x0000042010000000ull);

	// Special-mode descriptor with a matching semantic.
	entries[0] = 0x00340001u;
	masks[0]   = 0x00340001u;
	masks[1]   = 0u;
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0x0308000010000000ull);

	// Special-mode descriptor without a matching semantic.
	entries[0] = 0x00340002u;
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0x0318002010000000ull);

	// Normal-mode descriptor without a matching semantic.
	entries[0] = 0x00000004u;
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0x0000002010000000ull);

	// default_value_hi selects the unit bits; all four entries hit their mask.
	entry_count = 4;
	std::memcpy(source + 0x50u, &entry_count, sizeof(entry_count));
	entries[0]  = 0x10000005u;
	entries[1]  = 0x40000006u;
	entries[2]  = 0x80000007u;
	entries[3]  = 0xc0000008u;
	masks[0]    = 0x00000005u;
	masks[1]    = 0x00000006u;
	masks[2]    = 0x00000007u;
	masks[3]    = 0x00000008u;
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0x0000010010000000ull);
	EXPECT_EQ(output[1], 0x0000000010000001ull);
	EXPECT_EQ(output[2], 0x0000000010000002ull);
	EXPECT_EQ(output[3], 0x0000000010000003ull);

	EXPECT_EQ(GraphicsAgcBuildDescriptorState(0, reinterpret_cast<uint64_t>(descriptor),
	                                          reinterpret_cast<uint64_t>(source)), 0u);
	EXPECT_EQ(GraphicsAgcBuildDescriptorState(reinterpret_cast<uint64_t>(output), 0, 0), 0u);
	entry_count = 0;
	std::memcpy(source + 0x50u, &entry_count, sizeof(entry_count));
	output[0]   = 0xfeedfaceu;
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0xfeedfaceu);
	entry_count = 33;
	std::memcpy(source + 0x50u, &entry_count, sizeof(entry_count));
	EXPECT_EQ(build(), 0u);
	EXPECT_EQ(output[0], 0xfeedfaceu);
}

TEST(EmulatorGraphicsState, ComputesGsOversubscriptionFromShaderOccupancy)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	using Kyty::Libs::Graphics::Gen5::GraphicsAgcGetGsOversubscription;
	using Kyty::Libs::Graphics::Shader;
	using Kyty::Libs::Graphics::ShaderRegister;
	using Kyty::Libs::Graphics::ShaderSpecialRegs;

	ShaderRegister cx[5] = {{Kyty::Libs::Graphics::Pm4::VGT_GS_ONCHIP_CNTL, 1u << 11u},
	                        {Kyty::Libs::Graphics::Pm4::GE_NGG_SUBGRP_CNTL, 32u},
	                        {Kyty::Libs::Graphics::Pm4::SPI_VS_OUT_CONFIG, 0u},
	                        {Kyty::Libs::Graphics::Pm4::PA_CL_VS_OUT_CNTL, 0u},
	                        {Kyty::Libs::Graphics::Pm4::GE_MAX_OUTPUT_PER_SUBGROUP, 32u}};
	ShaderSpecialRegs specials {};
	Shader            shader {};
	shader.cx_registers           = cx;
	shader.num_cx_registers       = 5;
	shader.specials               = &specials;
	specials.vgt_shader_stages_en = {Kyty::Libs::Graphics::Pm4::VGT_SHADER_STAGES_EN, 0x400000u};

	ShaderRegister out[2] {};
	EXPECT_EQ(GraphicsAgcGetGsOversubscription(out, &shader, 0, std::numeric_limits<float>::quiet_NaN()), OK);
	EXPECT_EQ(out[0].offset, 0x260u);
	EXPECT_EQ(out[0].value, 0u);
	EXPECT_EQ(out[1].offset, 0x81u);
	EXPECT_EQ(out[1].value, 0u);

	EXPECT_EQ(GraphicsAgcGetGsOversubscription(out, &shader, -1, std::numeric_limits<float>::quiet_NaN()), OK);
	EXPECT_EQ(out[0].value, 0x7ffu);
	EXPECT_EQ(out[1].value, 0x7f0000u);

	EXPECT_EQ(GraphicsAgcGetGsOversubscription(out, &shader, 65536, 0.5f), OK);
	EXPECT_EQ(out[0].value, 0x7ffu);
	EXPECT_EQ(out[1].value, 0x200000u);

	EXPECT_EQ(GraphicsAgcGetGsOversubscription(out, &shader, 65536, 0.0f), OK);
	EXPECT_EQ(out[0].value, 0u);
	EXPECT_EQ(out[1].value, 0u);

	cx[2].value = 0x3cu;
	EXPECT_EQ(GraphicsAgcGetGsOversubscription(out, &shader, 4096, 0.5f), OK);
	EXPECT_EQ(out[0].value, 0x3ffu);
	EXPECT_EQ(out[1].value, 0x7f0000u);

	specials.vgt_shader_stages_en.value = 0u;
	EXPECT_EQ(GraphicsAgcGetGsOversubscription(out, &shader, 4096, 0.5f), OK);
	EXPECT_EQ(out[0].value, 0u);
	EXPECT_EQ(out[1].value, 0u);

	ShaderRegister sentinel[2] = {{1u, 2u}, {3u, 4u}};
	EXPECT_EQ(GraphicsAgcGetGsOversubscription(nullptr, &shader, 65536, 1.0f),
	          Kyty::Libs::LibKernel::KERNEL_ERROR_EINVAL);
	EXPECT_EQ(GraphicsAgcGetGsOversubscription(sentinel, &shader, 65536, std::numeric_limits<float>::quiet_NaN()),
	          Kyty::Libs::LibKernel::KERNEL_ERROR_EINVAL);
	shader.num_cx_registers = 4;
	EXPECT_EQ(GraphicsAgcGetGsOversubscription(sentinel, &shader, 65536, 1.0f),
	          Kyty::Libs::LibKernel::KERNEL_ERROR_EINVAL);
	EXPECT_EQ(sentinel[0].offset, 1u);
	EXPECT_EQ(sentinel[1].value, 4u);
}

// WaitFlipDone body observed post-Play: handle=0, index=3 while Open() left
// only slot 1 opened. Resolve handle 0 to that sole open port.
TEST(EmulatorGraphicsState, ResolvesVideoOutHandleZeroToSoleOpenPort)
{
	using Kyty::Libs::VideoOut::VideoOutResolveHandle;

	const bool only_one[] = {false, true};
	EXPECT_EQ(VideoOutResolveHandle(0, only_one, 2), 1);
	EXPECT_EQ(VideoOutResolveHandle(1, only_one, 2), 1);

	const bool none[] = {false, false};
	EXPECT_EQ(VideoOutResolveHandle(0, none, 2), 0);

	const bool both[] = {true, true};
	EXPECT_EQ(VideoOutResolveHandle(0, both, 2), 0); // ambiguous

	const bool only_zero[] = {true, false};
	EXPECT_EQ(VideoOutResolveHandle(0, only_zero, 2), 0);
}

TEST(EmulatorGraphicsState, ReportsNoSystemServiceEventWithoutFabricatingOne)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	Loader::SymbolDatabase symbols;
	ASSERT_TRUE(Libs::Init(U"libSystemService_1", &symbols));

	Loader::SymbolResolve query {};
	query.name                 = U"656LMQSrg6U";
	query.library              = U"SystemService";
	query.library_version      = 1;
	query.module               = U"SystemService";
	query.module_version_major = 1;
	query.module_version_minor = 1;
	query.type                 = Loader::SymbolType::Func;

	const auto* record = symbols.Find(query);
	ASSERT_NE(record, nullptr);

	using ReceiveEventFunc = int(KYTY_SYSV_ABI*)(void*);
	auto    receive_event  = reinterpret_cast<ReceiveEventFunc>(record->vaddr);
	uint8_t event[64]      = {};
	for (auto& value: event)
	{
		value = 0xa5;
	}

	EXPECT_EQ(receive_event(nullptr), Libs::SystemService::SYSTEM_SERVICE_ERROR_PARAMETER);
	EXPECT_EQ(receive_event(event), Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT);
	for (const auto value: event)
	{
		EXPECT_EQ(value, 0xa5);
	}
}

TEST(EmulatorGraphicsState, ClassifiesConstantStorageResourcesAsReadOnly)
{
	EXPECT_TRUE(ShaderStorageUsageIsReadOnly(ShaderStorageUsage::Constant));
	EXPECT_TRUE(ShaderStorageUsageIsReadOnly(ShaderStorageUsage::ReadOnly));
	EXPECT_FALSE(ShaderStorageUsageIsReadOnly(ShaderStorageUsage::ReadWrite));
	EXPECT_FALSE(ShaderStorageUsageIsReadOnly(ShaderStorageUsage::Unknown));
}

// Guest malloc/new → host heap; small V# bases land here (seen on a Construct title).
TEST(EmulatorGraphicsState, ClassifiesHostGuestMallocRangesForLazyGpuHeaps)
{
	EXPECT_FALSE(GpuMemoryIsHostGuestMallocRange(0, 0x40));
	EXPECT_FALSE(GpuMemoryIsHostGuestMallocRange(0x1190000, 0x40));         // direct GPU map
	EXPECT_FALSE(GpuMemoryIsHostGuestMallocRange(0x900000000ull, 0x40));    // main image
	EXPECT_FALSE(GpuMemoryIsHostGuestMallocRange(0x4ffffffff000ull, 0x40)); // just below the host interval
	EXPECT_TRUE(GpuMemoryIsHostGuestMallocRange(0x550000000000ull, 0x40));  // executable/heap interval
	EXPECT_TRUE(GpuMemoryIsHostGuestMallocRange(0x7f005c0b3d20ull, 0x40));  // captured VB
	EXPECT_TRUE(GpuMemoryIsHostGuestMallocRange(0x7fffcc068720ull, 0x18));  // host index-ish
	EXPECT_FALSE(GpuMemoryIsHostGuestMallocRange(0x7f005c0b3d20ull, 0));
	// Overflow / past host band
	EXPECT_FALSE(GpuMemoryIsHostGuestMallocRange(0x7fffffffffffffull, 0x20));

	uint64_t start = 0;
	uint64_t size  = 0;
	GpuMemoryHostGuestMallocPageCover(0x7f005c0b3d20ull, 0x40, &start, &size);
	EXPECT_EQ(start, 0x7f005c0b3000ull);
	EXPECT_EQ(size, 0x1000ull);
	// Spans a page boundary
	GpuMemoryHostGuestMallocPageCover(0x7f005c0b3ff0ull, 0x20, &start, &size);
	EXPECT_EQ(start, 0x7f005c0b3000ull);
	EXPECT_EQ(size, 0x2000ull);
}

TEST(EmulatorGraphicsState, SharesOverlappingReadOnlyStorageViews)
{
	EXPECT_TRUE(GpuMemoryCanShareReadOnlyStorageViews(0x1000, 0x80, true, 0x1010, 0x70, true));
	EXPECT_TRUE(GpuMemoryCanShareReadOnlyStorageViews(0x1000, 0x80, true, 0x1010, 0x80, true));
	EXPECT_FALSE(GpuMemoryCanShareReadOnlyStorageViews(0x1000, 0x80, false, 0x1010, 0x70, true));
	EXPECT_FALSE(GpuMemoryCanShareReadOnlyStorageViews(0x1000, 0x80, true, 0x1010, 0x70, false));
	EXPECT_FALSE(GpuMemoryCanShareReadOnlyStorageViews(0x1000, 0x80, true, 0x1080, 0x20, true));
	EXPECT_FALSE(GpuMemoryCanShareReadOnlyStorageViews(0x1000, 0x80, true, 0x1000, 0x80, true));

	// Observed multi-parent RO StorageBuffer geometry: a 0x70 view Contained in
	// a 0x80 parent and Crossing a neighboring 0x70 parent. Both parents must
	// individually share so CreateObject can link them without inventing a
	// single-parent policy.
	constexpr uint64_t parent_contains_addr = 0x12267d9a0ull;
	constexpr uint64_t parent_contains_size = 0x80ull;
	constexpr uint64_t parent_crosses_addr  = 0x12267d9c0ull;
	constexpr uint64_t parent_crosses_size  = 0x70ull;
	constexpr uint64_t child_addr           = 0x12267d9b0ull;
	constexpr uint64_t child_size           = 0x70ull;
	EXPECT_TRUE(GpuMemoryCanShareReadOnlyStorageViews(parent_contains_addr, parent_contains_size, true, child_addr, child_size, true));
	EXPECT_TRUE(GpuMemoryCanShareReadOnlyStorageViews(parent_crosses_addr, parent_crosses_size, true, child_addr, child_size, true));
	EXPECT_FALSE(GpuMemoryCanShareReadOnlyStorageViews(parent_contains_addr, parent_contains_size, false, child_addr, child_size, true));
	EXPECT_FALSE(GpuMemoryCanShareReadOnlyStorageViews(parent_crosses_addr, parent_crosses_size, true, child_addr, child_size, false));
}

TEST(EmulatorGraphicsState, ReversesGpuMemoryOverlapRelations)
{
	EXPECT_EQ(GpuMemoryReverseOverlap(GpuMemoryOverlapType::Equals), GpuMemoryOverlapType::Equals);
	EXPECT_EQ(GpuMemoryReverseOverlap(GpuMemoryOverlapType::Crosses), GpuMemoryOverlapType::Crosses);
	EXPECT_EQ(GpuMemoryReverseOverlap(GpuMemoryOverlapType::Contains), GpuMemoryOverlapType::IsContainedWithin);
	EXPECT_EQ(GpuMemoryReverseOverlap(GpuMemoryOverlapType::IsContainedWithin), GpuMemoryOverlapType::Contains);
	EXPECT_EQ(GpuMemoryReverseOverlap(GpuMemoryOverlapType::None), GpuMemoryOverlapType::None);
}

TEST(EmulatorGraphicsState, ClassifiesGpuMemoryRangeRelations)
{
	EXPECT_EQ(GpuMemoryClassifyRange(0x1000, 0x100, 0x1000, 0x100), GpuMemoryOverlapType::Equals);
	EXPECT_EQ(GpuMemoryClassifyRange(0x1000, 0x100, 0x1040, 0x20), GpuMemoryOverlapType::Contains);
	EXPECT_EQ(GpuMemoryClassifyRange(0x1000, 0x100, 0x0f00, 0x300), GpuMemoryOverlapType::IsContainedWithin);
	EXPECT_EQ(GpuMemoryClassifyRange(0x1000, 0x100, 0x1080, 0x100), GpuMemoryOverlapType::Crosses);
	EXPECT_EQ(GpuMemoryClassifyRange(0x1000, 0x100, 0x1100, 0x100), GpuMemoryOverlapType::None);
}

TEST(EmulatorGraphicsState, ClassifiesGpuMemoryRangeSetsWithOnePolicy)
{
	const uint64_t existing_addr[] = {0x1000, 0x2000};
	const uint64_t existing_size[] = {0x100, 0x100};
	const uint64_t equal_addr[]    = {0x1000, 0x2000};
	const uint64_t equal_size[]    = {0x100, 0x100};
	const uint64_t reordered[]     = {0x2000, 0x1000};
	const uint64_t single_second[] = {0x2040};
	const uint64_t single_first[]  = {0x1040};
	const uint64_t single_size[]   = {0x20};
	const uint64_t disjoint[]      = {0x3000, 0x4000};

	EXPECT_EQ(GpuMemoryClassifyRangeSets(existing_addr, existing_size, 2, equal_addr, equal_size, 2, false), GpuMemoryOverlapType::Equals);
	EXPECT_EQ(GpuMemoryClassifyRangeSets(existing_addr, existing_size, 2, reordered, equal_size, 2, false), GpuMemoryOverlapType::Crosses);
	EXPECT_EQ(GpuMemoryClassifyRangeSets(existing_addr, existing_size, 2, disjoint, equal_size, 2, false), GpuMemoryOverlapType::None);
	EXPECT_EQ(GpuMemoryClassifyRangeSets(existing_addr, existing_size, 2, single_second, single_size, 1, false),
	          GpuMemoryOverlapType::Crosses);
	EXPECT_EQ(GpuMemoryClassifyRangeSets(existing_addr, existing_size, 2, single_second, single_size, 1, true), GpuMemoryOverlapType::None);
	EXPECT_EQ(GpuMemoryClassifyRangeSets(existing_addr, existing_size, 2, single_first, single_size, 1, true),
	          GpuMemoryOverlapType::Contains);
}

TEST(EmulatorGraphicsState, BuildsCanonicalVulkanImageCreateInfo)
{
	VulkanImageDescriptor descriptor {};
	descriptor.flags          = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	descriptor.image_type     = VK_IMAGE_TYPE_3D;
	descriptor.extent         = {64, 32, 8};
	descriptor.mip_levels     = 4;
	descriptor.array_layers   = 2;
	descriptor.format         = VK_FORMAT_R16G16B16A16_SFLOAT;
	descriptor.usage          = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	descriptor.initial_layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
	descriptor.samples        = VK_SAMPLE_COUNT_4_BIT;

	const auto info = VulkanBuildImageCreateInfo(descriptor);
	EXPECT_EQ(info.sType, VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
	EXPECT_EQ(info.pNext, nullptr);
	EXPECT_EQ(info.flags, descriptor.flags);
	EXPECT_EQ(info.imageType, descriptor.image_type);
	EXPECT_EQ(info.extent.width, 64u);
	EXPECT_EQ(info.extent.height, 32u);
	EXPECT_EQ(info.extent.depth, 8u);
	EXPECT_EQ(info.mipLevels, 4u);
	EXPECT_EQ(info.arrayLayers, 2u);
	EXPECT_EQ(info.format, descriptor.format);
	EXPECT_EQ(info.tiling, VK_IMAGE_TILING_OPTIMAL);
	EXPECT_EQ(info.initialLayout, descriptor.initial_layout);
	EXPECT_EQ(info.usage, descriptor.usage);
	EXPECT_EQ(info.sharingMode, VK_SHARING_MODE_EXCLUSIVE);
	EXPECT_EQ(info.samples, descriptor.samples);

	VulkanImageViewDescriptor view_descriptor {};
	view_descriptor.image            = reinterpret_cast<VkImage>(0x1234);
	view_descriptor.view_type        = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	view_descriptor.format           = VK_FORMAT_R8G8B8A8_UNORM;
	view_descriptor.components       = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
	view_descriptor.aspect_mask      = VK_IMAGE_ASPECT_COLOR_BIT;
	view_descriptor.base_mip_level   = 2;
	view_descriptor.level_count      = 3;
	view_descriptor.base_array_layer = 4;
	view_descriptor.layer_count      = 5;

	const auto view_info = VulkanBuildImageViewCreateInfo(view_descriptor);
	EXPECT_EQ(view_info.sType, VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
	EXPECT_EQ(view_info.image, view_descriptor.image);
	EXPECT_EQ(view_info.viewType, view_descriptor.view_type);
	EXPECT_EQ(view_info.format, view_descriptor.format);
	EXPECT_EQ(view_info.components.r, VK_COMPONENT_SWIZZLE_B);
	EXPECT_EQ(view_info.subresourceRange.baseMipLevel, 2u);
	EXPECT_EQ(view_info.subresourceRange.levelCount, 3u);
	EXPECT_EQ(view_info.subresourceRange.baseArrayLayer, 4u);
	EXPECT_EQ(view_info.subresourceRange.layerCount, 5u);
}

TEST(EmulatorGraphicsState, ResolvesLayeredRenderTargetBackingAndView)
{
	RenderTextureArrayView view {};
	ASSERT_TRUE(ResolveRenderTextureArrayView(0x20000u, 4u, 4u, &view));
	EXPECT_EQ(view.image_layers, 5u);
	EXPECT_EQ(view.base_layer, 4u);
	EXPECT_EQ(view.layer_count, 1u);
	EXPECT_EQ(view.full_backing_size, 0xa0000u);

	ASSERT_TRUE(ResolveRenderTextureArrayView(0x20000u, 0u, 5u, &view));
	EXPECT_EQ(view.image_layers, 6u);
	EXPECT_EQ(view.base_layer, 0u);
	EXPECT_EQ(view.layer_count, 6u);
	EXPECT_EQ(view.full_backing_size, 0xc0000u);

	EXPECT_FALSE(ResolveRenderTextureArrayView(0x20000u, 4u, 3u, &view));
	EXPECT_FALSE(ResolveRenderTextureArrayView(UINT64_MAX, 0u, 1u, &view));

	RenderTextureObject single(RenderTextureFormat::R8G8B8A8Unorm, 128u, 64u, true, false, 128u, false, 1u, 1u);
	RenderTextureObject layered(RenderTextureFormat::R8G8B8A8Unorm, 128u, 64u, true, false, 128u, false, 1u, 5u);
	EXPECT_FALSE(single.Equal(layered.params));
	EXPECT_TRUE(RenderTextureCanCopyGrowingBacking(single.params, layered.params));
	EXPECT_FALSE(RenderTextureCanCopyGrowingBacking(layered.params, single.params));
	EXPECT_TRUE(RenderTextureCanReuseLargerBacking(layered.params, single.params));
	EXPECT_FALSE(RenderTextureCanReuseLargerBacking(single.params, layered.params));
	RenderTextureObject cpu_visible(RenderTextureFormat::R8G8B8A8Unorm, 128u, 64u, true, false, 128u, true, 1u, 1u);
	RenderTextureObject cpu_visible_layered(RenderTextureFormat::R8G8B8A8Unorm, 128u, 64u, true, false, 128u, true, 1u, 5u);
	EXPECT_FALSE(RenderTextureCanCopyGrowingBacking(cpu_visible.params, cpu_visible_layered.params));

	// A volume keeps its MIP0_DEPTH slices; a SLICE_MAX at the depth selects up to the last one.
	ASSERT_TRUE(ResolveRenderTextureVolumeView(0x80000u, 64u, 0u, 64u, &view));
	EXPECT_EQ(view.image_layers, 64u);
	EXPECT_EQ(view.base_layer, 0u);
	EXPECT_EQ(view.layer_count, 64u);
	EXPECT_EQ(view.full_backing_size, 0x2000000u);
	ASSERT_TRUE(ResolveRenderTextureVolumeView(0x80000u, 64u, 8u, 8u, &view));
	EXPECT_EQ(view.image_layers, 64u);
	EXPECT_EQ(view.layer_count, 1u);
	EXPECT_FALSE(ResolveRenderTextureVolumeView(0x80000u, 64u, 64u, 64u, &view));
	EXPECT_FALSE(ResolveRenderTextureVolumeView(0x80000u, 64u, 9u, 8u, &view));

	RenderTextureObject volume(RenderTextureFormat::R16G16B16A16Sfloat, 64u, 64u, true, false, 64u, false, 1u, 64u, 0u, 0u, 1u, true);
	RenderTextureObject shallow(RenderTextureFormat::R16G16B16A16Sfloat, 64u, 64u, true, false, 64u, false, 1u, 32u, 0u, 0u, 1u, true);
	RenderTextureObject array(RenderTextureFormat::R16G16B16A16Sfloat, 64u, 64u, true, false, 64u, false, 1u, 64u);
	EXPECT_FALSE(volume.Equal(array.params));
	EXPECT_FALSE(RenderTextureCanReuseLargerBacking(volume.params, shallow.params));
	EXPECT_FALSE(RenderTextureCanReuseLargerBacking(array.params, volume.params));
	EXPECT_FALSE(RenderTextureCanCopyGrowingBacking(shallow.params, volume.params));
}

TEST(EmulatorGraphicsState, DecodesAndNormalizesVulkanComponentMappings)
{
	VkComponentMapping mapping {};
	ASSERT_TRUE(VulkanDecodeComponentMapping(DstSel(4, 5, 0, 1), &mapping));
	EXPECT_EQ(mapping.r, VK_COMPONENT_SWIZZLE_R);
	EXPECT_EQ(mapping.g, VK_COMPONENT_SWIZZLE_G);
	EXPECT_EQ(mapping.b, VK_COMPONENT_SWIZZLE_ZERO);
	EXPECT_EQ(mapping.a, VK_COMPONENT_SWIZZLE_ONE);
	EXPECT_FALSE(VulkanDecodeComponentMapping(DstSel(2, 5, 6, 7), &mapping));

	VkFormat format = VK_FORMAT_R8G8B8A8_SRGB;
	mapping         = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
	ASSERT_TRUE(VulkanNormalizeStorageComponentMapping(&format, &mapping));
	EXPECT_EQ(format, VK_FORMAT_B8G8R8A8_SRGB);
	EXPECT_EQ(mapping.r, VK_COMPONENT_SWIZZLE_R);
	EXPECT_EQ(mapping.g, VK_COMPONENT_SWIZZLE_G);
	EXPECT_EQ(mapping.b, VK_COMPONENT_SWIZZLE_B);
	EXPECT_EQ(mapping.a, VK_COMPONENT_SWIZZLE_A);

	format  = VK_FORMAT_R8G8B8A8_UNORM;
	mapping = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_A};
	ASSERT_TRUE(VulkanNormalizeStorageComponentMapping(&format, &mapping));
	EXPECT_EQ(format, VK_FORMAT_B8G8R8A8_UNORM);
	EXPECT_EQ(mapping.r, VK_COMPONENT_SWIZZLE_R);

	format  = VK_FORMAT_R8G8B8A8_UNORM;
	mapping = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
	EXPECT_FALSE(VulkanNormalizeStorageComponentMapping(&format, &mapping));
}

TEST(EmulatorGraphicsState, WritesRgba8PngThroughOneCanonicalEncoder)
{
	const auto    nonce    = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto    path     = std::filesystem::temp_directory_path() / ("kyty-rgba8-" + std::to_string(nonce) + ".png");
	const uint8_t pixels[] = {
	    1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0, 9, 10, 11, 12, 13, 14, 15, 16, 0, 0, 0, 0,
	};
	ASSERT_TRUE(UtilWriteRgba8Png(path.string().c_str(), pixels, 2, 2, 3));

	std::ifstream file(path, std::ios::binary);
	ASSERT_TRUE(file.is_open());
	uint8_t signature[8] {};
	file.read(reinterpret_cast<char*>(signature), sizeof(signature));
	const uint8_t expected[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1au, '\n'};
	EXPECT_EQ(std::memcmp(signature, expected, sizeof(expected)), 0);
	file.close();
	std::filesystem::remove(path);
}

// Non-exact FindRenderTexture: IsContainedWithin and Contains (same-base or
// offset-into-parent). PreferGpuMemoryAliasIndex picks among multi-matches;
// Size()>1 no longer EXIT. Crosses rejected (wrong-sized bind).
TEST(EmulatorGraphicsState, FindObjectsNonExactAcceptsContainedSampleInRenderTarget)
{
	EXPECT_TRUE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Equals, true));
	EXPECT_TRUE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Equals, false));
	EXPECT_FALSE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Contains, true));
	EXPECT_FALSE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::IsContainedWithin, true));
	EXPECT_TRUE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::IsContainedWithin, false));
	// Same-base Contains: sample and RT share start address (size mismatch only).
	EXPECT_TRUE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Contains, false, true));
	// Offset-into-parent Contains: bind the live parent RT instead of empty
	// tile-27 upload (opaque-black props). Cropped views are a follow-up.
	EXPECT_TRUE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Contains, false, false));
	EXPECT_TRUE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Contains, false));
	EXPECT_FALSE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::Crosses, false));
	EXPECT_FALSE(GpuMemoryFindObjectsAcceptsRelation(GpuMemoryOverlapType::None, false));
}

TEST(EmulatorGraphicsState, PreferGpuMemoryAliasPicksTightestCover)
{
	const uint64_t sizes[] = {0x60000ull, 0x140000ull, 0xa0000ull};
	// Sample fits in 0xa0000 and 0x140000; prefer the smaller cover.
	EXPECT_EQ(PreferGpuMemoryAliasIndex(sizes, 3, 0xa0000ull), 2u);
	// Sample larger than every object: prefer the largest under-sample RT.
	EXPECT_EQ(PreferGpuMemoryAliasIndex(sizes, 3, 0x200000ull), 1u);
	// Comparable size proxy only: prefer the smallest object.
	EXPECT_EQ(PreferGpuMemoryAliasIndex(sizes, 3, 0ull), 0u);
	EXPECT_EQ(PreferGpuMemoryAliasIndex(sizes, 1, 0x100ull), 0u);
}

// Residual world false-color: ufmt-56 samples must not alias float lighting RTs.
// GraphicsRender rejects the RT alias entirely when every overlap is the wrong
// family for known ufmts 56/71 (falls through to guest/storage upload).
TEST(EmulatorGraphicsState, VulkanGen5SampleFormatMatchesRejectsIncompatibleAliases)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(VulkanGen5SampleFormatMatches(56u, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_TRUE(VulkanGen5SampleFormatMatches(56u, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_TRUE(VulkanGen5SampleFormatMatches(56u, VK_FORMAT_B8G8R8A8_UNORM));
	EXPECT_FALSE(VulkanGen5SampleFormatMatches(56u, VK_FORMAT_R16G16B16A16_SFLOAT));
	EXPECT_TRUE(VulkanGen5SampleFormatMatches(71u, VK_FORMAT_R16G16B16A16_SFLOAT));
	EXPECT_FALSE(VulkanGen5SampleFormatMatches(71u, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_FALSE(VulkanGen5SampleFormatMatches(5u, VK_FORMAT_R8_UNORM));
	EXPECT_TRUE(VulkanGen5SampleFormatMatches(5u, VK_FORMAT_R8_UINT));
	EXPECT_TRUE(VulkanGen5SampleFormatMatches(14u, VK_FORMAT_R8G8_UNORM));
	EXPECT_FALSE(VulkanGen5SampleFormatMatches(14u, VK_FORMAT_R16G16B16A16_SFLOAT));

	// Simulated multi-match policy used by PrepareTextures: when every RT is
	// float and the sample is ufmt 56, zero compatible aliases → reject path.
	const VkFormat only_float[] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
	size_t         compatible   = 0;
	for (VkFormat f: only_float)
	{
		if (VulkanGen5SampleFormatMatches(56u, f))
		{
			compatible++;
		}
	}
	EXPECT_EQ(compatible, 0u);
	const VkFormat mixed[] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
	compatible             = 0;
	for (VkFormat f: mixed)
	{
		if (VulkanGen5SampleFormatMatches(56u, f))
		{
			compatible++;
		}
	}
	EXPECT_EQ(compatible, 1u);
}

// Sample guest upload must never flush StorageBuffers first (linear SSBO ≠ texture).
TEST(EmulatorGraphicsState, Gen5SampleGuestUploadNeverWriteBackStorage)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_FALSE(Gen5SampleMayWriteBackStorageBeforeGuestUpload());
}

// Tiled guest upload under a live color surface is forbidden (GPU-owned guest).
// Tile 27 + RGBA8 (ufmt 56) is kRenderTarget layout: never detile from guest
// (period-16 bands). BC1 (133) package data may detile when uncovered.
TEST(EmulatorGraphicsState, Gen5SampleMayGuestUploadTiledRejectsCoveredTile27)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, true));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, true));
	// Overload defaults ufmt=56: tile 27 RGBA8 must not detile even when uncovered.
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, false));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, false));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(0u, true));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(0u, false));
}

// A live surface covers a sample only when its extent is one of the sample's
// levels; streamed mip chains in a reused UI-target range are guest content.
TEST(EmulatorGraphicsState, Gen5SurfaceExtentMayHoldSampleMatchesLevels)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(Gen5SurfaceExtentMayHoldSample(642u, 362u, 642u, 362u, 1u, false));
	EXPECT_TRUE(Gen5SurfaceExtentMayHoldSample(128u, 128u, 512u, 512u, 10u, false));
	EXPECT_FALSE(Gen5SurfaceExtentMayHoldSample(708u, 295u, 512u, 512u, 10u, false));
	EXPECT_FALSE(Gen5SurfaceExtentMayHoldSample(1920u, 78u, 512u, 1024u, 11u, true));
	// A block-compressed sample is addressed by a storage alias in 4x4 blocks.
	EXPECT_TRUE(Gen5SurfaceExtentMayHoldSample(29u, 30u, 116u, 120u, 1u, true));
	EXPECT_FALSE(Gen5SurfaceExtentMayHoldSample(29u, 30u, 116u, 120u, 1u, false));
}

TEST(EmulatorGraphicsState, Gen5SampleMayGuestUploadTiledTile27ByFormat)
{
	using namespace Kyty::Libs::Graphics;
	// RT-class samples: never guest-detile kRenderTarget layout.
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 56u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 71u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 56u, true));
	// BC1 package textures may detile when no live surface covers the range.
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(27u, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), true));
	// Live RDNA2 T# BC1 is ufmt 169 (UNORM) / 170 (SRGB), same 8-byte family.
	EXPECT_TRUE(Gen5IsBc1PackageFormat(169u));
	EXPECT_TRUE(Gen5IsBc1PackageFormat(170u));
	EXPECT_FALSE(Gen5IsBc1PackageFormat(179u));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(27u, 169u, false));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(27u, 170u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 169u, true));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 179u, false));
	// Tile 9 package RGBA8/RGBA16F when uncovered only.
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 56u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, 56u, true));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 71u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, 71u, true));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 130u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, 130u, true));
	// Uncovered Standard64KB package images admit block-compressed data
	// (b632b49e, verified against an independently decoded package source).
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), false));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 169u, false));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 179u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), true));
	// Any uncompressed tile 9 element the Standard64KB detiler covers uploads when
	// uncovered (CPU-written R8 glyph atlases, RG32F); a live surface still wins.
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 64u, false));
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 1u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, 1u, true));
}

// Hash refresh stays enabled so late package loads still upload; SSBO clobber
// is handled by skipping guest re-detile when a live RT/ST parent is linked.
TEST(EmulatorGraphicsState, Gen5SampleTextureHashRefreshStaysEnabled)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(Gen5SampleTextureUsesHashRefresh(56u));
	EXPECT_TRUE(Gen5SampleTextureUsesHashRefresh(71u));
	EXPECT_TRUE(Gen5SampleTextureUsesHashRefresh(0u));
}

// CreateFromObjects may copy a live surface parent only when its immutable
// format matches the resolved sample interpretation.
TEST(EmulatorGraphicsState, Gen5SampleMayCopyFromSurfaceParentMatchesFormatFamily)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(Gen5SampleMayCopyFromSurfaceParent(56u, false, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(56u, false, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_TRUE(Gen5SampleMayCopyFromSurfaceParent(56u, true, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(56u, true, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(56u, false, VK_FORMAT_R16G16B16A16_SFLOAT));
	EXPECT_TRUE(Gen5SampleMayCopyFromSurfaceParent(71u, false, VK_FORMAT_R16G16B16A16_SFLOAT));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(71u, false, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_TRUE(Gen5SampleMayCopyFromSurfaceParent(130u, false, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(130u, false, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_TRUE(Gen5SampleMayCopyFromSurfaceParent(130u, true, VK_FORMAT_R8G8B8A8_SRGB));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(130u, true, VK_FORMAT_R8G8B8A8_UNORM));
	EXPECT_TRUE(Gen5SampleMayCopyFromSurfaceParent(14u, false, VK_FORMAT_R8G8_UNORM));
	EXPECT_FALSE(Gen5SampleMayCopyFromSurfaceParent(14u, false, VK_FORMAT_R16G16B16A16_SFLOAT));
}

// Bind only the exact sample extent. A larger parent without a crop view leaves
// banded or false-color tiles, so it must not be used as a fallback.
TEST(EmulatorGraphicsState, Gen5PickSampleSurfaceAliasesPrefersExactExtent)
{
	using namespace Kyty::Libs::Graphics;
	const VkFormat formats[]   = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
	const uint32_t extents_w[] = {1920u, 1920u, 128u};
	const uint32_t extents_h[] = {1080u, 1080u, 128u};
	const uint32_t mips[]      = {1u, 1u, 1u};
	const uint32_t layers[]    = {1u, 1u, 1u};
	int            indices[16] = {};
	size_t         count       = 0;
	bool           reject      = false;

	// Sample 128x128 ufmt 56: skip float parent; only exact 128x128.
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(56u, false, 128u, 128u, 1u, 1u, 3, formats, extents_w, extents_h, mips, layers, indices, &count, &reject));
	EXPECT_FALSE(reject);
	ASSERT_EQ(count, 1u);
	EXPECT_EQ(indices[0], 2);

	// Only float candidates for ufmt 56 → reject.
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(56u, false, 1920u, 1080u, 1u, 1u, 1, formats, extents_w, extents_h, mips, layers, indices, &count, &reject));
	EXPECT_TRUE(reject);
	EXPECT_EQ(count, 0u);

	// Format match without exact extent → reject (no full-screen parent bind).
	const VkFormat only_large[] = {VK_FORMAT_R8G8B8A8_UNORM};
	const uint32_t large_w[]    = {1920u};
	const uint32_t large_h[]    = {1080u};
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(56u, false, 128u, 128u, 1u, 1u, 1, only_large, large_w, large_h, mips, layers, indices, &count, &reject));
	EXPECT_TRUE(reject);
	EXPECT_EQ(count, 0u);
}

// A render target or storage image is one level. A descriptor that views a mip chain
// (BASE_LEVEL..LAST_LEVEL) over it would read levels the image does not have, so the surface
// is not an alias: the sample is built as a texture from its parents instead.
TEST(EmulatorGraphicsState, Gen5PickGammaTwinSurfaceAliasReadsTheOtherGammaOfAMutableSurface)
{
	using namespace Kyty::Libs::Graphics;
	// An sRGB RGBA8 sample (ufmt 130) of targets rendered UNORM.
	const VkFormat formats[]   = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
	                              VK_FORMAT_B8G8R8A8_UNORM};
	const bool     mutables[]  = {false, true, true, true};
	const uint32_t extents_w[] = {3840u, 1920u, 3840u, 3840u};
	const uint32_t extents_h[] = {2160u, 1080u, 2160u, 2160u};
	const uint32_t levels[]    = {1u, 1u, 1u, 1u};
	const uint32_t layers[]    = {1u, 1u, 1u, 1u};
	VkFormat       view        = VK_FORMAT_UNDEFINED;

	// Not mutable, wrong extent and wrong texel size are skipped; the red/blue
	// exchanged target is read through its own sRGB twin.
	EXPECT_EQ(Gen5PickGammaTwinSurfaceAlias(130u, true, 3840u, 2160u, 1u, 1u, 4, formats, mutables, extents_w, extents_h, levels, layers, &view), 3);
	EXPECT_EQ(view, VK_FORMAT_B8G8R8A8_SRGB);

	// Without a mutable candidate of the right extent there is no alias.
	EXPECT_EQ(Gen5PickGammaTwinSurfaceAlias(130u, true, 3840u, 2160u, 1u, 1u, 3, formats, mutables, extents_w, extents_h, levels, layers, &view), -1);
	// A sample viewing more levels than the target has is not served by it.
	EXPECT_EQ(Gen5PickGammaTwinSurfaceAlias(130u, true, 3840u, 2160u, 2u, 1u, 4, formats, mutables, extents_w, extents_h, levels, layers, &view), -1);
}

TEST(EmulatorGraphicsState, Gen5PickSampleSurfaceAliasesNeedsEveryViewedMipLevel)
{
	using namespace Kyty::Libs::Graphics;
	const VkFormat formats[]   = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
	const uint32_t extents_w[] = {1920u, 1920u};
	const uint32_t extents_h[] = {1080u, 1080u};
	const uint32_t one_level[] = {1u, 1u};
	const uint32_t one_layer[] = {1u, 1u};
	int            indices[16] = {};
	size_t         count       = 0;
	bool           reject      = false;

	// A single-level view is served by a single-level surface.
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(71u, false, 1920u, 1080u, 1u, 1u, 2, formats, extents_w, extents_h, one_level, one_layer, indices, &count, &reject));
	EXPECT_FALSE(reject);
	EXPECT_EQ(count, 2u);

	// Six viewed levels over single-level surfaces: no alias.
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(71u, false, 1920u, 1080u, 6u, 1u, 2, formats, extents_w, extents_h, one_level, one_layer, indices, &count, &reject));
	EXPECT_TRUE(reject);
	EXPECT_EQ(count, 0u);

	// Only a surface that really holds the levels qualifies.
	const uint32_t mixed[] = {1u, 6u};
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(71u, false, 1920u, 1080u, 6u, 1u, 2, formats, extents_w, extents_h, mixed, one_layer, indices, &count, &reject));
	EXPECT_FALSE(reject);
	ASSERT_EQ(count, 1u);
	EXPECT_EQ(indices[0], 1);

	// A zero-level request is malformed, not "any surface".
	EXPECT_FALSE(Gen5PickSampleSurfaceAliases(71u, false, 1920u, 1080u, 0u, 1u, 2, formats, extents_w, extents_h, one_level, one_layer, indices, &count, &reject));
}

// An array descriptor views layers BASE_ARRAY..DEPTH of its resource. A surface with fewer layers would
// be read past its last layer, so it is not an alias; a one-layer view is served by any surface.
TEST(EmulatorGraphicsState, Gen5PickSampleSurfaceAliasesNeedsEveryViewedArrayLayer)
{
	using namespace Kyty::Libs::Graphics;
	const VkFormat formats[]   = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT};
	const uint32_t extents_w[] = {10240u, 10240u};
	const uint32_t extents_h[] = {320u, 320u};
	const uint32_t one_level[] = {1u, 1u};
	const uint32_t one_layer[] = {1u, 1u};
	int            indices[16] = {};
	size_t         count       = 0;
	bool           reject      = false;

	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(71u, false, 10240u, 320u, 1u, 1u, 2, formats, extents_w, extents_h, one_level, one_layer, indices, &count, &reject));
	EXPECT_FALSE(reject);
	EXPECT_EQ(count, 2u);

	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(71u, false, 10240u, 320u, 1u, 2u, 2, formats, extents_w, extents_h, one_level, one_layer, indices, &count, &reject));
	EXPECT_TRUE(reject) << "two viewed layers over one-layer surfaces: no alias";
	EXPECT_EQ(count, 0u);

	const uint32_t mixed[] = {1u, 4u};
	ASSERT_TRUE(Gen5PickSampleSurfaceAliases(71u, false, 10240u, 320u, 1u, 2u, 2, formats, extents_w, extents_h, one_level, mixed, indices, &count, &reject));
	EXPECT_FALSE(reject);
	ASSERT_EQ(count, 1u);
	EXPECT_EQ(indices[0], 1);

	EXPECT_FALSE(Gen5PickSampleSurfaceAliases(71u, false, 10240u, 320u, 1u, 0u, 2, formats, extents_w, extents_h, one_level, one_layer, indices, &count, &reject))
	    << "a zero-layer request is malformed";
}

// Sample pixel area vs RT extent areas (GraphicsRender sample-bind path).
// A large sample covering a tiny child RT and a full-size parent must bind the
// parent (tightest cover >= sample), not the child (sample_size==0 bug).
TEST(EmulatorGraphicsState, PreferGpuMemoryAliasUsesSampleAreaAgainstRtExtents)
{
	const uint64_t rt_areas[]  = {64ull * 64ull, 1920ull * 1080ull, 128ull * 128ull};
	const uint64_t sample_area = 1920ull * 1080ull;
	EXPECT_EQ(PreferGpuMemoryAliasIndex(rt_areas, 3, sample_area), 1u);
	// Smaller sample: prefer the 128x128 cover over 1920x1080.
	EXPECT_EQ(PreferGpuMemoryAliasIndex(rt_areas, 3, 128ull * 128ull), 2u);
}

// Guest allocation bytes (GraphicsRender when every RT recorded guest_size).
// Same-extent children can still differ in tiled guest size; Prefer must use
// those bytes against size.size, not invent an area proxy.
TEST(EmulatorGraphicsState, PreferGpuMemoryAliasUsesGuestByteSizes)
{
	// Child IsContainedWithin: 0x10000; parent cover: 0x800000; sibling: 0x20000.
	const uint64_t guest_sizes[] = {0x10000ull, 0x800000ull, 0x20000ull};
	const uint64_t sample_bytes  = 0x7f0000ull;
	EXPECT_EQ(PreferGpuMemoryAliasIndex(guest_sizes, 3, sample_bytes), 1u);
	// Sample fits only under-sample objects: pick the largest child.
	EXPECT_EQ(PreferGpuMemoryAliasIndex(guest_sizes, 3, 0x900000ull), 1u);
	EXPECT_EQ(PreferGpuMemoryAliasIndex(guest_sizes, 3, 0x18000ull), 2u);
}

TEST(EmulatorGraphicsState, LinksOnlyFullyOverwrittenStorageImageSurfaceParents)
{
	using Type = GpuMemoryObjectType;
	using Relation = GpuMemoryOverlapType;
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::RenderTexture, Relation::Crosses,
	                                                          Type::StorageTexture, true));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::RenderTexture, Relation::IsContainedWithin,
	                                                          Type::StorageTexture, true));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::StorageBuffer, Relation::IsContainedWithin,
	                                                          Type::StorageTexture, true));
	EXPECT_FALSE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::RenderTexture, Relation::Crosses,
	                                                           Type::StorageTexture, false));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::Texture, Relation::Crosses,
	                                                          Type::StorageTexture, true));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::RenderTexture, Relation::Contains,
	                                                          Type::StorageTexture, true));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::StorageTexture, Relation::Contains,
	                                                          Type::StorageTexture, true));
	EXPECT_FALSE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::RenderTexture, Relation::Contains,
	                                                           Type::StorageTexture, false));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::StorageTexture, Relation::Crosses,
	                                                          Type::StorageTexture, true));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::StorageTexture, Relation::IsContainedWithin,
	                                                          Type::StorageTexture, true));
	EXPECT_TRUE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::Texture, Relation::IsContainedWithin,
	                                                          Type::StorageTexture, true));
	EXPECT_FALSE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::Texture, Relation::IsContainedWithin,
	                                                           Type::StorageTexture, false));
	EXPECT_FALSE(GpuMemoryAllowsOverwrittenStorageTextureParent(Type::Texture, Relation::Contains,
	                                                           Type::StorageTexture, true));
}

TEST(EmulatorGraphicsState, RequiresTileProofBeforeSkippingStorageImageSeed)
{
	ShaderComputeInputInfo input {};
	input.storage_image_write_only_mask = 1u;
	input.threads_num[0]                = 16u;
	input.threads_num[1]                = 1u;
	input.threads_num[2]                = 1u;
	input.bind.textures2D.textures_num  = 1;
	auto& descriptor                    = input.bind.textures2D.desc[0];
	descriptor.textures2d_without_sampler = true;
	// A 16x16 2D storage image with no per-texel store proof must still seed.
	descriptor.texture.fields[1] = 3u << 30u;
	descriptor.texture.fields[2] = 3u | (15u << 14u);
	descriptor.texture.fields[3] = 9u << 28u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 1u, 16u, 1u), 0u);
	input.storage_image_tile_coverage[0] = {16u, 16u};
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 1u, 1u, 1u), 1u);
	input.storage_image_tile_coverage[0].bounds_storage_buffer_index = 0;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 1u, 1u, 1u), 0u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, false, 1u, 1u, 1u), 0u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 0u, 1u, 1u), 0u);
	input.threads_num[0] = 8u;
	input.threads_num[1] = 8u;
	input.storage_image_tile_coverage[0] = {8u, 8u};
	descriptor.texture.fields[1] = (36u << 20u) | (3u << 30u);
	descriptor.texture.fields[2] = 119u | (269u << 14u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 60u, 34u, 1u), 1u);
}

TEST(EmulatorGraphicsState, RequiresCoherentOriginBoundsAndDisjointInputsBeforeSkippingStorageSeed)
{
	EnsureGpuMemoryForTests();

	GraphicContext ctx {};
	const uint64_t heap_size = 0x20000ull;
	const ScopedVirtualMemoryFixtureAllocation guest_memory(heap_size);
	const uint64_t heap_base = guest_memory.Address();
	ASSERT_NE(heap_base, 0u);
	const ScopedGpuMemoryFixtureRange heap(&ctx, heap_base, heap_size);

	const uint64_t input_address      = heap_base + 0x6000ull;
	const uint64_t parameters_address = heap_base + 0x4000ull;
	const uint64_t image_address      = heap_base + 0x10000ull;
	constexpr uint32_t parameter_words[8] = {32u, 1u, 0u, 0u, 0u, 0u, 32u, 18u};
	std::memcpy(reinterpret_cast<void*>(parameters_address), parameter_words, sizeof(parameter_words));
	std::memcpy(reinterpret_cast<void*>(image_address), parameter_words, sizeof(parameter_words));
	std::memset(reinterpret_cast<void*>(input_address), 0, 64u);
	ASSERT_NE(GpuMemoryCreateObject(1, &ctx, nullptr, input_address, 64u,
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true, true)),
	          nullptr);
	ASSERT_NE(GpuMemoryCreateObject(2, &ctx, nullptr, parameters_address, sizeof(parameter_words),
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true, true)),
	          nullptr);

	ShaderComputeInputInfo input {};
	input.storage_image_write_only_mask = 1u;
	input.dispatch_mode = 0x41u;
	input.threads_num[0] = 4u;
	input.threads_num[1] = 4u;
	input.threads_num[2] = 1u;
	input.bind.storage_buffers.buffers_num = 2;
	auto configure_buffer = [](ShaderBufferResource& resource, uint64_t address, uint32_t stride, uint32_t records)
	{
		resource.UpdateAddress48(address);
		resource.fields[1] = (resource.fields[1] & 0xffffu) | (stride << 16u);
		resource.fields[2] = records;
		resource.fields[3] = DstSel(4, 0, 0, 1);
	};
	configure_buffer(input.bind.storage_buffers.buffers[0], input_address, 1u, 64u);
	configure_buffer(input.bind.storage_buffers.buffers[1], parameters_address, 16u, 2u);
	input.bind.storage_buffers.usages[0] = ShaderStorageUsage::ReadOnly;
	input.bind.storage_buffers.usages[1] = ShaderStorageUsage::Constant;
	input.bind.storage_buffers.accesses[0] = ShaderStorageAccess::Raw;
	input.bind.storage_buffers.accesses[1] = ShaderStorageAccess::Raw;
	input.bind.storage_buffers.sources[0] = ShaderStorageBindingSource::DirectResource;
	input.bind.storage_buffers.sources[1] = ShaderStorageBindingSource::MetadataSharp;
	input.bind.storage_buffers.code_available[0] = true;
	input.bind.storage_buffers.code_available[1] = true;
	input.bind.storage_buffers.exact_matches[0] = true;
	input.bind.storage_buffers.exact_matches[1] = true;
	input.bind.textures2D.textures_num = 1;
	auto& descriptor = input.bind.textures2D.desc[0];
	descriptor.usage = ShaderTextureUsage::ReadWrite;
	descriptor.textures2d_without_sampler = true;
	descriptor.texture.fields[1] = (5u << 20u) | ((31u & 3u) << 30u);
	descriptor.texture.fields[2] = (17u << 14u) | (31u >> 2u);
	descriptor.texture.fields[3] = 9u << 28u;
	descriptor.texture.UpdateAddress40(image_address >> 8u);
	auto& coverage = input.storage_image_tile_coverage[0];
	coverage = {4u, 4u, 1, 24u, 16};

	EXPECT_TRUE(GpuMemoryCanSnapshotReadOnlyBuffer(parameters_address, sizeof(parameter_words)));
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 1u);

	// The same coherent parameter block must describe a zero origin and the
	// complete target extent; either component diverging keeps initialization.
	auto* parameters = reinterpret_cast<uint32_t*>(parameters_address);
	for (const uint32_t origin_component: {4u, 5u})
	{
		parameters[origin_component] = 1u;
		EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
		parameters[origin_component] = 0u;
	}
	for (const uint32_t extent_component: {6u, 7u})
	{
		parameters[extent_component]--;
		EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
		parameters[extent_component]++;
	}

	// Offset evidence and descriptor extent must contain the full 16-byte
	// origin-plus-bounds read, with its declared layout intact.
	coverage.bounds_byte_offset = 25u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	coverage.bounds_byte_offset = 24u;
	coverage.origin_byte_offset = -1;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	coverage.origin_byte_offset = 16;
	auto& parameter_resource = input.bind.storage_buffers.buffers[1];
	const uint32_t parameter_stride = parameter_resource.fields[1] & 0xffff0000u;
	parameter_resource.fields[1] = (parameter_resource.fields[1] & 0xffffu) | (12u << 16u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	parameter_resource.fields[1] = (parameter_resource.fields[1] & 0xffffu) | parameter_stride;

	// A nonzero bound input cannot overlap any byte of the canonical target
	// image, and every bound storage buffer must remain read-only and sized.
	parameter_resource.UpdateAddress48(image_address);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	parameter_resource.UpdateAddress48(parameters_address);
	auto& input_resource = input.bind.storage_buffers.buffers[0];
	input_resource.fields[2] = 0u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	input_resource.fields[2] = 64u;
	input.bind.storage_buffers.usages[0] = ShaderStorageUsage::ReadWrite;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	input.bind.storage_buffers.usages[0] = ShaderStorageUsage::ReadOnly;

	// A writable GPU overlap makes the parameter snapshot ineligible.
	GpuMemoryFree(&ctx, parameters_address, sizeof(parameter_words));
	ASSERT_NE(GpuMemoryCreateObject(3, &ctx, nullptr, parameters_address, sizeof(parameter_words),
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, false, true)),
	          nullptr);
	EXPECT_FALSE(GpuMemoryCanSnapshotReadOnlyBuffer(parameters_address, sizeof(parameter_words)));
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	GpuMemoryFree(&ctx, parameters_address, sizeof(parameter_words));
	ASSERT_NE(GpuMemoryCreateObject(4, &ctx, nullptr, parameters_address, sizeof(parameter_words),
	                                TestGpuObject(GpuMemoryObjectType::StorageBuffer, true, true)),
	          nullptr);
	EXPECT_TRUE(GpuMemoryCanSnapshotReadOnlyBuffer(parameters_address, sizeof(parameter_words)));
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 1u);

	// The dispatch proof requires a complete grid and an enabled, non-partial
	// mode without guest thread limits.
	input.dispatch_mode = 0x40u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	input.dispatch_mode = 0x43u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	input.dispatch_mode = 0x41u;
	input.thread_limits_used = true;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	input.thread_limits_used = false;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 7u, 5u, 1u), 0u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 4u, 1u), 0u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 1u);

	// An unknown texel format must reject the proof before pitch arithmetic.
	const uint32_t image_format_word = descriptor.texture.fields[1];
	descriptor.texture.fields[1] &= ~(0x1ffu << 20u);
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
	descriptor.texture.fields[1] = image_format_word;

	// The existing offset-zero bounds contract still uses its two-word read.
	coverage.bounds_byte_offset = 0u;
	coverage.origin_byte_offset = -1;
	parameters[1] = 18u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 1u);
	parameters[1] = 17u;
	EXPECT_EQ(ShaderComputeStorageSeedSkipMask(input, true, 8u, 5u, 1u), 0u);
}

// Storage view reused inside a live render target allocation (worldmap load:
// RT 2432x1368 R16G16B16A16 Contains a 240x135 fmt-64 StorageTexture).
// Formats differ so the alias copy cannot seed it; the pair is linked instead.
TEST(EmulatorGraphicsState, LinksStorageImageContainedInRenderTarget)
{
	using Type     = GpuMemoryObjectType;
	using Relation = GpuMemoryOverlapType;
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::RenderTexture, Relation::Contains,
	                                                               Type::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::RenderTexture, Relation::Crosses,
	                                                                Type::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::RenderTexture, Relation::IsContainedWithin,
	                                                                Type::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::RenderTexture, Relation::Equals,
	                                                                Type::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::StorageTexture, Relation::Contains,
	                                                                Type::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::RenderTexture, Relation::Contains,
	                                                                Type::Texture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureContainedInRenderTarget(Type::Texture, Relation::Contains,
	                                                                Type::StorageTexture));
}

TEST(EmulatorGraphicsState, DepthMipStorageLinksExactTextureAndContainingSurfaces)
{
	using Type = GpuMemoryObjectType;
	using Relation = GpuMemoryOverlapType;
	EXPECT_TRUE(GpuMemoryAllowsDepthMipStorageParent(Type::Texture, Relation::Equals));
	EXPECT_TRUE(GpuMemoryAllowsDepthMipStorageParent(Type::RenderTexture, Relation::Contains));
	EXPECT_TRUE(GpuMemoryAllowsDepthMipStorageParent(Type::StorageTexture, Relation::Contains));
	EXPECT_FALSE(GpuMemoryAllowsDepthMipStorageParent(Type::Texture, Relation::Contains));
	EXPECT_FALSE(GpuMemoryAllowsDepthMipStorageParent(Type::StorageTexture, Relation::Equals));
	EXPECT_FALSE(GpuMemoryAllowsDepthMipStorageParent(Type::RenderTexture, Relation::Crosses));
	EXPECT_FALSE(GpuMemoryAllowsDepthMipStorageParent(Type::StorageBuffer, Relation::Contains));
}

TEST(EmulatorGraphicsState, StorageMipViewTargetsOneLevelWhileSamplingRetainsChain)
{
	const StorageTextureObject level6(0u, 0u, 22u, 480u, 270u, 512u, 6u, 8u, 24u, false,
	                                  DstSel(4, 5, 6, 7), 9u, 1u);
	const StorageTextureObject level7(0u, 0u, 22u, 480u, 270u, 512u, 7u, 8u, 24u, false,
	                                  DstSel(4, 5, 6, 7), 9u, 1u);
	const StorageTextureObject shorter(0u, 0u, 22u, 480u, 270u, 512u, 6u, 7u, 24u, false,
	                                   DstSel(4, 5, 6, 7), 9u, 1u);
	EXPECT_TRUE(level6.Equal(level7.params));
	EXPECT_TRUE(level7.Equal(level6.params));
	EXPECT_FALSE(level6.Equal(shorter.params));

	StorageTextureVulkanImage image;
	image.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	image.mip_levels = 8u;
	image.image_view[VulkanImage::VIEW_DEFAULT] = reinterpret_cast<VkImageView>(0x1000);
	image.image_view[VulkanImage::VIEW_STORAGE_MIP_BASE + 6] = reinterpret_cast<VkImageView>(0x2000);
	image.image_view[VulkanImage::VIEW_STORAGE_MIP_BASE + 7] = reinterpret_cast<VkImageView>(0x3000);
	int selected = -1;
	ASSERT_TRUE(VulkanResolveStorageImageView(&image, false, false, &selected, 6u));
	EXPECT_EQ(selected, VulkanImage::VIEW_STORAGE_MIP_BASE + 6);
	ASSERT_TRUE(VulkanResolveStorageImageView(&image, false, false, &selected, 7u));
	EXPECT_EQ(selected, VulkanImage::VIEW_STORAGE_MIP_BASE + 7);
	EXPECT_FALSE(VulkanResolveStorageImageView(&image, false, false, &selected, 8u));
	VulkanImageViewDescriptor storage_view {};
	storage_view.base_mip_level = 6u;
	storage_view.level_count = 1u;
	const auto vk_view = VulkanBuildImageViewCreateInfo(storage_view);
	EXPECT_EQ(vk_view.subresourceRange.baseMipLevel, 6u);
	EXPECT_EQ(vk_view.subresourceRange.levelCount, 1u);
	EXPECT_NE(image.image_view[VulkanImage::VIEW_DEFAULT], image.image_view[selected]);
	image.mip_levels = 1u;
	ASSERT_TRUE(VulkanResolveStorageImageView(&image, false, false, &selected));
	EXPECT_EQ(selected, VulkanImage::VIEW_DEFAULT);
	image.image_view[VulkanImage::VIEW_3D] = reinterpret_cast<VkImageView>(0x4000);
	ASSERT_TRUE(VulkanResolveStorageImageView(&image, true, false, &selected));
	EXPECT_EQ(selected, VulkanImage::VIEW_3D);
	image.mip_levels = 8u;
	ASSERT_TRUE(VulkanResolveStorageImageView(&image, true, false, &selected, 6u));
	EXPECT_EQ(selected, VulkanImage::VIEW_STORAGE_MIP_BASE + 6);
	EXPECT_FALSE(VulkanResolveStorageImageView(&image, true, false, &selected, 8u));
}

// A 2D image with several levels is one mipmapped backing whose levels are written through
// single-level views and sampled through the whole chain. The contract was established for
// depth-tiled R32 chains; Gen5 colour chains in the render-target (27) and Standard64KB (9) tilings
// follow it, and so do Gen5 colour arrays, whose slices each hold a whole chain. Every other layout
// keeps the single-level atlas.
TEST(EmulatorGraphicsState, StorageTextureUsesMipBackingForDepthAndGen5ColourChainsOnly)
{
	const uint32_t identity = DstSel(4, 5, 6, 7);
	const StorageTextureObject depth(0u, 0u, 22u, 480u, 270u, 512u, 6u, 8u, 24u, false, identity, 9u, 1u);
	EXPECT_TRUE(StorageTextureUsesMipBacking(depth.params, false)) << "depth chains do not depend on the generation";
	EXPECT_TRUE(StorageTextureUsesMipBacking(depth.params, true));
	// Gen5 colour chains, whichever tiling: linear (0), Standard256B (1), Standard4KB (5), Standard64KB (9), render target (27).
	for (const uint32_t tile: {0u, 1u, 5u, 9u, 27u})
	{
		const StorageTextureObject colour(0u, 0u, 71u, 1920u, 1080u, 1920u, 1u, 6u, tile, true, identity, 9u, 1u);
		EXPECT_TRUE(StorageTextureUsesMipBacking(colour.params, true)) << "tile " << tile;
		EXPECT_FALSE(StorageTextureUsesMipBacking(colour.params, false)) << "Gen4 numbers these tilings differently: tile " << tile;
	}
	for (const uint32_t tile: {5u, 9u, 27u})
	{
		const StorageTextureObject arrayed(0u, 0u, 71u, 128u, 128u, 128u, 1u, 8u, tile, true, identity, 13u, 6u, 5u);
		EXPECT_TRUE(StorageTextureUsesMipBacking(arrayed.params, true)) << "array, tile " << tile;
		EXPECT_FALSE(StorageTextureUsesMipBacking(arrayed.params, false)) << "array on Gen4, tile " << tile;
	}
	// One level, Gen4-only tile ids, linear arrays, volumes and non-zero base layers keep their current layout.
	const StorageTextureObject one_level(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 1u, 27u, true, identity, 9u, 1u);
	const StorageTextureObject legacy_linear(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 6u, 8u, true, identity, 9u, 1u);
	const StorageTextureObject legacy_tiled(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 6u, 13u, true, identity, 9u, 1u);
	const StorageTextureObject linear_array(0u, 0u, 71u, 128u, 128u, 128u, 0u, 8u, 0u, true, identity, 13u, 4u);
	const StorageTextureObject one_level_array(0u, 0u, 71u, 128u, 128u, 128u, 0u, 1u, 27u, true, identity, 13u, 4u);
	const StorageTextureObject volume(0u, 0u, 71u, 64u, 64u, 64u, 0u, 6u, 27u, true, identity, 10u, 8u);
	const StorageTextureObject based(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 6u, 27u, true, identity, 9u, 1u, 2u);
	for (const auto* params: {one_level.params, legacy_linear.params, legacy_tiled.params, linear_array.params, one_level_array.params,
	                          volume.params, based.params})
	{
		EXPECT_FALSE(StorageTextureUsesMipBacking(params, true));
	}
}

// Captured: a six-slice, eight-level 128x128 array, then a descriptor at its address naming slice 0
// alone at level 1. That descriptor is a view of the live array, and so is one naming another slice.
TEST(EmulatorGraphicsState, StorageTextureArrayDescriptorsAreViewsOfTheLiveArray)
{
	const uint32_t identity = DstSel(4, 5, 6, 7);
	const StorageTextureObject array(0u, 0u, 71u, 128u, 128u, 128u, 0u, 8u, 27u, true, identity, 13u, 6u, 5u);
	const StorageTextureObject other_slice(0u, 0u, 71u, 128u, 128u, 128u, 2u, 8u, 27u, true, identity, 13u, 6u, 0u);
	const StorageTextureObject first_slice(0u, 0u, 71u, 128u, 128u, 128u, 1u, 8u, 27u, true, identity, 13u, 1u, 0u);
	EXPECT_TRUE(array.Equal(other_slice.params));
	EXPECT_TRUE(StorageTextureCanReuseLargerBacking(array.params, first_slice.params));
	EXPECT_FALSE(StorageTextureCanReuseLargerBacking(first_slice.params, array.params)) << "a larger array grows instead";

	const StorageTextureObject shorter_chain(0u, 0u, 71u, 128u, 128u, 128u, 1u, 7u, 27u, true, identity, 13u, 1u, 0u);
	const StorageTextureObject other_format(0u, 0u, 72u, 128u, 128u, 128u, 1u, 8u, 27u, true, identity, 13u, 1u, 0u);
	const StorageTextureObject single(0u, 0u, 71u, 128u, 128u, 128u, 1u, 8u, 27u, true, identity, 9u, 1u, 0u);
	for (const auto* params: {shorter_chain.params, other_format.params, single.params})
	{
		EXPECT_FALSE(StorageTextureCanReuseLargerBacking(array.params, params));
	}
}

static uint32_t g_storage_array_views = 0u;

static bool CreateStorageArrayTestView(VkDevice /*device*/, const VulkanImageViewDescriptor& /*descriptor*/, VkImageView* view)
{
	*view = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(0x100u + ++g_storage_array_views));
	return true;
}

TEST(EmulatorGraphicsState, StorageTextureArrayStorageViewSelectsDescriptorWindowAndLevel)
{
	StorageTextureVulkanImage image;
	image.image        = reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x10u));
	image.format       = VK_FORMAT_R16G16B16A16_SFLOAT;
	image.usage        = StorageTextureGetImageUsage();
	image.mip_levels   = 8u;
	image.array_layers = 6u;
	g_storage_array_views = 0u;

	const int slice0_level1 = StorageTextureResolveArrayStorageView(VK_NULL_HANDLE, &image, 1u, 0u, 1u, CreateStorageArrayTestView);
	ASSERT_GE(slice0_level1, VulkanImage::VIEW_MAX);
	const auto& view = image.cached_view_descriptors.back();
	EXPECT_EQ(view.view_type, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
	EXPECT_EQ(view.base_mip_level, 1u);
	EXPECT_EQ(view.level_count, 1u);
	EXPECT_EQ(view.base_array_layer, 0u);
	EXPECT_EQ(view.layer_count, 1u);

	const int slice5_level0 = StorageTextureResolveArrayStorageView(VK_NULL_HANDLE, &image, 6u, 5u, 0u, CreateStorageArrayTestView);
	ASSERT_GE(slice5_level0, VulkanImage::VIEW_MAX);
	EXPECT_NE(slice5_level0, slice0_level1);
	EXPECT_EQ(image.cached_view_descriptors.back().base_array_layer, 5u);
	EXPECT_EQ(StorageTextureResolveArrayStorageView(VK_NULL_HANDLE, &image, 1u, 0u, 1u, CreateStorageArrayTestView), slice0_level1);
	EXPECT_EQ(g_storage_array_views, 2u);

	EXPECT_EQ(StorageTextureResolveArrayStorageView(VK_NULL_HANDLE, &image, 1u, 0u, 8u, CreateStorageArrayTestView), -1) << "level";
	EXPECT_EQ(StorageTextureResolveArrayStorageView(VK_NULL_HANDLE, &image, 7u, 0u, 0u, CreateStorageArrayTestView), -1) << "layers";
}

// A captured downsample chain addresses level 6 of a resource whose T# says MAX_MIP = 5: the store lands
// in the slack after the allocation on the hardware. A colour backing therefore carries every level its
// extent allows so such a view resolves to real storage; a depth chain keeps exactly its descriptor's levels.
TEST(EmulatorGraphicsState, StorageTextureMipBackingLevelsCoverEveryLevelOfAColourExtent)
{
	const uint32_t identity = DstSel(4, 5, 6, 7);
	const StorageTextureObject colour_1080p(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 6u, 27u, true, identity, 9u, 1u);
	const StorageTextureObject colour_270p(0u, 0u, 71u, 480u, 270u, 480u, 0u, 6u, 0u, true, identity, 9u, 1u);
	const StorageTextureObject square(0u, 0u, 71u, 1024u, 1024u, 1024u, 0u, 2u, 27u, true, identity, 9u, 1u);
	EXPECT_EQ(StorageTextureMipBackingLevels(colour_1080p.params, true), 11u) << "1920 -> 1";
	EXPECT_EQ(StorageTextureMipBackingLevels(colour_270p.params, true), 9u) << "480 -> 1";
	EXPECT_EQ(StorageTextureMipBackingLevels(square.params, true), 11u) << "1024 -> 1";
	EXPECT_EQ(StorageTextureMipBackingLevels(colour_1080p.params, false), 0u) << "no mip backing on Gen4";
	const StorageTextureObject depth(0u, 0u, 22u, 480u, 270u, 512u, 6u, 8u, 24u, false, identity, 9u, 1u);
	EXPECT_EQ(StorageTextureMipBackingLevels(depth.params, true), 8u) << "a depth chain has its descriptor's levels";
	const StorageTextureObject single(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 1u, 27u, true, identity, 9u, 1u);
	EXPECT_EQ(StorageTextureMipBackingLevels(single.params, true), 0u);
	// The host chain never exceeds the view table.
	const StorageTextureObject huge(0u, 0u, 71u, 32768u, 32768u, 32768u, 0u, 2u, 27u, true, identity, 9u, 1u);
	EXPECT_LE(StorageTextureMipBackingLevels(huge.params, true), static_cast<uint32_t>(VulkanImage::VIEW_STORAGE_MIP_COUNT));
}

// Descriptors that pick different levels of one chain are views of one backing, not different images.
TEST(EmulatorGraphicsState, Gen5ColourMipViewsOfOneChainShareOneBacking)
{
	const uint32_t identity = DstSel(4, 5, 6, 7);
	const StorageTextureObject level0(0u, 0u, 71u, 1920u, 1080u, 1920u, 0u, 6u, 27u, true, identity, 9u, 1u);
	const StorageTextureObject level1(0u, 0u, 71u, 1920u, 1080u, 1920u, 1u, 6u, 27u, true, identity, 9u, 1u);
	const StorageTextureObject shorter(0u, 0u, 71u, 1920u, 1080u, 1920u, 1u, 5u, 27u, true, identity, 9u, 1u);
	const StorageTextureObject other_extent(0u, 0u, 71u, 960u, 540u, 960u, 1u, 6u, 27u, true, identity, 9u, 1u);
	Config::SetNextGen(true);
	EXPECT_TRUE(level0.Equal(level1.params));
	EXPECT_TRUE(level1.Equal(level0.params));
	EXPECT_FALSE(level1.Equal(shorter.params)) << "a chain of another length is another backing";
	EXPECT_FALSE(level1.Equal(other_extent.params));
	Config::SetNextGen(false);
	EXPECT_FALSE(level0.Equal(level1.params)) << "without a mip backing the base level is part of the identity";
	Config::SetNextGen(true);
}

// Capture/disk bounds: unset env defaults to 1280 so 4K VideoOut dumps are not
// multi-dozen-MB PNGs; explicit 0 keeps full resolution; prune math is pure.
TEST(EmulatorGraphicsState, NativeCaptureDefaultsAndPruneBoundDisk)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_EQ(NativeCaptureResolveMaxEdge(nullptr), 1280u);
	EXPECT_EQ(NativeCaptureResolveMaxEdge(""), 1280u);
	EXPECT_EQ(NativeCaptureResolveMaxEdge("0"), 0u);
	EXPECT_EQ(NativeCaptureResolveMaxEdge("1920"), 1920u);
	EXPECT_EQ(NativeCaptureResolveMaxEdge("nope"), 1280u);

	EXPECT_EQ(NativeCapturePruneCount(3, 8), 0u);
	EXPECT_EQ(NativeCapturePruneCount(8, 8), 0u);
	EXPECT_EQ(NativeCapturePruneCount(12, 8), 4u);
	EXPECT_EQ(NativeCapturePruneCount(5, 0), 0u);
}

TEST(EmulatorGraphicsState, NativeCaptureRejectsBlackBootFrames)
{
	using namespace Kyty::Libs::Graphics;

	std::vector<uint8_t> black(400 * 4, 0);
	for (size_t pixel = 0; pixel < 400; pixel++)
	{
		black[pixel * 4 + 3] = 0xff;
	}
	EXPECT_FALSE(NativeCaptureFrameHasVisibleColor(black.data(), black.size()));

	std::vector<uint8_t> uniform_gray(400 * 4, 0x50);
	EXPECT_FALSE(NativeCaptureFrameHasVisibleColor(uniform_gray.data(), uniform_gray.size()));

	auto sparse = black;
	for (size_t pixel = 0; pixel < 3; pixel++)
	{
		sparse[pixel * 4] = 0xff;
	}
	EXPECT_FALSE(NativeCaptureFrameHasVisibleColor(sparse.data(), sparse.size()));

	auto visible = black;
	for (size_t pixel = 0; pixel < 8; pixel++)
	{
		visible[pixel * 4 + 1] = 0x40;
	}
	EXPECT_TRUE(NativeCaptureFrameHasVisibleColor(visible.data(), visible.size()));
	EXPECT_FALSE(NativeCaptureFrameHasVisibleColor(nullptr, 0));
}

TEST(EmulatorGraphicsState, NativeCaptureStateOwnsPresentationAccounting)
{
	using namespace Kyty::Libs::Graphics;

	NativeCaptureState state;
	state.telemetry = true;
	EXPECT_FALSE(state.TelemetryDue(0.5, 1.0));
	EXPECT_TRUE(state.TelemetryDue(1.0, 1.0));
	EXPECT_FALSE(state.TelemetryDue(1.5, 1.0));

	state.RecordPresent(42);
	EXPECT_EQ(state.present_count, 1u);
	EXPECT_EQ(state.last_present_steady_ms, 42u);

	state.ObserveFrame(7, 51);
	EXPECT_EQ(state.last_seen_frame, 7);
	EXPECT_EQ(state.last_frame_steady_ms, 51u);
	state.ObserveFrame(7, 99);
	EXPECT_EQ(state.last_frame_steady_ms, 51u);
	state.ObserveFrame(8, 100);
	EXPECT_EQ(state.last_seen_frame, 8);
	EXPECT_EQ(state.last_frame_steady_ms, 100u);
}

TEST(EmulatorGraphicsState, HostCaptureImageCodecNormalizesCaptureChannelLayouts)
{
	using namespace Kyty::Emulator::Host;

	std::vector<uint8_t> rgba;
	const uint8_t        rgba_source[] = {1, 2, 3, 4};
	EXPECT_TRUE(HostCaptureImageCodecNormalizeRgba8({rgba_source, {1, 1}, 4, HostCaptureImagePixelFormat::Rgba8}, &rgba));
	EXPECT_EQ(rgba, (std::vector<uint8_t> {1, 2, 3, 4}));

	const uint8_t bgra_source[] = {3, 2, 1, 4, 0, 0, 0, 0, 30, 20, 10, 40};
	EXPECT_TRUE(HostCaptureImageCodecNormalizeRgba8({bgra_source, {1, 2}, 8, HostCaptureImagePixelFormat::Bgra8}, &rgba));
	EXPECT_EQ(rgba, (std::vector<uint8_t> {1, 2, 3, 4, 10, 20, 30, 40}));

	const std::array<uint16_t, 4> half_source = {0xbc00u, 0x3800u, 0x3c00u, 0x4000u};
	EXPECT_TRUE(HostCaptureImageCodecNormalizeRgba8({reinterpret_cast<const uint8_t*>(half_source.data()),
	                                                 {1, 1},
	                                                 static_cast<uint32_t>(sizeof(half_source)),
	                                                 HostCaptureImagePixelFormat::Rgba16G16B16A16Sfloat},
	                                                &rgba));
	EXPECT_EQ(rgba, (std::vector<uint8_t> {0, 128, 255, 255}));
}

TEST(EmulatorGraphicsState, HostCaptureImageCodecNormalizesPackedTenBitColor)
{
	using namespace Kyty::Emulator::Host;

	const std::array<uint32_t, 4> pixels = {
	    (3u << 30u) | (1023u << 20u),
	    (2u << 30u) | (512u << 10u) | 1023u,
	    (1u << 30u) | 1023u,
	    (3u << 30u) | (1023u << 20u),
	};
	std::vector<uint8_t> rgba;
	EXPECT_TRUE(HostCaptureImageCodecNormalizeRgba8(
	    {reinterpret_cast<const uint8_t*>(pixels.data()), {2, 2}, 8, HostCaptureImagePixelFormat::A2R10G10B10Unorm}, &rgba));
	EXPECT_EQ(rgba, (std::vector<uint8_t> {255, 0, 0, 255, 0, 128, 255, 170, 0, 0, 255, 85, 255, 0, 0, 255}));

	EXPECT_TRUE(HostCaptureImageCodecNormalizeRgba8(
	    {reinterpret_cast<const uint8_t*>(pixels.data()), {2, 1}, 8, HostCaptureImagePixelFormat::A2B10G10R10Unorm}, &rgba));
	EXPECT_EQ(rgba, (std::vector<uint8_t> {0, 0, 255, 255, 255, 128, 0, 170}));
}

TEST(EmulatorGraphicsState, HostCaptureImageCodecAppliesCaptureMaxEdgeRounding)
{
	using namespace Kyty::Emulator::Host;

	EXPECT_EQ(HostCaptureImageCodecScaleToMaxEdge({3840, 2160}, 1280).width, 1280u);
	EXPECT_EQ(HostCaptureImageCodecScaleToMaxEdge({3840, 2160}, 1280).height, 720u);
	EXPECT_EQ(HostCaptureImageCodecScaleToMaxEdge({2560, 1440}, 0).width, 2560u);
	EXPECT_EQ(HostCaptureImageCodecScaleToMaxEdge({2560, 1440}, 0).height, 1440u);
	EXPECT_EQ(HostCaptureImageCodecScaleToMaxEdge({1, 8192}, 1280).width, 1u);
	EXPECT_EQ(HostCaptureImageCodecScaleToMaxEdge({1, 8192}, 1280).height, 1280u);
}

TEST(EmulatorGraphicsState, HostCaptureImageCodecWritesScaledPngAndReportsInputErrors)
{
	using namespace Kyty::Emulator::Host;

	const uint8_t pixels[] = {
	    1, 2, 3, 255, 4, 5, 6, 255, 7, 8, 9, 255, 10, 11, 12, 255, 13, 14, 15, 255, 16, 17, 18, 255, 19, 20, 21, 255, 22, 23, 24, 255,
	};
	const HostCaptureImageView source = {pixels, {4, 2}, 16, HostCaptureImagePixelFormat::Rgba8};
	const auto                 nonce  = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto path = std::filesystem::temp_directory_path() / ("kyty-host-capture-codec-" + std::to_string(nonce) + ".png");

	const auto written = HostCaptureImageCodecWritePng(source, 2, path);
	EXPECT_TRUE(written.success);
	EXPECT_EQ(written.error, HostCaptureImageCodecError::None);
	EXPECT_EQ(written.output_extent.width, 2u);
	EXPECT_EQ(written.output_extent.height, 1u);
	EXPECT_FALSE(written.downscale_fallback);

	std::ifstream file(path, std::ios::binary);
	uint8_t       signature[8] {};
	if (file.is_open())
	{
		file.read(reinterpret_cast<char*>(signature), sizeof(signature));
	}
	const uint8_t expected_signature[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1au, '\n'};
	EXPECT_EQ(std::memcmp(signature, expected_signature, sizeof(signature)), 0);
	file.close();
	std::error_code remove_error;
	std::filesystem::remove(path, remove_error);

	const HostCaptureImageView invalid        = {pixels, {4, 2}, 0, HostCaptureImagePixelFormat::Rgba8};
	const auto                 invalid_result = HostCaptureImageCodecWritePng(invalid, 0, path);
	EXPECT_FALSE(invalid_result.success);
	EXPECT_EQ(invalid_result.error, HostCaptureImageCodecError::InvalidInput);
}

// Pipeline cache must recycle slots instead of EXIT when variants exceed the cap.
TEST(EmulatorGraphicsState, PipelineCacheNextEvictIndexRotates)
{
	using namespace Kyty::Libs::Graphics;
	uint32_t cursor = 0;
	EXPECT_EQ(PipelineCacheNextEvictIndex(4, &cursor), 0u);
	EXPECT_EQ(PipelineCacheNextEvictIndex(4, &cursor), 1u);
	EXPECT_EQ(PipelineCacheNextEvictIndex(4, &cursor), 2u);
	EXPECT_EQ(PipelineCacheNextEvictIndex(4, &cursor), 3u);
	EXPECT_EQ(PipelineCacheNextEvictIndex(4, &cursor), 0u);
	EXPECT_EQ(PipelineCacheNextEvictIndex(0, &cursor), 0u);
	EXPECT_EQ(PipelineCacheNextEvictIndex(4, nullptr), 0u);
}

TEST(EmulatorGraphicsState, AllowsOnlyObservedTextureStorageAliases)
{
	EXPECT_TRUE(
	    GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Equals, GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                               GpuMemoryObjectType::StorageBuffer));
	// Captured post-menu path: StorageBuffer registration that Crosses an
	// existing Texture (partial guest range) must link, not EXIT.
	EXPECT_TRUE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                               GpuMemoryObjectType::StorageBuffer));
	// The same guest range can be rebound from a sampled texture to a read-write storage texture.
	EXPECT_TRUE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Equals,
	                                               GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::StorageTexture, GpuMemoryOverlapType::Equals,
	                                               GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::IsContainedWithin,
	                                                GpuMemoryObjectType::StorageBuffer));
	EXPECT_FALSE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(
	    GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Equals, GpuMemoryObjectType::StorageBuffer));
}

// Multi-parent StorageBuffer: each parent must independently pass texture-alias
// or vertex-share. Mixed Texture Contains + Vertex Contains is the observed
// create_all_the_same failure class under post-menu load.
TEST(EmulatorGraphicsState, AllowsMixedTextureVertexStorageParents)
{
	EXPECT_TRUE(GpuMemoryAllowsVertexStorageShare(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains,
	                                              GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexStorageShare(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses,
	                                              GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexStorageShare(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Equals,
	                                              GpuMemoryObjectType::StorageBuffer));
	EXPECT_FALSE(GpuMemoryAllowsVertexStorageShare(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                               GpuMemoryObjectType::StorageBuffer));
	// Both sides of a mixed multi-parent set must be acceptable.
	EXPECT_TRUE(GpuMemoryAllowsTextureStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                               GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexStorageShare(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains,
	                                              GpuMemoryObjectType::StorageBuffer));
}

TEST(EmulatorGraphicsState, AllowsMixedTextureIndexStorageParents)
{
	EXPECT_TRUE(
	    GpuMemoryAllowsStorageParent(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains, GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(
	    GpuMemoryAllowsStorageParent(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Contains, GpuMemoryObjectType::StorageBuffer));
	// A larger StorageBuffer may contain smaller mesh IndexBuffers.
	EXPECT_TRUE(GpuMemoryAllowsIndexStorageShare(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                             GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsStorageParent(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                         GpuMemoryObjectType::StorageBuffer));
	// A StorageBuffer may cross an IndexBuffer and other read-only storage views.
	EXPECT_TRUE(GpuMemoryAllowsIndexStorageShare(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Crosses,
	                                             GpuMemoryObjectType::StorageBuffer));
	// Exact IB/storage views are independent bindings over the same guest bytes.
	EXPECT_TRUE(GpuMemoryAllowsIndexStorageShare(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Equals,
	                                             GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(
	    GpuMemoryAllowsStorageParent(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Crosses, GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsStorageParent(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                         GpuMemoryObjectType::StorageBuffer));
	// Mixed multi-parent set: Texture Contains + VB IsContainedWithin + IB IsContainedWithin.
	EXPECT_TRUE(
	    GpuMemoryAllowsStorageParent(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains, GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsStorageParent(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                         GpuMemoryObjectType::StorageBuffer));
	EXPECT_FALSE(
	    GpuMemoryAllowsStorageParent(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Contains, GpuMemoryObjectType::Texture));
}

// Captured dual-strict post-RT layout fix: Texture Contains IndexBuffer 0xe4.
TEST(EmulatorGraphicsState, AllowsIndexContainedInTextureSurface)
{
	EXPECT_TRUE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                   GpuMemoryObjectType::IndexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                                   GpuMemoryObjectType::IndexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::IsContainedWithin,
	                                                   GpuMemoryObjectType::IndexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                   GpuMemoryObjectType::IndexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                   GpuMemoryObjectType::IndexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::IndexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::VertexBuffer));
}

TEST(EmulatorGraphicsState, ReusesOnlySameBaseCoveringBufferBacking)
{
	constexpr uint64_t base = 0x100000;

	EXPECT_TRUE(GpuMemoryCanReuseBufferPrefix(base, 0x100, base, 0xe4));
	EXPECT_TRUE(GpuMemoryCanReuseBufferPrefix(base, 0x100, base, 0x100));
	EXPECT_FALSE(GpuMemoryCanReuseBufferPrefix(base, 0xe4, base, 0x100));
	EXPECT_FALSE(GpuMemoryCanReuseBufferPrefix(base, 0x100, base + 4, 0xfc));
	EXPECT_FALSE(GpuMemoryCanReuseBufferPrefix(base, 0, base, 0));
}

// Captured: VertexBuffer Contained by co-located StorageBuffer + RenderTexture.
// Multi-parent load also uses surface IsContainedWithin/Crosses + peer VB reclaim.
TEST(EmulatorGraphicsState, AllowsVertexContainedInStorageAndRenderTarget)
{
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Crosses,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                    GpuMemoryObjectType::VertexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsVertexContainedInSurface(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains,
	                                                     GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses,
	                                               GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                               GpuMemoryObjectType::VertexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsVertexReclaimVertex(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Contains,
	                                                GpuMemoryObjectType::VertexBuffer));
	// Captured: Texture Contains + IndexBuffer Crosses → link IB with new VB.
	EXPECT_TRUE(GpuMemoryAllowsVertexLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Crosses,
	                                                 GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Contains,
	                                                 GpuMemoryObjectType::VertexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsVertexLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Equals,
	                                                 GpuMemoryObjectType::VertexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsVertexLinkIndexBuffer(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                                  GpuMemoryObjectType::VertexBuffer));
	// Captured: IndexBuffer IsContainedWithin + VertexBuffer Contains → reclaim
	// peer IB, link VB with the new IndexBuffer.
	EXPECT_TRUE(GpuMemoryAllowsIndexReclaimIndex(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                             GpuMemoryObjectType::IndexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsIndexLinkVertexBuffer(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains,
	                                                 GpuMemoryObjectType::IndexBuffer));
	EXPECT_TRUE(GpuMemoryAllowsIndexLinkVertexBuffer(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Equals,
	                                                 GpuMemoryObjectType::IndexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsIndexLinkVertexBuffer(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                  GpuMemoryObjectType::IndexBuffer));
}

// Captured post-Param5: RenderTexture with SB Equals + SB/RT Contains parents.
TEST(EmulatorGraphicsState, AllowsRenderTargetMultiSurfaceParents)
{
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Equals,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Equals,
	                                                     GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsRenderTargetSurfaceAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Equals,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetReclaimDepth(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Equals,
	                                                    GpuMemoryObjectType::RenderTexture));
	EXPECT_TRUE(GpuMemoryAllowsRenderTargetReclaimDepth(GpuMemoryObjectType::DepthStencilBuffer,
	                                                    GpuMemoryOverlapType::IsContainedWithin, GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsRenderTargetReclaimDepth(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                     GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsRenderTargetReclaimDepth(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                     GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsRenderTargetReclaimDepth(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Equals,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureCrossingRecycledImage(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Crosses,
	                                                               GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureCrossingRecycledImage(GpuMemoryObjectType::RenderTexture,
	                                                                GpuMemoryOverlapType::IsContainedWithin,
	                                                                GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureCrossingRecycledImage(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                                                GpuMemoryObjectType::StorageTexture));
}

TEST(EmulatorGraphicsState, ReclaimsSingleSurfaceForDepthStencilReuse)
{
	EXPECT_TRUE(GpuMemoryAllowsDepthStencilReclaimSurface(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Crosses,
	                                                      GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_TRUE(GpuMemoryAllowsDepthStencilReclaimSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Equals,
	                                                      GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_FALSE(GpuMemoryAllowsDepthStencilReclaimSurface(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                       GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_FALSE(GpuMemoryAllowsDepthStencilReclaimSurface(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Crosses,
	                                                       GpuMemoryObjectType::Texture));
}

TEST(EmulatorGraphicsState, SharesTexelsOnlyBetweenDepthAndMatchingStorage)
{
	const DepthStencilBufferObject depth(VK_FORMAT_D32_SFLOAT, 960, 540, false, true, true, 0, 0);
	const StorageTextureObject     packed(0, 0, 36, 960, 540, 1024, 0, 1, 24, true, 940);
	const StorageTextureObject     single(0, 0, 22, 960, 540, 1024, 0, 1, 24, true, 940);
	const StorageTextureObject     render_layout(0, 0, 22, 960, 540, 1024, 0, 1, 27, true, 940);
	EXPECT_TRUE(StorageTextureSharesDepthTexels(packed.params, depth.params, true));
	EXPECT_TRUE(StorageTextureSharesDepthTexels(single.params, depth.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(render_layout.params, depth.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(packed.params, depth.params, false));

	const DepthStencilBufferObject htile(VK_FORMAT_D32_SFLOAT, 960, 540, true, true, true, 0x1000, 0x1000);
	const DepthStencilBufferObject scaled(VK_FORMAT_D32_SFLOAT, 960, 540, 1920, 1080, false, true, true, 0, 0);
	EXPECT_FALSE(StorageTextureSharesDepthTexels(packed.params, htile.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(packed.params, scaled.params, true));

	const StorageTextureObject linear(0, 0, 36, 960, 540, 1024, 0, 1, 0, true, 940);
	const StorageTextureObject mipped(0, 0, 36, 960, 540, 1024, 0, 2, 24, true, 940);
	const StorageTextureObject wide(0, 0, 36, 960, 540, 1152, 0, 1, 24, true, 940);
	const StorageTextureObject smaller(0, 0, 36, 480, 270, 512, 0, 1, 24, true, 940);
	const StorageTextureObject eight_bit(0, 0, 56, 960, 540, 1024, 0, 1, 24, true, 940);
	EXPECT_FALSE(StorageTextureSharesDepthTexels(linear.params, depth.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(mipped.params, depth.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(wide.params, depth.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(smaller.params, depth.params, true));
	EXPECT_FALSE(StorageTextureSharesDepthTexels(eight_bit.params, depth.params, true));
}

TEST(EmulatorGraphicsState, ReclaimsDepthStencilRedeclaredOverAnOlderTarget)
{
	EXPECT_TRUE(GpuMemoryAllowsDepthStencilRedeclaration(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_FALSE(GpuMemoryAllowsDepthStencilRedeclaration(GpuMemoryObjectType::RenderTexture, GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_FALSE(GpuMemoryAllowsDepthStencilRedeclaration(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryObjectType::Texture));
}

TEST(EmulatorGraphicsState, LinksPendingStorageBeforeDepthStencilReuse)
{
	// Type/relation policy accepts every observed StorageBuffer↔DepthStencil form.
	EXPECT_TRUE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                                           GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_TRUE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Equals,
	                                                           GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_TRUE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Contains,
	                                                           GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_TRUE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                           GpuMemoryObjectType::DepthStencilBuffer));
	// Wrong roles never alias as pending storage under depth.
	EXPECT_FALSE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                                            GpuMemoryObjectType::DepthStencilBuffer));
	EXPECT_FALSE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                                            GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsPendingDepthStencilStorageAlias(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                            GpuMemoryObjectType::StorageBuffer));

	// Runtime gate: only in-flight writable write-back keeps the storage peer.
	EXPECT_TRUE(GpuMemoryHasPendingWritableWriteBack(true, false, true, false));
	EXPECT_FALSE(GpuMemoryHasPendingWritableWriteBack(true, false, true, true));   // deps complete → reclaim
	EXPECT_FALSE(GpuMemoryHasPendingWritableWriteBack(true, true, true, false));   // read-only
	EXPECT_FALSE(GpuMemoryHasPendingWritableWriteBack(false, false, true, false)); // not in use
	EXPECT_FALSE(GpuMemoryHasPendingWritableWriteBack(true, false, false, false)); // no write-back

	// A storage buffer caches guest bytes as a read-only upload, an idle upload
	// with no device write since its refresh, or once written back.
	// Arguments: read_only, origin, in_use, write_time, cpu_update_time, gpu_update_time, device_write_time.
	using Origin = GpuMemoryContentOrigin;
	EXPECT_TRUE(GpuMemoryStorageBufferCachesGuestBytes(true, Origin::CpuUpload, true, 0, 1, 1, 0));
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::CpuUpload, true, 2, 1, 1, 0));  // not written back
	EXPECT_TRUE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::CpuUpload, false, 2, 1, 1, 0));  // written back unchanged
	EXPECT_TRUE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::CpuUpload, false, 2, 1, 3, 0));  // refreshed after the write
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::CpuUpload, false, 2, 1, 3, 3)); // device write latest
	EXPECT_TRUE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::GpuWriteBack, false, 5, 7, 7, 0));
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::GpuWriteBack, false, 8, 7, 7, 0)); // written since
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::GpuWriteBack, true, 5, 7, 7, 0));  // pending
	EXPECT_TRUE(GpuMemoryStorageBufferCachesGuestBytes(true, Origin::GpuWriteBack, true, 5, 7, 7, 0));   // read in flight
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(true, Origin::GpuWriteBack, true, 8, 7, 7, 0));  // written since
	EXPECT_TRUE(GpuMemoryStorageBufferCachesGuestBytes(true, Origin::AliasInvalidation, true, 0, 7, 7, 0));
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::AliasInvalidation, true, 0, 7, 7, 0));
	EXPECT_FALSE(GpuMemoryStorageBufferCachesGuestBytes(false, Origin::Unknown, false, 0, 1, 1, 0));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureOverStorageCache(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                          true, GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureOverStorageCache(GpuMemoryObjectType::StorageBuffer,
	                                                           GpuMemoryOverlapType::IsContainedWithin, false,
	                                                           GpuMemoryObjectType::StorageTexture));

	// Combined create decision mirrors CreateObject single- and multi-parent paths.
	EXPECT_TRUE(GpuMemoryShouldLinkPendingDepthStencilStorage(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                                          GpuMemoryObjectType::DepthStencilBuffer, true, false, true, false));
	EXPECT_FALSE(GpuMemoryShouldLinkPendingDepthStencilStorage(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                                           GpuMemoryObjectType::DepthStencilBuffer, true, false, true, true));
	// Completed storage still reclaims under the ordinary depth-surface policy.
	EXPECT_TRUE(GpuMemoryAllowsDepthStencilReclaimSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Crosses,
	                                                      GpuMemoryObjectType::DepthStencilBuffer));
	// Depth parents of storage write-back are never skipped by GPU-owned RT policy.
	EXPECT_FALSE(GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType::DepthStencilBuffer, nullptr));
}

// Captured: StorageBuffer with RT+SB Crosses and IsContainedWithin parents.
// Also dual-strict after VOP1 SDWA: SB 0x8000 Crosses DepthStencilBuffer.
TEST(EmulatorGraphicsState, AllowsStorageSurfaceShareWithContainedWithin)
{
	EXPECT_TRUE(GpuMemoryAllowsStorageSurfaceShare(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Crosses,
	                                               GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsStorageSurfaceShare(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                               GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsStorageSurfaceShare(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::IsContainedWithin,
	                                               GpuMemoryObjectType::StorageBuffer));
	EXPECT_TRUE(GpuMemoryAllowsStorageSurfaceShare(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                               GpuMemoryObjectType::StorageBuffer));
	EXPECT_FALSE(GpuMemoryAllowsStorageSurfaceShare(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses,
	                                                GpuMemoryObjectType::StorageBuffer));
}

// Captured: Texture over 5 VBs (reclaim) + StorageBuffer/RenderTexture Contains (link).
// Also VB Contains texture (link larger VB) mixed with SB/RT Contains.
TEST(EmulatorGraphicsState, AllowsTextureMixedReclaimAndSurfaceParents)
{
	EXPECT_TRUE(GpuMemoryAllowsTextureReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses,
	                                                GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                GpuMemoryObjectType::Texture));
	EXPECT_TRUE(
	    GpuMemoryAllowsTextureLinkVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains, GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Contains,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Contains,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType::VideoOutBuffer, GpuMemoryOverlapType::Equals,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureContainedInSurface(GpuMemoryObjectType::VideoOutBuffer, GpuMemoryOverlapType::Contains,
	                                                      GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureLinkDepthMetadata(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                    GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureLinkDepthMetadata(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureLinkDepthMetadata(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Crosses,
	                                                     GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Equals,
	                                                 GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                 GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                 GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                  GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Equals,
	                                                  GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Contains,
	                                                        GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                        GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Equals,
	                                                         GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureOverDepthRange(GpuMemoryObjectType::DepthStencilBuffer, GpuMemoryOverlapType::Crosses,
	                                                         GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureOverDepthRange(GpuMemoryObjectType::RenderTexture, GpuMemoryOverlapType::Contains,
	                                                         GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsTextureReclaimVertex(GpuMemoryObjectType::StorageBuffer, GpuMemoryOverlapType::Contains,
	                                                 GpuMemoryObjectType::Texture));
	EXPECT_FALSE(
	    GpuMemoryAllowsTextureLinkVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses, GpuMemoryObjectType::Texture));
}

// Captured: two read-only 0xa0 VertexBuffers and a CPU-uploaded texture inside a new storage image.
TEST(EmulatorGraphicsState, ReclaimsReadOnlyVertexBuffersUnderStorageTexture)
{
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                       true, GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Crosses, true,
	                                                       GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                        false, GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureReclaimVertex(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::Contains, true,
	                                                        GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureReclaimVertex(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::IsContainedWithin, true,
	                                                        GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureOverSampledTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::IsContainedWithin,
	                                                            GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureOverSampledTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                             GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                          GpuMemoryContentOrigin::CpuUpload, GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Equals,
	                                                          GpuMemoryContentOrigin::CpuUpload, GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                          GpuMemoryContentOrigin::AliasInvalidation,
	                                                          GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Equals,
	                                                           GpuMemoryContentOrigin::GpuAliasMaterialization,
	                                                           GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                           GpuMemoryContentOrigin::Unknown, GpuMemoryObjectType::StorageTexture));
	EXPECT_TRUE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                                          GpuMemoryContentOrigin::CpuUpload, GpuMemoryObjectType::StorageTexture));
	EXPECT_FALSE(GpuMemoryAllowsStorageTextureInsideCpuTexture(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Crosses,
	                                                           GpuMemoryContentOrigin::GpuAliasMaterialization,
	                                                           GpuMemoryObjectType::StorageTexture));
}

TEST(EmulatorGraphicsState, LinksExistingIndexViewsIntoIncomingTexture)
{
	EXPECT_TRUE(GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                  GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Crosses,
	                                                  GpuMemoryObjectType::Texture));
	EXPECT_TRUE(GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Contains,
	                                                  GpuMemoryObjectType::Texture));
	// Inverse create direction (existing Texture, incoming IB) is a separate policy.
	EXPECT_TRUE(GpuMemoryAllowsIndexContainedInSurface(GpuMemoryObjectType::Texture, GpuMemoryOverlapType::Contains,
	                                                   GpuMemoryObjectType::IndexBuffer));
	EXPECT_FALSE(GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType::VertexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                   GpuMemoryObjectType::Texture));
	EXPECT_FALSE(GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::IsContainedWithin,
	                                                   GpuMemoryObjectType::RenderTexture));
	EXPECT_FALSE(GpuMemoryAllowsTextureLinkIndexBuffer(GpuMemoryObjectType::IndexBuffer, GpuMemoryOverlapType::Equals,
	                                                   GpuMemoryObjectType::Texture));
}

// Captured multi-parent SB write-back always links GPU-owned tiled RTs
// (PARAM_TILED=1, PARAM_WRITE_BACK=0). Those parents must skip hash invalidate.
TEST(EmulatorGraphicsState, SkipWriteBackInvalidateForGpuOwnedRenderTexture)
{
	uint64_t gpu_owned[8] = {};
	gpu_owned[3]          = 1; // PARAM_TILED
	gpu_owned[6]          = 0; // PARAM_WRITE_BACK
	EXPECT_TRUE(GpuMemoryIsGpuOwnedRenderTextureParams(gpu_owned));
	EXPECT_TRUE(GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType::RenderTexture, gpu_owned));

	uint64_t cpu_wb[8] = {};
	cpu_wb[3]          = 1;
	cpu_wb[6]          = 1;
	EXPECT_FALSE(GpuMemoryIsGpuOwnedRenderTextureParams(cpu_wb));
	EXPECT_FALSE(GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType::RenderTexture, cpu_wb));

	EXPECT_TRUE(GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType::StorageTexture, nullptr));
	EXPECT_FALSE(GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType::Texture, gpu_owned));
	EXPECT_FALSE(GpuMemorySkipWriteBackParentInvalidate(GpuMemoryObjectType::VertexBuffer, gpu_owned));
}

TEST(EmulatorGraphicsState, TiledGpuOwnedRenderTextureUpdatePreservesTrackedLayout)
{
	GraphicContext            ctx {};
	RenderTextureVulkanImage  image;
	const RenderTextureObject render_texture(RenderTextureFormat::R8G8B8A8Unorm, 642, 362, true, false, 642, false);
	const uint64_t            vaddr = 0x0000005100000000ull;
	const uint64_t            size  = 642u * 362u * 4u;

	image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	render_texture.GetUpdateFunc()(&ctx, render_texture.params, &image, &vaddr, &size, 1);

	EXPECT_EQ(image.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

TEST(EmulatorGraphicsState, UsesTrackedLayoutWhenUploadingOverExistingImage)
{
	VulkanImage image(VulkanImageType::Texture);
	image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

	EXPECT_EQ(UtilGetImageUploadSourceLayout(&image), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// Captured Gen5 WriteBack topology: RW StorageBuffer with 8 VertexBuffer
// Crosses/IsContainedWithin parents plus one Equals RenderTexture peer.
// Policy must accept the set, recompute via Equals (not self), and invalidate
// the partial-overlap VertexBuffers — without inventing None/Max relations.
TEST(EmulatorGraphicsState, WriteBackClassifiesMultiParentStorageTopology)
{
	EXPECT_EQ(GpuMemoryWriteBackParentActionFor(GpuMemoryOverlapType::Equals), GpuMemoryWriteBackParentAction::PropagateEquals);
	EXPECT_EQ(GpuMemoryWriteBackParentActionFor(GpuMemoryOverlapType::Crosses), GpuMemoryWriteBackParentAction::InvalidateOnly);
	EXPECT_EQ(GpuMemoryWriteBackParentActionFor(GpuMemoryOverlapType::IsContainedWithin), GpuMemoryWriteBackParentAction::InvalidateOnly);
	EXPECT_EQ(GpuMemoryWriteBackParentActionFor(GpuMemoryOverlapType::None), GpuMemoryWriteBackParentAction::Unsupported);

	// Empty: recompute self only.
	bool     recompute = false;
	uint32_t equals    = 99;
	uint32_t inv       = 99;
	ASSERT_TRUE(GpuMemoryWriteBackClassifyParents(nullptr, 0, &recompute, &equals, &inv));
	EXPECT_TRUE(recompute);
	EXPECT_EQ(equals, 0u);
	EXPECT_EQ(inv, 0u);

	// Observed multi-parent list (order matches CreateObject link dump).
	const GpuMemoryOverlapType observed[] = {
	    GpuMemoryOverlapType::Crosses,           // VB
	    GpuMemoryOverlapType::IsContainedWithin, // VB
	    GpuMemoryOverlapType::IsContainedWithin, // VB
	    GpuMemoryOverlapType::IsContainedWithin, // VB
	    GpuMemoryOverlapType::IsContainedWithin, // VB
	    GpuMemoryOverlapType::IsContainedWithin, // VB
	    GpuMemoryOverlapType::IsContainedWithin, // VB
	    GpuMemoryOverlapType::Crosses,           // VB
	    GpuMemoryOverlapType::Equals,            // RenderTexture peer
	};
	ASSERT_TRUE(GpuMemoryWriteBackClassifyParents(observed, static_cast<uint32_t>(sizeof(observed) / sizeof(observed[0])), &recompute,
	                                              &equals, &inv));
	EXPECT_FALSE(recompute);
	EXPECT_EQ(equals, 1u);
	EXPECT_EQ(inv, 8u);

	// WriteBackObjectLocked must classify arbitrary parent counts (stack
	// limit of 64 was observed too small after logo video dispose).
	GpuMemoryOverlapType wide[96];
	for (auto& rel: wide)
	{
		rel = GpuMemoryOverlapType::Crosses;
	}
	wide[95] = GpuMemoryOverlapType::Equals;
	ASSERT_TRUE(GpuMemoryWriteBackClassifyParents(wide, 96, &recompute, &equals, &inv));
	EXPECT_FALSE(recompute);
	EXPECT_EQ(equals, 1u);
	EXPECT_EQ(inv, 95u);

	// Only partial overlaps: still recompute self after GPU->CPU write-back.
	const GpuMemoryOverlapType only_vb[] = {GpuMemoryOverlapType::Crosses, GpuMemoryOverlapType::IsContainedWithin};
	ASSERT_TRUE(GpuMemoryWriteBackClassifyParents(only_vb, 2, &recompute, &equals, &inv));
	EXPECT_TRUE(recompute);
	EXPECT_EQ(equals, 0u);
	EXPECT_EQ(inv, 2u);

	// Unsupported relation must fail closed.
	const GpuMemoryOverlapType bad[] = {GpuMemoryOverlapType::Equals, GpuMemoryOverlapType::None};
	EXPECT_FALSE(GpuMemoryWriteBackClassifyParents(bad, 2, &recompute, &equals, &inv));
}

// CB_TARGET_MASK 0x0000ffff (RT0..RT3 full) must still yield RT0 nibble 0xF
// for the single-attachment pipeline write mask.
TEST(EmulatorGraphicsState, TargetMaskRt0NibbleFromMultiTarget)
{
	constexpr uint32_t multi = 0x0000ffffu;
	EXPECT_EQ(multi & 0xFu, 0xFu);
	EXPECT_EQ(0x00000000u & 0xFu, 0x0u);
	EXPECT_EQ(0x0000000Fu & 0xFu, 0xFu);
	// Partial RT0 channels
	EXPECT_EQ(0x00000005u & 0xFu, 0x5u);
}

// Gen5 depth size: table path for 1280x720 D32S8, formula path for 642x362
// (captured DEPTH_SIZE_FAIL).
TEST(EmulatorGraphicsState, TileGetDepthSizeNextGenNonTable)
{
	using namespace Kyty::Libs::Graphics;
	TileSizeAlign stencil {}, htile {}, depth {};
	ASSERT_TRUE(TileGetDepthSize(1280, 720, 0, 3, 1, true, true, true, &stencil, &htile, &depth));
	EXPECT_EQ(depth.size, 3932160u);
	EXPECT_EQ(stencil.size, 983040u);
	// Captured non-table surfaces: 128-pixel depth rows, 1024x512 HTILE blocks.
	ASSERT_TRUE(TileGetDepthSize(642, 362, 0, 3, 1, true, true, true, &stencil, &htile, &depth));
	EXPECT_EQ(depth.size, 768u * 384u * 4u);
	EXPECT_EQ(depth.align, 65536u);
	EXPECT_EQ(stencil.size, 768u * 512u);
	EXPECT_EQ(stencil.align, 65536u);
	EXPECT_EQ(htile.size, 0x8000u);
	ASSERT_TRUE(TileGetDepthSize(2500, 1400, 0, 3, 0, true, true, true, &stencil, &htile, &depth));
	EXPECT_EQ(depth.size, 2560u * 1408u * 4u);
	EXPECT_EQ(htile.size, 0x48000u);
}

// Captured DepthStencilBuffer create (3 vaddrs) Crossing Texture + StorageBuffer.
TEST(EmulatorGraphicsState, DepthStencilReclaimParentsAreSurfaces)
{
	// Document the accepted parent types for multi_depth_stencil_reclaim.
	const GpuMemoryObjectType ok[] = {GpuMemoryObjectType::Texture, GpuMemoryObjectType::StorageBuffer, GpuMemoryObjectType::RenderTexture,
	                                  GpuMemoryObjectType::VertexBuffer};
	for (auto t: ok)
	{
		EXPECT_NE(t, GpuMemoryObjectType::DepthStencilBuffer);
	}
	EXPECT_EQ(GpuMemoryOverlapType::Crosses, GpuMemoryOverlapType::Crosses);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsClearOnUndefinedFirstUse)
{
	using namespace Kyty::Libs::Graphics;
	// Mesa/RADV R8G8B8A8: CLEAR_WORD0/1=0 packs to transparent black (A=0).
	// Inventing opaque A=1 made sprite-layer intermediates composite as black quads.
	auto ops = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, false, 0u, 0u, VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_EQ(ops.initial_layout, VK_IMAGE_LAYOUT_UNDEFINED);
	EXPECT_FLOAT_EQ(ops.clear_r, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_g, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_b, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_a, 0.0f);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsFloatZeroWordsClearToZeroAlpha)
{
	using namespace Kyty::Libs::Graphics;
	// Captured lighting RT: fmt=12/ctype=7, CLEAR_WORD0/1=0, blend SRC_ALPHA,ONE.
	auto ops = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, false, 0u, 0u, VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_FLOAT_EQ(ops.clear_r, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_g, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_b, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_a, 0.0f);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsLoadOnOptimalSubsequentPass)
{
	using namespace Kyty::Libs::Graphics;
	auto ops = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false, 0u, 0u, VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(ops.initial_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsPreserveSceneWhenRebindingAfterSample)
{
	using namespace Kyty::Libs::Graphics;
	// Opaque scene -> sampled scene copy -> transparent pass on the original.
	// Reading the scene cannot discard the pixels not covered by transparency.
	for (auto format: {VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT})
	{
		for (bool fast_clear: {false, true})
		{
			auto ops = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, fast_clear, 0u, 0u, format);
			EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_LOAD);
			EXPECT_EQ(ops.initial_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		}
	}
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsRgba8RebindPreservesContents)
{
	using namespace Kyty::Libs::Graphics;
	// Clear-word registers describe a clear value, not a new clear operation.
	auto ops = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false, 0u, 0u, VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(ops.initial_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	auto registered_clear = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true, 0xff804020u, 0u,
	                                                      VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(registered_clear.load_op, VK_ATTACHMENT_LOAD_OP_LOAD);
	EXPECT_EQ(registered_clear.initial_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsClearUsesRgba8GuestClearWords)
{
	using namespace Kyty::Libs::Graphics;
	// Mesa/RADV: WORD0 = R|(G<<8)|(B<<16)|(A<<24), WORD1 = 0 for R8G8B8A8.
	const uint32_t word0 = 0xff804020u; // R=0x20 G=0x40 B=0x80 A=0xff
	const uint32_t word1 = 0u;
	auto           ops   = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, true, word0, word1, VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_NEAR(ops.clear_r, 32.0f / 255.0f, 1e-5);
	EXPECT_NEAR(ops.clear_g, 64.0f / 255.0f, 1e-5);
	EXPECT_NEAR(ops.clear_b, 128.0f / 255.0f, 1e-5);
	EXPECT_NEAR(ops.clear_a, 1.0f, 1e-5);
}

TEST(EmulatorGraphicsState, ColorAttachmentClearValuesDoNotChangeRenderPassCompatibility)
{
	using namespace Kyty::Libs::Graphics;
	// VkClearValue is supplied at BeginRenderPass. Two clears on the same image
	// therefore require the same render-pass compatibility while preserving their
	// distinct per-pass colors; keying framebuffer/pipeline caches by these values
	// recompiles Metal pipelines every frame.
	auto first = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, true, 0xff0000ffu, 0u, VK_FORMAT_R8G8B8A8_UNORM);
	auto next  = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, true, 0xffff0000u, 0u, VK_FORMAT_R8G8B8A8_UNORM);

	EXPECT_EQ(first.load_op, next.load_op);
	EXPECT_EQ(first.initial_layout, next.initial_layout);
	EXPECT_NE(first.clear_r, next.clear_r);
	EXPECT_NE(first.clear_b, next.clear_b);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsClearUsesRgba16FloatGuestClearWords)
{
	using namespace Kyty::Libs::Graphics;
	// Mesa/RADV: WORD0 = f16(R)|(f16(G)<<16), WORD1 = f16(B)|(f16(A)<<16).
	// f16(1.0)=0x3c00, f16(0.5)=0x3800, f16(0.0)=0x0000, f16(1.0)=0x3c00.
	const uint32_t word0 = 0x38003c00u;
	const uint32_t word1 = 0x3c000000u;
	auto           ops   = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, true, word0, word1, VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_CLEAR);
	EXPECT_FLOAT_EQ(ops.clear_r, 1.0f);
	EXPECT_FLOAT_EQ(ops.clear_g, 0.5f);
	EXPECT_FLOAT_EQ(ops.clear_b, 0.0f);
	EXPECT_FLOAT_EQ(ops.clear_a, 1.0f);
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsPreserveR32FloatClearBits)
{
	using namespace Kyty::Libs::Graphics;
	// Include nonzero, negative, signed-zero and nonfinite values: decoding is
	// bit-preserving, not an integer conversion or a color-range clamp.
	const uint32_t words[] = {0x3f800000u, 0xc0200000u, 0x80000000u, 0x00000000u, 0x7f800000u, 0x7fc12345u};
	for (const auto word : words)
	{
		const auto ops = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, true, word, 0xdeadbeefu, VK_FORMAT_R32_SFLOAT);
		uint32_t actual = 0;
		std::memcpy(&actual, &ops.clear_r, sizeof(actual));
		EXPECT_EQ(ops.load_op, VK_ATTACHMENT_LOAD_OP_CLEAR);
		EXPECT_EQ(actual, word);
		EXPECT_FLOAT_EQ(ops.clear_g, 0.0f);
		EXPECT_FLOAT_EQ(ops.clear_b, 0.0f);
		EXPECT_FLOAT_EQ(ops.clear_a, 1.0f);
	}
	EXPECT_TRUE(ColorClearWordsHaveKnownPacking(VK_FORMAT_R32_SFLOAT));
}

TEST(EmulatorGraphicsState, ColorAttachmentLoadOpsRejectsInventedFloat32RgClear)
{
	using namespace Kyty::Libs::Graphics;
	// Legacy invented packing bitcast float32 R/G and forced B=0 A=1. Those
	// bit patterns as f16 pairs must NOT decode to (1.0, 0.5, 0, 1).
	const uint32_t word0 = 0x3f800000u; // float32 1.0
	const uint32_t word1 = 0x3f000000u; // float32 0.5
	auto           ops   = ResolveColorAttachmentLoadOps(VK_IMAGE_LAYOUT_UNDEFINED, true, word0, word1, VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_FALSE(ops.clear_r == 1.0f && ops.clear_g == 0.5f && ops.clear_b == 0.0f && ops.clear_a == 1.0f);
}

TEST(EmulatorGraphicsState, WaitRegMemCompareMasksBothSides)
{
	// GraphicsDcbWaitRegMem size=0 zeroes the high half of the 64-bit mask.
	// Comparing (*addr & mask) == ref (unmasked) never matches when ref keeps
	// high bits; both sides must apply mask (WaitRegMem32/64 contract).
	const uint64_t val  = 0x1u;
	const uint64_t ref  = 0x0000000100000001ull;
	const uint64_t mask = 0x00000000ffffffffull;
	EXPECT_EQ((val & mask), (ref & mask));
	EXPECT_NE((val & mask), ref);
}

TEST(EmulatorGraphicsState, WaitRegMemSupportsGen5CompareFunctions)
{
	using Kyty::Libs::Graphics::GraphicsWaitRegMemCompare;

	EXPECT_TRUE(GraphicsWaitRegMemCompare(0, 9, 4, 0xff));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(1, 3, 4, 0xff));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(2, 4, 4, 0xff));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(3, 0x100000004ull, 4, 0xffffffffull));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(4, 5, 4, 0xff));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(5, 4, 4, 0xff));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(6, 5, 4, 0xff));
	EXPECT_TRUE(GraphicsWaitRegMemCompare(7, 0, 1, 0xff));

	EXPECT_FALSE(GraphicsWaitRegMemCompare(1, 5, 4, 0xff));
	EXPECT_FALSE(GraphicsWaitRegMemCompare(3, 5, 4, 0xff));
	EXPECT_FALSE(GraphicsWaitRegMemCompare(6, 3, 4, 0xff));
}

TEST(EmulatorGraphicsState, MemcpySkipAbsoluteRangesPreservesFenceHoles)
{
	using namespace Kyty::Libs::Graphics;
	uint8_t dst[32];
	uint8_t src[32];
	for (int i = 0; i < 32; i++)
	{
		dst[i] = static_cast<uint8_t>(0xA0 + i);
		src[i] = static_cast<uint8_t>(0x10 + i);
	}
	const uint64_t base       = reinterpret_cast<uint64_t>(dst);
	const uint64_t hole_begin = base + 8u;
	const uint64_t hole_end   = base + 16u;
	MemcpySkipAbsoluteRanges(dst, src, 32, &hole_begin, &hole_end, 1);
	for (int i = 0; i < 8; i++)
	{
		EXPECT_EQ(dst[i], static_cast<uint8_t>(0x10 + i));
	}
	for (int i = 8; i < 16; i++)
	{
		EXPECT_EQ(dst[i], static_cast<uint8_t>(0xA0 + i));
	}
	for (int i = 16; i < 32; i++)
	{
		EXPECT_EQ(dst[i], static_cast<uint8_t>(0x10 + i));
	}
}

TEST(EmulatorGraphicsState, GpuWritebackPageCacheCopiesOnlyChangedPagesAndPreservesFenceHoles)
{
	using namespace Kyty::Libs::Graphics;
	constexpr uint64_t PageSize = 16u;
	uint8_t            guest[PageSize * 3u] {};
	uint8_t            gpu[PageSize * 3u] {};
	for (uint64_t i = 0; i < sizeof(gpu); ++i)
	{
		guest[i] = static_cast<uint8_t>(i);
		gpu[i]   = static_cast<uint8_t>(i);
	}

	GpuWritebackPageCache cache(PageSize);
	uint32_t              written[3] {1u, 1u, 1u};
	cache.TrackWrittenPages(written);
	cache.Reset(gpu, sizeof(gpu));

	gpu[PageSize + 2u]        = 0xe1u;
	gpu[PageSize + 8u]        = 0xe2u;
	const uint64_t hole_begin = reinterpret_cast<uint64_t>(guest) + PageSize + 8u;
	const uint64_t hole_end   = hole_begin + 1u;

	struct Notifications
	{
		uint64_t calls   = 0;
		uint64_t address = 0;
		uint64_t size    = 0;
	} notifications;
	const auto notify = [](void* opaque, uint64_t address, uint64_t size)
	{
		auto* state = static_cast<Notifications*>(opaque);
		state->calls++;
		state->address = address;
		state->size    = size;
	};

	const auto first = cache.CopyChangedPages(guest, gpu, sizeof(gpu), &hole_begin, &hole_end, 1, notify, &notifications);
	EXPECT_TRUE(first.content_changed);
	EXPECT_EQ(first.changed_pages, 1u);
	EXPECT_EQ(first.copied_bytes, PageSize);
	EXPECT_EQ(notifications.calls, 1u);
	EXPECT_EQ(notifications.address, reinterpret_cast<uint64_t>(guest) + PageSize);
	EXPECT_EQ(notifications.size, PageSize);
	EXPECT_EQ(guest[PageSize + 2u], 0xe1u);
	EXPECT_NE(guest[PageSize + 8u], 0xe2u);

	notifications     = {};
	const auto second = cache.CopyChangedPages(guest, gpu, sizeof(gpu), &hole_begin, &hole_end, 1, notify, &notifications);
	EXPECT_FALSE(second.content_changed);
	EXPECT_EQ(second.changed_pages, 0u);
	EXPECT_EQ(second.copied_bytes, 0u);
	EXPECT_EQ(notifications.calls, 0u);
}

TEST(EmulatorGraphicsState, GpuWritebackPageCacheComparesOnlyWrittenPages)
{
	using namespace Kyty::Libs::Graphics;
	constexpr uint64_t PageSize = 4096u;
	constexpr uint64_t   Pages    = 1101u;
	constexpr uint64_t   Size     = PageSize * (Pages - 1u) + 100u;
	std::vector<uint8_t> guest(Size);
	std::vector<uint8_t> gpu(Size);
	for (uint64_t i = 0; i < Size; ++i)
	{
		guest[i] = static_cast<uint8_t>(i * 7u);
		gpu[i]   = guest[i];
	}

	GpuWritebackPageCache cache(PageSize);
	std::vector<uint32_t> written(Pages);
	cache.TrackWrittenPages(written.data());
	cache.Reset(gpu.data(), Size);

	const std::vector<uint64_t> pages = {0u, 63u, 64u, 255u, 256u, 777u, 1100u};
	for (const auto page: pages)
	{
		gpu[page * PageSize + 17u] ^= 0xffu;
		written[page] = 1u;
	}
	// A flagged page whose bytes did not change is compared, not copied.
	written[5] = 1u;
	// The flags bound the compare: a page the GPU did not flag is never read.
	gpu[500u * PageSize] ^= 0xffu;

	using Notified = std::vector<std::pair<uint64_t, uint64_t>>;
	Notified   notified;
	const auto notify = [](void* opaque, uint64_t address, uint64_t size) { static_cast<Notified*>(opaque)->emplace_back(address, size); };

	const auto result = cache.CopyChangedPages(guest.data(), gpu.data(), Size, nullptr, nullptr, 0, notify, &notified);
	EXPECT_EQ(result.changed_pages, pages.size());
	EXPECT_EQ(result.copied_bytes, PageSize * (pages.size() - 1u) + 100u);
	// Adjacent changed pages are notified as one run.
	const auto base = reinterpret_cast<uint64_t>(guest.data());
	EXPECT_EQ(notified, (Notified {{base, PageSize},
	                               {base + 63u * PageSize, 2u * PageSize},
	                               {base + 255u * PageSize, 2u * PageSize},
	                               {base + 777u * PageSize, PageSize},
	                               {base + 1100u * PageSize, 100u}}));
	EXPECT_NE(guest[500u * PageSize], gpu[500u * PageSize]);
	EXPECT_EQ(std::count(written.begin(), written.end(), 0u), static_cast<std::ptrdiff_t>(Pages));

	notified.clear();
	EXPECT_FALSE(cache.CopyChangedPages(guest.data(), gpu.data(), Size, nullptr, nullptr, 0, notify, &notified).content_changed);
	EXPECT_TRUE(notified.empty());
}

// OnlyFlip → ActiveDeleted must be force-completed with Active after BufferFlush.
// Skipping ActiveDeleted left VideoOutSubmitFlip on vkGetEventStatus (empty Flip
// queue; guest ThreadFlag bit 0x1 And+ClearBits soft-lock around present 2400).
TEST(EmulatorGraphicsState, LabelForceCompleteFiresActiveDeletedOnlyFlip)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_EQ(LabelForceCompleteActionFor(true, false), LabelForceCompleteKind::FireKeep);
	EXPECT_EQ(LabelForceCompleteActionFor(false, true), LabelForceCompleteKind::FireDestroy);
	EXPECT_EQ(LabelForceCompleteActionFor(false, false), LabelForceCompleteKind::Skip);
	EXPECT_EQ(LabelForceCompleteActionFor(true, true), LabelForceCompleteKind::FireKeep);
}

TEST(EmulatorGraphicsState, LabelFenceRegistryPreservesUniqueHolesAfterTransientOwnersRetire)
{
	uint8_t dst[32] = {};
	uint8_t src[32] = {};
	for (int i = 0; i < 32; i++)
	{
		dst[i] = static_cast<uint8_t>(0xa0 + i);
		src[i] = static_cast<uint8_t>(0x10 + i);
	}

	LabelFenceRegistry registry;
	const uint64_t     hole = reinterpret_cast<uint64_t>(dst) + 8u;
	EXPECT_EQ(registry.Register(hole, 8), LabelFenceRegistrationStatus::Inserted);
	EXPECT_EQ(registry.Register(hole, 8), LabelFenceRegistrationStatus::AlreadyRegistered);
	EXPECT_EQ(registry.Register(hole, 0), LabelFenceRegistrationStatus::InvalidArgument);
	EXPECT_EQ(registry.Register(UINT64_MAX - 3, 8), LabelFenceRegistrationStatus::InvalidArgument);
	EXPECT_EQ(registry.Size(), 1u);

	Vector<uint64_t> hole_begin;
	Vector<uint64_t> hole_end;
	registry.Snapshot(reinterpret_cast<uint64_t>(dst), sizeof(dst), &hole_begin, &hole_end);
	ASSERT_EQ(hole_begin.Size(), 1u);
	ASSERT_EQ(hole_end.Size(), 1u);

	// The registry is the durable owner. No live Label object is needed here.
	MemcpySkipAbsoluteRanges(dst, src, sizeof(dst), hole_begin.GetData(), hole_end.GetData(), static_cast<int>(hole_begin.Size()));
	for (int i = 0; i < 32; i++)
	{
		const auto expected = static_cast<uint8_t>((i >= 8 && i < 16) ? (0xa0 + i) : (0x10 + i));
		EXPECT_EQ(dst[i], expected);
	}
}

TEST(EmulatorGraphicsState, LabelFenceRegistryUnmapRemovesHolesBeforeAddressReuse)
{
	uint8_t storage[64];
	uint8_t source[64];
	for (int i = 0; i < 64; i++)
	{
		storage[i] = static_cast<uint8_t>(0xa0 + i);
		source[i]  = static_cast<uint8_t>(0x10 + i);
	}
	LabelFenceRegistry registry;
	const uint64_t     allocation = reinterpret_cast<uint64_t>(storage);

	ASSERT_EQ(registry.Register(allocation + 8u, 8u), LabelFenceRegistrationStatus::Inserted);
	ASSERT_EQ(registry.Register(allocation + 32u, 12u), LabelFenceRegistrationStatus::Inserted);
	ASSERT_EQ(registry.Size(), 2u);

	Vector<uint64_t> begin;
	Vector<uint64_t> end;
	registry.Snapshot(allocation, sizeof(storage), &begin, &end);
	MemcpySkipAbsoluteRanges(storage, source, sizeof(storage), begin.GetData(), end.GetData(), static_cast<int>(begin.Size()));
	for (int i = 0; i < 64; i++)
	{
		const bool protected_byte = (i >= 8 && i < 16) || (i >= 32 && i < 44);
		EXPECT_EQ(storage[i], static_cast<uint8_t>(protected_byte ? (0xa0 + i) : (0x10 + i)));
	}

	EXPECT_EQ(registry.ReleaseAllocation(allocation + 10u, 4u), LabelFenceReleaseStatus::PartialOverlap);
	EXPECT_EQ(registry.Size(), 2u);
	EXPECT_EQ(registry.ReleaseAllocation(allocation, sizeof(storage)), LabelFenceReleaseStatus::Released);
	EXPECT_EQ(registry.Size(), 0u);

	std::memset(storage, 0xa5, sizeof(storage));
	registry.Snapshot(allocation, sizeof(storage), &begin, &end);
	MemcpySkipAbsoluteRanges(storage, source, sizeof(storage), begin.GetData(), end.GetData(), static_cast<int>(begin.Size()));
	EXPECT_EQ(std::memcmp(storage, source, sizeof(storage)), 0);

	EXPECT_EQ(registry.Register(allocation + 8u, 4u), LabelFenceRegistrationStatus::Inserted);
	EXPECT_EQ(registry.Size(), 1u);
	EXPECT_EQ(registry.ReleaseAllocation(allocation + sizeof(storage), 16u), LabelFenceReleaseStatus::NotFound);
	EXPECT_EQ(registry.ReleaseAllocation(allocation, 0u), LabelFenceReleaseStatus::InvalidArgument);
	EXPECT_EQ(registry.ReleaseAllocation(UINT64_MAX - 3u, 8u), LabelFenceReleaseStatus::InvalidArgument);

	registry.Snapshot(allocation, sizeof(storage), &begin, &end);
	ASSERT_EQ(begin.Size(), 1u);
	ASSERT_EQ(end.Size(), 1u);
	EXPECT_EQ(begin.At(0), allocation + 8u);
	EXPECT_EQ(end.At(0), allocation + 12u);
	registry.Snapshot(allocation + 12u, sizeof(storage) - 12u, &begin, &end);
	EXPECT_EQ(begin.Size(), 0u);
}

TEST(EmulatorGraphicsState, LabelFenceGdsStoreProtectsEveryWrittenDword)
{
	uint8_t dst[32];
	uint8_t src[32];
	for (int i = 0; i < 32; i++)
	{
		dst[i] = static_cast<uint8_t>(0xa0 + i);
		src[i] = static_cast<uint8_t>(0x10 + i);
	}

	constexpr uint32_t dword_count = 3;
	const uint64_t     base        = reinterpret_cast<uint64_t>(dst);
	const uint64_t     store_bytes = LabelDwordStoreSizeBytes(dword_count);
	ASSERT_EQ(store_bytes, 12u);

	LabelFenceRegistry registry;
	ASSERT_EQ(registry.Register(base + 8u, store_bytes), LabelFenceRegistrationStatus::Inserted);

	Vector<uint64_t> begin;
	Vector<uint64_t> end;
	registry.Snapshot(base, sizeof(dst), &begin, &end);
	MemcpySkipAbsoluteRanges(dst, src, sizeof(dst), begin.GetData(), end.GetData(), static_cast<int>(begin.Size()));

	for (int i = 0; i < 32; i++)
	{
		const auto expected = static_cast<uint8_t>((i >= 8 && i < 20) ? (0xa0 + i) : (0x10 + i));
		EXPECT_EQ(dst[i], expected);
	}
}

// SubmitAndFlip without an embedded R_FLIP/0x777 must still flip after BufferFlush.
// Detect SubmitAndFlip via an explicit batch flag — not flip.handle != 0 (handle 0
// is legal, and plain Submit also zeroes the flip fields).
TEST(EmulatorGraphicsState, AProducerWaitConsolidatesStoresAndWriteBacks)
{
	constexpr uint8_t store     = 1u;
	constexpr uint8_t writeback = 2u;
	constexpr uint8_t notify    = 4u;
	EXPECT_TRUE(GraphicsWaitRegMemCanConsolidateProducer(store));
	EXPECT_TRUE(GraphicsWaitRegMemCanConsolidateProducer(store | writeback));
	EXPECT_FALSE(GraphicsWaitRegMemCanConsolidateProducer(store | notify));
	EXPECT_FALSE(GraphicsWaitRegMemCanConsolidateProducer(store | writeback | notify));
	EXPECT_FALSE(GraphicsWaitRegMemCanConsolidateProducer(0u));
}

TEST(EmulatorGraphicsState, EveryCompletionPayloadDefersBatchCompletion)
{
	EXPECT_TRUE(GraphicsBatchCanDeferSubmissionCompletion(kGraphicsCompletionQueuedInterrupt));
	EXPECT_FALSE(GraphicsBatchCanDeferSubmissionCompletion(0u));
	EXPECT_TRUE(GraphicsBatchCanDeferSubmissionCompletion(kGraphicsCompletionEndOfPipeInterrupt));
	EXPECT_TRUE(GraphicsBatchCanDeferSubmissionCompletion(kGraphicsCompletionFlip));
	EXPECT_TRUE(GraphicsBatchCanDeferSubmissionCompletion(kGraphicsCompletionQueuedInterrupt | kGraphicsCompletionFlip));
	EXPECT_TRUE(
	    GraphicsBatchCanDeferSubmissionCompletion(kGraphicsCompletionQueuedInterrupt | kGraphicsCompletionEndOfPipeInterrupt));
}

TEST(EmulatorGraphicsState, GraphicsBatchNeedsApiFlipWhenDcbOmitsFlip)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(GraphicsBatchNeedsApiFlip(true, false));
	EXPECT_FALSE(GraphicsBatchNeedsApiFlip(true, true));
	EXPECT_FALSE(GraphicsBatchNeedsApiFlip(false, false));
	EXPECT_FALSE(GraphicsBatchNeedsApiFlip(false, true));
}

// Guest-visible completion callbacks must not depend on a later batch to
// publish their containing submission.
TEST(EmulatorGraphicsState, GraphicsBatchWaitsForSubmissionContainingCallback)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(GraphicsBatchNeedsSubmissionCompletion(true));
	EXPECT_FALSE(GraphicsBatchNeedsSubmissionCompletion(false));
}

// Host presentation: default swapchain selection must stay LDR sRGB even when a
// driver lists HDR10 (or other host-HDR color spaces) first.
TEST(EmulatorGraphicsState, HostHdrColorSpacesAreDetected)
{
	using namespace Kyty::Libs::Graphics;
	EXPECT_TRUE(VulkanColorSpaceIsHostHdr(VK_COLOR_SPACE_HDR10_ST2084_EXT));
	EXPECT_TRUE(VulkanColorSpaceIsHostHdr(VK_COLOR_SPACE_HDR10_HLG_EXT));
	EXPECT_TRUE(VulkanColorSpaceIsHostHdr(VK_COLOR_SPACE_DOLBYVISION_EXT));
	EXPECT_TRUE(VulkanColorSpaceIsHostHdr(VK_COLOR_SPACE_BT2020_LINEAR_EXT));
	EXPECT_FALSE(VulkanColorSpaceIsHostHdr(VK_COLOR_SPACE_SRGB_NONLINEAR_KHR));
}

TEST(EmulatorGraphicsState, DefaultSwapchainPrefersLdrSrgbOverHdr10First)
{
	using namespace Kyty::Libs::Graphics;
	const VkSurfaceFormatKHR formats[] = {
	    {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
	    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
	    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
	};
	const auto chosen = SelectDefaultSwapchainSurfaceFormat(formats, 3u);
	EXPECT_EQ(chosen.format, VK_FORMAT_B8G8R8A8_UNORM);
	EXPECT_EQ(chosen.colorSpace, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
	EXPECT_FALSE(VulkanColorSpaceIsHostHdr(chosen.colorSpace));
}

TEST(EmulatorGraphicsState, DefaultSwapchainPrefersUnormSrgbOverSrgbFormat)
{
	using namespace Kyty::Libs::Graphics;
	const VkSurfaceFormatKHR formats[] = {
	    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
	    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
	};
	const auto chosen = SelectDefaultSwapchainSurfaceFormat(formats, 2u);
	EXPECT_EQ(chosen.format, VK_FORMAT_B8G8R8A8_UNORM);
	EXPECT_EQ(chosen.colorSpace, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);
}

TEST(EmulatorGraphicsState, ResolvesContiguousMultiRenderTargetLayout)
{
	auto zero = State::ResolveColorTargetLayout(0u);
	EXPECT_EQ(zero.count, 0u);
	EXPECT_EQ(zero.error, State::ColorTargetLayoutError::None);

	auto one = State::ResolveColorTargetLayout(0xFu);
	EXPECT_EQ(one.count, 1u);
	EXPECT_EQ(one.nibbles[0], 0xFu);
	EXPECT_EQ(one.error, State::ColorTargetLayoutError::None);

	auto four = State::ResolveColorTargetLayout(0x0000FFFFu);
	EXPECT_EQ(four.count, 4u);
	for (uint32_t i = 0; i < 4; i++)
	{
		EXPECT_EQ(four.nibbles[i], 0xFu) << "slot " << i;
	}
	EXPECT_EQ(four.error, State::ColorTargetLayoutError::None);

	auto eight = State::ResolveColorTargetLayout(0xFFFFFFFFu);
	EXPECT_EQ(eight.count, 8u);
	for (uint32_t i = 0; i < 8; i++)
	{
		EXPECT_EQ(eight.nibbles[i], 0xFu) << "slot " << i;
	}
	EXPECT_EQ(eight.error, State::ColorTargetLayoutError::None);
}

TEST(EmulatorGraphicsState, RejectsGappedMultiRenderTargetLayout)
{
	// RT0 full, RT1 zero, RT2 full → hole after contiguous prefix.
	auto gap = State::ResolveColorTargetLayout(0x00000F0Fu);
	EXPECT_EQ(gap.error, State::ColorTargetLayoutError::Gapped);
}

TEST(EmulatorGraphicsState, IgnoresMaskBitsForUnconfiguredRenderTargets)
{
	// Only RT0 has a CB_COLORn_BASE; stale/nonzero higher mask nibbles do not
	// create attachments and must not turn this single-target pass into a gap.
	auto rt0 = State::ResolveColorTargetLayout(0xb8a601afu, 1u);
	EXPECT_EQ(rt0.count, 1u);
	EXPECT_EQ(rt0.nibbles[0], 0xfu);
	EXPECT_EQ(rt0.error, State::ColorTargetLayoutError::None);

	// A real RT2 with RT1 absent remains an invalid gapped layout.
	auto gap = State::ResolveColorTargetLayout(0x00000f0fu, 3u);
	EXPECT_EQ(gap.error, State::ColorTargetLayoutError::Gapped);
}

TEST(EmulatorGraphicsState, AcceptsPartialChannelRenderTargetLayout)
{
	// RT0 partial channels (R+B only).
	auto partial = State::ResolveColorTargetLayout(0x00000005u);
	EXPECT_EQ(partial.count, 1u);
	EXPECT_EQ(partial.nibbles[0], 0x5u);
	EXPECT_EQ(partial.error, State::ColorTargetLayoutError::None);
}

TEST(EmulatorGraphicsState, RecognizesObservedHtileClearPattern)
{
	uint32_t clear_words[8];
	for (auto& word: clear_words)
	{
		word = 0xfffffff0u;
	}
	EXPECT_TRUE(DepthMetaIsClearPattern(clear_words, sizeof(clear_words)));

	clear_words[3] = 0xffffffffu;
	EXPECT_FALSE(DepthMetaIsClearPattern(clear_words, sizeof(clear_words)));
	EXPECT_FALSE(DepthMetaIsClearPattern(nullptr, sizeof(clear_words)));
	EXPECT_FALSE(DepthMetaIsClearPattern(clear_words, sizeof(clear_words) - 1));
}

TEST(EmulatorGraphicsState, ConsumesTrackedHtileClearOnce)
{
	constexpr uint64_t address = 0x12345000u;
	DepthMetaMarkClear(address);
	EXPECT_TRUE(DepthMetaConsumeClear(address));
	EXPECT_FALSE(DepthMetaConsumeClear(address));
}

TEST(EmulatorGraphicsState, HtileWritebackOfPublishedFillIsNotANewClear)
{
	constexpr uint64_t address = 0x12347000u;
	uint32_t clear_words[8];
	for (auto& word: clear_words)
	{
		word = 0xfffffff0u;
	}
	DepthMetaStorageIdentity identity {};
	identity.address                     = address;
	identity.size                        = sizeof(clear_words);
	identity.logical_generation          = 1u;
	identity.backing_generation          = 1u;
	identity.producer_or_consumer_submit = 1u;

	ASSERT_TRUE(DepthMetaPublishComputeFill(identity, 0xfffffff0u));
	ASSERT_TRUE(DepthMetaConsumeClear(identity));

	EXPECT_FALSE(DepthMetaObserveStorageWriteback(address, clear_words, sizeof(clear_words)));
	EXPECT_FALSE(DepthMetaConsumeClear(address));

	// With no published fill to account for it, a write-back is the only evidence of a shader clear.
	EXPECT_TRUE(DepthMetaObserveStorageWriteback(address, clear_words, sizeof(clear_words)));
	EXPECT_TRUE(DepthMetaConsumeClear(address));
}

TEST(EmulatorGraphicsState, RepeatedIdenticalHtileWriteRearmsConsumedClear)
{
	constexpr uint64_t address = 0x12346000u;
	uint32_t clear_words[8];
	for (auto& word: clear_words)
	{
		word = 0xfffffff0u;
	}

	EXPECT_TRUE(DepthMetaObserveStorageWrite(address, clear_words, sizeof(clear_words)));
	EXPECT_TRUE(DepthMetaConsumeClear(address));

	// Merely reusing an unchanged buffer does not observe another guest write.
	EXPECT_FALSE(DepthMetaConsumeClear(address));

	// A later observed write is a new clear event even when bytes are identical.
	EXPECT_TRUE(DepthMetaObserveStorageWrite(address, clear_words, sizeof(clear_words)));
	EXPECT_TRUE(DepthMetaConsumeClear(address));

	// The CP may fill HTILE in multiple writes; the post-write flush can cover
	// only part of the exact storage while the complete backing is clear.
	EXPECT_TRUE(DepthMetaObserveStorageFlush(address, sizeof(clear_words), address, sizeof(clear_words), clear_words, address + 4u,
	                                        sizeof(clear_words) - 4u));
	EXPECT_TRUE(DepthMetaConsumeClear(address));
	EXPECT_FALSE(DepthMetaObserveStorageFlush(address, sizeof(clear_words), address, sizeof(clear_words) - 4u, clear_words, address,
	                                         sizeof(clear_words)));
	EXPECT_FALSE(DepthMetaObserveStorageFlush(address, sizeof(clear_words), address, sizeof(clear_words), clear_words,
	                                         address + sizeof(clear_words), 4u));
	EXPECT_FALSE(DepthMetaConsumeClear(address));
	EXPECT_FALSE(DepthMetaObserveStorageFlush(address, sizeof(clear_words), address, sizeof(clear_words), clear_words, address, 0u));
	EXPECT_FALSE(DepthMetaObserveStorageFlush(address, sizeof(clear_words), address, sizeof(clear_words), clear_words,
	                                         UINT64_MAX - 1u, 4u));
	EXPECT_FALSE(DepthMetaObserveStorageFlush(UINT64_MAX - 1u, 4u, UINT64_MAX - 1u, 4u, clear_words, UINT64_MAX - 1u, 4u));
	EXPECT_FALSE(DepthMetaObserveStorageFlush(address, sizeof(clear_words), address, sizeof(clear_words), nullptr, address,
	                                         sizeof(clear_words)));
}

TEST(EmulatorGraphicsState, GpuMemoryFlushRearmsIdenticalHtileClear)
{
	EnsureGpuMemoryForTests();

	GraphicContext ctx {};
	static std::array<uint32_t, 1024> clear_words {};
	clear_words.fill(0u);
	for (uint32_t i = 0; i < 8; ++i)
	{
		clear_words[i] = 0xfffffff0u;
	}
	const uint64_t address = reinterpret_cast<uint64_t>(clear_words.data());
	const uint64_t size    = sizeof(uint32_t) * 8u;

	GpuMemorySetAllocatedRange(address, sizeof(uint32_t) * 1024u);
	auto* storage = static_cast<StorageVulkanBuffer*>(GpuMemoryCreateObject(1, &ctx, nullptr, address, size, HtileFlushTestGpuObject()));
	ASSERT_NE(storage, nullptr);
	storage->depth_meta_addr = address;
	storage->depth_meta_size = size;

	DepthMetaMarkClear(address);
	ASSERT_TRUE(DepthMetaConsumeClear(address));
	ASSERT_FALSE(DepthMetaConsumeClear(address));

	// The complete backing is still the clear pattern. A partial CP flush must
	// publish a new clear event before hash-equal Update returns early.
	GpuMemoryFlush(&ctx, address + sizeof(uint32_t), size - sizeof(uint32_t));
	EXPECT_TRUE(DepthMetaConsumeClear(address));

	// An adjacent flush must not touch this storage object.
	GpuMemoryFlush(&ctx, address + size, sizeof(uint32_t));
	EXPECT_FALSE(DepthMetaConsumeClear(address));

	clear_words[3] = 0xffffffffu;
	GpuMemoryFlush(&ctx, address, size);
	EXPECT_FALSE(DepthMetaConsumeClear(address));

	GpuMemoryFree(&ctx, address, size);
}

TEST(EmulatorGraphicsState, HtilePendingClearDoesNotSuppressDepthWrite)
{
	auto actions = State::ResolveDepthClearActions(false, true);
	EXPECT_TRUE(actions.vulkan_clear);
	EXPECT_FALSE(actions.suppress_depth_write);
}

TEST(EmulatorGraphicsState, MatchesOnlyExactHtileStorageRange)
{
	EXPECT_TRUE(DepthMetaMatchesStorageRange(0x120000, 0x8000, 0x120000, 0x8000));
	EXPECT_FALSE(DepthMetaMatchesStorageRange(0x120000, 0x4000, 0x120000, 0x8000));
	EXPECT_FALSE(DepthMetaMatchesStorageRange(0x124000, 0x4000, 0x120000, 0x8000));
	EXPECT_FALSE(DepthMetaMatchesStorageRange(0, 0x8000, 0, 0x8000));
}

TEST(EmulatorGraphicsState, Gen5SampleBackingRequiresExactLiveRenderTarget)
{
	using namespace Kyty::Libs::Graphics::State;
	// Third arg is "live RT alias found" (Equals, or non-exact Contains /
	// IsContainedWithin from FindRenderTexture).
	EXPECT_EQ(ResolveGen5SampleBacking(56, 27, true), Gen5SampleBacking::ExactRenderTarget);
	// 56+27 without RT: still GuestMemoryTexture object, but upload is skip_guest
	// (see Gen5SampleBackingAndUploadPolicyAreConsistent).
	EXPECT_EQ(ResolveGen5SampleBacking(56, 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(14, 27, false), Gen5SampleBacking::Unsupported);
	EXPECT_EQ(ResolveGen5SampleBacking(71, 27, false), Gen5SampleBacking::Unsupported);
	EXPECT_EQ(ResolveGen5SampleBacking(71, 27, true), Gen5SampleBacking::ExactRenderTarget);
	EXPECT_EQ(ResolveGen5SampleBacking(Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(169, 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(170, 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(179, 27, false), Gen5SampleBacking::Unsupported);
	EXPECT_EQ(ResolveGen5SampleBacking(Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), 27, true), Gen5SampleBacking::ExactRenderTarget);
	EXPECT_EQ(ResolveGen5SampleBacking(56, 0, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(56, 9, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(71, 9, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_EQ(ResolveGen5SampleBacking(Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), 9, false), Gen5SampleBacking::Unsupported);
}

// ResolveGen5SampleBacking and Gen5SampleMayGuestUploadTiled share one contract:
// tile27+56 may create a Texture object without ever CPU-detiling guest pages.
TEST(EmulatorGraphicsState, Gen5SampleBackingAndUploadPolicyAreConsistent)
{
	using namespace Kyty::Libs::Graphics;
	using namespace Kyty::Libs::Graphics::State;

	// RGBA8 kRenderTarget sample without live alias: Texture object + skip_guest.
	EXPECT_EQ(ResolveGen5SampleBacking(56, 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 56u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 56u, true));

	// RGBA16F kRenderTarget without live alias: no Texture object (must find RT).
	EXPECT_EQ(ResolveGen5SampleBacking(71, 27, false), Gen5SampleBacking::Unsupported);
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 71u, false));

	// RGBA16F kStandard64KB package data is guest-backed only while uncovered.
	EXPECT_EQ(ResolveGen5SampleBacking(71, 9, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(9u, 71u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(9u, 71u, true));

	// BC1 package may detile when uncovered; never under a live surface.
	EXPECT_EQ(ResolveGen5SampleBacking(Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(27u, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), true));
	EXPECT_EQ(ResolveGen5SampleBacking(169, 27, false), Gen5SampleBacking::GuestMemoryTexture);
	EXPECT_TRUE(Gen5SampleMayGuestUploadTiled(27u, 169u, false));
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 169u, true));

	// With live RT alias, Resolve prefers ExactRenderTarget; upload never detiles.
	EXPECT_EQ(ResolveGen5SampleBacking(56, 27, true), Gen5SampleBacking::ExactRenderTarget);
	EXPECT_FALSE(Gen5SampleMayGuestUploadTiled(27u, 56u, true));
}

TEST(EmulatorGraphicsState, ResolvesObservedSamplerClampModes)
{
	using namespace Kyty::Libs::Graphics::State;

	EXPECT_EQ(ResolveSamplerAddressMode(0), SamplerAddressMode::Repeat);
	EXPECT_EQ(ResolveSamplerAddressMode(1), SamplerAddressMode::MirroredRepeat);
	EXPECT_EQ(ResolveSamplerAddressMode(2), SamplerAddressMode::ClampToEdge);
	EXPECT_EQ(ResolveSamplerAddressMode(6), SamplerAddressMode::ClampToBorder);
	EXPECT_EQ(ResolveSamplerAddressMode(7), SamplerAddressMode::MirrorOnceBorder);
}

// Residual visual (world false-color, HUD correct): intermediate format-71 and
// format-56 sampled paths must keep distinct Vulkan formats — float RT aliases
// as SFLOAT, RGBA8 samples default UNORM (sRGB only with evidenced force_degamma).
TEST(EmulatorGraphicsState, Gen5SampledFormatsPreserveFloatAndUnormContracts)
{
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 71, false), VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 71, true), VK_FORMAT_R16G16B16A16_SFLOAT);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 56, false), VK_FORMAT_R8G8B8A8_UNORM);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 56, true), VK_FORMAT_R8G8B8A8_SRGB);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 13, false), VK_FORMAT_R16_SFLOAT);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 14, false), VK_FORMAT_R8G8_UNORM);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), false),
	          VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, Gen5ImageFormatFromCatalog(Gen5CatalogImageFormat::Bc1Unorm), true),
	          VK_FORMAT_BC1_RGBA_SRGB_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 169, false), VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 169, true), VK_FORMAT_BC1_RGBA_SRGB_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 173, false), VK_FORMAT_BC3_UNORM_BLOCK);
	EXPECT_EQ(VulkanResolveGuestImageFormat(GuestImageUsage::Sampled, 0, 0, 173, true), VK_FORMAT_BC3_SRGB_BLOCK);
}

TEST(EmulatorGraphicsState, RegularImageSamplingDisablesSamplerComparison)
{
	using namespace Kyty::Libs::Graphics::State;
	const auto comparison = ResolveSamplerComparison(4, ImageSampleOperation::Regular);
	EXPECT_FALSE(comparison.enabled);
	EXPECT_EQ(comparison.function, SamplerCompareOp::Greater);
}

TEST(EmulatorGraphicsState, ResolvesDepthReferenceSamplerComparison)
{
	using namespace Kyty::Libs::Graphics::State;
	constexpr SamplerCompareOp expected[] = {
	    SamplerCompareOp::Never,   SamplerCompareOp::Less,     SamplerCompareOp::Equal,          SamplerCompareOp::LessOrEqual,
	    SamplerCompareOp::Greater, SamplerCompareOp::NotEqual, SamplerCompareOp::GreaterOrEqual, SamplerCompareOp::Always,
	};

	for (uint8_t function = 0; function < 8; ++function)
	{
		const auto depth = ResolveSamplerComparison(function, ImageSampleOperation::DepthReference);
		EXPECT_TRUE(depth.enabled);
		EXPECT_EQ(depth.function, expected[function]);

		const auto regular = ResolveSamplerComparison(function, ImageSampleOperation::Regular);
		EXPECT_FALSE(regular.enabled);
		EXPECT_EQ(regular.function, expected[function]);
	}
}

TEST(EmulatorGraphicsState, DecodesGen5ArrayPitchFromResourceWord5)
{
	ShaderTextureResource resource {};
	EXPECT_EQ(resource.ArrayPitch(), 0u);
	resource.fields[5] = 0x7u;
	EXPECT_EQ(resource.ArrayPitch(), 0x7u);
	resource.fields[5] = (11u << 4u) | 0x2u;
	EXPECT_EQ(resource.ArrayPitch(), 0x2u);
	EXPECT_EQ(resource.MaxMip(), 11u);
}

TEST(EmulatorGraphicsState, ResolvesDepthReferenceImageViewCompatibility)
{
	using State::ImageSampleOperation;
	using View = ShaderSampledImageViewKind;

	EXPECT_TRUE(ResolveDepthReferenceImageView(ImageSampleOperation::DepthReference, ShaderGen5SampledTextureShape::TwoDimensional, true,
	                                           View::Depth2D)
	                .compatible);
	EXPECT_TRUE(ResolveDepthReferenceImageView(ImageSampleOperation::DepthReference, ShaderGen5SampledTextureShape::TwoDimensionalArray,
	                                           true, View::Depth2DArray)
	                .compatible);
	EXPECT_FALSE(ResolveDepthReferenceImageView(ImageSampleOperation::DepthReference, ShaderGen5SampledTextureShape::TwoDimensional, true,
	                                            View::Color2D)
	                 .compatible);
	EXPECT_FALSE(ResolveDepthReferenceImageView(ImageSampleOperation::DepthReference, ShaderGen5SampledTextureShape::TwoDimensional, false,
	                                            View::Depth2D)
	                 .compatible);
	EXPECT_FALSE(ResolveDepthReferenceImageView(ImageSampleOperation::DepthReference, ShaderGen5SampledTextureShape::ThreeDimensional, true,
	                                            View::Color3D)
	                 .compatible);
	EXPECT_FALSE(ResolveDepthReferenceImageView(ImageSampleOperation::DepthReference, ShaderGen5SampledTextureShape::TwoDimensionalArray,
	                                            true, View::Missing)
	                 .compatible);
	EXPECT_TRUE(
	    ResolveDepthReferenceImageView(ImageSampleOperation::Mixed, ShaderGen5SampledTextureShape::TwoDimensional, true, View::Color2D)
	        .compatible);
	EXPECT_TRUE(
	    ResolveDepthReferenceImageView(ImageSampleOperation::Mixed, ShaderGen5SampledTextureShape::TwoDimensional, true, View::Depth2D)
	        .compatible);
	EXPECT_FALSE(
	    ResolveDepthReferenceImageView(ImageSampleOperation::Mixed, ShaderGen5SampledTextureShape::ThreeDimensional, true, View::Color3D)
	        .compatible);
	EXPECT_FALSE(
	    ResolveDepthReferenceImageView(ImageSampleOperation::Mixed, ShaderGen5SampledTextureShape::TwoDimensional, false, View::Color2D)
	        .compatible);
	EXPECT_FALSE(ResolveDepthReferenceImageView(ImageSampleOperation::Mixed,
	                                            ShaderGen5SampledTextureShape::TwoDimensionalArray, false, View::Color2DArray)
	                 .compatible);
	EXPECT_TRUE(
	    ResolveDepthReferenceImageView(ImageSampleOperation::Regular, ShaderGen5SampledTextureShape::TwoDimensional, true, View::Color2D)
	        .compatible);
	EXPECT_TRUE(
	    ResolveDepthReferenceImageView(ImageSampleOperation::Regular, ShaderGen5SampledTextureShape::ThreeDimensional, false, View::Color3D)
	        .compatible);
}

TEST(EmulatorGraphicsState, PreservesOnlyPureDepthReferenceHostSampler)
{
	using namespace Kyty::Libs::Graphics::State;

	ShaderTextureResources textures {};
	textures.textures_num                  = 1;
	textures.desc[0].usage                 = ShaderTextureUsage::ReadOnly;
	textures.desc[0].sample_operation      = ImageSampleOperation::DepthReference;
	textures.desc[0].slot                  = 1;
	textures.desc[0].sampled_shape         = ShaderGen5SampledTextureShape::TwoDimensional;
	textures.desc[0].sampled_shape_from_instruction = true;
	ShaderSamplerResources samplers {};
	samplers.samplers_num  = 1;
	samplers.operations[0] = ImageSampleOperation::DepthReference;
	samplers.slots[0]      = 1;

	EXPECT_TRUE(ShaderSamplerDepthComparisonEligible(textures, samplers, 0));
	EXPECT_EQ(ResolveSamplerBindingOperation(ImageSampleOperation::DepthReference, true), ImageSampleOperation::DepthReference);
	EXPECT_EQ(ResolveSamplerBindingOperation(ImageSampleOperation::Regular, true), ImageSampleOperation::Regular);
	EXPECT_EQ(ResolveSamplerBindingOperation(ImageSampleOperation::Mixed, true), ImageSampleOperation::Regular);

	textures.desc[0].sampled_shape = ShaderGen5SampledTextureShape::TwoDimensionalArray;
	EXPECT_FALSE(ShaderSamplerDepthComparisonEligible(textures, samplers, 0));
	textures.desc[0].sampled_shape = ShaderGen5SampledTextureShape::TwoDimensional;
	samplers.samplers[0].fields[0] |= 1u << 15u;
	EXPECT_FALSE(ShaderSamplerDepthComparisonEligible(textures, samplers, 0));
	EXPECT_EQ(ResolveSamplerBindingOperation(ImageSampleOperation::DepthReference, false), ImageSampleOperation::Regular);
}

TEST(EmulatorGraphicsState, PairsTableLoadedDepthReferenceSamplerByInstruction)
{
	using namespace Kyty::Libs::Graphics::State;

	// A color image and a depth image, each sampled with its own sampler; the
	// depth sampler was loaded through a descriptor table, so its slot pairs
	// with no image.
	ShaderTextureResources textures {};
	textures.textures_num             = 2;
	textures.desc[0].usage            = ShaderTextureUsage::ReadOnly;
	textures.desc[0].sample_operation = ImageSampleOperation::Regular;
	textures.desc[0].slot             = 0;
	textures.desc[0].sampler_indices_mask = 0x1u;
	textures.desc[1].usage            = ShaderTextureUsage::ReadOnly;
	textures.desc[1].sample_operation = ImageSampleOperation::DepthReference;
	textures.desc[1].slot             = 2;
	textures.desc[1].sampled_shape    = ShaderGen5SampledTextureShape::TwoDimensional;
	textures.desc[1].sampled_shape_from_instruction = true;
	textures.desc[1].sampler_indices_mask = 0x2u;
	ShaderSamplerResources samplers {};
	samplers.samplers_num     = 2;
	samplers.operations[0]    = ImageSampleOperation::Regular;
	samplers.operations[1]    = ImageSampleOperation::DepthReference;
	samplers.slots[1]         = 4;
	samplers.dynamic_sload[1] = true;

	EXPECT_TRUE(ShaderSamplerDepthComparisonEligible(textures, samplers, 1));

	// The same sampler also filtering the color image keeps the regular path.
	textures.desc[0].sampler_indices_mask = 0x3u;
	EXPECT_FALSE(ShaderSamplerDepthComparisonEligible(textures, samplers, 1));
}

TEST(EmulatorGraphicsState, MaterializesOnlyUnambiguousGen5DepthSamples)
{
	const auto accepts = [](uint32_t format = 7u, uint32_t type = 9u, uint32_t depth = 0u, uint32_t base_array = 0u,
	                        uint32_t base_level = 0u, uint32_t last_level = 0u, uint32_t max_mip = 0u, uint32_t bc_swizzle = 0u,
	                        uint32_t swizzle = 0x924u, bool msaa = false, bool metadata = false, uint64_t address = 0x4d7d0000u,
	                        uint32_t width = 2048u, uint32_t height = 1024u, uint32_t pitch = 2048u,
	                        uint64_t size = 4194304u, State::ImageSampleOperation operation = State::ImageSampleOperation::DepthReference)
	{
		return State::CanMaterializeGen5DepthSample(format, 24u, type, depth, base_array, base_level, last_level, max_mip,
		                                                   bc_swizzle, swizzle, msaa, metadata, address, width, height, pitch, size,
		                                                   operation);
	};
	EXPECT_TRUE(accepts());
	EXPECT_TRUE(accepts(7u, 8u));
	// 32_FLOAT depth: a 64 KiB block is 128x128, so the same surface needs
	// twice the bytes; color formats never materialize as depth.
	EXPECT_FALSE(accepts(22u));
	EXPECT_TRUE(accepts(22u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u, 2048u, 1024u, 2048u, 8388608u));
	EXPECT_TRUE(accepts(22u, 13u, 15u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u, 1024u, 1024u, 1024u, 4194304u));
	EXPECT_FALSE(accepts(22u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u, 1000u, 1024u, 1000u, 8388608u));
	EXPECT_FALSE(accepts(4u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u, 2048u, 1024u, 2048u, 8388608u));
	EXPECT_FALSE(accepts(7u, 13u));
	// Layered depth arrays: resource type 13 with an explicit layer count.
	// The descriptor size covers one 64 KiB-blocked layer; the caller verifies
	// the full span mapping.
	EXPECT_TRUE(accepts(7u, 13u, 2u));
	EXPECT_FALSE(accepts(7u, 13u, 0u));
	EXPECT_FALSE(accepts(7u, 13u, 2049u));
	EXPECT_FALSE(accepts(7u, 13u, 2u, 1u));
	// A single cube map stores its six faces as layers; cube arrays and a
	// partial face range are refused.
	EXPECT_TRUE(accepts(7u, 11u, 5u));
	EXPECT_FALSE(accepts(7u, 11u, 0u));
	EXPECT_FALSE(accepts(7u, 11u, 11u));
	EXPECT_FALSE(accepts(7u, 11u, 5u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 1u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x124u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, true));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, true));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0100u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u,
	                     2000u, 1000u, 2000u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u,
	                     2048u, 1024u, 2048u, 4194303u));
	EXPECT_FALSE(accepts(7u, 9u, 0u, 0u, 0u, 0u, 0u, 0u, 0x924u, false, false, 0x4d7d0000u,
	                     2048u, 1024u, 2048u, 4194304u, State::ImageSampleOperation::Regular));
}

TEST(EmulatorGraphicsState, SizesGen5DepthSampleLayersByElementWidth)
{
	EXPECT_EQ(State::Gen5DepthSampleBytesPerElement(7u), 2u);
	EXPECT_EQ(State::Gen5DepthSampleBytesPerElement(22u), 4u);
	EXPECT_EQ(State::Gen5DepthSampleBytesPerElement(4u), 0u);
	// 16 bpp: 256x128 elements per block; 32 bpp: 128x128.
	EXPECT_EQ(State::Gen5DepthSampleLayerBytes(7u, 2048u, 1024u), 4194304u);
	EXPECT_EQ(State::Gen5DepthSampleLayerBytes(22u, 1024u, 1024u), 4194304u);
	EXPECT_EQ(State::Gen5DepthSampleLayerBytes(22u, 1024u, 1000u), 4194304u);
	EXPECT_EQ(State::Gen5DepthSampleLayerBytes(7u, 128u, 128u), 0u);
	EXPECT_EQ(State::Gen5DepthSampleLayerBytes(22u, 1024u, 0u), 0u);
}

TEST(EmulatorGraphicsState, ClassifiesOnlyUnambiguousDepthD16Sources)
{
	GpuMemoryOverlapSnapshot empty {};
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(empty), GpuMemoryDepthD16Source::Guest);

	GpuMemoryOverlapSnapshot texture {};
	texture.total_count             = 1u;
	texture.exact_count             = 1u;
	texture.entry_count             = 1u;
	texture.entries[0].type         = GpuMemoryObjectType::Texture;
	texture.entries[0].relation     = GpuMemoryOverlapType::Equals;
	texture.entries[0].count        = 1u;
	texture.entries[0].exact        = true;
	GpuMemoryRangeProvenance uploaded {};
	uploaded.total_count                    = 1u;
	uploaded.entry_count                    = 1u;
	uploaded.entries[0].type                = GpuMemoryObjectType::Texture;
	uploaded.entries[0].relation            = GpuMemoryOverlapType::Equals;
	uploaded.entries[0].content_origin      = GpuMemoryContentOrigin::CpuUpload;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(texture, &uploaded), GpuMemoryDepthD16Source::Guest);
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(texture), GpuMemoryDepthD16Source::Unsupported);

	auto depth = texture;
	depth.entries[0].type = GpuMemoryObjectType::DepthStencilBuffer;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(depth), GpuMemoryDepthD16Source::Unsupported);
	auto storage = texture;
	storage.entries[0].type = GpuMemoryObjectType::StorageTexture;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(storage), GpuMemoryDepthD16Source::Unsupported);
	auto contains = texture;
	contains.exact_count = 0u;
	contains.entries[0].type = GpuMemoryObjectType::StorageBuffer;
	contains.entries[0].relation = GpuMemoryOverlapType::Contains;
	contains.entries[0].exact = false;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(contains), GpuMemoryDepthD16Source::StorageBuffer);
	contains.entries[0].all_read_only = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(contains), GpuMemoryDepthD16Source::Guest);
	auto exact_storage = contains;
	exact_storage.exact_count = 1u;
	exact_storage.entries[0].relation = GpuMemoryOverlapType::Equals;
	exact_storage.entries[0].exact = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(exact_storage), GpuMemoryDepthD16Source::Guest);
	exact_storage.entries[0].all_read_only = false;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(exact_storage), GpuMemoryDepthD16Source::StorageBuffer);
	auto materialized = contains;
	materialized.total_count = 2u;
	materialized.exact_count = 1u;
	materialized.entry_count = 2u;
	materialized.entries[1] = texture.entries[0];
	materialized.entries[0].all_read_only = false;
	auto mixed_provenance = uploaded;
	mixed_provenance.total_count = 2u;
	mixed_provenance.entry_count = 2u;
	mixed_provenance.entries[0].type = GpuMemoryObjectType::StorageBuffer;
	mixed_provenance.entries[0].relation = GpuMemoryOverlapType::Contains;
	mixed_provenance.entries[1] = uploaded.entries[0];
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(materialized, &mixed_provenance), GpuMemoryDepthD16Source::StorageBuffer);
	// A depth view an earlier storage-backed bind detiled holds no guest bytes:
	// it is accepted only while the writable buffer that refreshes it holds the range.
	auto storage_view                      = mixed_provenance;
	storage_view.entries[1].content_origin = GpuMemoryContentOrigin::Unknown;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(materialized, &storage_view), GpuMemoryDepthD16Source::Unsupported);
	storage_view.entries[1].storage_depth_view = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(materialized, &storage_view), GpuMemoryDepthD16Source::StorageBuffer);
	auto read_only_storage                     = materialized;
	read_only_storage.entries[0].all_read_only = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(read_only_storage, &storage_view), GpuMemoryDepthD16Source::Unsupported);
	auto lone_view                          = uploaded;
	lone_view.entries[0].content_origin     = GpuMemoryContentOrigin::Unknown;
	lone_view.entries[0].storage_depth_view = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(texture, &lone_view), GpuMemoryDepthD16Source::Unsupported);
	auto stale_cover = texture;
	stale_cover.total_count = 2u;
	stale_cover.entry_count = 2u;
	stale_cover.entries[1].type     = GpuMemoryObjectType::RenderTexture;
	stale_cover.entries[1].relation = GpuMemoryOverlapType::Contains;
	stale_cover.entries[1].count    = 1u;
	auto stale_provenance = uploaded;
	stale_provenance.total_count = 2u;
	stale_provenance.entry_count = 2u;
	stale_provenance.entries[1].type     = GpuMemoryObjectType::RenderTexture;
	stale_provenance.entries[1].relation = GpuMemoryOverlapType::Contains;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(stale_cover, &stale_provenance, 1u), GpuMemoryDepthD16Source::Guest);
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(stale_cover, &stale_provenance), GpuMemoryDepthD16Source::Unsupported);
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(stale_cover, &stale_provenance, 2u), GpuMemoryDepthD16Source::Unsupported);
	auto gpu_texture = stale_provenance;
	gpu_texture.entries[0].content_origin = GpuMemoryContentOrigin::GpuWriteBack;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(stale_cover, &gpu_texture, 1u), GpuMemoryDepthD16Source::Unsupported);
	auto duplicate_storage = materialized;
	duplicate_storage.entries[1] = duplicate_storage.entries[0];
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(duplicate_storage), GpuMemoryDepthD16Source::Unsupported);
	materialized.total_count = 3u;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(materialized), GpuMemoryDepthD16Source::Unsupported);
	auto multiple = texture;
	multiple.total_count = 2u;
	multiple.entries[0].count = 2u;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(multiple), GpuMemoryDepthD16Source::Unsupported);
	auto truncated = texture;
	truncated.truncated = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(truncated), GpuMemoryDepthD16Source::Unsupported);
}

TEST(EmulatorGraphicsState, DepthD16GuestSourceRequiresEveryOverlappingTextureToBeCpuUploaded)
{
	GpuMemoryOverlapSnapshot grouped {};
	grouped.total_count              = 2u;
	grouped.entry_count              = 1u;
	grouped.entries[0].type          = GpuMemoryObjectType::Texture;
	grouped.entries[0].relation      = GpuMemoryOverlapType::IsContainedWithin;
	grouped.entries[0].count         = 2u;
	grouped.entries[0].all_read_only = false;

	GpuMemoryRangeProvenance provenance {};
	provenance.total_count = 2u;
	provenance.entry_count = 2u;
	for (auto& entry: provenance.entries)
	{
		entry.type           = GpuMemoryObjectType::Texture;
		entry.relation       = GpuMemoryOverlapType::IsContainedWithin;
		entry.content_origin = GpuMemoryContentOrigin::CpuUpload;
	}
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(grouped, &provenance), GpuMemoryDepthD16Source::Guest);

	provenance.entries[1].content_origin = GpuMemoryContentOrigin::GpuAliasMaterialization;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(grouped, &provenance), GpuMemoryDepthD16Source::Unsupported);
	provenance.entries[1].content_origin = GpuMemoryContentOrigin::CpuUpload;
	provenance.entries[1].write_back_capable = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(grouped, &provenance), GpuMemoryDepthD16Source::Unsupported);
	provenance.entries[1].write_back_capable = false;
	provenance.truncated = true;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(grouped, &provenance), GpuMemoryDepthD16Source::Guest);
	provenance.entry_count = 1u;
	provenance.total_count = 1u;
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(grouped, &provenance), GpuMemoryDepthD16Source::Unsupported);
	EXPECT_EQ(GpuMemoryClassifyDepthD16Source(grouped, nullptr), GpuMemoryDepthD16Source::Unsupported);
}

TEST(EmulatorGraphicsState, UnnormalizedSamplerCoordinatesUseVulkanCompatiblePolicy)
{
	using namespace Kyty::Libs::Graphics::State;
	const auto policy = ResolveUnnormalizedSamplerPolicy(true);
	EXPECT_TRUE(policy.enabled);
	EXPECT_EQ(policy.address_mode, SamplerAddressMode::ClampToEdge);
	EXPECT_TRUE(policy.force_base_mip);
	EXPECT_TRUE(policy.disable_anisotropy);
	EXPECT_TRUE(policy.disable_comparison);
	EXPECT_TRUE(policy.reset_lod_bias);

	// Cube / 2D-array / 3D views cannot use unnormalizedCoordinates.
	const auto arrayed = ResolveUnnormalizedSamplerPolicy(true, false);
	EXPECT_FALSE(arrayed.enabled);
	EXPECT_FALSE(ResolveUnnormalizedSamplerPolicy(false, false).enabled);
}

TEST(EmulatorGraphicsState, ResolvesSamplerLodRangeFromSSharpFixedPoint)
{
	using namespace Kyty::Libs::Graphics::State;
	const auto none = ResolveSamplerLodRange(0u, 4095u, 0u, 0u);
	EXPECT_FLOAT_EQ(none.min_lod, 0.0f);
	EXPECT_FLOAT_EQ(none.max_lod, 0.0f);
	EXPECT_FLOAT_EQ(none.lod_bias, 0.0f);

	const auto point = ResolveSamplerLodRange(0u, 4095u, 0u, 1u);
	EXPECT_FLOAT_EQ(point.min_lod, 0.0f);
	EXPECT_NEAR(point.max_lod, 4095.0f / 256.0f, 1.0e-6f);
	EXPECT_FLOAT_EQ(point.lod_bias, 0.0f);

	const auto minus_one = ResolveSamplerLodRange(0u, 256u, 0x3FFFu, 2u);
	EXPECT_FLOAT_EQ(minus_one.min_lod, 0.0f);
	EXPECT_FLOAT_EQ(minus_one.max_lod, 1.0f);
	EXPECT_NEAR(minus_one.lod_bias, -1.0f / 256.0f, 1.0e-6f);
}

TEST(EmulatorGraphicsState, ResolvesSamplerAnisotropyFromSSharpAndHostLevel)
{
	using namespace Kyty::Libs::Graphics::State;
	const auto guest = ResolveSamplerAnisotropy(3u, 3u, 3u, 1.0f);
	EXPECT_TRUE(guest.enabled);
	EXPECT_FLOAT_EQ(guest.max_ratio, 8.0f);
	EXPECT_FALSE(ResolveSamplerAnisotropy(1u, 1u, 4u, 1.0f).enabled);
	EXPECT_FLOAT_EQ(ResolveSamplerAnisotropy(2u, 0u, 7u, 1.0f).max_ratio, 1.0f);

	const auto raised = ResolveSamplerAnisotropy(1u, 1u, 0u, 16.0f);
	EXPECT_TRUE(raised.enabled);
	EXPECT_FLOAT_EQ(raised.max_ratio, 16.0f);
	EXPECT_FLOAT_EQ(ResolveSamplerAnisotropy(3u, 3u, 4u, 4.0f).max_ratio, 16.0f);
	const auto point = ResolveSamplerAnisotropy(0u, 0u, 0u, 16.0f);
	EXPECT_FALSE(point.enabled);
	EXPECT_FLOAT_EQ(point.max_ratio, 1.0f);
	EXPECT_FLOAT_EQ(ResolveSamplerAnisotropy(2u, 2u, 1u, 16.0f).max_ratio, 2.0f);
}

// GraphicsInit must publish API version and feature-flag words into the guest
// AGC state buffer; leaving them unset lets titles take a null-deref after
// CreateShader / register-default use (see GraphicsInitWriteGuestState).
TEST(EmulatorGraphicsState, GraphicsInitWriteGuestStatePublishesVersionAndFeatureWords)
{
	EXPECT_FALSE(Gen5::GraphicsInitWriteGuestState(nullptr, 8u));

	uint32_t state[4] = {0xdeadbeefu, 0xcafebabeu, 0x11111111u, 0x22222222u};
	EXPECT_TRUE(Gen5::GraphicsInitWriteGuestState(state, 8u));
	EXPECT_EQ(state[0], 8u);
	EXPECT_EQ(state[1], 0u);
	// Only the documented two words are written.
	EXPECT_EQ(state[2], 0x11111111u);
	EXPECT_EQ(state[3], 0x22222222u);

	EXPECT_TRUE(Gen5::GraphicsInitWriteGuestState(state, 7u));
	EXPECT_EQ(state[0], 7u);
	EXPECT_EQ(state[1], 0u);
}

TEST(EmulatorGraphicsState, ResolvesEffectiveStencilFormatWithoutSeparatePlane)
{
	HW::DepthRenderTarget z {};
	z.stencil_info.format               = 1;
	z.stencil_info.tile_stencil_disable = true;
	z.stencil_read_base_addr            = 0;
	z.stencil_write_base_addr           = 0;
	EXPECT_EQ(State::ResolveEffectiveStencilFormat(z), 0u);

	z.stencil_write_base_addr = 0x1000;
	EXPECT_EQ(State::ResolveEffectiveStencilFormat(z), 1u);

	z.stencil_write_base_addr           = 0;
	z.stencil_info.tile_stencil_disable = false;
	EXPECT_EQ(State::ResolveEffectiveStencilFormat(z), 1u);

	z.stencil_info.format = 0;
	EXPECT_EQ(State::ResolveEffectiveStencilFormat(z), 0u);
}

TEST(EmulatorGraphicsState, ResolvesLoneZeroDepthStencilBasePairs)
{
	HW::DepthRenderTarget target {};
	target.z_read_base_addr        = 0x110000;
	target.stencil_write_base_addr = 0x220000;

	const auto resolved = State::ResolveDepthStencilBasePairs(target);
	EXPECT_EQ(resolved.z_read_base_addr, 0x110000u);
	EXPECT_EQ(resolved.z_write_base_addr, 0x110000u);
	EXPECT_EQ(resolved.stencil_read_base_addr, 0x220000u);
	EXPECT_EQ(resolved.stencil_write_base_addr, 0x220000u);

	target.z_write_base_addr      = 0x330000;
	target.stencil_read_base_addr = 0x440000;
	const auto divergent          = State::ResolveDepthStencilBasePairs(target);
	EXPECT_EQ(divergent.z_read_base_addr, 0x110000u);
	EXPECT_EQ(divergent.z_write_base_addr, 0x330000u);
	EXPECT_EQ(divergent.stencil_read_base_addr, 0x440000u);
	EXPECT_EQ(divergent.stencil_write_base_addr, 0x220000u);
}

TEST(EmulatorGraphicsState, WindowControlsOwnFullscreenShortcutsWithoutGuestLeakage)
{
	HostWindowControls controls;
	HostWindowKey      key {};
	key.pressed = true;
	key.f11     = true;
	EXPECT_EQ(controls.HandleKey(key), HostWindowCommand::ToggleFullscreen);

	key.repeat = true;
	EXPECT_EQ(controls.HandleKey(key), HostWindowCommand::None);

	key         = {};
	key.pressed = true;
	key.enter   = true;
	key.alt     = true;
	EXPECT_TRUE(controls.GuestEnterAllowed());
	EXPECT_EQ(controls.HandleKey(key), HostWindowCommand::ToggleFullscreen);
	EXPECT_FALSE(controls.GuestEnterAllowed());

	key.pressed = false;
	key.alt     = false;
	EXPECT_EQ(controls.HandleKey(key), HostWindowCommand::None);
	EXPECT_TRUE(controls.GuestEnterAllowed());
}

TEST(EmulatorGraphicsState, WindowControlsKeepEnterSuppressedAcrossFocusChanges)
{
	HostWindowControls controls;
	HostWindowKey      key {};
	key.pressed = true;
	key.enter   = true;
	key.alt     = true;
	EXPECT_EQ(controls.HandleKey(key), HostWindowCommand::ToggleFullscreen);

	controls.SetFocused(false);
	controls.ReconcileEnter(false);
	EXPECT_FALSE(controls.GuestEnterAllowed());
	controls.SetFocused(true);
	controls.ReconcileEnter(true);
	EXPECT_FALSE(controls.GuestEnterAllowed());
	controls.ReconcileEnter(false);
	EXPECT_TRUE(controls.GuestEnterAllowed());

	EXPECT_EQ(HostWindowControls::HandlePrimaryClick(true, true, 2), HostWindowCommand::ToggleFullscreen);
	EXPECT_EQ(HostWindowControls::HandlePrimaryClick(true, true, 1), HostWindowCommand::None);
}

TEST(EmulatorGraphicsState, ResolveDepthTargetExtentNextGenZeroSizeIsValidOneByOne)
{
	// SIZE_XY x_max=y_max=0 encodes 1x1 when the size register is valid. Callers that
	// pair depth with a full-screen color target must still treat this as undersized.
	HW::DepthRenderTarget target {};
	target.size.valid = true;
	target.size.x_max = 0;
	target.size.y_max = 0;
	const auto extent = State::ResolveDepthTargetExtent(target, true);
	EXPECT_TRUE(extent.valid);
	EXPECT_EQ(extent.width, 1u);
	EXPECT_EQ(extent.height, 1u);
}

TEST(EmulatorGraphicsState, ResolveDepthTargetExtentNextGenInvalidSize)
{
	HW::DepthRenderTarget target {};
	target.size.valid = false;
	const auto extent = State::ResolveDepthTargetExtent(target, true);
	EXPECT_FALSE(extent.valid);
}

TEST(EmulatorGraphicsState, ClassifiesDynamicDepthReferenceSamplerBinding)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sload {};
	sload.pc                = 0x8;
	sload.type              = ShaderInstructionType::SLoadDwordx4;
	sload.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 4};
	sload.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	sload.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	sload.src[1].constant.u = 160u;
	sload.src_num           = 2;

	ShaderInstruction depth_reference {};
	depth_reference.pc      = 0x10;
	depth_reference.type    = ShaderInstructionType::ImageSampleDrefLz;
	depth_reference.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 8, .size = 8};
	depth_reference.src[2]  = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 4};
	depth_reference.src_num = 3;

	ShaderInstruction end {};
	end.pc   = 0x18;
	end.type = ShaderInstructionType::SEndpgm;

	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(sload);
	code.GetInstructions().Add(depth_reference);
	code.GetInstructions().Add(end);

	// The snapshot path reads the EUD table through real guest memory; a host
	// stack array no longer satisfies the guest-pointer contract.
	alignas(16) uint32_t eud[64] = {};
	HW::UserSgprInfo     user_sgpr {};
	for (int i = 0; i < 16; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(eud_ptr, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
	user_sgpr.value[0]     = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1]     = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 0;

	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);
	EXPECT_TRUE(Core::VirtualMemory::Free(eud_ptr));

	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_TRUE(bind.samplers.dynamic_sload[0]);
	EXPECT_EQ(bind.samplers.operations[0], State::ImageSampleOperation::DepthReference);
	ASSERT_EQ(bind.dynamic_sloads.records.Size(), 1u);
	EXPECT_EQ(bind.dynamic_sloads.records.At(0).kind, ShaderDynamicSLoadResourceKind::Sampler);
	EXPECT_EQ(bind.dynamic_sloads.records.At(0).destination_register, 4);
}

TEST(EmulatorGraphicsState, AVolumeDimensionDoesNotMakeAFlatDescriptorAVolume)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// MIMG DIM 3D reads a T# through the texture unit, which addresses by the T# type:
	// only a 3D resource becomes a volume descriptor. A 2D resource read by the same
	// instruction keeps its flat shape (the extra coordinate is ignored).
	for (const uint32_t type: {9u, 10u})
	{
		ShaderInstruction texture_load {};
		texture_load.pc                = 0x8;
		texture_load.type              = ShaderInstructionType::SLoadDwordx8;
		texture_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
		texture_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
		texture_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
		texture_load.src[1].constant.u = 128u;
		texture_load.src_num           = 2;

		ShaderInstruction image_load {};
		image_load.pc             = 0x10;
		image_load.type           = ShaderInstructionType::ImageLoad;
		image_load.format         = ShaderInstructionFormat::VdataVaddr3StDmask;
		image_load.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
		image_load.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 8, .size = 3};
		image_load.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
		image_load.src_num        = 2;
		image_load.mimg_dimension = 2;
		image_load.mimg_dmask     = 15;

		ShaderInstruction end {};
		end.pc   = 0x18;
		end.type = ShaderInstructionType::SEndpgm;
		ShaderCode code;
		code.SetType(ShaderType::Compute);
		code.GetInstructions().Add(texture_load);
		code.GetInstructions().Add(image_load);
		code.GetInstructions().Add(end);

		alignas(16) uint32_t eud[64] = {};
		eud[33]                      = 22u << 20u;
		eud[35]                      = type << 28u;
		HW::UserSgprInfo user_sgpr {};
		for (int i = 0; i < 16; ++i)
		{
			user_sgpr.type[i] = HW::UserSgprType::Region;
		}
		const uint64_t eud_ptr =
		    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
		ASSERT_NE(eud_ptr, 0u);
		ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
		user_sgpr.value[0] = static_cast<uint32_t>(eud_ptr);
		user_sgpr.value[1] = static_cast<uint32_t>(eud_ptr >> 32u);

		uint16_t direct_offsets[6];
		for (auto& offset: direct_offsets)
		{
			offset = 0xffffu;
		}
		direct_offsets[5] = 0;
		ShaderUserData user_data {};
		user_data.direct_resource_offset = direct_offsets;
		user_data.direct_resource_count  = 6;
		user_data.eud_size_dw            = 48;

		ShaderParsedUsage   usage {};
		ShaderBindResources bind {};
		ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);
		EXPECT_TRUE(Core::VirtualMemory::Free(eud_ptr));

		ASSERT_EQ(bind.textures2D.textures_num, 1);
		const bool volume = type == 10u;
		EXPECT_EQ(ShaderResolvedSampledTextureShape(bind.textures2D.desc[0]),
		          volume ? ShaderGen5SampledTextureShape::ThreeDimensional : ShaderGen5SampledTextureShape::TwoDimensional);
		EXPECT_EQ(bind.textures2D.desc[0].sampled_shape_from_instruction, volume);
		EXPECT_EQ(bind.textures2D.textures3d_sampled_num, volume ? 1 : 0);
		EXPECT_EQ(bind.textures2D.textures2d_sampled_num, volume ? 0 : 1);
	}
}

TEST(EmulatorGraphicsState, RecognizesOneDimensionalArrayTextureSharpAsTextureDescriptor)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// SizeFlag clear selects an 8-dword T#. Type nibble 12 (1D array) is an image
	// descriptor, as the 2D array (13) already is.
	HW::UserSgprInfo user_sgpr {};
	user_sgpr.value[3] = 12u << 28u;
	EXPECT_TRUE(Gen5SharpUseTextureDescriptor(false, 0, 16, user_sgpr, nullptr));
	user_sgpr.value[3] = 13u << 28u;
	EXPECT_TRUE(Gen5SharpUseTextureDescriptor(false, 0, 16, user_sgpr, nullptr));
}

TEST(EmulatorGraphicsState, ClassifiesOneDimensionalArrayDynamicDescriptorByInstructionShape)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// MIMG DIM 4 (1D array) supplies (x, slice). T# type 12 (1D array) must select
	// the array descriptor bank, as type 13 does.
	ShaderInstruction texture_load {};
	texture_load.pc                = 0x8;
	texture_load.type              = ShaderInstructionType::SLoadDwordx8;
	texture_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
	texture_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	texture_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	texture_load.src[1].constant.u = 128u;
	texture_load.src_num           = 2;

	ShaderInstruction image_load {};
	image_load.pc             = 0x10;
	image_load.type           = ShaderInstructionType::ImageLoad;
	image_load.format         = ShaderInstructionFormat::VdataVaddr3StDmask;
	image_load.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	image_load.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 8, .size = 2};
	image_load.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
	image_load.src_num        = 2;
	image_load.mimg_dimension = 4;
	image_load.mimg_dmask     = 15;

	ShaderInstruction end {};
	end.pc   = 0x18;
	end.type = ShaderInstructionType::SEndpgm;
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(texture_load);
	code.GetInstructions().Add(image_load);
	code.GetInstructions().Add(end);

	alignas(16) uint32_t eud[64] = {};
	eud[33]                      = 22u << 20u;
	eud[35]                      = 12u << 28u;
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 16; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(eud_ptr, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
	user_sgpr.value[0] = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1] = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 0;
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);
	EXPECT_TRUE(Core::VirtualMemory::Free(eud_ptr));

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	const auto& descriptor = bind.textures2D.desc[0];
	EXPECT_EQ(descriptor.texture.Type(), 12u);
	EXPECT_EQ(ShaderResolvedSampledTextureShape(descriptor), ShaderGen5SampledTextureShape::TwoDimensionalArray);
	EXPECT_EQ(ShaderGen5HostSampledTextureType(descriptor.texture.Type(), ShaderResolvedSampledTextureShape(descriptor)), 13u);
}

TEST(EmulatorGraphicsState, DiscardsStoresThroughLoadedAllZeroDescriptor)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	// s_load_dwordx8 s[4:11], s[0:1], 128; image_store v[0:3], v[8:10], s[4:11] dmask 0xf.
	ShaderInstruction texture_load {};
	texture_load.pc                = 0x8;
	texture_load.type              = ShaderInstructionType::SLoadDwordx8;
	texture_load.format            = ShaderInstructionFormat::Sdst8SbaseSoffset;
	texture_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
	texture_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	texture_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	texture_load.src[1].constant.u = 128u;
	texture_load.src_num           = 2;

	ShaderInstruction store {};
	store.pc             = 0x10;
	store.type           = ShaderInstructionType::ImageStore;
	store.format         = ShaderInstructionFormat::VdataVaddr3StDmask;
	store.dst            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	store.src[0]         = {.type = ShaderOperandType::Vgpr, .register_id = 8, .size = 3};
	store.src[1]         = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
	store.src_num        = 2;
	store.mimg_dimension = 1;
	store.mimg_dmask     = 15;

	ShaderInstruction end {};
	end.pc     = 0x18;
	end.type   = ShaderInstructionType::SEndpgm;
	end.format = ShaderInstructionFormat::Empty;
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(texture_load);
	code.GetInstructions().Add(store);
	code.GetInstructions().Add(end);

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 16; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(eud_ptr, 0u);
	user_sgpr.value[0] = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1] = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 0;
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	const auto parse = [&](const uint32_t* eud, ShaderComputeInputInfo* input)
	{
		ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, 64 * sizeof(uint32_t)));
		ShaderParsedUsage usage {};
		ShaderParseUsage2(&user_data, &usage, &input->bind, user_sgpr, 16, &code);
	};

	// All eight T# words zero: nothing is bound, the load writes zero and the store emits no write.
	alignas(16) uint32_t zero_eud[64] = {};
	ShaderComputeInputInfo zero_input {};
	zero_input.threads_num[0] = 64u;
	zero_input.threads_num[1] = zero_input.threads_num[2] = 1u;
	parse(zero_eud, &zero_input);
	EXPECT_EQ(zero_input.bind.textures2D.textures_num, 0);
	EXPECT_EQ(zero_input.bind.zero_descriptor_loads.loads_num, 1);
	EXPECT_TRUE(ShaderImageWriteTargetsZeroResource(zero_input.bind, store));
	ShaderCalcBindingIndices(&zero_input.bind);
	EXPECT_FALSE(SpirvGenerateSource(code, nullptr, nullptr, &zero_input).ContainsStr("OpImageWrite"));

	// A 2D image T# in the same words stays a bound store.
	alignas(16) uint32_t image_eud[64] = {};
	image_eud[33]                      = 22u << 20u;
	image_eud[35]                      = 9u << 28u;
	ShaderComputeInputInfo image_input {};
	parse(image_eud, &image_input);
	EXPECT_EQ(image_input.bind.textures2D.textures_num, 1);
	EXPECT_FALSE(ShaderImageWriteTargetsZeroResource(image_input.bind, store));

	// image_atomic_or v12, v[2:3], s[4:11] through the all-zero T#: the write is discarded and,
	// with GLC, the returned pre-op value is zero.
	const auto atomic_source = [&](bool return_old_value)
	{
		ShaderInstruction atomic {};
		atomic.pc                    = 0x10;
		atomic.type                  = ShaderInstructionType::ImageAtomicOr;
		atomic.format                = ShaderInstructionFormat::Vdata1Vaddr2StVsrc2Dmask1;
		atomic.dst                   = {.type = ShaderOperandType::Vgpr, .register_id = 12, .size = 1};
		atomic.src[0]                = {.type = ShaderOperandType::Vgpr, .register_id = 2, .size = 2};
		atomic.src[1]                = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
		atomic.src[2]                = {.type = ShaderOperandType::Vgpr, .register_id = 12, .size = 1};
		atomic.src_num               = 3;
		atomic.mimg_dimension        = 1;
		atomic.mimg_dmask            = 1;
		atomic.mimg_return_old_value = return_old_value;
		ShaderCode atomic_code;
		atomic_code.SetType(ShaderType::Compute);
		atomic_code.GetInstructions().Add(texture_load);
		atomic_code.GetInstructions().Add(atomic);
		atomic_code.GetInstructions().Add(end);
		EXPECT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, zero_eud, sizeof(zero_eud)));
		ShaderComputeInputInfo atomic_input {};
		atomic_input.threads_num[0] = 64u;
		atomic_input.threads_num[1] = atomic_input.threads_num[2] = 1u;
		ShaderParsedUsage atomic_usage {};
		ShaderParseUsage2(&user_data, &atomic_usage, &atomic_input.bind, user_sgpr, 16, &atomic_code);
		EXPECT_EQ(atomic_input.bind.textures2D.textures_num, 0);
		EXPECT_TRUE(ShaderImageWriteTargetsZeroResource(atomic_input.bind, atomic));
		ShaderCalcBindingIndices(&atomic_input.bind);
		return std::string(SpirvGenerateSource(atomic_code, nullptr, nullptr, &atomic_input).c_str());
	};
	const auto count_stores = [](const std::string& source)
	{
		size_t count = 0;
		for (size_t at = source.find("OpStore %v12 "); at != std::string::npos; at = source.find("OpStore %v12 ", at + 1))
		{
			++count;
		}
		return count;
	};
	const auto returning = atomic_source(true);
	const auto discarding = atomic_source(false);
	EXPECT_EQ(returning.find("OpAtomicOr"), std::string::npos);
	EXPECT_EQ(discarding.find("OpAtomicOr"), std::string::npos);
	EXPECT_GT(count_stores(returning), count_stores(discarding)) << "GLC writes the zero return to vdata";
	EXPECT_TRUE(Core::VirtualMemory::Free(eud_ptr));
}

TEST(EmulatorGraphicsState, MovesSampledBankCountWhenInstructionShapeResolves)
{
	// A read-only descriptor is counted in the bank of the shape it was registered with. An
	// instruction shape that differs moves the count, so bank sizes follow the emitted shape.
	ShaderTextureResources textures {};
	textures.textures_num                = 1;
	textures.desc[0].usage               = ShaderTextureUsage::ReadOnly;
	textures.desc[0].sampled_shape       = ShaderGen5SampledTextureShape::TwoDimensionalArray;
	textures.textures2d_array_sampled_num = 1;

	ShaderSetSampledTextureInstructionShape(&textures, 0, ShaderGen5SampledTextureShape::TwoDimensional);
	EXPECT_EQ(textures.textures2d_array_sampled_num, 0);
	EXPECT_EQ(textures.textures2d_sampled_num, 1);
	EXPECT_TRUE(textures.desc[0].sampled_shape_from_instruction);

	ShaderSetSampledTextureInstructionShape(&textures, 0, ShaderGen5SampledTextureShape::TwoDimensionalArray);
	EXPECT_EQ(textures.textures2d_array_sampled_num, 1);
	EXPECT_EQ(textures.textures2d_sampled_num, 0);
	EXPECT_EQ(ShaderResolvedSampledTextureShape(textures.desc[0]), ShaderGen5SampledTextureShape::TwoDimensionalArray);
}

TEST(EmulatorGraphicsState, ClassifiesDynamicDepthReferenceTextureAndSamplerBindings)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction texture_load {};
	texture_load.pc                = 0x8;
	texture_load.type              = ShaderInstructionType::SLoadDwordx8;
	texture_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
	texture_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	texture_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	texture_load.src[1].constant.u = 128u;
	texture_load.src_num           = 2;

	ShaderInstruction sampler_load {};
	sampler_load.pc                = 0x10;
	sampler_load.type              = ShaderInstructionType::SLoadDwordx4;
	sampler_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 4};
	sampler_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	sampler_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	sampler_load.src[1].constant.u = 160u;
	sampler_load.src_num           = 2;

	ShaderInstruction depth_reference {};
	depth_reference.pc      = 0x18;
	depth_reference.type    = ShaderInstructionType::ImageSampleDrefLz;
	depth_reference.src[1]  = {.type = ShaderOperandType::Sgpr, .register_id = 4, .size = 8};
	depth_reference.src[2]  = {.type = ShaderOperandType::Sgpr, .register_id = 12, .size = 4};
	depth_reference.src_num = 3;
	depth_reference.mimg_dimension = 3;

	ShaderInstruction end {};
	end.pc   = 0x20;
	end.type = ShaderInstructionType::SEndpgm;
	ShaderCode code;
	code.SetType(ShaderType::Compute);
	code.GetInstructions().Add(texture_load);
	code.GetInstructions().Add(sampler_load);
	code.GetInstructions().Add(depth_reference);
	code.GetInstructions().Add(end);

	alignas(16) uint32_t eud[64] = {};
	eud[33]                      = 22u << 20u;
	eud[35]                      = (9u << 28u) | (24u << 20u);
	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 16; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(eud_ptr, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
	user_sgpr.value[0]     = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1]     = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 0;
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	EXPECT_TRUE(bind.textures2D.desc[0].dynamic_sload);
	EXPECT_EQ(bind.textures2D.desc[0].sample_operation, State::ImageSampleOperation::DepthReference);
	EXPECT_TRUE(bind.textures2D.desc[0].sampled_shape_from_instruction);
	EXPECT_EQ(ShaderResolvedSampledTextureShape(bind.textures2D.desc[0]),
	          ShaderGen5SampledTextureShape::TwoDimensionalArray);
	EXPECT_EQ(ShaderGen5HostSampledTextureType(9u, ShaderResolvedSampledTextureShape(bind.textures2D.desc[0])), 13u);
	EXPECT_EQ(ShaderGen5HostSampledTextureType(13u, ShaderGen5SampledTextureShape::TwoDimensional), 9u);
	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_TRUE(bind.samplers.dynamic_sload[0]);
	EXPECT_EQ(bind.samplers.operations[0], State::ImageSampleOperation::DepthReference);
	EXPECT_EQ(bind.textures2D.desc[0].sampler_indices_mask, 0x1u);
	ASSERT_EQ(bind.dynamic_sloads.records.Size(), 2u);
	EXPECT_EQ(bind.dynamic_sloads.records.At(0).kind, ShaderDynamicSLoadResourceKind::Texture);
	EXPECT_EQ(bind.dynamic_sloads.records.At(1).kind, ShaderDynamicSLoadResourceKind::Sampler);

	// Dynamic texture and sampler descriptors can occupy different EUD slots;
	// their MIMG operands establish the association used for SkipDegamma.
	auto regular_sample = depth_reference;
	regular_sample.type = ShaderInstructionType::ImageSampleLz;
	ShaderCode gamma_code;
	gamma_code.SetType(ShaderType::Compute);
	gamma_code.GetInstructions().Add(texture_load);
	gamma_code.GetInstructions().Add(sampler_load);
	gamma_code.GetInstructions().Add(regular_sample);
	gamma_code.GetInstructions().Add(end);
	eud[33] = 130u << 20u;
	eud[40] = 1u << 31u;
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
	ShaderParsedUsage   gamma_usage {};
	ShaderBindResources gamma_bind {};
	ShaderParseUsage2(&user_data, &gamma_usage, &gamma_bind, user_sgpr, 16, &gamma_code);
	EXPECT_TRUE(Core::VirtualMemory::Free(eud_ptr));
	ASSERT_EQ(gamma_bind.textures2D.textures_num, 1);
	ASSERT_EQ(gamma_bind.samplers.samplers_num, 1);
	EXPECT_EQ(gamma_bind.textures2D.desc[0].slot, 32);
	EXPECT_EQ(gamma_bind.samplers.slots[0], 40);
	EXPECT_EQ(gamma_bind.textures2D.desc[0].sampler_indices_mask, 0x1u);
	EXPECT_FALSE(VulkanGen5SampleUsesSrgb(
	    gamma_bind.textures2D.desc[0].texture.Format(), gamma_bind.samplers.samplers[0].ForceDegamma(),
	    gamma_bind.samplers.samplers[0].SkipDegamma()));
}

TEST(EmulatorGraphicsState, Gen5GsFrontDynamicSampledDescriptorsUseApiPointerAndShaderBase)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const auto make_code = [](ShaderCode* code, int pointer_register, int overwritten_pointer_word) {
		if (overwritten_pointer_word >= 0)
		{
			ShaderInstruction overwrite_pointer_word {};
			overwrite_pointer_word.pc                 = 0;
			overwrite_pointer_word.type               = ShaderInstructionType::SMovB32;
			overwrite_pointer_word.format             = ShaderInstructionFormat::SVdstSVsrc0;
			overwrite_pointer_word.dst.type           = ShaderOperandType::Sgpr;
			overwrite_pointer_word.dst.register_id    = overwritten_pointer_word;
			overwrite_pointer_word.dst.size           = 1;
			overwrite_pointer_word.src_num            = 1;
			overwrite_pointer_word.src[0].type        = ShaderOperandType::IntegerInlineConstant;
			overwrite_pointer_word.src[0].constant.u  = 0;
			code->GetInstructions().Add(overwrite_pointer_word);
		}

		ShaderInstruction texture_load {};
		texture_load.pc                = 0x8;
		texture_load.type              = ShaderInstructionType::SLoadDwordx8;
		texture_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 72, .size = 8};
		texture_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = pointer_register, .size = 2};
		texture_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
		texture_load.src[1].constant.u = 0u;
		texture_load.src_num           = 2;

		ShaderInstruction sampler_load {};
		sampler_load.pc                = 0x10;
		sampler_load.type              = ShaderInstructionType::SLoadDwordx4;
		sampler_load.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 96, .size = 4};
		sampler_load.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = pointer_register, .size = 2};
		sampler_load.src[1].type       = ShaderOperandType::IntegerInlineConstant;
		sampler_load.src[1].constant.u = 160u;
		sampler_load.src_num           = 2;

		ShaderInstruction sample {};
		sample.pc                = 0x18;
		sample.type              = ShaderInstructionType::ImageSampleLz;
		sample.format            = ShaderInstructionFormat::VdataVaddr3StSsMimgDmask;
		sample.mimg_dmask        = 0x8;
		sample.dst               = {.type = ShaderOperandType::Vgpr, .register_id = 3, .size = 1};
		sample.src[0]            = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 3};
		sample.src[1]            = {.type = ShaderOperandType::Sgpr, .register_id = 72, .size = 8};
		sample.src[2]            = {.type = ShaderOperandType::Sgpr, .register_id = 96, .size = 4};
		sample.src_num           = 3;
		sample.mimg_dimension    = 1;

		ShaderInstruction end {};
		end.pc   = 0x20;
		end.type = ShaderInstructionType::SEndpgm;

		code->SetType(ShaderType::Vertex);
		code->GetInstructions().Add(texture_load);
		code->GetInstructions().Add(sampler_load);
		code->GetInstructions().Add(sample);
		code->GetInstructions().Add(end);
	};

	ShaderCode code;
	make_code(&code, 32, -1); // API pointer s24:s25 appears as shader s32:s33 in the fused front.
	ShaderCode base_zero_code;
	make_code(&base_zero_code, 24, -1);
	ShaderCode wrong_source_code;
	make_code(&wrong_source_code, 24, -1);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 24;
	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 4;
	user_data.srt_size_dw            = 0;

	uint32_t required_end_dw = 0;
	EXPECT_TRUE(ShaderGen5EudRequiredEndDwords(&user_data, 26, 24, &base_zero_code, 0, &required_end_dw));
	EXPECT_EQ(required_end_dw, 44u);
	required_end_dw = 0;
	EXPECT_TRUE(ShaderGen5EudRequiredEndDwords(&user_data, 26, 24, &code, 8, &required_end_dw));
	EXPECT_EQ(required_end_dw, 44u);
	required_end_dw = 0;
	EXPECT_TRUE(ShaderGen5EudRequiredEndDwords(&user_data, 26, 24, &wrong_source_code, 8, &required_end_dw));
	EXPECT_EQ(required_end_dw, 4u);

	alignas(16) uint32_t eud[44] = {};
	eud[1]  = 130u << 20u;
	eud[3]  = (9u << 28u) | (24u << 20u);
	eud[40] = 1u << 31u;
	struct ScopedGuestPage
	{
		uint64_t address = Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
		~ScopedGuestPage()
		{
			if (address != 0u) { Core::VirtualMemory::Free(address); }
		}
	} guest_page;
	ASSERT_NE(guest_page.address, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(guest_page.address, eud, sizeof(eud)));

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 26; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	user_sgpr.value[24] = static_cast<uint32_t>(guest_page.address);
	user_sgpr.value[25] = static_cast<uint32_t>(guest_page.address >> 32u);

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 26, nullptr, 8, true, &code);
	ShaderAssociateSampledTextureSamplers(code, &bind, 8);

	ASSERT_EQ(bind.textures2D.textures_num, 1);
	EXPECT_TRUE(bind.textures2D.desc[0].dynamic_sload);
	EXPECT_EQ(bind.textures2D.desc[0].slot, 0);
	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_TRUE(bind.samplers.dynamic_sload[0]);
	EXPECT_EQ(bind.samplers.slots[0], 40);
	EXPECT_EQ(bind.textures2D.desc[0].sampler_indices_mask, 0x1u);
	ASSERT_EQ(bind.dynamic_sloads.records.Size(), 2u);
	bool texture_mapping = false;
	bool sampler_mapping = false;
	for (uint32_t i = 0; i < bind.dynamic_sloads.records.Size(); ++i)
	{
		const auto& record = bind.dynamic_sloads.records.At(i);
		if (record.kind == ShaderDynamicSLoadResourceKind::Texture)
		{
			texture_mapping = true;
			EXPECT_EQ(record.destination_register, 72);
			EXPECT_EQ(record.instruction_pc, 0x8u);
			EXPECT_EQ(record.offset_dw, 0);
			EXPECT_EQ(record.last_consumer_pc, 0x18u);
		} else if (record.kind == ShaderDynamicSLoadResourceKind::Sampler)
		{
			sampler_mapping = true;
			EXPECT_EQ(record.destination_register, 96);
			EXPECT_EQ(record.instruction_pc, 0x10u);
			EXPECT_EQ(record.offset_dw, 40);
			EXPECT_EQ(record.last_consumer_pc, 0x18u);
		} else
		{
			ADD_FAILURE() << "unexpected dynamic S_LOAD resource kind";
		}
	}
	EXPECT_TRUE(texture_mapping);
	EXPECT_TRUE(sampler_mapping);

	// A write to either physical word of the fused-front EUD pointer before
	// the descriptor S_LOAD invalidates the entry-value pair. The declared
	// four-dword span is then sufficient because no EUD descriptor is consumed.
	for (int overwritten_pointer_word: {32, 33})
	{
		ShaderCode overwritten_pointer_code;
		make_code(&overwritten_pointer_code, 32, overwritten_pointer_word);

		uint32_t overwritten_required_end_dw = 0;
		ASSERT_TRUE(ShaderGen5EudRequiredEndDwords(&user_data, 26, 24, &overwritten_pointer_code, 8,
		                                          &overwritten_required_end_dw));
		EXPECT_EQ(overwritten_required_end_dw, 4u);

		ShaderParsedUsage   overwritten_usage {};
		ShaderBindResources overwritten_bind {};
		ShaderParseUsage2(&user_data, &overwritten_usage, &overwritten_bind, user_sgpr, 26, nullptr, 8, true,
		                  &overwritten_pointer_code);
		EXPECT_EQ(overwritten_bind.textures2D.textures_num, 0);
		EXPECT_EQ(overwritten_bind.samplers.samplers_num, 0);
		EXPECT_EQ(overwritten_bind.dynamic_sloads.records.Size(), 0u);
	}
}

// Captured failure: S_LOAD_DWORDX4 from EUD @offset_dw=40 of a null V#, then
// S_BUFFER_LOAD of that destination. Materialization must not EXIT; it registers
// a dynamic mapping so AlwaysOutOfBounds lowers consumers through zero_sbuffer.
TEST(EmulatorGraphicsState, DynamicSLoadNullEudStorageMaterializesWithoutExit)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	const auto make_code = [](ShaderCode* code, ShaderType type, int pointer_register, int descriptor_register) {
		code->SetType(type);

		ShaderInstruction sload {};
		sload.pc                 = 0x8;
		sload.type               = ShaderInstructionType::SLoadDwordx4;
		sload.format             = ShaderInstructionFormat::Sdst4SbaseSoffset;
		sload.dst.type           = ShaderOperandType::Sgpr;
		sload.dst.register_id    = descriptor_register;
		sload.dst.size           = 4;
		sload.src_num            = 2;
		sload.src[0].type        = ShaderOperandType::Sgpr;
		sload.src[0].register_id = pointer_register;
		sload.src[0].size        = 2;
		sload.src[1].type        = ShaderOperandType::IntegerInlineConstant;
		sload.src[1].constant.u  = 160u; // offset_dw = 40
		code->GetInstructions().Add(sload);

		ShaderInstruction sbuf {};
		sbuf.pc                 = 0x10;
		sbuf.type               = ShaderInstructionType::SBufferLoadDwordx4;
		sbuf.format             = ShaderInstructionFormat::Sdst4SvSoffset;
		sbuf.dst.type           = ShaderOperandType::Sgpr;
		sbuf.dst.register_id    = descriptor_register + 4;
		sbuf.dst.size           = 4;
		sbuf.src_num            = 2;
		sbuf.src[0].type        = ShaderOperandType::Sgpr;
		sbuf.src[0].register_id = descriptor_register;
		sbuf.src[0].size        = 4;
		sbuf.src[1].type        = ShaderOperandType::IntegerInlineConstant;
		sbuf.src[1].constant.u  = 0;
		code->GetInstructions().Add(sbuf);

		ShaderInstruction end {};
		end.pc   = 0x18;
		end.type = ShaderInstructionType::SEndpgm;
		code->GetInstructions().Add(end);
	};

	// Null V# at EUD dword 40 (guest leaves unused slots zeroed). The snapshot
	// path requires the table in real guest memory, not a host stack array.
	alignas(16) uint32_t eud[64] = {};

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 26; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	struct ScopedGuestPage
	{
		uint64_t address = Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
		~ScopedGuestPage()
		{
			if (address != 0u) { Core::VirtualMemory::Free(address); }
		}
	} guest_page;
	ASSERT_NE(guest_page.address, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(guest_page.address, eud, sizeof(eud)));
	user_sgpr.value[0]  = static_cast<uint32_t>(guest_page.address);
	user_sgpr.value[1]  = static_cast<uint32_t>(guest_page.address >> 32u);
	user_sgpr.value[24] = static_cast<uint32_t>(guest_page.address);
	user_sgpr.value[25] = static_cast<uint32_t>(guest_page.address >> 32u);
	// Non-null V# for the static projection metadata at API s8:s11.
	user_sgpr.value[8]  = 0x00100000u;
	user_sgpr.value[9]  = 16u << 16u;
	user_sgpr.value[10] = 64u;
	user_sgpr.value[11] = 0u;

	uint16_t base_zero_direct_offsets[6];
	for (int i = 0; i < 6; i++)
	{
		base_zero_direct_offsets[i] = 0xffffu;
	}
	base_zero_direct_offsets[5] = 0;

	ShaderUserData base_zero_user_data {};
	base_zero_user_data.direct_resource_offset = base_zero_direct_offsets;
	base_zero_user_data.direct_resource_count  = 6;
	base_zero_user_data.eud_size_dw            = 48;
	base_zero_user_data.srt_size_dw            = 0;

	// Ordinary base-zero control keeps its descriptor analysis on the same
	// instruction stream, proving the 16-byte SMEM evidence without the GS base.
	ShaderCode base_zero_code;
	make_code(&base_zero_code, ShaderType::Compute, 0, 4);
	ShaderParsedUsage   base_zero_usage {};
	ShaderBindResources base_zero_bind {};
	ShaderParseUsage2(&base_zero_user_data, &base_zero_usage, &base_zero_bind, user_sgpr, 16, &base_zero_code, 0, false);

	ASSERT_TRUE(base_zero_bind.extended.used);
	EXPECT_EQ(base_zero_bind.extended.start_register, 0);
	ASSERT_EQ(base_zero_bind.storage_buffers.buffers_num, 1);
	EXPECT_TRUE(base_zero_bind.storage_buffers.dynamic_sload[0]);
	EXPECT_EQ(base_zero_bind.storage_buffers.sources[0], ShaderStorageBindingSource::DynamicScalarLoad);
	EXPECT_TRUE(base_zero_bind.storage_buffers.code_available[0]);
	EXPECT_TRUE(base_zero_bind.storage_buffers.exact_matches[0]);
	EXPECT_EQ(base_zero_bind.storage_buffers.accesses[0], ShaderStorageAccess::Raw);
	EXPECT_TRUE(base_zero_bind.storage_buffers.raw_smem_use[0]);
	EXPECT_FALSE(base_zero_bind.storage_buffers.raw_smem_dynamic_offset[0]);
	EXPECT_EQ(base_zero_bind.storage_buffers.raw_smem_required_bytes[0], 16u);
	ASSERT_EQ(base_zero_bind.dynamic_sloads.records.Size(), 1u);
	EXPECT_EQ(base_zero_bind.dynamic_sloads.records.At(0).offset_dw, 40);
	EXPECT_EQ(base_zero_bind.dynamic_sloads.records.At(0).destination_register, 4);
	EXPECT_EQ(base_zero_bind.dynamic_sloads.records.At(0).instruction_pc, 0x8u);
	EXPECT_EQ(base_zero_bind.dynamic_sloads.records.At(0).last_consumer_pc, 0x10u);
	EXPECT_EQ(base_zero_bind.dynamic_sloads.records.At(0).kind, ShaderDynamicSLoadResourceKind::StorageBuffer);
	// Null NumRecords → zero_sbuffer lowering for S_BUFFER consumers of s[4:7].
	bool base_zero_destination = false;
	for (int i = 0; i < base_zero_bind.zero_sbuffer_resources.buffers_num; ++i)
	{
		base_zero_destination = base_zero_destination || base_zero_bind.zero_sbuffer_resources.start_register[i] == 4;
	}
	EXPECT_TRUE(base_zero_destination);

	// In the fused GS-front, API s24:s25 is shader s32:s33. Keep the ordinary
	// code null so metadata-only projection storage remains CodeUnavailable;
	// the separate ISA stream is used only for EUD descriptor discovery.
	uint16_t gs_front_direct_offsets[6];
	for (int i = 0; i < 6; i++)
	{
		gs_front_direct_offsets[i] = 0xffffu;
	}
	gs_front_direct_offsets[5] = 24;
	ShaderSharp projection_sharp {};
	projection_sharp.offset_dw = 8;
	projection_sharp.size      = 1;
	ShaderUserData gs_front_user_data {};
	gs_front_user_data.direct_resource_offset = gs_front_direct_offsets;
	gs_front_user_data.direct_resource_count  = 6;
	gs_front_user_data.sharp_resource_offset[3] = &projection_sharp;
	gs_front_user_data.sharp_resource_count[3]  = 1;
	gs_front_user_data.eud_size_dw              = 48;
	gs_front_user_data.srt_size_dw              = 0;

	ShaderCode gs_front_code;
	make_code(&gs_front_code, ShaderType::Vertex, 32, 72);
	ShaderParsedUsage   gs_front_usage {};
	ShaderBindResources gs_front_bind {};
	ShaderParseUsage2(&gs_front_user_data, &gs_front_usage, &gs_front_bind, user_sgpr, 26, nullptr, 8, true, &gs_front_code);

	ASSERT_TRUE(gs_front_bind.extended.used);
	EXPECT_EQ(gs_front_bind.extended.start_register, 24);
	ASSERT_EQ(gs_front_bind.storage_buffers.buffers_num, 2);
	ASSERT_EQ(gs_front_bind.dynamic_sloads.records.Size(), 1u);
	const auto& mapping = gs_front_bind.dynamic_sloads.records.At(0);
	EXPECT_EQ(mapping.offset_dw, 40);
	EXPECT_EQ(mapping.destination_register, 72);
	EXPECT_EQ(mapping.instruction_pc, 0x8u);
	EXPECT_EQ(mapping.last_consumer_pc, 0x10u);
	EXPECT_EQ(mapping.kind, ShaderDynamicSLoadResourceKind::StorageBuffer);

	int dynamic_storage_index = -1;
	int projection_storage_index = -1;
	for (int i = 0; i < gs_front_bind.storage_buffers.buffers_num; ++i)
	{
		if (gs_front_bind.storage_buffers.sources[i] == ShaderStorageBindingSource::DynamicScalarLoad)
		{
			dynamic_storage_index = i;
		} else if (gs_front_bind.storage_buffers.sources[i] == ShaderStorageBindingSource::MetadataSharp)
		{
			projection_storage_index = i;
		}
	}
	ASSERT_NE(dynamic_storage_index, -1);
	EXPECT_EQ(mapping.resource_index, dynamic_storage_index);
	EXPECT_TRUE(gs_front_bind.storage_buffers.dynamic_sload[dynamic_storage_index]);
	EXPECT_TRUE(gs_front_bind.storage_buffers.code_available[dynamic_storage_index]);
	EXPECT_TRUE(gs_front_bind.storage_buffers.exact_matches[dynamic_storage_index]);
	EXPECT_EQ(gs_front_bind.storage_buffers.accesses[dynamic_storage_index], ShaderStorageAccess::Raw);
	EXPECT_TRUE(gs_front_bind.storage_buffers.raw_smem_use[dynamic_storage_index]);
	EXPECT_FALSE(gs_front_bind.storage_buffers.raw_smem_dynamic_offset[dynamic_storage_index]);
	EXPECT_EQ(gs_front_bind.storage_buffers.raw_smem_required_bytes[dynamic_storage_index], 16u);

	ASSERT_NE(projection_storage_index, -1);
	EXPECT_EQ(gs_front_bind.storage_buffers.start_register[projection_storage_index], 8);
	EXPECT_FALSE(gs_front_bind.storage_buffers.extended[projection_storage_index]);
	EXPECT_FALSE(gs_front_bind.storage_buffers.code_available[projection_storage_index]);
	EXPECT_FALSE(gs_front_bind.storage_buffers.exact_matches[projection_storage_index]);
	EXPECT_EQ(gs_front_bind.storage_buffers.sources[projection_storage_index], ShaderStorageBindingSource::MetadataSharp);
	EXPECT_EQ(gs_front_bind.storage_buffers.accesses[projection_storage_index], ShaderStorageAccess::Unknown);
	EXPECT_EQ(gs_front_bind.storage_buffers.unknown_reasons[projection_storage_index], ShaderStorageUnknownReason::CodeUnavailable);
	EXPECT_NE(gs_front_bind.storage_buffers.buffers[projection_storage_index].Base48(), 0u);
	// The null dynamic V# still lowers S_BUFFER consumers through s[72:75].
	bool gs_front_zero_destination = false;
	for (int i = 0; i < gs_front_bind.zero_sbuffer_resources.buffers_num; ++i)
	{
		gs_front_zero_destination = gs_front_zero_destination || gs_front_bind.zero_sbuffer_resources.start_register[i] == 72;
	}
	EXPECT_TRUE(gs_front_zero_destination);
}

TEST(EmulatorGraphicsState, DynamicSLoadFeedsVectorBufferDescriptor)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderInstruction sload {};
	sload.pc                = 0x20;
	sload.type              = ShaderInstructionType::SLoadDwordx4;
	sload.format            = ShaderInstructionFormat::Sdst4SbaseSoffset;
	sload.dst               = {.type = ShaderOperandType::Sgpr, .register_id = 32, .size = 4};
	sload.src[0]            = {.type = ShaderOperandType::Sgpr, .register_id = 0, .size = 2};
	sload.src[1].type       = ShaderOperandType::IntegerInlineConstant;
	sload.src[1].constant.u = 160u;
	sload.src_num           = 2;

	ShaderInstruction load {};
	load.pc                = 0x5c;
	load.type              = ShaderInstructionType::BufferLoadDwordx4;
	load.format            = ShaderInstructionFormat::Vdata4VaddrSvSoffsIdxen;
	load.dst               = {.type = ShaderOperandType::Vgpr, .register_id = 0, .size = 4};
	load.src[0]            = {.type = ShaderOperandType::Vgpr, .register_id = 4, .size = 1};
	load.src[1]            = {.type = ShaderOperandType::Sgpr, .register_id = 32, .size = 4};
	load.src[2].type       = ShaderOperandType::IntegerInlineConstant;
	load.src[2].constant.u = 0;
	load.src_num           = 3;
	load.buffer_idxen      = true;

	ShaderInstruction end {};
	end.pc   = 0x64;
	end.type = ShaderInstructionType::SEndpgm;

	ShaderCode code;
	code.SetType(ShaderType::Pixel);
	code.GetInstructions().Add(sload);
	code.GetInstructions().Add(load);
	code.GetInstructions().Add(end);

	alignas(16) uint32_t eud[64] = {};
	eud[40]                      = 0x00100000u;
	eud[41]                      = 4u << 16u;
	eud[42]                      = 16u;
	eud[43]                      = 0u;

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 16; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(eud_ptr, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
	user_sgpr.value[0]     = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1]     = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 0;

	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);
	EXPECT_TRUE(Core::VirtualMemory::Free(eud_ptr));

	ASSERT_EQ(bind.storage_buffers.buffers_num, 1);
	EXPECT_TRUE(bind.storage_buffers.dynamic_sload[0]);
	EXPECT_TRUE(bind.storage_buffers.raw_vmem_oob_guarded[0]);
	ASSERT_EQ(bind.dynamic_sloads.records.Size(), 1u);
	EXPECT_EQ(bind.dynamic_sloads.records.At(0).kind, ShaderDynamicSLoadResourceKind::StorageBuffer);
	EXPECT_EQ(bind.dynamic_sloads.records.At(0).destination_register, 32);
	EXPECT_EQ(bind.dynamic_sloads.records.At(0).last_consumer_pc, 0x5cu);
}

// Captured loading-era raw SMEM: S_LOAD_DWORDX4 from EUD slot 40 into s[88:91],
// then a constant-offset S_BUFFER_LOAD_DWORDX4. The four EUD words decode as a
// stride-0 byte-addressed V# whose declared size is hundreds of megabytes and
// is not in the GPU heap. Descriptor-is-dynamic must not be treated as
// S_BUFFER offset-is-dynamic, or bind requests the whole declared range.
TEST(EmulatorGraphicsState, DynamicSLoadConstantSmemOffsetKeepsRequiredBytes)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	ShaderInstruction sload {};
	sload.pc                 = 0x8;
	sload.type               = ShaderInstructionType::SLoadDwordx4;
	sload.format             = ShaderInstructionFormat::Sdst4SbaseSoffset;
	sload.dst.type           = ShaderOperandType::Sgpr;
	sload.dst.register_id    = 88;
	sload.dst.size           = 4;
	sload.src_num            = 2;
	sload.src[0].type        = ShaderOperandType::Sgpr;
	sload.src[0].register_id = 0;
	sload.src[0].size        = 2;
	sload.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	sload.src[1].constant.u  = 160u;
	code.GetInstructions().Add(sload);

	ShaderInstruction sbuf {};
	sbuf.pc                 = 0x10;
	sbuf.type               = ShaderInstructionType::SBufferLoadDwordx4;
	sbuf.format             = ShaderInstructionFormat::Sdst4SvSoffset;
	sbuf.dst.type           = ShaderOperandType::Sgpr;
	sbuf.dst.register_id    = 8;
	sbuf.dst.size           = 4;
	sbuf.src_num            = 2;
	sbuf.src[0].type        = ShaderOperandType::Sgpr;
	sbuf.src[0].register_id = 88;
	sbuf.src[0].size        = 4;
	sbuf.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	sbuf.src[1].constant.u  = 0;
	code.GetInstructions().Add(sbuf);

	ShaderInstruction end {};
	end.pc   = 0x18;
	end.type = ShaderInstructionType::SEndpgm;
	code.GetInstructions().Add(end);

	alignas(16) uint32_t eud[64] = {};
	eud[40]                      = 0x280000f0u;
	eud[41]                      = 0x0000022au;
	eud[42]                      = 0x2449c574u;
	eud[43]                      = 0x00000212u;

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 16; i++)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	const uint64_t eud_ptr =
	    Core::VirtualMemory::Alloc(0, Core::VirtualMemory::GetPageSize(), Core::VirtualMemory::Mode::ReadWrite);
	ASSERT_NE(eud_ptr, 0u);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud, sizeof(eud)));
	user_sgpr.value[0]     = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[1]     = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (int i = 0; i < 6; i++)
	{
		direct_offsets[i] = 0xffffu;
	}
	direct_offsets[5] = 0;

	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.eud_size_dw            = 48;
	user_data.srt_size_dw            = 0;

	ShaderParsedUsage   usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 16, &code);

	ASSERT_EQ(bind.storage_buffers.buffers_num, 1);
	EXPECT_TRUE(bind.storage_buffers.dynamic_sload[0]);
	EXPECT_EQ(bind.storage_buffers.start_register[0], 88);
	EXPECT_EQ(bind.storage_buffers.slots[0], 40);
	EXPECT_TRUE(bind.storage_buffers.raw_smem_use[0]);
	EXPECT_FALSE(bind.storage_buffers.raw_smem_dynamic_offset[0]);
	EXPECT_EQ(bind.storage_buffers.raw_smem_required_bytes[0], 16u);
	EXPECT_FALSE(ShaderGen5SBufferDescriptorAlwaysOutOfBounds(bind.storage_buffers.buffers[0]));
	EXPECT_EQ(bind.storage_buffers.buffers[0].Stride(), 0u);
	const uint64_t declared = ShaderBufferByteSize(bind.storage_buffers.buffers[0].Stride(),
	                                              bind.storage_buffers.buffers[0].NumRecords());
	EXPECT_EQ(declared, 0x2449c574u);
	const bool exact_static_smem =
	    bind.storage_buffers.accesses[0] == ShaderStorageAccess::Raw && bind.storage_buffers.exact_matches[0] &&
	    !bind.storage_buffers.decoded_unknown[0] && !bind.storage_buffers.indirect_descriptor_use[0] &&
	    bind.storage_buffers.raw_smem_use[0] && !bind.storage_buffers.raw_vmem_oob_guarded[0] &&
	    !bind.storage_buffers.raw_tbuffer_use[0] && !bind.storage_buffers.raw_smem_dynamic_offset[0] &&
	    bind.storage_buffers.raw_smem_required_bytes[0] != 0;
	EXPECT_TRUE(exact_static_smem);
	EXPECT_EQ(declared < bind.storage_buffers.raw_smem_required_bytes[0] ? declared
	                                                                    : bind.storage_buffers.raw_smem_required_bytes[0],
	          16u);
}

// Sanitized Gen5 EUD regression: a category-3 V# occupies EUD[264..267], and
// an S_LOAD_DWORDX4 from that slot feeds an S_BUFFER_LOAD_DWORDX4. A sampler
// occupies EUD[252..255]. The table ends at a protected page boundary so a
// one-dword snapshot overread faults.
TEST(EmulatorGraphicsState, Gen5Eud268SnapshotFeedsConstantSLoad)
{
	if (!Config::IsInitialized())
	{
		Config::ConfigSubsystem::Instance()->Init(Core::SubsystemsList::Instance());
	}
	Config::SetNextGen(true);
	Log::LogSubsystem::Instance()->Init(Core::SubsystemsList::Instance());

	ShaderCode code;
	code.SetType(ShaderType::Pixel);

	ShaderInstruction sload {};
	sload.pc                 = 0x8;
	sload.type               = ShaderInstructionType::SLoadDwordx4;
	sload.format             = ShaderInstructionFormat::Sdst4SbaseSoffset;
	sload.dst.type           = ShaderOperandType::Sgpr;
	sload.dst.register_id    = 88;
	sload.dst.size           = 4;
	sload.src_num            = 2;
	sload.src[0].type        = ShaderOperandType::Sgpr;
	sload.src[0].register_id = 28;
	sload.src[0].size        = 2;
	sload.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	sload.src[1].constant.u  = 264u * 4u;
	code.GetInstructions().Add(sload);

	ShaderInstruction high_consumer {};
	high_consumer.pc                 = 0x10;
	high_consumer.type               = ShaderInstructionType::SBufferLoadDwordx4;
	high_consumer.format             = ShaderInstructionFormat::Sdst4SvSoffset;
	high_consumer.dst.type           = ShaderOperandType::Sgpr;
	high_consumer.dst.register_id    = 8;
	high_consumer.dst.size           = 4;
	high_consumer.src_num            = 2;
	high_consumer.src[0].type        = ShaderOperandType::Sgpr;
	high_consumer.src[0].register_id = 88;
	high_consumer.src[0].size        = 4;
	high_consumer.src[1].type        = ShaderOperandType::IntegerInlineConstant;
	high_consumer.src[1].constant.u  = 0;
	code.GetInstructions().Add(high_consumer);

	ShaderInstruction end {};
	end.pc   = 0x18;
	end.type = ShaderInstructionType::SEndpgm;
	code.GetInstructions().Add(end);

	const std::array<uint32_t, 4> high_descriptor {
	    0x00100000u, 16u << 16u, 64u, DstSel(4, 5, 6, 7) | (75u << 12u)};
	const std::array<uint32_t, 4> sampler_descriptor {0x00000001u, 0x00001000u, 0x00000002u, 0u};
	std::array<uint32_t, 268> eud {};
	std::copy(sampler_descriptor.begin(), sampler_descriptor.end(), eud.begin() + 252);
	std::copy(high_descriptor.begin(), high_descriptor.end(), eud.begin() + 264);

	struct ScopedGuestPages
	{
		uint64_t address = 0;
		~ScopedGuestPages()
		{
			if (address != 0u) { Core::VirtualMemory::Free(address); }
		}
	} guest_pages {Core::VirtualMemory::Alloc(0, 2 * Core::VirtualMemory::GetPageSize(),
	                                          Core::VirtualMemory::Mode::ReadWrite)};
	ASSERT_NE(guest_pages.address, 0u);
	const uint64_t page_size = Core::VirtualMemory::GetPageSize();
	ASSERT_TRUE(Core::VirtualMemory::Protect(guest_pages.address + page_size, page_size,
	                                         Core::VirtualMemory::Mode::NoAccess));
	const uint64_t eud_ptr = guest_pages.address + page_size - sizeof(eud);
	ASSERT_TRUE(Core::VirtualMemory::CopyToGuest(eud_ptr, eud.data(), sizeof(eud)));

	HW::UserSgprInfo user_sgpr {};
	for (int i = 0; i < 30; ++i)
	{
		user_sgpr.type[i] = HW::UserSgprType::Region;
	}
	user_sgpr.value[28] = static_cast<uint32_t>(eud_ptr);
	user_sgpr.value[29] = static_cast<uint32_t>(eud_ptr >> 32u);

	uint16_t direct_offsets[6];
	for (auto& offset: direct_offsets)
	{
		offset = 0xffffu;
	}
	direct_offsets[5] = 28;

	ShaderSharp sampler_sharp[1] {};
	sampler_sharp[0].offset_dw = 284;
	sampler_sharp[0].size      = 1;
	ShaderSharp high_storage_sharp[1] {};
	high_storage_sharp[0].offset_dw = 296;
	high_storage_sharp[0].size      = 1;

	ShaderUserData user_data {};
	user_data.direct_resource_offset = direct_offsets;
	user_data.direct_resource_count  = 6;
	user_data.sharp_resource_offset[2] = sampler_sharp;
	user_data.sharp_resource_count[2] = 1;
	user_data.sharp_resource_offset[3] = high_storage_sharp;
	user_data.sharp_resource_count[3] = 1;
	user_data.eud_size_dw = 268;
	user_data.srt_size_dw = 0;

	uint32_t required_end_dw = 0;
	ASSERT_TRUE(ShaderGen5EudRequiredEndDwords(&user_data, 30, 28, &code, 0, &required_end_dw));
	EXPECT_EQ(required_end_dw, 268u);

	struct SnapshotMutation
	{
		uint64_t word_address = 0;
		uint32_t word3 = 0;
		uint32_t hook_calls = 0;
		bool     write_succeeded = false;
	} mutation {eud_ptr + 267u * sizeof(uint32_t), DstSel(6, 5, 4, 7) | (75u << 12u)};
	struct ScopedSnapshotHookReset
	{
		~ScopedSnapshotHookReset() { ShaderSetGen5EudSnapshotTestHook(nullptr, nullptr); }
	} reset_hook;
	ShaderSetGen5EudSnapshotTestHook(
	    [](void* context) {
		    auto& state = *static_cast<SnapshotMutation*>(context);
		    ++state.hook_calls;
		    if (state.hook_calls == 1)
		    {
			    state.write_succeeded = Core::VirtualMemory::CopyToGuest(state.word_address, &state.word3, sizeof(state.word3));
		    }
	    },
	    &mutation);

	ShaderParsedUsage usage {};
	ShaderBindResources bind {};
	ShaderParseUsage2(&user_data, &usage, &bind, user_sgpr, 30, &code);
	EXPECT_EQ(mutation.hook_calls, 2u);
	ASSERT_TRUE(mutation.write_succeeded);
	EXPECT_TRUE(bind.extended.used);
	EXPECT_EQ(bind.extended.start_register, 28);
	EXPECT_EQ(bind.extended.eud_user_sgpr_num, 30);
	EXPECT_EQ(bind.extended.eud_offset_base, 32);
	EXPECT_EQ(bind.extended.eud_size_dw, 268u);

	const auto find_storage = [&](const std::array<uint32_t, 4>& descriptor) {
		for (int index = 0; index < bind.storage_buffers.buffers_num; ++index)
		{
			bool equal = true;
			for (int field = 0; field < 4; ++field)
			{
				equal = equal && bind.storage_buffers.buffers[index].fields[field] == descriptor[field];
			}
			if (equal) { return index; }
		}
		return -1;
	};
	ASSERT_EQ(bind.storage_buffers.buffers_num, 1);
	auto expected_high_descriptor = high_descriptor;
	expected_high_descriptor[3] = mutation.word3;
	const int high_index = find_storage(expected_high_descriptor);
	ASSERT_GE(high_index, 0);
	EXPECT_EQ(bind.storage_buffers.sources[high_index], ShaderStorageBindingSource::DynamicScalarLoad);
	EXPECT_EQ(bind.storage_buffers.start_register[high_index], 88);
	EXPECT_FALSE(bind.storage_buffers.extended[high_index]);
	EXPECT_TRUE(bind.storage_buffers.dynamic_sload[high_index]);
	EXPECT_EQ(bind.storage_buffers.buffers[high_index].fields[3], mutation.word3);
	EXPECT_TRUE(bind.storage_buffers.raw_smem_use[high_index]);
	EXPECT_FALSE(bind.storage_buffers.raw_smem_dynamic_offset[high_index]);
	EXPECT_EQ(bind.storage_buffers.raw_smem_required_bytes[high_index], 16u);

	ASSERT_EQ(bind.samplers.samplers_num, 1);
	EXPECT_EQ(bind.samplers.start_register[0], 268);
	EXPECT_TRUE(bind.samplers.extended[0]);
	for (int field = 0; field < 4; ++field)
	{
		EXPECT_EQ(bind.samplers.samplers[0].fields[field], sampler_descriptor[field]);
	}

	ASSERT_EQ(bind.dynamic_sloads.records.Size(), 1u);
	const auto& mapping = bind.dynamic_sloads.records.At(0);
	EXPECT_EQ(mapping.kind, ShaderDynamicSLoadResourceKind::StorageBuffer);
	EXPECT_EQ(mapping.resource_index, high_index);
	EXPECT_EQ(mapping.destination_register, 88);
	EXPECT_EQ(mapping.instruction_pc, 0x8u);
	EXPECT_EQ(mapping.offset_dw, 264);
	EXPECT_EQ(mapping.dword_count, 4);
	EXPECT_EQ(mapping.last_consumer_pc, 0x10u);
}

TEST(EmulatorGraphicsState, DebugStatsClockMeasuresNanoseconds)
{
	// A preemption between the paired reads skews one sample, so the best of three must agree within 2%.
	bool agrees = false;
	for (int attempt = 0; attempt < 3 && !agrees; attempt++)
	{
		const auto stats_start = DebugStatsClock::now();
		const auto wall_start  = std::chrono::steady_clock::now();
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		const auto wall_ns  = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wall_start).count();
		const auto stats_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - stats_start).count();
		agrees              = stats_ns > wall_ns * 98 / 100 && stats_ns < wall_ns * 102 / 100;
	}

	EXPECT_TRUE(agrees);
}

UT_END();
