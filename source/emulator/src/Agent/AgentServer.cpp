#include "Emulator/Agent/AgentServer.h"

#include "Kyty/Core/MagicEnum.h"
#include "Kyty/Core/Singleton.h"
#include "Kyty/Core/Threads.h"

#include "Emulator/Agent/AgentLifecycle.h"
#include "Emulator/Agent/DebugSnapshot.h"
#include "Emulator/Agent/EventRing.h"
#include "Emulator/Agent/FrameScore.h"
#include "Emulator/Agent/Protocol.h"
#include "Kyty/Agent/Json.h"
#include "Emulator/Agent/StallWatch.h"
#include "Emulator/Controller.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/GraphicsRender.h"
#include "Emulator/Graphics/RenderResolutionCoordinator.h"
#include "Emulator/Graphics/Window.h"
#include "Emulator/Kernel/Memory.h"
#include "Emulator/Kernel/Pthread.h"
#include "Emulator/Loader/ModuleLoad.h"
#include "Emulator/Loader/RuntimeLinker.h"
#include "Emulator/Log.h"

#include "Kyty/Agent/LocalTransport.h"
#include "KytyBuildInfo.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Emulator::Agent {
using Kyty::Agent::JsonString;

namespace {

std::atomic<bool> g_active {false};
std::atomic<bool> g_stop {false};
Core::Thread*     g_thread = nullptr;
Kyty::Agent::LocalTransport::Listener g_listener {};
std::atomic<bool> g_client_busy {false};
std::mutex g_client_connection_mutex;
Kyty::Agent::LocalTransport::Connection* g_client_connection = nullptr;

void HandleScheduledPadPresent(uint64_t present)
{
	const auto scheduled_tap = Libs::Controller::AgentPadOnPresent(present);
	if (scheduled_tap.started != 0)
	{
		char message[96];
		std::snprintf(message, sizeof(message), "present=%llu targets=%u",
		              static_cast<unsigned long long>(scheduled_tap.started_target_present), scheduled_tap.started);
		EventRing::Instance().Push(EventKind::Input, "pad_tap_started", message);
	}
	if (scheduled_tap.cancelled != 0)
	{
		char message[96];
		std::snprintf(message, sizeof(message), "present=%llu targets=%u",
		              static_cast<unsigned long long>(scheduled_tap.cancelled_target_present), scheduled_tap.cancelled);
		EventRing::Instance().Push(EventKind::Input, "pad_tap_cancelled", message);
	}
}
uint64_t          g_start_ms = 0;
std::string       g_last_capture_path;

uint64_t SteadyMs()
{
	using clock = std::chrono::steady_clock;
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch()).count());
}

std::string HelpResult()
{
	char buf[3072];
	std::snprintf(buf, sizeof(buf),
	              "{\"protocol_version\":%u,\"diagnostic_input\":true,\"schema\":\"agent_tools\","
	              "\"tools\":["
	              "{\"tool\":\"help\"},{\"tool\":\"ping\"},{\"tool\":\"status\"},{\"tool\":\"diagnostics\"},"
	              "{\"tool\":\"perf_snapshot\",\"args\":{\"reset\":false}},"
	              "{\"tool\":\"sync_waits\"},{\"tool\":\"threads\"},"
	              "{\"tool\":\"events\",\"args\":{\"last\":50,\"after_seq\":0}},"
	              "{\"tool\":\"last_error\"},"
	              "{\"tool\":\"capture\",\"args\":{\"timeout_ms\":10000,\"score\":true}},"
	              "{\"tool\":\"score\"},"
	              "{\"tool\":\"trace_rt_lifetime_arm\"},"
	              "{\"tool\":\"pad_down\",\"args\":{\"button\":\"cross\"}},"
	              "{\"tool\":\"pad_up\",\"args\":{\"button\":\"cross\"}},"
	              "{\"tool\":\"pad_tap\",\"args\":{\"button\":\"cross\",\"press_samples\":1,\"at_present\":8000,\"repeat\":2,\"present_delta\":40}},"
	              "{\"tool\":\"pad_axis\",\"args\":{\"axis\":\"left_x\",\"value\":128}},"
	              "{\"tool\":\"pad_clear\"},"
	              "{\"tool\":\"wait_present\",\"args\":{\"min\":1,\"delta\":20,\"timeout_ms\":15000}},"
	              "{\"tool\":\"wait_frame\",\"args\":{\"min\":1,\"delta\":20,\"timeout_ms\":15000}},"
	              "{\"tool\":\"wait_phase\",\"args\":{\"want\":\"interactive\",\"min_fps\":5,\"stable_ms\":400,\"timeout_ms\":45000}},"
	              "{\"tool\":\"debug_snapshot\",\"args\":{\"events_last\":50,\"events_after_seq\":0}},"
	              "{\"tool\":\"wait_event\",\"args\":{\"kind\":\"error\",\"code\":\"device_lost\",\"after_seq\":0,\"timeout_ms\":5000}},"
	              "{\"tool\":\"watch\",\"args\":{\"window_ms\":10000,\"present_stall_ms\":5000,\"frame_stall_ms\":5000,\"min_fps\":2.0,"
	              "\"capture\":true}}"
	              "],"
	              "\"capabilities\":{\"transport\":\"local_only\",\"bounded_responses\":true,\"debug_snapshot\":true,"
	              "\"event_sequence_filter\":true,\"event_code_filter\":true,\"controller_input\":true,"
	              "\"scheduled_present_taps\":true,\"configurable_tap_press_samples\":true,\"explicit_rt_lifetime_arm\":true,"
	              "\"live_execution_control\":false,\"guest_memory_access\":false,\"host_path_access\":false,"
	              "\"host_command_execution\":false}"
	              "}",
	              Kyty::Agent::kProtocolVersion);
	return std::string(buf);
}

std::string StatusResult()
{
	Libs::Graphics::WindowPresentStats stats {};
	Libs::Graphics::WindowGetPresentStats(&stats);

	uint32_t buttons = 0;
	uint8_t  axes[static_cast<int>(Libs::Controller::Axis::AxisMax)] {};
	Libs::Controller::AgentPadGetState(&buttons, axes);
	Libs::Controller::AgentPadReadStats read_stats {};
	Libs::Controller::AgentPadGetReadStats(&read_stats);
	Libs::Controller::AgentPadScheduledTapStats scheduled_taps {};
	Libs::Controller::AgentPadGetScheduledTapStats(&scheduled_taps);

	const PhaseHint phase      = ClassifyPhaseHint(stats.graphic_ready, stats.present, stats.fps, stats.ms_since_present, PhaseHintArgs {});
	const char*     phase_name = PhaseHintName(phase);

	// Current-state frontier (not history): last error + phase → coarse label.
	EventRecord last_err {};
	const bool  have_err = EventRing::Instance().LastError(&last_err);
	const char* frontier =
	    Lifecycle::ClassifyFrontier(phase_name, have_err, have_err ? last_err.code : "", stats.graphic_ready, stats.present);
	const EventRingStats ring = EventRing::Instance().GetStats();
	// Lifecycle first_frame / graphics_init / input_ready / first_present are emitted
	// at Window producers (not here) so events-only consumers observe them.

	char buf[2048];
	std::snprintf(buf, sizeof(buf),
	              "{\"protocol_version\":%u,\"schema\":\"runtime_status\","
	              "\"frame\":%d,\"present\":%llu,\"fps\":%.3f,\"ms_since_present\":%llu,\"ms_since_frame\":%llu,"
	              "\"phase\":%s,\"frontier\":%s,"
	              "\"capture_ready\":%s,\"capture_dir_set\":%s,"
	              "\"graphic_ready\":%s,\"build_revision\":%s,\"build_dirty\":%s,\"diagnostic_input\":true,"
	              "\"event_ring\":{\"capacity\":%u,\"size\":%llu,\"next_seq\":%llu,\"dropped\":%llu,\"overflowed\":%s},"
	              "\"pad\":{\"buttons\":%u,\"left_x\":%u,\"left_y\":%u,\"right_x\":%u,\"right_y\":%u,\"l2\":%u,\"r2\":%u,"
	              "\"guest_read_state_samples\":%llu,\"guest_read_samples\":%llu,\"delivered_taps\":%llu,\"scheduled_taps\":%u,"
	              "\"next_target_present\":%llu,\"cancelled_scheduled_taps\":%llu,\"tap_pending\":%s}}",
	              Kyty::Agent::kProtocolVersion, stats.frame, static_cast<unsigned long long>(stats.present), stats.fps,
	              static_cast<unsigned long long>(stats.ms_since_present), static_cast<unsigned long long>(stats.ms_since_frame),
	              JsonString(phase_name).c_str(), JsonString(frontier).c_str(), stats.capture_ready ? "true" : "false",
	              stats.capture_dir_set ? "true" : "false", stats.graphic_ready ? "true" : "false", JsonString(BuildInfo::Revision).c_str(),
	              BuildInfo::Dirty ? "true" : "false", ring.capacity, static_cast<unsigned long long>(ring.size),
	              static_cast<unsigned long long>(ring.next_seq), static_cast<unsigned long long>(ring.dropped),
	              ring.overflowed ? "true" : "false", buttons, static_cast<unsigned>(axes[0]), static_cast<unsigned>(axes[1]),
	              static_cast<unsigned>(axes[2]), static_cast<unsigned>(axes[3]), static_cast<unsigned>(axes[4]),
	              static_cast<unsigned>(axes[5]), static_cast<unsigned long long>(read_stats.read_state_samples),
	              static_cast<unsigned long long>(read_stats.read_samples), static_cast<unsigned long long>(read_stats.delivered_taps),
	              scheduled_taps.scheduled_taps, static_cast<unsigned long long>(scheduled_taps.next_target_present),
	              static_cast<unsigned long long>(scheduled_taps.cancelled_scheduled_taps), read_stats.tap_pending ? "true" : "false");
	return std::string(buf);
}

