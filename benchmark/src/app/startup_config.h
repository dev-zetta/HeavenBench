/*
 * HeavenBench — Startup configuration resolution
 *
 * Resolves the Effective_Configuration (CLI > config file > defaults),
 * owns every CLI/config diagnostic print and the --help / --write-config /
 * --list-test-scenes early exits, and locates executable/user directories.
 */
#ifndef HEAVENBENCH_SRC_APP_STARTUP_CONFIG_H_
#define HEAVENBENCH_SRC_APP_STARTUP_CONFIG_H_

#include "engine/cli_parser.h"
#include "engine/runtime_paths.h"
#include "engine/types.h"

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace heaven {


// The flag inventory, value parsing, weather/quality handling, and --help
// listing live in the GPU-free, host-testable engine/cli_parser module;
// JSON Config_File load/write/overlay lives in engine/config_file. Both
// deliberately avoid I/O and return collected diagnostics. `resolve_config`
// is the orchestrator that owns ALL printing and exit decisions: it routes
// every diagnostic (CLI and config alike) through the same fprintf(stderr,…)
// path, prints --help unchanged, and applies the precedence CLI > file >
// default before handing the Effective_Configuration to Application.

// Startup flow:
//   1. parse_cli() → emit its diagnostics.
//   2. --help → print the generated listing + Controls footer, exit(0).
//   3. Start from defaults and load --config FILE when provided. The repository
//      launcher supplies the canonical root config.json explicitly. Load
//      failures leave the current config unchanged and are NOT fatal — we print
//      diagnostics and continue into the render loop.
//   4. apply_cli_overlay() re-applies the flags actually present on the
//      command line so CLI wins over the file.
//   5. --write-config → serialize the Effective_Configuration, emit the
//      writer's diagnostics, and exit without entering the render loop.
//      A write failure returns a nonzero process status.
//   6. Otherwise return the Effective_Configuration to Application.
// Used-asset packer activation intent surfaced out of the parsed command line
// so main() can branch to the packer BEFORE constructing the renderer (no
// window, no backend, no writes on the renderer path). The four fields mirror
// the corresponding ParseResult members and are kept as a small POD so
// resolve_config can keep owning all diagnostic
// printing while main owns the renderer-vs-packer branch.
struct PackInvocation {
    bool                       requested = false;  // --pack-assets token seen
    std::optional<std::string> target;             // --pack-assets value
    bool                       move      = false;  // --pack-move
    bool                       overwrite = false;  // --pack-overwrite
    std::optional<std::string> texture_set_manifest;
};

struct ResolvedConfig {
    BenchConfig    config;
    PackInvocation pack;
    bool build_tessellation_cache = false;
    std::optional<std::string> tessellation_cache_target;
    bool benchmark_loading = false;
    std::optional<std::string> loading_benchmark_output;
    std::string    config_path = "config.json";
    VisualCaptureOptions capture;
    MicroprofileOptions microprofile;
};

// Directory containing the executable (SDL base path, argv[0] parent or
// /proc/self/exe), falling back to the current working directory.
std::filesystem::path executable_dir_or_cwd(
        const std::optional<std::filesystem::path>& invocation);

// Writable per-user root from HEAVEN_USER_DIR (or Android app storage).
std::optional<std::filesystem::path> runtime_user_directory();

ResolvedConfig resolve_config(std::span<const std::string_view> args,
                              const RuntimePaths& runtime_paths);

} // namespace heaven

#endif // HEAVENBENCH_SRC_APP_STARTUP_CONFIG_H_
