/*
 * HeavenBench — Filament RHI Backend: screenshot capture
 *
 * Asynchronous SDR/HDR screenshot readback and PPM/PQ output.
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

Result<void> FilamentBackend::request_screenshot(const std::filesystem::path& path) {
    if (!initialized()) {
        return std::unexpected(Error("Screenshot capture requires an initialized renderer"));
    }
    if (engine_->getBackend() == filament::Engine::Backend::NOOP) {
        return std::unexpected(Error("Screenshot capture requires a graphics backend"));
    }
    if (screenshot_path_) {
        return std::unexpected(Error("A screenshot request is already pending"));
    }
    if (path.empty()) {
        return std::unexpected(Error("Screenshot output path is empty"));
    }
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) return std::unexpected(Error("Cannot resolve screenshot output: " + error.message()));
    std::filesystem::create_directories(absolute.parent_path(), error);
    if (error) return std::unexpected(Error("Cannot create screenshot directory: " + error.message()));
    if (std::filesystem::is_directory(absolute, error)) {
        return std::unexpected(Error("Screenshot output names a directory"));
    }
    screenshot_path_ = std::move(absolute);
    screenshot_result_ = false;
    return {};
}

Result<bool> FilamentBackend::screenshot_complete() const {
    return screenshot_result_;
}

glm::vec2 FilamentBackend::render_resolution_scale() const {
    if (!view_) return {1.0f, 1.0f};
    const auto scale = view_->getLastDynamicResolutionScale();
    return {scale.x, scale.y};
}

void FilamentBackend::set_capture_time(std::optional<float> seconds) {
    using Clock = std::chrono::steady_clock;
    const double limit = std::chrono::duration<double>(Clock::duration::max()).count() / 2.0;
    if (seconds && (!std::isfinite(*seconds) || *seconds < 0.0f || *seconds > limit)) {
        throw std::invalid_argument("Capture time must be finite, nonnegative and representable");
    }
    capture_time_ = seconds;
}

uint64_t FilamentBackend::capture_frame_timestamp() {
    if (!capture_time_) return 0;
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto elapsed = std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(*capture_time_));
    // Supplying the same timestamp to beginFrame makes Filament's built-in
    // shader clock agree with FrameContext even when CPU / GPU work is slow.
    renderer_->setMaterialTimeEpoch(now - elapsed);
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count());
}

void FilamentBackend::destroy_screenshot_target() {
    if (screenshot_hdr_target_) {
        if (hdr_output_) hdr_output_->set_output_target(nullptr);
        engine_->destroy(screenshot_hdr_target_);
        screenshot_hdr_target_ = nullptr;
    }
    if (screenshot_hdr_texture_) {
        engine_->destroy(screenshot_hdr_texture_);
        screenshot_hdr_texture_ = nullptr;
    }
    screenshot_hdr_width_ = 0;
    screenshot_hdr_height_ = 0;
}

void FilamentBackend::prepare_screenshot_target(int viewport_w, int viewport_h) {
    if (!screenshot_path_ || !hdr_) return;
    if (screenshot_hdr_target_ && screenshot_hdr_width_ == viewport_w &&
        screenshot_hdr_height_ == viewport_h) return;
    destroy_screenshot_target();
    try {
        if (!hdr_active_ || !hdr_output_ || !hdr_output_->valid() ||
            viewport_w <= 0 || viewport_h <= 0) {
            throw std::runtime_error("HDR capture requires a valid composed HDR output");
        }
        using Texture = filament::Texture;
        screenshot_hdr_texture_ = Texture::Builder()
            .width(static_cast<uint32_t>(viewport_w))
            .height(static_cast<uint32_t>(viewport_h))
            .levels(1).sampler(Texture::Sampler::SAMPLER_2D)
            .format(Texture::InternalFormat::RGBA16F)
            .usage(Texture::Usage::COLOR_ATTACHMENT | Texture::Usage::BLIT_SRC)
            .build(*engine_);
        if (!screenshot_hdr_texture_) {
            throw std::runtime_error("Cannot allocate HDR screenshot texture");
        }
        screenshot_hdr_target_ = filament::RenderTarget::Builder()
            .texture(filament::RenderTarget::AttachmentPoint::COLOR, screenshot_hdr_texture_)
            .build(*engine_);
        if (!screenshot_hdr_target_) {
            throw std::runtime_error("Cannot allocate HDR screenshot target");
        }
        screenshot_hdr_width_ = viewport_w;
        screenshot_hdr_height_ = viewport_h;
    } catch (const std::exception& error) {
        screenshot_result_ = std::unexpected(Error(
            std::string("HDR screenshot target failed: ") + error.what()));
        screenshot_path_.reset();
        destroy_screenshot_target();
    }
}

void FilamentBackend::submit_screenshot(int viewport_w, int viewport_h) {
    if (!screenshot_path_ || screenshot_readback_) return;
    const auto size = screenshot_rgba_size(viewport_w, viewport_h);
    if (!size) {
        screenshot_result_ = std::unexpected(size.error());
        screenshot_path_.reset();
        return;
    }
    try {
        auto readback = std::make_shared<ScreenshotReadback>();
        readback->width = viewport_w;
        readback->height = viewport_h;
        if (hdr_) {
            // NaNs turn an unsupported / empty FLOAT transfer into an explicit
            // error instead of publishing an apparently successful black image.
            readback->rgba_pq.resize(*size, std::numeric_limits<float>::quiet_NaN());
        } else {
            readback->rgba.resize(*size);
        }
        // The callback owns an additional shared reference: even an exception
        // during flush / teardown cannot free memory still used by the driver.
        auto callback_owner = std::make_unique<std::shared_ptr<ScreenshotReadback>>(readback);
        filament::backend::PixelBufferDescriptor buffer(
            hdr_ ? static_cast<void*>(readback->rgba_pq.data())
                 : static_cast<void*>(readback->rgba.data()),
            hdr_ ? readback->rgba_pq.size() * sizeof(float) : readback->rgba.size(),
            filament::backend::PixelDataFormat::RGBA,
            hdr_ ? filament::backend::PixelDataType::FLOAT : filament::backend::PixelDataType::UBYTE,
            [](void*, std::size_t, void* user) {
                const std::unique_ptr<std::shared_ptr<ScreenshotReadback>> owner(
                    static_cast<std::shared_ptr<ScreenshotReadback>*>(user));
                (*owner)->complete.store(true, std::memory_order_release);
            }, callback_owner.release());
        screenshot_readback_ = std::move(readback);
        if (hdr_) {
            // Reuse the exact composed layers and encode material. A float
            // destination also supports HDR displays whose swapchain is packed
            // 10-bit (Filament cannot read that format back as FLOAT directly).
            hdr_output_->set_output_target(screenshot_hdr_target_);
            hdr_output_->encode();
            hdr_output_->set_output_target(nullptr);
            renderer_->readPixels(screenshot_hdr_target_, 0, 0,
                static_cast<uint32_t>(viewport_w), static_cast<uint32_t>(viewport_h),
                std::move(buffer));
        } else {
            renderer_->readPixels(0, 0, static_cast<uint32_t>(viewport_w),
                static_cast<uint32_t>(viewport_h), std::move(buffer));
        }
    } catch (const std::exception& error) {
        if (hdr_output_) hdr_output_->set_output_target(nullptr);
        screenshot_result_ = std::unexpected(Error(
            std::string("Screenshot readback failed: ") + error.what()));
        screenshot_path_.reset();
    }
}

void FilamentBackend::finish_screenshot() {
    if (!screenshot_readback_) return;
    try {
        engine_->flushAndWait();
        if (screenshot_path_) {
            if (!screenshot_readback_->complete.load(std::memory_order_acquire)) {
                screenshot_result_ = std::unexpected(Error("Screenshot readback did not complete"));
            } else {
                const auto& readback = *screenshot_readback_;
                const auto written = hdr_
                    ? write_screenshot_hdr(*screenshot_path_, readback.width, readback.height,
                        readback.rgba_pq, config_.hdr_paper_white_nits)
                    : write_screenshot_ppm(*screenshot_path_, readback.width, readback.height,
                        readback.rgba);
                screenshot_result_ = written ? Result<bool>(true)
                    : Result<bool>(std::unexpected(written.error()));
            }
        }
    } catch (const std::exception& error) {
        screenshot_result_ = std::unexpected(Error(
            std::string("Screenshot completion failed: ") + error.what()));
    }
    screenshot_readback_.reset();
    screenshot_path_.reset();
    destroy_screenshot_target();
}

} // namespace heaven
