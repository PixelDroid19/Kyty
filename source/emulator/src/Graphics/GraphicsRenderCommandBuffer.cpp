#include "Emulator/Graphics/GraphicsRender.h"

#include "GraphicsRenderInternal.h"

#include "Kyty/Agent/Json.h"
#include "Kyty/Core/Common.h"
#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"
#include "Kyty/Core/Vector.h"

#include "Emulator/Agent/EventRing.h"
#include "Emulator/Graphics/CommandProcessorSubmissionSlots.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/DeferredStateCommands.h"
#include "Emulator/Graphics/DiagnosticDump.h"
#include "Emulator/Graphics/GpuDirtyPageTracker.h"
#include "Emulator/Graphics/GraphicContext.h"
#include "Emulator/Graphics/GraphicsRun.h"
#include "Emulator/Graphics/PresentationFsr3.h"
#include "Emulator/Graphics/Objects/GpuMemory.h"
#include "Emulator/Graphics/Objects/GpuMemoryTransientBuffer.h"
#include "Emulator/Graphics/Objects/IndexBuffer.h"
#include "Emulator/Graphics/Objects/Label.h"
#include "Emulator/Graphics/Objects/VideoOutBuffer.h"
#include "Emulator/Graphics/SampleLocations.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Graphics/ShaderProgramSnapshot.h"
#include "Emulator/Graphics/Utils.h"
#include "Emulator/Graphics/VideoOut.h"
#include "Emulator/Graphics/VulkanRenderResolutionCapability.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Log.h"
#include "Emulator/Ports/ProgressPort.h"
#include "Emulator/Profiler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <cinttypes>
#include <cstring>
#include <cstdio>
#include <immintrin.h>
#include <cstdlib>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