std::string DiagnosticsResult()
{
	const auto bringup      = Core::BringUp::GetConfig();
	const auto diagnostics  = Core::BringUp::GetDiagnostics();
	const auto import_stats = Loader::RuntimeLinker::GetGlobalMissingImportDiagnostics();
	const auto load_plan    = Loader::ModuleLifecycleCoordinator::GetDiagnostics();
	return BuildDiagnosticsResult(bringup, diagnostics, import_stats, load_plan);
}

std::string PerformanceResult(bool reset)
{
	const auto stats = Libs::Graphics::DebugStatsGetPerformanceSnapshot(reset);
	char       buf[8192];
	std::snprintf(buf, sizeof(buf),
	              "{\"protocol_version\":%u,\"schema\":\"performance_snapshot\",\"reset\":%s,"
	              "\"interval_ms\":%llu,\"draws\":%llu,\"dispatches\":%llu,\"alloc_bytes\":%llu,\"free_bytes\":%llu,"
	              "\"creates\":%llu,\"frees\":%llu,\"flips\":%llu,\"buffer_flushes\":%llu,\"command_buffers\":%llu,\"submits\":%llu,"
	              "\"fence_waits\":%llu,\"fence_wait_ns\":%llu,\"fence_wait_max_ns\":%llu,"
	              "\"acquires\":%llu,\"acquire_ns\":%llu,\"acquire_max_ns\":%llu,"
	              "\"presents\":%llu,\"present_ns\":%llu,\"present_max_ns\":%llu,"
	              "\"wait_reg_mem\":%llu,\"wait_reg_mem_ns\":%llu,\"wait_reg_mem_max_ns\":%llu,"
	              "\"wait_flip_done\":%llu,\"wait_flip_done_ns\":%llu,\"wait_flip_done_max_ns\":%llu,"
	              "\"in_flight_current\":%llu,\"in_flight_max\":%llu,"
	              "\"frame_samples\":%llu,\"frame_time_p50_us\":%llu,\"frame_time_p95_us\":%llu,"
	              "\"frame_time_p99_us\":%llu,\"frame_time_max_us\":%llu,"
	              "\"frames_over_50ms\":%llu,\"frames_over_100ms\":%llu,\"frames_over_250ms\":%llu,"
	              "\"hash_calls\":%llu,\"hash_bytes\":%llu,\"hash_ns\":%llu,\"hash_max_ns\":%llu,"
	              "\"detile_calls\":%llu,\"detile_bytes\":%llu,\"detile_ns\":%llu,\"detile_max_ns\":%llu,"
	              "\"upload_calls\":%llu,\"upload_bytes\":%llu,\"upload_ns\":%llu,\"upload_max_ns\":%llu,"
	              "\"writeback_calls\":%llu,\"writeback_bytes\":%llu,\"writeback_ns\":%llu,\"writeback_max_ns\":%llu,"
	              "\"gfx_pipeline_lookup_hits\":%llu,\"gfx_pipeline_lookup_misses\":%llu,"
	              "\"gfx_pipeline_lookup_ns\":%llu,\"gfx_pipeline_lookup_max_ns\":%llu,"
	              "\"compute_pipeline_lookup_hits\":%llu,\"compute_pipeline_lookup_misses\":%llu,"
	              "\"compute_pipeline_lookup_ns\":%llu,\"compute_pipeline_lookup_max_ns\":%llu,"
	              "\"pipeline_evictions\":%llu,"
	              "\"pipeline_cache_checkpoint_count\":%llu,\"pipeline_cache_checkpoint_bytes\":%llu,"
	              "\"pipeline_cache_checkpoint_ns\":%llu,\"pipeline_cache_checkpoint_max_ns\":%llu,"
	              "\"pipeline_cache_checkpoint_written\":%llu,\"pipeline_cache_checkpoint_failed\":%llu,"
	              "\"pipeline_cache_checkpoint_budget_exceeded\":%llu,"
	              "\"gfx_pipeline_miss_count\":%llu,\"gfx_pipeline_miss_ns\":%llu,\"gfx_pipeline_miss_max_ns\":%llu,"
	              "\"compute_pipeline_miss_count\":%llu,\"compute_pipeline_miss_ns\":%llu,\"compute_pipeline_miss_max_ns\":%llu,"
	              "\"shader_ir_input_analysis_count\":%llu,\"shader_ir_input_analysis_ns\":%llu,"
	              "\"shader_ir_input_analysis_max_ns\":%llu,"
	              "\"shader_ir_pipeline_miss_count\":%llu,\"shader_ir_pipeline_miss_ns\":%llu,"
	              "\"shader_ir_pipeline_miss_max_ns\":%llu,"
	              "\"spirv_source_count\":%llu,\"spirv_source_ns\":%llu,\"spirv_source_max_ns\":%llu,"
	              "\"spirv_compile_count\":%llu,\"spirv_compile_ns\":%llu,\"spirv_compile_max_ns\":%llu,"
	              "\"vk_graphics_pipeline_create_count\":%llu,\"vk_graphics_pipeline_create_ns\":%llu,"
	              "\"vk_graphics_pipeline_create_max_ns\":%llu,"
	              "\"vk_compute_pipeline_create_count\":%llu,\"vk_compute_pipeline_create_ns\":%llu,"
	              "\"vk_compute_pipeline_create_max_ns\":%llu,"
	              "\"compute_precompile_count\":%llu,\"compute_precompile_ns\":%llu,\"compute_precompile_max_ns\":%llu,"
	              "\"compute_precompile_failed\":%llu,\"compute_precompile_wait_count\":%llu,"
	              "\"compute_precompile_wait_ns\":%llu,\"compute_precompile_wait_max_ns\":%llu,"
	              "\"compute_precompile_running\":%llu,\"compute_precompile_waiting_ns\":%llu,\"guest_clock_held_ns\":%llu,"
	              "\"shader_translation_cache_hits\":%llu,\"shader_translation_cache_misses\":%llu,"
	              "\"shader_translation_cache_evictions\":%llu,"
	              "\"live_objects\":%llu,\"fps\":%.3f,\"frame_time_ms\":%.3f,",
	              Kyty::Agent::kProtocolVersion, reset ? "true" : "false", static_cast<unsigned long long>(stats.interval_ms),
	              static_cast<unsigned long long>(stats.draws), static_cast<unsigned long long>(stats.dispatches),
	              static_cast<unsigned long long>(stats.alloc_bytes), static_cast<unsigned long long>(stats.free_bytes),
	              static_cast<unsigned long long>(stats.creates), static_cast<unsigned long long>(stats.frees),
	              static_cast<unsigned long long>(stats.flips), static_cast<unsigned long long>(stats.buffer_flushes),
	              static_cast<unsigned long long>(stats.command_buffers), static_cast<unsigned long long>(stats.submits),
	              static_cast<unsigned long long>(stats.fence_waits), static_cast<unsigned long long>(stats.fence_wait_ns),
	              static_cast<unsigned long long>(stats.fence_wait_max_ns), static_cast<unsigned long long>(stats.acquires),
	              static_cast<unsigned long long>(stats.acquire_ns), static_cast<unsigned long long>(stats.acquire_max_ns),
	              static_cast<unsigned long long>(stats.presents), static_cast<unsigned long long>(stats.present_ns),
	              static_cast<unsigned long long>(stats.present_max_ns), static_cast<unsigned long long>(stats.wait_reg_mem),
	              static_cast<unsigned long long>(stats.wait_reg_mem_ns), static_cast<unsigned long long>(stats.wait_reg_mem_max_ns),
	              static_cast<unsigned long long>(stats.wait_flip_done), static_cast<unsigned long long>(stats.wait_flip_done_ns),
	              static_cast<unsigned long long>(stats.wait_flip_done_max_ns), static_cast<unsigned long long>(stats.in_flight_current),
	              static_cast<unsigned long long>(stats.in_flight_max), static_cast<unsigned long long>(stats.frame_samples),
	              static_cast<unsigned long long>(stats.frame_time_p50_us), static_cast<unsigned long long>(stats.frame_time_p95_us),
	              static_cast<unsigned long long>(stats.frame_time_p99_us), static_cast<unsigned long long>(stats.frame_time_max_us),
	              static_cast<unsigned long long>(stats.frames_over_50ms), static_cast<unsigned long long>(stats.frames_over_100ms),
	              static_cast<unsigned long long>(stats.frames_over_250ms), static_cast<unsigned long long>(stats.hash_calls),
	              static_cast<unsigned long long>(stats.hash_bytes), static_cast<unsigned long long>(stats.hash_ns),
	              static_cast<unsigned long long>(stats.hash_max_ns), static_cast<unsigned long long>(stats.detile_calls),
	              static_cast<unsigned long long>(stats.detile_bytes), static_cast<unsigned long long>(stats.detile_ns),
	              static_cast<unsigned long long>(stats.detile_max_ns), static_cast<unsigned long long>(stats.upload_calls),
	              static_cast<unsigned long long>(stats.upload_bytes), static_cast<unsigned long long>(stats.upload_ns),
	              static_cast<unsigned long long>(stats.upload_max_ns), static_cast<unsigned long long>(stats.writeback_calls),
	              static_cast<unsigned long long>(stats.writeback_bytes), static_cast<unsigned long long>(stats.writeback_ns),
	              static_cast<unsigned long long>(stats.writeback_max_ns),
	              static_cast<unsigned long long>(stats.gfx_pipeline_lookup_hits),
	              static_cast<unsigned long long>(stats.gfx_pipeline_lookup_misses),
	              static_cast<unsigned long long>(stats.gfx_pipeline_lookup_ns),
	              static_cast<unsigned long long>(stats.gfx_pipeline_lookup_max_ns),
	              static_cast<unsigned long long>(stats.compute_pipeline_lookup_hits),
	              static_cast<unsigned long long>(stats.compute_pipeline_lookup_misses),
	              static_cast<unsigned long long>(stats.compute_pipeline_lookup_ns),
	              static_cast<unsigned long long>(stats.compute_pipeline_lookup_max_ns),
	              static_cast<unsigned long long>(stats.pipeline_evictions),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_count),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_bytes),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_ns),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_max_ns),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_written),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_failed),
	              static_cast<unsigned long long>(stats.pipeline_cache_checkpoint_budget_exceeded),
	              static_cast<unsigned long long>(stats.gfx_pipeline_miss_count),
	              static_cast<unsigned long long>(stats.gfx_pipeline_miss_ns),
	              static_cast<unsigned long long>(stats.gfx_pipeline_miss_max_ns),
	              static_cast<unsigned long long>(stats.compute_pipeline_miss_count),
	              static_cast<unsigned long long>(stats.compute_pipeline_miss_ns),
	              static_cast<unsigned long long>(stats.compute_pipeline_miss_max_ns),
	              static_cast<unsigned long long>(stats.shader_ir_input_analysis_count),
	              static_cast<unsigned long long>(stats.shader_ir_input_analysis_ns),
	              static_cast<unsigned long long>(stats.shader_ir_input_analysis_max_ns),
	              static_cast<unsigned long long>(stats.shader_ir_pipeline_miss_count),
	              static_cast<unsigned long long>(stats.shader_ir_pipeline_miss_ns),
	              static_cast<unsigned long long>(stats.shader_ir_pipeline_miss_max_ns),
	              static_cast<unsigned long long>(stats.spirv_source_count), static_cast<unsigned long long>(stats.spirv_source_ns),
	              static_cast<unsigned long long>(stats.spirv_source_max_ns), static_cast<unsigned long long>(stats.spirv_compile_count),
	              static_cast<unsigned long long>(stats.spirv_compile_ns), static_cast<unsigned long long>(stats.spirv_compile_max_ns),
	              static_cast<unsigned long long>(stats.vk_graphics_pipeline_create_count),
	              static_cast<unsigned long long>(stats.vk_graphics_pipeline_create_ns),
	              static_cast<unsigned long long>(stats.vk_graphics_pipeline_create_max_ns),
	              static_cast<unsigned long long>(stats.vk_compute_pipeline_create_count),
	              static_cast<unsigned long long>(stats.vk_compute_pipeline_create_ns),
	              static_cast<unsigned long long>(stats.vk_compute_pipeline_create_max_ns),
	              static_cast<unsigned long long>(stats.compute_precompile_count),
	              static_cast<unsigned long long>(stats.compute_precompile_ns),
	              static_cast<unsigned long long>(stats.compute_precompile_max_ns),
	              static_cast<unsigned long long>(stats.compute_precompile_failed),
	              static_cast<unsigned long long>(stats.compute_precompile_wait_count),
	              static_cast<unsigned long long>(stats.compute_precompile_wait_ns),
	              static_cast<unsigned long long>(stats.compute_precompile_wait_max_ns),
	              static_cast<unsigned long long>(stats.compute_precompile_running),
	              static_cast<unsigned long long>(stats.compute_precompile_waiting_ns),
	              static_cast<unsigned long long>(stats.guest_clock_held_ns),
	              static_cast<unsigned long long>(stats.shader_translation_cache_hits),
	              static_cast<unsigned long long>(stats.shader_translation_cache_misses),
	              static_cast<unsigned long long>(stats.shader_translation_cache_evictions),
	              static_cast<unsigned long long>(stats.live_objects), stats.fps, stats.frame_time_ms);
	std::string out(buf);
	out += "\"command_processor_runs\":" + std::to_string(stats.command_processor_runs);
	out += ",\"command_processor_run_ns\":" + std::to_string(stats.command_processor_run_ns);
	out += ",\"command_processor_run_max_ns\":" + std::to_string(stats.command_processor_run_max_ns);
	out += ",\"draw_processor_calls\":" + std::to_string(stats.draw_processor_calls);
	out += ",\"draw_processor_ns\":" + std::to_string(stats.draw_processor_ns);
	out += ",\"draw_processor_max_ns\":" + std::to_string(stats.draw_processor_max_ns);
	out += ",\"dispatch_processor_calls\":" + std::to_string(stats.dispatch_processor_calls);
	out += ",\"dispatch_processor_ns\":" + std::to_string(stats.dispatch_processor_ns);
	out += ",\"dispatch_processor_max_ns\":" + std::to_string(stats.dispatch_processor_max_ns);
	out += ",\"dispatch_writeback_calls\":" + std::to_string(stats.dispatch_writeback_calls);
	out += ",\"dispatch_writeback_ns\":" + std::to_string(stats.dispatch_writeback_ns);
	out += ",\"dispatch_writeback_max_ns\":" + std::to_string(stats.dispatch_writeback_max_ns);
	out += ",\"guest_address_prepare_calls\":" + std::to_string(stats.guest_address_prepare_calls);
	out += ",\"guest_address_prepare_ns\":" + std::to_string(stats.guest_address_prepare_ns);
	out += ",\"guest_address_prepare_max_ns\":" + std::to_string(stats.guest_address_prepare_max_ns);
	out += ",\"guest_address_residency_calls\":" + std::to_string(stats.guest_address_residency_calls);
	out += ",\"guest_address_residency_ns\":" + std::to_string(stats.guest_address_residency_ns);
	out += ",\"guest_address_residency_max_ns\":" + std::to_string(stats.guest_address_residency_max_ns);
	out += ",\"guest_address_population_calls\":" + std::to_string(stats.guest_address_population_calls);
	out += ",\"guest_address_population_ns\":" + std::to_string(stats.guest_address_population_ns);
	out += ",\"guest_address_population_max_ns\":" + std::to_string(stats.guest_address_population_max_ns);
	out += ",\"guest_address_refresh_calls\":" + std::to_string(stats.guest_address_refresh_calls);
	out += ",\"guest_address_refresh_ns\":" + std::to_string(stats.guest_address_refresh_ns);
	out += ",\"guest_address_refresh_max_ns\":" + std::to_string(stats.guest_address_refresh_max_ns);
	out += ",\"draw_render_lock_wait_ns\":" + std::to_string(stats.draw_render_lock_wait_ns);
	out += ",\"draw_render_lock_wait_max_ns\":" + std::to_string(stats.draw_render_lock_wait_max_ns);
	out += ",\"draw_state_setup_ns\":" + std::to_string(stats.draw_state_setup_ns);
	out += ",\"draw_state_setup_max_ns\":" + std::to_string(stats.draw_state_setup_max_ns);
	out += ",\"draw_materialization_ns\":" + std::to_string(stats.draw_materialization_ns);
	out += ",\"draw_materialization_max_ns\":" + std::to_string(stats.draw_materialization_max_ns);
	out += ",\"draw_pipeline_setup_ns\":" + std::to_string(stats.draw_pipeline_setup_ns);
	out += ",\"draw_pipeline_setup_max_ns\":" + std::to_string(stats.draw_pipeline_setup_max_ns);
	out += ",\"draw_resource_binding_ns\":" + std::to_string(stats.draw_resource_binding_ns);
	out += ",\"draw_resource_binding_max_ns\":" + std::to_string(stats.draw_resource_binding_max_ns);
	out += ",\"draw_command_emission_ns\":" + std::to_string(stats.draw_command_emission_ns);
	out += ",\"draw_command_emission_max_ns\":" + std::to_string(stats.draw_command_emission_max_ns);
	out += ",\"draw_vertex_buffer_binding_ns\":" + std::to_string(stats.draw_vertex_buffer_binding_ns);
	out += ",\"draw_vertex_buffer_binding_max_ns\":" + std::to_string(stats.draw_vertex_buffer_binding_max_ns);
	out += ",\"draw_index_buffer_binding_ns\":" + std::to_string(stats.draw_index_buffer_binding_ns);
	out += ",\"draw_index_buffer_binding_max_ns\":" + std::to_string(stats.draw_index_buffer_binding_max_ns);
	out += ",\"draw_descriptor_storage_ns\":" + std::to_string(stats.draw_descriptor_storage_ns);
	out += ",\"draw_descriptor_storage_max_ns\":" + std::to_string(stats.draw_descriptor_storage_max_ns);
	out += ",\"draw_descriptor_texture_ns\":" + std::to_string(stats.draw_descriptor_texture_ns);
	out += ",\"draw_descriptor_texture_max_ns\":" + std::to_string(stats.draw_descriptor_texture_max_ns);
	out += ",\"draw_descriptor_sampler_ns\":" + std::to_string(stats.draw_descriptor_sampler_ns);
	out += ",\"draw_descriptor_sampler_max_ns\":" + std::to_string(stats.draw_descriptor_sampler_max_ns);
	out += ",\"draw_descriptor_finalize_ns\":" + std::to_string(stats.draw_descriptor_finalize_ns);
	out += ",\"draw_descriptor_finalize_max_ns\":" + std::to_string(stats.draw_descriptor_finalize_max_ns);
	out += ",\"transient_buffer_probes\":" + std::to_string(stats.transient_buffer_probes);
	out += ",\"transient_buffer_hits\":" + std::to_string(stats.transient_buffer_hits);
	out += ",\"transient_buffer_reuses\":" + std::to_string(stats.transient_buffer_reuses);
	out += ",\"transient_buffer_validate_ns\":" + std::to_string(stats.transient_buffer_validate_ns);
	out += ",\"transient_buffer_overlap_ns\":" + std::to_string(stats.transient_buffer_overlap_ns);
	out += ",\"transient_buffer_compare_ns\":" + std::to_string(stats.transient_buffer_compare_ns);
	out += ",\"transient_buffer_upload_ns\":" + std::to_string(stats.transient_buffer_upload_ns);
	out += ",\"stable_buffer_create_attempts\":" + std::to_string(stats.stable_buffer_create_attempts);
	out += ",\"stable_buffer_create_captures\":" + std::to_string(stats.stable_buffer_create_captures);
	out += ",\"stable_buffer_create_bytes\":" + std::to_string(stats.stable_buffer_create_bytes);
	out += ",\"stable_buffer_create_fallbacks\":" + std::to_string(stats.stable_buffer_create_fallbacks);
	out += ",\"stable_buffer_update_attempts\":" + std::to_string(stats.stable_buffer_update_attempts);
	out += ",\"stable_buffer_update_captures\":" + std::to_string(stats.stable_buffer_update_captures);
	out += ",\"stable_buffer_update_bytes\":" + std::to_string(stats.stable_buffer_update_bytes);
	out += ",\"stable_buffer_update_deferrals\":" + std::to_string(stats.stable_buffer_update_deferrals);
	out += ',';
	out += "\"wait_reg_mem_satisfied\":" + std::to_string(stats.wait_reg_mem_satisfied);
	out += ",\"wait_reg_mem_current_producer\":" + std::to_string(stats.wait_reg_mem_current_producer);
	out += ",\"render_pass_begins\":" + std::to_string(stats.render_pass_begins);
	out += ",\"render_pass_continuations\":" + std::to_string(stats.render_pass_continuations);
	out += ",\"wait_reg_mem_queued_producer\":" + std::to_string(stats.wait_reg_mem_queued_producer);
	out += ",\"wait_reg_mem_producer_mismatch\":" + std::to_string(stats.wait_reg_mem_producer_mismatch);
	out += ",\"wait_reg_mem_producer_not_found\":" + std::to_string(stats.wait_reg_mem_producer_not_found);
	out += ",\"wait_reg_mem_suspended\":" + std::to_string(stats.wait_reg_mem_suspended);
	out += ',';
	out += "\"present_source\":{\"width\":";
	out += std::to_string(stats.present_src_w);
	out += ",\"height\":";
	out += std::to_string(stats.present_src_h);
	out += ",\"layout\":";
	out += std::to_string(stats.present_src_layout);
	out += ",\"format\":";
	out += std::to_string(stats.present_src_format);
	out += "},\"present_destination\":{\"width\":";
	out += std::to_string(stats.present_dst_w);
	out += ",\"height\":";
	out += std::to_string(stats.present_dst_h);
	out += "},";
	AppendRenderResolutionPerformanceJson(Libs::Graphics::RenderResolutionGetSnapshot(), &out);
	out += ',';
	AppendKernelMemoryPerformanceJson(Kernel::Memory::KernelGetMemorySnapshot(), &out);
	out += ',';
	AppendGpuMemoryPerformanceJson(stats, &out);
	out += ',';
	AppendSlowFramePerformanceJson(stats, &out);
	out += '}';
	return out;
}

