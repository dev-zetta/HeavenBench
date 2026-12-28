/*
 * HeavenBench — Application (interactive renderer front end)
 *
 * Owns the SDL window, the IRhiBackend, the loaded scene and every
 * application-level subsystem (overlay UI, benchmark state machine,
 * microprofiler, capture and telemetry). The member functions are
 * implemented across the themed app/application_*.cpp translation units:
 *
 *   application.cpp            lifetime, init(), GPU/driver identity
 *   application_frame.cpp      main_loop() and its per-frame steps
 *   application_loading.cpp    modal loading screen + background loads
 *   application_config.cpp     in-UI configuration + scene rebuild
 *   application_capture.cpp    visual capture / profile sampling
 *   application_telemetry.cpp  microprofiler / input response / sensors
 *   application_benchmark.cpp  benchmark run control + reports
 */
#ifndef HEAVENBENCH_SRC_APP_APPLICATION_H_
#define HEAVENBENCH_SRC_APP_APPLICATION_H_

#include "engine/types.h"
#include "engine/cli_parser.h"
#include "engine/config_file.h"
#include "engine/render_presets.h"
#include "engine/render_test_scene_catalog.h"
#include "engine/render_test_scene.h"
#include "engine/asset_file_system.h"
#include "engine/ground_relief_generator.h"
#include "engine/null_backend.h"
#include "engine/loading_benchmark.h"
#include "engine/staged_scene_load.h"
#include "engine/camera.h"
#include "engine/capture_camera_motion.h"
#include "engine/scene_rhi.h"
#include "engine/material_rhi.h"
#include "engine/path_resolver.h"
#include "engine/runtime_paths.h"
#include "engine/sha256.h"
#include "engine/music_player.h"
#include "engine/surface_displacement_policy.h"
#include "engine/camera_path.h"
#include "engine/camera_collision.h"
#include "engine/tessellation_cache_archive.h"
#include "engine/startup_timer.h"
#include "engine/submission_retry.h"
#include "engine/gpu_selection.h"
#include "rhi/rhi.h"
#include "rhi/filament_util.h"
#include "rhi/overlay/overlay_ui.h"
#include "rhi/overlay/config_controller.h"
#include "benchmark/stats.h"
#include "benchmark/build_info.h"
#include "benchmark/driver_check.h"
#include "benchmark/cpu_benchmark.h"
#include "benchmark/scene_markers.h"
#include "benchmark/run_info.h"
#include "benchmark/benchmark_system.h"
#include "benchmark/result_report.h"
#include "benchmark/microprofiler.h"
#include "benchmark/gpu_clock_telemetry.h"
#include "benchmark/gpu_sensor_profile.h"
#include "benchmark/microprofile_report.h"
#include "benchmark/input_response.h"
#include "json.hpp"

#include <SDL2/SDL.h>
#include <glm/glm.hpp>
#include <SDL2/SDL_vulkan.h>
#ifdef __ANDROID__
#include "engine/preview_frame_pacing.h"
#endif
#if defined(__ANDROID__) || (defined(_WIN32) && HEAVEN_HAS_DLSS)
#include <SDL2/SDL_syswm.h>
#endif
#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <fstream>
#include <memory>
#include <limits>
#include <mutex>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace heaven {

class Application {
public:
    Application(BenchConfig config, RuntimePaths runtime_paths,
                std::string config_path, VisualCaptureOptions capture,
                MicroprofileOptions microprofile, std::optional<std::filesystem::path> executable);
    ~Application();
    int run();

    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

private:
    struct AppRendererEffects;

    struct CpuSceneLoad {
        RhiScene scene;
        RhiMaterialDatabase materials;
        CameraCollision collision;
    };

    // ── Application lifetime, startup and GPU/driver identity (application.cpp) ──
    [[nodiscard]] GpuRaw active_gpu_raw() const;
    void check_active_graphics_driver();
    [[nodiscard]] Result<void> init();

    // ── Microprofiler, input-response and hardware telemetry (application_telemetry.cpp) ──
    bool save_input_response();
    void record_hardware_telemetry();
    void update_microprofile_metadata(std::string_view phase);
    void microprofile_configuration_changed();
    void microprofile_overlay_changed();
    std::filesystem::path microprofile_path(std::string_view requested = {}) const;
    void save_microprofile(const std::filesystem::path& prefix);
    void service_microprofiler();
    [[nodiscard]] nlohmann::json hardware_telemetry_metadata() const;