// IWYU pragma: no_forward_declare VkImageView_T

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {


// CommandBuffer methods + TransientBufferPool

namespace {

// One transport set holds the five host transport buffers; a recording needs
// one set per draw tile, and tiles are bounded per draw.
constexpr uint32_t kTransportBindingsMax = 5;
constexpr uint32_t kTransportSetsMax     = 1024;
constexpr uint32_t kTimestampsPerPool = 1024;

VulkanSubmitAttemptTrail g_submit_fault_trail;

const char* VulkanSubmitKindName(VulkanSubmitKind kind)
{
	switch (kind)
	{
		case VulkanSubmitKind::CommandBuffer: return "command_buffer";
		case VulkanSubmitKind::SemaphoreCommandBuffer: return "semaphore_command_buffer";
		case VulkanSubmitKind::TileDetile: return "tile_detile";
	}
	return "unknown";
}

std::string OptionalUnsigned(bool known, uint64_t value)
{
	return known ? std::to_string(value) : std::string("null");
}

std::string SubmitFaultContextJson(const VulkanSubmitAttempt& context)
{
	const bool guest = context.has_guest_context;
	return "\"queue\":" + std::to_string(context.queue) + ",\"slot\":" + std::to_string(context.command_buffer_slot) +
	       ",\"host_sequence\":" + OptionalUnsigned(context.has_host_submission, context.host_submission_sequence) +
	       ",\"guest_submit\":" + OptionalUnsigned(guest, context.guest_submit) +
	       ",\"presented_frame\":" + std::to_string(context.presented_frame) +
	       ",\"pm4_op\":" + OptionalUnsigned(guest, context.pm4_op) + ",\"pm4_dw\":" + OptionalUnsigned(guest, context.pm4_dw);
}

std::string SubmitFaultAttemptJson(const VulkanSubmitAttempt& entry)
{
	return "{\"attempt\":" + std::to_string(entry.attempt) + ",\"kind\":" +
	       ::Kyty::Agent::JsonString(VulkanSubmitKindName(entry.kind)) + ',' + SubmitFaultContextJson(entry) +
	       ",\"semaphore\":" + (entry.signals_semaphore ? "true" : "false") +
	       ",\"completed\":" + (entry.completed ? "true" : "false") +
	       ",\"result\":" + std::to_string(static_cast<int>(entry.result)) + '}';
}

std::string SubmitFaultReportJson(const char* stage, VkResult result, const VulkanSubmitAttemptSnapshot& snapshot,
                                 const VulkanSubmitAttempt* immediate, const VulkanSubmitAttempt* context)
{
	char bounded_stage[65] {};
	std::snprintf(bounded_stage, sizeof(bounded_stage), "%.64s", stage != nullptr ? stage : "unknown");
	std::string report = "{\"schema\":\"vulkan_submit_fault\",\"version\":2,\"stage\":" +
	                     ::Kyty::Agent::JsonString(bounded_stage) + ",\"result\":" + std::to_string(static_cast<int>(result)) +
	                     ",\"count\":" + std::to_string(snapshot.count) + ",\"dropped\":" + std::to_string(snapshot.dropped) +
	                     ",\"completed_means\":\"submit_return_not_fence\",\"immediate_tracked\":" +
	                     (immediate != nullptr && immediate->attempt != 0u ? "true" : "false") +
	                     ",\"immediate\":" + (immediate != nullptr ? SubmitFaultAttemptJson(*immediate) : "null") +
	                     ",\"command_buffer_context\":" + (context != nullptr ? '{' + SubmitFaultContextJson(*context) + '}' : "null") +
	                     ",\"entries\":[";
	for (uint32_t i = 0; i < snapshot.count; ++i)
	{
		if (i != 0u)
		{
			report += ',';
		}
		report += SubmitFaultAttemptJson(snapshot.entries[i]);
	}
	return report + "]}\n";
}

const char* WriteSubmitFaultReport(const char* stage, VkResult result, const VulkanSubmitAttemptSnapshot& snapshot,
                                  const VulkanSubmitAttempt* immediate, const VulkanSubmitAttempt* context)
{
	const char* path = std::getenv("KYTY_SUBMIT_FAULT_REPORT");
	if (path == nullptr || path[0] == '\0')
	{
		return "disabled";
	}
	const auto report = SubmitFaultReportJson(stage, result, snapshot, immediate, context);
	if (report.size() > 8192u)
	{
		return "size_limit";
	}
	// Explicit process-local scratch path only. Never overwrite earlier evidence
	// or follow an existing FIFO/symlink, and never retry the fatal operation.
	auto* file = std::fopen(path, "wbx");
	if (file == nullptr)
	{
		return "open_failed";
	}
	const bool written = std::fwrite(report.data(), 1, report.size(), file) == report.size();
	const bool closed = std::fclose(file) == 0;
	return written && closed ? "written" : "write_failed";
}

void PublishSubmitFaultEvent(VkResult result, const VulkanSubmitAttemptSnapshot& snapshot, const char* report_status,
                             const char* draws_status, const VulkanSubmitAttempt* context)
{
	char message[Emulator::Agent::kAgentEventMessageMax] {};
	if (context != nullptr)
	{
		const auto sequence = OptionalUnsigned(context->has_host_submission, context->host_submission_sequence);
		std::snprintf(message, sizeof(message), "result=%d report=%s queue=%" PRIu32 " slot=%" PRIu32 " host_sequence=%s draws=%s",
		              static_cast<int>(result), report_status, context->queue, context->command_buffer_slot, sequence.c_str(),
		              draws_status);
	} else
	{
		std::snprintf(message, sizeof(message), "result=%d report=%s count=%" PRIu32 " dropped=%" PRIu64 " draws=%s",
		              static_cast<int>(result), report_status, snapshot.count, snapshot.dropped, draws_status);
	}
	Emulator::Agent::EventRing::Instance().Push(Emulator::Agent::EventKind::Fatal, "device_lost", message);
}

constexpr uint32_t kRecentDrawDefaultCapacity = 64;

std::atomic<uint64_t> g_skipped_invalid_vertex_shader {0};
std::atomic<uint64_t> g_skipped_unsupported_ge_state {0};

std::string WriteProgramSnapshotReport(const char* directory, const char* name, const ShaderProgramSnapshot& snapshot,
                                      DiagnosticDumpWriter& writer)
{
	const auto status = snapshot.words.empty() ? DiagnosticDumpStatus::InvalidData :
	    writer.Write(directory, name, snapshot.words.data(), snapshot.words.size() * sizeof(uint32_t));
	return "{\"snapshot\":" + ::Kyty::Agent::JsonString(ShaderProgramSnapshotStatusName(snapshot.status)) +
	       ",\"mapped_bytes\":" + std::to_string(snapshot.mapped_bytes) +
	       ",\"captured_bytes\":" + std::to_string(snapshot.words.size() * sizeof(uint32_t)) +
	       ",\"file\":" + ::Kyty::Agent::JsonString(name) +
	       ",\"write\":" + ::Kyty::Agent::JsonString(DiagnosticDumpStatusName(status)) + '}';
}

std::string WriteSkippedProgramReport(const char* directory, const char* name, uint64_t address)
{
	return WriteProgramSnapshotReport(directory, name, ShaderSnapshotMappedProgram(address), DiagnosticDumpProcessWriter());
}

// Opt-in KYTY_SKIPPED_DRAW_REPORT=<prefix>: the first skip of each reason is
// written once to <prefix>-<reason>.json with exclusive creation, so the
// evidence survives an event ring that later rolls over.
void WriteSkippedDrawReport(const char* reason, const char* detail, const GraphicsSkippedGeState* ge_state)
{
	const char* prefix = std::getenv("KYTY_SKIPPED_DRAW_REPORT");
	if (prefix == nullptr || prefix[0] == '\0')
	{
		return;
	}
	const std::string path = std::string(prefix) + "-" + reason + ".json";
	if (path.size() > 1023u)
	{
		return;
	}
	auto* file = std::fopen(path.c_str(), "wbx");
	if (file == nullptr)
	{
		return;
	}
	const auto presented_frame = WindowGetPresentedFrameNum();
	char bounded_detail[161] {};
	std::snprintf(bounded_detail, sizeof(bounded_detail), "%.160s", detail != nullptr ? detail : "");
	std::string programs = "null";
	const char* program_directory = std::getenv("KYTY_SKIPPED_SHADER_DUMP");
	if (ge_state != nullptr && program_directory != nullptr && program_directory[0] != '\0')
	{
		programs = "{\"es\":" + WriteSkippedProgramReport(program_directory, "skipped-ge-es.bin", ge_state->es_program) +
		           ",\"gs_back\":" + WriteSkippedProgramReport(program_directory, "skipped-ge-gs-back.bin", ge_state->gs_back_program) + '}';
	}
	const std::string report = "{\"schema\":\"guest_draw_skipped\",\"version\":2,\"reason\":" + ::Kyty::Agent::JsonString(reason) +
	                           ",\"detail\":" + ::Kyty::Agent::JsonString(bounded_detail) +
	                           ",\"ge_state\":" + (ge_state != nullptr ? GraphicsSkippedGeStateJson(*ge_state) : "null") +
	                           ",\"program_snapshots\":" + programs +
	                           ",\"presented_frame\":" + std::to_string(presented_frame) + "}\n";
	if (report.size() <= 8192u)
	{
		(void)std::fwrite(report.data(), 1, report.size(), file);
	}
	(void)std::fclose(file);
}

thread_local VulkanRecentDrawPacket g_recent_draw_packet;

const char* VulkanRecentDrawKindName(VulkanRecentDrawKind kind)
{
	switch (kind)
	{
		case VulkanRecentDrawKind::DrawIndexed: return "draw_indexed";
		case VulkanRecentDrawKind::Draw: return "draw";
		case VulkanRecentDrawKind::Dispatch: return "dispatch";
	}
	return "unknown";
}

std::string OptionalChecksum(bool known, uint64_t value)
{
	if (!known)
	{
		return "null";
	}
	char data[24] {};
	std::snprintf(data, sizeof(data), "\"0x%016" PRIx64 "\"", value);
	return data;
}

bool NativeWaveInputSensitive(const ShaderNativeWaveInfo& wave)
{
	switch (wave.proof)
	{
		case ShaderNativeWaveProof::ExactSubgroup:
		case ShaderNativeWaveProof::QuadLocal:
		case ShaderNativeWaveProof::FragmentNeutral32:
		case ShaderNativeWaveProof::FragmentPartialWave: return true;
		case ShaderNativeWaveProof::Unclassified:
		case ShaderNativeWaveProof::LaneLocal: return false;
	}
	return false;
}

std::string NativeWaveDrawJson(const GraphicsNativeWaveDrawInfo& draw)
{
	return "{\"count\":" + OptionalUnsigned(draw.count.has_value(), draw.count.value_or(0)) +
	       ",\"indexed\":" + (draw.indexed.has_value() ? (*draw.indexed ? "true" : "false") : "null") +
	       ",\"index_type\":" + OptionalUnsigned(draw.index_type.has_value(), draw.index_type.value_or(0)) +
	       ",\"first_instance\":" + OptionalUnsigned(draw.first_instance.has_value(), draw.first_instance.value_or(0)) +
	       ",\"instance_count\":" + OptionalUnsigned(draw.instance_count.has_value(), draw.instance_count.value_or(0)) +
	       ",\"index_address\":" + OptionalChecksum(draw.index_address.has_value(), draw.index_address.value_or(0)) +
	       ",\"vertex_offset_add\":" + (draw.vertex_offset_add ? std::to_string(*draw.vertex_offset_add) : "null") +
	       ",\"draw_modifier\":" + OptionalChecksum(draw.draw_modifier.has_value(), draw.draw_modifier.value_or(0)) +
	       ",\"primitive_type\":" + OptionalUnsigned(draw.primitive_type.has_value(), draw.primitive_type.value_or(0)) +
	       ",\"index_offset\":" + OptionalUnsigned(draw.index_offset.has_value(), draw.index_offset.value_or(0)) + '}';
}

std::string NativeWaveInputMetadataJson(const GraphicsSkippedGeState& state, const ShaderNativeWaveInfo& wave,
                                        uint32_t requested_subgroup_size, const GraphicsNativeWaveDrawInfo& draw)
{
	char bounded_reason[162] {};
	std::snprintf(bounded_reason, sizeof(bounded_reason), "%.161s", wave.refusal_reason != nullptr ? wave.refusal_reason : "");
	const bool reason_truncated = std::strlen(bounded_reason) > 160u;
	bounded_reason[160] = '\0';
	return "{\"schema\":\"native_wave_input\",\"version\":1,\"stage\":\"vertex\","
	       "\"recorded_means\":\"input_observed_not_admitted_or_executed\",\"native_wave\":{\"guest_wave_size\":" +
	       std::to_string(wave.guest_wave_size) + ",\"proof\":" + std::to_string(static_cast<uint32_t>(wave.proof)) +
	       ",\"requested_subgroup_size\":" + std::to_string(requested_subgroup_size) +
	       ",\"refusal_pc\":" + std::to_string(wave.refusal_pc) +
	       ",\"refusal_reason\":" + (wave.refusal_reason != nullptr ? ::Kyty::Agent::JsonString(bounded_reason) : "null") +
	       ",\"refusal_reason_truncated\":" + (reason_truncated ? "true" : "false") +
	       "},\"draw\":" + NativeWaveDrawJson(draw) + ",\"ge_state\":" + GraphicsSkippedGeStateJson(state);
}

std::string RecentDrawArgumentsJson(const VulkanRecentDraw& draw)
{
	const bool dispatch = draw.kind == VulkanRecentDrawKind::Dispatch;
	if (dispatch)
	{
		return ",\"primitive\":null,\"count\":null,\"instances\":null,\"vertex_offset\":null,\"first_instance\":null,\"groups\":[" +
		       std::to_string(draw.groups[0]) + ',' + std::to_string(draw.groups[1]) + ',' + std::to_string(draw.groups[2]) + ']';
	}
	return ",\"primitive\":" + std::to_string(draw.primitive_type) + ",\"count\":" + std::to_string(draw.count) +
	       ",\"instances\":" + std::to_string(draw.instances) + ",\"vertex_offset\":" + std::to_string(draw.vertex_offset) +
	       ",\"first_instance\":" + std::to_string(draw.first_instance) + ",\"groups\":null";
}

std::string RecentDrawJson(const VulkanRecentDraw& draw)
{
	const bool dispatch = draw.kind == VulkanRecentDrawKind::Dispatch;
	// recorded is the only stage this record proves by itself; later stages are
	// joined from the same host submission and stay null until observed.
	return "{\"record\":" + std::to_string(draw.record) + ",\"kind\":" + ::Kyty::Agent::JsonString(VulkanRecentDrawKindName(draw.kind)) +
	       ",\"queue\":" + std::to_string(draw.queue) + ",\"slot\":" + std::to_string(draw.command_buffer_slot) +
	       ",\"host_sequence\":" + OptionalUnsigned(draw.has_host_submission, draw.host_submission_sequence) +
	       ",\"guest_submit\":" + std::to_string(draw.guest_submit) + ",\"pm4_op\":" + OptionalUnsigned(draw.has_pm4, draw.pm4_op) +
	       ",\"pm4_dw\":" + OptionalUnsigned(draw.has_pm4, draw.pm4_dw) + ",\"vs\":" + OptionalChecksum(!dispatch, draw.vs_checksum) +
	       ",\"ps\":" + OptionalChecksum(!dispatch, draw.ps_checksum) + ",\"cs\":" + OptionalChecksum(dispatch, draw.cs_checksum) +
	       RecentDrawArgumentsJson(draw) + ",\"host_commands\":" + std::to_string(draw.host_commands) +
	       ",\"recorded\":true,\"submit_called\":" + (draw.submit_called ? "true" : "null") +
	       ",\"submit_result\":" + (draw.submit_returned ? std::to_string(static_cast<int>(draw.submit_result)) : "null") +
	       ",\"gpu_completed\":" + (draw.fence_completed ? "true" : "null") + '}';
}

uint32_t RecentDrawCapacityFromEnvironment()
{
	const char* value = std::getenv("KYTY_RECENT_DRAW_CAPACITY");
	if (value == nullptr || value[0] == '\0')
	{
		return kRecentDrawDefaultCapacity;
	}
	char*      end    = nullptr;
	const auto parsed = std::strtoul(value, &end, 10);
	const bool valid  = value[0] >= '0' && value[0] <= '9' && *end == '\0' && parsed >= 1u &&
	                   parsed <= VulkanRecentDrawTrail::CAPACITY_MAX;
	return valid ? static_cast<uint32_t>(parsed) : 0u;
}

VulkanRecentDrawFault MakeRecentDrawFault(const char* stage, VkResult result, const VulkanSubmitAttempt* context)
{
	VulkanRecentDrawFault fault;
	fault.stage  = stage;
	fault.result = result;
	if (context != nullptr)
	{
		fault.has_context         = true;
		fault.queue               = context->queue;
		fault.command_buffer_slot = context->command_buffer_slot;
		fault.has_host_submission = context->has_host_submission;
		fault.host_sequence       = context->host_submission_sequence;
	}
	return fault;
}

const char* WriteRecentDrawFaultReport(const char* stage, VkResult result, const VulkanSubmitAttempt* context,
                                      const VulkanFaultSnapshot& snapshot)
{
	if (snapshot.draw_capacity == 0u)
	{
		return "disabled";
	}
	const auto report = VulkanRecentDrawReportJson(MakeRecentDrawFault(stage, result, context), snapshot.draw_capacity,
	                                               snapshot.draws.data(), snapshot.draw_count, snapshot.draw_dropped, snapshot.skipped);
	return VulkanWriteRecentDrawReport(std::getenv("KYTY_RECENT_DRAW_REPORT"), report);
}

} // namespace

std::string VulkanRecentDrawReportJson(const VulkanRecentDrawFault& fault, uint32_t capacity, const VulkanRecentDraw* draws,
                                       uint32_t count, uint64_t dropped, const GraphicsSkippedDrawCounts& skipped)
{
	char bounded_stage[65] {};
	std::snprintf(bounded_stage, sizeof(bounded_stage), "%.64s", fault.stage != nullptr ? fault.stage : "unknown");
	const std::string context =
	    fault.has_context ? "{\"queue\":" + std::to_string(fault.queue) + ",\"slot\":" + std::to_string(fault.command_buffer_slot) +
	                            ",\"host_sequence\":" + OptionalUnsigned(fault.has_host_submission, fault.host_sequence) + '}'
	                      : std::string("null");
	std::string report = "{\"schema\":\"vulkan_recent_draws\",\"version\":1,\"recorded_means\":\"command_recorded_not_executed\""
	                     ",\"gpu_completed_means\":\"command_buffer_fence_observed_signaled\",\"stage\":" +
	                     ::Kyty::Agent::JsonString(bounded_stage) + ",\"result\":" + std::to_string(static_cast<int>(fault.result)) +
	                     ",\"capacity\":" + std::to_string(capacity) + ",\"count\":" + std::to_string(count) +
	                     ",\"dropped\":" + std::to_string(dropped) + ",\"skipped_draws\":{\"invalid_vertex_shader\":" +
	                     std::to_string(skipped.invalid_vertex_shader) +
	                     ",\"unsupported_ge_state\":" + std::to_string(skipped.unsupported_ge_state) +
	                     "},\"command_buffer_context\":" + context + ",\"draws\":[";
	for (uint32_t i = 0; i < count && draws != nullptr; ++i)
	{
		if (i != 0u)
		{
			report += ',';
		}
		report += RecentDrawJson(draws[i]);
		if (report.size() > RECENT_DRAW_REPORT_BYTES_MAX)
		{
			return {};
		}
	}
	report += "]}\n";
	return report.size() <= RECENT_DRAW_REPORT_BYTES_MAX ? report : std::string {};
}

const char* VulkanWriteRecentDrawReport(const char* path, const std::string& report)
{
	if (path == nullptr || path[0] == '\0')
	{
		return "disabled";
	}
	if (report.empty())
	{
		return "size_limit";
	}
	// Same evidence policy as the submit-fault report: exclusive creation, no
	// overwrite, no retry and no effect on the original fatal path.
	auto* file = std::fopen(path, "wbx");
	if (file == nullptr)
	{
		return "open_failed";
	}
	const bool written = std::fwrite(report.data(), 1, report.size(), file) == report.size();
	const bool closed  = std::fclose(file) == 0;
	return written && closed ? "written" : "write_failed";
}

VulkanRecentDrawTrail* VulkanRecentDrawTraceTrail()
{
	static VulkanRecentDrawTrail* trail = []() -> VulkanRecentDrawTrail*
	{
		const char* path = std::getenv("KYTY_RECENT_DRAW_REPORT");
		if (!VulkanSubmitFaultTraceEnabled() || path == nullptr || path[0] == '\0')
		{
			return nullptr;
		}
		const uint32_t capacity = RecentDrawCapacityFromEnvironment();
		if (capacity == 0u)
		{
			return nullptr;
		}
		static VulkanRecentDrawTrail instance(capacity);
		return &instance;
	}();
	return trail;
}

VulkanRecentDrawPacket VulkanRecentDrawSetPacket(VulkanRecentDrawPacket packet)
{
	const auto previous  = g_recent_draw_packet;
	g_recent_draw_packet = packet;
	return previous;
}

void VulkanRecentDrawRecord(const CommandBuffer* buffer, VulkanRecentDraw draw)
{
	auto* trail = VulkanRecentDrawTraceTrail();
	if (trail == nullptr || buffer == nullptr)
	{
		return;
	}
	buffer->DescribeRecentDrawRecording(&draw);
	draw.has_pm4 = g_recent_draw_packet.valid;
	draw.pm4_op  = g_recent_draw_packet.valid ? g_recent_draw_packet.pm4_op : 0u;
	draw.pm4_dw  = g_recent_draw_packet.valid ? g_recent_draw_packet.pm4_dw : 0u;
	(void)trail->Record(draw);
}

std::string GraphicsSkippedGeStateJson(const GraphicsSkippedGeState& s)
{
	const auto raw_register = [](const GraphicsGeRawRegister& raw)
	{
		return "{\"value\":" + OptionalUnsigned(raw.known, raw.value) +
		       ",\"written\":" + (raw.written ? "true" : "false") +
		       ",\"known\":" + (raw.known ? "true" : "false") + '}';
	};
	std::string report = "{\"stages\":" + std::to_string(s.stages) +
	                     ",\"input_primitive\":" + std::to_string(s.input_primitive) +
	                     ",\"raw_registers\":{\"stages\":" + raw_register(s.stages_raw) +
	                     ",\"ge_control\":" + raw_register(s.ge_control_raw) +
	                     ",\"ge_user_vgpr_en\":" + raw_register(s.ge_user_vgpr_raw) +
	                     ",\"gs_resource1\":" + raw_register(s.gs_resource1_raw) +
	                     ",\"gs_resource2\":" + raw_register(s.gs_resource2_raw) +
	                     ",\"gs_resource3\":" + raw_register(s.gs_resource3_raw) + '}' +
	                     ",\"es_program\":" + OptionalChecksum(true, s.es_program) +
	                     ",\"gs_back_program\":" + OptionalChecksum(true, s.gs_back_program) +
	                     ",\"legacy_gs_program\":" + OptionalChecksum(true, s.legacy_gs_program) +
	                     ",\"gs_checksum\":" + OptionalChecksum(true, s.gs_checksum) +
	                     ",\"gs_user_data_address\":" + OptionalChecksum(true, s.gs_user_data_address) +
	                     ",\"es_resource1\":" + std::to_string(s.es_resource1) +
	                     ",\"gs_resource3\":" + std::to_string(s.gs_resource3) +
	                     ",\"gs_vgprs\":" + std::to_string(s.gs_vgprs) +
	                     ",\"gs_sgprs\":" + std::to_string(s.gs_sgprs) +
	                     ",\"float_mode\":" + std::to_string(s.float_mode) +
	                     ",\"lds_size\":" + std::to_string(s.lds_size) +
	                     ",\"es_vgpr_components\":" + std::to_string(s.es_vgpr_components) +
	                     ",\"gs_vgpr_components\":" + std::to_string(s.gs_vgpr_components) +
	                     ",\"user_sgpr_count\":" + std::to_string(s.user_sgpr_count) +
	                     ",\"max_vertex_out\":" + std::to_string(s.max_vertex_out) +
	                     ",\"output_primitive\":" + std::to_string(s.output_primitive) +
	                     ",\"ngg_subgroup_control\":" + std::to_string(s.ngg_subgroup_control) +
	                     ",\"max_output_per_subgroup\":" + std::to_string(s.max_output_per_subgroup) +
	                     ",\"gs_instance_count\":" + std::to_string(s.gs_instance_count) +
	                     ",\"gs_onchip_control\":" + std::to_string(s.gs_onchip_control) +
	                     ",\"esgs_ring_item_size\":" + std::to_string(s.esgs_ring_item_size) +
	                     ",\"index_format\":" + std::to_string(s.index_format) +
	                     ",\"primitive_group_size\":" + std::to_string(s.primitive_group_size) +
	                     ",\"vertex_group_size\":" + std::to_string(s.vertex_group_size) + ",\"user_sgprs\":[";
	for (size_t i = 0; i < s.user_sgprs.size(); ++i)
	{
		if (i != 0u)
		{
			report += ',';
		}
		report += std::to_string(s.user_sgprs[i]);
	}
	report += "],\"output_state\":";
	if (!s.output_state)
	{
		return report + "null}";
	}
	const auto& output = *s.output_state;
	report += "{\"effective_state_means\":\"emulator_state_not_raw_assignment\",\"raw_registers\":{\"vs_out_config\":" +
	          raw_register(output.vs_out_config_raw) + ",\"position_format\":" + raw_register(output.position_format_raw) +
	          ",\"output_control\":" + raw_register(output.output_control_raw) +
	          ",\"output_primitive\":" + raw_register(output.output_primitive_raw) +
	          "},\"pixel_program\":" + OptionalChecksum(true, output.pixel_program) +
	          ",\"pixel_checksum\":" + OptionalChecksum(true, output.pixel_checksum) +
	          ",\"pixel_embedded\":" + (output.pixel_embedded ? "true" : "false") +
	          ",\"pixel_embedded_id\":" + std::to_string(output.pixel_embedded_id) +
	          ",\"effective\":{\"vs_out_config\":" + std::to_string(output.vs_out_config) +
	          ",\"position_format\":" + std::to_string(output.position_format) +
	          ",\"output_control\":" + std::to_string(output.output_control) +
	          ",\"output_primitive\":" + std::to_string(output.output_primitive) +
	          ",\"pixel_input_enable\":" + std::to_string(output.pixel_input_enable) +
	          ",\"pixel_input_address\":" + std::to_string(output.pixel_input_address) +
	          ",\"pixel_input_control\":" + std::to_string(output.pixel_input_control) +
	          ",\"barycentric_control\":" + std::to_string(output.barycentric_control) +
	          ",\"interpolator_written_mask\":" + std::to_string(output.interpolator_written_mask) + ",\"interpolators\":[";
	for (size_t i = 0; i < output.interpolators.size(); ++i)
	{
		if (i != 0u) { report += ','; }
		report += std::to_string(output.interpolators[i]);
	}
	constexpr std::array<const char*, 11> mode_names = {"cull_front", "cull_back", "face", "poly_mode", "polymode_front_ptype",
	                                                  "polymode_back_ptype", "poly_offset_front_enable", "poly_offset_back_enable",
	                                                  "vtx_window_offset_enable", "provoking_vtx_last", "persp_corr_dis"};
	constexpr std::array<const char*, 12> clip_names = {"user_clip_planes", "user_clip_plane_mode", "dx_clip_space", "vertex_kill_any",
	                                                  "min_z_clip_disable", "max_z_clip_disable", "user_clip_plane_negate_y", "clip_disable",
	                                                  "user_clip_plane_cull_only", "cull_on_clipping_error_disable",
	                                                  "linear_attribute_clip_enable", "force_viewport_index_from_vs_enable"};
	const auto named_values = [&report](const auto& names, const auto& values)
	{
		for (size_t i = 0; i < names.size(); ++i)
		{
			if (i != 0u) { report += ','; }
			report += ::Kyty::Agent::JsonString(names[i]) + ':' + std::to_string(values[i]);
		}
	};
	report += "],\"raster_mode\":{";
	named_values(mode_names, output.raster_mode);
	report += "},\"clip_control\":{";
	named_values(clip_names, output.clip_control);
	return report + "}}}}";
}

const char* GraphicsNativeWaveInputReporter::Report(const char* prefix, const char* program_directory,
                                                   const GraphicsSkippedGeState& state, const ShaderNativeWaveInfo& wave,
                                                   uint32_t requested_subgroup_size, const GraphicsNativeWaveDrawInfo& draw)
{
	if (prefix == nullptr || prefix[0] == '\0')
	{
		return "disabled";
	}
	if (!NativeWaveInputSensitive(wave))
	{
		return "not_wave_sensitive";
	}
	if (m_claimed.exchange(true, std::memory_order_relaxed))
	{
		return "already_reported";
	}
	char path[1024] {};
	const int length = std::snprintf(path, sizeof(path), "%s-native-wave-input.json", prefix);
	if (length < 0 || static_cast<size_t>(length) >= sizeof(path))
	{
		return "path_too_long";
	}

	// Own the scalar metadata and both bounded program copies before filesystem
	// work. No memory lease is held across a write, and a back program is never
	// replaced with the legacy pseudo-stage address or an unbounded scan.
	std::string report = NativeWaveInputMetadataJson(state, wave, requested_subgroup_size, draw);
	const uint64_t es_address = state.es_program;
	const uint64_t gs_back_address = state.gs_back_program;
	std::string programs = "null";
	if (program_directory != nullptr && program_directory[0] != '\0')
	{
		const auto capture = [this](uint64_t address)
		{
			return m_capture != nullptr ? m_capture(address, kShaderProgramSnapshotBytesMax, m_capture_context) :
			                              ShaderSnapshotMappedProgram(address, kShaderProgramSnapshotBytesMax);
		};
		const auto es = capture(es_address);
		const auto gs_back = capture(gs_back_address);
		const auto es_report = WriteProgramSnapshotReport(program_directory, "native-wave-es.bin", es, m_writer);
		const auto gs_back_report = WriteProgramSnapshotReport(program_directory, "native-wave-gs-back.bin", gs_back, m_writer);
		programs = "{\"es\":" + es_report + ",\"gs_back\":" + gs_back_report + '}';
	}
	report += ",\"program_snapshots\":" + programs + "}\n";
	if (report.size() > NATIVE_WAVE_REPORT_BYTES_MAX)
	{
		return "size_limit";
	}
	// The shared report writer creates exclusively and returns the actual write
	// and close outcome. This does not count a skipped draw or publish an event.
	return VulkanWriteRecentDrawReport(path, report);
}

const char* GraphicsReportNativeWaveInput(const GraphicsSkippedGeState& state, const ShaderNativeWaveInfo& wave,
                                          uint32_t requested_subgroup_size, const GraphicsNativeWaveDrawInfo& draw)
{
	const char* prefix = std::getenv("KYTY_NATIVE_WAVE_REPORT");
	if (prefix == nullptr || prefix[0] == '\0')
	{
		return "disabled";
	}
	static GraphicsNativeWaveInputReporter reporter(DiagnosticDumpProcessWriter());
	return reporter.Report(prefix, std::getenv("KYTY_NATIVE_WAVE_SHADER_DUMP"), state, wave, requested_subgroup_size, draw);
}

namespace {

// Distinct skipped GE programs with their draw counts. The table is bounded:
// draws of further programs are counted in `overflow`.
struct SkippedProgramCensusEntry
{
	uint64_t gs_checksum     = 0;
	uint64_t es_program      = 0;
	uint64_t gs_back_program = 0;
	uint32_t stages          = 0;
	uint32_t input_primitive = 0;
	uint32_t max_vertex_out  = 0;
	uint32_t output_primitive = 0;
	uint32_t primitive_group = 0;
	uint32_t vertex_group    = 0;
	uint64_t draws           = 0;
};

constexpr size_t kSkippedProgramCensusMax = 32;

std::mutex                                                             g_skipped_census_mutex;
std::array<SkippedProgramCensusEntry, kSkippedProgramCensusMax> g_skipped_census {};
size_t                                                                 g_skipped_census_size = 0;
uint64_t                                                               g_skipped_census_overflow = 0;

void CountSkippedProgram(const GraphicsSkippedGeState& state)
{
	std::lock_guard<std::mutex> lock(g_skipped_census_mutex);
	for (size_t i = 0; i < g_skipped_census_size; ++i)
	{
		auto& entry = g_skipped_census[i];
		if (entry.gs_checksum == state.gs_checksum && entry.es_program == state.es_program &&
		    entry.gs_back_program == state.gs_back_program && entry.stages == state.stages &&
		    entry.input_primitive == state.input_primitive)
		{
			++entry.draws;
			return;
		}
	}
	if (g_skipped_census_size == kSkippedProgramCensusMax)
	{
		++g_skipped_census_overflow;
		return;
	}
	g_skipped_census[g_skipped_census_size++] = {state.gs_checksum, state.es_program, state.gs_back_program, state.stages,
	                                              state.input_primitive, state.max_vertex_out, state.output_primitive,
	                                              state.primitive_group_size, state.vertex_group_size, 1u};
}

// Opt-in KYTY_SKIPPED_DRAW_REPORT=<prefix>: <prefix>-skipped-census.json is
// rewritten at every milestone with the per-program draw counts seen so far.
void WriteSkippedProgramCensus()
{
	const char* prefix = std::getenv("KYTY_SKIPPED_DRAW_REPORT");
	if (prefix == nullptr || prefix[0] == '\0')
	{
		return;
	}
	const std::string path = std::string(prefix) + "-skipped-census.json";
	if (path.size() > 1023u)
	{
		return;
	}
	std::string report = "{\"schema\":\"guest_draw_skipped_census\",\"version\":2,\"programs\":[";
	{
		std::lock_guard<std::mutex> lock(g_skipped_census_mutex);
		for (size_t i = 0; i < g_skipped_census_size; ++i)
		{
			const auto& e = g_skipped_census[i];
			char        row[384] {};
			std::snprintf(row, sizeof(row),
			              "%s{\"gs_checksum\":\"0x%016llx\",\"es\":\"0x%llx\",\"gs_back\":\"0x%llx\",\"stages\":%u,"
			              "\"input_primitive\":%u,\"max_vertex_out\":%u,\"output_primitive\":%u,\"primitive_group\":%u,"
			              "\"vertex_group\":%u,\"draws\":%llu}",
			              i == 0 ? "" : ",", static_cast<unsigned long long>(e.gs_checksum), static_cast<unsigned long long>(e.es_program),
			              static_cast<unsigned long long>(e.gs_back_program), e.stages, e.input_primitive, e.max_vertex_out,
			              e.output_primitive, e.primitive_group, e.vertex_group, static_cast<unsigned long long>(e.draws));
			report += row;
		}
		report += "],\"overflow\":" + std::to_string(g_skipped_census_overflow) + "}\n";
	}
	if (auto* file = std::fopen(path.c_str(), "wb"); file != nullptr)
	{
		(void)std::fwrite(report.data(), 1, report.size(), file);
		(void)std::fclose(file);
	}
}

} // namespace

void GraphicsRecordSkippedDraw(GraphicsSkippedDrawReason reason, const char* detail, const GraphicsSkippedGeState* ge_state)
{
	const bool invalid_vs = reason == GraphicsSkippedDrawReason::InvalidVertexShader;
	auto&      counter    = invalid_vs ? g_skipped_invalid_vertex_shader : g_skipped_unsupported_ge_state;
	const uint64_t count  = counter.fetch_add(1, std::memory_order_relaxed) + 1u;
	if (ge_state != nullptr)
	{
		CountSkippedProgram(*ge_state);
	}
	if (!GraphicsSkippedDrawEventDue(count))
	{
		return;
	}
	WriteSkippedProgramCensus();
	const char* reason_name = invalid_vs ? "invalid_vertex_shader" : "unsupported_ge_state";
	char        message[Emulator::Agent::kAgentEventMessageMax] {};
	if (count == 1u)
	{
		std::snprintf(message, sizeof(message), "reason=%s %s", reason_name, detail != nullptr ? detail : "");
	} else
	{
		std::snprintf(message, sizeof(message), "reason=%s count=%llu", reason_name, static_cast<unsigned long long>(count));
	}
	Emulator::Agent::EventRing::Instance().Push(Emulator::Agent::EventKind::Warn, "draw_skipped", message);
	if (count == 1u)
	{
		WriteSkippedDrawReport(reason_name, detail, ge_state);
	}
}

GraphicsSkippedDrawCounts GraphicsGetSkippedDrawCounts()
{
	GraphicsSkippedDrawCounts counts;
	counts.invalid_vertex_shader = g_skipped_invalid_vertex_shader.load(std::memory_order_relaxed);
	counts.unsupported_ge_state  = g_skipped_unsupported_ge_state.load(std::memory_order_relaxed);
	return counts;
}

bool VulkanSubmitFaultTraceEnabled()
{
	static const bool enabled = []
	{
		const char* value = std::getenv("KYTY_SUBMIT_FAULT_TRACE");
		return value != nullptr && value[0] == '1' && value[1] == '\0';
	}();
	return enabled;
}

VulkanSubmitAttemptTrail* VulkanSubmitFaultTraceTrail()
{
	return VulkanSubmitFaultTraceEnabled() ? &g_submit_fault_trail : nullptr;
}

bool VulkanLatchFaultSnapshot(VulkanSubmitAttemptTrail* submits, VulkanRecentDrawTrail* draws, VkResult result,
                              VulkanFaultSnapshot* snapshot)
{
	if (submits == nullptr || snapshot == nullptr || !submits->LatchDeviceLost(result, &snapshot->submits))
	{
		return false;
	}
	snapshot->draw_capacity = draws != nullptr ? draws->Capacity() : 0u;
	snapshot->draw_count    = 0u;
	snapshot->draw_dropped  = 0u;
	if (draws != nullptr)
	{
		snapshot->draw_count = draws->Snapshot(snapshot->draws.data(), snapshot->draw_capacity, &snapshot->draw_dropped);
	}
	snapshot->skipped = GraphicsGetSkippedDrawCounts();
	return true;
}

void VulkanReportDeviceFault(VkResult result)
{
	// Written to stderr like the fatal exit that follows, so silent runs keep it. Bounded:
	// a hang usually reports a few addresses and vendor codes.
	constexpr uint32_t kMaxFaultEntries = 32;
	static std::atomic_flag reported = ATOMIC_FLAG_INIT;
	if (result != VK_ERROR_DEVICE_LOST || g_render_ctx == nullptr)
	{
		return;
	}
	const auto* ctx = g_render_ctx->GetGraphicCtx();
	if (ctx == nullptr || !ctx->device_fault_supported || reported.test_and_set())
	{
		return;
	}
	auto get_fault_info = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(vkGetDeviceProcAddr(ctx->device, "vkGetDeviceFaultInfoEXT"));
	if (get_fault_info == nullptr)
	{
		return;
	}
	VkDeviceFaultCountsEXT counts {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
	VkResult               query = get_fault_info(ctx->device, &counts, nullptr);
	if (query != VK_SUCCESS)
	{
		std::fprintf(stderr, "KYTY_DEVICE_FAULT query failed: result=%d\n", static_cast<int>(query));
		return;
	}
	const uint32_t total_addresses = counts.addressInfoCount;
	const uint32_t total_vendor    = counts.vendorInfoCount;
	counts.addressInfoCount        = std::min(counts.addressInfoCount, kMaxFaultEntries);
	counts.vendorInfoCount         = std::min(counts.vendorInfoCount, kMaxFaultEntries);
	counts.vendorBinarySize        = 0;
	std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
	std::vector<VkDeviceFaultVendorInfoEXT>  vendor(counts.vendorInfoCount);
	VkDeviceFaultInfoEXT                     info {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
	info.pAddressInfos = addresses.data();
	info.pVendorInfos  = vendor.data();
	query              = get_fault_info(ctx->device, &counts, &info);
	if (query != VK_SUCCESS && query != VK_INCOMPLETE)
	{
		std::fprintf(stderr, "KYTY_DEVICE_FAULT query failed: result=%d\n", static_cast<int>(query));
		return;
	}
	std::fprintf(stderr, "KYTY_DEVICE_FAULT description=\"%s\" addresses=%" PRIu32 " vendor=%" PRIu32 "\n", info.description, total_addresses,
	               total_vendor);
	for (uint32_t i = 0; i < counts.addressInfoCount; ++i)
	{
		std::fprintf(stderr, "KYTY_DEVICE_FAULT_ADDRESS type=%d address=0x%016" PRIx64 " precision=0x%" PRIx64 "\n",
		               static_cast<int>(addresses[i].addressType), static_cast<uint64_t>(addresses[i].reportedAddress),
		               static_cast<uint64_t>(addresses[i].addressPrecision));
	}
	for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
	{
		std::fprintf(stderr, "KYTY_DEVICE_FAULT_VENDOR code=0x%" PRIx64 " data=0x%" PRIx64 " description=\"%s\"\n", vendor[i].vendorFaultCode,
		               vendor[i].vendorFaultData, vendor[i].description);
	}
}

void VulkanSubmitFaultReport(const char* stage, VkResult result, const VulkanSubmitAttempt* immediate,
                             const VulkanSubmitAttempt* command_buffer_context)
{
	VulkanReportDeviceFault(result);
	VulkanFaultSnapshot captured;
	if (!VulkanLatchFaultSnapshot(VulkanSubmitFaultTraceTrail(), VulkanRecentDrawTraceTrail(), result, &captured))
	{
		return;
	}

	const auto& snapshot      = captured.submits;
	const auto* context       = command_buffer_context != nullptr ? command_buffer_context : immediate;
	const char* report_status = WriteSubmitFaultReport(stage, result, snapshot, immediate, command_buffer_context);
	const char* draws_status  = WriteRecentDrawFaultReport(stage, result, context, captured);
	PublishSubmitFaultEvent(result, snapshot, report_status, draws_status, context);

	// Console mirror of the JSON report; unknown fields stay null here as well.
	const auto immediate_json = immediate != nullptr ? SubmitFaultAttemptJson(*immediate) : std::string("null");
	KYTY_LOG_ERROR("KYTY_SUBMIT_FAULT stage=%s result=%d count=%" PRIu32 " dropped=%" PRIu64 " immediate=%s\n",
	               stage != nullptr ? stage : "unknown", static_cast<int>(result), snapshot.count, snapshot.dropped,
	               immediate_json.c_str());
	for (uint32_t i = 0; i < snapshot.count; ++i)
	{
		KYTY_LOG_ERROR("KYTY_SUBMIT_FAULT_ENTRY %s\n", SubmitFaultAttemptJson(snapshot.entries[i]).c_str());
	}
}

struct ImageTransitionSource
{
	VkPipelineStageFlags stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	VkAccessFlags        access = 0;
};

static ImageTransitionSource ResolveImageTransitionSource(VkImageLayout layout)
{
	switch (layout)
	{
		case VK_IMAGE_LAYOUT_UNDEFINED: return {};
		case VK_IMAGE_LAYOUT_PREINITIALIZED: return {VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_WRITE_BIT};
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			return {VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT};
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
		case VK_IMAGE_LAYOUT_GENERAL:
		default:
			return {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
	}
}

// Occupancy of one usage class at a refusal: which entries are still bound in this
// command buffer, how many carry identical bytes, and how many are snapshots.
struct TransientPoolUsageOccupancy
{
	uint32_t used               = 0;
	uint32_t free               = 0;
	uint32_t used_four_byte     = 0;
	uint32_t used_four_byte_zero = 0;
	uint32_t used_snapshots     = 0;
	uint32_t used_duplicates    = 0;
	uint32_t largest_duplicate_group = 0;
};

// The 1-based number of the next capacity report, or 0 once the process's eight are spent.
static uint32_t TakeTransientPoolCapacityReportNumber()
{
	static std::atomic<uint32_t> reports_remaining {8u};
	uint32_t remaining = reports_remaining.load(std::memory_order_relaxed);
	while (remaining != 0u)
	{
		if (reports_remaining.compare_exchange_weak(remaining, remaining - 1u, std::memory_order_relaxed,
		                                          std::memory_order_relaxed))
		{
			return 9u - remaining;
		}
	}
	return 0u;
}

static void ReportCriticalTransientPoolCapacityReject(uint32_t report_number, uint64_t requested_size, uint32_t usage,
                                                      uint32_t usage_entries, uint32_t total_entries, uint64_t total_bytes,
                                                      const TransientPoolUsageOccupancy& occupancy)
{
	const auto critical_class = GpuMemoryTransientBufferAllocationClass::Critical;
	const bool usage_cap_failed = !GpuMemoryTransientBufferPoolCanAllocate(usage_entries, 0u, 0u, 1u, critical_class);
	const bool entry_cap_failed =
	    !GpuMemoryTransientBufferPoolCanAllocate(0u, total_entries, 0u, 1u, critical_class);
	const bool byte_cap_failed =
	    !GpuMemoryTransientBufferPoolCanAllocate(0u, 0u, total_bytes, requested_size, critical_class);
	const uint64_t max_bytes = kGpuMemoryTransientBufferPoolMaxBytes;

	std::fprintf(stderr,
	             "KYTY_TRANSIENT_POOL_CAPACITY_REJECT event=%" PRIu32 " class=critical(%u) requested=%" PRIu64
	             " usage=0x%08" PRIx32 " usage_entries=%" PRIu32 " total_entries=%" PRIu32 " total_bytes=%" PRIu64
	             " max_bytes=%" PRIu64 " usage_cap_failed=%d entry_cap_failed=%d byte_cap_failed=%d used=%" PRIu32 " free=%" PRIu32
	             " used_4b=%" PRIu32 " used_4b_zero=%" PRIu32 " used_snapshots=%" PRIu32 " used_duplicates=%" PRIu32
	             " largest_duplicate_group=%" PRIu32 "\n",
	             report_number, static_cast<unsigned>(critical_class), requested_size, usage, usage_entries, total_entries,
	             total_bytes, max_bytes, usage_cap_failed ? 1 : 0, entry_cap_failed ? 1 : 0, byte_cap_failed ? 1 : 0, occupancy.used,
	             occupancy.free, occupancy.used_four_byte, occupancy.used_four_byte_zero, occupancy.used_snapshots,
	             occupancy.used_duplicates, occupancy.largest_duplicate_group);
}

// Entries in release order: the oldest leads.
struct TransientFreeList
{
	struct TransientBufferEntry* oldest = nullptr;
	struct TransientBufferEntry* newest = nullptr;
};

struct TransientBufferEntry
{
	VulkanBuffer buffer;
	void*        mapped         = nullptr;
	uint64_t     size           = 0;
	uint32_t     usage          = 0;
	bool         used           = false;
	bool         scratch        = false;
	bool         snapshot_valid = false;
	// The snapshot is indexed by its base alone and serves any read window it covers.
	bool         snapshot_covering = false;
	uint64_t     snapshot_vaddr = 0;
	uint64_t     snapshot_size  = 0;
	// Snapshot bytes start here; the bytes before it hold no guest data.
	uint64_t snapshot_begin = 0;
	// Bytes at or past this offset are known to be zero.
	uint64_t nonzero_end = 0;
	// The dirty tracker covers the snapshot bytes, which match the guest at this write generation.
	bool     tracked            = false;
	uint64_t tracked_generation = 0;
	// Probes the tracked bytes served without a comparison.
	uint32_t tracked_reuses = 0;
	// Smallest and largest of the first `index_range_count` indexes of
	// `index_range_width` bytes in the snapshot; width 0 until computed for these bytes.
	uint32_t index_range_width = 0;
	uint32_t index_range_count = 0;
	uint32_t index_min         = 0;
	uint32_t index_max         = 0;
	// Creation order; the free index hands out the earliest-created fitting entry.
	uint64_t creation = 0;
	// Recordings of the shared snapshot pool that bind this entry, and the latest of them.
	uint32_t leases           = 0;
	uint64_t lease_generation = 0;
	// Neighbours among the entries holding the same snapshot key, in commit order.
	TransientBufferEntry* snapshot_older = nullptr;
	TransientBufferEntry* snapshot_newer = nullptr;
	// Position in the free index while the entry is unused, and whether that is
	// the index of entries that still hold a snapshot.
	std::map<std::pair<uint64_t, uint64_t>, TransientBufferEntry*>::iterator free_position;
	bool                                                                     free_indexed  = false;
	bool                                                                     free_snapshot = false;
	// A free snapshot's neighbours in its size's release order and in the
	// pool-wide release order, and the size's list it sits in.
	TransientBufferEntry*     free_older     = nullptr;
	TransientBufferEntry*     free_newer     = nullptr;
	TransientBufferEntry*     released_older = nullptr;
	TransientBufferEntry*     released_newer = nullptr;
	struct TransientFreeList* free_list      = nullptr;
	// Position in the pool's entry list.
	size_t pool_index = 0;
};

// Snapshot entries one recording binds. An entry keeps its bytes until every
// recording that leased it has been reset, so a later command buffer of the
// queue binds the same buffer (and the descriptor sets keyed by it) while the
// guest bytes are unchanged.
struct TransientSnapshotLeases
{
	uint64_t                           generation = 0;
	std::vector<TransientBufferEntry*> entries;
};

class TransientBufferPool
{
	static constexpr uint64_t kMaxSnapshotReadSize = 16u;
	// A matching snapshot this large is tracked for guest writes, so later probes
	// skip the comparison. Smaller ones compare faster than page protection costs.
	static constexpr uint64_t kMinTrackedSnapshotSize = 4096u;
	// A 3D frame records tens of command buffers (about seventy in the fishing
	// title), and most snapshot keys return 256 to 512 recordings later, over
	// a third of them with the same bytes. Snapshots are kept that long while
	// the pool can grow: a returning key reuses its snapshot, or takes its own
	// stale entry back, so draws bind the buffers their descriptor sets were
	// built with. Recycled after 64 recordings, every returning key took
	// another buffer and half of the descriptor lookups missed.
	static constexpr uint64_t kRetainedRecordings = 1024u;
	static constexpr uint64_t kExpiredRecordings  = 4u * kRetainedRecordings;
	// Past 256 MiB, retention gives way. A title that streams hundreds of MB
	// per second through the pool would otherwise fill it, and a capture the
	// full pool refuses falls back to a fenced upload. The rest of the budget
	// holds the recordings in flight.
	static constexpr uint64_t kRetainedBytes = kGpuMemoryTransientBufferPoolMaxBytes * 4u;
	// A covering capture grows only into a snapshot leased this recently (under
	// a frame). Older ones hold another frame's windows: growing into them
	// tripled the bytes copied per draw in a streaming title.
	static constexpr uint64_t kUnionRecordings = 64u;
	// Snapshot sizes are never zero, so this size marks the key of covering snapshots.
	static constexpr uint64_t kCoveringKeySize = 0u;

	using Entry     = TransientBufferEntry;
	using FreeIndex = std::map<std::pair<uint64_t, uint64_t>, Entry*>;
	// Free snapshots by size; each size lists its entries in release order, so
	// the first non-empty size at or above a request holds the answer at its head.
	using FreeSnapshotIndex = std::map<uint64_t, TransientFreeList>;

public:
	VulkanBuffer* Upload(GraphicContext* ctx, const void* data, uint64_t size, uint32_t usage,
	                     GpuMemoryTransientBufferAllocationClass allocation_class)
	{
		EXIT_IF(ctx == nullptr || data == nullptr || size == 0u || usage == 0u);
		// Shaders never write a uniform buffer, and a critical entry is not rewritten
		// before the next Reset, so draws that spill the same user data share one
		// entry (a hub pass spilled 16,234 constant blocks into one recording,
		// 10,824 of them identical, and filled the per-usage entry ceiling).
		const bool     shares_contents = usage == VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT &&
		                             allocation_class == GpuMemoryTransientBufferAllocationClass::Critical;
		const uint64_t contents_hash   = shares_contents ? HashContents(data, size) : 0u;
		if (shares_contents)
		{
			if (auto* shared = FindSharedContents(contents_hash, data, size); shared != nullptr)
			{
				return &shared->buffer;
			}
		}
		auto* entry = Acquire(ctx, size, usage, allocation_class);
		if (entry == nullptr)
		{
			return nullptr;
		}

		const DebugStatsScopedWork upload_work(DebugStatsRecordUpload, size);
		UnindexSnapshot(entry);
		entry->snapshot_valid = false;
		entry->index_range_width = 0;
		entry->nonzero_end    = std::max(entry->nonzero_end, size);
		entry->buffer.uncached_descriptor_sets = false;
		std::memcpy(entry->mapped, data, static_cast<size_t>(size));
		Commit(entry, size, true);
		if (shares_contents)
		{
			m_shared_contents.emplace(contents_hash, entry);
		}
		return &entry->buffer;
	}

	// Every empty descriptor recorded into one command buffer reads the same
	// zero dword, so one entry per usage serves them all until the next Reset.
	// A carrier per draw would exhaust the per-usage entry limit.
	VulkanBuffer* ZeroCarrier(GraphicContext* ctx, uint32_t usage)
	{
		EXIT_IF(ctx == nullptr || usage == 0u);
		if (const auto carrier = m_zero_carriers.find(usage); carrier != m_zero_carriers.end())
		{
			return &carrier->second->buffer;
		}
		static constexpr uint32_t kZero = 0;
		auto* buffer = Upload(ctx, &kZero, sizeof(kZero), usage, GpuMemoryTransientBufferAllocationClass::Critical);
		if (buffer == nullptr)
		{
			return nullptr;
		}
		m_zero_carriers.emplace(usage, m_by_buffer.at(buffer));
		return buffer;
	}

	// Shared snapshot pool only: ends the leases of the recording's previous use and starts the next one.
	void BeginLeases(TransientSnapshotLeases* leases)
	{
		ReleaseLeases(leases);
		leases->generation = ++m_lease_generation;
	}

	void ReleaseLeases(TransientSnapshotLeases* leases)
	{
		EXIT_IF(leases == nullptr);
		for (auto* entry: leases->entries)
		{
			EXIT_IF(entry->leases == 0u);
			if (--entry->leases == 0u)
			{
				entry->used = false;
				IndexFree(entry);
			}
		}
		leases->entries.clear();
	}

	VulkanBuffer* Capture(GraphicContext* ctx, uint64_t vaddr, uint64_t size, uint64_t read_begin, uint32_t usage, bool zero_tail,
	                      TransientSnapshotLeases* leases, uint64_t* validation_ns, uint64_t* upload_ns, uint64_t* compare_ns, bool* reused)
	{
		EXIT_IF(ctx == nullptr || validation_ns == nullptr || upload_ns == nullptr || compare_ns == nullptr || reused == nullptr);
		EXIT_IF(leases == nullptr || leases->generation == 0u);
		EXIT_IF(read_begin >= size);
		*validation_ns = 0u;
		*upload_ns     = 0u;
		*compare_ns    = 0u;
		*reused        = false;
		if (!GpuMemoryCanUseTransientReadOnlyBuffer(true, size, true, true) || usage == 0u)
		{
			return nullptr;
		}

		const auto capture_start      = DebugStatsClock::now();
		const auto finish_upload_time = [&]()
		{
			const auto total_ns =
			    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - capture_start).count());
			const uint64_t excluded_ns = *validation_ns > UINT64_MAX - *compare_ns ? UINT64_MAX : *validation_ns + *compare_ns;
			*upload_ns = total_ns > excluded_ns ? total_ns - excluded_ns : 0u;
		};
		// Index fetches read guest bytes that idle writable storage already holds,
		// as do the IndexBuffer objects linked under a surface.
		const auto admission = usage == VK_BUFFER_USAGE_INDEX_BUFFER_BIT ? GpuMemorySnapshotAdmission::IndexView
		                                                                  : GpuMemorySnapshotAdmission::ReadOnlyOverlaps;
		// Without a zero tail the GPU reads only [read_begin, size), so any
		// snapshot of the same base that covers that window serves it. Draws
		// that bind one vertex stream with different record counts then share
		// a snapshot instead of each holding the whole prefix of the stream.
		const bool covering = !zero_tail;
		DestroyExpired(ctx);
		SnapshotChain* chain = nullptr;
		Entry*         previous =
		    covering ? FindCovering(vaddr, size, usage, read_begin, &chain) : FindSnapshot(vaddr, size, usage, read_begin, &chain);
		if (previous != nullptr)
		{
			bool     matches             = false;
			bool     admitted            = false;
			uint64_t reuse_validation_ns = 0u;
			// A covering snapshot is compared whole, which also arms its write tracking.
			const uint64_t compare_begin = covering ? previous->snapshot_begin : read_begin;
			const uint64_t compare_end   = covering ? previous->snapshot_size : size;
			if (TrackedSnapshotUnwritten(previous, chain))
			{
				// The bytes still match; only the range's admission is checked again.
				const auto preflight_start = DebugStatsClock::now();
				admitted                   = GpuMemoryCanSnapshotReadOnlyBuffer(vaddr + read_begin, size - read_begin, admission);
				reuse_validation_ns        = static_cast<uint64_t>(
				    std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - preflight_start).count());
				matches = admitted;
			} else
			{
				const auto observation = BeginTracking(previous, compare_begin, chain);
				admitted = GpuMemoryCompareSnapshotReadOnlyBuffer(vaddr + compare_begin, compare_end - compare_begin,
				                                                  static_cast<const uint8_t*>(previous->mapped) + compare_begin, &matches,
				                                                  &reuse_validation_ns, compare_ns, admission);
				FinishTracking(previous, chain, observation, admitted && matches);
			}
			*validation_ns += reuse_validation_ns;
			if (!admitted)
			{
				return nullptr;
			}
			if (matches)
			{
				// Recordings still in flight bind at most `size` bytes of this key, so clearing past it is safe.
				if (zero_tail)
				{
					ClearTail(previous, size);
				}
				Lease(previous, leases);
				previous->buffer.descriptor_range         = previous->snapshot_size;
				previous->buffer.uncached_descriptor_sets = false;
				*reused                                   = true;
				return &previous->buffer;
			}
		}
		// A covering capture grows to the union with the base's latest snapshot
		// when a recent recording leased it, so the next draws of the stream find
		// their windows in it. A union the snapshot path refuses leaves the draw
		// with its own window.
		uint64_t capture_begin = read_begin;
		uint64_t capture_end   = size;
		if (covering && chain != nullptr && chain->newest->lease_generation + kUnionRecordings > m_lease_generation)
		{
			const uint64_t union_begin = std::min(capture_begin, chain->newest->snapshot_begin);
			const uint64_t union_end   = std::max(capture_end, chain->newest->snapshot_size);
			const auto     union_start = DebugStatsClock::now();
			if (union_end <= kGpuMemoryMaxTransientReadOnlyBytes && (union_begin != capture_begin || union_end != capture_end) &&
			    GpuMemoryCanSnapshotReadOnlyBuffer(vaddr + union_begin, union_end - union_begin, admission))
			{
				capture_begin = union_begin;
				capture_end   = union_end;
			}
			*validation_ns +=
			    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - union_start).count());
		}
		// A key whose bytes changed recycles its own stale entries first, so a
		// range the guest rewrites every frame keeps its buffers. Snapshots
		// still leased by recent recordings are recycled only when the pool
		// cannot grow.
		bool           created   = false;
		SnapshotChain* own_chain = nullptr;
		Entry*         entry     = TakeFree(m_free, usage, capture_end);
		if (entry == nullptr && previous != nullptr)
		{
			entry     = TakeStale(chain, capture_end);
			own_chain = entry != nullptr ? chain : nullptr;
		}
		if (entry == nullptr)
		{
			entry = TakeAged(usage, capture_end);
		}
		if (entry == nullptr && CanCreate(capture_end, usage, GpuMemoryTransientBufferAllocationClass::Snapshot))
		{
			const auto preflight_start = DebugStatsClock::now();
			const bool eligible        = GpuMemoryCanSnapshotReadOnlyBuffer(vaddr + capture_begin, capture_end - capture_begin, admission);
			*validation_ns += static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - preflight_start).count());
			if (!eligible)
			{
				finish_upload_time();
				return nullptr;
			}
			entry   = Create(ctx, capture_end, usage);
			created = true;
		}
		if (entry == nullptr)
		{
			entry = TakeFreeSnapshot(usage, capture_end);
		}
		if (entry == nullptr)
		{
			finish_upload_time();
			return nullptr;
		}

		uint64_t atomic_validation_ns = 0u;
		uint64_t copy_ns              = 0u;
		// A refused capture may already have copied part of the range, so the
		// entry's previous snapshot is dropped first.
		UnindexSnapshot(entry, own_chain);
		entry->snapshot_valid    = false;
		entry->index_range_width = 0;
		entry->nonzero_end       = std::max(entry->nonzero_end, capture_end);
		if (!GpuMemoryCaptureSnapshotReadOnlyBuffer(vaddr + capture_begin, capture_end - capture_begin,
		                                            static_cast<uint8_t*>(entry->mapped) + capture_begin, &atomic_validation_ns, &copy_ns,
		                                            admission))
		{
			*validation_ns += atomic_validation_ns;
			finish_upload_time();
			if (created)
			{
				DiscardNew(ctx, entry);
			}
			if (own_chain != nullptr && own_chain->newest == nullptr)
			{
				m_snapshots.Erase(KeyOf(entry));
			}
			return nullptr;
		}
		*validation_ns += atomic_validation_ns;
		DebugStatsRecordUpload(capture_end - capture_begin, copy_ns);
		entry->snapshot_valid    = true;
		entry->snapshot_covering = covering;
		entry->snapshot_vaddr    = vaddr;
		entry->snapshot_size     = capture_end;
		entry->snapshot_begin    = capture_begin;
		// Until the key is reused, only this draw binds the buffer, so its descriptor set skips
		// the cache. The key's own stale entry keeps the buffer its cached sets bound.
		entry->buffer.uncached_descriptor_sets = own_chain == nullptr;
		IndexSnapshot(entry, own_chain);
		Commit(entry, capture_end, zero_tail);
		Lease(entry, leases);
		finish_upload_time();
		return &entry->buffer;
	}

	bool ReadSnapshot(const VulkanBuffer* storage_buffer, uint64_t expected_vaddr, uint64_t offset, uint64_t size, void* dst) const
	{
		if (storage_buffer == nullptr || dst == nullptr || size == 0u || size > kMaxSnapshotReadSize)
		{
			return false;
		}

		const auto found = m_by_buffer.find(storage_buffer);
		if (found == m_by_buffer.end())
		{
			return false;
		}
		const auto* entry = found->second;
		if (!entry->used || !entry->snapshot_valid || entry->mapped == nullptr || entry->snapshot_vaddr != expected_vaddr ||
		    offset < entry->snapshot_begin || entry->snapshot_size == 0u || entry->snapshot_size > entry->size ||
		    offset > entry->snapshot_size || size > entry->snapshot_size - offset || offset > storage_buffer->descriptor_range ||
		    size > storage_buffer->descriptor_range - offset || offset > entry->size || size > entry->size - offset)
		{
			return false;
		}

		std::memcpy(dst, static_cast<const uint8_t*>(entry->mapped) + offset, static_cast<size_t>(size));
		return true;
	}

	bool SnapshotIndexRange(const VulkanBuffer* snapshot, uint64_t expected_vaddr, uint32_t element_size, uint32_t count,
	                        uint32_t* minimum, uint32_t* maximum)
	{
		EXIT_IF(minimum == nullptr || maximum == nullptr || (element_size != 2u && element_size != 4u));
		const auto found = m_by_buffer.find(snapshot);
		if (found == m_by_buffer.end())
		{
			return false;
		}
		auto* entry = found->second;
		if (!entry->used || !entry->snapshot_valid || entry->mapped == nullptr || entry->snapshot_vaddr != expected_vaddr ||
		    entry->snapshot_begin != 0u || static_cast<uint64_t>(count) * element_size > entry->snapshot_size)
		{
			return false;
		}
		if (entry->index_range_width != element_size || entry->index_range_count != count)
		{
			const auto range         = GraphicsRenderIndexValueRange(entry->mapped, count, element_size);
			entry->index_range_width = element_size;
			entry->index_range_count = count;
			entry->index_min         = range.first;
			entry->index_max         = range.second;
		}
		*minimum = entry->index_min;
		*maximum = entry->index_max;
		return true;
	}

	// A device-local scratch is never mapped: only commands recorded in this buffer read and write it.
	VulkanBuffer* Scratch(GraphicContext* ctx, uint64_t size, uint32_t usage, bool device_local)
	{
		if (ctx == nullptr || size == 0u || usage == 0u)
		{
			return nullptr;
		}
		Entry*   best          = nullptr;
		uint32_t usage_entries = 0;
		for (auto* candidate: m_entries)
		{
			if (candidate->usage == usage)
			{
				usage_entries++;
			}
			if (candidate->scratch && candidate->usage == usage && candidate->size >= size &&
			    (best == nullptr || candidate->size < best->size))
			{
				best = candidate;
			}
		}
		if (best != nullptr)
		{
			best->buffer.descriptor_range = size;
			return &best->buffer;
		}
		if (!GpuMemoryTransientBufferPoolCanAllocate(usage_entries, static_cast<uint32_t>(m_entries.size()), m_total_bytes, size,
		                                               GpuMemoryTransientBufferAllocationClass::Critical))
		{
			return nullptr;
		}
		auto* entry                   = new Entry;
		entry->size                   = size;
		entry->usage                  = usage;
		entry->scratch                = true;
		entry->buffer.usage           = usage;
		entry->buffer.memory.property = device_local ? static_cast<uint32_t>(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
		                                             : static_cast<uint32_t>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) |
		                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
		VulkanCreateBuffer(ctx, size, &entry->buffer);
		if (!device_local)
		{
			VulkanMapMemory(ctx, &entry->buffer.memory, &entry->mapped);
		}
		if (!device_local && entry->mapped == nullptr)
		{
			VulkanDeleteBuffer(ctx, &entry->buffer);
			delete entry;
			return nullptr;
		}
		entry->pool_index = m_entries.size();
		m_entries.push_back(entry);
		m_total_bytes += size;
		return &entry->buffer;
	}

	void Reset()
	{
		// clear() zero-fills the whole bucket array even when the map holds nothing.
		if (!m_zero_carriers.empty())
		{
			m_zero_carriers.clear();
		}
		if (!m_shared_contents.empty())
		{
			m_shared_contents.clear();
		}
		for (auto* entry: m_entries)
		{
			entry->used = false;
			IndexFree(entry);
		}
	}

	void Destroy(GraphicContext* ctx)
	{
		EXIT_IF(ctx == nullptr);
		for (auto* entry: m_entries)
		{
			EXIT_IF(entry == nullptr || (entry->mapped == nullptr && !entry->scratch));
			// A live lease means a command buffer that binds the entry was not freed.
			EXIT_IF(entry->leases != 0u);
			Untrack(entry);
			if (entry->mapped != nullptr)
			{
				VulkanUnmapMemory(ctx, &entry->buffer.memory);
				entry->mapped = nullptr;
			}
			VulkanDeleteBuffer(ctx, &entry->buffer);
			delete entry;
		}
		m_entries.clear();
		m_snapshots.Clear();
		m_free.clear();
		m_free_snapshots.clear();
		m_released = {};
		m_usage_entries.clear();
		m_zero_carriers.clear();
		m_shared_contents.clear();
		m_by_buffer.clear();
		m_total_bytes = 0;
	}