std::string EventsResult(uint32_t last, uint64_t after_seq)
{
	if (last == 0 || last > 128)
	{
		last = 50;
	}
	std::vector<EventRecord> records(last);
	const uint32_t           count = EventRing::Instance().CopySince(after_seq, records.data(), last);
	const EventRingStats     ring  = EventRing::Instance().GetStats();
	// History (events) is separate from current state (ring stats / status).
	std::string out = "{\"protocol_version\":";
	out += std::to_string(Kyty::Agent::kProtocolVersion);
	out += ",\"schema\":\"event_history\",\"ring\":{\"capacity\":";
	out += std::to_string(ring.capacity);
	out += ",\"size\":";
	out += std::to_string(ring.size);
	out += ",\"next_seq\":";
	out += std::to_string(ring.next_seq);
	out += ",\"total_pushed\":";
	out += std::to_string(ring.total_pushed);
	out += ",\"dropped\":";
	out += std::to_string(ring.dropped);
	out += ",\"overflowed\":";
	out += ring.overflowed ? "true" : "false";
	out += "},\"events\":[";
	for (uint32_t i = 0; i < count; ++i)
	{
		if (i != 0)
		{
			out += ',';
		}
		char item[512];
		std::snprintf(item, sizeof(item), "{\"seq\":%llu,\"t_ms\":%llu,\"kind\":%s,\"code\":%s,\"message\":%s}",
		              static_cast<unsigned long long>(records[i].seq), static_cast<unsigned long long>(records[i].t_ms),
		              JsonString(EventKindName(records[i].kind)).c_str(), JsonString(records[i].code).c_str(),
		              JsonString(records[i].message).c_str());
		out += item;
	}
	out += "]}";
	return out;
}

