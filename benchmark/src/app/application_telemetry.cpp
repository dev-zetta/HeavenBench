/*
 * HeavenBench — Microprofiler, input-response and hardware telemetry
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"
#include "app/app_build_info.h"

namespace heaven {

bool Application::save_input_response() {
    if (!input_response_ || !input_response_path_) {
        std::fputs("Software input response export failed: recorder or output path unavailable\n", stderr);
        return false;
    }
    const auto destination = *input_response_path_;
    input_response_->retire_pending("shutdown: completion history not yet published");
    const auto temporary = std::filesystem::path(destination.string() +
        ".tmp." + std::to_string(InputResponseRecorder::now_ns()));
    try {
        auto report = input_response_->report();
        const auto status = backend_->frame_generation_status();
        const auto final_settings = serialize_config(config_);
        report["metadata"] = {
            {"version", HEAVENBENCH_VERSION}, {"architecture", HEAVENBENCH_ARCHITECTURE},
            {"api", backend_->render_api_name()}, {"gpu", active_gpu_name_},
            {"driver", active_gpu_info_.driver_name}, {"driver_version", active_gpu_info_.driver_version},
            {"cpu", active_system_info_.cpu}, {"platform", active_system_info_.platform},
            {"effective_settings_initial", nlohmann::json::parse(input_response_initial_settings_)},
            {"effective_settings_final", nlohmann::json::parse(final_settings)},
            {"settings_changed", input_response_initial_settings_ != final_settings},
            {"frame_generation_requested_final", std::string(frame_generation_mode_id(status.requested))},
            {"frame_generation_effective_final", std::string(frame_generation_mode_id(status.effective))},
            {"frame_generation_reason_final", status.reason}, {"benchmark_score", false}
        };
        auto& identity = report["metadata"]["binary_identity"];
        identity = {{"invoked_path", input_response_executable_ ?
            nlohmann::json(input_response_executable_->string()) : nlohmann::json(nullptr)},
            {"sha256_initial", input_response_executable_sha256_.empty() ?
                nlohmann::json(nullptr) : nlohmann::json(input_response_executable_sha256_)},
            {"sha256_final", nullptr}, {"unchanged", nullptr},
            {"scope", "invoked file bytes; external source/build receipt required; not loaded-image attestation"}};
        if (input_response_executable_) {
            const auto digest = sha256_file(*input_response_executable_);
            if (digest) {
                identity["sha256_final"] = *digest;
                if (!input_response_executable_sha256_.empty())
                    identity["unchanged"] = *digest == input_response_executable_sha256_;
            }
        }
        if (destination.has_parent_path())
            std::filesystem::create_directories(destination.parent_path());
        std::ofstream output;
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output.open(temporary, std::ios::binary | std::ios::trunc);
        output << report.dump(2) << '\n';
        output.close();
        std::filesystem::rename(temporary, destination);
        std::printf("Software input response saved: %s\n", destination.string().c_str());
        return true;
    } catch (const std::exception& error) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        std::fprintf(stderr, "Software input response export failed: %s\n", error.what());
        return false;
    }
}

void Application::record_hardware_telemetry() {
    if (!micro_recorder_.active()) return;
    if (micro_recorder_.session_id() == last_hardware_capture_id_ &&
            active_gpu_telemetry_.sample_monotonic_ns == last_hardware_recorded_sample_ns_) return;
    profile::record_gpu_sensor_sample(micro_recorder_, active_gpu_telemetry_);
    last_hardware_capture_id_ = micro_recorder_.session_id();
    last_hardware_recorded_sample_ns_ = active_gpu_telemetry_.sample_monotonic_ns;
}

void Application::update_microprofile_metadata(std::string_view phase) {
    // Include unavailable observations in every capture, including startup
    // and sub-second sessions before the ordinary statistics tick fires.
    record_hardware_telemetry();
    if (microprofile_metadata_capture_id_ != micro_recorder_.session_id()) {
        microprofile_metadata_capture_id_ = micro_recorder_.session_id();
        microprofile_resolution_width_ = window_.width;
        microprofile_resolution_height_ = window_.height;
        microprofile_initial_overlay_visible_ = overlay_ui_.microprofiler_open();
        microprofile_overlay_mixed_ = false;
        micro_recorder_.set_metadata("effective_settings", serialize_config(config_));
        micro_recorder_.set_metadata("settings_mixed", "false");
        micro_recorder_.set_metadata("overlay_visible", microprofile_initial_overlay_visible_ ? "true" : "false");
        micro_recorder_.set_metadata("camera_start", nlohmann::json{
            camera_.position.x, camera_.position.y, camera_.position.z,
            camera_.yaw, camera_.pitch, camera_.fov}.dump());
        micro_recorder_.set_metadata("resolution", std::to_string(window_.width) + "x" + std::to_string(window_.height));
    }
    micro_recorder_.set_metadata("phase", std::string(phase));
    micro_recorder_.set_metadata("gpu_diagnostics_requested", microprofile_.gpu_diagnostics ? "true" : "false");
    micro_recorder_.set_metadata("gpu_shader_ir_requested", microprofile_.shader_ir ? "true" : "false");
    micro_recorder_.set_metadata("gpu_diagnostics_comparability",
        microprofile_.gpu_diagnostics ? "diagnostic pipeline flags and counters may change performance" : "ordinary pipelines");
    micro_recorder_.set_metadata("application_version", HEAVENBENCH_VERSION);
    micro_recorder_.set_metadata("architecture", HEAVENBENCH_ARCHITECTURE);
    micro_recorder_.set_metadata("benchmark_score", "false");
    micro_recorder_.set_metadata("application_overlay", capture_.output || capture_.profile_output
        ? "capture: profiler only or hidden" : "application controls");
    microprofile_overlay_changed();
    if (microprofile_overlay_mixed_) micro_recorder_.set_metadata("overlay_visible_final",
        overlay_ui_.microprofiler_open() ? "true" : "false");
    micro_recorder_.set_metadata("cpu", active_system_info_.cpu);
    micro_recorder_.set_metadata("platform", active_system_info_.platform);
    micro_recorder_.set_metadata("camera_end", nlohmann::json{
        camera_.position.x, camera_.position.y, camera_.position.z,
        camera_.yaw, camera_.pitch, camera_.fov}.dump());
    if (backend_) {
        nlohmann::json rendering;
        append_render_metadata(rendering);
        micro_recorder_.set_metadata("rendering", rendering.dump());
        micro_recorder_.set_metadata("api", backend_->render_api_name());
        micro_recorder_.set_metadata("gpu", active_gpu_name_);
        micro_recorder_.set_metadata("driver", active_gpu_info_.driver_name);
        micro_recorder_.set_metadata("driver_version", active_gpu_info_.driver_version);
        const auto capability = backend_->trace_capabilities();
        micro_recorder_.set_metadata("gpu_timestamps", capability.hardware_timestamps ? "hardware" : "unavailable");
        micro_recorder_.set_metadata("gpu_timing_reason", capability.reason);
        micro_recorder_.set_metadata("gpu_timer_backend", capability.backend);
        micro_recorder_.set_metadata("gpu_timestamp_valid_bits", std::to_string(capability.timestamp_valid_bits));
        micro_recorder_.set_metadata("gpu_timestamp_period_ns", std::to_string(capability.timestamp_period_ns));
        micro_recorder_.set_metadata("gpu_diagnostics", nlohmann::json{
            {"requested", microprofile_.gpu_diagnostics},
            {"pipeline_statistics_supported", capability.pipeline_statistics_supported},
            {"pipeline_statistics_enabled", capability.pipeline_statistics_enabled},
            {"pipeline_statistics_reason", capability.pipeline_statistics_reason},
            {"executable_properties_supported", capability.executable_properties_supported},
            {"executable_info_supported", capability.executable_info_supported},
            {"executable_info_enabled", capability.executable_info_enabled},
            {"executable_info_reason", capability.executable_info_reason},
            {"internal_representations_requested", microprofile_.shader_ir},
            {"internal_representations_enabled", capability.internal_representations_enabled},
            {"runtime_performance_query_counters", "not implemented; driver compile statistics are not runtime cache or occupancy counters"}
        }.dump());
        micro_recorder_.set_metadata("gpu_pass_limit", "256");
        micro_recorder_.set_metadata("gpu_unresolved_frame_limit", "16");
        micro_recorder_.set_metadata("gpu_clock", "frame-relative; uncalibrated with CPU");
    }
}

void Application::microprofile_configuration_changed() {
    if (!micro_recorder_.active()) return;
    micro_recorder_.set_metadata("settings_mixed", "true");
    micro_recorder_.set_metadata("effective_settings_final", serialize_config(config_));
    micro_recorder_.set_metadata("resolution_final", std::to_string(window_.width) + "x" + std::to_string(window_.height));
    micro_recorder_.counter("Effective settings changed", 1, "Configuration");
}

void Application::microprofile_overlay_changed() {
    if (!micro_recorder_.active() || microprofile_overlay_mixed_ ||
        microprofile_metadata_capture_id_ != micro_recorder_.session_id() ||
        microprofile_initial_overlay_visible_ == overlay_ui_.microprofiler_open()) return;
    microprofile_overlay_mixed_ = true;
    micro_recorder_.set_metadata("settings_mixed", "true");
    micro_recorder_.set_metadata("overlay_visible_final", overlay_ui_.microprofiler_open() ? "true" : "false");
    micro_recorder_.counter("Profiler visibility changed", 1, "Configuration");
}

std::filesystem::path Application::microprofile_path(std::string_view requested) const {
    const auto directory = runtime_paths_.user_directory().value_or(std::filesystem::path(".")) / "profiles";
    if (!requested.empty()) {
        const std::filesystem::path path(requested);
        return path.is_absolute() ? path : directory / path;
    }
    return directory / ("capture-" + std::to_string(profile::Recorder::steady_now_ns()));
}

void Application::save_microprofile(const std::filesystem::path& prefix) {
    micro_recorder_.set_active(false);
    if (bench_) bench_->set_microprofile_recording(false);
    if (backend_) {
        auto context = micro_recorder_.frame_context();
        context.capture_id = micro_recorder_.session_id();
        backend_->set_trace_frame_context(context);
    }
    update_microprofile_metadata(microprofile_runtime_started_ ? "runtime" : "startup");
    if (!micro_writer_.submit(micro_recorder_.snapshot(), prefix)) {
        microprofile_export_error_ = true;
        microprofile_export_error_message_ = "export worker is busy";
        microprofile_feedback_ = "Microprofile export is busy; capture retained in memory";
    } else {
        microprofile_feedback_ = "Saving " + prefix.string();
        std::printf("Microprofile export: %s.{json,html}\n", prefix.string().c_str());
    }
}

void Application::service_microprofiler() {
    const auto& intents = last_intents_.microprofile;
    microprofile_overlay_changed();
    if (intents.start) {
        microprofile_start_requested_ = true;
        microprofile_history_ns_ = static_cast<uint64_t>(intents.duration_seconds * 1e9);
    }
    if (intents.stop) micro_recorder_.set_active(false);
    if (bench_) bench_->set_microprofile_recording(micro_recorder_.active());
    overlay_ui_.set_microprofiler_recording(micro_recorder_.active());
    if (intents.save) {
        // Export the displayed snapshot by shared ownership (no deep copy).
        auto snapshot = intents.snapshot ? intents.snapshot
            : std::make_shared<const profile::Snapshot>(micro_recorder_.snapshot());
        const auto prefix = microprofile_path(intents.output_base);
        if (micro_writer_.submit(std::move(snapshot), prefix)) microprofile_feedback_ = "Saving " + prefix.string();
        else microprofile_feedback_ = "Export busy; previous capture is still being saved";
    }
    // Publish a panel snapshot built on a worker. Recorder::snapshot() copies
    // and sorts up to the full ring storage and builds labels; doing that on
    // the render thread every 250 ms caused visible hitches. Producers only
    // contend on their ring mutex while it is copied.
    if (panel_snapshot_future_.valid() &&
        panel_snapshot_future_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto snapshot = panel_snapshot_future_.get();
        if (overlay_ui_.microprofiler_open())
            overlay_ui_.set_microprofiler_snapshot(std::move(snapshot), microprofile_feedback_);
    }
    const auto now = profile::Recorder::steady_now_ns();
    if (overlay_ui_.microprofiler_open() && !panel_snapshot_future_.valid() &&
        now - microprofile_snapshot_ns_ >= 250'000'000ull) {
        profile::Scope scope("Profiler snapshot", "Profiler");
        microprofile_snapshot_ns_ = now;
        update_microprofile_metadata("runtime");
        const auto status = micro_writer_.status();
        if (status.state == profile::ReportState::Complete) microprofile_feedback_ = "Saved " + status.prefix;
        else if (status.state == profile::ReportState::Error) microprofile_feedback_ = status.error;
        else if (status.state == profile::ReportState::Writing)
            microprofile_feedback_ = "Saving " + std::to_string(static_cast<int>(status.progress * 100.0f)) + "%";
        panel_snapshot_future_ = std::async(std::launch::async, [this] {
            return std::make_shared<const profile::Snapshot>(micro_recorder_.snapshot());
        });
    }
}

nlohmann::json Application::hardware_telemetry_metadata() const {
    const auto metric = [](double value) -> nlohmann::json {
        return std::isfinite(value) && value >= 0.0
            ? nlohmann::json(value) : nlohmann::json(nullptr);
    };
    const auto& sensor = active_gpu_telemetry_;
    return {
        {"mode", "read-only sysfs worker, up to 1 Hz; observation can affect performance"},
        {"clock", "host monotonic observations, not GPU clock calibration"},
        {"sample_monotonic_ns", sensor.sample_monotonic_ns},
        {"available", sensor.available}, {"reason", sensor.reason},
        {"gpu_temperature_c", metric(sensor.temperature_c)},
        {"vram_temperature_c", metric(sensor.vram_temperature_c)},
        {"gpu_high_c", metric(sensor.temperature_high_c)},
        {"gpu_critical_c", metric(sensor.temperature_critical_c)},
        {"vram_high_c", metric(sensor.vram_temperature_high_c)},
        {"vram_critical_c", metric(sensor.vram_temperature_critical_c)},
        {"power_w", metric(sensor.power_w)}, {"power_limit_w", metric(sensor.power_limit_w)},
        {"graphics_clock_mhz", metric(sensor.core_clock_mhz)},
        {"memory_clock_mhz", metric(sensor.memory_clock_mhz)},
        {"fan_rpm", metric(sensor.fan_rpm)},
        {"utilization_percent", metric(sensor.utilization_percent)},
        {"memory_utilization_percent", metric(sensor.memory_utilization_percent)},
        {"device_vram_used_mb", metric(sensor.device_vram_used_mb)},
        {"device_vram_total_mb", metric(sensor.device_vram_total_mb)},
        {"throttle_reason", sensor.throttle_reason.empty()
            ? nlohmann::json(nullptr) : nlohmann::json(sensor.throttle_reason)}
    };
}

} // namespace heaven