private:
	struct SnapshotKey
	{
		uint64_t vaddr = 0;
		uint64_t size  = 0;
		uint32_t usage = 0;

		bool operator==(const SnapshotKey& other) const
		{
			return vaddr == other.vaddr && size == other.size && usage == other.usage;
		}
	};
	struct SnapshotKeyHash
	{
		size_t operator()(const SnapshotKey& key) const
		{
			uint64_t hash = key.vaddr * 0x9e3779b97f4a7c15ull;
			hash ^= key.size + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
			hash ^= key.usage + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
			return static_cast<size_t>(hash);
		}
	};

	// Entries of one snapshot key, linked through the entries themselves so
	// that a key rewritten by every draw unindexes an entry in constant time.
	struct SnapshotChain
	{
		Entry* oldest = nullptr;
		Entry* newest = nullptr;
		// After the guest wrote a tracked snapshot of this key, or tracking was
		// refused, probes compare bytes for a while. The wait doubles with every
		// failure, so a key rewritten each frame rarely pays for page protection
		// and one that settles after loading is tracked again.
		uint32_t track_failures     = 0;
		uint32_t probes_until_track = 0;
	};

	// Snapshot chains by key in one open-addressed array: a probe reads one slot
	// where a chained map walks nodes scattered over the heap. Linear probing,
	// power-of-two capacity grown at half load, backward-shift erase. A returned
	// chain stays valid until the next insert or erase.
	class SnapshotIndex
	{
	public:
		SnapshotChain* Find(const SnapshotKey& key)
		{
			const size_t index = SlotOf(key);
			return index == kNone ? nullptr : &m_slots[index].chain;
		}

		SnapshotChain& FindOrInsert(const SnapshotKey& key)
		{
			if ((m_size + 1u) * 2u > m_slots.size())
			{
				Grow();
			}
			for (size_t i = Home(key);; i = Next(i))
			{
				auto& slot = m_slots[i];
				if (!slot.used)
				{
					slot = Slot {key, {}, true};
					m_size++;
					return slot.chain;
				}
				if (slot.key == key)
				{
					return slot.chain;
				}
			}
		}

		void Erase(const SnapshotKey& key)
		{
			size_t hole = SlotOf(key);
			EXIT_IF(hole == kNone);
			// A later slot of the cluster moves back into the hole unless its home
			// lies cyclically in (hole, slot]: probing from home must still reach it.
			for (size_t i = Next(hole); m_slots[i].used; i = Next(i))
			{
				const size_t home    = Home(m_slots[i].key);
				const bool   reached = hole < i ? (hole < home && home <= i) : (hole < home || home <= i);
				if (!reached)
				{
					m_slots[hole] = m_slots[i];
					hole          = i;
				}
			}
			m_slots[hole].used = false;
			m_size--;
		}

		void Clear()
		{
			m_slots.assign(m_slots.size(), Slot {});
			m_size = 0;
		}

	private:
		struct Slot
		{
			SnapshotKey   key;
			SnapshotChain chain;
			bool          used = false;
		};

		static constexpr size_t   kNone        = SIZE_MAX;
		static constexpr uint32_t kInitialBits = 10;

		size_t Home(const SnapshotKey& key) const
		{
			// Guest addresses are aligned, so the slot comes from the high bits of a final mix.
			return static_cast<size_t>((SnapshotKeyHash {}(key) * 0x9e3779b97f4a7c15ull) >> m_shift);
		}

		size_t Next(size_t index) const { return (index + 1u) & (m_slots.size() - 1u); }

		size_t SlotOf(const SnapshotKey& key) const
		{
			if (m_slots.empty())
			{
				return kNone;
			}
			for (size_t i = Home(key); m_slots[i].used; i = Next(i))
			{
				if (m_slots[i].key == key)
				{
					return i;
				}
			}
			return kNone;
		}

		void Grow()
		{
			std::vector<Slot> old;
			old.swap(m_slots);
			m_slots.resize(old.empty() ? size_t {1} << kInitialBits : old.size() * 2u);
			m_shift = old.empty() ? 64u - kInitialBits : m_shift - 1u;
			for (const auto& slot: old)
			{
				if (!slot.used)
				{
					continue;
				}
				size_t i = Home(slot.key);
				while (m_slots[i].used)
				{
					i = Next(i);
				}
				m_slots[i] = slot;
			}
		}

		std::vector<Slot> m_slots;
		size_t            m_size  = 0;
		uint32_t          m_shift = 64;
	};

	// Latest committed entry first: the one most likely to still match guest memory.
	Entry* FindSnapshot(uint64_t vaddr, uint64_t size, uint32_t usage, uint64_t read_begin, SnapshotChain** chain)
	{
		auto* found = m_snapshots.Find(SnapshotKey {vaddr, size, usage});
		if (found == nullptr)
		{
			return nullptr;
		}
		*chain = found;
		for (auto* entry = found->newest; entry != nullptr; entry = entry->snapshot_older)
		{
			if (entry->snapshot_begin <= read_begin)
			{
				return entry;
			}
		}
		return nullptr;
	}

	// Latest committed entry first that holds the whole read window.
	Entry* FindCovering(uint64_t vaddr, uint64_t size, uint32_t usage, uint64_t read_begin, SnapshotChain** chain)
	{
		auto* found = m_snapshots.Find(SnapshotKey {vaddr, kCoveringKeySize, usage});
		if (found == nullptr)
		{
			return nullptr;
		}
		*chain = found;
		for (auto* entry = found->newest; entry != nullptr; entry = entry->snapshot_older)
		{
			if (entry->snapshot_begin <= read_begin && entry->snapshot_size >= size)
			{
				return entry;
			}
		}
		return nullptr;
	}

	static SnapshotKey KeyOf(const Entry* entry)
	{
		return {entry->snapshot_vaddr, entry->snapshot_covering ? kCoveringKeySize : entry->snapshot_size, entry->usage};
	}

	// A given chain is the one of the entry's key.
	void IndexSnapshot(Entry* entry, SnapshotChain* own_chain = nullptr)
	{
		auto& chain           = own_chain != nullptr ? *own_chain : m_snapshots.FindOrInsert(KeyOf(entry));
		entry->snapshot_older = chain.newest;
		entry->snapshot_newer = nullptr;
		if (chain.newest != nullptr)
		{
			chain.newest->snapshot_newer = entry;
		} else
		{
			chain.oldest = entry;
		}
		chain.newest = entry;
	}

	// A given chain is the entry's own, and the caller indexes the entry into it
	// again; it stays in the map while empty, which keeps its tracking backoff.
	void UnindexSnapshot(Entry* entry, SnapshotChain* own_chain = nullptr)
	{
		if (!entry->snapshot_valid)
		{
			return;
		}
		Untrack(entry);
		SnapshotChain* found = own_chain;
		if (found == nullptr)
		{
			found = m_snapshots.Find(KeyOf(entry));
			EXIT_IF(found == nullptr);
		}
		auto& chain = *found;
		if (entry->snapshot_older != nullptr)
		{
			entry->snapshot_older->snapshot_newer = entry->snapshot_newer;
		} else
		{
			chain.oldest = entry->snapshot_newer;
		}
		if (entry->snapshot_newer != nullptr)
		{
			entry->snapshot_newer->snapshot_older = entry->snapshot_older;
		} else
		{
			chain.newest = entry->snapshot_older;
		}
		entry->snapshot_older = nullptr;
		entry->snapshot_newer = nullptr;
		if (chain.newest == nullptr && own_chain == nullptr)
		{
			m_snapshots.Erase(KeyOf(entry));
		}
	}

	static uint64_t TrackedAddress(const Entry* entry) { return entry->snapshot_vaddr + entry->snapshot_begin; }
	static uint64_t TrackedSize(const Entry* entry) { return entry->snapshot_size - entry->snapshot_begin; }

	// No guest write reached a tracked snapshot since it matched. A written one
	// is untracked; its key is compared until tracking is tried again.
	static bool TrackedSnapshotUnwritten(Entry* entry, SnapshotChain* chain)
	{
		if (!entry->tracked)
		{
			return false;
		}
		if (!GpuDirtyPageTracker::Instance().ChangedSince(TrackedAddress(entry), TrackedSize(entry), entry->tracked_generation))
		{
			entry->tracked_reuses++;
			return true;
		}
		// Protection that served enough probes paid for itself: track the key again at once.
		static constexpr uint32_t kReusesWorthTracking = 16u;
		if (entry->tracked_reuses >= kReusesWorthTracking)
		{
			chain->track_failures = 0u;
		} else
		{
			RefuseTracking(chain);
		}
		Untrack(entry);
		return false;
	}

	static void RefuseTracking(SnapshotChain* chain)
	{
		static constexpr uint32_t kMaxTrackFailureShift = 10u;

		chain->track_failures     = std::min(chain->track_failures + 1u, kMaxTrackFailureShift);
		chain->probes_until_track = 1u << chain->track_failures;
	}

	// Arms write tracking before a large snapshot is compared, so a write after
	// the comparison read the bytes advances the observed generation.
	static GpuDirtyReadObservation BeginTracking(const Entry* entry, uint64_t read_begin, SnapshotChain* chain)
	{
		if (read_begin != entry->snapshot_begin || TrackedSize(entry) < kMinTrackedSnapshotSize)
		{
			return {};
		}
		if (chain->probes_until_track != 0u)
		{
			chain->probes_until_track--;
			return {};
		}
		auto& tracker = GpuDirtyPageTracker::Instance();
		if (!tracker.RegisterRange(TrackedAddress(entry), TrackedSize(entry)))
		{
			RefuseTracking(chain);
			return {};
		}
		const auto observation = tracker.BeginRead(TrackedAddress(entry), TrackedSize(entry));
		if (!observation.tracked)
		{
			(void)tracker.UnregisterRange(TrackedAddress(entry), TrackedSize(entry));
			RefuseTracking(chain);
		}
		return observation;
	}

	static void FinishTracking(Entry* entry, SnapshotChain* chain, const GpuDirtyReadObservation& observation, bool matched)
	{
		if (!observation.tracked)
		{
			return;
		}
		auto& tracker = GpuDirtyPageTracker::Instance();
		if (matched && tracker.ReadObservationIsStable(TrackedAddress(entry), TrackedSize(entry), observation))
		{
			entry->tracked            = true;
			entry->tracked_generation = observation.generation;
			entry->tracked_reuses     = 0u;
			return;
		}
		(void)tracker.UnregisterRange(TrackedAddress(entry), TrackedSize(entry));
		RefuseTracking(chain);
	}

	static void Untrack(Entry* entry)
	{
		if (!entry->tracked)
		{
			return;
		}
		(void)GpuDirtyPageTracker::Instance().UnregisterRange(TrackedAddress(entry), TrackedSize(entry));
		entry->tracked = false;
	}

	// Free entries without a snapshot go first, then snapshots no recent
	// recording leased. One a later frame may probe again is recycled only
	// when the pool cannot grow, and then the one released longest ago. Among
	// equal sizes of the snapshot-free index the earliest-created entry wins,
	// so a frame that repeats the previous one's uploads binds the same
	// buffers (and hits the descriptor sets keyed by them).
	Entry* Acquire(GraphicContext* ctx, uint64_t size, uint32_t usage, GpuMemoryTransientBufferAllocationClass allocation_class)
	{
		if (auto* entry = TakeFree(m_free, usage, size); entry != nullptr)
		{
			return entry;
		}
		if (auto* entry = TakeAged(usage, size); entry != nullptr)
		{
			return entry;
		}
		if (CanCreate(size, usage, allocation_class))
		{
			return Create(ctx, size, usage);
		}
		if (auto* entry = TakeFreeSnapshot(usage, size); entry != nullptr)
		{
			return entry;
		}
		// The occupancy walk reads every entry, so only the reports actually printed pay for it.
		if (allocation_class == GpuMemoryTransientBufferAllocationClass::Critical)
		{
			if (const uint32_t report_number = TakeTransientPoolCapacityReportNumber(); report_number != 0u)
			{
				ReportCriticalTransientPoolCapacityReject(report_number, size, usage, m_usage_entries[usage],
				                                          static_cast<uint32_t>(m_entries.size()), m_total_bytes,
				                                          MeasureOccupancy(usage));
			}
		}
		return nullptr;
	}

	// Prefer exact size; fall back to the smallest free entry that fits.
	// Descriptor writes use an explicit range (not the full VkBuffer size),
	// so a larger free slab is valid and distinct sizes do not fragment the
	// entry ceiling.
	static Entry* TakeFree(std::unordered_map<uint32_t, FreeIndex>& index, uint32_t usage, uint64_t size)
	{
		const auto free = index.find(usage);
		if (free == index.end())
		{
			return nullptr;
		}
		const auto fit = free->second.lower_bound({size, 0u});
		return fit != free->second.end() ? fit->second : nullptr;
	}

	// The smallest fitting size, and within it the snapshot released longest ago.
	// Sizes left empty are dropped on the way.
	Entry* TakeFreeSnapshot(uint32_t usage, uint64_t size)
	{
		const auto free = m_free_snapshots.find(usage);
		if (free == m_free_snapshots.end())
		{
			return nullptr;
		}
		auto& sizes = free->second;
		for (auto fit = sizes.lower_bound(size); fit != sizes.end();)
		{
			if (fit->second.oldest != nullptr)
			{
				return fit->second.oldest;
			}
			fit = sizes.erase(fit);
		}
		return nullptr;
	}

	// Lists link through one pair of an entry's neighbour fields: the free
	// pair for a size's list, the released pair for the pool-wide order.
	static void ListAppend(TransientFreeList* list, Entry* entry, Entry* Entry::* older, Entry* Entry::* newer)
	{
		entry->*older = list->newest;
		entry->*newer = nullptr;
		if (list->newest != nullptr)
		{
			list->newest->*newer = entry;
		} else
		{
			list->oldest = entry;
		}
		list->newest = entry;
	}

	static void ListUnlink(TransientFreeList* list, Entry* entry, Entry* Entry::* older, Entry* Entry::* newer)
	{
		Entry* const previous = entry->*older;
		Entry* const next     = entry->*newer;
		if (previous != nullptr)
		{
			previous->*newer = next;
		} else
		{
			list->oldest = next;
		}
		if (next != nullptr)
		{
			next->*older = previous;
		} else
		{
			list->newest = previous;
		}
		entry->*older = nullptr;
		entry->*newer = nullptr;
	}

	static Entry* TakeStale(const SnapshotChain* chain, uint64_t size)
	{
		for (auto* entry = chain->oldest; entry != nullptr; entry = entry->snapshot_newer)
		{
			if (!entry->used && entry->size >= size)
			{
				return entry;
			}
		}
		return nullptr;
	}

	// The fitting free snapshot released longest ago, unless a recent recording
	// leased it and the pool holds less than its retained bytes.
	Entry* TakeAged(uint32_t usage, uint64_t size)
	{
		auto*      entry = TakeFreeSnapshot(usage, size);
		const bool aged =
		    entry != nullptr && (entry->lease_generation + kRetainedRecordings <= m_lease_generation || m_total_bytes >= kRetainedBytes);
		return aged ? entry : nullptr;
	}

	bool CanCreate(uint64_t size, uint32_t usage, GpuMemoryTransientBufferAllocationClass allocation_class)
	{
		return GpuMemoryTransientBufferPoolCanAllocate(m_usage_entries[usage], static_cast<uint32_t>(m_entries.size()), m_total_bytes, size,
		                                               allocation_class);
	}

	Entry* Create(GraphicContext* ctx, uint64_t size, uint32_t usage)
	{
		auto* entry                   = new Entry;
		entry->size                   = size;
		entry->usage                  = usage;
		entry->buffer.usage           = usage;
		entry->buffer.memory.property = static_cast<uint32_t>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
		                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
		entry->nonzero_end            = size;
		entry->creation               = ++m_creations;
		VulkanCreateBuffer(ctx, size, &entry->buffer);
		VulkanMapMemory(ctx, &entry->buffer.memory, &entry->mapped);
		EXIT_IF(entry->mapped == nullptr);
		entry->pool_index = m_entries.size();
		m_entries.push_back(entry);
		m_by_buffer.emplace(&entry->buffer, entry);
		m_usage_entries[usage]++;
		IndexFree(entry);
		m_total_bytes += size;
		return entry;
	}

	static uint64_t HashContents(const void* data, uint64_t size)
	{
		const auto* bytes = static_cast<const uint8_t*>(data);
		uint64_t    hash  = 1469598103934665603ull ^ size;
		uint64_t    i     = 0;
		for (; i + 8u <= size; i += 8u)
		{
			uint64_t word = 0;
			std::memcpy(&word, bytes + i, sizeof(word));
			hash = (hash ^ word) * 1099511628211ull;
		}
		for (; i < size; i++)
		{
			hash = (hash ^ bytes[i]) * 1099511628211ull;
		}
		return hash;
	}

	Entry* FindSharedContents(uint64_t hash, const void* data, uint64_t size) const
	{
		const auto [begin, end] = m_shared_contents.equal_range(hash);
		for (auto it = begin; it != end; ++it)
		{
			Entry* entry = it->second;
			if (entry->buffer.descriptor_range == size && std::memcmp(entry->mapped, data, static_cast<size_t>(size)) == 0)
			{
				return entry;
			}
		}
		return nullptr;
	}

	// Refusal diagnostics only: groups used entries of one usage by size and committed bytes.
	TransientPoolUsageOccupancy MeasureOccupancy(uint32_t usage) const
	{
		TransientPoolUsageOccupancy occupancy {};
		std::unordered_map<uint64_t, uint32_t> groups;
		for (const auto* entry: m_entries)
		{
			if (entry->scratch || entry->usage != usage)
			{
				continue;
			}
			if (!entry->used)
			{
				occupancy.free++;
				continue;
			}
			occupancy.used++;
			occupancy.used_snapshots += entry->snapshot_valid ? 1u : 0u;
			const uint64_t bytes = std::min<uint64_t>(entry->buffer.descriptor_range, entry->size);
			if (bytes == 4u)
			{
				occupancy.used_four_byte++;
				uint32_t word = 0;
				std::memcpy(&word, entry->mapped, sizeof(word));
				occupancy.used_four_byte_zero += word == 0u ? 1u : 0u;
			}
			uint64_t hash = 1469598103934665603ull ^ bytes;
			const auto* data = static_cast<const uint8_t*>(entry->mapped);
			for (uint64_t i = 0; i < std::min<uint64_t>(bytes, 4096u); ++i)
			{
				hash = (hash ^ data[i]) * 1099511628211ull;
			}
			const uint32_t members = ++groups[hash];
			occupancy.used_duplicates += members > 1u ? 1u : 0u;
			occupancy.largest_duplicate_group = std::max(occupancy.largest_duplicate_group, members);
		}
		return occupancy;
	}

	void DiscardNew(GraphicContext* ctx, Entry* entry)
	{
		EXIT_IF(entry == nullptr || m_entries.empty() || m_entries.back() != entry);
		DestroyEntry(ctx, entry);
	}

	// Snapshots no recording leased for this long are destroyed, a few per
	// capture, so bytes held for a finished scene return to the budget.
	void DestroyExpired(GraphicContext* ctx)
	{
		static constexpr uint32_t kMaxDestroyedPerCapture = 4u;
		for (uint32_t i = 0; i < kMaxDestroyedPerCapture && m_released.oldest != nullptr; ++i)
		{
			auto* entry = m_released.oldest;
			if (entry->lease_generation + kExpiredRecordings > m_lease_generation)
			{
				return;
			}
			UnindexSnapshot(entry);
			entry->snapshot_valid = false;
			DestroyEntry(ctx, entry);
		}
	}

	// Destroying an entry leaves no empty size list behind, so the free
	// snapshot index stays bounded by the sizes of live entries.
	void DropEmptyFreeSize(uint32_t usage, uint64_t size)
	{
		const auto free = m_free_snapshots.find(usage);
		if (free == m_free_snapshots.end())
		{
			return;
		}
		if (const auto list = free->second.find(size); list != free->second.end() && list->second.oldest == nullptr)
		{
			free->second.erase(list);
		}
	}

	void DestroyEntry(GraphicContext* ctx, Entry* entry)
	{
		EXIT_IF(ctx == nullptr || entry->used || entry->snapshot_valid || entry->scratch || m_total_bytes < entry->size);
		auto* moved                  = m_entries.back();
		m_entries[entry->pool_index] = moved;
		moved->pool_index            = entry->pool_index;
		m_entries.pop_back();
		UnindexFree(entry);
		DropEmptyFreeSize(entry->usage, entry->size);
		m_by_buffer.erase(&entry->buffer);
		m_usage_entries[entry->usage]--;
		m_total_bytes -= entry->size;
		VulkanUnmapMemory(ctx, &entry->buffer.memory);
		entry->mapped = nullptr;
		VulkanDeleteBuffer(ctx, &entry->buffer);
		delete entry;
	}

	// Bytes past the committed size read as zero; only the part of that tail
	// an earlier write reached needs clearing.
	// An unread tail keeps its stale bytes; nonzero_end still covers them.
	void Commit(Entry* entry, uint64_t size, bool zero_tail)
	{
		EXIT_IF(entry == nullptr || entry->mapped == nullptr || size == 0u || size > entry->size || entry->nonzero_end > entry->size);
		if (zero_tail)
		{
			ClearTail(entry, size);
		}
		entry->buffer.descriptor_range = size;
		entry->used = true;
		UnindexFree(entry);
	}

	void Lease(Entry* entry, TransientSnapshotLeases* leases)
	{
		entry->used = true;
		UnindexFree(entry);
		if (entry->lease_generation == leases->generation)
		{
			return;
		}
		entry->lease_generation = leases->generation;
		entry->leases++;
		leases->entries.push_back(entry);
	}

	void ClearTail(Entry* entry, uint64_t size)
	{
		const uint64_t tail_bytes = GpuMemoryTransientBufferTailBytes(entry->nonzero_end, size);
		if (tail_bytes != 0u)
		{
			std::memset(static_cast<uint8_t*>(entry->mapped) + size, 0, static_cast<size_t>(tail_bytes));
		}
		entry->nonzero_end = size;
	}

	void IndexFree(Entry* entry)
	{
		if (entry->scratch || entry->free_indexed)
		{
			return;
		}
		// Snapshots are ordered by release, so the least recently used one is recycled first.
		entry->free_snapshot = entry->snapshot_valid;
		if (entry->free_snapshot)
		{
			entry->free_list = &m_free_snapshots[entry->usage][entry->size];
			ListAppend(entry->free_list, entry, &Entry::free_older, &Entry::free_newer);
			ListAppend(&m_released, entry, &Entry::released_older, &Entry::released_newer);
		} else
		{
			entry->free_position = m_free[entry->usage].emplace(std::make_pair(entry->size, entry->creation), entry).first;
		}
		entry->free_indexed = true;
	}

	void UnindexFree(Entry* entry)
	{
		if (!entry->free_indexed)
		{
			return;
		}
		if (entry->free_snapshot)
		{
			ListUnlink(entry->free_list, entry, &Entry::free_older, &Entry::free_newer);
			ListUnlink(&m_released, entry, &Entry::released_older, &Entry::released_newer);
			entry->free_list = nullptr;
		} else
		{
			m_free[entry->usage].erase(entry->free_position);
		}
		entry->free_indexed = false;
	}

	std::vector<Entry*> m_entries;
	// Entries holding a valid snapshot, by the guest range and usage they hold.
	SnapshotIndex m_snapshots;
	// Unused entries without a snapshot, by usage, size and creation order.
	std::unordered_map<uint32_t, FreeIndex> m_free;
	// Unused entries holding a snapshot, by usage, size and release order.
	std::unordered_map<uint32_t, FreeSnapshotIndex> m_free_snapshots;
	// The same entries in release order across usages.
	TransientFreeList                                                             m_released;
	std::unordered_map<uint32_t, uint32_t>                                        m_usage_entries;
	// The zero carrier each usage holds until the next Reset.
	std::unordered_map<uint32_t, Entry*>              m_zero_carriers;
	// Uniform entries committed since the last Reset, by the hash of their bytes.
	std::unordered_multimap<uint64_t, Entry*>         m_shared_contents;
	std::unordered_map<const VulkanBuffer*, Entry*>   m_by_buffer;
	uint64_t            m_total_bytes = 0;
	uint64_t                                          m_lease_generation = 0;
	uint64_t                                          m_creations        = 0;
};

