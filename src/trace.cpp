#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "fixes.h"
#include "spicesdk.h"

double fb_uptime();

namespace {

using Fn = uint64_t(__fastcall *)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

constexpr int kSlots = 48;
constexpr int kEvents = 400000;

Fn orig[kSlots];
std::string names[kSlots];
struct Event {
    int64_t t;
    int slot;
    DWORD tid;
    std::atomic<bool> ready{false};
};
Event *events;
std::atomic<int> count{0};
std::atomic<bool> dumped{false};
int64_t qpc0, freq;
double up0;

bool gated[kSlots];
bool any_gate = false;
thread_local int open_gates = 0;

inline void record(int slot) {
    int base = slot % kSlots;
    if (gated[base]) open_gates += slot < kSlots ? 1 : -1;
    if (any_gate && open_gates <= 0 && !gated[base]) return;
    int i = count.fetch_add(1, std::memory_order_relaxed);
    if (i >= kEvents) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    events[i].t = now.QuadPart;
    events[i].slot = slot;
    events[i].tid = GetCurrentThreadId();
    events[i].ready.store(true, std::memory_order_release);
}

template <int I>
uint64_t __fastcall thunk(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
    record(I);
    uint64_t r = orig[I](a, b, c, d, e, f, g, h);
    record(I + kSlots);
    return r;
}

template <int... I>
constexpr void *table_of(std::integer_sequence<int, I...>, int i) {
    void *t[] = {reinterpret_cast<void *>(&thunk<I>)...};
    return t[i];
}

std::wstring cache_file(const wchar_t *name) {
    return cache_dir() + name;
}

void write_trace() {
    if (!events || dumped.exchange(true)) return;
    int n = count.load();
    if (n > kEvents) n = kEvents;
    FILE *f = _wfopen(cache_file(L"trace-out.txt").c_str(), L"w");
    if (!f) return;
    for (int i = 0; i < n; i++) {
        if (!events[i].ready.load(std::memory_order_acquire)) continue;
        double t = up0 + double(events[i].t - qpc0) / freq;
        int sl = events[i].slot;
        fprintf(f, "%.4f %lu %s%s\n", t, events[i].tid, names[sl % kSlots].c_str(), sl >= kSlots ? ".end" : "");
    }
    fclose(f);
}

DWORD WINAPI dump(void *) {
    Sleep(25000);
    write_trace();
    return 0;
}

}

void trace_flush() { write_trace(); }

void trace_install(const Module &game) {
    FILE *f = _wfopen(cache_file(L"trace.txt").c_str(), L"r");
    if (!f) return;
    events = static_cast<Event *>(VirtualAlloc(nullptr, sizeof(Event) * kEvents, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    LARGE_INTEGER q, fr;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&fr);
    qpc0 = q.QuadPart;
    freq = fr.QuadPart;
    up0 = fb_uptime();
    char line[256];
    int slot = 0;
    while (slot < kSlots && fgets(line, sizeof(line), f)) {
        unsigned rva;
        char name[200], mod[64];
        const uint8_t *base = game.base;
        if (sscanf(line, "%63s %x %199s", mod, &rva, name) == 3 && strstr(mod, ".dll")) {
            wchar_t wide[64];
            MultiByteToWideChar(CP_ACP, 0, mod, -1, wide, 64);
            base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(wide));
            if (!base) continue;
        } else if (sscanf(line, "%x %199s", &rva, name) != 2) {
            continue;
        }
        names[slot] = name[0] == '!' ? name + 1 : name;
        gated[slot] = name[0] == '!';
        any_gate |= gated[slot];
        auto target = base + rva;
        void *thunk_fn = table_of(std::make_integer_sequence<int, kSlots>{}, slot);
        if (hook(name, target, thunk_fn, reinterpret_cast<void **>(&orig[slot]))) slot++;
    }
    fclose(f);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "trace: %d functions", slot);
    CloseHandle(CreateThread(nullptr, 0, dump, nullptr, 0, nullptr));
}