std::string LastErrorResult()
{
	EventRecord rec {};
	if (!EventRing::Instance().LastError(&rec))
	{
		return "{\"event\":null}";
	}
	char buf[512];
	std::snprintf(buf, sizeof(buf), "{\"event\":{\"seq\":%llu,\"t_ms\":%llu,\"kind\":%s,\"code\":%s,\"message\":%s}}",
	              static_cast<unsigned long long>(rec.seq), static_cast<unsigned long long>(rec.t_ms),
	              JsonString(EventKindName(rec.kind)).c_str(), JsonString(rec.code).c_str(), JsonString(rec.message).c_str());
	return std::string(buf);
}

std::string SyncWaitsResult()
{
	Kernel::PthreadCondWaitDiagnostics diagnostics {};
	const bool                                  available = Kernel::PthreadGetCondWaitDiagnostics(&diagnostics);
	std::string                                 out       = "{\"enabled\":";
	out += (available && diagnostics.enabled) ? "true" : "false";
	char summary[384];
	std::snprintf(summary, sizeof(summary),
	              ",\"blocked_count\":%u,\"tracked_cond\":\"0x%016llx\",\"tracked_waits\":%u,\"tracked_signals\":%u,\"blocked\":[",
	              diagnostics.blocked_count, static_cast<unsigned long long>(diagnostics.tracked_cond), diagnostics.tracked_waits,
	              diagnostics.tracked_signals);
	out += summary;
	for (uint32_t i = 0; i < diagnostics.blocked_count; ++i)
	{
		if (i != 0)
		{
			out += ',';
		}
		const auto& waiter = diagnostics.blocked[i];
		char        item[384];
		std::snprintf(item, sizeof(item),
		              "{\"cond\":\"0x%016llx\",\"mutex\":\"0x%016llx\",\"return_addr\":\"0x%016llx\","
			              "\"cond_handle\":\"0x%016llx\",\"mutex_handle\":\"0x%016llx\",\"last_signal_return_addr\":\"0x%016llx\",\"signal_count\":%u}",
		              static_cast<unsigned long long>(waiter.cond), static_cast<unsigned long long>(waiter.mutex),
		              static_cast<unsigned long long>(waiter.return_addr), static_cast<unsigned long long>(waiter.cond_handle),
			              static_cast<unsigned long long>(waiter.mutex_handle),
			              static_cast<unsigned long long>(waiter.last_signal_return_addr), waiter.signal_count);
		out += item;
	}
	out += "]}";
	return out;
}

std::string ThreadsResult()
{
	Kernel::PthreadThreadDiagnostics diagnostics {};
	const bool                                available = Kernel::PthreadGetThreadDiagnostics(&diagnostics);
	std::string                               out       = "{\"available\":";
	out += (available && diagnostics.available) ? "true" : "false";
	char summary[192];
	std::snprintf(summary, sizeof(summary), ",\"allocated_count\":%u,\"active_count\":%u,\"thread_count\":%u,\"threads\":[",
	              diagnostics.allocated_count, diagnostics.active_count, diagnostics.thread_count);
	out += summary;
	for (uint32_t i = 0; i < diagnostics.thread_count; ++i)
	{
		if (i != 0)
		{
			out += ',';
		}
		const auto& thread = diagnostics.threads[i];
		char        item[640];
		std::snprintf(item, sizeof(item),
		              "{\"entry\":\"0x%016llx\",\"argument\":\"0x%016llx\",\"unique_id\":%d,\"started\":%s,"
		              "\"detached\":%s,\"almost_done\":%s,\"free\":%s,\"main\":%s,\"wait\":\"%s\",\"wait_object\":\"0x%016llx\","
		              "\"wait_return\":\"0x%016llx\",\"wait_callers\":[\"0x%016llx\",\"0x%016llx\",\"0x%016llx\"],"
		              "\"context_pending\":%s,\"context_running\":%s,\"context_deferred_rip\":\"0x%016llx\"}",
		              static_cast<unsigned long long>(thread.entry), static_cast<unsigned long long>(thread.argument), thread.unique_id,
		              thread.started ? "true" : "false", thread.detached ? "true" : "false", thread.almost_done ? "true" : "false",
		              thread.free ? "true" : "false", thread.main ? "true" : "false", Core::EnumName8(thread.wait_kind).c_str(),
		              static_cast<unsigned long long>(thread.wait_object), static_cast<unsigned long long>(thread.wait_return),
		              static_cast<unsigned long long>(thread.wait_callers[0]), static_cast<unsigned long long>(thread.wait_callers[1]),
		              static_cast<unsigned long long>(thread.wait_callers[2]), thread.context_pending ? "true" : "false",
		              thread.context_running ? "true" : "false", static_cast<unsigned long long>(thread.context_deferred_rip));
		out += item;
	}
	// Module bases tie each wait's guest return address to its module.
	out += "],\"modules\":[";
	const auto modules = Core::Singleton<Loader::RuntimeLinker>::Instance()->SnapshotLoadedModules();
	for (uint32_t i = 0; i < modules.Size(); ++i)
	{
		const auto& module = modules.At(i);
		char        item[512];
		std::snprintf(item, sizeof(item), "%s{\"name\":%s,\"base\":\"0x%016llx\",\"size\":\"0x%llx\"}", i != 0 ? "," : "",
		              JsonString(module.file_name.C_Str()).c_str(), static_cast<unsigned long long>(module.base_vaddr),
		              static_cast<unsigned long long>(module.base_size));
		out += item;
	}
	out += "]}";
	return out;
}

