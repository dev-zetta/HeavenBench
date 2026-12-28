/*
 * HeavenBench — Application lifetime, startup and GPU/driver identity
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"
#include "app/app_build_info.h"
#include "app/window_resolutions.h"

namespace heaven {

namespace {

constexpr const char* kConfigFileName = "config.json";

} // namespace

Application::Application(BenchConfig config, RuntimePaths runtime_paths,
            std::string config_path, VisualCaptureOptions capture,
            MicroprofileOptions microprofile, std::optional<std::filesystem::path> executable)
    : config_(std::move(config)),
      runtime_paths_(std::move(runtime_paths)),
      capture_(std::move(capture)), microprofile_(std::move(microprofile)) {
    input_response_executable_ = std::move(executable);
    profile::set_recorder(&micro_recorder_);
    micro_recorder_.set_thread_name("Main");
    config_ui_.current_config_name =
        config_path.empty() ? std::string(kConfigFileName) : std::move(config_path);
}

// Deterministic teardown: stop the Music_Player here, in the destructor
// BODY, so it runs before ANY member is destroyed — in particular before
// window_ (declared first, so destroyed last) runs SDL_Quit() in its
// destructor (rhi.cpp). stop() pauses the callback, closes the audio
// device, and joins the music thread, so no SDL audio callback can fire
// against a torn-down SDL or a freed PCM buffer. It is idempotent
// and safe when start() was a no-op or was never reached (init failure).
Application::~Application() {
    if (panel_snapshot_future_.valid()) panel_snapshot_future_.wait();
    if (music_player_) music_player_->stop();
    gpu_clock_telemetry_.reset();
    // Producer callbacks borrow the recorder. Drain the backend before
    // removing that recorder, including error and interrupted-load paths.
    backend_.reset();
    micro_writer_.wait();
    profile::set_recorder(nullptr);
}

int Application::run() {
    if (microprofile_.output_base) {
        micro_recorder_.begin_capture(std::numeric_limits<uint64_t>::max());
        update_microprofile_metadata("startup");
    }
    if (auto r = init(); !r) {
        if (microprofile_.output_base) save_microprofile(*microprofile_.output_base + ".startup");
        if (exit_requested_) return 0;
        std::fprintf(stderr, "Initialization failed: %s\n", r.error().message.c_str());
        return 1;
    }

    if (microprofile_.output_base) {
        bench_->set_microprofile_recording(true);
        if (microprofile_.visible) overlay_ui_.set_microprofiler_open(true);
    }

    stats_.reset_frame_clock();
    if (input_response_path_) {
        input_response_ = std::make_unique<InputResponseRecorder>();
        input_response_->set_initial_state(overlay_ui_.microprofiler_open(), camera_.yaw, camera_.pitch);
        input_response_initial_settings_ = serialize_config(config_);
        if (input_response_executable_) {
            const auto digest = sha256_file(*input_response_executable_);
            if (digest) input_response_executable_sha256_ = *digest;
        }
        std::printf("Software input response recording: %s (not display latency)\n",
            input_response_path_->string().c_str());
    }
    main_loop();
    if (input_response_ && !save_input_response()) return 1;

    if (microprofile_.output_base && !microprofile_finished_) {
        // Shutdown may overtake the startup export on short/cancelled runs.
        // Join its worker here, outside the interactive render loop.
        micro_writer_.wait();
        const auto export_status = micro_writer_.status();
        if (export_status.state == profile::ReportState::Error) {
            microprofile_export_error_ = true;
            microprofile_export_error_message_ = export_status.error;
        }
        save_microprofile(*microprofile_.output_base + (microprofile_runtime_started_ ? "" : ".startup"));
        microprofile_finished_ = true;
    }
    micro_writer_.wait();
    if (micro_writer_.status().state == profile::ReportState::Error || microprofile_export_error_) {
        const auto message = microprofile_export_error_message_.empty()
            ? micro_writer_.status().error : microprofile_export_error_message_;
        std::fprintf(stderr, "Microprofile export failed: %s\n", message.c_str());
        return 1;
    }

    if (retired_reload_error_) {
        std::fprintf(stderr, "%s\n", retired_reload_error_->message.c_str());
        return 1;
    }

    if (capture_.output) {
        if (!capture_finished_) {
            std::fprintf(stderr, "Capture interrupted before completion\n");
            return 1;
        }
        return 0;
    }

    if (capture_.profile_output && !profile_finished_) {
        std::fprintf(stderr, "Profile interrupted before completion\n");
        return 1;
    }

    stats_.print_results();
    print_texture_stats();

    return 0;
}

GpuRaw Application::active_gpu_raw() const {
    GpuRaw raw;
    raw.model_name = active_gpu_info_.model_name;
    raw.vram_mb = active_gpu_info_.vram_mb;
    raw.driver_name = active_gpu_info_.driver_name;
    raw.driver_version = active_gpu_info_.driver_version;
    raw.driver_info = active_gpu_info_.driver_info;
    raw.driver_check_summary = active_driver_check_.summary;
    raw.driver_check_recommendation = active_driver_check_.recommendation;
    return raw;
}

void Application::check_active_graphics_driver() {
    DriverPlatform platform = DriverPlatform::Other;
#ifdef _WIN32
    platform = DriverPlatform::Windows;
#elif defined(__linux__) && !defined(__ANDROID__)
    platform = DriverPlatform::Linux;
#endif
    active_driver_check_ = check_graphics_driver({
        platform, active_gpu_info_.driver_family,
        active_gpu_info_.driver_version, backend_->render_api_name()});
    const std::string description = std::format(
        "{} | {} | {} | {}", active_gpu_name_, backend_->render_api_name(),
        clean_text_field(active_gpu_info_.driver_name, "Unknown driver"),
        clean_text_field(active_gpu_info_.driver_version, "Version unavailable"));
    overlay_ui_.set_driver_check(active_driver_check_, description);
    std::fprintf(stderr, "Graphics driver: %s\nDriver check: %s\n%s\n%s\n",
                 description.c_str(), active_driver_check_.summary.c_str(),
                 active_driver_check_.recommendation.c_str(),
                 active_driver_check_.help_url.c_str());
}

Result<void> Application::init() {
    profile::Scope scope("Initialize application", "Loading");
    ScopedStartupTimer startup_total("total init");
    std::optional<RenderTestSceneDefinition> test_definition;
    const bool procedural_test = !config_.render_test_scene.empty() &&
        !render_test_scene_uses_assets(config_.render_test_scene);
    std::printf("Using %s backend\n", std::string(to_string(config_.graphics_api)).c_str());

    // Construct the one logical asset context before any consumer. The
    // renderer, loading screen, material/scene loaders, music, and camera
    // loaders all borrow these same application-owned objects.
    {
        ScopedStartupTimer timer("asset context");
        auto asset_fs = procedural_test
            ? AssetFileSystem::create_memory("render-test-assets")
            : AssetFileSystem::open(config_.data_dir);
        if (!asset_fs) return std::unexpected(asset_fs.error());
        assets_ = std::move(*asset_fs);
        const TextureSetSummary& textures =
            assets_->texture_set_summary();
        config_ui_.texture_set_available = textures.available;
        config_ui_.texture_original_gpu_bytes =
            textures.original_gpu_bytes;
        config_ui_.texture_2k_gpu_bytes = textures.high_2k_gpu_bytes;
        config_ui_.texture_4k_gpu_bytes = textures.ultra_4k_gpu_bytes;
        std::printf(
            "Texture quality: requested=%s archive=%s variants=%llu "
            "estimated_gpu_bytes(original=%llu,2k=%llu,4k=%llu)\n",
            std::string(texture_quality_id(config_.texture_quality)).c_str(),
            textures.available ? "schema-v2" : "original-only",
            static_cast<unsigned long long>(textures.texture_count),
            static_cast<unsigned long long>(textures.original_gpu_bytes),
            static_cast<unsigned long long>(textures.high_2k_gpu_bytes),
            static_cast<unsigned long long>(textures.ultra_4k_gpu_bytes));
        auto resolver = PathResolver::create(assets_->data_root());
        if (!resolver) return std::unexpected(resolver.error());
        paths_ = std::move(*resolver);
        if (procedural_test) {
            auto definition = make_render_test_scene(config_.render_test_scene);
            if (!definition) return std::unexpected(definition.error());
            if (auto mounted = mount_render_test_scene_assets(*definition, *assets_); !mounted)
                return std::unexpected(mounted.error());
            test_definition = std::move(*definition);
        }
        if (!procedural_test && config_.features.ground_relief) {
            auto generated = ensure_ground_height(*paths_, *assets_);
            if (!generated) {
                std::fprintf(
                    stderr,
                    "Ground relief generation failed (normal-map fallback): %s\n",
                    generated.error().message.c_str());
            } else if (generated->has_value()) {
                std::printf("  Generated village ground height in memory\n");
            }
        }
    }

    // Create window for the selected API
    {
        ScopedStartupTimer timer("create window");
        auto win = create_window(
            config_, config_.graphics_api,
            format_application_title(kApplicationBuildInfo));
        if (!win) return std::unexpected(win.error());
        window_ = std::move(*win);
    }

    // Create rendering backend
    {
        ScopedStartupTimer timer("create backend");
        auto backend = create_backend(config_.graphics_api, window_, config_,
            {microprofile_.gpu_diagnostics, microprofile_.shader_ir});
        if (!backend) return std::unexpected(backend.error());
        backend_ = std::move(*backend);
        backend_->set_trace_sink(&micro_recorder_);
        backend_->set_trace_frame_context({0, 0, 0, 0, 0, micro_recorder_.session_id()});
        backend_->set_asset_context(std::cref(*paths_),
                                    std::cref(*assets_));
        active_gpu_info_ = backend_->gpu_info();
        const char* requested_gpu_env = std::getenv("HEAVEN_EXPECT_GPU_ID");
        const char* requested_pci_env = std::getenv("HEAVEN_EXPECT_GPU_PCI");
        const std::string_view requested_gpu = requested_gpu_env ? requested_gpu_env : "";
        const std::string_view requested_pci = requested_pci_env ? requested_pci_env : "";
        if (!requested_gpu.empty() || !requested_pci.empty()) {
            if (backend_->render_api_name() == "Vulkan") {
                const GpuSelectionIdentity active{
                    active_gpu_info_.vendor_id, active_gpu_info_.device_id,
                    {active_gpu_info_.pci_domain, active_gpu_info_.pci_bus,
                     active_gpu_info_.pci_device, active_gpu_info_.pci_function}};
                if (auto error = requested_gpu_error(requested_gpu, requested_pci, active))
                    return std::unexpected(Error{std::move(*error)});
                std::printf("GPU selection verified: %.*s%s%.*s\n",
                    static_cast<int>(requested_gpu.size()), requested_gpu.data(),
                    requested_pci.empty() ? "" : " at ",
                    static_cast<int>(requested_pci.size()), requested_pci.data());
            } else {
                std::fprintf(stderr,
                    "GPU selection: OpenGL numeric/PCI identity verification is unavailable; "
                    "DRI_PRIME remains a preference. Active renderer: %s\n",
                    active_gpu_info_.model_name.c_str());
            }
        }
        active_gpu_name_ =
            clean_text_field(active_gpu_info_.model_name, kUnknownGpu);
        check_active_graphics_driver();
        // Start independent host sensor sampling before scene loading.
        // The backend returns a cached snapshot; it performs no sensor I/O here.
        active_gpu_telemetry_ = backend_->gpu_telemetry();
        active_system_info_ = gather_system_info(host_info_source_, active_gpu_raw());
        if (microprofile_.gpu_diagnostics) {
            auto clocks = profile::discover_xe_clocks({
                active_gpu_info_.vendor_id, active_gpu_info_.device_id,
                active_gpu_info_.pci_domain, active_gpu_info_.pci_bus,
                active_gpu_info_.pci_device, active_gpu_info_.pci_function});
            gpu_clock_telemetry_ = std::make_unique<profile::GpuClockTelemetry>(micro_recorder_, std::move(clocks));
            std::fprintf(stderr, "GPU diagnostics requested: counters and compilation capture may change performance; benchmark tours are unscored.\n");
        }
    }

    std::printf("%s\n", backend_->api_version().c_str());
    std::printf("Renderer: %s\n", backend_->device_name().c_str());
    auto show_loading = [this](std::string_view status) {
        if (backend_) {
            backend_->show_loading_screen(config_.data_dir, status,
                                          window_.width, window_.height);
        }
    };
    show_loading("Starting renderer");
    if (!assets_) return std::unexpected(Error{"Asset context is not initialized"});
    config_.tessellation.cache_file = runtime_paths_.tessellation_cache_file(
        config_.tessellation.cache_file, config_.data_dir, assets_->is_zip());

    // Initialize pipelines
    {
        ScopedStartupTimer timer("init pipelines");
        if (auto r = backend_->init_pipelines(config_); !r)
            return std::unexpected(r.error());
    }
    show_loading("Initializing overlay");

    // Initialise the Dear ImGui / filagui overlay now that the engine and
    // pipelines exist. A failure here is non-fatal: the backend logs the
    // cause and leaves the overlay disabled, and the renderer keeps running
    // without the on-screen status.
    {
        ScopedStartupTimer timer("overlay init");
        backend_->overlay_init(config_);
    }
    show_loading("Resolving assets");

    // Scene and audio initialization require the complete asset context.
    if (!paths_ || !assets_) {
        return std::unexpected(Error{"Asset context is not initialized"});
    }
    const PathResolver& paths = *paths_;
    show_loading("Starting audio");

    // Background music subsystem (Music_Player). Constructed and started
    // here, immediately after the Data_Root resolver is available, so it
    // resolves heaven/heaven.oga against the same Data_Root the scene loads
    // from. start() is non-blocking and returns immediately: all
    // fallible work (resolve, decode, device open under a 5 s timeout)
    // happens on the player's own thread and every failure is a logged
    // diagnostic, so a music problem can never abort init()
    // The render loop never calls into the player — there is no
    // per-frame music coordination, so the frame sequence/count and timing
    // are unchanged. Because the player is an Application
    // member started only here, the run_asset_packer path (which branches
    // before constructing Application) never constructs it.
    if (config_.render_test_scene.empty()) {
        ScopedStartupTimer timer("music start async");
        music_player_ = std::make_unique<MusicPlayer>();
        music_player_->start(config_.music, *paths_,
                             std::cref(*assets_));
    }
    show_loading("Loading materials");

    // Material database
    std::printf("Loading materials from %s...\n", config_.data_dir.c_str());
    show_loading("Loading scene");

    // Scene
    std::printf("Loading scene from %s...\n", config_.data_dir.c_str());
    // Filament has no tessellation shaders, so we subdivide
    // displacement-mapped surfaces on the CPU at load time
    // and cache the results to disk for fast subsequent
    // launches. See engine/cpu_tessellation.cpp.
    const std::string cache_dir = runtime_paths_.tessellation_cache_file(
        config_.tessellation.cache_file, config_.data_dir, assets_->is_zip());
    // Camera collision is built inside the loader from the BASE
    // (pre-tessellation) geometry — see the note in scene_rhi.cpp.

    // The collision radius MUST be larger than the camera's
    // near-clip-plane corner distance, otherwise the camera
    // centre stops `radius` from a wall while the near plane's
    // corners (which reach further out) slice into it — the
    // visible "diagonal clip" when you rotate while touching a
    // surface. The near plane is a rectangle, so its farthest
    // point from the camera is the corner:
    //   corner = near · √(1 + tan²(fovV/2) · (1 + aspect²))
    // For near=0.5, fovV=60°, aspect=16:9 that's ≈ 0.77 m, so
    // we use a radius comfortably above it.
    {
        constexpr float kNear  = 0.5f;
        constexpr float kFovV  = 60.0f;
        const float aspect = safe_aspect(config_.width, config_.height);
        const float t = std::tan(glm::radians(kFovV * 0.5f));
        const float corner = kNear *
            std::sqrt(1.0f + t * t * (1.0f + aspect * aspect));
        // 25 cm margin past the near-plane corner so the whole
        // frustum slab stays clear of the surface.
        camera_collision_.set_radius(corner + 0.25f);
    }
    {
        ScopedStartupTimer timer("scene load + tessellation");
        if (test_definition) {
            auto test = upload_render_test_scene(std::move(*test_definition), *backend_, config_);
            if (!test) return std::unexpected(test.error());
            scene_ = std::move(test->scene);
            render_test_ = std::move(*test);
            std::printf("Render test scene: %s (%zu objects, %zu lights, %zu emitters)\n",
                        config_.render_test_scene.c_str(), scene_.instances.size(),
                        scene_.lights.size(), scene_.particle_emitters.size());
        } else {
            auto prepared = load_scene_in_background(config_, cache_dir, *paths_, *assets_);
            if (!prepared) return std::unexpected(prepared.error());
            if (auto uploaded = upload_prepared_scene(prepared->scene, config_); !uploaded)
                return std::unexpected(uploaded.error());
            scene_ = std::move(prepared->scene);
            materials_ = std::move(prepared->materials);
            camera_collision_ = std::move(prepared->collision);
        }
    }
    show_loading("Preparing scene");
    if (auto r = prepare_displacement(config_); !r) return std::unexpected(r.error());

    // Apply the requested simulation rate to every cloth body
    // we just loaded. Defaults to 60 Hz; debug builds can pass
    // `--cloth-rate 1` to slow each integration step to 1 s
    // and watch how the cloth deforms.
    {
        ScopedStartupTimer timer("post scene setup");
        for (auto& cloth : scene_.cloths) {
            cloth.sim_hz = config_.cloth_sim_hz;
        }
        if (config_.cloth_sim_hz != 60.0f) {
            std::printf("  Cloth sim rate overridden: %.2f Hz\n",
                        config_.cloth_sim_hz);
        }

        // Hand particle emitters to the backend so it can build the
        // GPU resources for rendering them. No-op for backends that
        // don't override set_particle_emitters.
        backend_->set_particle_emitters(scene_.particle_emitters);

        // Hand authored scene lights (lamp posts, accent lights) to the
        // backend. The backend creates persistent light entities once;
        // we update their position each frame for floating-island
        // groups via update_floating_lights() below.
        backend_->set_scene_lights(scene_.lights);
    }
    show_loading("Loading camera path");

    // Camera path + scene markers for benchmark mode. The camera path is
    // the merged camera_*.track spline; the scene markers come from
    // clip.track and drive the "Scene k+1 / n" progress readout. Either may
    // be unusable (missing/short) — BenchmarkSystem::request_start() refuses
    // in that case and the renderer stays in free-fly mode.
    if (config_.render_test_scene.empty()) {
        if (!assets_) return std::unexpected(Error{"Cannot load camera tracks before the asset context is initialized"});
        const auto& assets = *assets_;
        ScopedStartupTimer timer("camera tracks");
        std::string track_dir = paths.track_dir();
        camera_path_ = load_camera_path(
            track_dir, nullptr, std::cref(assets));
        scene_markers_ = load_scene_markers(
            track_dir, nullptr, std::cref(assets));
    }
    show_loading("Finalizing");
    initialize_capture_camera();

    // Build the run lifecycle state machine. It holds non-owning pointers to
    // the scene markers and the camera path (both members that outlive it)
    // plus a frame-pacing probe backed by the backend, so it can refuse to
    // start when pacing cannot be disabled.
    const SceneMarkers* markers_ptr =
        scene_markers_.has_value() ? &*scene_markers_ : nullptr;
    bench_ = std::make_unique<BenchmarkSystem>(
        markers_ptr, &camera_path_,
        [this] { return backend_->frame_pacing_disabled(); },
        // SystemInfoGatherer: compose the selected GPU captured
        // from the live backend with the host OS platform/CPU info. The
        // backend's GpuInfoRaw and run_info's GpuRaw are distinct types, so
        // their selected-device fields are copied across explicitly.
        [this] {
            return gather_system_info(host_info_source_, active_gpu_raw());
        },
        // SettingsInfoGatherer: the live render-API name plus the
        // display mode assembled from the live drawable extent (rather
        // than merely echoing a requested size the compositor might not
        // have supplied), AA samples, window state, and preset label.
        [this] {
            DisplayRaw display_raw;
            display_raw.width      = window_.width;
            display_raw.height     = window_.height;
            display_raw.aa_samples = config_.quality.msaa_samples;
            display_raw.fullscreen = config_.fullscreen;
            return gather_settings_info(backend_->render_api_name(),
                                        display_raw,
                                        std::string(render_preset_id(
                                            config_.render_preset)));
        });

    // The Working_Configuration starts as a copy of the resolved
    // Active_Configuration (config_). The Options_Panels edit this copy;
    // Reload_Settings only advance into config_ on a Benchmark_Reload, while
    // Live_Settings are written to both immediately (in-ui-configuration
    // Seeded here, once config_ is final, so the first overlay
    // frame seeds its controls from the same values the renderer started with.
    working_config_ = config_;
    bench_->set_presentation_trace_requested(presentation_trace_requested_);
    bench_->set_input_response_requested(input_response_path_.has_value());
    bench_->set_frame_generation_requested(config_.frame_generation != FrameGenerationMode::Off);
    overlay_ui_.set_application_build_info(kApplicationBuildInfo);
    active_gpu_telemetry_ = backend_->gpu_telemetry();
    record_hardware_telemetry();

    // Wire the overlay's per-frame widget builder once. The callback runs
    // inside the backend's render pass (between ImGui NewFrame and Render),
    // so it must not mutate the benchmark system directly — instead it
    // stashes the returned intents into last_intents_, which the main loop
    // applies after render_frame returns.
    // It reads bench_->status() fresh on every invocation and seeds its
    // editable controls from the Working_Configuration snapshot plus the
    // ConfigUiState feedback block (in-ui-configuration).
    backend_->overlay_set_draw([this] {
        profile::Scope scope("Build profiler and application widgets", "UI");
        if (capture_.output || capture_.profile_output) {
            if (microprofile_.visible || overlay_ui_.microprofiler_open()) {
                last_intents_ = overlay_ui_.build_microprofiler();
                overlay_ui_.draw_thermal_warning(debug_sidebar_info());
            }
            if (input_response_) input_response_->set_response_state(
                overlay_ui_.microprofiler_open(), camera_.yaw, camera_.pitch);
            return;
        }
        const auto sidebar_info = debug_sidebar_info();
        overlay_ui_.draw_debug_sidebar(sidebar_info, config_ui_.frame_generation);
        last_intents_ = overlay_ui_.build(bench_->status(), working_config_,
                                          config_ui_);
        overlay_ui_.draw_thermal_warning(sidebar_info);
        if (input_response_) input_response_->set_response_state(
            overlay_ui_.microprofiler_open(), camera_.yaw, camera_.pitch);
    });

    // Populate the overlay's Resolution dropdown from the monitor's
    // supported modes + common windowed sizes (gathered via SDL here so the
    // pure OverlayUI stays SDL-free). Done once at init; the list is static
    // for the window's lifetime.
    overlay_ui_.set_available_resolutions(
        gather_window_resolutions(window_.window));

    // Initial lighting from time-of-day.
    lighting_ = lighting_for_time_of_day(config_.time_of_day);

    // Seed the persistent weather state from the parsed CLI config. The
    // WeatherState constructor clamps and applies config.weather.rain_intensity
    // into the commanded intensity, so the default (medium 0.5) run starts the
    // storm and `--rain-intensity V` starts it at V; `--rain-intensity 0`
    // (or `--no-rain`) restores the clear-weather Shipping_Look.
    weather_ = WeatherState(config_.weather);
    std::printf("Time of day: %.1fh — sun=(%.2f,%.2f,%.2f) sun_intensity=%.0f lux "
                "sky=(%.2f,%.2f,%.2f)\n",
                config_.time_of_day,
                lighting_.sun_color.r, lighting_.sun_color.g, lighting_.sun_color.b,
                lighting_.sun_intensity,
                lighting_.sky_color.r, lighting_.sky_color.g, lighting_.sky_color.b);

    std::printf("\nRendering... (WASD=move, QE=up/down, Right-Mouse(hold)=look, Shift=fast, "
                "ESC=cancel/quit, B=start benchmark)\n");

    // Interactive launch refusals retain free-fly mode; automated one-shot
    // runs must fail instead of waiting indefinitely without a result.
    if (config_.benchmark_mode) {
        if (!request_benchmark_start()) {
            if (const char* exit_once = std::getenv("HEAVEN_BENCHMARK_EXIT");
                exit_once && std::strcmp(exit_once, "0") != 0) {
                return std::unexpected(Error{"Benchmark auto-start refused"});
            }
            std::printf("Benchmark auto-start refused; staying in free-fly mode.\n");
        }
    }

    return {};
}

} // namespace heaven
