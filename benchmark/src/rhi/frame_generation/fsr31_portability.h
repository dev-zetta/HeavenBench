#ifndef HEAVEN_FSR31_PORTABILITY_H
#define HEAVEN_FSR31_PORTABILITY_H

#include <cstdint>

// Forward declaration and stub for unused FidelityFX API 2.x external-provider
// helpers declared in ffx_provider.h (AMD omits ffxProviderExternal from the
// open-source MIT kit).
class ffxProvider;
class ffxProviderExternal {
public:
    bool Valid() const noexcept { return false; }
    uint64_t GetId() const noexcept { return 0; }
    const char* GetVersionName() const noexcept { return ""; }
    bool CanProvide(uint64_t) const noexcept { return false; }
    bool IsSupported(void*) const noexcept { return false; }
    ffxProvider* operator&() noexcept { return nullptr; }
    const ffxProvider* operator&() const noexcept { return nullptr; }
};

#ifndef _WIN32
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <locale>
#include <string>

using std::abs;

#define _countof(array) (sizeof(array) / sizeof((array)[0]))
#define sprintf_s std::snprintf
#ifndef __declspec
#define __declspec(x)
#endif
#ifndef _TRUNCATE
#define _TRUNCATE (static_cast<size_t>(-1))
#endif
#ifndef UNREFERENCED_PARAMETER
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#endif

inline int wcscpy_s(wchar_t* dest, size_t capacity, const wchar_t* source) {
    if (!dest || !capacity || !source) return EINVAL;
    const size_t length = std::wcslen(source);
    if (length >= capacity) { dest[0] = L'\0'; return ERANGE; }
    std::wmemcpy(dest, source, length + 1);
    return 0;
}
template<size_t N> int wcscpy_s(wchar_t (&dest)[N], const wchar_t* source) {
    return wcscpy_s(dest, N, source);
}
inline int strcpy_s(char* dest, size_t capacity, const char* source) {
    if (!dest || !capacity || !source) return EINVAL;
    const size_t length = std::strlen(source);
    if (length >= capacity) { dest[0] = '\0'; return ERANGE; }
    std::memcpy(dest, source, length + 1);
    return 0;
}
inline int strncpy_s(char* dest, size_t capacity, const char* source, size_t count) {
    if (!dest || !capacity || !source) return EINVAL;
    const size_t max_copy = (count == _TRUNCATE) ? (capacity - 1) : std::min(count, capacity - 1);
    const size_t length = strnlen(source, max_copy);
    std::memcpy(dest, source, length);
    dest[length] = '\0';
    return 0;
}
// Use the SDK's own utility macros once, including FFX_UNUSED needed by
// ffx_message.cpp, instead of redefining them before its other headers.
#include <api/internal/ffx_util.h>
#include <api/internal/ffx_internal_types.h>

// Unix wchar_t is four bytes; the SDK's numerous wide descriptor names make
// its private FI context larger than the Windows-sized opaque reservation.
// Preserve the SDK's compile-time size oracle and widen only the reservation.
#if !defined(FFX_SDK_DEFAULT_CONTEXT_SIZE) || FFX_SDK_DEFAULT_CONTEXT_SIZE != (1024 * 128)
#error "Pinned SDK context definition changed; review Unix ABI reservation"
#endif
#undef FFX_SDK_DEFAULT_CONTEXT_SIZE
#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)

#endif

#endif // HEAVEN_FSR31_PORTABILITY_H
