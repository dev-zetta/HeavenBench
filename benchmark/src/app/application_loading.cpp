/*
 * HeavenBench — Modal loading screen and background scene loading
 *
 * Part of the Application implementation; see app/application.h.
 */
#include "app/application.h"
#include "app/trace_iteration.h"
#include "app/window_resolutions.h"

namespace heaven {

// Loading is modal for configuration commit, but the video owner keeps
// pumping events and drawing. CPU tasks never receive the real backend.
void Application::loading_frame(std::string_view text, float progress, bool cancellable) {
    profile::Context context{++microprofile_attempt_id_, 0, 0, 0, 0, micro_recorder_.session_id()};
    profile::ContextScope inherited_context(micro_recorder_, context);
    TraceIteration iteration(micro_recorder_, context, profile::FrameKind::Loading);
    profile::Scope scope("Loading splash and events", "Loading");
    if (backend_) backend_->set_trace_frame_context(context);
    SDL_Event event;
    bool refresh_surface = false;
    while (SDL_PollEvent(&event)) {
        // Keep releases and keyboard state in the main overlay current
        // while its widgets are hidden by the modal loading screen.
        static_cast<void>(backend_->overlay_handle_event(&event));
        if (event.type == SDL_QUIT ||
            (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE)) {
            if (!loading_cancel_locked_) loading_cancelled_ = true;
            exit_requested_ = true;
        }
        if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE &&
            !loading_cancel_locked_) {
            loading_cancelled_ = true;
            if (!bench_) exit_requested_ = true;
        }
#ifdef __ANDROID__
        if (event.type == SDL_APP_WILLENTERBACKGROUND) {
            loading_paused_ = true;
            loading_resume_pending_ = false;
        }
        if (event.type == SDL_APP_DIDENTERFOREGROUND) {
            loading_paused_ = true;
            loading_resume_pending_ = true;
        }
#endif
        if (event.type == SDL_WINDOWEVENT &&
            (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
             event.window.event == SDL_WINDOWEVENT_RESIZED ||
             event.window.event == SDL_WINDOWEVENT_RESTORED)) refresh_surface = true;
    }
#ifdef __ANDROID__
    if (loading_resume_pending_) {
        int width = 0, height = 0;
        get_drawable_size(window_.window, width, height);
        SDL_SysWMinfo native_info{};
        SDL_VERSION(&native_info.version);
        if (width > 0 && height > 0 &&
            SDL_GetWindowWMInfo(window_.window, &native_info) == SDL_TRUE &&
            native_info.subsystem == SDL_SYSWM_ANDROID && native_info.info.android.window) {
            backend_->resize(width, height);
            submission_retry_.reset();
            window_.width = width;
            window_.height = height;
            config_.width = working_config_.width = width;
            config_.height = working_config_.height = height;
            config_ui_.dirty = is_dirty(working_config_, config_);
            overlay_ui_.set_available_resolutions(gather_window_resolutions(window_.window));
            loading_paused_ = false;
            loading_resume_pending_ = false;
            refresh_surface = false;
        }
    }
#endif
    if (!loading_paused_ && refresh_surface) {
        int width = 0, height = 0;
        get_drawable_size(window_.window, width, height);
        if (width > 0 && height > 0) {
            window_.width = width;
            window_.height = height;
            backend_->resize(width, height);
            submission_retry_.reset();
#ifdef __ANDROID__
            config_.width = working_config_.width = width;
            config_.height = working_config_.height = height;
            config_ui_.dirty = is_dirty(working_config_, config_);
            overlay_ui_.set_available_resolutions(gather_window_resolutions(window_.window));
#endif
        }
    }
    if (!loading_paused_ && window_.width > 0 && window_.height > 0) {
        backend_->show_loading_screen(config_.data_dir,
            loading_cancelled_ ? "Cancelling loading..." : text,
            window_.width, window_.height, progress);
        ++loading_frames_;
        // This legacy void splash API does not report beginFrame acceptance.
        // Keep that outcome unknown rather than inventing a rejected frame.
        iteration.finish(profile::FrameOutcome::Pending);
    }
    if (loading_cancelled_) iteration.finish(profile::FrameOutcome::Cancelled);
    if (cancellable && loading_cancelled_) throw std::runtime_error("Loading cancelled");
}