std::string PadStateResult()
{
	uint32_t buttons = 0;
	uint8_t  axes[static_cast<int>(Libs::Controller::Axis::AxisMax)] {};
	Libs::Controller::AgentPadGetState(&buttons, axes);
	Libs::Controller::AgentPadReadStats read_stats {};
	Libs::Controller::AgentPadGetReadStats(&read_stats);
	Libs::Controller::AgentPadScheduledTapStats scheduled_taps {};
	Libs::Controller::AgentPadGetScheduledTapStats(&scheduled_taps);
	char buf[512];
	std::snprintf(buf, sizeof(buf),
	              "{\"diagnostic_input\":true,\"buttons\":%u,\"left_x\":%u,\"left_y\":%u,\"right_x\":%u,\"right_y\":%u,\"l2\":%u,\"r2\":%u,"
	              "\"delivered_taps\":%llu,\"scheduled_taps\":%u,\"next_target_present\":%llu,\"cancelled_scheduled_taps\":%llu,"
	              "\"tap_pending\":%s}",
	              buttons, static_cast<unsigned>(axes[0]), static_cast<unsigned>(axes[1]), static_cast<unsigned>(axes[2]),
	              static_cast<unsigned>(axes[3]), static_cast<unsigned>(axes[4]), static_cast<unsigned>(axes[5]),
	              static_cast<unsigned long long>(read_stats.delivered_taps), scheduled_taps.scheduled_taps,
	              static_cast<unsigned long long>(scheduled_taps.next_target_present),
	              static_cast<unsigned long long>(scheduled_taps.cancelled_scheduled_taps), read_stats.tap_pending ? "true" : "false");
	return std::string(buf);
}

using RequestHandler = std::string (*)(const Request&);

std::string HandleHelp(const Request& req)
{
	return FormatOk(req.id, HelpResult());
}

std::string HandlePing(const Request& req)
{
	char buf[256];
	std::snprintf(buf, sizeof(buf), "{\"alive\":true,\"protocol_version\":%u,\"uptime_ms\":%llu}", Kyty::Agent::kProtocolVersion,
	              static_cast<unsigned long long>(SteadyMs() - g_start_ms));
	return FormatOk(req.id, buf);
}

std::string HandleStatus(const Request& req)
{
	return FormatOk(req.id, StatusResult());
}

std::string HandleDiagnostics(const Request& req)
{
	return FormatOk(req.id, DiagnosticsResult());
}

std::string HandleDebugSnapshot(const Request& req)
{
	uint32_t events_last      = 50;
	uint64_t events_after_seq = 0;
	if (ArgsHasKey(req.args_json, "events_last") && !ArgsGetU32(req.args_json, "events_last", &events_last))
	{
		return FormatErr(req.id, "invalid_args", "events_last must be an unsigned integer");
	}
	if (ArgsHasKey(req.args_json, "events_after_seq") && !ArgsGetU64(req.args_json, "events_after_seq", &events_after_seq))
	{
		return FormatErr(req.id, "invalid_args", "events_after_seq must be an unsigned integer");
	}
	if (events_last == 0 || events_last > 128)
	{
		events_last = 50;
	}

	DebugSnapshotParts parts {};
	parts.event_seq_start  = EventRing::Instance().NextSeq();
	parts.status_json      = StatusResult();
	parts.diagnostics_json = DiagnosticsResult();
	parts.threads_json     = ThreadsResult();
	parts.sync_waits_json  = SyncWaitsResult();
	parts.events_json      = EventsResult(events_last, events_after_seq);
	parts.last_error_json  = LastErrorResult();
	parts.event_seq_end    = EventRing::Instance().NextSeq();

	const std::string result = BuildDebugSnapshotResult(parts);
	if (result.empty())
	{
		return FormatErr(req.id, "response_too_large", "debug snapshot exceeds response limit");
	}
	return FormatOk(req.id, result);
}

std::string HandlePerfSnapshot(const Request& req)
{
	bool reset = false;
	(void)ArgsGetBool(req.args_json, "reset", &reset);
	return FormatOk(req.id, PerformanceResult(reset));
}

std::string HandleSyncWaits(const Request& req)
{
	return FormatOk(req.id, SyncWaitsResult());
}

std::string HandleThreads(const Request& req)
{
	return FormatOk(req.id, ThreadsResult());
}

std::string HandleEvents(const Request& req)
{
	uint32_t last      = 50;
	uint64_t after_seq = 0;
	(void)ArgsGetU32(req.args_json, "last", &last);
	(void)ArgsGetU64(req.args_json, "after_seq", &after_seq);
	return FormatOk(req.id, EventsResult(last, after_seq));
}

std::string HandleLastError(const Request& req)
{
	return FormatOk(req.id, LastErrorResult());
}

struct HandlerEntry
{
	Tool           tool;
	RequestHandler handler;
};

bool ParsePhaseHint(const std::string& name, PhaseHint* out)
{
	if (out == nullptr)
	{
		return false;
	}
	struct Entry
	{
		const char* name;
		PhaseHint   phase;
	};
	static constexpr Entry kPhases[] = {
	    {"not_ready", PhaseHint::NotReady},      {"booting", PhaseHint::Booting}, {"loading", PhaseHint::Loading},
	    {"interactive", PhaseHint::Interactive}, {"stalled", PhaseHint::Stalled},
	};
	for (const auto& entry: kPhases)
	{
		if (name == entry.name)
		{
			*out = entry.phase;
			return true;
		}
	}
	return false;
}

void ReportUnhealthyScore(const FrameScoreMetrics& metrics)
{
	if (metrics.verdict != FrameVerdict::Healthy)
	{
		EventRing::Instance().Push(EventKind::Warn, metrics.verdict_name, metrics.hint);
	}
}

std::string ScoreCaptureJson(const std::string& path)
{
	FrameScoreMetrics metrics {};
	if (!ScoreNativePng(path.c_str(), &metrics))
	{
		return "{\"verdict\":\"load_failed\",\"healthy\":false}";
	}
	ReportUnhealthyScore(metrics);
	return FrameScoreToJson(metrics, path.c_str());
}

StallSample ReadStallSample()
{
	Libs::Graphics::WindowPresentStats stats {};
	Libs::Graphics::WindowGetPresentStats(&stats);
	StallSample sample {};
	sample.graphic_ready    = stats.graphic_ready;
	sample.frame            = stats.frame;
	sample.present          = stats.present;
	sample.fps              = stats.fps;
	sample.ms_since_present = stats.ms_since_present;
	sample.ms_since_frame   = stats.ms_since_frame;
	return sample;
}

struct WatchCaptureArtifacts
{
	std::string capture_json = "null";
	std::string score_json   = "null";
};

WatchCaptureArtifacts CaptureWatchArtifacts()
{
	WatchCaptureArtifacts                     artifacts;
	Libs::Graphics::WindowNativeCaptureResult error {};
	uint64_t                                  request_id = 0;
	if (!Libs::Graphics::WindowRequestNativeCapture(&request_id, &error))
	{
		artifacts.capture_json = std::string("{\"ok\":false,\"error\":") + JsonString(error.error_code.c_str()) + "}";
		return artifacts;
	}

	Libs::Graphics::WindowNativeCaptureResult result {};
	if (!Libs::Graphics::WindowWaitNativeCapture(request_id, 15000, &result) || !result.ok)
	{
		artifacts.capture_json = std::string("{\"ok\":false,\"error\":") + JsonString(result.error_code.c_str()) + "}";
		return artifacts;
	}

	g_last_capture_path  = result.path;
	artifacts.score_json = ScoreCaptureJson(result.path);
	char capture[768];
	std::snprintf(capture, sizeof(capture),
	              "{\"path\":%s,\"frame\":%d,\"present\":%llu,\"format\":%s,\"image_format\":\"PNG\",\"mime_type\":\"image/png\","
	              "\"width\":%u,\"height\":%u}",
	              JsonString(result.path.c_str()).c_str(), result.frame, static_cast<unsigned long long>(result.present),
	              JsonString(result.format.c_str()).c_str(), result.width, result.height);
	artifacts.capture_json = capture;
	return artifacts;
}

std::string LastErrorJson()
{
	EventRecord last_error {};
	if (!EventRing::Instance().LastError(&last_error))
	{
		return "null";
	}
	char json[512];
	std::snprintf(json, sizeof(json), "{\"seq\":%llu,\"kind\":%s,\"code\":%s,\"message\":%s}",
	              static_cast<unsigned long long>(last_error.seq), JsonString(EventKindName(last_error.kind)).c_str(),
	              JsonString(last_error.code).c_str(), JsonString(last_error.message).c_str());
	return json;
}

bool StableFor(uint64_t now, uint32_t stable_ms, uint64_t* match_since)
{
	if (*match_since == 0)
	{
		*match_since = now;
	}
	return now - *match_since >= stable_ms;
}

