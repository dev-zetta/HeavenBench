/*
 * HeavenBench — Filament RHI Backend: lifetime, resources and configuration
 *
 * Implements the IRhiBackend interface using Google's Filament rendering engine.
 * This replaces the hand-rolled OpenGL 4.5 multi-pass pipeline with Filament's
 * built-in PBR renderer, shadow mapping, and post-processing.
 *
 * The FilamentBackend implementation is split across:
 *   filament_backend.cpp             construction/teardown, resources, pipelines,
 *                                    reload, weather/live config, resize, debug
 *   filament_backend_features.cpp    render-feature registration and lifetime
 *   filament_backend_frame.cpp       render_frame and its per-frame steps
 *   filament_backend_overlay.cpp     Dear ImGui overlay (filagui) + SDL input
 *   filament_backend_platform.cpp    native window handles, GPU/driver identity
 *   filament_backend_screenshot.cpp  asynchronous screenshot readback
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

// ── Helper: convert glm::mat4 to filament::math::mat4f ─────────
// (now shared via rhi/filament_util.h — glm_to_filament)

// ── Constructor / Destructor ────────────────────────────────────

FilamentBackend::FilamentBackend(SDL_Window* window, const AppConfig& config,
        GpuDiagnosticsOptions diagnostics)
    : window_(window), hdr_(config.hdr)
{
    config_ = config;
    // Create Filament engine — prefer Vulkan for best performance on modern GPUs
    filament::Engine::Config engine_config;
    engine_config.driverHandleArenaSizeMB = 32;
    // Reduce command buffer depth for lower input latency
    // Default is 3 MB (3 frames). Use 1 MB (1 frame) for minimal latency.
    engine_config.commandBufferSizeMB = 2;
    engine_config.minCommandBufferSizeMB = 1;
    // Per-render-pass arena and per-frame high-level command buffer.

    // Point/spot-light shadows render a full-scene depth pass *per shadow-casting
    // light* (cube maps cost 6 faces each). With the default shadow-light budget
    // that adds dozens of extra render passes per frame, each emitting its own
    // batch of high-level draw commands. Filament allocates those commands from
    // the per-frame command buffer, which in turn lives inside the per-render-pass
    // arena. With the stock sizes (arena 3 MiB, per-frame commands 2 MiB) the
    // extra shadow passes overflow the arena, which Filament reports as
    // "RenderPass arena is full, using slower system heap". That heap fallback
    // stalls the render thread (camera lag at high FPS) and the command-buffer
    // pressure surfaces as shadow/light flicker. Sizing the arena up so the
    // shadow passes fit removes the fallback; leave >=1 MiB headroom in the arena
    // beyond perFrameCommandsSizeMB as Filament requires.
    engine_config.perRenderPassArenaSizeMB = 16;
    engine_config.perFrameCommandsSizeMB   = 12;

    uint32_t vulkan_window_flags = SDL_WINDOW_VULKAN;
#ifdef __APPLE__
    // SDL_Metal_CreateView converts the window flag after the first engine is
    // created. Reinitializing a backend for that same layer still uses Vulkan.
    vulkan_window_flags |= SDL_WINDOW_METAL;
#endif
    const bool vulkan_window = (SDL_GetWindowFlags(window) & vulkan_window_flags) != 0;
    if (vulkan_window) {
        filament::backend::Platform* presentation_platform = nullptr;
#if HEAVEN_HAS_FSR3
        frame_generation_platform_ = std::make_unique<FrameGenerationPlatform>();
        presentation_platform = frame_generation_platform_.get();
#endif
#if HEAVEN_HAS_DLSS
        if (config_.frame_generation == FrameGenerationMode::Dlss) {
            DlssBootstrapOptions options;
            if (const char* directory = std::getenv("HEAVEN_DLSS_PLUGIN_DIR"))
                options.plugin_directory = directory;
            if (const char* project = std::getenv("HEAVEN_DLSS_PROJECT_ID"))
                options.project_id = project;
            options.engine_version = HEAVENBENCH_VERSION;
            dlss_platform_ = std::make_unique<DlssPlatform>(options);
            presentation_platform = dlss_platform_.get();
        }
#endif
        if (!presentation_platform) {
#ifdef __ANDROID__
            ordinary_vulkan_platform_ = std::make_unique<filament::backend::VulkanPlatformAndroid>();
#elifdef _WIN32
            ordinary_vulkan_platform_ = std::make_unique<filament::backend::VulkanPlatformWindows>();
#elifdef __APPLE__
            ordinary_vulkan_platform_ = std::make_unique<filament::backend::VulkanPlatformApple>();
#else
            ordinary_vulkan_platform_ = std::make_unique<filament::backend::VulkanPlatformLinux>();
#endif
            presentation_platform = ordinary_vulkan_platform_.get();
        }
        // Enable the optional device feature before creation so live Off/2x1/2x2
        // changes need no device rebuild. Other Filament clients retain the default.
        static_cast<filament::backend::VulkanPlatform*>(presentation_platform)
            ->setFragmentShadingRateEnabled(true);
        static_cast<filament::backend::VulkanPlatform*>(presentation_platform)
            ->setGpuDiagnosticsEnabled(diagnostics.enabled, diagnostics.shader_internal_representations);
        engine_ = filament::Engine::Builder()
            .backend(filament::Engine::Backend::VULKAN)
            .platform(presentation_platform)
            .config(&engine_config)
            .build();
    }

#ifndef __APPLE__
    if (!engine_ && !hdr_) {
        // Fall back to OpenGL if Vulkan isn't available
        std::printf("FilamentBackend: Vulkan not available, falling back to OpenGL\n");
        engine_ = filament::Engine::Builder()
            .backend(filament::Engine::Backend::OPENGL)
            .config(&engine_config)
            .build();
    }
#endif

    if (!engine_) {
        std::fprintf(stderr, "FilamentBackend: Failed to create Filament engine\n");
        return;
    }

    if (hdr_) {
        if (auto supported = validate_hdr_surface(); !supported) {
            initialization_error_ = supported.error().message;
            return;
        }
    }

    // Create swap chain from native window
    void* native_win = get_native_window(window);
    if (!native_win) {
        initialization_error_ = std::format(
            "Cannot create the native rendering surface: {}", SDL_GetError());
        std::fprintf(stderr, "FilamentBackend: Failed to get native window handle\n");
        return;
    }
    // Create swap chain from native window. When HDR output is requested, ask
    // for an HDR10 (PQ / ST.2084, Rec.2020) swap chain; the Vulkan backend
    // requires a high-precision surface format with the HDR10 colorspace.
    // The app preflight above reports ordinary unsupported-display errors;
    // the backend guard also rejects a later compositor mode-change race.
    uint64_t swapchain_flags = 0;
    if (hdr_) {
        swapchain_flags |= filament::SwapChain::CONFIG_HDR10_ST2084;
    }
    swapchain_ = engine_->createSwapChain(native_win, swapchain_flags);

    // Create renderer
    renderer_ = engine_->createRenderer();
    gpu_history_stream_ =
        std::make_unique<filament::FrameHistoryStream>(renderer_);

    // Start unpaced; adaptive rendering configures a finite controller budget
    // when pipelines are ready. Swapchain presentation stays immediate.
    configure_frame_timing(*renderer_, false);

    // Create scene
    scene_ = engine_->createScene();

    // Create view
    view_ = engine_->createView();
    // Cache the selected device's exact qualification once. gpu_info() remains
    // the single owner of GPU-specific queries; ordinary frames read only this bool.
    const auto prepass_device = gpu_info();
    opaque_depth_prepass_device_qualified_ = qualifies_opaque_depth_prepass_device({
        .vulkan = engine_->getBackend() == filament::Engine::Backend::VULKAN,
        .vendor_id = prepass_device.vendor_id,
        .device_id = prepass_device.device_id,
        .driver_family = prepass_device.driver_family,
        .driver_version = prepass_device.driver_version
    });
    view_->setOpaqueDepthPrepassEnabled(false);
    view_->setScene(scene_);

    // Create camera
    camera_entity_ = utils::EntityManager::get().create();
    fil_camera_ = engine_->createCamera(camera_entity_);
    view_->setCamera(fil_camera_);

    // Enable post-processing by default. We use Filament's built-in
    // temporal AA (configured later in setup_post_processing) instead
    // of FXAA: TAA tames the foliage / grass shimmer dramatically and
    // also sharpens texturing via its negative LOD bias. FXAA is left
    // off because the two stack visibly, blurring textures without
    // adding extra anti-aliasing benefit.
    view_->setPostProcessingEnabled(true);
    view_->setAntiAliasing(filament::View::AntiAliasing::NONE);
    // Filament's color-grading dither assumes an 8-bit display-code target.
    // HDR here writes linear Rec.2020 into fp16 before a separate PQ encode;
    // adding 1/255 noise in linear light creates visible near-black grain.
    // Keep SDR display dithering, and retain full precision in the HDR target.
    view_->setDithering(hdr_ ? filament::View::Dithering::NONE
                            : filament::View::Dithering::TEMPORAL);

    std::printf("FilamentBackend: Engine created (%s)\n",
                engine_->getBackend() == filament::Engine::Backend::VULKAN ? "Vulkan" : "OpenGL");

    // Log the actual backend for debugging GPU selection
    if (engine_->getBackend() == filament::Engine::Backend::VULKAN) {
        std::printf("FilamentBackend: Vulkan device selected (use VK_ICD_FILENAMES or MESA_VK_DEVICE_SELECT to override)\n");
    }

    // Texture store needs the engine; create it now that the engine
    // exists so load_texture() works for any caller (the scene loader
    // pulls textures in before init_pipelines()).
    texture_store_ = std::make_unique<TextureStore>(*engine_);

    // Mesh store likewise needs the engine; upload_mesh() is called
    // during scene load before init_pipelines().
    mesh_store_ = std::make_unique<MeshStore>(*engine_);

    // Material instance cache depends on the texture store (for texture
    // handle resolution + placeholders). Base materials are loaded later
    // in init_pipelines().
    mat_cache_ = std::make_unique<MaterialInstanceCache>(*engine_, *texture_store_);

    loading_screen_ =
        std::make_unique<LoadingScreen>(*engine_);
    // The loading splash appears before init_pipelines. It needs the same
    // HDR transfer function and caller-specified luminance as the scene/UI.
    if (hdr_) {
        core_ = {engine_, scene_, view_, renderer_, fil_camera_};
        hdr_output_ = std::make_unique<HdrOutput>(core_);
        hdr_output_->set_luminance(config_.hdr_paper_white_nits, config_.hdr_peak_nits);
    }
}

Result<void> FilamentBackend::validate_hdr_surface() const {
    if (!engine_ || engine_->getBackend() != filament::Engine::Backend::VULKAN) {
        return std::unexpected(Error("--hdr requires the Vulkan renderer"));
    }
    auto* platform = static_cast<filament::backend::VulkanPlatform*>(engine_->getPlatform());
    if (!platform || !bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR ||
        !bluevk::vkDestroySurfaceKHR) {
        return std::unexpected(Error("HDR surface query is unavailable"));
    }
    struct ProbeSurface {
        VkInstance instance;
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        ~ProbeSurface() {
            if (surface != VK_NULL_HANDLE) {
                bluevk::vkDestroySurfaceKHR(instance, surface, nullptr);
            }
        }
    } probe{platform->getInstance()};
    if (!SDL_Vulkan_CreateSurface(window_, probe.instance, &probe.surface)) {
        return std::unexpected(Error(std::format(
            "HDR surface probe failed: {}", SDL_GetError())));
    }
    return require_hdr10_surface([&](std::uint32_t* count, VkSurfaceFormatKHR* formats) {
        return bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR(
            platform->getPhysicalDevice(), probe.surface, count, formats);
    });
}

void FilamentBackend::set_trace_sink(profile::Recorder* recorder) {
    if (recorder && !profile_bridge_) profile_bridge_ = std::make_unique<ProfileBridge>(*recorder);
    if (!recorder) profile_bridge_.reset();
}

void FilamentBackend::set_trace_frame_context(const profile::Context& context) {
    if (!profile_bridge_) return;
    profile_bridge_->update(context);
    if (engine_ && profile_bridge_->recording() && context.capture_id != 0 &&
            context.capture_id != diagnostics_capture_id_ &&
            engine_->getBackend() == filament::Engine::Backend::VULKAN) {
        auto* platform = static_cast<filament::backend::VulkanPlatform*>(engine_->getPlatform());
        platform->requestGpuDiagnosticsSnapshot(utils::profiling::getContext());
        diagnostics_capture_id_ = context.capture_id;
    }
    if (renderer_) renderer_->setProfilerContext(utils::profiling::getContext());
}

TraceCapabilities FilamentBackend::trace_capabilities() const {
    return profile_bridge_ ? profile_bridge_->capabilities() : TraceCapabilities{};
}

void FilamentBackend::set_variable_rate_shading(VariableRateShadingMode mode) {
    config_.variable_rate_shading = mode;
    if (variable_rate_shading_) variable_rate_shading_->apply(mode);
}

VariableRateShadingStatus FilamentBackend::variable_rate_shading_status() const {
    if (variable_rate_shading_) return variable_rate_shading_->status();
    VariableRateShadingStatus status;
    status.requested = config_.variable_rate_shading;
    status.reason = "Rendering pipeline is not initialized";
    return status;
}

void FilamentBackend::set_input_response_context(InputResponseRecorder* recorder,
        uint64_t attempt, uint64_t submission) {
    input_response_ = recorder;
    input_response_attempt_ = attempt;
    input_response_submission_ = submission;
}

FilamentBackend::~FilamentBackend() {
    if (!engine_) return;
    if (input_response_) input_response_->retire_pending("backend destroyed");
    engine_->flushAndWait();
    destroy_frame_generation();

    // Usually finish_screenshot already drained the readback. A skipped frame
    // may still own an unused capture target; detach it before HDR teardown.
    if (screenshot_readback_) finish_screenshot();
    destroy_screenshot_target();

    gpu_history_stream_.reset();
    variable_rate_shading_.reset();
    loading_screen_.reset();

    // Tear down the overlay first: the filagui helper frees its own
    // Scene/Camera/Renderable/textures + ImGui context in its destructor,
    // so reset it (and then the backend-owned overlay View) before the
    // engine is destroyed.
    imgui_helper_.reset();
    if (overlay_view_) {
        engine_->destroy(overlay_view_);
        overlay_view_ = nullptr;
    }

    // Tear down modular render features first — each frees its own
    // GPU resources (entities, material instances, buffers).
    destroy_features();
    if (view_) {
        auto bloom = view_->getBloomOptions();
        bloom.dirt = nullptr;
        bloom.dirtStrength = 0.0f;
        view_->setBloomOptions(bloom);
    }
    render_ctx_.test_scene_assets = nullptr;
    render_test_assets_.reset();

    // Destroy textures — owned by texture_store_, freed when it is
    // reset before the engine is destroyed (below).

    // Destroy mesh resources — owned by mesh_store_, freed when it is
    // reset before the engine is destroyed (below).

    // Destroy scene entities FIRST (they reference material instances),
    // THEN the material cache (instances + base materials).
    if (scene_builder_) scene_builder_->clear(core_);
    mat_cache_.reset();

    // Depth pre-pass resources owned by the DepthPrePass subsystem;
    // freed when depth_prepass_ is destroyed at the end of this dtor.

    // Destroy the one post-process object the backend still owns.
    if (view_) view_->setColorGrading(nullptr);
    color_grading_cache_ = {};
    if (color_grading_) engine_->destroy(color_grading_);
    color_grading_ = nullptr;

    // Sun / moon / skybox / IBL cubemap are owned by the LightingSystem
    // subsystem; reset it before the engine is destroyed.
    lighting_.reset();

    // Scene point/spot lights (emission-derived + world-authored) are
    // owned by the light spawner; destroy them, then reset it.
    if (light_spawner_) light_spawner_->destroy(core_);
    light_spawner_.reset();

    // Depth pre-pass subsystem — frees its View/Camera/RT/textures in
    // its own destructor. Reset before the engine is destroyed.
    // First tear down the depth-proxy renderables (they live in the proxy
    // Scene and reference the shared depth MaterialInstance, both owned by
    // depth_prepass_), so they are destroyed while the engine + proxy Scene
    // are still alive.
    if (depth_proxy_builder_ && depth_prepass_) {
        depth_proxy_builder_->clear(core_, depth_prepass_->proxy_scene());
    }
    depth_proxy_builder_.reset();
    depth_prepass_.reset();

    // Scene-colour capture subsystem — frees its capture/history RTs/textures +
    // blit pipeline in its own destructor. Reset before the engine is destroyed.
    scene_color_capture_.reset();

    // HDR output encode subsystem — frees its fp16 target + encode pipeline in
    // its own destructor. Reset before the engine is destroyed.
    if (view_) view_->setRenderTarget(nullptr);
    hdr_output_.reset();

    // Texture store — frees all textures + placeholders in its own
    // destructor. Reset before the engine is destroyed.
    texture_store_.reset();

    // Mesh store — frees all VB/IB in its own destructor. Reset before
    // the engine is destroyed.
    mesh_store_.reset();

    // Destroy core objects
    if (camera_entity_) {
        engine_->destroyCameraComponent(camera_entity_);
        utils::EntityManager::get().destroy(camera_entity_);
    }

    engine_->destroy(view_);
    engine_->destroy(scene_);
    engine_->destroy(renderer_);
    engine_->destroy(swapchain_);

    filament::Engine::destroy(&engine_);
    ordinary_vulkan_platform_.reset();
#if HEAVEN_HAS_FSR3
    frame_generation_platform_.reset();
#endif
#if HEAVEN_HAS_DLSS
    dlss_platform_.reset();
#endif
    profile_bridge_.reset();
#ifdef __APPLE__
    // The Vulkan surface borrows the layer. Drop SDL's owning view only after
    // Filament's driver has drained and destroyed every native swap chain.
    macos_surface_.reset();
#endif
}

// ── Identification ──────────────────────────────────────────────

std::string FilamentBackend::device_name() const {
    return "Filament (" + render_api_name() + ")";
}

std::string FilamentBackend::api_version() const {
    return "Filament PBR Engine (" + render_api_name() + " backend)";
}

RendererFeatureStats FilamentBackend::renderer_feature_stats() const {
    RendererFeatureStats out;
    if (view_) {
        const auto bloom = view_->getBloomOptions();
        out.bloom_enabled = bloom.enabled;
        out.bloom_strength = bloom.strength;
    }
    out.ibl_prefiltered =
        lighting_ && lighting_->prefiltered_environment();
    out.msaa_requested = config_.features.msaa;
    out.msaa_samples = msaa_resolved_samples_;
    out.msaa_active = config_.features.msaa && msaa_resolved_samples_ > 1;
    out.custom_msaa_resolve = out.msaa_active && msaa_resolved_samples_ >= 4;
    out.alpha_to_coverage = out.msaa_active;
    out.bent_normals = true;
    out.multi_bounce_ao = true;
    out.gpu_instancing = config_.features.gpu_instancing;
    out.gpu_skinning = config_.features.gpu_skinning;
    out.refraction_requested = config_.features.refraction;
    out.refraction_active =
        config_.features.refraction && mat_cache_ &&
        mat_cache_->refraction_enabled();
    out.ao_quality = config_.quality.ao_quality;
    out.sun_shadow_map_size = config_.quality.sun_shadow_map_size;
    out.point_shadow_map_size = config_.quality.point_shadow_map_size;
    out.material_workflow_requested = config_.material_workflow;
    out.material_workflow_active = config_.material_workflow;
    if (mat_cache_) {
        out.compatibility_workflow_surfaces =
            mat_cache_->compatibility_surface_count();
        out.experimental_workflow_surfaces =
            mat_cache_->experimental_surface_count();
        out.compatibility_workflow_instances =
            mat_cache_->compatibility_instance_count();
        out.experimental_workflow_instances =
            mat_cache_->experimental_instance_count();
        out.material_bindings = mat_cache_->material_binding_count();
    }
    if (texture_store_) {
        const auto& stats = texture_store_->stats();
        out.srgb_textures = stats.srgb;
        out.legacy_color_textures = stats.legacy_color;
        out.scalar_textures = stats.scalar;
        out.normal_textures = stats.normal;
        out.hdr_textures = stats.hdr;
        out.texture_fallbacks = stats.fallbacks;
        out.hires_textures = stats.hires;
        out.original_textures = stats.originals;
        out.texture_missing_variant_fallbacks = stats.missing_variants;
        out.texture_unsupported_format_fallbacks = stats.unsupported_formats;
        out.texture_invalid_variant_fallbacks = stats.invalid_variants;
        out.selected_texture_bytes = stats.selected_mip_bytes;
        out.effective_texture_max_dimension = stats.effective_max_dimension;
        out.texture_quality_requested = stats.requested_quality;
        out.texture_quality_active = stats.active_quality;
    }
    out.enabled_render_features = static_cast<uint64_t>(std::count_if(
        render_features_.begin(), render_features_.end(),
        [](const auto& feature) { return feature && feature->enabled(); }));
    out.total_render_features = render_features_.size();
    return out;
}

// ── Resource management: mesh upload ────────────────────────────

// ── Resource management: mesh upload ────────────────────────────
// upload_mesh / update_mesh_vertices were migrated to the MeshStore
// subsystem (rhi/mesh_store.{h,cpp}). The backend's IRhiBackend
// overrides delegate to it.

GpuMesh FilamentBackend::upload_mesh(const Mesh& mesh) {
    return mesh_store_->upload(mesh);
}

GpuMesh FilamentBackend::upload_skinned(const SkinnedMesh& mesh) {
    return mesh_store_->upload_skinned(mesh);
}

void FilamentBackend::release_mesh(const GpuMesh& mesh) {
    mesh_store_->release(mesh);
}

// ── Resource management: texture loading ────────────────────────

// ── Resource management: texture loading ────────────────────────
// load_texture / get_filament_texture were migrated to the TextureStore
// subsystem (rhi/texture_store.{h,cpp}). The backend's IResourceProvider
// overrides delegate to it.

uint64_t FilamentBackend::load_texture(
    const std::string& path, TextureSemantic semantic) {
    return texture_store_->load(path, semantic);
}

filament::Texture* FilamentBackend::get_filament_texture(uint64_t handle) {
    return texture_store_->get(handle);
}

void FilamentBackend::record_external_original_texture(
        uint32_t width, uint32_t height, TextureSemantic semantic,
        bool complete_mip_chain) {
    texture_store_->record_external_original_texture(
        width, height, semantic, complete_mip_chain);
}

filament::Texture* FilamentBackend::placeholder_texture() {
    return texture_store_->placeholder();
}

filament::Texture* FilamentBackend::placeholder_normal_texture() {
    return texture_store_->placeholder_normal();
}

filament::Texture* FilamentBackend::placeholder_depth_texture() {
    return texture_store_->placeholder_depth();
}

// ── Pipeline initialization ─────────────────────────────────────

Result<void> FilamentBackend::init_pipelines(const AppConfig& config) {
    if (!engine_) {
        return std::unexpected(Error("Filament engine not initialized"));
    }

    // Idempotent: bringing the pipeline up twice would rebuild the render
    // context (leaking the composite-pass material instances and resetting the
    // persistent scene/feature state). The renderer only calls this once; the
    // gated smoke harness shares one backend across cases, so a later case may
    // re-request bring-up — treat that as a no-op success.
    if (pipelines_initialized_) {
        return {};
    }
    color_grading_cache_ = {};

    // ── Load compiled base materials ────────────────────────────
    if (auto r = mat_cache_->load_base_materials(); !r) {
        return std::unexpected(r.error());
    }

    // ── Skybox + IBL probe ──────────────────────────────────────
    // The procedural Z-up cubemap + Skybox + IndirectLight probe are
    // built by the LightingSystem (constructed in build_render_context
    // below, then init_environment'd once the core objects exist).

    // ── Create the shared placeholder textures ──────────────────
    // 1×1 white + flat-normal fallbacks for material slots with no
    // texture assigned. Owned by the texture store.
    texture_store_->create_placeholders();

    // (unlit material loaded by mat_cache_->load_base_materials();
    //  grass material is loaded by GrassFeature)

    std::printf("FilamentBackend: All materials loaded\n");

    // Stash the config and build the shared render context before any
    // feature initialises (features read ctx.engine/scene/resources).
    config_ = config;
    texture_store_->set_texture_quality(config_.texture_quality);
    mat_cache_->set_tessellation_config(
        config_.tessellation.scale, config_.tessellation.distance,
        config_.tessellation.enabled);

    // ── Refraction routing  ──────────────────────
    // Tell the material cache whether glass surfaces should resolve to the
    // refractive heaven_glass material. Set before the scene is built (the
    // first render_frame), so glass-flagged surfaces pick up the refractive
    // material when --refraction is on and the opaque heaven_lit material
    // (Shipping_Look parity) when it is off. The cache owns the per-frame
    // screen-data-availability fallback  behind its own seam.
    mat_cache_->set_refraction_enabled(config_.features.refraction);

    // ── Transparent foliage shadows  ─────────────
    // Tell the material cache whether foliage casters should resolve to the
    // coverage-modulated heaven_foliage_shadow material. Set before the scene
    // is built so foliage picks up the transparent-shadow caster when
    // --transparent-shadows is on and the Shipping_Look opaque-silhouette path
    // (heaven_lit_twosided) when it is off (≤1/255 parity).
    mat_cache_->set_transparent_shadows(config_.features.transparent_shadows);

    // ── Specular anti-aliasing  ──────────────────
    // Tell the material cache whether the lit base materials should apply
    // Filament's geometric specular anti-aliasing, and at what strength. The
    // variance/threshold are resolved from the specular-AA quality knob
    // (config_.quality.specular_aa_level → spec_aa_strength). Set before the
    // scene is built so each lit/advanced instance picks up the setters when
    // --specular-aa is on, and keeps Filament's defaults (no setter call) when
    // it is off (≤1/255 parity).
    mat_cache_->set_specular_aa(config_.features.specular_aa, config_.quality);
    mat_cache_->set_material_workflow(config_.material_workflow);

    // ── Colored penumbra  ────────────────────────
    // Tell the material cache whether plain Standard_Lit single-sided surfaces
    // should resolve to the heaven_lit_colored_penumbra variant (heaven_lit +
    // `coloredPenumbra: true`, the only material that compiles in the
    // HAS_COLORED_PENUMBRA tint block, built against the epsilon-clamped
    // lib/filament shader so near-white surfaces stay firefly-free).
    // Set before the scene is built so plain lit surfaces pick up the variant
    // when --colored-penumbra is on and keep heaven_lit (Shipping_Look parity)
    // when it is off (≤1/255 parity). The visible penumbra tint
    // lands on the soft-shadow path configured by LightingSystem::setup.
    mat_cache_->set_colored_penumbra(config_.features.colored_penumbra);

    build_render_context();

    // ── MSAA capability query  ─────────────────────────
    // Resolve the requested MSAA sample count against the GPU's supported
    // counts ONCE here, so the per-frame configure_post_processing call uses a
    // count the device can honour and we emit at most one requested-vs-applied
    // diagnostic. Filament exposes no direct "enumerate supported sample
    // counts" API; every desktop Vulkan/GL backend the renderer targets
    // supports the standard {1,2,4,8} multisample counts, which is a superset
    // of the knob's accepted set {1,2,4}, so the request is honoured on real
    // hardware and the fallback path is exercised by the gated smoke seam.
    {
        static constexpr int kSupportedSampleCounts[] = {1, 2, 4, 8};
        msaa_resolved_samples_ = configure_msaa(
            config_.quality.msaa_samples, kSupportedSampleCounts);
        config_.quality.msaa_samples = msaa_resolved_samples_;
    }

    // Build the initial procedural sky cubemap + Skybox + IBL probe now
    // that the LightingSystem exists (constructed in build_render_context).
    lighting_->init_environment(lighting_for_time_of_day(config.time_of_day));
    // The four roughness/irradiance probes are generated by Filament render
    // passes. Complete those passes before any benchmark frame can be accepted,
    // so measured GPU time never includes deferred IBL compilation/filtering.
    engine_->flushAndWait();

    // ── Initialize modular render features ──────────────────────
    // Features that have been decomposed out of the backend live in
    // render_features_ and are driven through the IRenderFeature
    // lifecycle. Currently: clouds.
    if (!config.render_test_scene.empty() &&
        !render_test_scene_uses_assets(config.render_test_scene)) {
        auto assets = RenderTestSceneAssets::create(*engine_);
        if (!assets) return std::unexpected(assets.error());
        render_test_assets_ = std::move(*assets);
        render_ctx_.test_scene_assets = render_test_assets_.get();
    }
    init_features(config);

    std::printf("FilamentBackend: Pipelines initialized\n");
    pipelines_initialized_ = true;
    return {};
}

Result<void> FilamentBackend::prepare_static_displacement(
        RhiScene& scene, const MaterialResolver& resolve,
        const LoadingProgressCallback& progress) {
    return prepare_scene_displacement(*engine_, *mesh_store_, *texture_store_,
                                      config_, scene, resolve, progress);
}

Result<void> FilamentBackend::reconfigure_for_reload(
        const AppConfig& config) {
    if (!pipelines_initialized_ || !engine_ || !texture_store_ || !mat_cache_) {
        return std::unexpected(
            Error("Filament pipelines are unavailable for reload"));
    }

    if (input_response_) input_response_->retire_pending("scene reload");
    engine_->flushAndWait();
    destroy_frame_generation();
    // Features may own material instances and may borrow TextureStore entries
    // (notably the hi-res sky). Destroy those before invalidating textures.
    destroy_features();
    auto bloom = view_->getBloomOptions();
    bloom.dirt = nullptr;
    bloom.dirtStrength = 0.0f;
    view_->setBloomOptions(bloom);
    render_ctx_.test_scene_assets = nullptr;
    render_test_assets_.reset();
    if (scene_builder_) scene_builder_->clear(core_);
    if (depth_proxy_builder_ && depth_prepass_) {
        depth_proxy_builder_->clear(core_, depth_prepass_->proxy_scene());
    }
    depth_proxy_refresh_pending_ = true;
    if (light_spawner_) light_spawner_->destroy(core_);
    mat_cache_->clear_instances();
    texture_store_->clear_loaded_textures();

    config_ = config;
    texture_store_->set_texture_quality(config_.texture_quality);
    mat_cache_->set_tessellation_config(
        config_.tessellation.scale, config_.tessellation.distance,
        config_.tessellation.enabled);
    mat_cache_->set_refraction_enabled(config_.features.refraction);
    mat_cache_->set_transparent_shadows(
        config_.features.transparent_shadows);
    mat_cache_->set_specular_aa(config_.features.specular_aa, config_.quality);
    mat_cache_->set_material_workflow(config_.material_workflow);
    mat_cache_->set_colored_penumbra(config_.features.colored_penumbra);

    if (!config_.render_test_scene.empty() &&
        !render_test_scene_uses_assets(config_.render_test_scene)) {
        auto assets = RenderTestSceneAssets::create(*engine_);
        if (!assets) return std::unexpected(assets.error());
        render_test_assets_ = std::move(*assets);
        render_ctx_.test_scene_assets = render_test_assets_.get();
    }
    init_features(config_);
    request_frame_generation(config_.frame_generation);
    // Reloaded post-process features / quality also need their cached View
    // settings reapplied, even if weather and time of day did not change.
    lighting_initialized_ = false;
    const std::string_view texture_quality = texture_quality_id(config_.texture_quality);
    std::printf("FilamentBackend: texture/material resources reloaded (%.*s)\n",
                static_cast<int>(texture_quality.size()), texture_quality.data());
    return {};
}

// ── Post-processing setup ───────────────────────────────────────
// setup_post_processing was migrated to rhi/post_process.{h,cpp} as the
// free function configure_post_processing(). The backend keeps ownership
// of the resulting ColorGrading object in color_grading_.

// ── Sky-sphere feature ──────────────────────────────
// init_sky / update_sky were migrated to rhi/features/sky_feature.{h,cpp}.
// The IBL probe generator (build_sky_cubemap) now lives in
// rhi/sky_ibl.{h,cpp}; the LightingSystem subsystem owns the resulting
// texture.

// ── Lighting setup ──────────────────────────────────────────────
// setup_lighting + the init-time skybox/IBL block were migrated to the
// LightingSystem subsystem (rhi/lighting_system.{h,cpp}); render_frame
// calls lighting_->setup(...).

// ── Clear renderables ───────────────────────────────────────────
// clear_renderables / build_scene_entities / update_animated_transforms
// were migrated to the SceneBuilder subsystem (rhi/scene_builder.{h,cpp}).

// ── Grass feature ───────────────────────────────────────────────
// init_grass / update_grass and the deferred per-island generation
// were migrated to rhi/features/grass_feature.{h,cpp}.

// ── Particle feature ────────────────────────────────
// init_particles / update_particles / set_particle_emitters, the
// heat-haze composite (init_composite / ensure_scene_capture) and the
// flame/glow/firefly materials were migrated to
// rhi/features/particle_feature.{h,cpp}.

// Lens flares were migrated to rhi/features/lens_flare_feature.{h,cpp}.
// The backend still spawns and animates the scene lights they anchor to;
// it hands the feature read-only SceneLightInfo descriptors via
// FrameContext::scene_lights.


// ── Particle emitter setup (called after scene load) ────────────

void FilamentBackend::set_particle_emitters(std::span<const ParticleEmitter> emitters) {
    // Visible flame origins also anchor their independent scene lights. Keep
    // this input available when particle rendering is disabled.
    light_spawner_->set_pending_emitters(emitters);
    // Forwarded to the particle feature, which builds the GPU
    // resources lazily on its first update().
    if (particle_feature_) particle_feature_->set_emitters(emitters);
}

// ── Authored scene lights (lamp posts + accent lights) ──────────

// Heaven's heaven.world references LightSpot/LightOmni nodes for the
// lamp posts and accent lights. The mesh-emission heuristic in the
// scene-build path already lights geometry near windows/torches/lamp
// glass; these are *additional* authored lights. They are spawned once
// after the scene is built (see render_frame) and optionally bobbed
// with their floating island in update_floating_lights().

void FilamentBackend::set_scene_lights(std::span<const SceneLight> lights) {
    light_spawner_->set_pending_authored(lights);
}

void FilamentBackend::update_floating_lights(
    std::span<const std::pair<int, float>> group_offsets) {
    light_spawner_->update_floating(core_, group_offsets);
}

// ── Wind debug arrows (cloth simulation visualization) ─────────
// Migrated to rhi/features/wind_arrows_feature.{h,cpp}. The backend
// forwards the per-frame arrow list to the feature, which owns the
// cuboid VB/IB, material, and per-arrow entities.
void FilamentBackend::set_wind_debug_arrows(
    std::span<const IRhiBackend::WindArrow> arrows) {
    if (wind_arrows_feature_) wind_arrows_feature_->set_arrows(arrows);
}


// ── God rays initialization ─────────────────────────────────────

// ── God rays feature ────────────────────────────────────────────
// init_godrays / update_godrays were migrated to
// rhi/features/godrays_feature.{h,cpp}.

// ── Volumetric fog feature ──────────────────────────
// init_volfog / update_volfog and the blue-noise helper were migrated
// to rhi/features/volfog_feature.{h,cpp}.

// ── Composite pass init (heat haze) ─────────────────────────────

// Builds the secondary scene + view that runs after the main view.
// The composite scene contains:
//   1. A fullscreen quad with `heaven_blit.mat` that just blits
//      the captured scene texture onto the swap chain.
//   2. Per-emitter heat-haze billboards (added in update_particles)
//      which sample the captured texture at offset UVs to produce
//      visible distortion.

// init_composite was migrated to rhi/features/particle_feature.cpp.

// ── Cloud initialization ────────────────────────────────────────

// ── Cloud feature ───────────────────────────────────────────────
// init_clouds / update_clouds were migrated to
// rhi/features/cloud_feature.{h,cpp}. The backend now drives clouds
// through the render_features_ vector (see build_render_context /
// init_features / update_features below).

// ── Render feature framework ────────────────────────────────────

void FilamentBackend::set_asset_context(
        PathResolverRef paths, AssetFileSystemRef assets) {
    path_resolver_ = paths;
    asset_file_system_ = assets;
    render_ctx_.paths = paths;
    render_ctx_.assets = assets;
    if (texture_store_) {
        texture_store_->set_asset_file_system(assets);
    }
}

Result<void> FilamentBackend::set_render_test_ground(
        std::size_t instance_index, glm::vec2 local_min,
        glm::vec2 local_max, float local_z) {
    if (!render_test_assets_) {
        return std::unexpected(Error{"procedural ground requires a render test scene"});
    }
    return render_test_assets_->set_ground_patch(
        instance_index, local_min, local_max, local_z);
}

// ── Material instance management ────────────────────────────────
// get_or_create_material_instance + the base materials were migrated to
// the MaterialInstanceCache subsystem (rhi/material_instance_cache.{h,cpp}).
// build_scene_entities calls mat_cache_->get_or_create(...).

// ── Depth pre-pass target management ────────────────────────────
// ensure_depth_target + the depth View/Camera/RenderTarget were migrated
// to the DepthPrePass subsystem (rhi/depth_prepass.{h,cpp}).

// ── Scene-capture target management (heat haze) ────────────────
// ensure_scene_capture was migrated to rhi/features/particle_feature.cpp.

// ── Frame rendering ─────────────────────────────────────────────

Result<void> FilamentBackend::apply_weather_state(
    const WeatherState& weather,
    const LightingParams& lighting,
    const TonemapParams& tonemap)
{
    profile::Scope profile_scope("Apply weather pipeline", "Rendering");
    // Guard the live Filament objects rather than throwing, so a re-application
    // attempted before the pipeline is ready (or after teardown) reports failure
    // and the caller keeps the last good state and continues.
    if (!engine_ || !view_) {
        return std::unexpected(Error("apply_weather_state: Filament engine/view not initialized"));
    }

    // Weather fog override: the overcast response raises distance
    // fog as rain intensity climbs. fog_density() returns 0 at intensity 0
    // (clear weather), and enabling Filament's distance fog at density 0 is NOT
    // the same as the Shipping_Look (which leaves distance fog OFF and drives fog
    // through the heaven_volumetric_fog material). So pass the real density only
    // when it is positive; otherwise pass the sentinel (-1.0f) so the
    // post-process config is bit-identical to the shipping look

    const float fog_density  = weather.fog_density();
    const float fog_override = fog_density > 0.0f ? fog_density : -1.0f;
    // Dynamic-resolution minimum render scale. The value was already
    // clamped at the CLI layer (--dynamic-resolution-quality); re-clamping here
    // is harmless and keeps QualityKnobs the single-source-of-truth bound, matching
    // how the other knobs are handled (clamp_dynres_min_scale lives in types.h).
    const float dynres_min_scale =
        clamp_dynres_min_scale(config_.quality.dynres_min_scale, config_.quality).value;
    // Dynamic resolution is an explicit interactive option. Measured benchmark
    // runs keep the configured pixel workload fixed, including full-resolution
    // clouds/fog and scene-color SSGI; lowering render scale would change the
    // workload behind a score. TAA remains enabled independently.
    const bool dynamic_resolution_enabled =
        !benchmark_measurement_ &&
        config_.features.dynamic_resolution;
    configure_frame_timing(*renderer_, dynamic_resolution_enabled);
    color_grading_ = configure_post_processing(
        *engine_, *view_, tonemap, color_grading_, fog_override,
        config_.quality, config_.features.msaa, config_.features.reflections,
        hdr_, config_.tone_mapper,
        config_.features.color_grading, config_.grading,
        dynamic_resolution_enabled, dynres_min_scale, config_.features,
        &color_grading_cache_);

    // Tiny fixtures cannot reliably trigger the load-adaptive controller.
    // Pin its real internal target to the configured lower scale so captures
    // exercise FSR deterministically; ordinary scenes keep controller limits.
    if (!config_.render_test_scene.empty() && dynamic_resolution_enabled) {
        auto options = view_->getDynamicResolutionOptions();
        options.maxScale = options.minScale;
        view_->setDynamicResolutionOptions(options);
    }

    // Apply lighting after post-processing so the day/night bloom retune is
    // not overwritten by configure_post_processing's baseline options.
    lighting_->setup(lighting, sky_feature_ && sky_feature_->enabled(),
                     config_.quality, config_.features, tonemap.bloom_strength);

    // Filament multiplies its whole bloom term by the dirt sampler. Bind a
    // linear unit-plus-dirt gain so clean bloom survives dark texels and the
    // original grime adds bounded modulation. Flare sprites have their own
    // owner; missing packaged dirt remains a clean-bloom fallback.
    filament::Texture* dirt = nullptr;
    if (render_test_assets_) {
        dirt = render_test_assets_->lens_dirt_texture();
    } else {
        const uint64_t dirt_handle = texture_store_->load_bloom_dirt_gain(
            config_.data_dir + "/heaven/textures/sfx/lens_dirt_d.dds");
        dirt = texture_store_->get(dirt_handle);
    }
    if (dirt) {
        filament::View::BloomOptions bloom = view_->getBloomOptions();
        bloom.dirt = dirt;
        bloom.dirtStrength = 1.0f;
        bloom.threshold = true;
        bloom.lensFlare = false;
        view_->setBloomOptions(bloom);
    }

    return {};
}

void FilamentBackend::set_live_render_config(
    const FeatureToggles& features, const QualityKnobs& quality) {
    config_.features.soft_shadows = features.soft_shadows;
    config_.features.contact_shadows = features.contact_shadows;
    config_.features.point_light_shadows = features.point_light_shadows;
    config_.features.reflections = features.reflections;
    config_.quality.soft_shadow_level = quality.soft_shadow_level;
    config_.quality.contact_shadow_level = quality.contact_shadow_level;
    config_.quality.shadow_light_budget = quality.shadow_light_budget;
    if (wet_reflections_feature_) {
        wet_reflections_feature_->set_reflections_enabled(features.reflections);
    }
    // These view/sun settings are cached between weather changes. Invalidate
    // that cache so edits take effect on the next frame even in steady weather.
    lighting_initialized_ = false;
}

std::optional<glm::mat4> FilamentBackend::debug_scene_color_view_proj() const {
    return scene_color_capture_ ? scene_color_capture_->history_view_proj() : std::nullopt;
}

void FilamentBackend::set_benchmark_measurement(bool enabled) {
    if (benchmark_measurement_ == enabled) return;
    benchmark_measurement_ = enabled;

    if (enabled) {
        // Advance past every history item already published. Older in-flight
        // frames can still arrive later, so collect_completed_gpu_times also
        // filters by this steady-clock boundary.
        collect_completed_gpu_times();
        benchmark_gpu_times_.clear();
        benchmark_gpu_start_ns_ =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // Re-run the shared lighting/post-process setup on the next frame. This
    // applies the fixed-resolution measurement policy before the first scored
    // frame and restores the configured adaptive policy after the last one.
    lighting_initialized_ = false;
}

void FilamentBackend::collect_completed_gpu_times() {
    collected_gpu_ms_ = -1.0;
    if (!gpu_history_stream_) return;

    for (const auto& sample : gpu_history_stream_->getNewFrames()) {
        if (!sample) {
            if (input_response_) input_response_->history_missing();
            continue;
        }
        // Fence observations are independent of hardware timer-query support.
        // Match exact accepted beginFrame brackets before rejecting durations.
        if (input_response_) {
            input_response_->gpu_frame(sample->frameId, sample->beginFrame,
                sample->backendEndFrame, sample->gpuFrameComplete);
        }
        const auto gpu_ns = sample->gpuFrameDuration;
        if (gpu_ns <= 0) continue;

        collected_gpu_ms_ = static_cast<double>(gpu_ns) / 1'000'000.0;
        if (benchmark_measurement_ &&
            sample->beginFrame >= benchmark_gpu_start_ns_) {
            benchmark_gpu_times_.push_back(collected_gpu_ms_);
        }
    }
}

std::vector<double> FilamentBackend::finalize_benchmark_gpu_times() {
    if (!engine_ || !renderer_ || !benchmark_measurement_) return {};

    // GPU timestamps are asynchronous. Wait once, at the end of the run, then
    // ask Renderer to refresh its public FrameInfo history without submitting
    // another rendered frame. The persistent stream yields only frame IDs not
    // consumed by prior render_frame calls.
    engine_->flushAndWait();
    renderer_->skipFrame();
    collect_completed_gpu_times();
    return benchmark_gpu_times_;
}

void FilamentBackend::show_loading_screen(const std::string& data_dir,
                                          std::string_view status,
                                          int viewport_w, int viewport_h,
                                          float progress) {
    if (!loading_screen_) return;
    if (hdr_output_ && hdr_output_->needs_resize(viewport_w, viewport_h)) {
        // Loading/reloading can resize these targets before the regular
        // update_render_features resize hook runs. Release the same borrowers.
        view_->setRenderTarget(nullptr);
        if (overlay_view_) overlay_view_->setRenderTarget(nullptr);
        if (scene_color_capture_) scene_color_capture_->set_output_target(nullptr);
        for (auto& feature : render_features_) {
            feature->release_shared_targets(render_ctx_);
        }
    }
    // Resizing replaces the swap chain; the loading screen must borrow the
    // current one for each draw rather than retain the destroyed initial one.
    loading_screen_->show(*swapchain_, data_dir, status, viewport_w, viewport_h,
                          progress, asset_file_system_, hdr_output_.get());
}

bool FilamentBackend::frame_pacing_disabled() const {
    // IMMEDIATE presentation applies no vsync cap. Adaptive rendering supplies
    // a finite GPU-time target to its resolution controller; fixed/scored
    // rendering additionally keeps DisplayInfo::refreshRate at zero.
    return true;
}

IRhiBackend::BackendBuildCounters FilamentBackend::debug_build_counters() const {
    // Copy the per-frame discipline counters maintained in render_frame, then
    // fill grass_generations from the grass feature on demand (the feature owns
    // its deferred-generation count). This proves the per-frame path mutated
    // only transforms — scene/emission/grass builders ran at most once.
    BackendBuildCounters c = build_counters_;
    c.grass_generations = grass_feature_ ? grass_feature_->generation_count() : 0;
    c.foliage_generations =
        massive_foliage_feature_ ? massive_foliage_feature_->generation_count() : 0;

    // Rain-streak / splash build counters (weather spec).
    // Like grass_generations, these are owned by the feature (RainFeature) which
    // builds its streak and splash geometry once on the first active frame and
    // animates it through uniforms thereafter. The aggregation is sourced from
    // the feature on demand here so the backend keeps no per-effect member
    // beyond the grass-style observer pointer used for instrumentation.
    c.rain_streak_builds = rain_feature_ ? rain_feature_->streak_build_count() : 0;
    c.splash_builds      = rain_feature_ ? rain_feature_->splash_build_count() : 0;
    return c;
}

const IRenderFeature* FilamentBackend::debug_find_feature(const char* name) const {
    // Test-only: scan the owning feature vector for the entry whose name()
    // matches. Used by the depth-pre-pass participation smoke case to assert
    // RainFeature::needs_depth_prepass() is honored after an active rain frame
    // The renderer never calls this; it adds
    // no per-effect access path beyond this read-only scan.
    if (!name) return nullptr;
    for (const auto& f : render_features_) {
        if (f && f->name() && std::strcmp(f->name(), name) == 0) {
            return f.get();
        }
    }
    return nullptr;
}

int FilamentBackend::debug_count_features(const char* name) const {
    // Test-only: count how many registered features have a matching name().
    // debug_find_feature() proves existence (and fetches the first match);
    // this proves cardinality so the feature-registration smoke case can
    // assert EXACTLY ONE "rain" and one "wet-reflections" feature were
    // registered in init_features.
    // The renderer never calls this; it adds no per-effect access path
    // beyond this read-only scan. Mirrors debug_find_feature().
    if (!name) return 0;
    int count = 0;
    for (const auto& f : render_features_) {
        if (f && f->name() && std::strcmp(f->name(), name) == 0) {
            ++count;
        }
    }
    return count;
}

const filament::Texture* FilamentBackend::debug_depth_texture() const {
    // Test-only: expose the shared half-res depth pre-pass texture. Non-null
    // only after the depth pass has run (some enabled feature returned
    // needs_depth_prepass()==true and the backend rendered the depth view).
    // Guarded against a null subsystem so the accessor is safe before
    // init_pipelines() builds it.
    return depth_prepass_ ? depth_prepass_->depth_texture() : nullptr;
}

void FilamentBackend::resize([[maybe_unused]] int width,
                             [[maybe_unused]] int height) {
    // Recreate the swap chain for the new drawable size. The viewport that
    // render_frame receives already follows the new window size; this rebuilds
    // the presentation surface so the resolution change actually takes effect.
    // No-op if the engine never came up.
    if (!engine_ || !window_) return;
    if (input_response_) input_response_->retire_pending("surface resize");

    if (hdr_) {
        if (auto supported = validate_hdr_surface(); !supported) {
            throw std::runtime_error(supported.error().message);
        }
    }

    // Re-fetch the native window handle. On Wayland this refreshes the cached
    // width/height in the tagged native-window struct (get_native_window reads
    // SDL_GetWindowSize), so the recreated swap chain matches the new extent; on
    // X11 the surface extent is queried from the live window.
    void* native_win = get_native_window(window_);
    if (!native_win) return;

    // Drain in-flight GPU work before tearing down the old swap chain so no
    // frame still references it, then rebuild with the same HDR flag the
    // constructor used. (width/height come from the native window; the
    // arguments are accepted for interface symmetry / logging.)
    if(frame_generation_) {
        frame_generation_->drain();
        frame_generation_->invalidate_history();
    }
    engine_->flushAndWait();
    if (swapchain_) {
        engine_->destroy(swapchain_);
        swapchain_ = nullptr;
    }
    uint64_t swapchain_flags = 0;
    if (hdr_) {
        swapchain_flags |= filament::SwapChain::CONFIG_HDR10_ST2084;
    }
    swapchain_ = engine_->createSwapChain(native_win, swapchain_flags);
}

void FilamentBackend::set_feature_enabled(const char* name, bool on) {
    // Supported runtime API: drive a registered feature's runtime toggle
    // through the IRenderFeature::set_enabled() API, passing the backend's own
    // render_ctx_ so the feature's on_enabled_changed() add/remove path runs
    // exactly as it would for any runtime toggle. Keeping render_ctx_ access
    // here (rather than exposing a mutable feature pointer + the RenderContext
    // to callers) keeps the toggle encapsulated. The in-UI configuration
    // controller maps live feature toggles to feature names and calls this;
    // the toggle-isolation / round-trip smoke case reaches it via
    // debug_set_feature_enabled(). No-op if no feature matches (or name is
    // null), so a toggle that maps to no registered feature leaves the
    // renderer unchanged.
    if (!name) return;
    if (std::strcmp(name, "massive-foliage") == 0 && grass_feature_) {
        grass_feature_->set_enabled(render_ctx_, !on);
    } else if (std::strcmp(name, "grass") == 0 &&
               on && massive_foliage_feature_) {
        massive_foliage_feature_->set_enabled(render_ctx_, false);
    }
    for (const auto& f : render_features_) {
        if (f && f->name() && std::strcmp(f->name(), name) == 0) {
            f->set_enabled(render_ctx_, on);
            return;
        }
    }
}

void FilamentBackend::set_camera_config(
    bool enabled, const PhysicalCameraConfig& config) {
    config_.features.physical_camera = enabled;
    config_.physical_camera = config;
}

void FilamentBackend::debug_set_feature_enabled(const char* name, bool on) {
    // Thin alias retained for the existing gated smoke cases. Delegates to the
    // supported runtime API so both the tests and the in-UI configuration
    // controller exercise the same toggle path

    set_feature_enabled(name, on);
}

} // namespace heaven