    // ── Modal loading screen and background scene loading (application_loading.cpp) ──
    void loading_frame(std::string_view text, float progress, bool cancellable = true);
    template<class Work>
    auto loading_task(std::string_view initial_status, Work work) {
        profile::Scope loading_scope("Dispatch and join loading task", "Loading");
        const auto task_context = micro_recorder_.frame_context();
        const auto task_id = ++microprofile_flow_id_;
        micro_recorder_.flow(task_id, profile::FlowPhase::Begin, initial_status, task_context);
        using Output = std::invoke_result_t<Work, const LoadingProgressCallback&>;
        struct Mailbox {
            std::mutex mutex;
            std::string text;
            float fraction = -1.0f;
            std::atomic<bool> cancel = false;
        } mailbox;
        mailbox.text = initial_status;
        const LoadingProgressCallback report = [&](std::string_view text, float fraction) {
            if (mailbox.cancel.load()) throw std::runtime_error("Loading cancelled");
            std::lock_guard lock(mailbox.mutex);
            mailbox.text = text;
            mailbox.fraction = fraction;
        };
        const auto frames_before = loading_frames_;
        auto future = std::async(std::launch::async, [&]() -> Output {
            profile::ContextScope context(micro_recorder_, task_context);
            micro_recorder_.set_thread_name("Scene loader");
            micro_recorder_.flow(task_id, profile::FlowPhase::Step, initial_status, task_context);
            profile::Scope worker_scope("Scene loading worker", "Loading");
            try { return work(report); }
            catch (const std::exception& error) { return std::unexpected(Error{error.what()}); }
            catch (...) { return std::unexpected(Error{"Loading worker failed"}); }
        });
        // Declared after `future`, so it runs first during unwinding: if the UI
        // pump below throws, ask the worker to stop at its next progress report
        // instead of blocking in ~future until the whole scene has loaded.
        struct CancelOnUnwind {
            std::atomic<bool>& cancel;
            ~CancelOnUnwind() { cancel.store(true); }
        } cancel_on_unwind{mailbox.cancel};
        while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            std::string text;
            float fraction;
            {
                std::lock_guard lock(mailbox.mutex);
                text = mailbox.text;
                fraction = mailbox.fraction;
            }
            loading_frame(text, fraction, false);
            if (loading_cancelled_) mailbox.cancel.store(true);
            SDL_Delay(16);
        }
        auto result = future.get(); // Join before borrowed assets/locals can expire.
        micro_recorder_.flow(task_id, profile::FlowPhase::End, initial_status, task_context);
        std::printf("[loading] %.*s: %llu UI frames while CPU worker ran\n",
            static_cast<int>(initial_status.size()), initial_status.data(),
            static_cast<unsigned long long>(loading_frames_ - frames_before));
        if (loading_cancelled_) return Output{std::unexpected(Error{"Loading cancelled"})};
        return result;
    }
    // Loads against the given namespace (not necessarily the active one), so a
    // reload can prepare a new asset root before committing it.
    Result<CpuSceneLoad> load_scene_in_background(const AppConfig& settings,
                                                 const std::string& cache_file,
                                                 const PathResolver& paths,
                                                 const AssetFileSystem& assets);
    Result<void> upload_prepared_scene(RhiScene& scene, const AppConfig& settings);
    GpuMaterial resolve_scene_material(const std::string& mesh_path,
                                       const std::string& surface_name,
                                       const AppConfig& settings);
    Result<void> prepare_displacement(const AppConfig& settings);

    // ── Visual capture, profile sampling and render metadata (application_capture.cpp) ──
    void initialize_capture_camera();
    [[nodiscard]] std::string capture_path() const;
    void finish_capture();
    void append_render_metadata(nlohmann::json& metadata);
    [[nodiscard]] float capture_tour_time() const;
    bool record_profile_frame(const std::string& path, float interval, const FrameTimings& timings);

    // ── Per-frame main loop (application_frame.cpp) ──
    void main_loop();
    void begin_microprofile_runtime_epoch();
    float advance_frame_clock(bool advance_capture);
    void poll_events(bool& running);
#ifdef __ANDROID__
    bool resume_android_surface();
