/*
 * HeavenBench — Selectable window resolutions
 *
 * SDL-backed list of resolutions offered by the overlay Settings tab.
 */
#ifndef HEAVENBENCH_SRC_APP_WINDOW_RESOLUTIONS_H_
#define HEAVENBENCH_SRC_APP_WINDOW_RESOLUTIONS_H_

#include <utility>
#include <vector>

struct SDL_Window;

namespace heaven {

// Gather the selectable window resolutions for the overlay's Settings tab: the
// monitor's supported display modes plus a handful of common windowed sizes
// that fit within the desktop, de-duplicated and sorted largest-first. SDL is
// the source (the pure OverlayUI stays SDL-free and receives this list via
// set_available_resolutions). Returns an empty list if SDL cannot report modes,
// in which case the overlay falls back to plain Width/Height number fields.
std::vector<std::pair<int, int>> gather_window_resolutions(SDL_Window* win);

} // namespace heaven

#endif // HEAVENBENCH_SRC_APP_WINDOW_RESOLUTIONS_H_
