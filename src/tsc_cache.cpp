#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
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
    return cache_root() + L"tsc.txt";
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

static uint64_t cached_rate(uint64_t freq) {
    auto path = tsc_file();
    uint64_t cached_key = 0, cached = 0;
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"r")) {
        if (fscanf(f, "%llx %llu", &cached_key, &cached) != 2) cached = 0;
        fclose(f);
    }
    return cached_key == cpu_key(freq) ? cached : 0;
}

static void save_rate(uint64_t freq, uint64_t v) {
    auto path = tsc_file();
    if (FILE *f = path.empty() ? nullptr : _wfopen(path.c_str(), L"w")) {
        fprintf(f, "%llx %llu\n", cpu_key(freq), v);
        fclose(f);
    }
}

static bool confirms(uint64_t cached, TickFn qpc, TickFn rd, uint64_t freq) {
    uint64_t q0 = qpc(), t0 = rd();
    while (qpc() < q0 + freq / 50) {
    }
    uint64_t t1 = rd(), q1 = qpc();
    double est = double(t1 - t0) * double(freq) / double(q1 - q0);
    double off = est > double(cached) ? est - double(cached) : double(cached) - est;
    return off <= double(cached) * 0.002;
}

static std::mutex tsc_lock;
static HANDLE rate_ready;
static HANDLE confirm_ready;
static uint64_t confirmed_rate;
static uint64_t confirmed_freq;
static uint64_t measured_rate;
static uint64_t measured_freq;
static double rate_wait_ms;

static bool paired(uint64_t &tsc, LONGLONG &qpc);

struct ConfirmArgs {
    uint64_t want;
    HANDLE ev;
};

static DWORD WINAPI confirm_cached_rate(void *param) {
    std::unique_ptr<ConfirmArgs> args(static_cast<ConfirmArgs *>(param));
    uint64_t want = args->want;
    HANDLE ev = args->ev;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = uint64_t(f.QuadPart);
    uint64_t t0 = 0, t1 = 0;
    LONGLONG q0 = 0, q1 = 0;
    if (paired(t0, q0)) {
        Sleep(15);
        LARGE_INTEGER q;
        do QueryPerformanceCounter(&q);
        while (q.QuadPart - q0 < f.QuadPart / 50);
        if (paired(t1, q1) && q1 > q0 && t1 > t0) {
            double est = double(t1 - t0) * double(freq) / double(q1 - q0);
            double off = est > double(want) ? est - double(want) : double(want) - est;
            if (off <= double(want) * 0.002) {
                confirmed_rate = want;
                confirmed_freq = freq;
            }
        }
    }
    SetEvent(ev);
    return 0;
}

static bool early_confirmed(uint64_t cached, uint64_t freq) {
    HANDLE ev = nullptr;
    {
        std::lock_guard<std::mutex> g(tsc_lock);
        ev = confirm_ready;
    }
    if (!ev) return false;
    return WaitForSingleObject(ev, 100) == WAIT_OBJECT_0 && confirmed_rate == cached && confirmed_freq == freq;
}

static bool paired(uint64_t &tsc, LONGLONG &qpc) {
    for (int i = 0; i < 100; i++) {
        _mm_lfence();
        uint64_t a = __rdtsc();
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        _mm_lfence();
        uint64_t b = __rdtsc();
        if (b - a < 20000) {
            tsc = a + (b - a) / 2;
            qpc = q.QuadPart;
            return true;
        }
    }
    return false;
}

static DWORD WINAPI measure_rate(void *param) {
    HANDLE ev = static_cast<HANDLE>(param);
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    measured_freq = uint64_t(f.QuadPart);
    uint64_t t0 = 0, t1 = 0;
    LONGLONG q0 = 0, q1 = 0;
    if (paired(t0, q0)) {
        Sleep(480);
        LARGE_INTEGER q;
        do QueryPerformanceCounter(&q);
        while (q.QuadPart - q0 < f.QuadPart / 2);
        if (paired(t1, q1) && q1 > q0 && t1 > t0) measured_rate = uint64_t(double(t1 - t0) * double(f.QuadPart) / double(q1 - q0));
    }
    SetEvent(ev);
    return 0;
}

static HANDLE ensure_rate_worker() {
    std::lock_guard<std::mutex> g(tsc_lock);
    if (rate_ready) return rate_ready;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) return nullptr;
    HANDLE t = CreateThread(nullptr, 0, measure_rate, ev, 0, nullptr);
    if (!t) {
        CloseHandle(ev);
        return nullptr;
    }
    CloseHandle(t);
    rate_ready = ev;
    return ev;
}

void start_tsc_early() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t cached = cached_rate(uint64_t(f.QuadPart));
    if (cached != 0) {
        std::lock_guard<std::mutex> g(tsc_lock);
        if (rate_ready || confirm_ready) return;
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) return;
        auto *args = new ConfirmArgs{cached, ev};
        HANDLE t = CreateThread(nullptr, 0, confirm_cached_rate, args, 0, nullptr);
        if (t) {
            confirm_ready = ev;
            CloseHandle(t);
        } else {
            delete args;
            CloseHandle(ev);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> g(tsc_lock);
        if (rate_ready || confirm_ready) return;
    }
    ensure_rate_worker();
}