std::string HandleCapture(const Request& req)
{
	uint32_t timeout_ms = 10000;
	bool     do_score   = true;
	(void)ArgsGetU32(req.args_json, "timeout_ms", &timeout_ms);
	(void)ArgsGetBool(req.args_json, "score", &do_score);
	Libs::Graphics::WindowNativeCaptureResult err {};
	uint64_t                                  request_id = 0;
	if (!Libs::Graphics::WindowRequestNativeCapture(&request_id, &err))
	{
		return FormatErr(req.id, err.error_code.c_str(), err.error_message.c_str());
	}
	Libs::Graphics::WindowNativeCaptureResult result {};
	if (!Libs::Graphics::WindowWaitNativeCapture(request_id, timeout_ms, &result))
	{
		return FormatErr(req.id, result.error_code.empty() ? "timeout" : result.error_code.c_str(),
		                 result.error_message.empty() ? "native capture wait failed" : result.error_message.c_str());
	}
	g_last_capture_path = result.path;

	const std::string score_json = do_score ? ScoreCaptureJson(result.path) : "null";

	char buf[1536];
	std::snprintf(buf, sizeof(buf),
	              "{\"path\":%s,\"milestone\":%s,\"format\":%s,\"image_format\":\"PNG\",\"mime_type\":\"image/png\","
	              "\"width\":%u,\"height\":%u,\"present\":%llu,\"frame\":%d,\"score\":%s}",
	              JsonString(result.path.c_str()).c_str(), JsonString(result.milestone.c_str()).c_str(),
	              JsonString(result.format.c_str()).c_str(), result.width, result.height, static_cast<unsigned long long>(result.present),
	              result.frame, score_json.c_str());
	return FormatOk(req.id, buf);
}

std::string HandleScore(const Request& req)
{
	if (ArgsHasKey(req.args_json, "path"))
	{
		return FormatErr(req.id, "invalid_args", "score path is not accepted; use the last native capture");
	}
	const std::string& path = g_last_capture_path;
	if (path.empty())
	{
		return FormatErr(req.id, "not_ready", "no native capture is available; capture first");
	}
	FrameScoreMetrics metrics {};
	if (!ScoreNativePng(path.c_str(), &metrics))
	{
		return FormatErr(req.id, "load_failed", "failed to load native PNG");
	}
	ReportUnhealthyScore(metrics);
	const std::string body = FrameScoreToJson(metrics, path.c_str());
	return FormatOk(req.id, body);
}

std::string HandleTraceRtLifetimeArm(const Request& req)
{
	if (!ArgsHaveOnlyKeys(req.args_json, nullptr, 0))
	{
		return FormatErr(req.id, "invalid_args", "trace_rt_lifetime_arm does not accept arguments");
	}
	using ArmResult = Libs::Graphics::RenderTargetLifetimeTraceArmResult;
	switch (Libs::Graphics::GraphicsRequestRenderTargetLifetimeTraceArm())
	{
		case ArmResult::Armed:
			EventRing::Instance().Push(EventKind::Info, "rt_lifetime_arm_requested",
			                           "accepted; pending render-thread consumption");
			return FormatOk(req.id, "{\"accepted\":true,\"pending\":true,\"one_shot\":true}");
		case ArmResult::NotReady:
			return FormatErr(req.id, "not_ready", "the render thread has not initialized lifetime tracing yet");
		case ArmResult::TraceDisabled:
			return FormatErr(req.id, "trace_disabled", "KYTY_TRACE_RT_LIFETIME=1 is required at process start");
		case ArmResult::AgentArmDisabled:
			return FormatErr(req.id, "agent_arm_disabled",
			                 "KYTY_AGENT_TRACE_RT_LIFETIME_ARM=1 is required at process start");
		case ArmResult::AlreadyPending:
			return FormatErr(req.id, "already_pending", "a lifetime trace arm request is already pending");
		case ArmResult::AlreadyOpen:
			return FormatErr(req.id, "already_open", "the one-shot lifetime trace gate is already open");
		default: return FormatErr(req.id, "internal_error", "unknown lifetime trace arm result");
	}
}

std::string HandlePadButton(const Request& req)
{
	static constexpr const char* button_only_keys[] = {"button"};
	static constexpr const char* immediate_tap_keys[] = {"button", "press_samples"};
	static constexpr const char* scheduled_keys[]     = {"button", "at_present", "repeat", "present_delta", "press_samples"};
	const bool scheduled_request = req.kind == Tool::PadTap && ArgsHasKey(req.args_json, "at_present");
	const bool valid_keys = req.kind == Tool::PadTap
	                            ? ArgsHaveOnlyKeys(req.args_json, scheduled_request ? scheduled_keys : immediate_tap_keys,
	                                               scheduled_request ? std::size(scheduled_keys) : std::size(immediate_tap_keys))
	                            : ArgsHaveOnlyKeys(req.args_json, button_only_keys, std::size(button_only_keys));
	if (!valid_keys)
	{
		return FormatErr(req.id, "invalid_args", "pad request contains an unknown or duplicate argument");
	}
	std::string button_name;
	if (!ArgsGetString(req.args_json, "button", &button_name))
	{
		return FormatErr(req.id, "invalid_args", "button is required");
	}
	uint32_t button = 0;
	if (!Libs::Controller::AgentPadButtonFromName(button_name.c_str(), &button))
	{
		return FormatErr(req.id, "pad_unknown_button", "unknown button name");
	}
	const bool has_press_samples = req.kind == Tool::PadTap && ArgsHasKey(req.args_json, "press_samples");
	uint32_t    press_samples     = Libs::Controller::kAgentPadTapPressSamples;
	if (has_press_samples &&
	    (!ArgsGetU32(req.args_json, "press_samples", &press_samples) ||
	     press_samples < Libs::Controller::kAgentPadTapPressSamplesMin ||
	     press_samples > Libs::Controller::kAgentPadTapPressSamplesMax))
	{
		return FormatErr(req.id, "invalid_args", "press_samples must be an unsigned integer from 1 through 2");
	}
	if (req.kind != Tool::PadTap)
	{
		const bool down = req.kind == Tool::PadDown;
		Libs::Controller::AgentPadSetButton(button, down);
		EventRing::Instance().Push(EventKind::Input, down ? "pad_down" : "pad_up", button_name.c_str());
		return FormatOk(req.id, PadStateResult());
	}
	const bool has_at_present    = ArgsHasKey(req.args_json, "at_present");
	const bool has_repeat        = ArgsHasKey(req.args_json, "repeat");
	const bool has_present_delta = ArgsHasKey(req.args_json, "present_delta");
	if (!has_at_present)
	{
		if (has_repeat || has_present_delta)
		{
			return FormatErr(req.id, "invalid_args", "repeat and present_delta require at_present");
		}
		if (!Libs::Controller::AgentPadScheduleTap(button, press_samples))
		{
			return FormatErr(req.id, "tap_pending", "a tap is already pending or the button is held");
		}
		EventRing::Instance().Push(EventKind::Input, "pad_tap", button_name.c_str());
		return FormatOk(req.id, PadStateResult());
	}

	uint64_t at_present    = 0;
	uint32_t repeat        = 1;
	uint64_t present_delta = 0;
	if (!ArgsGetU64(req.args_json, "at_present", &at_present) || at_present == 0)
	{
		return FormatErr(req.id, "invalid_args", "at_present must be a positive unsigned integer");
	}
	if (has_repeat &&
	    (!ArgsGetU32(req.args_json, "repeat", &repeat) || repeat == 0 || repeat > Libs::Controller::kAgentPadScheduledTapMax))
	{
		return FormatErr(req.id, "invalid_args", "repeat must be an unsigned integer in the bounded schedule range");
	}
	if (has_present_delta && !ArgsGetU64(req.args_json, "present_delta", &present_delta))
	{
		return FormatErr(req.id, "invalid_args", "present_delta must be an unsigned integer");
	}
	if (repeat > 1 && (!has_present_delta || present_delta == 0))
	{
		return FormatErr(req.id, "invalid_args", "present_delta must be positive when repeat is greater than one");
	}

	const auto schedule_result =
	    Libs::Controller::AgentPadScheduleTaps(button, at_present, repeat, present_delta, press_samples);
	if (schedule_result == Libs::Controller::AgentPadScheduleResult::Invalid)
	{
		return FormatErr(req.id, "invalid_args", "scheduled present targets overflow or are invalid");
	}
	if (schedule_result == Libs::Controller::AgentPadScheduleResult::NotFuture)
	{
		return FormatErr(req.id, "invalid_args", "at_present must be a future present");
	}
	if (schedule_result == Libs::Controller::AgentPadScheduleResult::ButtonHeld)
	{
		return FormatErr(req.id, "pad_held", "the scheduled button is held");
	}
	if (schedule_result == Libs::Controller::AgentPadScheduleResult::TapPending)
	{
		return FormatErr(req.id, "tap_pending", "a tap is already pending");
	}
	if (schedule_result == Libs::Controller::AgentPadScheduleResult::QueueFull)
	{
		return FormatErr(req.id, "schedule_full", "scheduled tap queue is full");
	}
	if (schedule_result == Libs::Controller::AgentPadScheduleResult::TargetConflict)
	{
		return FormatErr(req.id, "schedule_conflict", "a tap is already scheduled for that present");
	}

	char event_message[128];
	std::snprintf(event_message, sizeof(event_message), "button=%s at_present=%llu repeat=%u present_delta=%llu", button_name.c_str(),
	              static_cast<unsigned long long>(at_present), repeat, static_cast<unsigned long long>(present_delta));
	EventRing::Instance().Push(EventKind::Input, "pad_tap_scheduled", event_message);
	return FormatOk(req.id, PadStateResult());
}

std::string HandlePadDown(const Request& req)
{
	return HandlePadButton(req);
}

