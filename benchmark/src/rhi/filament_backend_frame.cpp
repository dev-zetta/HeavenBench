/*
 * HeavenBench — Filament RHI Backend: frame rendering
 *
 * render_frame() sequencing, camera/feature updates, view rendering,
 * presentation, frame generation and per-frame mesh/bone updates.
 * Part of FilamentBackend; see filament_backend.cpp.
 */
// nlohmann/json (via input_response.h) must precede the platform headers
// pulled in by filament_backend.h, whose X11 macros break json.hpp.
#include "benchmark/microprofiler.h"
#include "benchmark/input_response.h"
#include "rhi/filament_backend.h"
#include "rhi/filament_backend_internal.h"
#include "rhi/filament_util.h"
#include "rhi/opaque_depth_prepass_policy.h"
#include "rhi/hdr_surface_formats.h"
#include "rhi/screenshot_ppm.h"
#include "rhi/screenshot_hdr.h"
#include "rhi/features/cloud_feature.h"
#include "rhi/features/volumetric_cloud_feature.h"
#include "rhi/features/godrays_feature.h"
#include "rhi/features/ssgi_feature.h"
#include "rhi/features/volfog_feature.h"
#include "rhi/features/grass_feature.h"
#include "rhi/features/massive_foliage_feature.h"
#include "rhi/features/sky_feature.h"
#include "rhi/features/particle_feature.h"
#include "rhi/features/lens_flare_feature.h"
#include "rhi/features/wind_arrows_feature.h"
#include "rhi/features/rain_feature.h"
#include "rhi/features/wet_reflections_feature.h"
#include "rhi/features/advanced_materials_feature.h"
#include "rhi/post_process.h"
#include "rhi/scene_displacement_preparation.h"
#include "rhi/render_test_scene_assets.h"
#include "engine/render_test_scene_catalog.h"
#include "rhi/frame_timing.h"
#include "rhi/frame_generation/frame_generation_runtime.h"
#include "rhi/frame_generation/temporal_effects.h"
#if HEAVEN_HAS_FSR3
#include "rhi/frame_generation/frame_generation_platform.h"
#endif
#if HEAVEN_HAS_DLSS
#include "rhi/frame_generation/dlss_platform.h"
#endif
#include "rhi/profile_bridge.h"
#include "rhi/variable_rate_shading.h"
#include "engine/render_presets.h"
#include "engine/startup_timer.h"
#ifdef __APPLE__
#include "rhi/macos_surface.h"
#endif

#include <filament/Engine.h>
#include <filament/FrameHistoryStream.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/View.h>
#include <filament/Camera.h>
#include <filament/SwapChain.h>
#include <filament/Viewport.h>
#include <filament/Texture.h>
#include <filament/ColorGrading.h>
#include <filament/Options.h>
#include <filament/RenderableManager.h>
#include <filament/RenderTarget.h>

#include <utils/Entity.h>
#include <utils/EntityManager.h>
#include <utils/Path.h>
#include <utils/CString.h>

// Filament backend/platform headers (GPU-API specifics are read only in
// filament_backend_platform.cpp).
#include <backend/Platform.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>
#ifdef __ANDROID__
#include <backend/platforms/VulkanPlatformAndroid.h>
#elifdef _WIN32
#include <backend/platforms/VulkanPlatformWindows.h>
#elifdef __APPLE__
#include <backend/platforms/VulkanPlatformApple.h>
#else
#include <backend/platforms/VulkanPlatformLinux.h>
#endif

#include <math/mat4.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <SDL2/SDL_vulkan.h>

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

// Dear ImGui + filagui overlay. filagui::ImGuiHelper translates ImGui draw
// data into a Filament View/Scene; imgui.h gives us the immediate-mode API
// and the input-queue (io.AddMouse*/AddKeyEvent) used by overlay_handle_event.
#include <filagui/ImGuiHelper.h>
#include <imgui.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <atomic>
#include <bit>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <vector>
#include <utility>

