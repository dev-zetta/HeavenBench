/*
 * HeavenBench — Benchmark run control, reports and diagnostics
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"
#include "app/app_build_info.h"

namespace heaven {

void Application::cancel_active_benchmark() {
    submission_retry_.reset();
    if (bench_) bench_->cancel();
    benchmark_config_snapshot_.reset();
    perf_frame_times_.clear();
    perf_timing_sum_ = {};
    perf_timing_samples_ = 0;
    perf_gpu_ms_sum_ = 0.0;
    perf_gpu_samples_ = 0;
}

bool Application::request_benchmark_start() {
    submission_retry_.reset();
    if (!config_.render_test_scene.empty()) return false;
    if (!bench_ || bench_->state() != BenchmarkState::Idle) return false;
    bench_->set_microprofile_recording(micro_recorder_.active());
    profile::Scope cpu_score_scope("CPU benchmark preparation", "Benchmark");
    bench_->set_gpu_diagnostics_requested(microprofile_.gpu_diagnostics);
    if (window_.width != config_.width ||
        window_.height != config_.height) {
        std::fprintf(
            stderr,
            "Benchmark start refused: configured resolution is %dx%d, "
            "but the live drawable is %dx%d. Use a display mode "
            "and scaling configuration that can provide the requested "
            "pixel extent.\n",
            config_.width, config_.height,
            window_.width, window_.height);
        return false;
    }
    loading_cancelled_ = false;
    std::printf("\n=== CPU Benchmark Phase ===\n");
    const std::string cache_dir =
        runtime_paths_.user_directory()
            ? runtime_paths_.tessellation_cache_file(
                  config_.tessellation.cache_file, config_.data_dir,
                  assets_ && assets_->is_zip())
            : (paths_ ? paths_->cache_dir() : std::string{});
    const auto assets_ref = assets_
        ? AssetFileSystemRef{std::cref(*assets_)} : std::nullopt;
    // Run the CPU phases on a worker via loading_task so SDL events keep
    // pumping and the compositor does not flag the window as unresponsive.
    auto measured = loading_task("Benchmarking CPU",
        [this, &cache_dir, assets_ref](const LoadingProgressCallback& progress) {
            return run_cpu_benchmark(
                config_, materials_, cache_dir, camera_path_, 3.0,
                assets_ref, progress);
        });
    if (!measured) {
        std::fprintf(stderr, "CPU benchmark failed: %s\n",
                     measured.error().message.c_str());
        return false;
    }
    cpu_metrics_ = *measured;
    bench_->set_cpu_benchmark_metrics(cpu_metrics_);
    std::printf(
        "CPU: %.1f updates/s | avg %.3f ms | p95 %.3f ms | "
        "p99 %.3f ms | score %.0f\n",
        cpu_metrics_.updates_per_second,
        cpu_metrics_.timing.average_ms,
        cpu_metrics_.timing.p95_ms,
        cpu_metrics_.timing.p99_ms,
        score_from_cpu_rate(cpu_metrics_.updates_per_second));
    if (config_.cpu_stress.enabled) {
        auto stressed = loading_task("CPU Torture: all cores",
            [this, &cache_dir, assets_ref](const LoadingProgressCallback& progress) {
                return run_cpu_stress_benchmark(
                    config_, materials_, cache_dir, camera_path_,
                    assets_ref, progress);
            });
        if (!stressed) {
            std::fprintf(stderr, "CPU stress phase failed: %s\n",
                         stressed.error().message.c_str());
            return false;
        }
        cpu_stress_metrics_ = std::move(*stressed);
        bench_->set_cpu_stress_metrics(cpu_stress_metrics_);
        std::printf(
            "CPU stress: %d workers | %.1f aggregate updates/s | %.1f s\n",
            cpu_stress_metrics_.workers,
            cpu_stress_metrics_.aggregate_updates_per_second,
            cpu_stress_metrics_.duration_seconds);
    }
    bench_->set_presentation_trace_requested(presentation_trace_requested_);
    bench_->set_frame_generation_requested(config_.frame_generation != FrameGenerationMode::Off);
    if (!bench_->request_start()) {
        return false;
    }
    stats_.reset_frame_clock();
    benchmark_config_snapshot_ = config_;
    return true;
}

void Application::save_completed_benchmark_report() {
    if (!benchmark_config_snapshot_) {
        std::fprintf(
            stderr,
            "[benchmark] Result export skipped: start configuration is "
            "unavailable\n");
        return;
    }

    bench_->set_renderer_feature_stats(backend_->renderer_feature_stats());
    const BenchmarkStatus completed = bench_->status();
    if (!completed.has_result ||
        completed.state != BenchmarkState::Complete) {
        return;
    }

    const BenchmarkReportWriteResult report = write_benchmark_report(
        completed.result, *benchmark_config_snapshot_,
        runtime_paths_.results_directory(), kApplicationBuildInfo);
    if (report.success()) {
        std::fprintf(stderr,
                     "[benchmark] JSON result saved: %s\n",
                     report.json_path.string().c_str());
        std::fprintf(stderr,
                     "[benchmark] HTML result saved: %s\n",
                     report.html_path.string().c_str());
    } else {
        for (const std::string& diagnostic : report.diagnostics) {
            std::fprintf(stderr,
                         "[benchmark] Result export failed: %s\n",
                         diagnostic.c_str());
        }
    }
    benchmark_config_snapshot_.reset();
}

DebugSidebarInfo Application::debug_sidebar_info() const {
    DebugSidebarInfo info;

    // Presented-frame rates only: rejected frame-skipper iterations never
    // inflate these values. Stage timings are the latest submitted frame;
    // the completed GPU timestamp can naturally lag by a few frames.
    info.fps = stats_.current_fps();
    info.frame_time_ms = stats_.current_frame_time_ms();
    info.one_percent_low_fps = stats_.current_one_percent_low_fps();
    info.gpu_frame_ms = latest_frame_timings_.gpu_ms;
    info.camera_ms = latest_frame_timings_.camera_ms;
    info.scene_sync_ms = latest_frame_timings_.scene_sync_ms;
    info.feature_ms = latest_frame_timings_.feature_ms;
    info.render_submit_ms = latest_frame_timings_.render_submit_ms;

    info.gpu_name = active_gpu_name_;
    info.gpu_driver = active_gpu_info_.driver_name;
    info.gpu_driver_info = active_gpu_info_.driver_info;
    info.gpu_driver_version = active_gpu_info_.driver_version;
    info.graphics_api = backend_ ? backend_->render_api_name() : std::string{};
    info.graphics_api_version = active_gpu_info_.api_version;
    if (active_gpu_info_.pci_domain >= 0 && active_gpu_info_.pci_bus >= 0 &&
        active_gpu_info_.pci_device >= 0 &&
        active_gpu_info_.pci_function >= 0) {
        info.pci_address = std::format(
            "{:04x}:{:02x}:{:02x}.{:x}", active_gpu_info_.pci_domain,
            active_gpu_info_.pci_bus, active_gpu_info_.pci_device,
            active_gpu_info_.pci_function);
    }
    info.gpu_utilization_percent =
        active_gpu_telemetry_.utilization_percent;
    info.memory_utilization_percent =
        active_gpu_telemetry_.memory_utilization_percent;
    info.process_vram_used_mb =
        active_gpu_telemetry_.process_vram_used_mb;
    info.process_vram_budget_mb =
        active_gpu_telemetry_.process_vram_budget_mb;
    info.device_vram_used_mb =
        active_gpu_telemetry_.device_vram_used_mb;
    info.device_vram_total_mb =
        active_gpu_telemetry_.device_vram_total_mb;
    info.gpu_temperature_c = active_gpu_telemetry_.temperature_c;
    info.gpu_power_w = active_gpu_telemetry_.power_w;
    info.gpu_core_clock_mhz = active_gpu_telemetry_.core_clock_mhz;
    info.gpu_memory_clock_mhz = active_gpu_telemetry_.memory_clock_mhz;
    info.gpu_fan_rpm = active_gpu_telemetry_.fan_rpm;
    info.gpu_vram_temperature_c = active_gpu_telemetry_.vram_temperature_c;
    info.gpu_power_limit_w = active_gpu_telemetry_.power_limit_w;
    info.gpu_temperature_high_c = active_gpu_telemetry_.temperature_high_c;
    info.gpu_temperature_critical_c = active_gpu_telemetry_.temperature_critical_c;
    info.gpu_vram_temperature_high_c = active_gpu_telemetry_.vram_temperature_high_c;
    info.gpu_vram_temperature_critical_c = active_gpu_telemetry_.vram_temperature_critical_c;
    info.gpu_telemetry_sample_monotonic_ns = active_gpu_telemetry_.sample_monotonic_ns;
    const auto sensor_now = profile::Recorder::steady_now_ns();
    if (active_gpu_telemetry_.sample_monotonic_ns > 0 &&
            sensor_now >= active_gpu_telemetry_.sample_monotonic_ns) {
        info.gpu_telemetry_sample_age_seconds = static_cast<double>(
            sensor_now - active_gpu_telemetry_.sample_monotonic_ns) / 1e9;
    }
    info.gpu_telemetry_reason = active_gpu_telemetry_.reason;
    info.gpu_throttle_reason = active_gpu_telemetry_.throttle_reason;

    info.vertices = scene_.total_vertices;
    info.triangles = scene_.total_triangles;
    info.base_vertices = scene_.base_vertices;
    info.base_triangles = scene_.base_triangles;
    info.mesh_count = scene_.gpu_meshes.size();
    info.instance_count = scene_.instances.size();

    if (backend_) {
        const RendererFeatureStats features =
            backend_->renderer_feature_stats();
        info.selected_texture_bytes = features.selected_texture_bytes;
        info.texture_count = features.srgb_textures +
            features.legacy_color_textures +
            features.scalar_textures + features.normal_textures +
            features.hdr_textures;
        info.enabled_render_features = features.enabled_render_features;
        info.total_render_features = features.total_render_features;
        info.msaa_samples = features.msaa_samples;
        info.texture_quality =
            std::string(texture_quality_id(features.texture_quality_active));
    }

    info.width = window_.width;
    info.height = window_.height;
    info.fullscreen = config_.fullscreen;
    info.render_preset = std::string(render_preset_id(config_.render_preset));
    info.platform = active_system_info_.platform;
    info.cpu = active_system_info_.cpu;
    info.application_version = kApplicationBuildInfo.version;
    info.build_architecture = kApplicationBuildInfo.architecture;
    return info;
}

void Application::print_texture_stats() const {
    if (materials_.misses() > 0) {
        std::printf("\nTexture resolution: %d/%d surfaces matched (%.0f%%)\n",
                    materials_.hits(), materials_.hits() + materials_.misses(),
                    100.0f * static_cast<float>(materials_.hits()) /
                        static_cast<float>(materials_.hits() + materials_.misses()));
    }
    if (backend_) {
        const RendererFeatureStats s = backend_->renderer_feature_stats();
        std::printf(
            "Texture quality: requested=%s active=%s hi-res=%llu "
            "original=%llu fallbacks=%llu (missing=%llu unsupported=%llu "
            "invalid/corrupt=%llu) "
            "selected_mip_bytes=%llu max_dimension=%u\n",
            std::string(texture_quality_id(s.texture_quality_requested)).c_str(),
            std::string(texture_quality_id(s.texture_quality_active)).c_str(),
            static_cast<unsigned long long>(s.hires_textures),
            static_cast<unsigned long long>(s.original_textures),
            static_cast<unsigned long long>(s.texture_fallbacks),
            static_cast<unsigned long long>(
                s.texture_missing_variant_fallbacks),
            static_cast<unsigned long long>(
                s.texture_unsupported_format_fallbacks),
            static_cast<unsigned long long>(
                s.texture_invalid_variant_fallbacks),
            static_cast<unsigned long long>(s.selected_texture_bytes),
            s.effective_texture_max_dimension);
    }
}

// Report the camera-path measurement after excluding the warm-up. FPS is
// informational: performance comparisons need a calibrated baseline with
// matching hardware, drivers, output size, and effective settings. Clear
// the series so the next run starts with a fresh measurement window.
void Application::report_perf_window() {
    const PerfWindow w = measure_perf_window(perf_frame_times_);
    perf_frame_times_.clear();

    if (perf_timing_samples_ > 0) {
        const double n = static_cast<double>(perf_timing_samples_);
        std::printf(
            "\n=== Render Stage Timing (presented frames) ===\n"
            "Camera %.3f ms | scene sync %.3f ms | features %.3f ms | "
            "render submission %.3f ms",
            perf_timing_sum_.camera_ms / n,
            perf_timing_sum_.scene_sync_ms / n,
            perf_timing_sum_.feature_ms / n,
            perf_timing_sum_.render_submit_ms / n);
        if (perf_gpu_samples_ > 0) {
            std::printf(" | whole-frame GPU %.3f ms",
                        perf_gpu_ms_sum_ /
                            static_cast<double>(perf_gpu_samples_));
        }
        std::printf("\n");
    }
    perf_timing_sum_ = {};
    perf_timing_samples_ = 0;
    perf_gpu_ms_sum_ = 0.0;
    perf_gpu_samples_ = 0;

    std::printf("\n=== Performance Window%s ===\n"
                "API %s | output %dx%d\n",
                w.valid ? "" : ": INCOMPLETE",
                backend_->render_api_name().c_str(),
                window_.width, window_.height);

    if (!w.valid) {
        std::printf(
            "Measured window %.1f s (warm-up %.1f s, %zu frames) is shorter "
            "than the required %.0f s window after the %.0f s warm-up "
            "period. Run the full --benchmark camera path for a complete "
            "measurement.\n",
            w.window_seconds, w.warmup_seconds, w.frames_in_window,
            kPerfMinWindowSeconds, kPerfWarmupSeconds);
        return;
    }

    std::printf("Mean FPS %.1f over %.1f s window "
                "(warm-up %.1f s, %zu frames).\n",
                w.mean_fps, w.window_seconds, w.warmup_seconds,
                w.frames_in_window);
}

} // namespace heaven