#endif
    bool update_camera_and_playback(float dt);
    void animate_floating_scene(float dt, const glm::vec3& prev_cam_pos);
    void animate_skinned_meshes();
    void simulate_cloth(float dt);
    void prepare_frame_lighting(float dt, bool was_running);
    FrameResult render_scene_frame(const profile::Context& trace_context);
    void record_frame_statistics(const FrameResult& frame_result, bool was_running,
                                 bool& advance_capture, bool& running);
    void apply_overlay_intents(bool& running);
    void service_microprofile_export(bool& running);

    // ── In-UI configuration intents and scene rebuild (application_config.cpp) ──
    void applyConfigIntents();
    [[nodiscard]] std::string runtime_relative_config_path(
            const std::string& path) const;
    void resolve_config_paths_for_ui(OverlayIntents& intents) const;
    [[nodiscard]] Result<void> rebuildFromActiveConfig();

    // ── Benchmark run control, reports and diagnostics (application_benchmark.cpp) ──
    void cancel_active_benchmark();
    bool request_benchmark_start();
    void save_completed_benchmark_report();
    [[nodiscard]] DebugSidebarInfo debug_sidebar_info() const;
    void print_texture_stats() const;
    void report_perf_window();

    // ── State ──
    BenchConfig                    config_;
    RuntimePaths                  runtime_paths_;
    VisualCaptureOptions          capture_;
    MicroprofileOptions           microprofile_;
    profile::Recorder             micro_recorder_;
    profile::ReportWriter         micro_writer_;
    std::unique_ptr<profile::GpuClockTelemetry> gpu_clock_telemetry_;
    uint64_t                      microprofile_attempt_id_ = 0;
    uint64_t                      microprofile_submission_id_ = 0;
    uint64_t                      microprofile_flow_id_ = 0;
    uint64_t                      microprofile_snapshot_ns_ = 0;
    uint64_t                      microprofile_metadata_capture_id_ = 0;
    int                           microprofile_resolution_width_ = 0;
    int                           microprofile_resolution_height_ = 0;
    uint64_t                      microprofile_runtime_begin_ns_ = 0;
    uint64_t                      microprofile_capture_stop_ns_ = 0;
    uint64_t                      microprofile_history_ns_ = 10'000'000'000ull;
    bool                          microprofile_start_requested_ = false;
    bool                          microprofile_runtime_started_ = false;
    bool                          microprofile_scene_ready_ = false;
    bool                          microprofile_finished_ = false;
    bool                          microprofile_export_error_ = false;
    bool                          microprofile_initial_overlay_visible_ = false;
    bool                          microprofile_overlay_mixed_ = false;
    std::string                   microprofile_export_error_message_;
    std::string                   microprofile_feedback_;
    int                           capture_presented_frames_ = 0;
    std::optional<CaptureCameraSample> capture_camera_sample_;
    int                           capture_index_ = 0;
    bool                          capture_requested_ = false;
    bool                          capture_finished_ = false;
    bool                          profile_finished_ = false;
    double                        profile_elapsed_ = 0.0;
    std::vector<float>             profile_intervals_;
    // Compact POD samples recorded during --profile so the measured window
    // does not allocate nlohmann::json nodes per presented frame.
    struct ProfileFrameSample {
        float  interval = 0.0f;
        double camera_ms = 0.0;
        double scene_sync_ms = 0.0;
        double feature_ms = 0.0;
        double render_submit_ms = 0.0;
        double gpu_ms = 0.0;
    };
    std::vector<ProfileFrameSample> profile_samples_;
    // Asset path resolver — owned here (Application is the single owner) and
    // borrowed by collaborators via a non-owning const reference / pointer.
    // std::optional because PathResolver has only a private ctor + static
    // create(); it is assigned once in init() once the Data_Root is known.
    std::optional<PathResolver>    paths_;
    std::optional<AssetFileSystem> assets_;
    WindowHandle                   window_;
    std::unique_ptr<IRhiBackend>   backend_;
    IRhiBackend::GpuInfoRaw        active_gpu_info_;
    DriverCheck                   active_driver_check_;
    IRhiBackend::GpuTelemetry      active_gpu_telemetry_;
    uint64_t                      last_hardware_sample_ns_ = 0;
    uint64_t                      last_hardware_capture_id_ = 0;
    uint64_t                      last_hardware_recorded_sample_ns_ = 0;
    bool                          hardware_sample_seen_ = false;
    std::vector<nlohmann::json>   profile_hardware_samples_;
    uint64_t                      profile_hardware_samples_dropped_ = 0;
    std::string                    active_gpu_name_;
    SystemInfo                     active_system_info_;
    Camera                         camera_;
    // Background music subsystem (Music_Player). Owned here via unique_ptr and
    // started in init() after paths_ is set; stopped in ~Application() before
    // window_/SDL teardown. Declared after window_/backend_ so, even absent the
    // explicit stop() in the destructor body, member-destruction order (reverse
    // of declaration) destroys it — and thus calls its stop() — before window_
    // runs SDL_Quit(). GPU-free, never touched by the render loop.
    std::unique_ptr<MusicPlayer>   music_player_;
    RhiMaterialDatabase            materials_;
    RhiScene                       scene_;
    std::optional<RenderTestScene> render_test_;
    CameraPath                     camera_path_;
    std::optional<SceneMarkers>    scene_markers_;
    // Host OS info source for the benchmark Result_Report's System block
    // (Platform_Description / CPU_Description via uname / sysconf / proc).
    // Declared before bench_ so it outlives the BenchmarkSystem whose
    // SystemInfoGatherer lambda references it (the gatherer runs at run
    // completion, while this app instance is alive).
    LinuxHostInfoSource            host_info_source_;
    std::unique_ptr<BenchmarkSystem> bench_;
    const bool presentation_trace_requested_ = [] {
        const char* value = std::getenv("HEAVEN_FG_PRESENT_TRACE");
        return value && *value;
    }();
    const std::optional<std::filesystem::path> input_response_path_ = []
            () -> std::optional<std::filesystem::path> {
        const char* value = std::getenv("HEAVEN_INPUT_RESPONSE_TRACE");
        return value && *value ? std::optional(std::filesystem::path(value)) : std::nullopt;
    }();
    std::unique_ptr<InputResponseRecorder> input_response_;
    bool input_response_ready_ = false;
    std::string input_response_initial_settings_;
    std::optional<std::filesystem::path> input_response_executable_;
    std::string input_response_executable_sha256_;
    OverlayUI                      overlay_ui_;
    OverlayIntents                 last_intents_;
    // In-UI configuration state. The
    // Working_Configuration is the mutable copy the Options_Panels edit (seeded
    // from config_ in init()); config_ui_ is the feedback block (dirty / error /
    // success / diagnostics) the controller writes and OverlayUI::build() reads.
    BenchConfig                    working_config_;
    std::optional<BenchConfig>     benchmark_config_snapshot_;
    ConfigUiState                  config_ui_;
    std::optional<Error>            retired_reload_error_;
    CameraCollision                camera_collision_;
    bool                           ordinary_scene_collision_enabled_ = true;
    bool                           loading_cancelled_ = false;
    // Set once a reload has retired live resources: Escape no longer cancels
    // (the remaining steps must complete) and a window close only requests a
    // clean exit after the reload finishes.
    bool                           loading_cancel_locked_ = false;
    bool                           loading_paused_ = false;
