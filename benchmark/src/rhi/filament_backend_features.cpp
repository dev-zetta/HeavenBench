/*
 * HeavenBench — Filament RHI Backend: render features
 *
 * Builds the shared RenderContext and registers, updates and destroys the
 * IRenderFeature set. Part of FilamentBackend; see filament_backend.cpp.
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

void FilamentBackend::build_render_context() {
    render_ctx_.engine    = engine_;
    render_ctx_.scene     = scene_;
    render_ctx_.view      = view_;
    render_ctx_.renderer  = renderer_;
    render_ctx_.camera    = fil_camera_;
    render_ctx_.resources = this;

    if (asset_file_system_) {
        render_ctx_.assets = asset_file_system_;
        texture_store_->set_asset_file_system(asset_file_system_);
    }

    render_ctx_.paths = path_resolver_;

    // Non-owning core bundle for the collaborator subsystems.
    core_.engine   = engine_;
    core_.scene    = scene_;
    core_.view     = view_;
    core_.renderer = renderer_;
    core_.camera   = fil_camera_;

    variable_rate_shading_ = std::make_unique<VariableRateShadingController>(core_);

    // Construct backend-owned collaborator subsystems now that the core
    // objects exist. They create their GPU resources lazily on first use.
    depth_prepass_ = std::make_unique<DepthPrePass>(core_);
    depth_proxy_builder_ = std::make_unique<DepthProxyBuilder>();
    depth_proxy_refresh_pending_ = true;
    scene_color_capture_ = std::make_unique<SceneColorCapture>(core_);
    if (hdr_) {
        if (!hdr_output_) hdr_output_ = std::make_unique<HdrOutput>(core_);
        hdr_output_->set_luminance(config_.hdr_paper_white_nits, config_.hdr_peak_nits);
    }
    scene_builder_ = std::make_unique<SceneBuilder>();
    light_spawner_ = std::make_unique<SceneLightSpawner>();
    lighting_      = std::make_unique<LightingSystem>(core_);
    request_frame_generation(config_.frame_generation);
}

void FilamentBackend::init_features(const AppConfig& config) {
    // Massive foliage already contains the full baseline grass population.
    // Keep the legacy grass feature registered for runtime fallback and test
    // visibility, but start it disabled whenever massive foliage is active so
    // a default run does not draw two complete meadows.
    {
        AppConfig grass_config = config;
        if (config.features.massive_foliage) {
            grass_config.features.grass = false;
        }
        auto gr = std::make_unique<GrassFeature>();
        grass_feature_ = gr.get();
        gr->init(render_ctx_, grass_config);
        render_features_.push_back(std::move(gr));
    }

    // Massive foliage — build-once geometry feature modeled on GrassFeature
    // Disabled by default (config.features.massive_foliage), so a
    // flagless run is Shipping_Look-equivalent. The raw pointer is a
    // non-owning observer for build-once instrumentation only (mirrors
    // grass_feature_), read by debug_build_counters(); render_features_ owns
    // the feature. Registered exactly once here (smoke test 10.4 asserts
    // exactly one "massive-foliage" feature).
    {
        auto mf = std::make_unique<MassiveFoliageFeature>();
        massive_foliage_feature_ = mf.get();
        mf->init(render_ctx_, config);
        render_features_.push_back(std::move(mf));
    }

    // Particles + heat haze — GPU billboard emitters built lazily once
    // the loader hands over the scene emitters (set_particle_emitters).
    {
        auto pf = std::make_unique<ParticleFeature>();
        particle_feature_ = pf.get();
        pf->init(render_ctx_, config);
        render_features_.push_back(std::move(pf));
    }

    // Lens flares — halo quads anchored to warm luminaires. Built
    // lazily once the backend has spawned the scene lights and handed
    // them over via FrameContext::scene_lights.
    {
        auto lf = std::make_unique<LensFlareFeature>();
        lens_flare_feature_ = lf.get();
        lf->init(render_ctx_, config);
        render_features_.push_back(std::move(lf));
    }

    // God rays — depth-pre-pass participant. Init before clouds so its
    // entity priority ordering relative to other transparent quads
    // matches the legacy inline order.
    {
        auto gr = std::make_unique<GodraysFeature>();
        godrays_feature_ = gr.get();
        gr->init(render_ctx_, config);
        render_features_.push_back(std::move(gr));
    }

    // Volumetric fog — depth-pre-pass participant. Init before god
    // rays in the render order via lower entity priority (set in the
    // feature), but registering here is order-independent.
    {
        auto vf = std::make_unique<VolfogFeature>();
        volfog_feature_ = vf.get();
        vf->init(render_ctx_, config);
        render_features_.push_back(std::move(vf));
    }

    // Clouds — dormant by default (sky-quad seam). First migrated
    // feature; others follow as the backend is decomposed.
    {
        auto cloud = std::make_unique<CloudFeature>();
        cloud_feature_ = cloud.get();
        cloud->init(render_ctx_, config);
        render_features_.push_back(std::move(cloud));
    }

    // Volumetric clouds — raymarched cloud layer that supersedes the
    // dormant CloudFeature above. Disabled by default; depth
    // pre-pass participant. Registered exactly once here.
    {
        auto vc = std::make_unique<VolumetricCloudFeature>();
        volumetric_cloud_feature_ = vc.get();
        vc->init(render_ctx_, config);
        render_features_.push_back(std::move(vc));
    }

    // SSGI — screen-space one-bounce global illumination. Disabled by default
    // depth pre-pass participant. Registered exactly once
    // here (smoke test 9.5 asserts exactly one "ssgi" feature).
    {
        auto ssgi = std::make_unique<SsgiFeature>();
        ssgi_feature_ = ssgi.get();
        ssgi->init(render_ctx_, config);
        render_features_.push_back(std::move(ssgi));
    }

    // Sky-sphere — the visible procedural sky. Detaching/attaching
    // Filament's cubemap Skybox to match this feature's enabled state
    // is handled in setup_lighting(); init it here so the sphere
    // entity exists before the first frame.
    {
        auto sky = std::make_unique<SkyFeature>();
        sky_feature_ = sky.get();
        sky->init(render_ctx_, config);
        render_features_.push_back(std::move(sky));
    }

    // Wind debug arrows — cloth-simulation visualization. Owns no
    // renderables until the main loop pushes arrows via
    // set_wind_debug_arrows() (only when `--wind-debug` is enabled).
    {
        auto wa = std::make_unique<WindArrowsFeature>();
        wind_arrows_feature_ = wa.get();
        wa->init(render_ctx_, config);
        render_features_.push_back(std::move(wa));
    }

    // Rain — falling precipitation + splashes (weather spec).
    // Build-once geometry on the first active frame, animated through
    // uniforms thereafter; renders nothing only while Rain_Intensity is 0
    // (e.g. via `--rain-intensity 0` or `--no-rain`). The default intensity
    // is now medium (0.5), so the default run renders the storm. The raw
    // pointer is a non-owning observer for build-once instrumentation
    // only (mirrors grass_feature_), read by debug_build_counters();
    // render_features_ owns the feature.
    {
        auto rf = std::make_unique<RainFeature>();
        rain_feature_ = rf.get();
        rf->init(render_ctx_, config);
        render_features_.push_back(std::move(rf));
    }

    // Wet-surface reflections + wetness shading (Weather_System wetness
    // response + the selected modern technique). Owns no
    // renderables — it sets a per-view material global and retunes SSR,
    // restoring exact Shipping_Look parity when disabled or at intensity
    // 0. No observer pointer needed (it exposes no build counters).
    {
        auto wr = std::make_unique<WetReflectionsFeature>();
        wet_reflections_feature_ = wr.get();
        wr->init(render_ctx_, config);
        render_features_.push_back(std::move(wr));
    }

    // Advanced material shading models (Group A —).
    // A thin coordinating feature (the WetReflectionsFeature precedent): it owns
    // NO renderables. It carries the Group-A EnabledModels from
    // AppConfig::features into the MaterialInstanceCache's Material_Model_Selector
    // before the scene is built — its init() runs here, ahead of the first
    // render_frame where the scene is built and the cache bakes a
    // MaterialInstance per surface — and restores the Shipping_Look assignment
    // when every model is disabled (≤1/255 parity). The cache is an
    // existing backend infrastructure subsystem, borrowed by a non-owning
    // pointer, so NO per-effect member is added to FilamentBackend
    // Registered exactly once here (the structural test 10.2
    // asserts exactly one "advanced-materials" feature).
    {
        auto am = std::make_unique<AdvancedMaterialsFeature>(mat_cache_.get());
        am->init(render_ctx_, config);
        render_features_.push_back(std::move(am));
    }
}

void FilamentBackend::update_features(const FrameContext& frame) {
    const bool log_startup_timing = frame_count_ <= 2;
    auto total_start = startup_timer_now();
    bool printed_any = false;
    for (auto& f : render_features_) {
        if (!f->enabled()) continue;
        profile::Scope feature_scope(f->name(), "Render feature update");
        auto feature_start = startup_timer_now();
        f->update(render_ctx_, frame);
        const double elapsed = startup_elapsed_ms(feature_start);
        if (log_startup_timing && elapsed >= 1.0) {
            std::printf("  [startup] feature %-26s %8.2f ms\n",
                        f->name(), elapsed);
            printed_any = true;
        }
    }
    const double total = startup_elapsed_ms(total_start);
    if (log_startup_timing && (printed_any || total >= 1.0)) {
        std::printf("  [startup] %-34s %8.2f ms\n",
                    "render feature updates", total);
    }
}

void FilamentBackend::destroy_features() {
    // Each migrated feature owns its GPU resources and frees them in
    // its own destroy(); call those before the core engine teardown.
    if (grass_feature_) {
        grass_feature_->destroy(render_ctx_);
        grass_feature_ = nullptr;
    }
    if (massive_foliage_feature_) {
        massive_foliage_feature_->destroy(render_ctx_);
        massive_foliage_feature_ = nullptr;
    }
    if (cloud_feature_) {
        cloud_feature_->destroy(render_ctx_);
        cloud_feature_ = nullptr;
    }
    if (volumetric_cloud_feature_) {
        volumetric_cloud_feature_->destroy(render_ctx_);
        volumetric_cloud_feature_ = nullptr;
    }
    if (godrays_feature_) {
        godrays_feature_->destroy(render_ctx_);
        godrays_feature_ = nullptr;
    }
    if (ssgi_feature_) {
        ssgi_feature_->destroy(render_ctx_);
        ssgi_feature_ = nullptr;
    }
    if (volfog_feature_) {
        volfog_feature_->destroy(render_ctx_);
        volfog_feature_ = nullptr;
    }
    if (sky_feature_) {
        sky_feature_->destroy(render_ctx_);
        sky_feature_ = nullptr;
    }
    if (particle_feature_) {
        particle_feature_->destroy(render_ctx_);
        particle_feature_ = nullptr;
    }
    if (lens_flare_feature_) {
        lens_flare_feature_->destroy(render_ctx_);
        lens_flare_feature_ = nullptr;
    }
    if (wind_arrows_feature_) {
        wind_arrows_feature_->destroy(render_ctx_);
        wind_arrows_feature_ = nullptr;
    }
    if (rain_feature_) {
        rain_feature_->destroy(render_ctx_);
        rain_feature_ = nullptr;
    }
    render_features_.clear();
    wet_reflections_feature_ = nullptr;
}

} // namespace heaven
