/*
 * HeavenBench — Filament RHI Backend: Dear ImGui overlay
 *
 * filagui overlay initialization, per-frame setup and SDL input routing.
 * Part of FilamentBackend; see filament_backend.cpp.
 */
// nlohmann/json (via input_response.h) must precede the platform headers
// pulled in by filament_backend.h, whose X11 macros break json.hpp.
#include "benchmark/microprofiler.h"
#include "benchmark/input_response.h"
#include "rhi/filament_backend.h"
#include "rhi/filament_backend_internal.h"
#include "rhi/overlay/overlay_font_data.h"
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

// ── Overlay (Dear ImGui via filagui) ────────────────────────────

// The benchmark's status/result/menu overlay is drawn with Dear ImGui,
// translated into a Filament View by filagui::ImGuiHelper. The helper
// owns its own Scene/Camera and configures the View we hand it as a
// translucent 2D layer (ORTHO projection, post-processing OFF, shadows
// OFF — see ImGuiHelper's constructor). We keep that overlay View as a
// SEPARATE additive layer;  renders it on top of the main view
// inside the existing begin/endFrame so every 3D render feature stays
// enabled.

namespace {

// Translate an SDL keycode into the matching ImGuiKey. Mirrors the
// vendored reference backend (third_party/imgui/backends/imgui_impl_sdl2.cpp).
ImGuiKey sdl_keycode_to_imgui(SDL_Keycode keycode) {
    switch (keycode) {
        case SDLK_TAB: return ImGuiKey_Tab;
        case SDLK_LEFT: return ImGuiKey_LeftArrow;
        case SDLK_RIGHT: return ImGuiKey_RightArrow;
        case SDLK_UP: return ImGuiKey_UpArrow;
        case SDLK_DOWN: return ImGuiKey_DownArrow;
        case SDLK_PAGEUP: return ImGuiKey_PageUp;
        case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
        case SDLK_HOME: return ImGuiKey_Home;
        case SDLK_END: return ImGuiKey_End;
        case SDLK_INSERT: return ImGuiKey_Insert;
        case SDLK_DELETE: return ImGuiKey_Delete;
        case SDLK_BACKSPACE: return ImGuiKey_Backspace;
        case SDLK_SPACE: return ImGuiKey_Space;
        case SDLK_RETURN: return ImGuiKey_Enter;
        case SDLK_ESCAPE: return ImGuiKey_Escape;
        case SDLK_QUOTE: return ImGuiKey_Apostrophe;
        case SDLK_COMMA: return ImGuiKey_Comma;
        case SDLK_MINUS: return ImGuiKey_Minus;
        case SDLK_PERIOD: return ImGuiKey_Period;
        case SDLK_SLASH: return ImGuiKey_Slash;
        case SDLK_SEMICOLON: return ImGuiKey_Semicolon;
        case SDLK_EQUALS: return ImGuiKey_Equal;
        case SDLK_LEFTBRACKET: return ImGuiKey_LeftBracket;
        case SDLK_BACKSLASH: return ImGuiKey_Backslash;
        case SDLK_RIGHTBRACKET: return ImGuiKey_RightBracket;
        case SDLK_BACKQUOTE: return ImGuiKey_GraveAccent;
        case SDLK_CAPSLOCK: return ImGuiKey_CapsLock;
        case SDLK_SCROLLLOCK: return ImGuiKey_ScrollLock;
        case SDLK_NUMLOCKCLEAR: return ImGuiKey_NumLock;
        case SDLK_PRINTSCREEN: return ImGuiKey_PrintScreen;
        case SDLK_PAUSE: return ImGuiKey_Pause;
        case SDLK_KP_0: return ImGuiKey_Keypad0;
        case SDLK_KP_1: return ImGuiKey_Keypad1;
        case SDLK_KP_2: return ImGuiKey_Keypad2;
        case SDLK_KP_3: return ImGuiKey_Keypad3;
        case SDLK_KP_4: return ImGuiKey_Keypad4;
        case SDLK_KP_5: return ImGuiKey_Keypad5;
        case SDLK_KP_6: return ImGuiKey_Keypad6;
        case SDLK_KP_7: return ImGuiKey_Keypad7;
        case SDLK_KP_8: return ImGuiKey_Keypad8;
        case SDLK_KP_9: return ImGuiKey_Keypad9;
        case SDLK_KP_PERIOD: return ImGuiKey_KeypadDecimal;
        case SDLK_KP_DIVIDE: return ImGuiKey_KeypadDivide;
        case SDLK_KP_MULTIPLY: return ImGuiKey_KeypadMultiply;
        case SDLK_KP_MINUS: return ImGuiKey_KeypadSubtract;
        case SDLK_KP_PLUS: return ImGuiKey_KeypadAdd;
        case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
        case SDLK_KP_EQUALS: return ImGuiKey_KeypadEqual;
        case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
        case SDLK_LSHIFT: return ImGuiKey_LeftShift;
        case SDLK_LALT: return ImGuiKey_LeftAlt;
        case SDLK_LGUI: return ImGuiKey_LeftSuper;
        case SDLK_RCTRL: return ImGuiKey_RightCtrl;
        case SDLK_RSHIFT: return ImGuiKey_RightShift;
        case SDLK_RALT: return ImGuiKey_RightAlt;
        case SDLK_RGUI: return ImGuiKey_RightSuper;
        case SDLK_APPLICATION: return ImGuiKey_Menu;
        case SDLK_0: return ImGuiKey_0;
        case SDLK_1: return ImGuiKey_1;
        case SDLK_2: return ImGuiKey_2;
        case SDLK_3: return ImGuiKey_3;
        case SDLK_4: return ImGuiKey_4;
        case SDLK_5: return ImGuiKey_5;
        case SDLK_6: return ImGuiKey_6;
        case SDLK_7: return ImGuiKey_7;
        case SDLK_8: return ImGuiKey_8;
        case SDLK_9: return ImGuiKey_9;
        case SDLK_a: return ImGuiKey_A;
        case SDLK_b: return ImGuiKey_B;
        case SDLK_c: return ImGuiKey_C;
        case SDLK_d: return ImGuiKey_D;
        case SDLK_e: return ImGuiKey_E;
        case SDLK_f: return ImGuiKey_F;
        case SDLK_g: return ImGuiKey_G;
        case SDLK_h: return ImGuiKey_H;
        case SDLK_i: return ImGuiKey_I;
        case SDLK_j: return ImGuiKey_J;
        case SDLK_k: return ImGuiKey_K;
        case SDLK_l: return ImGuiKey_L;
        case SDLK_m: return ImGuiKey_M;
        case SDLK_n: return ImGuiKey_N;
        case SDLK_o: return ImGuiKey_O;
        case SDLK_p: return ImGuiKey_P;
        case SDLK_q: return ImGuiKey_Q;
        case SDLK_r: return ImGuiKey_R;
        case SDLK_s: return ImGuiKey_S;
        case SDLK_t: return ImGuiKey_T;
        case SDLK_u: return ImGuiKey_U;
        case SDLK_v: return ImGuiKey_V;
        case SDLK_w: return ImGuiKey_W;
        case SDLK_x: return ImGuiKey_X;
        case SDLK_y: return ImGuiKey_Y;
        case SDLK_z: return ImGuiKey_Z;
        case SDLK_F1: return ImGuiKey_F1;
        case SDLK_F2: return ImGuiKey_F2;
        case SDLK_F3: return ImGuiKey_F3;
        case SDLK_F4: return ImGuiKey_F4;
        case SDLK_F5: return ImGuiKey_F5;
        case SDLK_F6: return ImGuiKey_F6;
        case SDLK_F7: return ImGuiKey_F7;
        case SDLK_F8: return ImGuiKey_F8;
        case SDLK_F9: return ImGuiKey_F9;
        case SDLK_F10: return ImGuiKey_F10;
        case SDLK_F11: return ImGuiKey_F11;
        case SDLK_F12: return ImGuiKey_F12;
        default: return ImGuiKey_None;
    }
}

// Mouse button: map SDL's 1-based button id to ImGui's 0-based index
// (left=0, right=1, middle=2, X1=3, X2=4). Returns -1 for unknown buttons.
int sdl_mouse_button_to_imgui(uint8_t sdl_button) {
    switch (sdl_button) {
        case SDL_BUTTON_LEFT:   return 0;
        case SDL_BUTTON_RIGHT:  return 1;
        case SDL_BUTTON_MIDDLE: return 2;
        case SDL_BUTTON_X1:     return 3;
        case SDL_BUTTON_X2:     return 4;
        default:                return -1;
    }
}

struct OverlayDisplayMetrics {
    int logical_w = 1;
    int logical_h = 1;
    int drawable_w = 1;
    int drawable_h = 1;
    float framebuffer_scale_x = 1.0f;
    float framebuffer_scale_y = 1.0f;
    float ui_scale = 1.0f;
};

OverlayDisplayMetrics overlay_display_metrics(SDL_Window* window,
                                               int fallback_w,
                                               int fallback_h) {
    OverlayDisplayMetrics m;
    m.drawable_w = std::max(1, fallback_w);
    m.drawable_h = std::max(1, fallback_h);

    if (window) {
        SDL_GetWindowSize(window, &m.logical_w, &m.logical_h);
        get_drawable_size(window, m.drawable_w, m.drawable_h);
    } else {
        m.logical_w = m.drawable_w;
        m.logical_h = m.drawable_h;
    }

    m.logical_w = std::max(1, m.logical_w);
    m.logical_h = std::max(1, m.logical_h);
    m.drawable_w = std::max(1, m.drawable_w);
    m.drawable_h = std::max(1, m.drawable_h);
    m.framebuffer_scale_x = static_cast<float>(m.drawable_w) /
                            static_cast<float>(m.logical_w);
    m.framebuffer_scale_y = static_cast<float>(m.drawable_h) /
                            static_cast<float>(m.logical_h);

    float dpi_scale = 1.0f;
    float screen_scale = 1.0f;
    const int display = window ? SDL_GetWindowDisplayIndex(window) : 0;
    if (display >= 0) {
        float ddpi = 0.0f;
        if (SDL_GetDisplayDPI(display, &ddpi, nullptr, nullptr) == 0 &&
            ddpi > 0.0f) {
            dpi_scale = ddpi / 96.0f;
        }

        SDL_DisplayMode desktop;
        if (SDL_GetDesktopDisplayMode(display, &desktop) == 0 &&
            desktop.w > 0 && desktop.h > 0) {
            const float sx = static_cast<float>(desktop.w) / 1920.0f;
            const float sy = static_cast<float>(desktop.h) / 1080.0f;
            screen_scale = std::min(sx, sy);
        }
    }

    m.ui_scale = std::clamp(std::max(dpi_scale, screen_scale), 1.0f, 2.5f);
    return m;
}

void apply_overlay_ui_scale(float scale) {
    static bool base_style_captured = false;
    static ImGuiStyle base_style;

    ImGuiStyle& style = ImGui::GetStyle();
    if (!base_style_captured) {
        base_style = style;
        base_style_captured = true;
    }

    style = base_style;
    style.ScaleAllSizes(scale);
    style.FontScaleMain = scale;
}

} // anonymous namespace

