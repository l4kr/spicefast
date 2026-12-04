#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "MinHook.h"
#include "fixes.h"
#include "scan.h"
#include "spicesdk.h"

using TickFn = uint64_t(__cdecl *)();
using CalibrateFn = uint64_t(__fastcall *)(TickFn qpc, uint64_t freq);

static CalibrateFn calibrate_orig;
static TickFn *rdtsc_slot;

static std::wstring tsc_file() {
    wchar_t local[MAX_PATH];
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return {};
    return std::wstring(local) + L"\\spicefast\\cache\\tsc.txt";
}

static uint64_t cpu_key(uint64_t freq) {
    int r[4];
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const void *p, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ static_cast<const uint8_t *>(p)[i]) * 0x100000001b3ull;
    };
    for (int leaf : {0, 1, int(0x80000002), int(0x80000003), int(0x80000004)}) {
        __cpuid(r, leaf);
        if (leaf == 1) r[1] &= 0x00FFFFFF;
        mix(r, sizeof(r));
    }
    mix(&freq, sizeof(freq));
    return h;
}

static uint64_t __fastcall calibrate_hook(TickFn qpc, uint64_t freq) {
    auto path = tsc_file();
    uint64_t key = cpu_key(freq), cached_key = 0, cached = 0;
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"r")) {
        if (fscanf(f, "%llx %llu", &cached_key, &cached) != 2) cached = 0;
        fclose(f);
    }
    TickFn rd = *rdtsc_slot;
    if (cached && cached_key == key && rd) {
        uint64_t q0 = qpc(), t0 = rd();
        while (qpc() < q0 + freq / 50) {
        }
        uint64_t t1 = rd(), q1 = qpc();
        double est = double(t1 - t0) * double(freq) / double(q1 - q0);
        double off = est > double(cached) ? est - double(cached) : double(cached) - est;
        if (off <= double(cached) * 0.002) {
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "cpu clock: reused the measured rate %llu, skipped the 0.5 s calibration", cached);
            return cached;
        }
    }
    splash_caching("the CPU clock rate");
    uint64_t v = calibrate_orig(qpc, freq);
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"w")) {
        fprintf(f, "%llx %llu\n", key, v);
        fclose(f);
    }
    return v;
}

const uint8_t *find_tsc_calibration(const Module &avs, void ***slot) {
    Pattern p, loop;
    parse_pattern("56 57 41 54 41 55 41 56 41 57 55 48 83 EC 20 49 BA CD CC CC CC CC CC CC CC 48 89 D0 49 89 C9 49 F7 E2 48 C1 EA 03 "
                  "33 C9 33 C0 49 89 D6 4C 8B 05",
                  p);
    parse_pattern("83 FD 05 72", loop);
    auto fn = find_unique(avs.text, avs.text_size, p);
    if (!fn || find_all(fn, 0x80, loop).size() != 1) return nullptr;
    if (slot) *slot = reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(fn + 0x2D, 3, 7)));
    return fn;
}

using MemsetFn = void *(__cdecl *)(void *, int, size_t);
static MemsetFn avs_memset;

static void *__cdecl zero_heap(void *dst, int c, size_t n) {
    auto p = static_cast<uint8_t *>(dst);
    MEMORY_BASIC_INFORMATION a{}, b{};
    if (c == 0 && n >= (16u << 20) && !(reinterpret_cast<uintptr_t>(p) & 0xFFF) && !(n & 0xFFF) && VirtualQuery(p, &a, sizeof(a)) &&
        VirtualQuery(p + n - 1, &b, sizeof(b)) && a.AllocationBase == b.AllocationBase && a.State == MEM_COMMIT && b.State == MEM_COMMIT &&
        a.Type == MEM_PRIVATE && a.Protect == PAGE_READWRITE && b.Protect == PAGE_READWRITE && VirtualFree(p, n, MEM_DECOMMIT)) {
        if (VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE) == p) return dst;
        VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE);
    }
    return avs_memset(dst, c, n);
}

const uint8_t *find_heap_clear(const Module &avs) {
    Pattern p;
    parse_pattern("44 89 FB 49 8D 8E 80 00 00 00 41 89 D8 33 D2 41 C1 E0 0C E8 ?? ?? ?? ?? 41 C7 46 38 00 00 00 00", p);
    auto at = find_unique(avs.text, avs.text_size, p);
    if (!at) return nullptr;
    auto call = at + 19;
    auto fill = reinterpret_cast<const uint8_t *>(GetProcAddress(reinterpret_cast<HMODULE>(const_cast<uint8_t *>(avs.base)), "XCgsqzn00000f3"));
    return fill && rel32_target(call, 1, 5) == fill ? call : nullptr;
}

void install_tsc() {
    static bool done = false;
    if (done) return;
    Module avs = load_module(L"avs2-core.dll");
    if (!avs.text) return;
    done = true;
    auto fn = find_tsc_calibration(avs, reinterpret_cast<void ***>(&rdtsc_slot));
    if (!fn) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "cpu clock calibration: code not found in this version, skipped");
        return;
    }
    if (auto clear = find_heap_clear(avs)) {
        avs_memset = reinterpret_cast<MemsetFn>(const_cast<uint8_t *>(rel32_target(clear, 1, 5)));
        if (redirect_call("avs heap clear", clear, reinterpret_cast<void *>(zero_heap)))
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "avs heap cleared with fresh pages instead of writing every byte: on");
    }
    MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) return;
    auto t = const_cast<uint8_t *>(fn);
    if (MH_CreateHook(t, reinterpret_cast<void *>(calibrate_hook), reinterpret_cast<void **>(&calibrate_orig)) != MH_OK ||
        MH_EnableHook(t) != MH_OK) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "cpu clock calibration: hook failed, skipped");
    }
}
