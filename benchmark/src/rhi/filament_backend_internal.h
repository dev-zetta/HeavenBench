/*
 * HeavenBench — FilamentBackend private implementation types
 *
 * Definitions of FilamentBackend's private nested types shared by the
 * backend's translation units. Include only from filament_backend*.cpp.
 */
#ifndef HEAVENBENCH_SRC_RHI_FILAMENT_BACKEND_INTERNAL_H_
#define HEAVENBENCH_SRC_RHI_FILAMENT_BACKEND_INTERNAL_H_

#include "rhi/filament_backend.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace heaven {

struct FilamentBackend::ScreenshotReadback {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
    std::vector<float> rgba_pq;
    std::atomic_bool complete = false;
};

} // namespace heaven

#endif // HEAVENBENCH_SRC_RHI_FILAMENT_BACKEND_INTERNAL_H_