void FilamentBackend::overlay_init(const AppConfig& /*config*/) {
    if (!engine_) {
        std::fprintf(stderr, "FilamentBackend: overlay_init skipped (no engine)\n");
        return;
    }
    if (overlay_enabled_) return;  // idempotent

    // Dedicated overlay View. The ImGuiHelper attaches its own Scene and
    // Camera and switches this View into a translucent 2D layer; we keep
    // it separate from the main view_ so the overlay composites additively
    // without touching the 3D pipeline.
    overlay_view_ = engine_->createView();
    overlay_view_->setName("overlay");

    // Construct an ImGuiContext pre-loaded with our embedded Roboto-Medium TTF
    // covering all 24 official EU languages (Latin, Latin-1, Latin Extended-A,
    // Romanian Ș/Ț, Greek, Cyrillic, and common UI punctuation) so the overlay
    // needs NO external runtime font asset and renders every EU script cleanly.
    ImGuiContext* prebuilt_ctx = nullptr;
    try {
        static constexpr ImWchar kEuGlyphRanges[] = {
            0x0020, 0x00FF,  // Basic Latin + Latin-1 Supplement
            0x0100, 0x017F,  // Latin Extended-A (Croatian, Czech, Estonian, Hungarian, Irish, Latvian, Lithuanian, Maltese, Polish, Romanian, Slovak, Slovenian)
            0x0218, 0x021B,  // Romanian comma-below Ș, ș, Ț, ț
            0x0370, 0x03FF,  // Greek
            0x0400, 0x04FF,  // Cyrillic (Bulgarian)
            0x2010, 0x2026,  // Dashes, quotes, ellipsis
            0x2260, 0x2265,  // Mathematical comparisons
            0,
        };
        prebuilt_ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(prebuilt_ctx);
        ImGui::StyleColorsDark();
        ImFontConfig font_cfg{};
        font_cfg.FontDataOwnedByAtlas = false;
        ImGui::GetIO().Fonts->AddFontFromMemoryTTF(
            const_cast<std::uint8_t*>(kOverlayFontTtfData),
            static_cast<int>(kOverlayFontTtfSize),
            15.0f, &font_cfg, kEuGlyphRanges);
        imgui_helper_ = std::make_unique<filagui::ImGuiHelper>(
            engine_, overlay_view_, utils::Path{}, prebuilt_ctx);
        prebuilt_ctx = nullptr;  // ownership transferred to ImGuiHelper
    } catch (const std::exception& e) {
        if (prebuilt_ctx) ImGui::DestroyContext(prebuilt_ctx);
        std::fprintf(stderr,
            "FilamentBackend: overlay disabled — ImGuiHelper construction "
            "failed: %s\n", e.what());
        imgui_helper_.reset();
    } catch (...) {
        if (prebuilt_ctx) ImGui::DestroyContext(prebuilt_ctx);
        std::fprintf(stderr,
            "FilamentBackend: overlay disabled — ImGuiHelper construction "
            "threw an unknown exception\n");
        imgui_helper_.reset();
    }

    if (!imgui_helper_) {
        if (overlay_view_) {
            engine_->destroy(overlay_view_);
            overlay_view_ = nullptr;
        }
        overlay_enabled_ = false;
        return;
    }

    const OverlayDisplayMetrics metrics =
        overlay_display_metrics(window_, 1, 1);
    apply_overlay_ui_scale(metrics.ui_scale);
    overlay_ui_scale_ = metrics.ui_scale;
    imgui_helper_->setDisplaySize(metrics.logical_w, metrics.logical_h,
                                  metrics.framebuffer_scale_x,
                                  metrics.framebuffer_scale_y);

    overlay_enabled_ = true;
    std::printf("FilamentBackend: overlay initialised (Dear ImGui via filagui, "
                "embedded Roboto-Medium EU font, ui scale %.2f, framebuffer scale %.2fx%.2f)\n",
                metrics.ui_scale, metrics.framebuffer_scale_x,
                metrics.framebuffer_scale_y);
}