std::string HandlePadUp(const Request& req)
{
	return HandlePadButton(req);
}

std::string HandlePadTap(const Request& req)
{
	return HandlePadButton(req);
}

std::string HandlePadAxis(const Request& req)
{
	std::string axis_name;
	uint32_t    value = 0;
	if (!ArgsGetString(req.args_json, "axis", &axis_name) || !ArgsGetU32(req.args_json, "value", &value))
	{
		return FormatErr(req.id, "invalid_args", "axis and value are required");
	}
	if (value > 255)
	{
		return FormatErr(req.id, "invalid_args", "value must be 0..255");
	}
	Libs::Controller::Axis axis {};
	if (!Libs::Controller::AgentPadAxisFromName(axis_name.c_str(), &axis))
	{
		return FormatErr(req.id, "invalid_args", "unknown axis name");
	}
	Libs::Controller::AgentPadSetAxis(axis, static_cast<uint8_t>(value));
	EventRing::Instance().Push(EventKind::Input, "pad_axis", axis_name.c_str());
	return FormatOk(req.id, PadStateResult());
}

std::string HandlePadClear(const Request& req)
{
	Libs::Controller::AgentPadClear();
	EventRing::Instance().Push(EventKind::Input, "pad_clear", "");
	return FormatOk(req.id, PadStateResult());
}

std::string HandleWaitCounter(const Request& req)
{
	uint64_t   min_value  = 0;
	uint64_t   delta      = 0;
	uint32_t   timeout_ms = 15000;
	const bool have_min   = ArgsGetU64(req.args_json, "min", &min_value);
	const bool have_delta = ArgsGetU64(req.args_json, "delta", &delta) && delta > 0;
	(void)ArgsGetU32(req.args_json, "timeout_ms", &timeout_ms);
	if (!have_min && !have_delta)
	{
		return FormatErr(req.id, "invalid_args", "min or delta is required");
	}
	if (have_delta)
	{
		Libs::Graphics::WindowPresentStats now {};
		Libs::Graphics::WindowGetPresentStats(&now);
		const uint64_t current = req.kind == Tool::WaitPresent ? now.present : static_cast<uint64_t>(now.frame);
		min_value              = current + delta;
	}
	const uint64_t deadline = SteadyMs() + timeout_ms;
	while (!g_stop.load())
	{
		Libs::Graphics::WindowPresentStats stats {};
		Libs::Graphics::WindowGetPresentStats(&stats);
		const uint64_t current = req.kind == Tool::WaitPresent ? stats.present : static_cast<uint64_t>(stats.frame);
		if (current >= min_value)
		{
			char buf[192];
			std::snprintf(buf, sizeof(buf), "{\"%s\":%llu,\"target\":%llu,\"phase\":%s}",
			              req.kind == Tool::WaitPresent ? "present" : "frame", static_cast<unsigned long long>(current),
			              static_cast<unsigned long long>(min_value),
			              JsonString(PhaseHintName(ClassifyPhaseHint(stats.graphic_ready, stats.present, stats.fps, stats.ms_since_present,
			                                                         PhaseHintArgs {})))
			                  .c_str());
			return FormatOk(req.id, buf);
		}
		if (SteadyMs() >= deadline)
		{
			return FormatErr(req.id, "timeout", "wait timed out");
		}
		Core::Thread::Sleep(10);
	}
	return FormatErr(req.id, "socket_gone", "agent server stopping");
}

std::string HandleWaitPresent(const Request& req)
{
	return HandleWaitCounter(req);
}

std::string HandleWaitFrame(const Request& req)
{
	return HandleWaitCounter(req);
}

std::string HandleWaitPhase(const Request& req)
{
	std::string want_name  = "interactive";
	uint32_t    timeout_ms = 45000;
	uint32_t    stable_ms  = 400;
	uint32_t    min_fps_u  = 5;
	uint32_t    stall_ms   = 2000;
	(void)ArgsGetString(req.args_json, "want", &want_name);
	(void)ArgsGetU32(req.args_json, "timeout_ms", &timeout_ms);
	(void)ArgsGetU32(req.args_json, "stable_ms", &stable_ms);
	(void)ArgsGetU32(req.args_json, "min_fps", &min_fps_u);
	(void)ArgsGetU32(req.args_json, "stall_ms", &stall_ms);
	PhaseHint want {};
	if (!ParsePhaseHint(want_name, &want))
	{
		return FormatErr(req.id, "invalid_args", "want must be not_ready|booting|loading|interactive|stalled");
	}
	PhaseHintArgs phase_args {};
	phase_args.interactive_min_fps = static_cast<double>(min_fps_u);
	phase_args.stall_ms            = stall_ms;
	if (stable_ms < 50)
	{
		stable_ms = 50;
	}
	const uint64_t deadline    = SteadyMs() + timeout_ms;
	uint64_t       match_since = 0;
	PhaseHint      last_phase  = PhaseHint::NotReady;
	while (!g_stop.load())
	{
		Libs::Graphics::WindowPresentStats stats {};
		Libs::Graphics::WindowGetPresentStats(&stats);
		last_phase         = ClassifyPhaseHint(stats.graphic_ready, stats.present, stats.fps, stats.ms_since_present, phase_args);
		const uint64_t now = SteadyMs();
		if (last_phase != want)
		{
			match_since = 0;
		}
		if (last_phase == want && StableFor(now, stable_ms, &match_since))
		{
			char buf[256];
			std::snprintf(buf, sizeof(buf), "{\"phase\":%s,\"present\":%llu,\"fps\":%.3f,\"ms_since_present\":%llu,\"stable_ms\":%u}",
			              JsonString(PhaseHintName(last_phase)).c_str(), static_cast<unsigned long long>(stats.present), stats.fps,
			              static_cast<unsigned long long>(stats.ms_since_present), stable_ms);
			return FormatOk(req.id, buf);
		}
		if (now >= deadline)
		{
			char msg[192];
			std::snprintf(msg, sizeof(msg), "wait_phase timed out in phase=%s want=%s", PhaseHintName(last_phase), want_name.c_str());
			return FormatErr(req.id, "timeout", msg);
		}
		Core::Thread::Sleep(20);
	}
	return FormatErr(req.id, "socket_gone", "agent server stopping");
}

std::string HandleWaitEvent(const Request& req)
{
	std::string kind_name;
	std::string code_filter_value;
	const bool  code_present = ArgsHasKey(req.args_json, "code");
	const char* code_filter  = nullptr;
	uint32_t    timeout_ms = 5000;
	uint64_t    after_seq  = EventRing::Instance().NextSeq();
	if (!ArgsGetString(req.args_json, "kind", &kind_name))
	{
		return FormatErr(req.id, "invalid_args", "kind is required");
	}
	if (ArgsHasKey(req.args_json, "timeout_ms") && !ArgsGetU32(req.args_json, "timeout_ms", &timeout_ms))
	{
		return FormatErr(req.id, "invalid_args", "timeout_ms must be an unsigned integer");
	}
	if (ArgsHasKey(req.args_json, "after_seq") && !ArgsGetU64(req.args_json, "after_seq", &after_seq))
	{
		return FormatErr(req.id, "invalid_args", "after_seq must be an unsigned integer");
	}
	if (code_present)
	{
		if (!ArgsGetString(req.args_json, "code", &code_filter_value) || code_filter_value.empty() || code_filter_value.size() > 31)
		{
			return FormatErr(req.id, "invalid_args", "code must be 1-31 bytes");
		}
		code_filter = code_filter_value.c_str();
	}
	EventKind kind {};
	if (!EventKindFromName(kind_name.c_str(), &kind))
	{
		return FormatErr(req.id, "invalid_args", "unknown event kind");
	}
	const uint64_t deadline = SteadyMs() + timeout_ms;
	while (!g_stop.load())
	{
		EventRecord                  records[kAgentEventRingCapacity] {};
		const EventRingCopyResult    copied = EventRing::Instance().CopySinceOldest(after_seq, records, kAgentEventRingCapacity);
		if (copied.cursor_lost)
		{
			return FormatErr(req.id, "event_cursor_lost", "event history no longer retains the requested cursor");
		}
		for (uint32_t i = 0; i < copied.count; ++i)
		{
			if (EventMatches(records[i], kind, code_filter))
			{
				char buf[512];
				std::snprintf(buf, sizeof(buf), "{\"event\":{\"seq\":%llu,\"t_ms\":%llu,\"kind\":%s,\"code\":%s,\"message\":%s}}",
				              static_cast<unsigned long long>(records[i].seq), static_cast<unsigned long long>(records[i].t_ms),
				              JsonString(EventKindName(records[i].kind)).c_str(), JsonString(records[i].code).c_str(),
				              JsonString(records[i].message).c_str());
				return FormatOk(req.id, buf);
			}
		}
		if (copied.count > 0)
		{
			after_seq = records[copied.count - 1].seq;
		}
		if (SteadyMs() >= deadline)
		{
			return FormatErr(req.id, "timeout", "wait_event timed out");
		}
		Core::Thread::Sleep(10);
	}
	return FormatErr(req.id, "socket_gone", "agent server stopping");
}