Result<Application::CpuSceneLoad> Application::load_scene_in_background(const AppConfig& settings,
                                             const std::string& cache_file,
                                             const PathResolver& paths,
                                             const AssetFileSystem& assets) {
    const float radius = camera_collision_.radius();
    const bool collision_enabled = camera_collision_.enabled();
    // loading_task joins the worker before returning, so the borrowed
    // namespace references outlive every use on the worker thread.
    return loading_task("Preparing scene", [&paths, &assets, settings, cache_file, radius, collision_enabled]
            (const LoadingProgressCallback& progress) -> Result<CpuSceneLoad> {
        CpuSceneLoad prepared;
        prepared.collision.set_radius(radius);
        prepared.collision.set_enabled(collision_enabled);
        progress("Loading materials", -1.0f);
        prepared.materials.build(paths, nullptr, std::cref(assets));
        auto scene = stage_scene_load(settings, prepared.materials, cache_file,
            &prepared.collision, std::cref(assets), progress);
        if (!scene) return std::unexpected(scene.error());
        prepared.scene = std::move(*scene);
        // Staging uses texture sentinels. Real resolution must use the live
        // TextureStore after the owner-thread configuration is established.
        prepared.materials.clear_resolved_cache();
        return prepared;
    });
}

Result<void> Application::upload_prepared_scene(RhiScene& scene, const AppConfig& settings) {
    const LoadingProgressCallback progress = [this](std::string_view text, float fraction) {
        loading_frame(text, fraction);
        while (loading_paused_ && !loading_cancelled_) {
            loading_frame(text, fraction);
            SDL_Delay(16);
        }
    };
    try { return upload_staged_scene(scene, *backend_, settings, progress); }
    catch (const std::exception& error) { return std::unexpected(Error{error.what()}); }
}

GpuMaterial Application::resolve_scene_material(const std::string& mesh_path,
                                   const std::string& surface_name,
                                   const AppConfig& settings) {
    if (render_test_) return render_test_->resolve_material(mesh_path, surface_name);
    if (!paths_) throw std::logic_error("Cannot resolve scene materials before asset paths are initialized");
    const auto& paths = *paths_;
    GpuMaterial material = materials_.resolve(
        mesh_path, surface_name, paths, *backend_);
    const MaterialDef* definition =
        materials_.get_material_for_surface(
            mesh_path, surface_name);
    const auto policy = resolve_surface_displacement_policy(
        settings, paths, mesh_path, surface_name,
        definition ? definition->name : material.material_name);
    if (policy) {
        material.height =
            backend_->load_texture(policy->height_path);
        material.ground_relief_shading =
            policy->kind == SurfaceDisplacementKind::VillageGround;
        material.geometry_displacement =
            settings.tessellation.enabled && material.height != 0;
        material.displaced_surface_normal =
            material.geometry_displacement &&
            policy->derive_displaced_normal;
        material.tess_length = policy->tessellation_length;
        material.tess_power = policy->displacement_power;
        material.tess_distance = policy->displacement_distance;
        material.tess_threshold = policy->displacement_threshold;
        material.tess_attenuation = policy->displacement_attenuation;
        material.tess_factor = policy->tessellation_factor;
        material.tess_scale = policy->displacement_scale;
    }
    material.geometry_displacement =
        material.geometry_displacement && settings.tessellation.enabled;
    material.displaced_surface_normal =
        material.displaced_surface_normal && material.geometry_displacement;
    return material;
}

Result<void> Application::prepare_displacement(const AppConfig& settings) {
    const auto resolve = [this, &settings](const std::string& mesh, const std::string& surface) {
        return resolve_scene_material(mesh, surface, settings);
    };
    const LoadingProgressCallback progress = [this](std::string_view text, float fraction) {
        loading_frame(text, fraction);
        while (loading_paused_ && !loading_cancelled_) {
            loading_frame(text, fraction);
            SDL_Delay(16);
        }
    };
    try { return backend_->prepare_static_displacement(scene_, resolve, progress); }
    catch (const std::exception& error) { return std::unexpected(Error{error.what()}); }
}

} // namespace heaven
