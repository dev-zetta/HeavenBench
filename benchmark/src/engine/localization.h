/*
 * HeavenBench — UI Localization (24 official EU languages, GPU-free)
 *
 * Provides zero-allocation per-frame translation lookup (`tr()`) and stable
 * ImGui ID composition (`tr_id()`) across English and the other 23 official
 * languages of the European Union. Unknown keys fall back to the English
 * source string verbatim so the UI never displays blank labels or crashes.
 */
#ifndef HEAVENBENCH_SRC_ENGINE_LOCALIZATION_H_
#define HEAVENBENCH_SRC_ENGINE_LOCALIZATION_H_

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace heaven {

enum class Language : std::uint8_t {
    En = 0,  // English
    Bg,      // Български (Bulgarian)
    Hr,      // Hrvatski (Croatian)
    Cs,      // Čeština (Czech)
    Da,      // Dansk (Danish)
    Nl,      // Nederlands (Dutch)
    Et,      // Eesti (Estonian)
    Fi,      // Suomi (Finnish)
    Fr,      // Français (French)
    De,      // Deutsch (German)
    El,      // Ελληνικά (Greek)
    Hu,      // Magyar (Hungarian)
    Ga,      // Gaeilge (Irish)
    It,      // Italiano (Italian)
    Lv,      // Latviešu (Latvian)
    Lt,      // Lietuvių (Lithuanian)
    Mt,      // Malti (Maltese)
    Pl,      // Polski (Polish)
    Pt,      // Português (Portuguese)
    Ro,      // Română (Romanian)
    Sk,      // Slovenčina (Slovak)
    Sl,      // Slovenščina (Slovenian)
    Es,      // Español (Spanish)
    Sv,      // Svenska (Swedish)
    Count
};

inline constexpr std::size_t kLanguageCount = static_cast<std::size_t>(Language::Count);

struct LanguageInfo {
    Language         id;
    std::string_view code;          // ISO 639-1 lowercase ("en", "de", ...)
    std::string_view code_upper;    // Compact menu badge ("EN", "DE", ...)
    std::string_view native_name;   // UTF-8 native name ("Deutsch", "Ελληνικά", ...)
    std::string_view english_name;  // English name ("German", "Greek", ...)
};

[[nodiscard]] std::span<const LanguageInfo> supported_languages() noexcept;
[[nodiscard]] const LanguageInfo& language_info(Language lang) noexcept;

// Parse ISO 639-1 code (case-insensitive; strips regional tags like "fr-FR" or
// "de_DE"). Returns Language::En for unrecognized codes.
[[nodiscard]] Language parse_language_code(std::string_view code) noexcept;
[[nodiscard]] bool is_valid_language_code(std::string_view code) noexcept;
[[nodiscard]] std::string normalize_language_code(std::string_view code);

// Active UI language (process-wide, atomic). OverlayUI syncs this from the
// working BenchConfig each frame so live edits take effect immediately.
void set_active_language(Language lang) noexcept;
void set_active_language(std::string_view code) noexcept;
[[nodiscard]] Language active_language() noexcept;

// Zero-allocation translation lookup. Returns `en` directly when the active
// language is English or if `en` has no entry in the active table.
[[nodiscard]] const char* tr(const char* en) noexcept;
[[nodiscard]] const char* tr(Language lang, const char* en) noexcept;
[[nodiscard]] const char* tr(std::string_view en) noexcept;
[[nodiscard]] const char* tr(Language lang, std::string_view en) noexcept;

// Compose a localized ImGui label with a stable `###id` suffix so switching
// languages live preserves window positions, open tabs, and widget focus.
[[nodiscard]] std::string tr_id(const char* en, const char* stable_id);

// Same as tr_id() but the ImGui ID is identical in EVERY language, including
// English ("<translated>###<stable_id>"). Use it for stateful ImGui objects
// (windows, tab items) so a live language switch preserves position, size and
// the selected tab. Stateless items may keep using tr_id().
[[nodiscard]] std::string tr_stable(const char* en, const char* stable_id);

// Generated translation table entry (defined in localization_data.cpp).
struct TranslationEntry {
    std::string_view key;
    const char*      values[kLanguageCount];
};

[[nodiscard]] std::span<const TranslationEntry> translation_entries() noexcept;

}  // namespace heaven

#endif  // HEAVENBENCH_SRC_ENGINE_LOCALIZATION_H_
