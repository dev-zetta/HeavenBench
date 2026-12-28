/*
 * HeavenBench — Headless (window-less) startup tasks
 *
 * See headless_tasks.h.
 */
#include "app/headless_tasks.h"

#include "engine/asset_file_system.h"
#include "engine/ground_relief_generator.h"
#include "engine/material_rhi.h"
#include "engine/null_backend.h"
#include "engine/path_resolver.h"
#include "engine/scene_rhi.h"
#include "engine/tessellation_cache_archive.h"

#include <cstdio>
#include <functional>

namespace heaven {

int build_tessellation_cache_headless(
        const BenchConfig& config, const std::optional<std::string>& target) {
    auto assets = AssetFileSystem::open(config.data_dir);
    if (!assets) {
        std::fprintf(stderr, "Tessellation cache: %s\n",
                     assets.error().message.c_str());
        return 1;
    }
    auto paths = PathResolver::create(config.data_dir);
    if (!paths) {
        std::fprintf(stderr, "Tessellation cache: %s\n",
                     paths.error().message.c_str());
        return 1;
    }
    const std::string cache_file = target.value_or(
        config.tessellation.cache_file.empty()
            ? default_tessellation_cache_archive(
                  config.data_dir, assets->is_zip())
            : config.tessellation.cache_file);
    if (config.features.ground_relief) {
        auto generated = ensure_ground_height(*paths, *assets);
        if (!generated) {
            std::fprintf(
                stderr,
                "Ground relief generation failed (normal-map fallback): %s\n",
                generated.error().message.c_str());
        }
    }

    NullBackend backend;
    RhiMaterialDatabase materials;
    materials.build(*paths, nullptr, std::cref(*assets));
    auto scene = load_scene_rhi(config, backend, materials, cache_file,
                                nullptr, std::cref(*assets));
    if (!scene) {
        std::fprintf(stderr, "Tessellation cache build failed: %s\n",
                     scene.error().message.c_str());
        return 1;
    }
    std::printf(
        "Tessellation cache ready: %s (%llu vertices, %llu triangles)\n",
        cache_file.c_str(),
        static_cast<unsigned long long>(scene->total_vertices),
        static_cast<unsigned long long>(scene->total_triangles));
    return 0;
}

} // namespace heaven