// A command pool holds one command buffer per submission slot (CommandPool::Create).
static_assert(kGpuMemoryTransientSnapshotPoolRecordings == CommandProcessorSubmissionSlots::SlotCount);

// Snapshots shared by the command buffers of one command pool (see TransientSnapshotLeases).
struct TransientSnapshotPool
{
	std::mutex          mutex;
	TransientBufferPool pool;
};

void TransientSnapshotPoolDestroy(GraphicContext* ctx, VulkanCommandPool* pool)
{
	EXIT_IF(pool == nullptr);
	if (pool->snapshots == nullptr)
	{
		return;
	}
	pool->snapshots->pool.Destroy(ctx);
	delete pool->snapshots;
	pool->snapshots = nullptr;
}

// CommandBuffer methods (uses TransientBufferPool from Internal.h)

bool CommandBuffer::SupportsGraphics() const
{
	EXIT_IF(g_render_ctx == nullptr);
	EXIT_IF(m_queue < 0 || m_queue >= GraphicContext::QUEUES_NUM);

	const auto* ctx = g_render_ctx->GetGraphicCtx();
	return ctx->queues[m_queue].family == ctx->queues[GraphicContext::QUEUE_GFX].family;
}

bool CommandBuffer::IsInvalid() const
{
	EXIT_IF(g_render_ctx == nullptr);

	// No pool lock: buffers_count is fixed when the pool is created, and only this
	// buffer's Allocate and Free change m_index. Every draw checks this many times.
	return m_pool == nullptr || m_index == static_cast<uint32_t>(-1) || m_index >= m_pool->buffers_count;
}

