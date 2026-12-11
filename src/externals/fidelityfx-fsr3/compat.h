// SPDX-License-Identifier: MIT
// The MSVC secure CRT functions the FidelityFX SDK sources call, for Linux (force-included by src/externals/CMakeLists.txt).
#pragma once
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <locale>
#include <FidelityFX/host/ffx_types.h>

// The SDK sizes the opaque FfxFsr3UpscalerContext for Windows' 2-byte wchar_t; the private context's resource names
// double on Linux.
#undef FFX_SDK_DEFAULT_CONTEXT_SIZE
#define FFX_SDK_DEFAULT_CONTEXT_SIZE (1024 * 256)

#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#define sprintf_s snprintf
#define FFX_UNUSED(x) ((void)(x))

inline int wcscpy_s(wchar_t* dst, size_t size, const wchar_t* src) {
    if (!size) return 1;
    std::wcsncpy(dst, src, size - 1);
    dst[size - 1] = L'\0';
    return 0;
}
template <size_t N> int wcscpy_s(wchar_t (&dst)[N], const wchar_t* src) { return wcscpy_s(dst, N, src); }

inline int strcpy_s(char* dst, size_t size, const char* src) {
    if (!size) return 1;
    std::strncpy(dst, src, size - 1);
    dst[size - 1] = '\0';
    return 0;
}

inline int wcstombs_s(size_t* converted, char* dst, size_t size, const wchar_t* src, size_t) {
    if (!size) return 1;
    const size_t n = std::wcstombs(dst, src, size - 1);
    dst[n == static_cast<size_t>(-1) ? 0 : n] = '\0';
    if (converted) *converted = (n == static_cast<size_t>(-1) ? 0 : n) + 1;
    return 0;
}
