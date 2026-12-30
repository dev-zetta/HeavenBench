/*
 * HeavenBench — 24-language EU localization unit tests (GPU-free)
 */
#include "engine/cli_parser.h"
#include "engine/config_file.h"
#include "engine/localization.h"
#include "rhi/overlay/settings_catalog.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace heaven::testing {
using TestFn = std::function<bool()>;
std::vector<TestFn>& registry();
struct Register {
    explicit Register(TestFn fn) { registry().push_back(std::move(fn)); }
};
}  // namespace heaven::testing

namespace {

struct LanguageGuard {
    ~LanguageGuard() { heaven::set_active_language(heaven::Language::En); }
};

bool unit_localization() {
    LanguageGuard restore_language;

    // 1. All 24 official EU languages are registered with unique ISO 639-1 codes.
    const auto langs = heaven::supported_languages();
    if (langs.size() != 24u) {
        std::fprintf(stderr, "[unit_localization] expected 24 EU languages, got %zu\n", langs.size());
        return false;
    }
    std::set<std::string_view> seen_codes;
    for (const auto& info : langs) {
        if (info.code.size() != 2u || info.code_upper.size() != 2u ||
            info.native_name.empty() || info.english_name.empty()) {
            std::fprintf(stderr, "[unit_localization] incomplete language metadata\n");
            return false;
        }
        if (!seen_codes.insert(info.code).second) {
            std::fprintf(stderr, "[unit_localization] duplicate language code: %.*s\n",
                         static_cast<int>(info.code.size()), info.code.data());
            return false;
        }
        if (heaven::parse_language_code(info.code) != info.id ||
            heaven::parse_language_code(info.code_upper) != info.id ||
            !heaven::is_valid_language_code(info.code)) {
            std::fprintf(stderr, "[unit_localization] round-trip parse failed for %.*s\n",
                         static_cast<int>(info.code.size()), info.code.data());
            return false;
        }
    }

    // 2. Regional tag normalization and fallback to English.
    if (heaven::parse_language_code("de-DE") != heaven::Language::De ||
        heaven::parse_language_code("fr_FR.UTF-8") != heaven::Language::Fr ||
        heaven::parse_language_code("el-GR") != heaven::Language::El ||
        heaven::parse_language_code("ro_RO") != heaven::Language::Ro ||
        heaven::parse_language_code("xx") != heaven::Language::En ||
        heaven::is_valid_language_code("xx")) {
        std::fprintf(stderr, "[unit_localization] regional/fallback parsing failed\n");
        return false;
    }

    // 3. Every catalog key has non-empty translations across all 24 languages.
    const auto entries = heaven::translation_entries();
    if (entries.size() < 50u) {
        std::fprintf(stderr, "[unit_localization] unexpectedly small translation table (%zu)\n",
                     entries.size());
        return false;
    }
    for (const auto& entry : entries) {
        for (std::size_t i = 0; i < heaven::kLanguageCount; ++i) {
            if (!entry.values[i] || !*entry.values[i]) {
                std::fprintf(stderr, "[unit_localization] empty translation for key '%.*s' lang %zu\n",
                             static_cast<int>(entry.key.size()), entry.key.data(), i);
                return false;
            }
        }
    }

    // 4. Lookup and tr_id stability across language switches.
    heaven::set_active_language(heaven::Language::De);
    if (std::string_view(heaven::tr("Settings")) != "Einstellungen" ||
        heaven::tr_id("Settings", "cfg") != "Einstellungen###cfg") {
        std::fprintf(stderr, "[unit_localization] German lookup/tr_id mismatch\n");
        return false;
    }
    heaven::set_active_language(heaven::Language::El);
    if (std::string_view(heaven::tr("Settings")) != "\xCE\xA1\xCF\x85\xCE\xB8\xCE\xBC\xCE\xAF\xCF\x83\xCE\xB5\xCE\xB9\xCF\x82") {
        std::fprintf(stderr, "[unit_localization] Greek lookup mismatch\n");
        return false;
    }
    heaven::set_active_language(heaven::Language::Bg);
    if (std::string_view(heaven::tr("Settings")) != "\xD0\x9D\xD0\xB0\xD1\x81\xD1\x82\xD1\x80\xD0\xBE\xD0\xB9\xD0\xBA\xD0\xB8") {
        std::fprintf(stderr, "[unit_localization] Bulgarian lookup mismatch\n");
        return false;
    }
    if (std::string_view(heaven::tr("Untranslated fallback key")) != "Untranslated fallback key") {
        std::fprintf(stderr, "[unit_localization] fallback failed\n");
        return false;
    }
    heaven::set_active_language(heaven::Language::En);

    // 4b. tr_stable yields the same ImGui ID in every language (including
    // English) so a live language switch keeps window position and the
    // selected tab.
    {
        if (heaven::tr_stable("Settings", "cfg") != "Settings###cfg") {
            std::fprintf(stderr, "[unit_localization] English tr_stable mismatch\n");
            return false;
        }
        for (const auto& info : langs) {
            heaven::set_active_language(info.id);
            const std::string label = heaven::tr_stable("Settings", "cfg");
            const auto marker = label.find("###");
            if (marker == std::string::npos || label.substr(marker) != "###cfg") {
                std::fprintf(stderr, "[unit_localization] unstable ID for %.*s: %s\n",
                             static_cast<int>(info.code.size()), info.code.data(), label.c_str());
                return false;
            }
        }
        heaven::set_active_language(heaven::Language::En);
    }

    // 5. SettingId::Language is Live and updates BenchConfig + active language.
    const auto& lang_entry = heaven::catalog_entry(heaven::SettingId::Language);
    if (lang_entry.apply != heaven::Apply::Live || lang_entry.panel != heaven::Panel::Settings) {
        std::fprintf(stderr, "[unit_localization] SettingId::Language must be Live on Settings panel\n");
        return false;
    }
    heaven::BenchConfig cfg{};
    lang_entry.apply_to(cfg, heaven::SettingValue{std::string{"pl"}});
    if (cfg.language != "pl" || heaven::active_language() != heaven::Language::Pl) {
        std::fprintf(stderr, "[unit_localization] catalog apply_to failed\n");
        return false;
    }
    heaven::set_active_language(heaven::Language::En);

    // Presentation-only settings never count as a workload change.
    if (heaven::catalog_affects_workload(heaven::SettingId::Language) ||
        heaven::catalog_affects_workload(heaven::SettingId::MusicVolume) ||
        !heaven::catalog_affects_workload(heaven::SettingId::TimeOfDay)) {
        std::fprintf(stderr, "[unit_localization] workload-neutral classification wrong\n");
        return false;
    }

    // 6. CLI `--language` and config_file `"ui.language"` round-trip.
    const std::array<std::string_view, 3> cli_args{"heaven_benchmark", "--language", "ro-RO"};
    const auto cli = heaven::parse_cli(cli_args);
    if (cli.config.language != "ro" || !cli.diagnostics.empty()) {
        std::fprintf(stderr, "[unit_localization] CLI --language parsing failed\n");
        return false;
    }
    const auto tmp = std::filesystem::temp_directory_path() / "heaven_unit_localization_cfg.json";
    const auto write_diags = heaven::write_config_file(tmp.string(), cli.config);
    if (!write_diags.empty()) {
        std::fprintf(stderr, "[unit_localization] config write failed\n");
        return false;
    }
    const heaven::BenchConfig base{};
    const auto loaded = heaven::load_config_file(tmp.string(), base);
    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    if (!loaded.parsed_ok || loaded.config.language != "ro") {
        std::fprintf(stderr, "[unit_localization] config round-trip failed (got '%s')\n",
                     loaded.config.language.c_str());
        return false;
    }

    std::printf("[unit_localization] passed (24 EU languages, %zu keys)\n", entries.size());
    return true;
}

const heaven::testing::Register reg_unit_localization{unit_localization};

}  // namespace
