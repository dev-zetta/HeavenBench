/*
 * HeavenBench — Startup configuration resolution
 *
 * See startup_config.h.
 */
#include "app/startup_config.h"

#include "engine/config_file.h"
#include "engine/render_test_scene_catalog.h"

#include <SDL2/SDL.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace heaven {

namespace {

std::optional<std::filesystem::path> executable_dir_from_invocation(
        const std::optional<std::filesystem::path>& invocation) {
    namespace fs = std::filesystem;

    if (char* base = SDL_GetBasePath()) {
        fs::path result(base);
        SDL_free(base);
        if (!result.empty()) return result;
    }

    fs::path exe_dir;
    if (invocation && !invocation->empty()) {
        exe_dir = invocation->parent_path();
    }

    if (exe_dir.empty()) {
        std::error_code ec;
        const fs::path resolved = fs::read_symlink("/proc/self/exe", ec);
        if (!ec) exe_dir = resolved.parent_path();
    }

    if (!exe_dir.empty()) {
        return exe_dir;
    }

    return std::nullopt;
}

std::string relative_config_label(const std::string& path) {
    namespace fs = std::filesystem;

    const fs::path p(path);
    if (p.is_relative()) {
        return p.generic_string();
    }

    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (!ec) {
        const fs::path rel = fs::relative(p, cwd, ec);
        if (!ec && !rel.empty()) {
            return rel.generic_string();
        }
    }

    return p.filename().generic_string();
}

bool load_config_into(heaven::BenchConfig& cfg,
                      const std::string& path,
                      const std::string& display_path,
                      const std::function<void(const std::vector<std::string>&)>& emit) {
    heaven::ConfigLoadResult lr = heaven::load_config_file(path, cfg);
    emit(lr.diagnostics);
    cfg = lr.config;
    if (lr.parsed_ok) {
        std::printf("Loaded config file: %s\n", display_path.c_str());
    }
    return lr.parsed_ok;
}

} // namespace

std::filesystem::path executable_dir_or_cwd(
        const std::optional<std::filesystem::path>& invocation) {
    namespace fs = std::filesystem;

    if (auto exe_dir = executable_dir_from_invocation(invocation)) {
        return *exe_dir;
    }

    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    if (!ec) {
        return cwd;
    }

    return {};
}

std::optional<std::filesystem::path> runtime_user_directory() {
    if (auto configured = runtime_path_from_environment("HEAVEN_USER_DIR")) {
        return configured;
    }
#ifdef __ANDROID__
    if (const char* external = SDL_AndroidGetExternalStoragePath();
        external != nullptr && *external != '\0') {
        return std::filesystem::path(external);
    }
    if (char* preferred = SDL_GetPrefPath("zetta", "HeavenBench")) {
        std::filesystem::path result(preferred);
        SDL_free(preferred);
        if (!result.empty()) return result;
    }
    throw std::runtime_error("Cannot determine writable Android application storage");
#else
    return std::nullopt;
#endif
}

ResolvedConfig resolve_config(std::span<const std::string_view> args,
                              const RuntimePaths& runtime_paths) {
    heaven::ParseResult r = heaven::parse_cli(args);

    // The single diagnostic sink: every CLI/config message goes to stderr
    // through the existing path.
    auto emit = [](const std::vector<std::string>& msgs) {
        for (const std::string& msg : msgs)
            std::fprintf(stderr, "%s\n", msg.c_str());
    };
    emit(r.diagnostics);

    // Surface the packer activation intent for main()'s startup branch. This is
    // captured from the parsed result (not a BenchConfig field) exactly like
    // --config/--write-config. --pack-assets takes an optional value; when none
    // is present pack_target stays unset and main defaults it to "assets", so
    // there is no missing-value diagnostic to print here.
    PackInvocation pack;
    pack.requested = r.pack_requested;
    pack.target    = r.pack_target;
    pack.move      = r.pack_move;
    pack.overwrite = r.pack_overwrite;
    pack.texture_set_manifest = r.pack_texture_set;

    if (r.help_requested) {
        std::printf("%s", heaven::generate_help().c_str());
        std::printf(
            "\nControls: WASD=move, QE=up/down, Right-Mouse(hold)=look, "
            "Shift=fast, ESC=cancel run / quit\n"
            "          B=start benchmark run, C=toggle camera collision\n");
        std::exit(0);
    }
    if (r.list_test_scenes_requested) {
        for (const auto& scene : render_test_scene_catalog()) {
            std::printf("%-20s %.*s\n  %.*s\n", std::string(scene.id).c_str(),
                        static_cast<int>(scene.title.size()), scene.title.data(),
                        static_cast<int>(scene.description.size()), scene.description.data());
        }
        std::exit(0);
    }
    if (r.test_scene_invalid) throw std::runtime_error("Unknown render test scene; see --list-test-scenes");

    // Explicit files keep CLI precedence. Packaged launches also load an
    // existing config from their writable user root; development launchers
    // continue selecting the repository configuration explicitly.
    heaven::BenchConfig cfg;
    if (const auto default_data = runtime_path_from_environment("HEAVEN_DEFAULT_DATA")) {
        cfg.data_dir = default_data->string();
    }
    std::string config_path = runtime_paths.default_config_file().string();
    if (r.config_path) {
        // Preserve the CLI's cwd-relative file when the UI later saves it.
        config_path = std::filesystem::absolute(*r.config_path).string();
        load_config_into(cfg, *r.config_path,
                         relative_config_label(*r.config_path), emit);
    } else if (runtime_paths.user_directory()) {
        std::error_code error;
        if (std::filesystem::exists(config_path, error)) {
            load_config_into(cfg, config_path, config_path, emit);
        }
    }

    // Re-apply only the flags actually present on the command line so the CLI
    // wins where it overlaps the file: CLI > file > default.
    heaven::apply_cli_overlay(cfg, r);
    if (!cfg.render_test_scene.empty() &&
        (cfg.benchmark_mode || pack.requested || r.build_tessellation_cache_requested ||
         r.benchmark_loading_requested)) {
        throw std::runtime_error("Render test scenes cannot be combined with Heaven packing or scored/loading benchmarks");
    }
    if (r.microprofile.invalid) throw std::runtime_error("Invalid microprofiler options");
    if (r.capture.invalid || ((r.capture.output || r.capture.profile_output) && cfg.benchmark_mode)) {
        throw std::runtime_error("Invalid diagnostic options; capture/profile cannot be combined with a scored benchmark");
    }
    if (runtime_paths.user_directory() && cfg.tessellation.cache_file.empty()) {
        cfg.tessellation.cache_file = runtime_paths.tessellation_cache_file("", "", false);
    }

    // --write-config: serialize the Effective_Configuration and exit without
    // entering the render loop; report failures to calling scripts.
    if (r.write_config_path) {
        const auto diagnostics = heaven::write_config_file(*r.write_config_path, cfg);
        emit(diagnostics);
        std::exit(diagnostics.empty() ? 0 : 1);
    }

    return ResolvedConfig{
        std::move(cfg),
        std::move(pack),
        r.build_tessellation_cache_requested,
        std::move(r.tessellation_cache_target),
        r.benchmark_loading_requested,
        std::move(r.loading_benchmark_output),
        std::move(config_path), std::move(r.capture), std::move(r.microprofile)};
}

} // namespace heaven
