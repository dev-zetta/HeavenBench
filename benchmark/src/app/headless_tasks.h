/*
 * HeavenBench — Headless (window-less) startup tasks
 *
 * Offline jobs main() runs instead of the interactive renderer.
 */
#ifndef HEAVENBENCH_SRC_APP_HEADLESS_TASKS_H_
#define HEAVENBENCH_SRC_APP_HEADLESS_TASKS_H_

#include "engine/cli_parser.h"  // BenchConfig

#include <optional>
#include <string>

namespace heaven {

// --build-tessellation-cache: load the scene through a NullBackend so the
// CPU tessellation archive is produced without creating a window or GPU.
int build_tessellation_cache_headless(
        const BenchConfig& config, const std::optional<std::string>& target);

} // namespace heaven

#endif // HEAVENBENCH_SRC_APP_HEADLESS_TASKS_H_
