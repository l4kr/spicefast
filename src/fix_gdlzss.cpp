#include <windows.h>

#include <atomic>
#include <cstring>
#include <vector>

#include "fixes.h"
#include "gd_lzss.h"
#include "scan.h"
#include "spicesdk.h"

namespace {

using DecodeFn = uint64_t(__fastcall *)(uint8_t *, const uint8_t *, int);

DecodeFn decode_orig = nullptr;
bool verify = false;
std::atomic<long> calls{0}, verified{0}, differed{0};
std::atomic<int64_t> ticks{0}, ref_ticks{0}, bytes{0};

uint64_t __fastcall decode_hook(uint8_t *dst, const uint8_t *src, int cap) {
    if (!dst || !src) return decode_orig(dst, src, cap);
    uint32_t size = uint32_t(src[0]) << 24 | uint32_t(src[1]) << 16 | uint32_t(src[2]) << 8 | src[3];
    bool fits = int(size) >= 0 && int(size) <= cap, checking = verify && fits;
    std::vector<uint8_t> ref;
    if (checking) {
        ref.assign(dst, dst + size);
        ref.push_back(0);
    }
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    uint64_t r = gd_lzss_decode(dst, src, cap);
    QueryPerformanceCounter(&t1);
    ticks += t1.QuadPart - t0.QuadPart;
    calls++;
    if (fits) bytes += size;
    if (checking) {
        std::vector<uint8_t> mine(dst, dst + size);
        LARGE_INTEGER r0, r1;
        QueryPerformanceCounter(&r0);
        uint64_t rr = decode_orig(ref.data(), src, cap);
        QueryPerformanceCounter(&r1);
        ref_ticks += r1.QuadPart - r0.QuadPart;
        bool same = rr == r && std::memcmp(ref.data(), mine.data(), size) == 0;
        (same ? verified : differed)++;
        if (!same) {
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "texture decoder verify differed: size=%u ref=%llx got=%llx", size, (unsigned long long)rr, (unsigned long long)r);
            std::memcpy(dst, ref.data(), size);
            return rr;
        }
    }
    return r;
}

bool apply(const Module &game) {
    const char *what = "texture decoder";
    Pattern p;
    parse_pattern("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 8B 32 48 8B F9 8B 6A 04 0F CE 0F CD "
                  "41 3B F0 0F 8F ?? ?? ?? ?? 48 8D 5A 08 85 ED 75 13 44 8B C6 48 8B D3 FF 15 ?? ?? ?? ?? 33 C0 E9 ?? ?? ?? ?? "
                  "4C 8D 35 ?? ?? ?? ?? 33 D2 49 8B CE 41 B8 24 D4 00 00 FF 15 ?? ?? ?? ?? 48 BA 00 10 00 00 00 10 00 00",
                  p);
    auto fn = find_unique(game.text, game.text_size, p);
    if (!fn || !is_entry(fn)) return hook(what, nullptr, nullptr, nullptr);
    verify = GetFileAttributesW((cache_dir() + L"verify-lzss").c_str()) != INVALID_FILE_ATTRIBUTES;
    return hook(what, fn, reinterpret_cast<void *>(decode_hook), reinterpret_cast<void **>(&decode_orig));
}

}

void gd_lzss_report() {
    if (calls.load() == 0) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "texture decoder: %ld textures, %lld MB in %.1f ms (the game's decoder: %.1f ms), %ld verified, %ld differed", calls.load(),
           (long long)(bytes.load() >> 20), 1000.0 * double(ticks.load()) / double(f.QuadPart), 1000.0 * double(ref_ticks.load()) / double(f.QuadPart),
           verified.load(), differed.load());
}

Fix fix_gdlzss() { return {"texture decoder", apply}; }