std::string HandleWatch(const Request& req)
{
	StallWatchArgs args {};
	bool           do_capture = true;
	(void)ArgsGetU32(req.args_json, "window_ms", &args.window_ms);
	(void)ArgsGetU32(req.args_json, "present_stall_ms", &args.present_stall_ms);
	(void)ArgsGetU32(req.args_json, "frame_stall_ms", &args.frame_stall_ms);
	uint32_t min_fps_u = 2;
	if (ArgsGetU32(req.args_json, "min_fps", &min_fps_u))
	{
		args.min_fps = static_cast<double>(min_fps_u);
	}
	(void)ArgsGetBool(req.args_json, "capture", &do_capture);
	if (args.window_ms < 500)
	{
		args.window_ms = 500;
	}

	const StallSample start = ReadStallSample();

	const uint64_t deadline = SteadyMs() + args.window_ms;
	while (!g_stop.load() && SteadyMs() < deadline)
	{
		Core::Thread::Sleep(50);
	}

	const StallSample end = ReadStallSample();

	const StallWatchResult classified = ClassifyStall(start, end, args);
	if (!classified.healthy)
	{
		EventRing::Instance().Push(EventKind::Warn, classified.code_name, classified.hint);
	}

	WatchCaptureArtifacts artifacts;
	if (do_capture && !classified.healthy)
	{
		artifacts = CaptureWatchArtifacts();
	}

	const std::string last_error_json = LastErrorJson();

	char buf[3072];
	std::snprintf(buf, sizeof(buf),
	              "{\"healthy\":%s,\"stall_code\":%s,\"hint\":%s,\"window_ms\":%u,"
	              "\"start\":{\"frame\":%d,\"present\":%llu,\"fps\":%.3f,\"ms_since_present\":%llu,\"ms_since_frame\":%llu},"
	              "\"end\":{\"frame\":%d,\"present\":%llu,\"fps\":%.3f,\"ms_since_present\":%llu,\"ms_since_frame\":%llu},"
	              "\"frame_delta\":%lld,\"present_delta\":%lld,\"capture\":%s,\"score\":%s,\"last_error\":%s}",
	              classified.healthy ? "true" : "false", JsonString(classified.code_name).c_str(), JsonString(classified.hint).c_str(),
	              args.window_ms, classified.start.frame, static_cast<unsigned long long>(classified.start.present), classified.start.fps,
	              static_cast<unsigned long long>(classified.start.ms_since_present),
	              static_cast<unsigned long long>(classified.start.ms_since_frame), classified.end.frame,
	              static_cast<unsigned long long>(classified.end.present), classified.end.fps,
	              static_cast<unsigned long long>(classified.end.ms_since_present),
	              static_cast<unsigned long long>(classified.end.ms_since_frame), static_cast<long long>(classified.frame_delta),
	              static_cast<long long>(classified.present_delta), artifacts.capture_json.c_str(), artifacts.score_json.c_str(),
	              last_error_json.c_str());

	// Transport succeeds; agents/CLI treat healthy=false as a detected hang.
	return FormatOk(req.id, buf);
}

std::string HandleUnknown(const Request& req)
{
	return FormatErr(req.id, "unknown_tool", "unknown tool");
}

static constexpr HandlerEntry kHandlers[] = {
    {Tool::Help, HandleHelp},           {Tool::Ping, HandlePing},
    {Tool::Status, HandleStatus},       {Tool::Diagnostics, HandleDiagnostics},
    {Tool::DebugSnapshot, HandleDebugSnapshot},
    {Tool::PerfSnapshot, HandlePerfSnapshot},
    {Tool::SyncWaits, HandleSyncWaits}, {Tool::Threads, HandleThreads},
    {Tool::Events, HandleEvents},       {Tool::LastError, HandleLastError},
    {Tool::Capture, HandleCapture},     {Tool::Score, HandleScore},
    {Tool::TraceRtLifetimeArm, HandleTraceRtLifetimeArm},
    {Tool::PadDown, HandlePadDown},     {Tool::PadUp, HandlePadUp},
    {Tool::PadTap, HandlePadTap},       {Tool::PadAxis, HandlePadAxis},
    {Tool::PadClear, HandlePadClear},   {Tool::WaitPresent, HandleWaitPresent},
    {Tool::WaitFrame, HandleWaitFrame}, {Tool::WaitPhase, HandleWaitPhase},
    {Tool::WaitEvent, HandleWaitEvent}, {Tool::Watch, HandleWatch},
    {Tool::Unknown, HandleUnknown},
};

bool WriteAll(Kyty::Agent::LocalTransport::Connection* connection, const std::string& line)
{
	std::string payload = line;
	payload.push_back('\n');
	return Kyty::Agent::LocalTransport::WriteAll(connection, payload.data(), payload.size()) ==
	       Kyty::Agent::LocalTransport::Result::Ok;
}

bool ReadLine(Kyty::Agent::LocalTransport::Connection* connection, std::string* out)
{
	return Kyty::Agent::LocalTransport::ReadLine(connection, out, Kyty::Agent::kRequestLineMax) ==
	       Kyty::Agent::LocalTransport::Result::Ok;
}

void HandleClient(Kyty::Agent::LocalTransport::Connection* connection)
{
	bool expected = false;
	if (!g_client_busy.compare_exchange_strong(expected, true))
	{
		(void)WriteAll(connection, FormatErr(0, "busy", "only one agent client is supported"));
		Kyty::Agent::LocalTransport::Close(connection);
		return;
	}
	{
		std::lock_guard<std::mutex> lock(g_client_connection_mutex);
		g_client_connection = connection;
	}

	while (!g_stop.load())
	{
		std::string line;
		if (!ReadLine(connection, &line))
		{
			break;
		}
		if (line.empty())
		{
			continue;
		}
		const std::string response = Internal::DispatchLine(line);
		if (!WriteAll(connection, response))
		{
			break;
		}
	}

	{
		std::lock_guard<std::mutex> lock(g_client_connection_mutex);
		if (g_client_connection == connection)
		{
			g_client_connection = nullptr;
		}
		Kyty::Agent::LocalTransport::Close(connection);
	}
	g_client_busy.store(false);
}

void ServerThread(void* /*arg*/)
{
	while (!g_stop.load())
	{
		Kyty::Agent::LocalTransport::Connection connection {};
		const auto result = Kyty::Agent::LocalTransport::Accept(&g_listener, &connection);
		if (result != Kyty::Agent::LocalTransport::Result::Ok)
		{
			if (g_stop.load())
			{
				break;
			}
			Core::Thread::Sleep(10);
			continue;
		}
		if (g_stop.load())
		{
			Kyty::Agent::LocalTransport::Close(&connection);
			break;
		}
		HandleClient(&connection);
	}
}

} // namespace

namespace Internal {

std::string DispatchRequest(const Request& req)
{
	for (const auto& entry: kHandlers)
	{
		if (entry.tool == req.kind)
		{
			return entry.handler(req);
		}
	}
	return HandleUnknown(req);
}

std::string DispatchLine(const std::string& line)
{
	if (line.find('\0') != std::string::npos)
	{
		return FormatErr(0, "malformed", "request contains NUL");
	}
	Request   req {};
	ErrorInfo error {};
	if (!ParseRequestLine(line.c_str(), &req, &error))
	{
		return FormatErr(0, error.code.c_str(), error.message.c_str());
	}
	return DispatchRequest(req);
}

} // namespace Internal

bool StartFromEnv()
{
	if (g_active.load())
	{
		return true;
	}

	const char* endpoint = std::getenv("KYTY_AGENT_ENDPOINT");
	if (endpoint == nullptr || endpoint[0] == '\0')
	{
		return true;
	}
	if (!Kyty::Agent::LocalTransport::IsValidEndpoint(endpoint))
	{
		KYTY_LOG_WARN("KYTY_AGENT_ENDPOINT is not a valid %s endpoint\n",
		             Kyty::Agent::LocalTransport::EndpointKind());
		EventRing::Instance().Push(EventKind::Error, "invalid_endpoint", Kyty::Agent::LocalTransport::EndpointKind());
		return false;
	}

	g_stop.store(false);
	g_start_ms = SteadyMs();
	const auto listen_result = Kyty::Agent::LocalTransport::Listen(&g_listener, endpoint);
	if (listen_result != Kyty::Agent::LocalTransport::Result::Ok)
	{
		KYTY_LOG_ERROR("KYTY_AGENT failed to listen on %s: %s\n", endpoint,
		             Kyty::Agent::LocalTransport::ResultName(listen_result));
		EventRing::Instance().Push(EventKind::Error, "listen_failed", Kyty::Agent::LocalTransport::ResultName(listen_result));
		return false;
	}

	Libs::Graphics::WindowSetPresentCallback(HandleScheduledPadPresent);
	Libs::Graphics::WindowPresentStats present_stats {};
	if (Libs::Graphics::WindowGetPresentStats(&present_stats))
	{
		Libs::Controller::AgentPadUpdatePresentWatermark(present_stats.present);
	}
	g_thread = new Core::Thread(ServerThread, nullptr);
	g_active.store(true);
	EventRing::Instance().Push(EventKind::Info, "agent_start", Kyty::Agent::LocalTransport::EndpointKind());
	KYTY_LOG_DEBUG( "KYTY_AGENT listening on %s\n", endpoint);
	return true;
}

void Stop()
{
	if (!g_active.load())
	{
		return;
	}
	Libs::Graphics::WindowSetPresentCallback(nullptr);
	g_stop.store(true);
	Kyty::Agent::LocalTransport::Interrupt(&g_listener);
	{
		std::lock_guard<std::mutex> lock(g_client_connection_mutex);
		if (g_client_connection != nullptr)
		{
			Kyty::Agent::LocalTransport::Interrupt(g_client_connection);
		}
	}
	if (g_thread != nullptr)
	{
		g_thread->Join();
		delete g_thread;
		g_thread = nullptr;
	}
	Kyty::Agent::LocalTransport::Close(&g_listener);
	Libs::Controller::AgentPadClear();
	g_active.store(false);
	g_client_busy.store(false);
	EventRing::Instance().Push(EventKind::Info, "agent_stop", "");
}

bool Active()
{
	return g_active.load();
}

} // namespace Kyty::Emulator::Agent

#endif // KYTY_EMU_ENABLED
