/*
 * HeavenBench — In-UI configuration intents and scene rebuild
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"
#include "app/window_resolutions.h"

namespace heaven {

// Concrete RendererEffects over the live renderer subsystems
// (in-ui-configuration). The configuration controller drives these
// when a Live_Setting changes or a Benchmark_Reload is requested; each method
// forwards to a subsystem the Application already owns. Nested so it can reach
// the Application's private members directly.
struct Application::AppRendererEffects final : RendererEffects {
    Application& app;
    explicit AppRendererEffects(Application& a) : app(a) {}

    // Live feature toggle → the supported runtime feature API. An unmatched
    // name is a safe no-op inside the backend.
    void set_feature_enabled(const char* name, bool on) override {
        if (app.backend_) app.backend_->set_feature_enabled(name, on);
    }

    // Apply a single non-feature Live_Setting. The controller has already
    // written the new value into `active` (== config_). Most settings are
    // consumed directly from that application-owned object; physical-camera
    // controls are explicitly forwarded because the backend owns a separate
    // startup configuration copy.
    void apply_live(SettingId id, const BenchConfig& active) override {
        switch (id) {
            case SettingId::VariableRateShading:
                if (app.backend_) app.backend_->set_variable_rate_shading(active.variable_rate_shading);
                break;
            case SettingId::FrameGeneration:
                if (app.backend_) app.backend_->request_frame_generation(active.frame_generation);
                if (app.bench_) app.bench_->set_frame_generation_requested(
                    active.frame_generation != FrameGenerationMode::Off);
                break;
            case SettingId::PhysicalCameraEnabled:
            case SettingId::CameraAperture:
            case SettingId::CameraShutter:
            case SettingId::CameraIso:
                if (app.backend_) {
                    app.backend_->set_camera_config(
                        active.features.physical_camera,
                        active.physical_camera);
                }
                break;
            case SettingId::FeatureSoftShadows:
            case SettingId::FeatureContactShadows:
            case SettingId::FeaturePointLightShadows:
            case SettingId::FeatureReflections:
            case SettingId::SoftShadowLevel:
            case SettingId::ContactShadowLevel:
            case SettingId::ShadowLightBudget:
                if (app.backend_) {
                    app.backend_->set_live_render_config(active.features, active.quality);
                }
                break;
            case SettingId::WindDebug:
                if (app.backend_) {
                    app.backend_->set_feature_enabled("wind-arrows", active.wind_debug);
                }
                break;
            case SettingId::MusicVolume:
                if (app.music_player_)
                    app.music_player_->set_volume(active.music.volume);
                break;
            case SettingId::RainIntensity:
                app.weather_.set_intensity(active.weather.rain_intensity);
                break;
            case SettingId::DryDownSeconds:
                app.weather_.cfg.dry_down_seconds =
                    active.weather.dry_down_seconds;
                break;
            default:
                // Time-of-day and application-owned per-frame knobs are
                // consumed straight from config_ next frame.
                break;
        }
    }

    // Cancel any in-flight run before a Benchmark_Reload rebuilds the scene

    void cancel_active_run() override {
        app.cancel_active_benchmark();
    }

    // Rebuild the scene/pipeline from the about-to-become-active
    // Working_Configuration.
    Result<void> rebuild() override { return app.rebuildFromActiveConfig(); }
};

// Service one frame's overlay configuration edits/intents (in-ui-configuration
// Delegates to the GPU-free controller, which applies edits
// → save → load → reload over the Working/Active configs, drives Live_Settings
// and the Benchmark_Reload through AppRendererEffects, and surfaces diagnostics
// into config_ui_. Called right after render_frame returns and before the
// existing benchmark-intent block.
void Application::applyConfigIntents() {
    AppRendererEffects fx(*this);
    OverlayIntents intents = last_intents_;
    if (!intents.edits.empty() || intents.load || intents.reload)
        submission_retry_.reset();
    const bool trace_change = micro_recorder_.active() &&
        (!intents.edits.empty() || intents.load || intents.reload);
    // Presentation-only settings (UI language, music volume) are not part of
    // the traced workload, so normalise them before comparing configurations.
    const auto workload_signature = [](BenchConfig copy) {
        copy.language = "en";
        copy.music.volume = 0.0f;
        return serialize_config(copy);
    };
    const auto previous_settings = trace_change ? workload_signature(config_) : std::string{};
    resolve_config_paths_for_ui(intents);
    apply_config_intents(working_config_, config_, config_ui_, intents,
                         fx);
    if (trace_change && previous_settings != workload_signature(config_))
        microprofile_configuration_changed();

    // The controller does not handle the diagnostics-dismiss intent: it is a
    // pure UI-feedback action with no configuration effect, so the Main_Loop
    // clears the surfaced feedback here.
    if (last_intents_.dismiss_diagnostics) {
        config_ui_.diagnostics.clear();
        config_ui_.success = false;
        config_ui_.success_detail.clear();
    }
}

std::string Application::runtime_relative_config_path(
        const std::string& path) const {
    return runtime_paths_.resolve_ui_config_path(path).string();
}

void Application::resolve_config_paths_for_ui(OverlayIntents& intents) const {
    if (intents.save) {
        intents.save_path = runtime_relative_config_path(intents.save_path);
    }
    if (intents.load) {
        intents.load_path = runtime_relative_config_path(intents.load_path);
    }
}

// Benchmark_Reload: rebuild the scene and the Reload-consuming setup from the
// Working_Configuration (in-ui-configuration). The
// controller advances config_ (Active) only on success. That configuration
// guarantee does not restore retired GPU resources. Generated CPU inputs
// are prepared first; a failure after context replacement or backend reload
// stops the main loop before it can render the old scene's stale handles.
Result<void> Application::rebuildFromActiveConfig() {
    submission_retry_.reset();
    authored_material_bindings_.reset();
    group_offsets_scratch_.clear();
    last_floating_light_offsets_.clear();
    struct ResetLoadingClock {
        BenchmarkStats& stats;
        ~ResetLoadingClock() { stats.reset_frame_clock(); }
    } reset_clock{stats_};
    loading_cancelled_ = false;
    if (!assets_) {
        return std::unexpected(Error{"Cannot reload before the asset context is initialized"});
    }
#ifdef __ANDROID__
    // A loaded desktop configuration cannot resize the Android Surface.
    // Normalize the pending request before reload consumes it; the
    // controller advances Active from this Working copy only on success.
    const char* driver = SDL_GetCurrentVideoDriver();
    if (window_.window && driver && SDL_strcmp(driver, "android") == 0) {
        int width = 0;
        int height = 0;
        get_drawable_size(window_.window, width, height);
        if (width > 0 && height > 0) {
            working_config_.width = width;
            working_config_.height = height;
            working_config_.fullscreen = true;
            overlay_ui_.set_available_resolutions(
                gather_window_resolutions(window_.window));
        }
    }
#endif

    // Cancel any active run before rebuilding. The
    // controller also calls cancel_active_run() first; this is idempotent.
    if (bench_ && bench_->is_running()) cancel_active_benchmark();

    const bool switching_scene =
        working_config_.render_test_scene != config_.render_test_scene;
    const bool changing_asset_root = working_config_.data_dir != config_.data_dir;
    const bool previous_collision_enabled = camera_collision_.enabled();
    bool resources_retired = false;
    // Past the retirement point the old scene cannot be restored, so the
    // remaining steps must not be cancellable: Escape is ignored and a window
    // close is honoured as a clean exit once the reload has finished.
    struct UnlockCancel {
        bool& locked;
        ~UnlockCancel() { locked = false; }
    } unlock_cancel{loading_cancel_locked_};
    const auto retire = [&] {
        resources_retired = true;
        loading_cancel_locked_ = true;
    };
    const auto fail = [&](std::string_view stage, const Error& error) -> Result<void> {
        Error failure{"Reload failed at " + std::string(stage) + ": " + error.message +
            (resources_retired
                ? "; rendering stopped after resource/context retirement"
                : "; previous scene remains active")};
        if (resources_retired) retired_reload_error_ = failure;
        else std::fprintf(stderr, "%s\n", failure.message.c_str());
        return std::unexpected(std::move(failure));
    };

    if (!working_config_.render_test_scene.empty() &&
        !render_test_scene_uses_assets(working_config_.render_test_scene)) {
        auto definition = make_render_test_scene(working_config_.render_test_scene);
        if (!definition) return fail("procedural scene generation", definition.error());
        auto generated = AssetFileSystem::create_memory("render-test-assets");
        if (!generated) return fail("generated asset namespace", generated.error());
        if (auto r = mount_render_test_scene_assets(*definition, *generated); !r)
            return fail("generated texture mount", r.error());
        auto paths = PathResolver::create(generated->data_root());
        if (!paths) return fail("generated path resolver", paths.error());
        // All generated inputs are ready before retiring feature borrowers.
        // Reload can fail after partial teardown, so mark the boundary first.
        // Audio startup borrows the current namespace. Join its worker
        // before replacing that namespace, while the borrowed assets live.
        if (music_player_) music_player_->stop();
        retire();
        if (auto r = backend_->reconfigure_for_reload(working_config_); !r)
            return fail("procedural backend reload", r.error());
        // The backend has removed the old scene/depth borrowers. Release
        // only their mesh owners before uploading the generated scene.
        for (const auto& mesh : scene_.gpu_meshes) backend_->release_mesh(mesh);
        scene_.gpu_meshes.clear();
        assets_ = std::move(*generated);
        paths_ = std::move(*paths);
        backend_->set_asset_context(std::cref(*paths_), std::cref(*assets_));
        auto test = upload_render_test_scene(std::move(*definition), *backend_, working_config_);
        if (!test) return fail("procedural scene upload", test.error());
        scene_ = std::move(test->scene);
        render_test_ = std::move(*test);
        camera_collision_.set_enabled(false);
    } else {
        // A changed root is opened and loaded into locals first. The CPU scene
        // load (the long, cancellable part) therefore runs while the previous
        // scene and namespace stay fully intact; they are retired only after
        // it succeeds.
        std::optional<AssetFileSystem> next_assets;
        std::optional<PathResolver> next_paths;
        if (!config_.render_test_scene.empty() || changing_asset_root) {
            auto real_assets = AssetFileSystem::open(working_config_.data_dir);
            if (!real_assets) return fail("Heaven asset namespace", real_assets.error());
            auto real_paths = PathResolver::create(working_config_.data_dir);
            if (!real_paths) return fail("Heaven path resolver", real_paths.error());
            if (working_config_.features.ground_relief) {
                auto generated = ensure_ground_height(*real_paths, *real_assets);
                if (!generated) {
                    std::fprintf(stderr,
                        "Ground relief generation failed (normal-map fallback): %s\n",
                        generated.error().message.c_str());
                } else if (generated->has_value()) {
                    std::printf("  Generated village ground height in memory\n");
                }
            }
            next_assets = std::move(*real_assets);
            next_paths = std::move(*real_paths);
        }
        const AssetFileSystem* load_assets = next_assets ? &*next_assets
            : (assets_ ? &*assets_ : nullptr);
        const PathResolver* load_paths = next_paths ? &*next_paths
            : (paths_ ? &*paths_ : nullptr);

        // Re-run the scene load that consumes the Reload_Settings (resolution,
        // tessellation geometry, scene-build quality, material gates from
        // features) from the new configuration. A local keeps scene_ until
        // success.
        if (!load_assets || !load_paths) {
            return fail("Heaven asset namespace", Error{"No active assets to reload"});
        }
        const std::string cache_dir = runtime_paths_.tessellation_cache_file(
            working_config_.tessellation.cache_file, working_config_.data_dir,
            load_assets->is_zip());
        working_config_.tessellation.cache_file = cache_dir;
        auto prepared = load_scene_in_background(working_config_, cache_dir,
                                                 *load_paths, *load_assets);
        if (!prepared) return fail("Heaven scene preparation", prepared.error());

        if (next_assets) {
            // Commit the new namespace. Uploads and texture resolution below
            // read it through the backend, so this is the retirement point.
            if (music_player_) music_player_->stop();
            retire();
            assets_ = std::move(next_assets);
            paths_ = std::move(next_paths);
            backend_->set_asset_context(std::cref(*paths_), std::cref(*assets_));
            // build() is additive; a new namespace must not retain the
            // previous root's definitions or borrowed GPU texture handles.
            materials_ = RhiMaterialDatabase{};
        }
        // GPU upload remains on the video owner, pumping progress/events
        // between meshes. A failed/cancelled upload retires only its owners.
        if (auto uploaded = upload_prepared_scene(prepared->scene, working_config_); !uploaded)
            return fail("Heaven scene upload", uploaded.error());

        // The local scene has loaded successfully, so it is now safe to tear
        // down persistent renderables and texture-backed material instances.
        // A failed reload can already have cleared those objects. Stop
        // rendering on failure rather than treating config rollback as
        // restoration of the old TextureStore/material references.
        retire();
        if (auto r = backend_->reconfigure_for_reload(working_config_); !r) {
            // The replacement has no borrowers even if reconfiguration
            // fails; its local RhiScene does not itself own GPU resources.
            for (const auto& mesh : prepared->scene.gpu_meshes) backend_->release_mesh(mesh);
            return fail("Heaven backend reload", r.error());
        }
        materials_.clear_resolved_cache();

        // New meshes were uploaded while the old scene was still active.
        // Its renderable/depth borrowers are now gone; retain the new mesh
        // owners and retire only the old handles before replacing scene_.
        for (const auto& mesh : scene_.gpu_meshes) backend_->release_mesh(mesh);

        // Success: swap in the freshly built scene and re-apply the rest of the
        // Reload-consuming init sequence from working_config_.
        scene_ = std::move(prepared->scene);
        materials_ = std::move(prepared->materials);
        camera_collision_ = std::move(prepared->collision);
        render_test_.reset();
    }

    if (auto r = prepare_displacement(working_config_); !r)
        return fail("static displacement preparation", r.error());

    if (switching_scene) {
        render_time_ = 0.0;
        if (!working_config_.render_test_scene.empty()) {
            if (config_.render_test_scene.empty())
                ordinary_scene_collision_enabled_ = previous_collision_enabled;
            camera_collision_.set_enabled(false);
            const auto scenes = render_test_scene_catalog();
            const auto it = std::ranges::find(scenes, working_config_.render_test_scene, &RenderTestSceneInfo::id);
            if (it != scenes.end()) {
                camera_.position = {it->camera_pose[0], it->camera_pose[1], it->camera_pose[2]};
                camera_.yaw = it->camera_pose[3];
                camera_.pitch = it->camera_pose[4];
                camera_.fov = it->fov;
            }
        } else {
            camera_collision_.set_enabled(
                ordinary_scene_collision_enabled_ &&
                !capture_.output && !capture_.profile_output);
        }
    }

    if (switching_scene || changing_asset_root) {
        if (bench_) bench_->set_scene_markers(nullptr);
        scene_markers_.reset();
        camera_path_ = CameraPath{};
        if (working_config_.render_test_scene.empty()) {
            if (!paths_ || !assets_)
                return fail("camera tracks", Error{"Asset context and paths are not initialized"});
            const auto& paths = *paths_;
            const auto& assets = *assets_;
            camera_path_ = load_camera_path(paths.track_dir(), nullptr, std::cref(assets));
            scene_markers_ = load_scene_markers(paths.track_dir(), nullptr, std::cref(assets));
        }
        if (bench_) bench_->set_scene_markers(
            scene_markers_ ? &*scene_markers_ : nullptr);
    }

    for (auto& cloth : scene_.cloths) cloth.sim_hz = working_config_.cloth_sim_hz;
    backend_->set_particle_emitters(scene_.particle_emitters);
    backend_->set_scene_lights(scene_.lights);

    // Restart the background music only when it must change: music.enabled is
    // a Reload_Setting, and a replaced asset namespace or scene switch has
    // already stopped (or invalidated) the player's borrowed track. Otherwise
    // keep the current playback, which avoids re-decoding the whole OGG and
    // restarting the track on every unrelated reload; volume is live.
    const bool music_namespace_changed = changing_asset_root || switching_scene ||
        !config_.render_test_scene.empty();
    const bool restart_music = !music_player_ || music_namespace_changed ||
        working_config_.music.enabled != config_.music.enabled;
    if (!restart_music) {
        music_player_->set_volume(working_config_.music.volume);
    } else {
        if (music_player_) music_player_->stop();
        if (paths_ && working_config_.render_test_scene.empty()) {
            if (!assets_) return fail("music restart", Error{"Asset context is not initialized"});
            music_player_ = std::make_unique<MusicPlayer>();
            music_player_->start(working_config_.music, *paths_, std::cref(*assets_));
        }
    }

    // Re-seed the persistent weather + lighting from the new configuration so
    // the next frame reads consistent state.
    weather_  = WeatherState(working_config_.weather);
    lighting_ = lighting_for_time_of_day(working_config_.time_of_day);
    // Apply the window resolution / fullscreen (both Reload settings) to the
    // live SDL window so the change actually resizes the window, then
    // recreate the backend swap chain and refresh the cached drawable size
    // the per-frame viewport is taken from. Without this the new width/height
    // would only live in config_ and never reach the window or the renderer.
    if (window_.window) {
        if (working_config_.fullscreen) {
            SDL_SetWindowFullscreen(window_.window,
                                    SDL_WINDOW_FULLSCREEN_DESKTOP);
        } else {
            SDL_SetWindowFullscreen(window_.window, 0);
            window_.set_drawable_size(
                working_config_.width, working_config_.height);
        }
        // Re-read the actual drawable size (HiDPI / fullscreen-desktop may
        // differ from the requested logical size) and rebuild the swap chain.
        get_drawable_size(window_.window, window_.width, window_.height);
        backend_->resize(window_.width, window_.height);
    }

    return {};
}

} // namespace heaven
