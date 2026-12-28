/*
 * HeavenBench — Entry point
 *
 * A modern C++23 renderer for the Unigine Heaven scene, layered
 * on Google Filament (Vulkan with OpenGL fallback). The hand-rolled
 * GL 4.5 backend that used to sit alongside it was retired in v0.4.
 *
 * Usage:
 *   --data PATH           Loose assets, ZIP, or ZIP folder (default: assets)
 *   --width W --height H  Window size
 *   --fullscreen          Fullscreen mode
 *   --no-tessellation     Disable CPU tessellation entirely
 *   --no-heat-haze        Disable the chimney refraction grab pass
 */

#include "app/application.h"
#include "app/headless_tasks.h"
#include "app/startup_config.h"
#include "asset_packer/asset_packer.h"
#include "engine/loading_benchmark.h"
#include "engine/runtime_paths.h"

#include <SDL2/SDL.h>

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace heaven;

// ── Entry point ─────────────────────────────────────────────────

#ifdef __ANDROID__
// The separate SDL_main bridge calls this CMake-renamed entry point.
extern int heaven_main(int argc, char* argv[]);
#endif

int main(int argc, char* argv[]) try {
    // Resolve the Effective_Configuration first. resolve_config owns all CLI /
    // config diagnostics and the --help / --write-config early exits, and also
    // surfaces the used-asset packer activation intent below.
    std::vector<std::string_view> cli_args;
    cli_args.reserve(static_cast<std::size_t>(std::max(argc, 0)));
    for (int i = 0; i < argc; ++i) {
        cli_args.emplace_back(argv[i]);
    }

    std::optional<std::filesystem::path> executable_invocation;
    if (!cli_args.empty() && !cli_args.front().empty()) {
        executable_invocation = std::filesystem::path(cli_args.front());
    }

    const std::filesystem::path executable_dir =
        executable_dir_or_cwd(executable_invocation);
    const RuntimePaths runtime_paths(executable_dir, runtime_user_directory());
    ResolvedConfig resolved = resolve_config(cli_args, runtime_paths);
    if (runtime_paths.user_directory()) {
        std::filesystem::create_directories(*runtime_paths.user_directory());
    }

    // Used-asset packer hook (used-asset-packer). When the
    // --pack-assets token appeared on the command line we branch to the packer
    // BEFORE constructing Application, so the renderer, window, and Filament
    // backend are never initialized.
    //   • Target present: run the packer into that directory.
    //   • Target absent (--pack-assets alone, as the final token, or followed
    //     by another flag): default the Pack_Target to "assets/assets.zip". No
    //     error, no diagnostic.
    //   • Token absent: fall through to the normal renderer path. The
    //     packer resolves the Source_Tree from the same config Application would
    //     use, so the Used_Asset_Set matches a render run.
    if (resolved.pack.requested) {
        heaven::PackOptions opts;
        opts.target    = resolved.pack.target.value_or("assets/assets.zip");
        opts.move      = resolved.pack.move;
        opts.overwrite = resolved.pack.overwrite;
        opts.texture_set_manifest = resolved.pack.texture_set_manifest;
        return heaven::run_asset_packer(resolved.config, opts);
    }
    if (resolved.build_tessellation_cache) {
        return build_tessellation_cache_headless(
            resolved.config,
            resolved.tessellation_cache_target);
    }
    if (resolved.benchmark_loading) {
        const std::filesystem::path output = runtime_paths.loading_results_directory(
            resolved.loading_benchmark_output.value_or("loading-results"));
        auto result = run_loading_benchmark(resolved.config, output);
        if (!result) {
            std::fprintf(stderr, "Loading benchmark failed: %s\n",
                         result.error().message.c_str());
            return 1;
        }
        std::printf("Loading benchmark reports: %s\n",
                    output.string().c_str());
        return 0;
    }

    return Application(std::move(resolved.config), runtime_paths,
                       std::move(resolved.config_path), std::move(resolved.capture),
                       std::move(resolved.microprofile), std::move(executable_invocation)).run();
} catch (const std::exception& error) {
    std::fprintf(stderr, "HeavenBench failed: %s\n", error.what());
    return 1;
} catch (...) {
    std::fprintf(stderr, "HeavenBench failed with an unknown exception\n");
    return 1;
}