namespace heaven {

FrameResult FilamentBackend::render_frame(
    std::span<const Instance> instances,
    std::span<const int> dirty_instance_indices,
    std::span<const GpuMesh> meshes,
    const MaterialResolver& resolve_material,
    const Camera& camera,
    const LightingParams& lighting,
    const WeatherState& weather,
    const TonemapParams& tonemap,
    int viewport_w, int viewport_h)
{
    profile::Scope scope("Backend frame", "Rendering");
    FrameResult result;
    if (!engine_ || !renderer_ || !swapchain_) return result;

    using FrameClock = std::chrono::steady_clock;
    const auto elapsed_ms = [](FrameClock::time_point start) {
        return std::chrono::duration<double, std::milli>(
            FrameClock::now() - start).count();
    };

    frame_count_++;

    auto stage_start = FrameClock::now();
    update_camera(camera, lighting, viewport_w, viewport_h);
    result.timings.camera_ms = elapsed_ms(stage_start);

    // One-time setup: seed the weather-dependent baseline (lighting/bloom +
    // distance fog + post-process) exactly once, recording the applied
    // WeatherState in prev_weather_. apply_weather_state holds the same three
    // re-applications the per-frame change check below reuses, so the first
    // frame and every later change share one code path.
    if (!lighting_initialized_) {
        if (apply_weather_state(weather, lighting, tonemap)) {
            prev_weather_         = weather;
            weather_initialized_  = true;
            lighting_initialized_ = true;
        }
    }

    // Per-frame weather change check: re-apply the weather-dependent
    // post-process / distance-fog pipeline only when the outputs consumed by
    // apply_weather_state() actually change (currently just fog_density ->
    // fog_override). Surface wetness and lighting vary smoothly per frame and
    // are consumed directly by features and LightingSystem::update(), so they
    // must not trigger full pipeline re-application during wet-up / dry-down.
    // On failure prev_weather_ is NOT advanced, so the last good state stays
    // live and rendering continues.
    const auto weather_fog_override = [](const WeatherState& state) {
        const float density = state.fog_density();
        return density > 0.0f ? density : -1.0f;
    };
    const float next_fog = weather_fog_override(weather);
    const float prev_fog = weather_fog_override(prev_weather_);
    if (weather_initialized_ && next_fog != prev_fog && next_fog > 0.0f && prev_fog > 0.0f) {
        // Fog stays enabled and only its density moves (dry-down / slider
        // drag). configure_post_processing derives nothing else from the
        // override, so update the live FogOptions density in place.
        filament::FogOptions fog = view_->getFogOptions();
        fog.density = next_fog;
        view_->setFogOptions(fog);
        prev_weather_ = weather;
        ++build_counters_.weather_fog_updates;
    } else if (weather_initialized_ && next_fog != prev_fog) {
        if (apply_weather_state(weather, lighting, tonemap)) {
            prev_weather_ = weather; // commit only on success
            // Per-frame discipline counter: a successful
            // re-application after the baseline seed. When fog_override is
            // unchanged (including during surface_wetness soak), this stays
            // flat.
            ++build_counters_.weather_reapplies;
        }
    }

    stage_start = FrameClock::now();

    // Time of day and the visible-sky toggle vary independently of weather.
    // The lighting subsystem caches their complete input signature; changed
    // frames update existing lights without rebuilding the grading pipeline.
    lighting_->update(lighting, sky_feature_ && sky_feature_->enabled(),
                      config_.features, tonemap.bloom_strength);

    // One-time scene construction: persistent renderable entities and
    // the emissive point lights spawned at every luminaire surface.
    mat_cache_->update_lamp_emission(lighting.time_of_day);
    const bool startup_scene_frame = !scene_builder_->built();
    if (startup_scene_frame) {
        // The set of mesh indices excluded from GPU instancing: Animated_Objects
        // and alpha-masked foliage (whose instanced masked depth proxy
        // would break the scene-depth silhouette). Computed via the shared helper
        // so the depth-proxy builder is given the IDENTICAL set.
        std::unordered_set<int> skinned_mesh_indices;
        {
            ScopedStartupTimer timer("first-frame material resolve");
            skinned_mesh_indices =
                instancing_excluded_mesh_indices(meshes, resolve_material);
        }

        {
            ScopedStartupTimer timer("first-frame scene entities");
            scene_builder_->build(core_, *mesh_store_, *mat_cache_,
                                  instances, meshes, resolve_material,
                                  config_.features.gpu_skinning,
                                  config_.features.gpu_instancing,
                                  skinned_mesh_indices);
        }
        {
            ScopedStartupTimer timer("first-frame emission lights");
            light_spawner_->spawn_emission(core_, instances, meshes, resolve_material);
        }
        const RendererFeatureStats stats = renderer_feature_stats();
        const std::string_view workflow = material_workflow_id(stats.material_workflow_active);
        std::printf(
            "  Renderer features: workflow=%.*s (%llu surfaces, %llu uses), "
            "textures=%llu sRGB/%llu legacy-color/%llu scalar/%llu normal/%llu HDR, "
            "IBL=%s, MSAA=%dx%s, A2C=%s, features=%llu\n",
            static_cast<int>(workflow.size()), workflow.data(),
            static_cast<unsigned long long>(
                stats.material_workflow_active ==
                        MaterialWorkflow::SpecularGlossinessExperimental
                    ? stats.experimental_workflow_surfaces
                    : stats.compatibility_workflow_surfaces),
            static_cast<unsigned long long>(
                stats.material_workflow_active ==
                        MaterialWorkflow::SpecularGlossinessExperimental
                    ? stats.experimental_workflow_instances
                    : stats.compatibility_workflow_instances),
            static_cast<unsigned long long>(stats.srgb_textures),
            static_cast<unsigned long long>(stats.legacy_color_textures),
            static_cast<unsigned long long>(stats.scalar_textures),
            static_cast<unsigned long long>(stats.normal_textures),
            static_cast<unsigned long long>(stats.hdr_textures),
            stats.ibl_prefiltered ? "prefiltered" : "fallback",
            stats.msaa_samples,
            stats.custom_msaa_resolve ? " custom-resolve" : "",
            stats.alpha_to_coverage ? "on" : "off",
            static_cast<unsigned long long>(stats.enabled_render_features));
        // Per-frame discipline counters: these builders run exactly
        // once — the per-frame path below must never re-enter this block.
        ++build_counters_.scene_builds;
        ++build_counters_.emission_spawns;
    }

    // Authored lamp-post / accent lights — spawned once after the scene
    // is built (lazy, since they arrive via set_scene_lights()).
    if (startup_scene_frame) {
        ScopedStartupTimer timer("first-frame authored lights");
        light_spawner_->spawn_authored(core_, scene_builder_->built());
    } else {
        light_spawner_->spawn_authored(core_, scene_builder_->built());
    }

    // Grass generation + per-frame wind/transform updates are handled
    // by GrassFeature (deferred to the first frame inside its update()).

    // Per-frame transform / light-position sync for animated instances.
    scene_builder_->update_transforms(
        core_, instances, dirty_instance_indices);
    light_spawner_->update_emission_positions(
        core_, instances, dirty_instance_indices);
    light_spawner_->update_operating_state(core_, lighting);
    // Per-frame discipline counter: the allowed per-frame mutation.
    ++build_counters_.transform_updates;

    // Shadow-casting point/spot lights. Re-applied every frame through
    // the LightingSystem configuration path (not inlined effect work — it only
    // toggles setShadowCaster on the backend-owned scene lights) so a runtime
    // toggle or budget change lands by the next frame. When the feature is
    // disabled this disables shadow casting on every candidate, keeping local
    // lighting bit-identical to the Shipping_Look.
    lighting_->configure_point_light_shadows(
        light_spawner_->light_infos(),
        config_.quality.shadow_light_budget,
        config_.quality.point_shadow_map_size,
        config_.features.point_light_shadows);
    result.timings.scene_sync_ms = elapsed_ms(stage_start);

    // Advance the frame-rate-independent animation clock. Use Filament's
    // getUserTime() so wind/particles stay smooth regardless of frame
    // rate. Features consume render_time_ via the FrameContext.
    render_time_ = capture_time_.value_or(static_cast<float>(renderer_->getUserTime()));

    // Update all render features (particles, lens flares, god rays,
    // volfog, grass, sky, clouds, heat haze). Ensures the shared depth
    // pre-pass target first if any depth-sampling feature is enabled.
    stage_start = FrameClock::now();
    bool need_depth_pass = false;
    if (startup_scene_frame) {
        ScopedStartupTimer timer("render feature phase");
        need_depth_pass = update_render_features(
            instances, dirty_instance_indices, meshes, resolve_material,
            camera, lighting, weather,
            viewport_w, viewport_h);
    } else {
        need_depth_pass = update_render_features(
            instances, dirty_instance_indices, meshes, resolve_material,
            camera, lighting, weather,
            viewport_w, viewport_h);
    }
    result.timings.feature_ms = elapsed_ms(stage_start);
    if(frame_generation_) {
        view_->setRenderTarget(nullptr);
        if(overlay_view_) overlay_view_->setRenderTarget(nullptr);
        if(frame_generation_->prepare(*mesh_store_,*texture_store_,instances,meshes,
                resolve_material,config_,camera,viewport_w,viewport_h,
                overlay_enabled_ && imgui_helper_ && overlay_draw_)) {
            auto& patches = temporal_grass_patches_;  // reused scratch
            patches.clear();
            if(grass_feature_) grass_feature_->append_temporal_patches(patches);
            if(massive_foliage_feature_) massive_foliage_feature_->append_temporal_patches(patches);
            frame_generation_->prepare_grass(patches,instances,camera,render_time_);
            auto& effects = temporal_effect_draws_;  // reused scratch
            effects.clear();
            for(const auto& feature : render_features_)
                if(feature->enabled()) feature->append_temporal_draws(effects);
            frame_generation_->prepare_effects(effects,camera,render_time_);
        }
    }
    bool coherent_heat = false;
    bool scene_capture_reserved = false;
    if (particle_feature_) {
        particle_feature_->set_temporal_distortion_enabled(false);
        FrameContext capture_frame;
        capture_frame.camera = &camera;
        capture_frame.viewport_w = viewport_w;
        capture_frame.viewport_h = viewport_h;
        // Preserve ordinary capture arbitration before temporal distortion
        // replaces the heat-haze composite. Releasing its physical target must
        // not silently enable an SSGI bounce that ordinary rendering skips.
        scene_capture_reserved = particle_feature_->wants_scene_capture(capture_frame);
        coherent_heat = frame_generation_ && frame_generation_->scene_target() &&
            config_.features.heat_haze && scene_capture_reserved;
        particle_feature_->set_temporal_distortion_enabled(coherent_heat);
    }
    if (coherent_heat) {
        coherent_heat = particle_feature_->prepare_temporal_distortion(render_ctx_, viewport_w, viewport_h);
        if (!frame_generation_->prepare_distortion(coherent_heat ?
                particle_feature_->temporal_distortion_texture() : nullptr, true)) coherent_heat = false;
        particle_feature_->set_temporal_distortion_enabled(coherent_heat);
    }

    // Post-processing may change the effective MSAA count; gate VRS on that
    // actual count before building any main-color commands.
    variable_rate_shading_->apply(config_.variable_rate_shading);

    update_opaque_depth_prepass_policy(lighting);

    // Depth pre-pass → main view → composite, inside one begin/endFrame.
    stage_start = FrameClock::now();
    if (startup_scene_frame) {
        ScopedStartupTimer timer("first-frame render views");
        result.presented =
            render_views(camera, viewport_w, viewport_h, need_depth_pass, scene_capture_reserved);
    } else {
        result.presented =
            render_views(camera, viewport_w, viewport_h, need_depth_pass, scene_capture_reserved);
    }
    result.timings.render_submit_ms = elapsed_ms(stage_start);

    // Filament publishes completed whole-frame GPU timestamps asynchronously.
    // The persistent stream consumes each frame ID once; it intentionally does
    // not claim to be a per-pass timestamp because the public API exposes no
    // such query.
    collect_completed_gpu_times();
    result.timings.gpu_ms = collected_gpu_ms_;
    return result;
}

// The optional opaque execution path is scoped to the qualified High daytime
// workload. It never changes contact-shadow settings, rays, steps or geometry.
void FilamentBackend::update_opaque_depth_prepass_policy(const LightingParams& lighting) {
    if (!view_) return;
    view_->setOpaqueDepthPrepassEnabled(should_use_opaque_depth_prepass(
        opaque_depth_prepass_device_qualified_, config_.features.contact_shadows,
        config_.quality.contact_shadow_level, lighting.sun_dir.z, lighting.sun_intensity));
}

// ── render_frame step: camera ───────────────────────────────────

void FilamentBackend::update_camera(const Camera& camera,
                                    const LightingParams& lighting,
                                    int viewport_w, int viewport_h) {
    profile::Scope profile_scope("Camera setup", "Rendering");
    view_->setViewport({0, 0,
        static_cast<uint32_t>(viewport_w),
        static_cast<uint32_t>(viewport_h)});

    float aspect = safe_aspect(viewport_w, viewport_h);
    fil_camera_->setProjection(camera.fov, aspect, 0.5, 2000.0,
                                filament::Camera::Fov::VERTICAL);
    glm::mat4 view_mat = camera.view_matrix();
    glm::mat4 camera_model = glm::inverse(view_mat);
    fil_camera_->setModelMatrix(glm_to_filament(camera_model));
    // Material global 1 carries the absolute user-world camera position.
    // Tessellation shaders convert Filament's camera-relative world position
    // back to user world before measuring the authored displacement fade.
    // Filament also copies these globals into shadow-map passes, keeping visible
    // and shadow displacement identical without mutating every material
    // instance each frame.
    view_->setMaterialGlobal(1, filament::math::float4{
        camera.position.x, camera.position.y, camera.position.z, 1.0f});

    // ── Physical camera  ────────────────────────

    // This is the View_Option_Group for the physically-based camera. It is
    // applied here in the existing update_camera step (exposure is a Camera
    // property, so it cannot live in configure_post_processing) — no per-effect
    // FilamentBackend member is added and no work is inlined into render_frame.
    // The config is read from the already-held config_ (clamped at the CLI layer
    // by clamp_camera_*).

    // Exposure and DOF have separate sources:
    //   * physical_camera controls the photometric exposure aperture, shutter
    //     and ISO;
    //   * benchmark camera tracks provide an authored focus distance and an
    //     effective f/2..f/16 DOF aperture without changing scene exposure.

    // Filament already includes Camera::getAperture() in its physical CoC.
    // cocScale is therefore ONLY cameraAperture / desiredDoFAperture, exactly
    // as Options.h specifies. Multiplying by 16/aperture while also setting the
    // camera to that aperture would apply the f-number twice.

    // Outside authored playback, physical-camera mode retains its configured
    // fixed 20 m focus. With neither source active we retain the existing
    // day/night exposure policy (Sunny-16 at noon, one stop wider at night) and
    // disable DOF, cleanly reverting runtime toggle-off.

    // This is deliberately the only Camera::setExposure call in the renderer.
    // LightingSystem used to restamp its baseline after this method whenever
    // weather or time-of-day changed, silently overriding live UI edits until
    // that adaptation stopped.
    constexpr float k_physical_camera_focus_distance = 20.0f;
    PhysicalCameraConfig defaults;
    const float daylight =
        std::clamp(lighting.sun_intensity / 110000.0f, 0.0f, 1.0f);
    defaults.aperture = 11.0f + daylight * (16.0f - 11.0f);
    const bool physical_camera = config_.features.physical_camera;
    const PhysicalCameraConfig& exposure = physical_camera
        ? config_.physical_camera
        : defaults;
    fil_camera_->setExposure(
        exposure.aperture, exposure.shutter_speed, exposure.sensitivity);

    if (config_.features.depth_of_field && camera.authored_dof.enabled) {
        fil_camera_->setFocusDistance(
            std::max(0.5001f, camera.authored_dof.focus_distance));
        filament::DepthOfFieldOptions dof;
        dof.enabled  = true;
        dof.cocScale = authored_dof_coc_scale(
            exposure.aperture, camera.authored_dof.desired_aperture);
        apply_dof_quality(dof, config_.quality.dof_quality);
        view_->setDepthOfFieldOptions(dof);
    } else if (config_.features.depth_of_field && physical_camera) {
        fil_camera_->setFocusDistance(k_physical_camera_focus_distance);
        filament::DepthOfFieldOptions dof;
        dof.enabled = true;
        dof.cocScale = 1.0f;
        apply_dof_quality(dof, config_.quality.dof_quality);
        view_->setDepthOfFieldOptions(dof);
    } else {
        view_->setDepthOfFieldOptions(filament::DepthOfFieldOptions{});
    }
}

// ── render_frame step: build persistent scene entities ──────────
// build_scene_entities was migrated to SceneBuilder::build
// (rhi/scene_builder.{h,cpp}); render_frame calls scene_builder_->build.

// ── render_frame step: spawn emission / authored lights ─────────
// spawn_emission_lights / spawn_authored_lights /
// update_emission_light_positions were migrated to the SceneLightSpawner
// subsystem (rhi/scene_light_spawner.{h,cpp}); render_frame calls
// light_spawner_->spawn_emission / spawn_authored / update_emission_positions.

// ── render_frame step: animated instance transforms ────────────
// update_animated_transforms was migrated to SceneBuilder::update_transforms
// (rhi/scene_builder.{h,cpp}); render_frame calls
// scene_builder_->update_transforms.

// ── render_frame step: update features ──────────────────────────

bool FilamentBackend::update_render_features(
    std::span<const Instance> instances,
    std::span<const int> dirty_instance_indices,
    std::span<const GpuMesh> meshes,
    const MaterialResolver& resolve_material,
    const Camera& camera,
    const LightingParams& lighting,
    const WeatherState& weather,
    int viewport_w, int viewport_h)
{
    profile::Scope profile_scope("Feature orchestration", "Rendering");
    if (viewport_w != shared_target_width_ || viewport_h != shared_target_height_) {
        view_->setRenderTarget(nullptr);
        scene_color_capture_->set_output_target(nullptr);
        for (auto& feature : render_features_) {
            feature->release_shared_targets(render_ctx_);
        }
        shared_target_width_ = viewport_w;
        shared_target_height_ = viewport_h;
    }

    // God rays, volumetric fog and heat haze all sample the half-res
    // depth pre-pass. Ensure that target NOW — before updating features
    // — so depth-consuming features can bind the depth texture in their
    // update() outside any render pass (Vulkan forbids descriptor-set
    // changes mid-render-pass). DepthPrePass::ensure() lazily creates
    // the depth texture / render target / view on first call.
    bool need_depth_pass = false;
    for (auto& f : render_features_) {
        if (f->enabled() && f->needs_depth_prepass(weather)) {
            need_depth_pass = true;
            break;
        }
    }
    if (need_depth_pass) {
        depth_prepass_->ensure(viewport_w, viewport_h);
        // If the F target / depth material failed to build, depth_texture()
        // is null. Disable the pass for this frame: render_views then skips the
        // depth render (it never aims or renders a null-target view), and the
        // null frame.depth_texture below leaves every consumer on its
        // zero-reading depth placeholder, i.e. no occlusion. The renderer keeps
        // running without the scene-depth pass and without crashing.
        if (!depth_prepass_->depth_texture()) {
            need_depth_pass = false;
        } else {
            depth_prepass_->view()->setMaterialGlobal(
                1, filament::math::float4{
                    camera.position.x, camera.position.y,
                    camera.position.z, 1.0f});
            // Build / sync the depth-proxy renderables that populate the proxy
            // Scene the depth view renders. Gated on need_depth_pass so neither
            // the one-time build nor the per-frame transform sync runs when no
            // enabled consumer samples scene depth.
            sync_depth_proxies(
                instances, dirty_instance_indices, meshes, resolve_material);
        }
    }
    if (!need_depth_pass) depth_proxy_refresh_pending_ = true;

    // Scene-colour capture (SSGI). Engage only when a feature wants the
    // rendered scene colour. Done BEFORE building the FrameContext so the
    // requesting feature can bind last frame's colour in its update() below —
    // outside any render pass (Vulkan forbids descriptor changes mid-pass).
    // ensure() builds the capture/history targets + blit lazily; if the blit
    // material is unavailable it returns false and we fall back to direct
    // rendering.
    want_scene_color_ = false;
    for (auto& f : render_features_) {
        if (f->enabled() && f->wants_scene_color()) { want_scene_color_ = true; break; }
    }
    if (want_scene_color_ && !scene_color_capture_->ensure(viewport_w, viewport_h)) {
        want_scene_color_ = false;
    }

    FrameContext frame;
    frame.camera               = &camera;
    frame.lighting             = &lighting;
    // Read-only per-frame weather state, threaded in exactly like
    // `lighting`. `weather` lives on render_frame's stack — no backend
    // member — so features read it through the FrameContext only.
    frame.weather              = &weather;
    frame.time                 = render_time_;
    if (capture_time_) {
        const auto step = static_cast<uint64_t>(std::llround(static_cast<double>(*capture_time_) * 60.0));
        frame.capture_frame = step > 0 ? step - 1 : 0;
    }
    frame.viewport_w           = viewport_w;
    frame.viewport_h           = viewport_h;
    frame.instances            = instances;
    frame.meshes               = meshes;
    frame.resolve_material     = &resolve_material;
    // A lazily built consumer must not bind retained, old-size depth when no
    // pass was requested yet. Its next update receives the newly ensured target.
    frame.depth_texture        = need_depth_pass ? depth_prepass_->depth_texture() : nullptr;
    frame.depth_w              = need_depth_pass ? depth_prepass_->width() : 0;
    frame.depth_h              = need_depth_pass ? depth_prepass_->height() : 0;
    // Expose the depth proxy Scene so procedural-grass features can register
    // depth-only proxies for their blades (clouds/fog/god rays/SSGI/splash
    // occlusion). Only when the depth pass actually runs this frame — otherwise
    // there is no scene-depth texture to occlude into.
    frame.depth_proxy_scene    = need_depth_pass ? depth_prepass_->proxy_scene()
                                                 : nullptr;
    frame.scene_color_texture  = want_scene_color_
                               ? scene_color_capture_->history_texture() : nullptr;
    if (frame.scene_color_texture) {
        frame.scene_color_view_proj = scene_color_capture_->history_view_proj();
    }
    frame.scene_light_entities = light_spawner_->light_entities();
    frame.scene_lights         = light_spawner_->light_infos();
    frame.floating_offsets     = light_spawner_->floating_offsets();
    update_features(frame);

    return need_depth_pass;
}

// ── render_frame step: depth-proxy build / transform sync ───────

void FilamentBackend::sync_depth_proxies(
    std::span<const Instance> instances,
    std::span<const int> dirty_instance_indices,
    std::span<const GpuMesh> meshes,
    const MaterialResolver& resolve_material)
{
    profile::Scope profile_scope("Depth proxy synchronization", "Rendering");
    // The proxy renderables mirror the visible scene's opaque geometry into the
    // depth view's proxy Scene, sharing the main VB/IB and the shared
    // `heaven_depth` MaterialInstance (owned by depth_prepass_). Build them ONCE
    // — deferred to the first frame a consumer needs depth, by which point the
    // scene geometry is uploaded and the depth material exists (mirroring how
    // grass / lens flares defer their build). build() leaves built() false if
    // the depth material instance or proxy Scene is not ready yet, so this
    // retries on a later frame; thereafter only transforms are synced so the
    // depth silhouette tracks animated islands / skinned meshes without
    // regenerating geometry.
    if (!depth_proxy_builder_->built()) {
        depth_proxy_builder_->build(
            core_, *mesh_store_,
            depth_prepass_->material(),
            depth_prepass_->masked_material(),
            *texture_store_,
            depth_prepass_->proxy_scene(),
            instances, meshes, resolve_material,
            config_.tessellation.scale, config_.tessellation.distance,
            config_.features.gpu_instancing,
            instancing_excluded_mesh_indices(meshes, resolve_material),
            config_.features.gpu_skinning, config_.tessellation.enabled);
    } else {
        depth_proxy_builder_->update_transforms(
            core_, instances, dirty_instance_indices, depth_proxy_refresh_pending_);
    }
    // This is independent of presentation: updates are queued before
    // beginFrame, including when that frame is rejected. A failed build must
    // retain the refresh request until a later successful synchronization.
    depth_proxy_refresh_pending_ = !depth_proxy_builder_->built();
}

// Single source of the skinned-mesh-index set shared by SceneBuilder and
// DepthProxyBuilder. A mesh is skinned when any of its surfaces was
// uploaded from an animated source, including CPU and bone-limit fallback.
// Returns empty when GPU instancing is disabled — the per-instance path is then
// used for everything (Shipping_Look parity). Because the grouping helper is
// pure and deterministic, giving both builders this identical set guarantees
// identical instanced chunks/members, so the depth silhouette cannot drift from
// the visible instanced scene.
std::unordered_set<int> FilamentBackend::instancing_excluded_mesh_indices(
    std::span<const GpuMesh> meshes,
    const MaterialResolver& resolve_material) const
{
    std::unordered_set<int> excluded;
    if (!config_.features.gpu_instancing) return excluded;
    for (int mi = 0; std::cmp_less(mi, meshes.size()); ++mi) {
        for (const auto& surf : meshes[mi].surfaces) {
            // Animated_Objects are never instanced: they keep their
            // own deformation path, including CPU and bone-limit fallback.
            if (mesh_store_->skinned_info(surf.handle).skinned_source) {
                excluded.insert(mi);
                break;
            }
            // Alpha-masked foliage is excluded too — an instanced masked depth
            // proxy writes a wrong silhouette into the half-res scene-depth
            // texture, so volumetric fog / god rays / SSGI composite in front
            // of the see-through trees (dithered halos). Keep foliage on the
            // proven per-instance path; opaque repeated meshes still instance.
            if (resolve_material(meshes[mi].path, surf.name).alpha_ref > 0.0f) {
                excluded.insert(mi);
                break;
            }
        }
    }
    return excluded;
}

// Prepare UI resources before Filament commits surface-material descriptors in
// beginFrame. Building ImGui commands after rendering the scene leaves newly
// created/modified overlay materials uncommitted for the overlay draw.
bool FilamentBackend::prepare_overlay(int viewport_w, int viewport_h) {
    profile::Scope profile_scope("Build overlay geometry", "UI");
    if (!overlay_enabled_ || !imgui_helper_ || !overlay_draw_) return false;
    overlay_view_->setViewport({0, 0,
        static_cast<uint32_t>(viewport_w),
        static_cast<uint32_t>(viewport_h)});
    imgui_helper_->render(overlay_dt_,
        [this](filament::Engine*, filament::View*) {
            overlay_draw_();
        });
    return true;
}

// ── render_frame step: depth pre-pass + main + composite ────────

bool FilamentBackend::render_views(const Camera& camera,
                                   int viewport_w, int viewport_h,
                                   bool need_depth_pass, bool scene_capture_reserved)
{
    profile::Scope profile_scope("Submit views", "Rendering");
    // Depth pre-pass setup: aim the depth camera and pull post-effect
    // quads out of the scene so they don't pollute the depth render.
    // on_depth_prepass_begin is called for EVERY enabled feature (not
    // just those that request the pass) so passive participants like
    // lens flares — whose alpha quads would write bright depth "voids"
    // that god rays / volfog read as sky — get pulled too.
    if (need_depth_pass) {
        depth_prepass_->aim(camera, viewport_w, viewport_h);
        for (auto& f : render_features_) {
            if (f->enabled()) f->on_depth_prepass_begin(render_ctx_);
        }
    }

    // Scene-capture / composite path (heat haze). A feature opts in per
    // frame via wants_scene_capture(); if so it points the MAIN view at
    // its capture target in begin_scene_capture() and renders its own
    // composite view after the main view. When no feature wants capture,
    // the main view renders straight to the swap chain — unless the
    // scene-colour capture path (SSGI) claims it below.
    // HDR display output: ensure the fp16 HDR scene target and bind the encode
    // quad's source BEFORE beginFrame (descriptor updates must be outside any
    // render pass). When active, every pass that would target the swap chain is
    // redirected to this target, and the encode pass (below) PQ-encodes it to
    // the swap chain as the final step. final_rt is nullptr on the SDR path, so
    // all the setRenderTarget(final_rt) calls keep SDR behaviour identical.
    hdr_active_ = false;
    if (hdr_ && hdr_output_) {
        // ensure() may resize the targets. Do not let a borrowed view retain
        // the previous target across its destruction.
        if (overlay_view_) overlay_view_->setRenderTarget(nullptr);
        hdr_active_ = hdr_output_->ensure(viewport_w, viewport_h);
        if (!hdr_active_) {
            throw std::runtime_error("HDR output encoding could not be initialized");
        }
    }
    filament::RenderTarget* const final_rt = hdr_active_ ? hdr_output_->scene_rt() :
        (frame_generation_ ? frame_generation_->scene_target() : nullptr);
    render_ctx_.output_target = final_rt;

    IRenderFeature* capture_feature = nullptr;
    IRenderFeature* scene_color_feature = nullptr;
    bool scene_color_active = false;
    {
        FrameContext cf;
        cf.camera     = &camera;
        cf.viewport_w = viewport_w;
        cf.viewport_h = viewport_h;
        for (auto& f : render_features_) {
            if (f->enabled() && f->wants_scene_capture(cf)) {
                capture_feature = f.get();
                break;
            }
        }

        // Scene-colour capture path (SSGI). Active only when a feature wants the
        // rendered scene colour and ordinary capture arbitration permits it.
        // A temporal heat field retains the ordinary composite's reservation
        // even though it no longer redirects the main-view render target.
        // The main view renders CLEAN (the SSGI quad lives in the feature's own
        // composite view, not the main scene) into a stable capture texture,
        // which we blit to the swap chain; SSGI then composites its bounce OVER
        // that blitted scene, and the clean texture is copied into the history
        // target for the next frame. That keeps SSGI out of the history it
        // gathers from and avoids alternating the main view's render target
        // under Filament's temporal post-processing.
        scene_color_active = want_scene_color_ && !capture_feature && !scene_capture_reserved &&
                             scene_color_capture_->valid();
        if (scene_color_active) {
            for (auto& f : render_features_) {
                if (f->enabled() && f->wants_scene_color()) {
                    scene_color_feature = f.get();
                    break;
                }
            }
        }

        if (capture_feature) {
            capture_feature->begin_scene_capture(render_ctx_, cf);
        } else if (scene_color_active) {
            scene_color_capture_->aim(camera, viewport_w, viewport_h);
            view_->setRenderTarget(scene_color_capture_->current_rt());
            // The blit composite lands on the HDR scene target under HDR (so the
            // encode pass picks it up), or the swap chain (nullptr) on SDR.
            scene_color_capture_->set_output_target(final_rt);
        } else {
            // Direct path: render straight to the swap chain (SDR) or the HDR
            // scene target (HDR).
            view_->setRenderTarget(final_rt);
        }
    }

    const bool overlay_ready = prepare_overlay(viewport_w, viewport_h);
    const auto overlay_blend_mode = overlay_ready
        ? overlay_view_->getBlendMode() : filament::View::BlendMode::TRANSLUCENT;
    const bool generating = frame_generation_ && frame_generation_->scene_target();
    if(generating && overlay_ready) frame_generation_->bind_ui(*overlay_view_);
    if (hdr_active_) {
        if (overlay_ready) {
            hdr_output_->bind_sdr_layer(*overlay_view_);
        }
        hdr_output_->prepare(viewport_w, viewport_h, true, overlay_ready);
    }

    // ── Render ──────────────────────────────────────────────────
    // Inside beginFrame: render the depth pre-pass (post-effect quads
    // pulled), re-add the quads, then render the main view + composites.
    bool depth_quads_pulled = need_depth_pass;
    bool presented = false;
    prepare_screenshot_target(viewport_w, viewport_h);
    const auto input_begin_lo = input_response_ ? InputResponseRecorder::now_ns() : 0;
    const bool accepted = renderer_->beginFrame(swapchain_, capture_frame_timestamp());
    const auto input_begin_hi = input_response_ ? InputResponseRecorder::now_ns() : 0;
    if (accepted) {
        if (need_depth_pass) {
            // Render the depth pre-pass while the post-effect quads are
            // removed from the scene.
            { profile::Scope submit_scope("Auxiliary depth view submission", "Rendering"); renderer_->render(depth_prepass_->view()); }
            for (auto& f : render_features_) {
                if (f->enabled()) f->on_depth_prepass_end(render_ctx_);
            }
            depth_quads_pulled = false;
        }
        if(generating) {
            if (particle_feature_) particle_feature_->render_temporal_distortion(render_ctx_);
            frame_generation_->render_temporal();
        }

        // Render the main view. The post-effect quads are back in the
        // scene and sample the current frame's depth. With the composite
        // path enabled this writes to the feature's capture texture
        // instead of the swap chain.
        { profile::Scope submit_scope("Main scene view submission", "Rendering"); renderer_->render(view_); }

        // Composite pass: the capture feature blits the captured scene
        // to the swap chain and draws its overlay (heat-haze) quads.
        if (capture_feature) {
            { profile::Scope submit_scope("Heat haze composite submission", "Rendering"); capture_feature->render_composite(render_ctx_); }
        } else if (scene_color_active) {
            // SSGI scene-colour path: the CLEAN main view rendered into the
            // stable capture texture; blit it to the display, then draw the
            // SSGI bounce OVER it (the SSGI quad is in the feature's own view,
            // not the captured main view), so SSGI never gathers its own output.
            // Finally copy this frame's CLEAN render into the history texture
            // used by next frame's gather.
            { profile::Scope submit_scope("Scene color blit submission", "Rendering"); scene_color_capture_->render_blit(); }
            if (scene_color_feature) {
                { profile::Scope submit_scope("SSGI composite submission", "Rendering"); scene_color_feature->render_scene_color_composite(render_ctx_, final_rt); }
            }
            { profile::Scope submit_scope("Scene history copy submission", "Rendering"); scene_color_capture_->render_history_copy(); }
            scene_color_capture_->advance(camera, viewport_w, viewport_h);
        }

        // SDR draws UI directly over the scene. HDR draws its unchanged sRGB
        // shader into a separate target, then converts and composites those
        // colors in linear Rec.2020 before applying PQ exactly once.
        if (overlay_ready) {
            { profile::Scope submit_scope("UI view submission", "Rendering"); renderer_->render(overlay_view_); }
        }
        if (hdr_active_) {
            { profile::Scope submit_scope("HDR encode submission", "Rendering"); hdr_output_->encode(); }
        }

        if(generating) {
            frame_generation_->render_composite();
            frame_generation_->submit(true,camera);
        }
        else if(frame_generation_) frame_generation_->submit(true,camera);
        submit_screenshot(viewport_w, viewport_h);
        { profile::Scope submit_scope("End frame submission", "Rendering"); renderer_->endFrame(); }
        if (input_response_) {
            input_response_->accepted_frame(input_response_attempt_, input_response_submission_,
                input_begin_lo, input_begin_hi, overlay_ready);
        }
        finish_screenshot();
        presented = true;

    }
    if(!presented && frame_generation_) frame_generation_->submit(false,camera);
    if(generating && overlay_ready) frame_generation_->unbind_ui();
    if (hdr_active_ && overlay_ready) {
        overlay_view_->setRenderTarget(nullptr);
        overlay_view_->setBlendMode(overlay_blend_mode);
    }

    // If beginFrame() returned false the depth pre-pass never ran, so the
    // quads pulled by on_depth_prepass_begin were never re-added inside the
    // frame above. Re-add them now so the scene + each feature's in_scene_
    // stay consistent for the next frame and for any runtime toggle (the
    // add/remove in on_enabled_changed assumes the renderables really are in
    // the scene while enabled). This runs OUTSIDE any render pass.
    if (depth_quads_pulled) {
        for (auto& f : render_features_) {
            if (f->enabled()) f->on_depth_prepass_end(render_ctx_);
        }
    }
    return presented;
}
void FilamentBackend::present() {
    // Filament handles presentation internally via endFrame()
    // Nothing to do here for the OpenGL backend
}

void FilamentBackend::request_frame_generation(FrameGenerationMode mode) {
    config_.frame_generation=mode;
    if(!core_.engine) return;
    bool trace_requested=false;
#if HEAVEN_HAS_FSR3
    trace_requested=frame_generation_platform_ &&
        engine_->getPlatform()==frame_generation_platform_.get() &&
        frame_generation_platform_->presentation_trace_requested();
#endif
    // An explicit presentation diagnostic also needs accepted real-source IDs
    // while generation is Off. The existing Runtime's inactive path queues only
    // that native attribution callback; ordinary Off creates no Runtime.
    if(!frame_generation_ && (mode!=FrameGenerationMode::Off || trace_requested)) {
        // A Streamline-created device is tied to that provider until backend
        // recreation. Never also interpose the FSR swap chain on its resources.
        const auto select_fsr_platform = [&]() -> FrameGenerationPlatform* {
#if HEAVEN_HAS_FSR3
            if (engine_->getBackend() != filament::Engine::Backend::VULKAN) return nullptr;
#if HEAVEN_HAS_DLSS
            if (dlss_platform_) return nullptr;
#endif
            return frame_generation_platform_.get();
#else
            return nullptr;
#endif
        };
        const auto select_dlss_platform = [&]() -> DlssPlatform* {
#if HEAVEN_HAS_DLSS
            return engine_->getBackend() == filament::Engine::Backend::VULKAN ? dlss_platform_.get() : nullptr;
#else
            return nullptr;
#endif
        };
        frame_generation_=std::make_unique<FrameGenerationRuntime>(core_, select_fsr_platform(), select_dlss_platform());
    }
    if(frame_generation_) frame_generation_->request(mode);
}

void FilamentBackend::destroy_frame_generation() {
    if(!frame_generation_) return;
    frame_generation_->drain();
    frame_generation_->unbind_ui();
    if(view_) view_->setRenderTarget(nullptr);
    if(overlay_view_) overlay_view_->setRenderTarget(nullptr);
    if(scene_color_capture_) scene_color_capture_->set_output_target(nullptr);
    for(auto& feature:render_features_) feature->release_shared_targets(render_ctx_);
    render_ctx_.output_target=nullptr;
    frame_generation_.reset();
}

void FilamentBackend::begin_application_frame(uint64_t application_frame) {
    if (frame_generation_) frame_generation_->begin_application_frame(application_frame);
}
void FilamentBackend::end_application_simulation() {
    if (frame_generation_) frame_generation_->end_simulation();
}
void FilamentBackend::native_window_message(uint32_t message) {
    if (frame_generation_) frame_generation_->native_window_message(message);
}

FrameGenerationStatus FilamentBackend::frame_generation_status() const {
    return frame_generation_ ? frame_generation_->status() : FrameGenerationStatus{};
}
#if defined(HEAVEN_FG_FAULT_INJECTION) && HEAVEN_FG_FAULT_INJECTION
bool FilamentBackend::debug_frame_generation_out_of_date_once() {
#if HEAVEN_HAS_FSR3
    if (frame_generation_platform_ && frame_generation_) {
        frame_generation_platform_->debug_out_of_date_once();
        return true;
    }
#endif
    return false;
}
bool FilamentBackend::debug_frame_generation_work_failure_once() {
#if HEAVEN_HAS_FSR3
    if (frame_generation_platform_ && frame_generation_) {
        frame_generation_platform_->debug_generated_work_failure_once();
        return true;
    }
#endif
    return false;
}
uint64_t FilamentBackend::debug_frame_generation_work_failure_source() const {
#if HEAVEN_HAS_FSR3
    if (frame_generation_platform_)
        return frame_generation_platform_->debug_generated_work_failure_source();
#endif
    return 0;
}
uint64_t FilamentBackend::debug_frame_generation_provider_attempts() const {
    return frame_generation_ ? frame_generation_->debug_provider_record_attempts() : 0;
}
#endif

void FilamentBackend::set_deformable_surface_topology(
        uint64_t surface_handle, std::span<const uint32_t> indices) {
    mesh_store_->set_deformation_topology(surface_handle, indices);
}

Result<void> FilamentBackend::update_mesh_vertices(uint64_t surface_handle,
                                           const Vertex* vertices,
                                           uint32_t vertex_count) {
    auto result = mesh_store_->update_vertices(surface_handle, vertices, vertex_count);
    if (frame_generation_) {
        if (result) frame_generation_->set_positions(surface_handle,{vertices,vertex_count});
        else frame_generation_->invalidate_history();
    }
    return result;
}

// ── Per-frame GPU skinning bone update ──────────────────────────

// Push the interpolated bone matrices for one Animated_Object to its
// renderable(s). SceneBuilder recorded every renderable built with
// .skinning() enabled under its mesh index (the caster + non-caster split
// means up to two entities share the same bone set), so we route the same
// matrices to each. RenderableManager::setBones updates ONLY the bone
// transforms — no VB/IB rebuild — satisfying the build-once discipline
// An unknown / non-skinned mesh index reports no entities and is
// a safe no-op.
Result<void> FilamentBackend::update_skinned_bones(
        int mesh_index, std::span<const glm::mat4> bone_matrices) {
    if(frame_generation_) frame_generation_->set_bones(mesh_index,bone_matrices);
    if (!engine_) {
        return std::unexpected(Error("Filament engine not initialized"));
    }
    if (!scene_builder_) {
        return {};
    }
    auto entities = scene_builder_->skinned_entities(mesh_index);
    std::span<const utils::Entity> proxy_entities =
        depth_proxy_builder_
            ? depth_proxy_builder_->skinned_proxy_entities(mesh_index)
            : std::span<const utils::Entity>{};
    if ((entities.empty() && proxy_entities.empty()) || bone_matrices.empty()) {
        return {};
    }

    // Convert glm::mat4 → filament::math::mat4f once; the same bone set is
    // shared by every renderable of the object.
    // Reused scratch: called once per animated object per frame.
    auto& mats = skinned_bone_scratch_;
    mats.clear();
    mats.reserve(bone_matrices.size());
    for (const auto& m : bone_matrices) {
        mats.push_back(glm_to_filament(m));
    }

    auto& rcm = engine_->getRenderableManager();
    for (const auto& entity : entities) {
        auto ri = rcm.getInstance(entity);
        if (!ri) continue;
        rcm.setBones(ri, mats.data(),
                     static_cast<size_t>(mats.size()), /*offset=*/0);
    }
    // Push the SAME matrices to the depth-proxy renderables so the linear-depth
    // silhouette tracks the animated mesh in lockstep with the visible scene
    // (otherwise the depth proxy stays at the rest pose and the screen-space
    // depth consumers composite atmosphere in front of the moving mesh).
    for (const auto& entity : proxy_entities) {
        auto ri = rcm.getInstance(entity);
        if (!ri) continue;
        rcm.setBones(ri, mats.data(),
                     static_cast<size_t>(mats.size()), /*offset=*/0);
    }
    return {};
}

// Whether the Animated_Object at `mesh_index` is actually GPU-skinned this run
// (per-object fallback). The decision is only knowable once the
// persistent scene has been built — SceneBuilder records every skinning-enabled
// renderable under its mesh index during build(). Until then we report
// std::nullopt so the main loop defers skinning that object for the frame
// (its renderable, if any, simply shows its rest pose). Once built, a non-empty
// skinned-entity list means GPU skinning took effect; an empty one means the
// skinned upload/enable did not (e.g. the bone count exceeded Filament's limit,
// so MeshStore left the surfaces unmarked), and the object must fall back to the
// CPU_Skinning_Path.
std::optional<bool> FilamentBackend::gpu_skinning_active(int mesh_index) const {
    if (!scene_builder_ || !scene_builder_->built()) {
        return std::nullopt;
    }
    return !scene_builder_->skinned_entities(mesh_index).empty();
}

} // namespace heaven