void FilamentBackend::overlay_begin_frame(float dt, int w, int h) {
    if (!overlay_enabled_) return;
    // ImGui uses SDL window coordinates for input and layout. Filament renders
    // to Vulkan drawable pixels, so pass the logical size plus framebuffer
    // scale separately and scale the style/font from monitor DPI/extent.
    const OverlayDisplayMetrics metrics =
        overlay_display_metrics(window_, w, h);
    if (std::abs(metrics.ui_scale - overlay_ui_scale_) > 0.01f) {
        apply_overlay_ui_scale(metrics.ui_scale);
        overlay_ui_scale_ = metrics.ui_scale;
        std::printf("FilamentBackend: overlay ui scale = %.2f "
                    "(framebuffer %.2fx%.2f)\n",
                    metrics.ui_scale, metrics.framebuffer_scale_x,
                    metrics.framebuffer_scale_y);
    }
    imgui_helper_->setDisplaySize(metrics.logical_w, metrics.logical_h,
                                  metrics.framebuffer_scale_x,
                                  metrics.framebuffer_scale_y);
    overlay_dt_ = dt;
}

bool FilamentBackend::overlay_handle_event(const void* sdl_event) {
    if (!overlay_enabled_ || !sdl_event) return false;

    const SDL_Event* e = static_cast<const SDL_Event*>(sdl_event);
    ImGuiIO& io = ImGui::GetIO();
#ifdef __ANDROID__
    // SDL_TOUCH_MOUSEID is Uint32(-1); avoid the macro's C-style cast.
    constexpr Uint32 touch_mouse_id = static_cast<Uint32>(-1);
#endif

    switch (e->type) {
        case SDL_MOUSEMOTION:
#ifdef __ANDROID__
            io.AddMouseSourceEvent(e->motion.which == touch_mouse_id
                ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
#endif
            io.AddMousePosEvent(static_cast<float>(e->motion.x),
                                static_cast<float>(e->motion.y));
            return io.WantCaptureMouse;

        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP: {
            int button = sdl_mouse_button_to_imgui(e->button.button);
            if (button >= 0) {
#ifdef __ANDROID__
                io.AddMouseSourceEvent(e->button.which == touch_mouse_id
                    ? ImGuiMouseSource_TouchScreen : ImGuiMouseSource_Mouse);
#endif
                io.AddMouseButtonEvent(button, e->type == SDL_MOUSEBUTTONDOWN);
            }
            return io.WantCaptureMouse;
        }

        case SDL_MOUSEWHEEL:
            // preciseX/preciseY (SDL 2.0.18+) give smooth trackpad scroll.
            io.AddMouseWheelEvent(e->wheel.preciseX, e->wheel.preciseY);
            return io.WantCaptureMouse;

        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            // Keep modifier state in sync first, then queue the key event.
            SDL_Keymod mods = static_cast<SDL_Keymod>(e->key.keysym.mod);
            io.AddKeyEvent(ImGuiMod_Ctrl,  (mods & KMOD_CTRL)  != 0);
            io.AddKeyEvent(ImGuiMod_Shift, (mods & KMOD_SHIFT) != 0);
            io.AddKeyEvent(ImGuiMod_Alt,   (mods & KMOD_ALT)   != 0);
            io.AddKeyEvent(ImGuiMod_Super, (mods & KMOD_GUI)   != 0);

            ImGuiKey key = sdl_keycode_to_imgui(e->key.keysym.sym);
            if (key != ImGuiKey_None) {
                io.AddKeyEvent(key, e->type == SDL_KEYDOWN);
            }
            return io.WantCaptureKeyboard;
        }

        case SDL_TEXTINPUT:
            io.AddInputCharactersUTF8(e->text.text);
            return io.WantCaptureKeyboard;

        case SDL_WINDOWEVENT:
            // Resize: refresh the ImGui display size so widgets relayout.
            // Not "consumed" — the renderer still needs the new extent.
            if (e->window.event == SDL_WINDOWEVENT_SIZE_CHANGED ||
                e->window.event == SDL_WINDOWEVENT_RESIZED) {
                const OverlayDisplayMetrics metrics =
                    overlay_display_metrics(window_, e->window.data1,
                                            e->window.data2);
                imgui_helper_->setDisplaySize(metrics.logical_w,
                                              metrics.logical_h,
                                              metrics.framebuffer_scale_x,
                                              metrics.framebuffer_scale_y);
            }
            return false;

        default:
            return false;
    }
}

void FilamentBackend::overlay_set_draw(OverlayDraw build_widgets) {
    // Stored for overlay_render(), which invokes
    // imgui_helper_->render(overlay_dt_, cb) each frame and renders the overlay
    // view on top of the scene.
    overlay_draw_ = std::move(build_widgets);
}

} // namespace heaven