static uint64_t __fastcall calibrate_hook(TickFn qpc, uint64_t freq) {
    uint64_t cached = cached_rate(freq);
    TickFn rd = *rdtsc_slot;
    if (cached && rd && (early_confirmed(cached, freq) || confirms(cached, qpc, rd, freq))) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "cpu clock: reused the measured rate %llu, skipped the 0.5 s calibration", cached);
        return cached;
    }
    HANDLE ev = nullptr;
    {
        std::lock_guard<std::mutex> g(tsc_lock);
        ev = rate_ready;
    }
    if (ev && rd) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        bool ok = WaitForSingleObject(ev, 1500) == WAIT_OBJECT_0 && measured_rate && measured_freq == freq;
        QueryPerformanceCounter(&b);
        double wait_ms = double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart);
        if (ok && confirms(measured_rate, qpc, rd, freq)) {
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "cpu clock: %llu ticks per second, measured during spice's startup (waited %.0f ms for it)", measured_rate, wait_ms);
            save_rate(freq, measured_rate);
            return measured_rate;
        }
    }
    splash_caching("the CPU clock rate");
    uint64_t v = calibrate_orig(qpc, freq);
    save_rate(freq, v);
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

static uint64_t qpc_now() {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return uint64_t(q.QuadPart);
}

static uint64_t tsc_now() { return __rdtsc(); }

static uint64_t inline_rate() {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    uint64_t freq = uint64_t(f.QuadPart);
    uint64_t cached = cached_rate(freq);
    if (cached && (early_confirmed(cached, freq) || confirms(cached, qpc_now, tsc_now, freq))) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "cpu clock: reused the measured rate %llu, skipped the 0.5 s calibration", cached);
        return cached;
    }
    HANDLE ev = ensure_rate_worker();
    QueryPerformanceCounter(&a);
    bool ok = ev && WaitForSingleObject(ev, 1500) == WAIT_OBJECT_0 && measured_rate;
    QueryPerformanceCounter(&b);
    rate_wait_ms = double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart);
    if (!ok) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "cpu clock: could not be measured during spice's startup, measuring as usual");
        return 0;
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "cpu clock: %llu ticks per second, measured during spice's startup (waited %.0f ms for it)", measured_rate, rate_wait_ms);
    save_rate(uint64_t(f.QuadPart), measured_rate);
    return measured_rate;
}

const uint8_t *find_inline_calibration(const Module &avs, const uint8_t **resume) {
    Pattern p, end;
    parse_pattern("4C 8B 35 ?? ?? ?? ?? 48 B9 CD CC CC CC CC CC CC CC 48 89 F8 48 F7 E1 48 89 D3 48 C1 EB 03", p);
    parse_pattern("48 01 FF 48 8D 1D", end);
    auto at = find_unique(avs.text, avs.text_size, p);
    if (!at) return nullptr;
    auto ends = find_all(at, 0x200, end);
    if (ends.size() != 1) return nullptr;
    if (resume) *resume = ends[0] + 3;
    return at + 7;
}

static bool skip_inline_calibration(const Module &avs) {
    const uint8_t *resume = nullptr;
    auto site = find_inline_calibration(avs, &resume);
    if (!site) return false;
    auto stub = near_alloc(site, 80);
    if (!stub) return false;
    auto fits = [](int64_t d) { return d >= INT32_MIN && d <= INT32_MAX; };
    int64_t d_back = resume - (stub + 61);
    int64_t d_again = (site + 10) - (stub + 76);
    int64_t d_to = stub - (site + 5);
    if (!fits(d_back) || !fits(d_again) || !fits(d_to)) return false;
    if (!ensure_rate_worker()) return false;
    auto fn = reinterpret_cast<uint64_t>(&inline_rate);
    uint8_t code[76] = {
        0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,
        0x55, 0x48, 0x89, 0xE5, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x83, 0xEC, 0x20,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0x89, 0xEC, 0x5D,
        0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,
        0x48, 0x85, 0xC0, 0x74, 0x08, 0x48, 0x89, 0xC7, 0xE9, 0, 0, 0, 0,
    };
    std::memcpy(code + 24, &fn, 8);
    auto back = static_cast<int32_t>(d_back);
    std::memcpy(code + 57, &back, 4);
    std::memcpy(code + 61, site, 10);
    code[71] = 0xE9;
    auto again = static_cast<int32_t>(d_again);
    std::memcpy(code + 72, &again, 4);
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
    uint8_t jump[10] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90, 0x90};
    auto to = static_cast<int32_t>(d_to);
    std::memcpy(jump + 1, &to, 4);
    return patch_bytes("cpu clock calibration", site, jump, sizeof(jump));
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
    auto fn = fb_off("tsc") ? nullptr : find_tsc_calibration(avs, reinterpret_cast<void ***>(&rdtsc_slot));
    if (fb_off("tsc")) {
        if (auto clear = find_heap_clear(avs)) {
            avs_memset = reinterpret_cast<MemsetFn>(const_cast<uint8_t *>(rel32_target(clear, 1, 5)));
            redirect_call("avs heap clear", clear, reinterpret_cast<void *>(zero_heap));
        }
        return;
    }
    if (!fn) {
        if (skip_inline_calibration(avs))
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "cpu clock rate measured during spice's startup instead of a 0.5 s pause: on");
        else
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
    scan_memo_touch(t - 8, 24);
    if (MH_CreateHook(t, reinterpret_cast<void *>(calibrate_hook), reinterpret_cast<void **>(&calibrate_orig)) != MH_OK ||
        MH_EnableHook(t) != MH_OK) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "cpu clock calibration: hook failed, skipped");
    }
}
