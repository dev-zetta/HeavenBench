/*
 * Regression coverage for high-FPS camera-path clock accumulation precision.
 */
#include "engine/camera_path.h"

#include <cmath>
#include <functional>
#include <vector>

namespace heaven::testing {
using TestFn = std::function<bool()>;
std::vector<TestFn>& registry();
struct Register {
    explicit Register(TestFn fn) { registry().push_back(std::move(fn)); }
};
} // namespace heaven::testing

namespace {

bool unit_camera_path_clock_precision() {
    heaven::CameraPath path;
    path.duration = 260.0f;

    heaven::CameraPathPlayer player(&path);
    player.reset();

    // Simulate 10,000 FPS (dt = 0.1 ms) over a 260 s tour: float32 accumulation
    // drifts by ~7 seconds (~2.6%), whereas double accumulation finishes within
    // a single millisecond of the authored duration.
    constexpr float kDt = 1.0f / 10000.0f;
    int steps = 0;
    while (!player.at_end() && steps < 3000000) {
        player.advance(kDt);
        ++steps;
    }

    const double elapsed = static_cast<double>(steps) * static_cast<double>(kDt);
    return player.at_end() &&
           std::abs(elapsed - static_cast<double>(path.duration)) < 0.01;
}

const heaven::testing::Register g_register_camera_path_clock_precision{
    &unit_camera_path_clock_precision};

} // namespace
