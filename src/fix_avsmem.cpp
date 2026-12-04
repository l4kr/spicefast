#include <windows.h>

#include <cstring>

#include "fixes.h"

using CopyFn = void *(__cdecl *)(void *dst, const void *src, int size);

static CopyFn copy_orig;

static void *__cdecl copy_hook(void *dst, const void *src, int size) {
    if (!dst || !src || size <= 0) return nullptr;
    auto d = static_cast<uint8_t *>(dst);
    auto s = static_cast<const uint8_t *>(src);
    if (d < s + size && s < d + size) return copy_orig(dst, src, size);
    std::memcpy(dst, src, size_t(size));
    return dst;
}

static bool apply(const Module &) {
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    auto fn = avs ? GetProcAddress(avs, "XCgsqzn00000ef") : nullptr;
    return hook("avs memcpy", reinterpret_cast<void *>(fn), reinterpret_cast<void *>(copy_hook), reinterpret_cast<void **>(&copy_orig));
}

Fix fix_avsmem() { return {"fast memory copies for avs", apply}; }