void CommandBuffer::Allocate()
{
	EXIT_IF(!IsInvalid());

	m_pool = g_command_pool.GetPool(m_queue);

	Core::LockGuard lock(m_pool->mutex);

	if (m_pool->snapshots == nullptr)
	{
		m_pool->snapshots = new TransientSnapshotPool;
	}

	for (uint32_t i = 0; i < m_pool->buffers_count; i++)
	{
		if (!m_pool->busy[i])
		{
			m_pool->busy[i] = true;
			MarkCommandBufferResetting();
			const auto reset_result = vkResetCommandBuffer(m_pool->buffers[i], VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT);
			if (reset_result != VK_SUCCESS)
			{
				VulkanSubmitFaultReport("command_buffer_allocate_reset", reset_result);
				EXIT("vkResetCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(reset_result), m_queue,
				     i);
			}
			ReleasePipelineLeases();
			m_index = i;
			// Callers may take a recording handle before Begin.
			m_main = m_pool->buffers[i];
			break;
		}
	}

	if (IsInvalid()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: IsInvalid() condition ignored (continuing)\n"); }
}

void CommandBuffer::Free()
{
	EXIT_IF(IsInvalid());

	Core::LockGuard lock(m_pool->mutex);

	WaitForFence();
	if (m_snapshot_leases != nullptr)
	{
		auto*                       shared = m_pool->snapshots;
		std::lock_guard<std::mutex> lock(shared->mutex);
		shared->pool.ReleaseLeases(m_snapshot_leases);
		delete m_snapshot_leases;
		m_snapshot_leases = nullptr;
	}
	if (m_transient_buffers != nullptr)
	{
		m_transient_buffers->Destroy(g_render_ctx->GetGraphicCtx());
		delete m_transient_buffers;
		m_transient_buffers = nullptr;
	}
	if (m_transient_scratch_buffers != nullptr)
	{
		m_transient_scratch_buffers->Destroy(g_render_ctx->GetGraphicCtx());
		delete m_transient_scratch_buffers;
		m_transient_scratch_buffers = nullptr;
	}
	if (m_transient_copy_buffers != nullptr)
	{
		m_transient_copy_buffers->Destroy(g_render_ctx->GetGraphicCtx());
		delete m_transient_copy_buffers;
		m_transient_copy_buffers = nullptr;
	}
	if (m_transport_descriptor_pool != VK_NULL_HANDLE)
	{
		vkDestroyDescriptorPool(g_render_ctx->GetGraphicCtx()->device, m_transport_descriptor_pool, nullptr);
		m_transport_descriptor_pool = VK_NULL_HANDLE;
	}
	for (auto* query_pool: m_timestamp_pools)
	{
		vkDestroyQueryPool(g_render_ctx->GetGraphicCtx()->device, query_pool, nullptr);
	}
	m_timestamp_pools.clear();
	m_timestamps = 0;
	DestroyRecordingUploads();

	m_pool->busy[m_index] = false;
	MarkCommandBufferResetting();
	const auto reset_result = ResetCommandBuffers();
	if (reset_result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("command_buffer_free_reset", reset_result);
		EXIT("vkResetCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(reset_result), m_queue,
		     m_index);
	}
	ReleasePipelineLeases();
	m_index = static_cast<uint32_t>(-1);
	m_main  = nullptr;

	if (!IsInvalid()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !IsInvalid() condition ignored (continuing)\n"); }
}

bool CommandBuffer::AttachPipelineLease(VulkanPipeline* pipeline, bool* added)
{
	if (pipeline == nullptr || added == nullptr || m_pool == nullptr || m_index == static_cast<uint32_t>(-1) || m_execute)
	{
		return false;
	}

	std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
	if (!m_recording || m_resetting)
	{
		return false;
	}
	if (std::find(m_pipeline_leases.begin(), m_pipeline_leases.end(), pipeline) != m_pipeline_leases.end())
	{
		*added = false;
		return true;
	}
	const size_t max_pipeline_leases = PipelineCache::MaxPipelineCount();
	if (m_pipeline_leases.size() >= max_pipeline_leases)
	{
		return false;
	}
	if (m_pipeline_leases.capacity() < max_pipeline_leases)
	{
		m_pipeline_leases.reserve(max_pipeline_leases);
	}

	m_pipeline_leases.push_back(pipeline);
	*added = true;
	return true;
}

void CommandBuffer::MarkCommandBufferResetting()
{
	std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
	m_recording = false;
	m_resetting = true;
}

void CommandBuffer::ReleasePipelineLeases()
{
	std::vector<VulkanPipeline*> leases;
	{
		std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
		leases.swap(m_pipeline_leases);
	}

	if (!leases.empty())
	{
		EXIT_IF(g_render_ctx == nullptr);
		auto* pipeline_cache = g_render_ctx->GetPipelineCache();
		EXIT_IF(pipeline_cache == nullptr);
		for (auto* pipeline: leases)
		{
			pipeline_cache->ReleasePipelineLease(pipeline);
		}
		leases.clear();
	}

	// Keep the bounded pointer-vector capacity with the command buffer for its
	// next recording instead of allocating again on every reset.
	{
		std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
		if (m_pipeline_leases.empty())
		{
			m_pipeline_leases.swap(leases);
		}
		m_recording = false;
		m_resetting = false;
	}
}

void CommandBuffer::Begin()
{
	EXIT_IF(IsInvalid());
	EXIT_IF(!m_deferred.Empty());
	m_open_render_pass.reset();
	// End closes the pass, which stores every layered depth pass back.
	EXIT_IF(!m_layered_depth_stores.empty());
	{
		std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
		EXIT_IF(m_recording || m_resetting);
	}
	if (m_snapshot_leases != nullptr)
	{
		auto*                       shared = m_pool->snapshots;
		std::lock_guard<std::mutex> lock(shared->mutex);
		shared->pool.BeginLeases(m_snapshot_leases);
	}
	if (m_transient_buffers != nullptr)
	{
		m_transient_buffers->Reset();
	}
	if (m_transient_scratch_buffers != nullptr)
	{
		m_transient_scratch_buffers->Reset();
	}
	if (m_transient_copy_buffers != nullptr)
	{
		m_transient_copy_buffers->Reset();
	}
	if (m_transport_descriptor_pool != VK_NULL_HANDLE)
	{
		vkResetDescriptorPool(g_render_ctx->GetGraphicCtx()->device, m_transport_descriptor_pool, 0);
	}
	for (uint32_t i = 0; i * kTimestampsPerPool < m_timestamps; i++)
	{
		vkResetQueryPool(g_render_ctx->GetGraphicCtx()->device, m_timestamp_pools[i], 0, kTimestampsPerPool);
	}
	m_timestamps                = 0;
	m_previous_draw_kills_depth = false;
	DestroyRecordingUploads();
	m_device_awaited.clear();
	m_device_wait_semaphores.clear();
	m_device_wait_values.clear();
	// A barrier at the start of a recording still orders it after earlier submissions.
	const uint8_t initial_producers =
	    SupportsGraphics() ? BarrierProducerAll : static_cast<uint8_t>(BarrierProducerCompute | BarrierProducerTransfer);
	m_dirty_barrier_producers = initial_producers;
	m_full_barrier_recorded   = false;
	m_recording_begin_time    = GpuMemoryGetCurrentTime();
	// Chunks of an executed recording that was not reset are reset again when they begin.
	m_chunks.clear();
	m_geometry_segment = {};
	m_geometry_pass    = {};
	m_geometry_hazards = 0;
	m_geometry_output  = nullptr;
	m_geometry_offset  = 0;
	m_segment_attachments.clear();

	auto* buffer = m_pool->buffers[m_index];
	m_chunks.push_back(buffer);
	m_main = buffer;
	ForgetDrawPipeline();

	VkCommandBufferBeginInfo begin_info {};
	begin_info.sType            = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	begin_info.pNext            = nullptr;
	begin_info.flags            = 0;
	begin_info.pInheritanceInfo = nullptr;

	const auto result = vkBeginCommandBuffer(buffer, &begin_info);
	if (result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("command_buffer_begin", result);
		EXIT("vkBeginCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(result), m_queue, m_index);
	}
	{
		std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
		m_recording = true;
	}
}

VulkanBuffer* CommandBuffer::UploadTransientBuffer(const void* data, uint64_t size, uint32_t usage)
{
	EXIT_IF(IsInvalid());
	if (m_transient_buffers == nullptr)
	{
		m_transient_buffers = new TransientBufferPool;
	}
	return m_transient_buffers->Upload(g_render_ctx->GetGraphicCtx(), data, size, usage,
	                                   GpuMemoryTransientBufferAllocationClass::Critical);
}

VulkanBuffer* CommandBuffer::UploadTransientZeroCarrier(uint32_t usage)
{
	EXIT_IF(IsInvalid());
	if (m_transient_buffers == nullptr)
	{
		m_transient_buffers = new TransientBufferPool;
	}
	return m_transient_buffers->ZeroCarrier(g_render_ctx->GetGraphicCtx(), usage);
}

VulkanBuffer* CommandBuffer::CaptureTransientSnapshotBuffer(uint64_t vaddr, uint64_t size, uint64_t read_begin, uint32_t usage,
	                                                         bool zero_tail, uint64_t* validation_ns, uint64_t* upload_ns, uint64_t* compare_ns,
	                                                         bool* reused)
{
	EXIT_IF(IsInvalid());
	auto*                       shared = m_pool->snapshots;
	std::lock_guard<std::mutex> lock(shared->mutex);
	if (m_snapshot_leases == nullptr)
	{
		m_snapshot_leases = new TransientSnapshotLeases;
		shared->pool.BeginLeases(m_snapshot_leases);
	}
	return shared->pool.Capture(g_render_ctx->GetGraphicCtx(), vaddr, size, read_begin, usage, zero_tail, m_snapshot_leases, validation_ns,
	                            upload_ns, compare_ns, reused);
}

bool CommandBuffer::ReadTransientSnapshotBuffer(const VulkanBuffer* storage_buffer, uint64_t expected_vaddr, uint64_t offset,
	                                               uint64_t size, void* dst) const
{
	if (m_snapshot_leases == nullptr)
	{
		return false;
	}
	auto*                       shared = m_pool->snapshots;
	std::lock_guard<std::mutex> lock(shared->mutex);
	return shared->pool.ReadSnapshot(storage_buffer, expected_vaddr, offset, size, dst);
}

bool CommandBuffer::TransientSnapshotIndexRange(const VulkanBuffer* snapshot, uint64_t expected_vaddr, uint32_t element_size, uint32_t count,
                                                uint32_t* minimum, uint32_t* maximum)
{
	if (m_snapshot_leases == nullptr)
	{
		return false;
	}
	auto*                       shared = m_pool->snapshots;
	std::lock_guard<std::mutex> lock(shared->mutex);
	return shared->pool.SnapshotIndexRange(snapshot, expected_vaddr, element_size, count, minimum, maximum);
}

VulkanBuffer* CommandBuffer::AllocateTransientScratchBuffer(uint64_t size, uint32_t usage)
{
	EXIT_IF(IsInvalid());
	if (m_transient_scratch_buffers == nullptr)
	{
		m_transient_scratch_buffers = new TransientBufferPool;
	}
	return m_transient_scratch_buffers->Scratch(g_render_ctx->GetGraphicCtx(), size, usage, false);
}

VulkanBuffer* CommandBuffer::AllocateTransientCopyBuffer(uint64_t size)
{
	EXIT_IF(IsInvalid());
	if (m_transient_copy_buffers == nullptr)
	{
		m_transient_copy_buffers = new TransientBufferPool;
	}
	return m_transient_copy_buffers->Scratch(g_render_ctx->GetGraphicCtx(), size,
	                                         VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
}

VulkanBuffer* CommandBuffer::TransportStorage(uint64_t size, uint32_t usage)
{
	EXIT_IF(IsInvalid());
	EXIT_IF(size == 0u);
	Core::LockGuard lock(m_pool->mutex);
	if (m_pool->transport_storage == nullptr)
	{
		auto* storage            = new VulkanBuffer;
		storage->usage           = usage;
		storage->memory.property = static_cast<uint32_t>(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		VulkanCreateBuffer(g_render_ctx->GetGraphicCtx(), size, storage);
		storage->descriptor_range = size;
		m_pool->transport_storage = storage;
	}
	auto* storage = m_pool->transport_storage;
	EXIT_IF(storage->usage != usage);
	return size <= storage->descriptor_range ? storage : nullptr;
}

// Ranges start on the strictest storage-buffer offset alignment Vulkan allows.
static uint64_t GeometryOutputSpan(uint64_t size)
{
	constexpr uint64_t kAlignment = 256u;
	return (size + kAlignment - 1u) & ~(kAlignment - 1u);
}

// Shared like the transport storage: each geometry pass orders its fill after
// the earlier pulls of the queue. Capacity grows by powers of two when one pass
// needs more, so the replaced buffers kept until the pool is destroyed stay
// below the current one. A range that does not fit after the earlier ones of
// the recording starts over at 0, which the next fill orders the same way.
VulkanBuffer* CommandBuffer::GeometryOutput(uint64_t size, uint64_t* offset)
{
	EXIT_IF(IsInvalid());
	EXIT_IF(size == 0u || offset == nullptr);
	constexpr uint64_t kMinBytes = 16u * 1024u * 1024u;
	if (size > kGeometryOutputMaxBytes)
	{
		return nullptr;
	}
	Core::LockGuard lock(m_pool->mutex);
	auto*&          output = m_pool->geometry_output;
	if (output == nullptr || size > output->descriptor_range)
	{
		uint64_t capacity = kMinBytes;
		while (capacity < size)
		{
			capacity *= 2u;
		}
		if (output != nullptr)
		{
			m_pool->retired_geometry_outputs.push_back(output);
		}
		output        = new VulkanBuffer;
		output->usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		output->memory.property = static_cast<uint32_t>(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		VulkanCreateBuffer(g_render_ctx->GetGraphicCtx(), capacity, output);
		output->descriptor_range = capacity;
	}
	if (output != m_geometry_output || m_geometry_offset + size > output->descriptor_range)
	{
		m_geometry_output = output;
		m_geometry_offset = 0;
	}
	*offset = m_geometry_offset;
	m_geometry_offset += GeometryOutputSpan(size);
	return output;
}

void CommandBuffer::BeginGeometryPass(VulkanBuffer* output, uint64_t offset, uint64_t size)
{
	EXIT_IF(IsInvalid());
	EXIT_IF(output == nullptr || m_geometry_pass.pending || m_geometry_pass.segment != nullptr);
	m_geometry_pass         = {};
	m_geometry_pass.pending = true;
	m_geometry_pass.output  = output;
	m_geometry_pass.offset  = offset;
	m_geometry_pass.end     = offset + GeometryOutputSpan(size);
}

VkCommandBuffer CommandBuffer::EndGeometryPass()
{
	EXIT_IF(IsInvalid());
	// A bind that took no state placed nothing: the pass is recorded inline.
	auto* segment = m_geometry_pass.segment;
	// Commands outside a render pass after the placement would run after the pass.
	EXIT_IF(segment != nullptr && m_geometry_hazards != m_geometry_pass.hazards);
	m_geometry_pass = {};
	return segment;
}

// Joins the open segment when nothing it must follow was recorded since it
// opened and the pass's output continues the segment's range; else opens one.
VkCommandBuffer CommandBuffer::PlaceGeometryPass()
{
	auto&      pass    = m_geometry_pass;
	auto&      segment = m_geometry_segment;
	const bool joins   = segment.passes != nullptr && segment.hazards == m_geometry_hazards && segment.output == pass.output &&
	                   segment.end == pass.offset;
	pass.pending = false;
	if (!joins)
	{
		if (m_chunks.size() + 2u > 1u + VulkanCommandPool::CHUNKS_PER_SLOT)
		{
			return nullptr;
		}
		CloseGeometrySegment();
		OpenGeometrySegment(pass.output, pass.offset);
	}
	segment.end  = pass.end;
	pass.segment = segment.passes;
	pass.hazards = m_geometry_hazards;
	return pass.segment;
}

void CommandBuffer::BindDrawPipeline(VkCommandBuffer vk_buffer, VkPipeline pipeline)
{
	EXIT_IF(vk_buffer == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE);

	if (vk_buffer == m_draw_pipeline_buffer && pipeline == m_draw_pipeline)
	{
		return;
	}
	DeferredState(vk_buffer)->BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	m_draw_pipeline_buffer = vk_buffer;
	m_draw_pipeline        = pipeline;
}

VkCommandBuffer CommandBuffer::BeginChunk()
{
	const size_t used = m_chunks.size() - 1u;
	EXIT_IF(used >= VulkanCommandPool::CHUNKS_PER_SLOT);
	auto* chunk = m_pool->chunks[m_index * VulkanCommandPool::CHUNKS_PER_SLOT + used];
	m_chunks.push_back(chunk);
	ForgetDrawPipeline();

	VkCommandBufferBeginInfo begin_info {};
	begin_info.sType  = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	const auto result = vkBeginCommandBuffer(chunk, &begin_info);
	if (result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("command_buffer_begin", result);
		EXIT("vkBeginCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(result), m_queue, m_index);
	}
	return chunk;
}

// The main chunk recorded so far stays open to receive the segment's fill on
// close; later commands go to a new one after the segment.
void CommandBuffer::OpenGeometrySegment(VulkanBuffer* output, uint64_t offset)
{
	FlushDeferredState();
	CloseRenderPass();
	m_dirty_barrier_producers |= BarrierProducerGraphics | BarrierProducerCompute;

	auto& segment       = m_geometry_segment;
	segment.predecessor = m_main;
	segment.passes      = BeginChunk();
	m_main              = BeginChunk();
	segment.output      = output;
	segment.begin       = offset;
	segment.end         = offset;
	segment.hazards     = m_geometry_hazards;
}

static void EndChunk(VkCommandBuffer chunk, int queue, uint32_t slot)
{
	const auto result = vkEndCommandBuffer(chunk);
	if (result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("command_buffer_end", result);
		EXIT("vkEndCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(result), queue, slot);
	}
}

void CommandBuffer::CloseGeometrySegment()
{
	FlushDeferredState();
	auto& segment = m_geometry_segment;
	if (segment.passes == nullptr)
	{
		return;
	}
	// The pulls after the segment read its records.
	VkMemoryBarrier barrier {};
	barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(segment.passes, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &barrier, 0,
	                     nullptr, 0, nullptr);
	EndChunk(segment.passes, m_queue, m_index);

	// The zeroed output, after the pulls recorded before the segment that may still read the range.
	auto* before = segment.predecessor;
	vkCmdPipelineBarrier(before, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 0,
	                     nullptr);
	VulkanCmdFillBuffer(before, segment.output->buffer, segment.begin, segment.end - segment.begin, 0u);
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier(before, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0,
	                     nullptr);
	EndChunk(before, m_queue, m_index);
	segment = {};
	m_segment_attachments.clear();
}

void CommandBuffer::NoteSegmentAttachment(const VulkanImage* image)
{
	if (image != nullptr && std::find(m_segment_attachments.begin(), m_segment_attachments.end(), image) == m_segment_attachments.end())
	{
		m_segment_attachments.push_back(image);
	}
}

void CommandBuffer::ReadImage(const VulkanImage* image)
{
	EXIT_IF(IsInvalid());
	if (m_geometry_pass.pending &&
	    std::find(m_segment_attachments.begin(), m_segment_attachments.end(), image) != m_segment_attachments.end())
	{
		m_geometry_hazards++;
	}
}

VkResult CommandBuffer::ResetCommandBuffers()
{
	FlushDeferredState();
	auto result = vkResetCommandBuffer(m_pool->buffers[m_index], VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT);
	for (size_t i = 1; i < m_chunks.size() && result == VK_SUCCESS; i++)
	{
		result = vkResetCommandBuffer(m_chunks[i], VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT);
	}
	m_chunks.clear();
	m_deferred.Clear();
	m_deferred_target = VK_NULL_HANDLE;
	return result;
}

void CommandBuffer::SeparateDepthKillDraw(bool kills_with_depth_write)
{
	EXIT_IF(IsInvalid());
	const bool separate         = kills_with_depth_write || m_previous_draw_kills_depth;
	m_previous_draw_kills_depth = kills_with_depth_write;
	auto* gctx                  = g_render_ctx->GetGraphicCtx();
	if (!separate || !gctx->separate_depth_kill_draws)
	{
		return;
	}
	// Nothing reads the value: the pipelined write itself keeps the draws apart.
	WriteSeparatingTimestamp();
}

void CommandBuffer::WriteSeparatingTimestamp()
{
	EXIT_IF(IsInvalid());
	auto*          gctx       = g_render_ctx->GetGraphicCtx();
	const uint32_t pool_index = m_timestamps / kTimestampsPerPool;
	if (pool_index == m_timestamp_pools.size())
	{
		VkQueryPoolCreateInfo info {};
		info.sType             = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		info.queryType         = VK_QUERY_TYPE_TIMESTAMP;
		info.queryCount        = kTimestampsPerPool;
		VkQueryPool query_pool = VK_NULL_HANDLE;
		const auto  result     = vkCreateQueryPool(gctx->device, &info, nullptr, &query_pool);
		if (result != VK_SUCCESS)
		{
			EXIT("vkCreateQueryPool failed: result=%d\n", static_cast<int>(result));
		}
		vkResetQueryPool(gctx->device, query_pool, 0, kTimestampsPerPool);
		m_timestamp_pools.push_back(query_pool);
	}
	WriteTimestamp({m_timestamp_pools[pool_index], m_timestamps % kTimestampsPerPool});
	m_timestamps++;
}

void CommandBuffer::WriteTimestamp(const TimestampQuery& query)
{
	EXIT_IF(IsInvalid() || query.pool == VK_NULL_HANDLE);
	DeferredState(m_main)->WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query.pool, query.query);
}

VkDescriptorSet CommandBuffer::AllocateTransportDescriptorSet(VkDescriptorSetLayout layout)
{
	EXIT_IF(IsInvalid());
	EXIT_IF(layout == VK_NULL_HANDLE);
	if (m_transport_descriptor_pool == VK_NULL_HANDLE)
	{
		VkDescriptorPoolSize size {};
		size.type            = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		size.descriptorCount = kTransportSetsMax * kTransportBindingsMax;
		VkDescriptorPoolCreateInfo info {};
		info.sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		info.maxSets       = kTransportSetsMax;
		info.poolSizeCount = 1;
		info.pPoolSizes    = &size;
		const auto result  = vkCreateDescriptorPool(g_render_ctx->GetGraphicCtx()->device, &info, nullptr, &m_transport_descriptor_pool);
		if (result != VK_SUCCESS)
		{
			m_transport_descriptor_pool = VK_NULL_HANDLE;
			return VK_NULL_HANDLE;
		}
	}
	VkDescriptorSetAllocateInfo info {};
	info.sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	info.descriptorPool     = m_transport_descriptor_pool;
	info.descriptorSetCount = 1;
	info.pSetLayouts        = &layout;
	VkDescriptorSet set     = VK_NULL_HANDLE;
	return vkAllocateDescriptorSets(g_render_ctx->GetGraphicCtx()->device, &info, &set) == VK_SUCCESS ? set : VK_NULL_HANDLE;
}

VulkanBuffer* CommandBuffer::UploadRecordingBuffer(const void* data, uint64_t size, uint32_t usage)
{
	EXIT_IF(IsInvalid() || data == nullptr || size == 0u || usage == 0u);
	auto*                      ctx = g_render_ctx->GetGraphicCtx();
	const DebugStatsScopedWork upload_work(DebugStatsRecordUpload, size);
	auto*                      upload = new VulkanBuffer;
	upload->usage                     = usage;
	upload->memory.property           = static_cast<uint32_t>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VulkanCreateBuffer(ctx, size, upload);
	void* mapped = nullptr;
	VulkanMapMemory(ctx, &upload->memory, &mapped);
	EXIT_IF(mapped == nullptr);
	std::memcpy(mapped, data, static_cast<size_t>(size));
	VulkanUnmapMemory(ctx, &upload->memory);
	m_recording_uploads.push_back(upload);
	return upload;
}

// The previous recording's fence has signalled (Begin) or been waited for (Free).
void CommandBuffer::DestroyRecordingUploads()
{
	for (auto* upload: m_recording_uploads)
	{
		VulkanDeleteBuffer(g_render_ctx->GetGraphicCtx(), upload);
		delete upload;
	}
	m_recording_uploads.clear();
}

void CommandBuffer::DeferDepthPlaneStoreBack(DepthStencilVulkanImage* depth)
{
	EXIT_IF(depth == nullptr || depth->storage_plane == nullptr);
	if (std::find(m_depth_plane_store_backs.begin(), m_depth_plane_store_backs.end(), depth) == m_depth_plane_store_backs.end())
	{
		m_depth_plane_store_backs.push_back(depth);
	}
}

void CommandBuffer::DeferLayeredDepthStore(DepthSliceArray* array, std::vector<DepthStencilVulkanImage*> slices)
{
	EXIT_IF(array == nullptr || slices.empty());
	m_layered_depth_stores.push_back({array, std::move(slices)});
}

void CommandBuffer::DeferStencilPlaneStoreBack(DepthStencilVulkanImage* depth)
{
	EXIT_IF(depth == nullptr || depth->stencil_storage_plane == nullptr);
	if (std::find(m_stencil_plane_store_backs.begin(), m_stencil_plane_store_backs.end(), depth) == m_stencil_plane_store_backs.end())
	{
		m_stencil_plane_store_backs.push_back(depth);
	}
}

void CommandBuffer::StoreBackDepthPlanes()
{
	for (auto* depth: m_depth_plane_store_backs)
	{
		if (!UtilCopyTexelBits(this, depth->storage_plane, depth, static_cast<uint64_t>(depth->layout)))
		{
			EXIT("depth storage plane store-back failed: extent=%ux%u format=%u\n", depth->extent.width, depth->extent.height,
			     static_cast<uint32_t>(depth->format));
		}
		depth->content_stamp = VulkanImageNextStamp();
	}
	m_depth_plane_store_backs.clear();
	for (auto* depth: m_stencil_plane_store_backs)
	{
		if (!UtilCopyStencilBits(this, depth->stencil_storage_plane, depth, static_cast<uint64_t>(depth->layout)))
		{
			EXIT("stencil storage plane store-back failed: extent=%ux%u format=%u\n", depth->extent.width, depth->extent.height,
			     static_cast<uint32_t>(depth->format));
		}
		depth->content_stamp = VulkanImageNextStamp();
	}
	m_stencil_plane_store_backs.clear();
}

void CommandBuffer::End()
{
	EXIT_IF(IsInvalid());

	auto* buffer = RecordOutsideRenderPassSync();
	CloseGeometrySegment();

	const auto result = vkEndCommandBuffer(buffer);
	if (result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("command_buffer_end", result);
		EXIT("vkEndCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(result), m_queue, m_index);
	}
	{
		std::lock_guard<std::mutex> lock(m_pipeline_lease_mutex);
		m_recording = false;
	}
	DebugStatsRecordCommandBuffer();
}

VulkanSubmitAttempt CommandBuffer::MakeSubmitAttempt(VulkanSubmitKind kind, bool signals_semaphore) const
{
	VulkanSubmitAttempt attempt;
	attempt.kind                     = kind;
	attempt.has_host_submission      = m_has_submission;
	attempt.host_submission_sequence = m_has_submission ? m_submission.sequence : 0u;
	attempt.has_guest_context        = m_has_guest_context;
	attempt.guest_submit             = m_guest_submit;
	attempt.queue                    = static_cast<uint32_t>(m_queue);
	attempt.command_buffer_slot      = m_index;
	attempt.presented_frame          = WindowGetPresentedFrameNum();
	attempt.pm4_op                   = m_pm4_op;
	attempt.pm4_dw                   = m_pm4_dw;
	attempt.signals_semaphore        = signals_semaphore;
	return attempt;
}

void CommandBuffer::ReportSubmitFault(const char* stage, VkResult result) const
{
	VulkanReportDeviceFault(result);
	if (result != VK_ERROR_DEVICE_LOST || !VulkanSubmitFaultTraceEnabled())
	{
		return;
	}
	const auto context = MakeSubmitAttempt(VulkanSubmitKind::CommandBuffer, false);
	VulkanSubmitFaultReport(stage, result, nullptr, &context);
}

void CommandBuffer::MarkRecentDrawsSubmitCalled() const
{
	if (auto* trail = VulkanRecentDrawTraceTrail(); trail != nullptr && m_has_submission)
	{
		trail->MarkSubmitCalled(static_cast<uint32_t>(m_queue), m_submission.sequence);
	}
}

void CommandBuffer::MarkRecentDrawsSubmitReturned(VkResult result) const
{
	if (auto* trail = VulkanRecentDrawTraceTrail(); trail != nullptr && m_has_submission)
	{
		trail->MarkSubmitReturned(static_cast<uint32_t>(m_queue), m_submission.sequence, result);
	}
}

void CommandBuffer::MarkRecentDrawsFenceCompleted() const
{
	if (auto* trail = VulkanRecentDrawTraceTrail(); trail != nullptr && m_has_submission)
	{
		trail->MarkFenceCompleted(static_cast<uint32_t>(m_queue), m_submission.sequence);
	}
}

// Signals of one submission: the caller's binary semaphore and, for a
// command-processor submission, the queue timeline its ring waits on.
struct SubmitSignals
{
	VkSemaphore                   semaphores[2] {};
	uint64_t                      values[2] {};
	VkTimelineSemaphoreSubmitInfo timeline {};
	std::vector<VkPipelineStageFlags> wait_stages;
};

void CommandBuffer::AwaitSubmissionOnDevice(SubmissionId submission, VkSemaphore timeline, uint64_t value)
{
	EXIT_IF(timeline == nullptr || value == 0);
	for (size_t i = 0; i < m_device_awaited.size(); i++)
	{
		if (m_device_awaited[i].queue == submission.queue)
		{
			m_device_awaited[i].sequence = std::max(m_device_awaited[i].sequence, submission.sequence);
			m_device_wait_values[i]      = std::max(m_device_wait_values[i], value);
			return;
		}
	}
	m_device_awaited.push_back(submission);
	m_device_wait_semaphores.push_back(timeline);
	m_device_wait_values.push_back(value);
}

void CommandBuffer::AwaitImageFills()
{
	if (m_image_fill_batch)
	{
		return;
	}
	const uint64_t value = UtilFlushImageFills();
	if (value != 0)
	{
		AwaitSubmissionOnDevice(SubmissionId {GpuQueueId {GraphicContext::QUEUE_UTIL}, value},
		                        g_render_ctx->GetGraphicCtx()->queues[GraphicContext::QUEUE_UTIL].timeline, value);
	}
}

bool CommandBuffer::AwaitsSubmissionOnDevice(SubmissionId submission) const
{
	return std::any_of(m_device_awaited.begin(), m_device_awaited.end(), [&](const SubmissionId& awaited)
	                   { return awaited.queue == submission.queue && awaited.sequence >= submission.sequence; });
}

// The submission waits, before any of its commands, for the timeline values of the submissions it awaits.
static void AttachSubmitWaits(const std::vector<VkSemaphore>& semaphores, const std::vector<uint64_t>& values, SubmitSignals* signals,
                              VkSubmitInfo* submit_info)
{
	if (semaphores.empty())
	{
		return;
	}
	signals->wait_stages.assign(semaphores.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
	signals->timeline.sType                   = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
	signals->timeline.waitSemaphoreValueCount = static_cast<uint32_t>(values.size());
	signals->timeline.pWaitSemaphoreValues    = values.data();
	submit_info->pNext                        = &signals->timeline;
	submit_info->waitSemaphoreCount           = static_cast<uint32_t>(semaphores.size());
	submit_info->pWaitSemaphores              = semaphores.data();
	submit_info->pWaitDstStageMask            = signals->wait_stages.data();
}

// Call with the queue lock held: timeline values rise in submission order.
static void AttachSubmitSignals(VulkanQueueInfo* queue, VkSemaphore binary, bool timeline, SubmitSignals* signals,
                                VkSubmitInfo* submit_info, uint64_t* timeline_value)
{
	uint32_t count  = 0;
	*timeline_value = 0;
	if (binary != nullptr)
	{
		signals->semaphores[count++] = binary;
	}
	if (timeline)
	{
		*timeline_value                             = ++queue->timeline_value;
		signals->semaphores[count]                  = queue->timeline;
		signals->values[count++]                    = *timeline_value;
		signals->timeline.sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
		signals->timeline.signalSemaphoreValueCount = count;
		signals->timeline.pSignalSemaphoreValues    = signals->values;
		submit_info->pNext                          = &signals->timeline;
	}
	submit_info->signalSemaphoreCount = count;
	submit_info->pSignalSemaphores    = count != 0 ? signals->semaphores : nullptr;
}

bool CommandBuffer::GetTimeline(VkDevice* device, VkSemaphore* semaphore, uint64_t* value) const
{
	EXIT_IF(device == nullptr || semaphore == nullptr || value == nullptr);
	EXIT_IF(m_queue < 0 || m_queue >= GraphicContext::QUEUES_NUM);
	if (m_timeline_value == 0)
	{
		return false;
	}
	const auto* ctx = g_render_ctx->GetGraphicCtx();
	*device         = ctx->device;
	*semaphore      = ctx->queues[m_queue].timeline;
	*value          = m_timeline_value;
	return true;
}

void CommandBuffer::Execute()
{
	EXIT_IF(IsInvalid());
	AwaitImageFills();

	auto* fence = m_pool->fences[m_index];

	VkSubmitInfo submit_info {};
	submit_info.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit_info.pNext                = nullptr;
	submit_info.waitSemaphoreCount   = 0;
	submit_info.pWaitSemaphores      = nullptr;
	submit_info.pWaitDstStageMask    = nullptr;
	submit_info.commandBufferCount   = static_cast<uint32_t>(m_chunks.size());
	submit_info.pCommandBuffers      = m_chunks.data();
	submit_info.signalSemaphoreCount = 0;
	submit_info.pSignalSemaphores    = nullptr;

	EXIT_IF(m_queue < 0 || m_queue >= GraphicContext::QUEUES_NUM);

	auto&         queue    = g_render_ctx->GetGraphicCtx()->queues[m_queue];
	auto*         trail    = VulkanSubmitFaultTraceTrail();
	SubmitSignals signals;
	const auto  sequence = m_has_submission ? m_submission.sequence : 0u;
	VulkanSubmitAttempt attempt {};
	VulkanSubmitAttempt observed {};
	if (trail != nullptr)
	{
		attempt = MakeSubmitAttempt(VulkanSubmitKind::CommandBuffer, false);
	}

	const VkResult result = VulkanCallAndPublishOnSuccess(
	    [&]() -> VkResult
	    {
		    EXIT_IF(queue.mutex == nullptr);
		    Core::LockGuard queue_lock(*queue.mutex);
		    AttachSubmitSignals(&queue, nullptr, m_has_submission || m_image_fill_batch, &signals, &submit_info, &m_timeline_value);
		    AttachSubmitWaits(m_device_wait_semaphores, m_device_wait_values, &signals, &submit_info);
		    MarkRecentDrawsSubmitCalled();
		    return VulkanTraceSubmitAttempt(trail, attempt, [&] { return vkQueueSubmit(queue.vk_queue, 1, &submit_info, fence); },
		                                    &observed);
	    },
	    [&]
	    {
		    DebugStatsRecordSubmit();
		    m_execute = true;
	    });
	MarkRecentDrawsSubmitReturned(result);
	if (result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("queue_submit", result, trail != nullptr ? &observed : nullptr);
		EXIT("vkQueueSubmit failed: result=%d queue=%d slot=%" PRIu32 " sequence=%" PRIu64 "\n", static_cast<int>(result),
		     m_queue, m_index, sequence);
	}
}

void CommandBuffer::ExecuteWithSemaphore(VkSemaphore signal_semaphore)
{
	EXIT_IF(IsInvalid());
	EXIT_IF(signal_semaphore == nullptr);
	AwaitImageFills();

	auto* fence = m_pool->fences[m_index];

	VkSubmitInfo submit_info {};
	submit_info.sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit_info.pNext                = nullptr;
	submit_info.waitSemaphoreCount   = 0;
	submit_info.pWaitSemaphores      = nullptr;
	submit_info.pWaitDstStageMask    = nullptr;
	submit_info.commandBufferCount   = static_cast<uint32_t>(m_chunks.size());
	submit_info.pCommandBuffers      = m_chunks.data();
	submit_info.signalSemaphoreCount = 0;
	submit_info.pSignalSemaphores    = nullptr;

	EXIT_IF(m_queue < 0 || m_queue >= GraphicContext::QUEUES_NUM);

	auto&         queue    = g_render_ctx->GetGraphicCtx()->queues[m_queue];
	auto*         trail    = VulkanSubmitFaultTraceTrail();
	SubmitSignals signals;
	const auto  sequence = m_has_submission ? m_submission.sequence : 0u;
	VulkanSubmitAttempt attempt {};
	VulkanSubmitAttempt observed {};
	if (trail != nullptr)
	{
		attempt = MakeSubmitAttempt(VulkanSubmitKind::SemaphoreCommandBuffer, true);
	}

	const VkResult result = VulkanCallAndPublishOnSuccess(
	    [&]() -> VkResult
	    {
		    EXIT_IF(queue.mutex == nullptr);
		    Core::LockGuard queue_lock(*queue.mutex);
		    AttachSubmitSignals(&queue, signal_semaphore, m_has_submission, &signals, &submit_info, &m_timeline_value);
		    AttachSubmitWaits(m_device_wait_semaphores, m_device_wait_values, &signals, &submit_info);
		    MarkRecentDrawsSubmitCalled();
		    return VulkanTraceSubmitAttempt(trail, attempt, [&] { return vkQueueSubmit(queue.vk_queue, 1, &submit_info, fence); },
		                                    &observed);
	    },
	    [&]
	    {
		    DebugStatsRecordSubmit();
		    m_execute = true;
	    });
	MarkRecentDrawsSubmitReturned(result);
	if (result != VK_SUCCESS)
	{
		VulkanSubmitFaultReport("queue_submit_semaphore", result, trail != nullptr ? &observed : nullptr);
		EXIT("vkQueueSubmit failed: result=%d queue=%d slot=%" PRIu32 " sequence=%" PRIu64 "\n", static_cast<int>(result),
		     m_queue, m_index, sequence);
	}
}

void CommandBuffer::WaitForFence()
{
	WaitForFence(true, false);
}

void CommandBuffer::WaitForFenceWithoutLabelCallbacks()
{
	WaitForFence(false, false);
}

void CommandBuffer::WaitForFenceAndReset()
{
	WaitForFence(true, true);
}

void CommandBuffer::WaitForFenceAndResetWithoutLabelCallbacks()
{
	WaitForFence(false, true);
}

bool CommandBuffer::TryCompleteFenceAndResetWithoutLabelCallbacks()
{
	EXIT_IF(IsInvalid());
	if (!m_execute)
	{
		return true;
	}

	auto* device = g_render_ctx->GetGraphicCtx()->device;
	const auto status = VulkanCallAndPublishOnSuccess(
	    [&] { return vkGetFenceStatus(device, m_pool->fences[m_index]); },
	    [&]
	    {
		    DebugStatsRecordSubmissionComplete();
		    MarkRecentDrawsFenceCompleted();
		    g_render_ctx->GetVertexClipProbeRenderer()->Complete(this);
		    GraphicsRenderCheckDispatchIndirectLimits();
		    GraphicsRenderCheckGeometryIndirectRefusals();
		    const auto fence_reset_result = vkResetFences(device, 1, &m_pool->fences[m_index]);
		    if (fence_reset_result != VK_SUCCESS)
		    {
			    ReportSubmitFault("fence_status_reset", fence_reset_result);
			    EXIT("vkResetFences failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(fence_reset_result), m_queue,
			         m_index);
		    }
		    MarkCommandBufferResetting();
		    const auto command_reset_result = ResetCommandBuffers();
		    if (command_reset_result != VK_SUCCESS)
		    {
			    ReportSubmitFault("fence_status_command_reset", command_reset_result);
			    EXIT("vkResetCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(command_reset_result),
			         m_queue, m_index);
		    }
		    ReleasePipelineLeases();
		    m_execute = false;
	    });
	if (status == VK_NOT_READY)
	{
		return false;
	}
	if (status != VK_SUCCESS)
	{
		ReportSubmitFault("fence_status", status);
		EXIT("vkGetFenceStatus failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(status), m_queue, m_index);
	}
	return true;
}


void CommandBuffer::WaitForFence(bool drain_label_callbacks, bool reset_command_buffer)
{
	EXIT_IF(IsInvalid());

	if (m_execute)
	{
		auto* device = g_render_ctx->GetGraphicCtx()->device;

		const ::Kyty::Emulator::Ports::ScopedProgress progress(::Kyty::Emulator::Ports::ProgressLane::FenceWait);
		const auto wait_start  = DebugStatsClock::now();
		const auto wait_result = VulkanCallAndPublishOnSuccess(
		    [&]
		    { return vkWaitForFences(device, 1, &m_pool->fences[m_index], VK_TRUE, 10000000000ULL); },
		    [&]
		    {
			    DebugStatsRecordSubmissionComplete();
			    MarkRecentDrawsFenceCompleted();
			    g_render_ctx->GetVertexClipProbeRenderer()->Complete(this);
			    GraphicsRenderCheckDispatchIndirectLimits();
			    GraphicsRenderCheckGeometryIndirectRefusals();
			    if (drain_label_callbacks)
			    {
				    LabelDrainCompleted();
			    }
			    const auto fence_reset_result = vkResetFences(device, 1, &m_pool->fences[m_index]);
			    if (fence_reset_result != VK_SUCCESS)
			    {
				    ReportSubmitFault("fence_wait_reset", fence_reset_result);
				    EXIT("vkResetFences failed: result=%d queue=%d slot=%" PRIu32 "\n", static_cast<int>(fence_reset_result),
				         m_queue, m_index);
			    }
			    if (reset_command_buffer)
			    {
				    MarkCommandBufferResetting();
				    const auto command_reset_result = ResetCommandBuffers();
				    if (command_reset_result != VK_SUCCESS)
				    {
					    ReportSubmitFault("fence_wait_command_reset", command_reset_result);
					    EXIT("vkResetCommandBuffer failed: result=%d queue=%d slot=%" PRIu32 "\n",
					         static_cast<int>(command_reset_result), m_queue, m_index);
				    }
				    ReleasePipelineLeases();
			    }
			    m_execute = false;
		    });
		const auto wait_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DebugStatsClock::now() - wait_start).count();
		DebugStatsRecordFenceWait(static_cast<uint64_t>(wait_ns));
		if (wait_result != VK_SUCCESS)
		{
			const uint64_t sequence = m_has_submission ? m_submission.sequence : 0u;
			ReportSubmitFault("fence_wait", wait_result);
			EXIT("vkWaitForFences failed: result=%d queue=%d slot=%" PRIu32 " sequence=%" PRIu64 " after=%" PRId64 "ns\n",
			     static_cast<int>(wait_result), m_queue, m_index, sequence, static_cast<int64_t>(wait_ns));
		}
	}
}

// A new instance on the same framebuffer would start from exactly the state the
// open one holds when no attachment is cleared, discarded or transitioned.
static bool RenderPassContinuesAttachments(const VulkanFramebuffer& framebuffer, const RenderColorInfo& color,
                                           const RenderDepthInfo& depth, bool with_color, bool with_depth)
{
	if (with_depth && (depth.depth_clear_enable || depth.stencil_clear_enable ||
	                   framebuffer.depth_load_op != VK_ATTACHMENT_LOAD_OP_LOAD ||
	                   depth.vulkan_buffer->layout != framebuffer.depth_initial_layout))
	{
		return false;
	}
	const uint32_t color_count = with_color ? std::min(color.targets_num, VulkanFramebuffer::TARGETS_MAX) : 0u;
	for (uint32_t slot = 0; slot < color_count; slot++)
	{
		const auto* image = color.attachment[slot].vulkan_buffer;
		if (image != nullptr &&
		    (framebuffer.color_load_op[slot] != VK_ATTACHMENT_LOAD_OP_LOAD || image->layout != framebuffer.color_initial_layout[slot]))
		{
			return false;
		}
	}
	return true;
}

void CommandBuffer::BeginRenderPass(VulkanFramebuffer* framebuffer, RenderColorInfo* color, RenderDepthInfo* depth,
                                    const VulkanSampleLocationState* sample_locations)
{
	EXIT_IF(IsInvalid());
	EXIT_IF(framebuffer == nullptr);
	if (m_geometry_segment.passes != nullptr)
	{
		for (const auto& target: color->attachment)
		{
			NoteSegmentAttachment(target.vulkan_buffer);
			NoteSegmentAttachment(target.existing_video_image);
		}
		NoteSegmentAttachment(depth->vulkan_buffer);
	}

	bool       with_depth     = (depth->format != VK_FORMAT_UNDEFINED && depth->vulkan_buffer != nullptr);
	const bool with_color     = (RenderColorHasActiveTarget(*color) && RenderColorFirstActiveImage(*color) != nullptr);
	const bool custom_samples = sample_locations != nullptr && VulkanSampleLocationsEnabled(*sample_locations);
	if (m_open_render_pass.has_value() && m_open_render_pass->continuable && !custom_samples &&
	    m_open_render_pass->render_pass == framebuffer->render_pass && m_open_render_pass->framebuffer == framebuffer->framebuffer &&
	    RenderPassContinuesAttachments(*framebuffer, *color, *depth, with_color, with_depth))
	{
		DebugStatsRecordRenderPassContinuation();
		// The encoded commands belong inside the continued pass; nothing is recorded here directly.
		HandOffDeferredState();
		return;
	}
	// Commands encoded before the call belong before the pass.
	FlushDeferredState();
	if (Config::GetPresentationFilter() == Config::PresentationFilter::Fsr3)
	{
		PresentationFsr3NoteRenderPass(*color, *depth);
	}
	CloseRenderPass();
	m_dirty_barrier_producers |= BarrierProducerGraphics;

	auto* buffer = m_main;

	if (!with_depth && !with_color) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !with_depth && !with_color condition ignored (continuing)\n"); }

	auto* depth_image = (with_depth ? depth->vulkan_buffer : nullptr);
	// Custom sample locations apply only when the draw actually carries them.
	// A multisampled depth image reused by a 1x draw (or a copy whose guest
	// state did not program AA) has no location state; render it with the
	// driver default positions instead of rejecting the pass.
	const bool custom_depth_locations =
	    (sample_locations != nullptr && VulkanSampleLocationsEnabled(*sample_locations) && depth_image != nullptr &&
	     depth_image->sample_locations_compatible && depth_image->samples != VK_SAMPLE_COUNT_1_BIT);
	if (custom_depth_locations)
	{
		if (sample_locations == nullptr || !VulkanSampleLocationsEnabled(*sample_locations)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sample_locations == nullptr || !VulkanSampleLocationsEnabled(*sample_locations) condition ignored (continuing)\n"); }
		if (sample_locations->sample_count != depth_image->samples) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: sample_locations->sample_count != depth_image->samples condition ignored (continuing)\n"); }
	} else if (sample_locations != nullptr && VulkanSampleLocationsEnabled(*sample_locations) && with_depth)
	{
		// MSAA draw against a depth image that was not created
		// SAMPLE_LOCATIONS_COMPATIBLE: drop the custom locations for this pass
		// (default sample positions) instead of rejecting the draw. Possible
		// edge artifacts on the depth test; visual output is preserved.
	}

	const uint32_t color_count = (with_color ? color->targets_num : (with_depth ? 1u : 0u));
	VkClearValue   clears[RenderColorInfo::TARGETS_MAX + 1] {};
	uint32_t       clear_attachment = 0;
	for (uint32_t slot = 0; slot < color_count; slot++)
	{
		if (with_color && !RenderColorSlotActive(*color, slot))
		{
			continue;
		}
		if (with_color)
		{
			// Clear values belong to VkRenderPassBeginInfo, not the render-pass or
			// framebuffer identity. Keeping them in the cache key creates a fresh
			// render pass/pipeline for every animated clear color and stalls loading
			// on Metal pipeline compilation.
			const auto& attachment = color->attachment[slot];
			// The clear value must be decoded with the same format the render
			// pass/framebuffer bind the attachment as — attachment_format — not
			// the backing image format. They differ for compatible-view binds
			// (UNORM image viewed as sRGB, R32 display buffers).
			const auto clear = ResolveColorAttachmentLoadOps(attachment.vulkan_buffer->layout, attachment.cmask_fast_clear_enable,
			                                                  attachment.clear_word0, attachment.clear_word1, attachment.attachment_format);
			clears[clear_attachment].color = {{clear.clear_r, clear.clear_g, clear.clear_b, clear.clear_a}};
		} else
		{
			clears[clear_attachment].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
		}
		clear_attachment++;
	}
	if (with_depth)
	{
		if (framebuffer->depth_attachment_index >= framebuffer->attachment_count) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: framebuffer->depth_attachment_index >= framebuffer->attachment_count condition ignored (continuing)\n"); }
		clears[framebuffer->depth_attachment_index].depthStencil = {depth->depth_clear_value, depth->stencil_clear_value};
	}

	const VkExtent2D extent = framebuffer->extent;
	if (extent.width == 0 || extent.height == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: extent.width == 0 || extent.height == 0 condition ignored (continuing)\n"); }

	VkRenderPassBeginInfo render_pass_info {};
	render_pass_info.sType             = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	render_pass_info.pNext             = nullptr;
	render_pass_info.renderPass        = framebuffer->render_pass;
	render_pass_info.framebuffer       = framebuffer->framebuffer;
	render_pass_info.renderArea.offset = {0, 0};
	render_pass_info.renderArea.extent = extent;
	render_pass_info.clearValueCount   = framebuffer->attachment_count;
	render_pass_info.pClearValues      = clears;

	// Draw-side lifetime events cannot observe a clear-only render pass. Record
	// the contract before barriers mutate the emulator-side image layout.
	TraceRenderTargetLifetimePassBegin(m_guest_submit, *color, *framebuffer);

	VkSampleLocationEXT current_sample_location_values[kVulkanSampleLocationMaxCount] = {};
	VkSampleLocationEXT previous_sample_location_values[kVulkanSampleLocationMaxCount] = {};
	VkSampleLocationsInfoEXT current_sample_location_info {};
	VkSampleLocationsInfoEXT previous_sample_location_info {};
	VkAttachmentSampleLocationsEXT attachment_initial_sample_locations {};
	VkSubpassSampleLocationsEXT post_subpass_sample_locations {};
	VkRenderPassSampleLocationsBeginInfoEXT render_pass_sample_locations {};
	if (custom_depth_locations)
	{
		if (!VulkanSampleLocationsPopulateInfo(*sample_locations, current_sample_location_values,
		                                                       &current_sample_location_info)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !VulkanSampleLocationsPopulateInfo(*sample_locations, current_sample_location_va condition ignored (continuing)\n"); }
		post_subpass_sample_locations.subpassIndex         = 0;
		post_subpass_sample_locations.sampleLocationsInfo  = current_sample_location_info;
		render_pass_sample_locations.sType                 = VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT;
		render_pass_sample_locations.postSubpassSampleLocationsCount = 1;
		render_pass_sample_locations.pPostSubpassSampleLocations     = &post_subpass_sample_locations;

		if (depth_image->layout != VK_IMAGE_LAYOUT_UNDEFINED)
		{
			if (!VulkanSampleLocationsEnabled(depth_image->last_sample_locations)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !VulkanSampleLocationsEnabled(depth_image->last_sample_locations) condition ignored (continuing)\n"); }
			if (!VulkanSampleLocationsPopulateInfo(depth_image->last_sample_locations,
			                                                       previous_sample_location_values, &previous_sample_location_info)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !VulkanSampleLocationsPopulateInfo(depth_image->last_sample_locations, condition ignored (continuing)\n"); }
			attachment_initial_sample_locations.attachmentIndex       = framebuffer->depth_attachment_index;
			attachment_initial_sample_locations.sampleLocationsInfo   = previous_sample_location_info;
			render_pass_sample_locations.attachmentInitialSampleLocationsCount = 1;
			render_pass_sample_locations.pAttachmentInitialSampleLocations     = &attachment_initial_sample_locations;
		}
		render_pass_info.pNext = &render_pass_sample_locations;
	}

	for (uint32_t slot = 0; slot < color_count; slot++)
	{
		if (!with_color || color->attachment[slot].vulkan_buffer == nullptr ||
		    color->attachment[slot].vulkan_buffer->layout == framebuffer->color_initial_layout[slot])
		{
			continue;
		}
		auto* image = color->attachment[slot].vulkan_buffer;
		const auto source = ResolveImageTransitionSource(image->layout);
		VkImageMemoryBarrier image_memory_barrier {};
		image_memory_barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		image_memory_barrier.pNext                           = nullptr;
		image_memory_barrier.srcAccessMask                   = source.access;
		image_memory_barrier.dstAccessMask                   = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		image_memory_barrier.oldLayout                       = image->layout;
		image_memory_barrier.newLayout                       = framebuffer->color_initial_layout[slot];
		image_memory_barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.image                           = image->image;
		image_memory_barrier.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
		image_memory_barrier.subresourceRange.baseMipLevel   = 0;
		image_memory_barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
		image_memory_barrier.subresourceRange.baseArrayLayer = 0;
		image_memory_barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

		vkCmdPipelineBarrier(buffer, source.stages, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0,
		                     nullptr, 1, &image_memory_barrier);

		image->layout = image_memory_barrier.newLayout;
	}

	const auto depth_stencil_layout = framebuffer->depth_stencil_layout;
	if (with_depth && depth_stencil_layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
	                     depth_stencil_layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL &&
	                     depth_stencil_layout != VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: with_depth && depth_stencil_layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_O condition ignored (continuing)\n"); }
	// Transition to the render-pass initial layout, not the subpass layout.
	// First-use CLEAR keeps UNDEFINED so vkCmdBeginRenderPass can discard+clear;
	// a pre-pass UNDEFINED→ATTACHMENT would define nothing and then LOAD garbage.
	if (with_depth && framebuffer->depth_initial_layout != VK_IMAGE_LAYOUT_UNDEFINED &&
	    depth->vulkan_buffer->layout != framebuffer->depth_initial_layout)
	{
		VkImageMemoryBarrier image_memory_barrier {};
		image_memory_barrier.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		image_memory_barrier.pNext =
		    (custom_depth_locations && depth_image->layout != VK_IMAGE_LAYOUT_UNDEFINED ? &previous_sample_location_info : nullptr);
		image_memory_barrier.srcAccessMask                   = VK_ACCESS_MEMORY_READ_BIT;
		image_memory_barrier.dstAccessMask =
		    (depth_stencil_layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
		         ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT
		         : (depth_stencil_layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
		                ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		                      VK_ACCESS_SHADER_READ_BIT
		                : VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));
		image_memory_barrier.oldLayout                       = depth->vulkan_buffer->layout;
		image_memory_barrier.newLayout                       = framebuffer->depth_initial_layout;
		image_memory_barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
		image_memory_barrier.image                           = depth->vulkan_buffer->image;
		image_memory_barrier.subresourceRange.aspectMask     = DepthFormatAspectMask(depth->vulkan_buffer->format);
		image_memory_barrier.subresourceRange.baseMipLevel   = 0;
		image_memory_barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
		image_memory_barrier.subresourceRange.baseArrayLayer = 0;
		image_memory_barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;

		vkCmdPipelineBarrier(buffer, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		                     VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
		                     &image_memory_barrier);

		depth->vulkan_buffer->layout = image_memory_barrier.newLayout;
	}

	vkCmdBeginRenderPass(buffer, &render_pass_info, VK_SUBPASS_CONTENTS_INLINE);
	DebugStatsRecordRenderPassBegin();
	m_open_render_pass = OpenRenderPass {framebuffer->render_pass, framebuffer->framebuffer, !custom_samples};
	for (uint32_t slot = 0; slot < color_count; slot++)
	{
		if (!with_color || color->attachment[slot].vulkan_buffer == nullptr ||
		    color->attachment[slot].vulkan_buffer->type != VulkanImageType::RenderTexture)
		{
			continue;
		}
		auto* image = static_cast<RenderTextureVulkanImage*>(color->attachment[slot].vulkan_buffer);
		if (framebuffer->color_load_op[slot] == VK_ATTACHMENT_LOAD_OP_CLEAR &&
		    extent.width == image->extent.width && extent.height == image->extent.height && image->mip_levels == 1u &&
		    color->attachment[slot].base_array_layer == 0u && color->attachment[slot].layer_count == 1u)
		{
			image->fully_defined_from_clear = true;
		} else if (framebuffer->color_load_op[slot] == VK_ATTACHMENT_LOAD_OP_DONT_CARE)
		{
			image->fully_defined_from_clear = false;
		}
	}

	// The render pass final layout is COLOR_ATTACHMENT_OPTIMAL. Keep the
	// emulator-side tracker in sync so a later sampled use emits the required
	// attachment-to-shader-read barrier instead of treating the image as new.
	for (uint32_t slot = 0; slot < color_count; slot++)
	{
		if (with_color && color->attachment[slot].vulkan_buffer != nullptr)
		{
			color->attachment[slot].vulkan_buffer->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
	}
	if (with_depth)
	{
		depth->vulkan_buffer->layout = framebuffer->depth_final_layout;
		if (custom_depth_locations)
		{
			depth_image->last_sample_locations = *sample_locations;
		}
	}
}

void CommandBuffer::CloseRenderPass()
{
	EXIT_IF(IsInvalid());
	if (!m_open_render_pass.has_value())
	{
		return;
	}
	m_open_render_pass.reset();
	FlushDeferredState();

	auto* buffer = m_main;
	vkCmdEndRenderPass(buffer);

	// Without this dependency hosts can hang when a later draw samples a color
	// target written earlier in the same command buffer.
	VkMemoryBarrier memory_barrier {};
	memory_barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	memory_barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	memory_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
	                               VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
	vkCmdPipelineBarrier(buffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
	                     VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
	                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
	                     0, 1, &memory_barrier, 0, nullptr, 0, nullptr);

	for (const auto& store: m_layered_depth_stores)
	{
		GraphicsRenderStoreLayeredDepth(buffer, store.array, store.slices);
	}
	m_layered_depth_stores.clear();
}

VkCommandBuffer CommandBuffer::RecordOutsideRenderPass()
{
	auto* buffer = RecordOutsideRenderPassSync();
	m_dirty_barrier_producers |= BarrierProducerCompute | BarrierProducerTransfer;
	return buffer;
}

VkCommandBuffer CommandBuffer::RecordOutsideRenderPassSync()
{
	EXIT_IF(IsInvalid());
	FlushDeferredState();
	CloseRenderPass();
	m_geometry_hazards++;
	return m_main;
}

void CommandBuffer::MarkBarrierProducers(uint8_t producers) const
{
	m_dirty_barrier_producers |= producers;
}

VkCommandBuffer CommandBuffer::RecordState()
{
	FlushDeferredState();
	return StateTarget();
}

VkCommandBuffer CommandBuffer::StateTarget()
{
	EXIT_IF(IsInvalid());
	if (m_geometry_pass.pending)
	{
		auto* segment = PlaceGeometryPass();
		if (segment != nullptr)
		{
			m_dirty_barrier_producers |= BarrierProducerGraphics | BarrierProducerCompute;
			return segment;
		}
	}
	return m_main;
}

VkCommandBuffer CommandBuffer::RecordInsideRenderPass() const
{
	EXIT_IF(IsInvalid());
	EXIT_IF(!m_open_render_pass.has_value());
	m_dirty_barrier_producers |= BarrierProducerGraphics;
	FlushDeferredState();
	return m_main;
}

DeferredStateCommands* CommandBuffer::DeferredState(VkCommandBuffer target)
{
	EXIT_IF(IsInvalid() || target == VK_NULL_HANDLE);
	if (target != m_deferred_target)
	{
		FlushDeferredState();
		m_deferred_target = target;
	}
	return &m_deferred;
}

void CommandBuffer::HandOffDeferredState()
{
	if (m_deferred.Empty())
	{
		return;
	}
	if (m_pool->replay == nullptr)
	{
		Core::LockGuard lock(m_pool->mutex);
		if (m_pool->replay == nullptr)
		{
			m_pool->replay = new DeferredReplayWorker;
		}
	}
	m_pool->replay->HandOff(m_deferred_target, &m_deferred);
}

DeferredStateCommands* CommandBuffer::DeferredDraw()
{
	EXIT_IF(IsInvalid());
	EXIT_IF(!m_open_render_pass.has_value());
	return DeferredState(m_main);
}

void CommandBuffer::FlushDeferredState() const
{
	if (m_pool->replay != nullptr)
	{
		m_pool->replay->Drain();
	}
	if (!m_deferred.Empty())
	{
		m_deferred.Replay(m_deferred_target);
	}
}

void CommandBuffer::MemoryBarrier(uint8_t producers)
{
	EXIT_IF(IsInvalid());
	const uint8_t supported =
	    SupportsGraphics() ? BarrierProducerAll : static_cast<uint8_t>(BarrierProducerCompute | BarrierProducerTransfer);
	const uint8_t dirty = m_dirty_barrier_producers & producers & supported;
	if (dirty == BarrierProducerNone)
	{
		return;
	}

	VkPipelineStageFlags src_stage  = 0;
	VkAccessFlags        src_access = 0;
	if ((dirty & BarrierProducerGraphics) != 0u)
	{
		src_stage |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
		src_access |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	}
	if ((dirty & BarrierProducerCompute) != 0u)
	{
		src_stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
		src_access |= VK_ACCESS_SHADER_WRITE_BIT;
	}
	if ((dirty & BarrierProducerTransfer) != 0u)
	{
		src_stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
		src_access |= VK_ACCESS_TRANSFER_WRITE_BIT;
	}

	VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
	VkAccessFlags        dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT |
	                                  VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	if (SupportsGraphics())
	{
		dst_stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
		dst_access |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	}

	VkMemoryBarrier mem_barrier {};
	mem_barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	mem_barrier.pNext         = nullptr;
	mem_barrier.srcAccessMask = src_access;
	mem_barrier.dstAccessMask = dst_access;
	auto*          vk_buffer  = RecordOutsideRenderPassSync();
	vkCmdPipelineBarrier(vk_buffer, src_stage, dst_stage, 0, 1, &mem_barrier, 0, nullptr, 0, nullptr);

	m_dirty_barrier_producers &= static_cast<uint8_t>(~dirty);
	if ((m_dirty_barrier_producers & supported) == 0u)
	{
		m_full_barrier_recorded = true;
	}
}

void CommandBuffer::FullMemoryBarrier()
{
	MemoryBarrier(BarrierProducerAll);
}

bool CommandBuffer::OrderEarlierDeviceWrite(uint64_t device_write_time, VkCommandBuffer target)
{
	EXIT_IF(IsInvalid());
	if (target != m_main || device_write_time >= m_recording_begin_time)
	{
		return false;
	}
	if (!m_full_barrier_recorded)
	{
		FullMemoryBarrier();
	}
	return target == m_main;
}


namespace {

enum class DeferredOp : uint8_t
{
	BindPipeline,
	BindIndexBuffer,
	BindVertexBuffers,
	BindDescriptorSet,
	PushConstants,
	SetLineWidth,
	SetStencilCompareMask,
	SetStencilWriteMask,
	SetStencilReference,
	SetColorWriteEnable,
	SetViewport,
	SetScissor,
	SetBlendConstants,
	SetDepthBias,
	DrawIndexed,
	WriteTimestamp,
};

struct DeferredPipeline
{
	VkPipelineBindPoint bind_point;
	VkPipeline          pipeline;
};
struct DeferredIndexBuffer
{
	VkBuffer     buffer;
	VkDeviceSize offset;
	VkIndexType  type;
};
struct DeferredVertexBuffers
{
	uint32_t first;
	uint32_t count;
};
struct DeferredDescriptorSet
{
	VkPipelineBindPoint bind_point;
	VkPipelineLayout    layout;
	uint32_t            slot;
	VkDescriptorSet     set;
};
struct DeferredPushConstants
{
	VkPipelineLayout   layout;
	VkShaderStageFlags stages;
	uint32_t           offset;
	uint32_t           size;
};
struct DeferredStencilValue
{
	VkStencilFaceFlags faces;
	uint32_t           value;
};
struct DeferredColorWrite
{
	PFN_vkCmdSetColorWriteEnableEXT func;
	VkBool32                        enable;
};
struct DeferredBlendConstants
{
	float constants[4];
};
struct DeferredTimestamp
{
	VkPipelineStageFlagBits stage;
	VkQueryPool             pool;
	uint32_t                query;
};
struct DeferredDepthBias
{
	float constant_factor;
	float clamp;
	float slope_factor;
};
struct DeferredDrawIndexed
{
	uint32_t index_count;
	uint32_t instance_count;
	uint32_t first_index;
	int32_t  vertex_offset;
	uint32_t first_instance;
};

template <typename T>
T TakeDeferred(const uint8_t* bytes, size_t* position)
{
	T value;
	std::memcpy(&value, bytes + *position, sizeof(T));
	*position += sizeof(T);
	return value;
}

} // namespace

template <typename T>
void DeferredStateCommands::Append(uint8_t op, const T& args)
{
	const size_t position = m_bytes.size();
	m_bytes.resize(position + 1u + sizeof(T));
	m_bytes[position] = op;
	std::memcpy(m_bytes.data() + position + 1u, &args, sizeof(T));
}

void DeferredStateCommands::AppendBytes(const void* data, size_t size)
{
	const size_t position = m_bytes.size();
	m_bytes.resize(position + size);
	std::memcpy(m_bytes.data() + position, data, size);
}

void DeferredStateCommands::BindPipeline(VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
	Append(static_cast<uint8_t>(DeferredOp::BindPipeline), DeferredPipeline {bind_point, pipeline});
}

void DeferredStateCommands::BindIndexBuffer(VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
	Append(static_cast<uint8_t>(DeferredOp::BindIndexBuffer), DeferredIndexBuffer {buffer, offset, type});
}

void DeferredStateCommands::BindVertexBuffers(uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
{
	EXIT_IF(count == 0 || count > VERTEX_BUFFERS_MAX || buffers == nullptr || offsets == nullptr);
	Append(static_cast<uint8_t>(DeferredOp::BindVertexBuffers), DeferredVertexBuffers {first, count});
	AppendBytes(buffers, sizeof(VkBuffer) * count);
	AppendBytes(offsets, sizeof(VkDeviceSize) * count);
}

void DeferredStateCommands::BindDescriptorSet(VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t slot, VkDescriptorSet set)
{
	Append(static_cast<uint8_t>(DeferredOp::BindDescriptorSet), DeferredDescriptorSet {bind_point, layout, slot, set});
}

void DeferredStateCommands::PushConstants(VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                                          const void* values)
{
	EXIT_IF(size > PUSH_CONSTANT_BYTES_MAX || (size > 0 && values == nullptr));
	Append(static_cast<uint8_t>(DeferredOp::PushConstants), DeferredPushConstants {layout, stages, offset, size});
	AppendBytes(values, size);
}

void DeferredStateCommands::SetLineWidth(float width)
{
	Append(static_cast<uint8_t>(DeferredOp::SetLineWidth), width);
}

void DeferredStateCommands::SetStencilCompareMask(VkStencilFaceFlags faces, uint32_t mask)
{
	Append(static_cast<uint8_t>(DeferredOp::SetStencilCompareMask), DeferredStencilValue {faces, mask});
}

void DeferredStateCommands::SetStencilWriteMask(VkStencilFaceFlags faces, uint32_t mask)
{
	Append(static_cast<uint8_t>(DeferredOp::SetStencilWriteMask), DeferredStencilValue {faces, mask});
}

void DeferredStateCommands::SetStencilReference(VkStencilFaceFlags faces, uint32_t reference)
{
	Append(static_cast<uint8_t>(DeferredOp::SetStencilReference), DeferredStencilValue {faces, reference});
}

void DeferredStateCommands::SetColorWriteEnable(PFN_vkCmdSetColorWriteEnableEXT func, VkBool32 enable)
{
	EXIT_IF(func == nullptr);
	Append(static_cast<uint8_t>(DeferredOp::SetColorWriteEnable), DeferredColorWrite {func, enable});
}

void DeferredStateCommands::SetViewport(const VkViewport& viewport)
{
	Append(static_cast<uint8_t>(DeferredOp::SetViewport), viewport);
}

void DeferredStateCommands::SetScissor(const VkRect2D& scissor)
{
	Append(static_cast<uint8_t>(DeferredOp::SetScissor), scissor);
}

void DeferredStateCommands::SetBlendConstants(const float constants[4])
{
	DeferredBlendConstants args {};
	std::memcpy(args.constants, constants, sizeof(args.constants));
	Append(static_cast<uint8_t>(DeferredOp::SetBlendConstants), args);
}

void DeferredStateCommands::SetDepthBias(float constant_factor, float clamp, float slope_factor)
{
	Append(static_cast<uint8_t>(DeferredOp::SetDepthBias), DeferredDepthBias {constant_factor, clamp, slope_factor});
}

void DeferredStateCommands::DrawIndexed(uint32_t index_count, uint32_t instance_count, uint32_t first_index, int32_t vertex_offset,
                                        uint32_t first_instance)
{
	Append(static_cast<uint8_t>(DeferredOp::DrawIndexed),
	       DeferredDrawIndexed {index_count, instance_count, first_index, vertex_offset, first_instance});
}

void DeferredStateCommands::WriteTimestamp(VkPipelineStageFlagBits stage, VkQueryPool pool, uint32_t query)
{
	Append(static_cast<uint8_t>(DeferredOp::WriteTimestamp), DeferredTimestamp {stage, pool, query});
}

void DeferredStateCommands::Take(DeferredStateCommands* other)
{
	EXIT_IF(other == nullptr || other == this);
	if (m_bytes.empty())
	{
		m_bytes.swap(other->m_bytes);
	} else
	{
		m_bytes.insert(m_bytes.end(), other->m_bytes.begin(), other->m_bytes.end());
	}
	other->m_bytes.clear();
}

void DeferredStateCommands::Replay(VkCommandBuffer vk_buffer)
{
	EXIT_IF(vk_buffer == VK_NULL_HANDLE);
	const uint8_t* bytes    = m_bytes.data();
	size_t         position = 0;
	while (position < m_bytes.size())
	{
		const auto op = static_cast<DeferredOp>(bytes[position++]);
		switch (op)
		{
			case DeferredOp::BindPipeline:
			{
				const auto a = TakeDeferred<DeferredPipeline>(bytes, &position);
				vkCmdBindPipeline(vk_buffer, a.bind_point, a.pipeline);
				break;
			}
			case DeferredOp::BindIndexBuffer:
			{
				const auto a = TakeDeferred<DeferredIndexBuffer>(bytes, &position);
				vkCmdBindIndexBuffer(vk_buffer, a.buffer, a.offset, a.type);
				break;
			}
			case DeferredOp::BindVertexBuffers:
			{
				const auto a = TakeDeferred<DeferredVertexBuffers>(bytes, &position);
				std::array<VkBuffer, VERTEX_BUFFERS_MAX>     buffers {};
				std::array<VkDeviceSize, VERTEX_BUFFERS_MAX> offsets {};
				std::memcpy(buffers.data(), bytes + position, sizeof(VkBuffer) * a.count);
				position += sizeof(VkBuffer) * a.count;
				std::memcpy(offsets.data(), bytes + position, sizeof(VkDeviceSize) * a.count);
				position += sizeof(VkDeviceSize) * a.count;
				vkCmdBindVertexBuffers(vk_buffer, a.first, a.count, buffers.data(), offsets.data());
				break;
			}
			case DeferredOp::BindDescriptorSet:
			{
				const auto a = TakeDeferred<DeferredDescriptorSet>(bytes, &position);
				vkCmdBindDescriptorSets(vk_buffer, a.bind_point, a.layout, a.slot, 1, &a.set, 0, nullptr);
				break;
			}
			case DeferredOp::PushConstants:
			{
				const auto a = TakeDeferred<DeferredPushConstants>(bytes, &position);
				vkCmdPushConstants(vk_buffer, a.layout, a.stages, a.offset, a.size, bytes + position);
				position += a.size;
				break;
			}
			case DeferredOp::SetLineWidth: vkCmdSetLineWidth(vk_buffer, TakeDeferred<float>(bytes, &position)); break;
			case DeferredOp::SetStencilCompareMask:
			{
				const auto a = TakeDeferred<DeferredStencilValue>(bytes, &position);
				vkCmdSetStencilCompareMask(vk_buffer, a.faces, a.value);
				break;
			}
			case DeferredOp::SetStencilWriteMask:
			{
				const auto a = TakeDeferred<DeferredStencilValue>(bytes, &position);
				vkCmdSetStencilWriteMask(vk_buffer, a.faces, a.value);
				break;
			}
			case DeferredOp::SetStencilReference:
			{
				const auto a = TakeDeferred<DeferredStencilValue>(bytes, &position);
				vkCmdSetStencilReference(vk_buffer, a.faces, a.value);
				break;
			}
			case DeferredOp::SetColorWriteEnable:
			{
				const auto a = TakeDeferred<DeferredColorWrite>(bytes, &position);
				a.func(vk_buffer, 1, &a.enable);
				break;
			}
			case DeferredOp::SetViewport:
			{
				const auto a = TakeDeferred<VkViewport>(bytes, &position);
				vkCmdSetViewport(vk_buffer, 0, 1, &a);
				break;
			}
			case DeferredOp::SetScissor:
			{
				const auto a = TakeDeferred<VkRect2D>(bytes, &position);
				vkCmdSetScissor(vk_buffer, 0, 1, &a);
				break;
			}
			case DeferredOp::SetBlendConstants:
			{
				const auto a = TakeDeferred<DeferredBlendConstants>(bytes, &position);
				vkCmdSetBlendConstants(vk_buffer, a.constants);
				break;
			}
			case DeferredOp::SetDepthBias:
			{
				const auto a = TakeDeferred<DeferredDepthBias>(bytes, &position);
				vkCmdSetDepthBias(vk_buffer, a.constant_factor, a.clamp, a.slope_factor);
				break;
			}
			case DeferredOp::DrawIndexed:
			{
				const auto a = TakeDeferred<DeferredDrawIndexed>(bytes, &position);
				vkCmdDrawIndexed(vk_buffer, a.index_count, a.instance_count, a.first_index, a.vertex_offset, a.first_instance);
				break;
			}
			case DeferredOp::WriteTimestamp:
			{
				const auto a = TakeDeferred<DeferredTimestamp>(bytes, &position);
				vkCmdWriteTimestamp(vk_buffer, a.stage, a.pool, a.query);
				break;
			}
			default: EXIT("unknown deferred state command %u\n", static_cast<unsigned>(op));
		}
	}
	m_bytes.clear();
}

DeferredReplayWorker::DeferredReplayWorker(): m_thread([this] { Run(); }) {}

DeferredReplayWorker::~DeferredReplayWorker()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stop = true;
	}
	m_wake.notify_one();
	m_thread.join();
}

void DeferredReplayWorker::HandOff(VkCommandBuffer target, DeferredStateCommands* commands)
{
	EXIT_IF(target == VK_NULL_HANDLE || commands == nullptr);
	bool wake = false;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		// One target at a time: a command buffer switch drains first.
		EXIT_IF(!m_pending.Empty() && m_pending_target != target);
		m_pending_target = target;
		m_pending.Take(commands);
		m_has_pending.store(true, std::memory_order_release);
		wake = m_sleeping;
	}
	if (wake)
	{
		m_wake.notify_one();
	}
}

void DeferredReplayWorker::Drain()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	if (m_pending.Empty() && !m_busy)
	{
		return;
	}
	if (m_sleeping)
	{
		m_wake.notify_one();
	}
	m_idle.wait(lock, [this] { return m_pending.Empty() && !m_busy; });
}

void DeferredReplayWorker::Run()
{
	// Draws arrive every few microseconds while a frame records: polling that long keeps a
	// hand-off from paying a wake-up, and the thread sleeps once the stream pauses.
	constexpr auto kPollWindow = std::chrono::microseconds(200);
	// Clock reads were most of the poll's own samples, and the command thread recorded draws
	// faster with fewer of them; the window only needs to end roughly on time.
	constexpr uint32_t kPausesPerClockRead = 16;
	for (;;)
	{
		const auto poll_start = std::chrono::steady_clock::now();
		for (uint32_t pauses = 1; !m_has_pending.load(std::memory_order_acquire); pauses++)
		{
			_mm_pause();
			if (pauses % kPausesPerClockRead == 0 && std::chrono::steady_clock::now() - poll_start >= kPollWindow)
			{
				break;
			}
		}
		VkCommandBuffer target = VK_NULL_HANDLE;
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			m_sleeping = true;
			m_wake.wait(lock, [this] { return m_stop || !m_pending.Empty(); });
			m_sleeping = false;
			if (m_pending.Empty())
			{
				return;
			}
			m_running.Take(&m_pending);
			target = m_pending_target;
			m_has_pending.store(false, std::memory_order_relaxed);
			m_busy = true;
		}
		m_running.Replay(target);
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_busy = false;
			if (m_pending.Empty())
			{
				m_idle.notify_all();
			}
		}
	}
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