#ifdef __ANDROID__
    bool                           loading_resume_pending_ = false;
    PreviewFramePacer              preview_pacer_;
#endif
    bool                           exit_requested_ = false;
    uint64_t                       loading_frames_ = 0;
    std::vector<int>               moving_instance_indices_;
    // Per-frame floating-island scratch reused across frames (cleared on
    // scene reload) to avoid rebuilding a std::map and offset vector every
    // frame and to skip redundant light updates when islands are frozen.
    std::map<int, float>           group_offsets_scratch_;
    std::vector<std::pair<int, float>> floating_light_offsets_scratch_;
    std::vector<std::pair<int, float>> last_floating_light_offsets_;
    bool                           mouse_look_ = false;
    double                         render_time_ = 0.0;
    LightingParams                 lighting_;
    // Persistent weather state — the single source of truth for rain
    // intensity, the dry-down transition, and the overcast/wetness mapping.
    // Seeded from config.weather in init(), advanced once per frame in the
    // main loop, and threaded into render_frame so precipitation, surface
    // wetness, the fog override, and overcast lighting all read one state
    // Persists across frames so the dry-down can run.
    WeatherState                   weather_;
    TonemapParams                  tonemap_;
    BenchmarkStats                 stats_;
    FrameTimings                   latest_frame_timings_{};
    SubmissionRetryDelay           submission_retry_;
    CpuBenchmarkMetrics            cpu_metrics_{};
    CpuStressMetrics               cpu_stress_metrics_{};
    // Per-frame wall-clock deltas recorded over the active benchmark run, used
    // for the performance-window summary. Populated only while the
    // run drives the authored camera path and consumed by report_perf_window()
    // when the run completes.
    std::vector<float>             perf_frame_times_;
    FrameTimings                   perf_timing_sum_{};
    uint64_t                       perf_timing_samples_ = 0;
    double                         perf_gpu_ms_sum_ = 0.0;
    uint64_t                       perf_gpu_samples_ = 0;
    // Microprofiler panel snapshot being built on a worker (see
    // service_microprofiler). Declared last so it is destroyed (joined)
    // before the recorder and other members it reads.
    std::future<std::shared_ptr<const profile::Snapshot>> panel_snapshot_future_;
    // Authored render-test material bindings for trace metadata; resolving
    // every surface is expensive, so it is computed once per loaded scene.
    std::optional<nlohmann::json>  authored_material_bindings_;
};

} // namespace heaven

#endif // HEAVENBENCH_SRC_APP_APPLICATION_H_
