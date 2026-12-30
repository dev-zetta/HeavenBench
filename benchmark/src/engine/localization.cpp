/*
 * HeavenBench — UI Localization runtime lookup (GPU-free)
 */
#include "engine/localization.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <unordered_map>

namespace heaven {
namespace {

constexpr std::array<LanguageInfo, kLanguageCount> kLanguages = {{
    {Language::En, "en", "EN", "English",      "English"},
    {Language::Bg, "bg", "BG", "Български",    "Bulgarian"},
    {Language::Hr, "hr", "HR", "Hrvatski",     "Croatian"},
    {Language::Cs, "cs", "CS", "Čeština",      "Czech"},
    {Language::Da, "da", "DA", "Dansk",        "Danish"},
    {Language::Nl, "nl", "NL", "Nederlands",   "Dutch"},
    {Language::Et, "et", "ET", "Eesti",        "Estonian"},
    {Language::Fi, "fi", "FI", "Suomi",        "Finnish"},
    {Language::Fr, "fr", "FR", "Français",     "French"},
    {Language::De, "de", "DE", "Deutsch",      "German"},
    {Language::El, "el", "EL", "Ελληνικά",     "Greek"},
    {Language::Hu, "hu", "HU", "Magyar",       "Hungarian"},
    {Language::Ga, "ga", "GA", "Gaeilge",      "Irish"},
    {Language::It, "it", "IT", "Italiano",     "Italian"},
    {Language::Lv, "lv", "LV", "Latviešu",     "Latvian"},
    {Language::Lt, "lt", "LT", "Lietuvių",     "Lithuanian"},
    {Language::Mt, "mt", "MT", "Malti",        "Maltese"},
    {Language::Pl, "pl", "PL", "Polski",       "Polish"},
    {Language::Pt, "pt", "PT", "Português",    "Portuguese"},
    {Language::Ro, "ro", "RO", "Română",       "Romanian"},
    {Language::Sk, "sk", "SK", "Slovenčina",   "Slovak"},
    {Language::Sl, "sl", "SL", "Slovenščina",  "Slovenian"},
    {Language::Es, "es", "ES", "Español",      "Spanish"},
    {Language::Sv, "sv", "SV", "Svenska",      "Swedish"},
}};

std::atomic<std::uint8_t> g_active_language{static_cast<std::uint8_t>(Language::En)};

std::string canonical_prefix(std::string_view code) {
    while (!code.empty() && std::isspace(static_cast<unsigned char>(code.front()))) {
        code.remove_prefix(1);
    }
    while (!code.empty() && std::isspace(static_cast<unsigned char>(code.back()))) {
        code.remove_suffix(1);
    }
    const std::size_t sep = code.find_first_of("-_.");
    if (sep != std::string_view::npos) {
        code = code.substr(0, sep);
    }
    std::string lower;
    lower.reserve(code.size());
    for (const char ch : code) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lower;
}

const std::unordered_map<std::string_view, const TranslationEntry*>& translation_index() {
    static const auto index = [] {
        const auto entries = translation_entries();
        std::unordered_map<std::string_view, const TranslationEntry*> map;
        map.reserve(entries.size() * 2 + 1);
        for (const TranslationEntry& entry : entries) {
            map.emplace(entry.key, &entry);
        }
        return map;
    }();
    return index;
}

}  // namespace

std::span<const LanguageInfo> supported_languages() noexcept {
    return kLanguages;
}

const LanguageInfo& language_info(Language lang) noexcept {
    const auto idx = static_cast<std::size_t>(lang);
    if (idx < kLanguages.size()) {
        return kLanguages[idx];
    }
    return kLanguages[0];
}

Language parse_language_code(std::string_view code) noexcept {
    const std::string lower = canonical_prefix(code);
    for (const LanguageInfo& info : kLanguages) {
        if (info.code == lower) {
            return info.id;
        }
    }
    return Language::En;
}

bool is_valid_language_code(std::string_view code) noexcept {
    const std::string lower = canonical_prefix(code);
    return std::any_of(kLanguages.begin(), kLanguages.end(),
                       [&lower](const LanguageInfo& info) { return info.code == lower; });
}

std::string normalize_language_code(std::string_view code) {
    return std::string(language_info(parse_language_code(code)).code);
}

void set_active_language(Language lang) noexcept {
    const auto idx = static_cast<std::size_t>(lang);
    g_active_language.store(
        idx < kLanguageCount ? static_cast<std::uint8_t>(idx) : 0u,
        std::memory_order_relaxed);
}

void set_active_language(std::string_view code) noexcept {
    set_active_language(parse_language_code(code));
}

Language active_language() noexcept {
    return static_cast<Language>(g_active_language.load(std::memory_order_relaxed));
}

const char* tr(Language lang, const char* en) noexcept {
    if (!en || lang == Language::En) {
        return en ? en : "";
    }
    const auto idx = static_cast<std::size_t>(lang);
    if (idx >= kLanguageCount) {
        return en;
    }
    const auto& map = translation_index();
    const auto it = map.find(std::string_view(en));
    if (it == map.end() || !it->second->values[idx] || !*it->second->values[idx]) {
        return en;
    }
    return it->second->values[idx];
}

const char* tr(const char* en) noexcept {
    return tr(active_language(), en);
}

const char* tr(Language lang, std::string_view en) noexcept {
    if (en.empty()) {
        return "";
    }
    const auto idx = static_cast<std::size_t>(lang);
    const auto& map = translation_index();
    const auto it = map.find(en);
    if (it != map.end()) {
        if (idx < kLanguageCount && it->second->values[idx] && *it->second->values[idx]) {
            return it->second->values[idx];
        }
        if (it->second->values[0]) {
            return it->second->values[0];
        }
    }
    return en.data();
}

const char* tr(std::string_view en) noexcept {
    return tr(active_language(), en);
}

std::string tr_id(const char* en, const char* stable_id) {
    if (active_language() == Language::En) {
        return std::string(stable_id ? stable_id : (en ? en : ""));
    }
    std::string out = tr(en);
    out.append("###");
    out.append(stable_id ? stable_id : (en ? en : ""));
    return out;
}

std::string tr_stable(const char* en, const char* stable_id) {
    std::string out = tr(en);
    out.append("###");
    out.append(stable_id ? stable_id : (en ? en : ""));
    return out;
}

}  // namespace heaven
