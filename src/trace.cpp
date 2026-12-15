#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "fixes.h"
#include "spicesdk.h"
#include "trace_thunk.h"

double fb_uptime();

namespace {

constexpr int kSlots = trace_thunk_slots;
constexpr int kEvents = 400000;

std::string names[kSlots];
struct Event {
    int64_t t;
    int slot;
    DWORD tid;
    std::atomic<bool> ready{false};
    int32_t value;
};
constexpr int kWatches = 16;
const volatile int32_t *watch_at[kWatches];
int32_t watch_last[kWatches];
std::string watch_names[kWatches];
int watches = 0;
SRWLOCK watch_lock = SRWLOCK_INIT;
Event *events;
std::atomic<int> count{0};
std::atomic<bool> dumped{false};
int64_t qpc0, freq;
double up0;

bool gated[kSlots];
bool any_gate = false;
thread_local int open_gates = 0;

void push(int slot, int32_t value) {
    int i = count.fetch_add(1, std::memory_order_relaxed);
    if (i >= kEvents) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    events[i].t = now.QuadPart;
    events[i].slot = slot;
    events[i].tid = GetCurrentThreadId();
    events[i].value = value;
    events[i].ready.store(true, std::memory_order_release);
}

void sample() {
    if (!watches) return;
    AcquireSRWLockExclusive(&watch_lock);
    for (int w = 0; w < watches; w++) {
        int32_t v = *watch_at[w];
        if (v != watch_last[w]) {
            watch_last[w] = v;
            push(2 * kSlots + w, v);
        }
    }
    ReleaseSRWLockExclusive(&watch_lock);
}

inline void record(int slot) {
    sample();
    int base = slot % kSlots;
    if (gated[base]) open_gates += slot < kSlots ? 1 : -1;
    if (any_gate && open_gates <= 0 && !gated[base]) return;
    push(slot, 0);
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
        if (sl >= 2 * kSlots)
            fprintf(f, "%.4f %lu %s=%ld\n", t, events[i].tid, watch_names[sl - 2 * kSlots].c_str(), long(events[i].value));
        else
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
extern "C" void trace_record(int slot) { record(slot); }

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
        if (line[0] == '=' && watches < kWatches && sscanf(line + 1, "%x %199s", &rva, name) == 2) {
            watch_at[watches] = reinterpret_cast<const volatile int32_t *>(game.base + rva);
            watch_last[watches] = *watch_at[watches];
            watch_names[watches] = name;
            watches++;
            continue;
        }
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
        auto target = base + rva;
        if (!is_entry(target)) {
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "trace: %s is not the start of a function, skipped", names[slot].c_str());
            continue;
        }
        if (hook(name, target, trace_thunk(slot), &trace_orig[slot])) {
            any_gate |= gated[slot];
            slot++;
        } else {
            gated[slot] = false;
        }
    }
    fclose(f);
    for (int w = 0; w < watches; w++) push(2 * kSlots + w, watch_last[w]);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "trace: %d functions, %d values", slot, watches);
    CloseHandle(CreateThread(nullptr, 0, dump, nullptr, 0, nullptr));
}
