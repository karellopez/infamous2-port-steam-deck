/* MSVC library calls used by AMD's FSR SDK 2.4.0 sources, for the Linux build (tools/ffx_linux/build_ffx_linux.py,
 * force-included into every file of libffx_fsr3_vk.so; agent fsr1, 2026-12-10). Bounded copies that always
 * terminate, as the _s versions do with valid arguments. */
#pragma once
#ifdef __cplusplus
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <codecvt>
#include <locale>
#include <string>

#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#ifndef _TRUNCATE
#define _TRUNCATE ((size_t)-1)
#endif

static inline int wcscpy_s(wchar_t* dst, size_t n, const wchar_t* src)
{
    if (!dst || !n) return 22;
    size_t i = 0;
    for (; src && src[i] && i + 1 < n; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}
template <size_t N> static inline int wcscpy_s(wchar_t (&dst)[N], const wchar_t* src) { return wcscpy_s(dst, N, src); }
static inline int strcpy_s(char* dst, size_t n, const char* src)
{
    if (!dst || !n) return 22;
    size_t i = 0;
    for (; src && src[i] && i + 1 < n; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}
static inline int strncpy_s(char* dst, size_t n, const char* src, size_t count)
{
    if (!dst || !n) return 22;
    size_t i = 0;
    for (; src && src[i] && i + 1 < n && i < count; i++) dst[i] = src[i];
    dst[i] = 0;
    return 0;
}
static inline int sprintf_s(char* dst, size_t n, const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt); const int r = vsnprintf(dst, n, fmt, ap); va_end(ap); return r;
}
static inline int swprintf_s(wchar_t* dst, size_t n, const wchar_t* fmt, ...)
{
    va_list ap; va_start(ap, fmt); const int r = vswprintf(dst, n, fmt, ap); va_end(ap); return r;
}
static inline int wcstombs_s(size_t* ret, char* dst, size_t n, const wchar_t* src, size_t count)
{
    if (!dst || !n) return 22;
    size_t r = wcstombs(dst, src, n - 1 < count ? n - 1 : count);
    if (r == (size_t)-1) r = 0;
    dst[r < n ? r : n - 1] = 0;
    if (ret) *ret = r + 1;
    return 0;
}
#endif
