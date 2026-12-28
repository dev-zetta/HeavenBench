/*
 * HeavenBench — Selectable window resolutions
 *
 * See window_resolutions.h.
 */
#include "app/window_resolutions.h"

#include "rhi/rhi.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <array>

namespace heaven {

std::vector<std::pair<int, int>> gather_window_resolutions(SDL_Window* win) {
#ifdef __ANDROID__
    // The Activity owns the Android Surface; desktop window modes cannot
    // resize it. Offer only its current pixel extent.
    const char* driver = SDL_GetCurrentVideoDriver();
    if (driver && SDL_strcmp(driver, "android") == 0) {
        int width = 0;
        int height = 0;
        if (win) get_drawable_size(win, width, height);
        if (width > 0 && height > 0) return {{width, height}};
        return {};
    }
#endif

    std::vector<std::pair<int, int>> out;
    auto add_unique = [&out](int w, int h) {
        if (w <= 0 || h <= 0) return;
        for (const auto& p : out)
            if (p.first == w && p.second == h) return;
        out.emplace_back(w, h);
    };

    int disp = win ? SDL_GetWindowDisplayIndex(win) : 0;
    disp = std::max(disp, 0);

    // Desktop extent, used to filter the common windowed sizes so we never offer
    // a window larger than the screen.
    int desk_w = 0, desk_h = 0;
    SDL_DisplayMode desktop;
    if (SDL_GetDesktopDisplayMode(disp, &desktop) == 0) {
        desk_w = desktop.w;
        desk_h = desktop.h;
    }

    // The monitor's advertised modes (fullscreen-capable resolutions).
    const int mode_count = SDL_GetNumDisplayModes(disp);
    for (int i = 0; i < mode_count; ++i) {
        SDL_DisplayMode mode;
        if (SDL_GetDisplayMode(disp, i, &mode) == 0) {
            add_unique(mode.w, mode.h);
        }
    }

    // Common windowed resolutions, included when they fit within the desktop.
    constexpr std::array kCommon = {
        std::pair{1280, 720},  std::pair{1366, 768},
        std::pair{1600, 900},  std::pair{1920, 1080},
        std::pair{2560, 1440}, std::pair{3440, 1440},
        std::pair{3840, 2160},
    };
    for (const auto& [w, h] : kCommon) {
        if ((desk_w == 0 || w <= desk_w) && (desk_h == 0 || h <= desk_h)) {
            add_unique(w, h);
        }
    }

    // Largest-first so the dropdown reads top-down from highest resolution.
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second > b.second;
    });
    return out;
}

} // namespace heaven
