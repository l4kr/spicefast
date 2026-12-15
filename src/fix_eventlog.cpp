#pragma comment(lib, "advapi32.lib")
#include <mutex>
#include <thread>

#include "eventlog_cache.h"
#include "fixes.h"
#include "spicesdk.h"

using CloseFn = BOOL(WINAPI *)(HANDLE);

static constexpr DWORD kScanFlags = EVENTLOG_SEQUENTIAL_READ | EVENTLOG_BACKWARDS_READ;

template <bool Wide>
struct EventLog {
    static inline ReadEventLogFn read_orig = nullptr;
    static inline CloseFn close_orig = nullptr;
    static inline EventLogCache cache;
    static inline std::mutex lock;
    static inline std::vector<uint8_t> snapshot;
    static inline DWORD oldest = 0, count = 0;
    static inline bool ok = false;
    static inline HANDLE ready = nullptr;
};

static bool log_shape(HANDLE h, DWORD &oldest, DWORD &count) {
    return GetOldestEventLogRecord(h, &oldest) && GetNumberOfEventLogRecords(h, &count);
}

template <bool Wide>
static void take_snapshot() {
    using L = EventLog<Wide>;
    HANDLE h = Wide ? OpenEventLogW(nullptr, L"Application") : OpenEventLogA(nullptr, "Application");
    if (h) {
        DWORD oldest = 0, count = 0, oldest2 = 0, count2 = 0;
        std::vector<uint8_t> all, buf(0x7FFFF);
        bool ok = log_shape(h, oldest, count);
        while (ok) {
            DWORD got = 0, need = 0;
            BOOL read = Wide ? ReadEventLogW(h, kScanFlags, 0, buf.data(), DWORD(buf.size()), &got, &need)
                             : ReadEventLogA(h, kScanFlags, 0, buf.data(), DWORD(buf.size()), &got, &need);
            if (read && !got) {
                ok = false;
                break;
            }
            if (read) {
                all.insert(all.end(), buf.data(), buf.data() + got);
                continue;
            }
            DWORD err = GetLastError();
            if (err == ERROR_INSUFFICIENT_BUFFER && need > buf.size()) {
                buf.resize(need);
                continue;
            }
            ok = err == ERROR_HANDLE_EOF;
            break;
        }
        if (ok && log_shape(h, oldest2, count2) && oldest2 == oldest && count2 == count) {
            L::snapshot = std::move(all);
            L::oldest = oldest;
            L::count = count;
            L::ok = true;
        }
        CloseEventLog(h);
    }
    SetEvent(L::ready);
}

template <bool Wide>
static const std::vector<uint8_t> *snapshot_for(HANDLE h, DWORD flags) {
    using L = EventLog<Wide>;
    if (flags != kScanFlags || !L::ready) return nullptr;
    if (WaitForSingleObject(L::ready, 10000) != WAIT_OBJECT_0 || !L::ok) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log: the early read did not finish, reading it live");
        return nullptr;
    }
    DWORD oldest = 0, count = 0;
    if (!log_shape(h, oldest, count) || oldest != L::oldest || count != L::count) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log changed since the early read, reading it live");
        return nullptr;
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log: %lu records served from the early read", count);
    return &L::snapshot;
}

template <bool Wide>
static BOOL WINAPI read_hook(HANDLE h, DWORD flags, DWORD offset, LPVOID buf, DWORD size, DWORD *got, DWORD *need) {
    using L = EventLog<Wide>;
    std::lock_guard<std::mutex> guard(L::lock);
    return L::cache.read(L::read_orig, h, flags, offset, buf, size, got, need);
}

template <bool Wide>
static BOOL WINAPI close_hook(HANDLE h) {
    using L = EventLog<Wide>;
    {
        std::lock_guard<std::mutex> guard(L::lock);
        L::cache.forget(h);
    }
    return L::close_orig(h);
}

template <bool Wide>
static bool serve(void **read_slot, void **close_slot) {
    using L = EventLog<Wide>;
    if (spice_handles_event_log(*read_slot)) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log: spice already skips the scan");
        return true;
    }
    if (!g_dry_run) {
        L::ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        L::cache.set_snapshot(snapshot_for<Wide>);
        std::thread(take_snapshot<Wide>).detach();
    }
    return patch_iat(close_slot, reinterpret_cast<void *>(close_hook<Wide>), reinterpret_cast<void **>(&L::close_orig)) &&
           patch_iat(read_slot, reinterpret_cast<void *>(read_hook<Wide>), reinterpret_cast<void **>(&L::read_orig));
}

static bool apply(const Module &game) {
    auto read_slot = find_iat_slot(game, "ADVAPI32.dll", "ReadEventLogA");
    auto close_slot = find_iat_slot(game, "ADVAPI32.dll", "CloseEventLog");
    if (read_slot && close_slot) return serve<false>(read_slot, close_slot);
    Module actlog = load_module(L"win10actlog.dll");
    if (actlog.base) {
        read_slot = find_iat_slot(actlog, "ADVAPI32.dll", "ReadEventLogW");
        close_slot = find_iat_slot(actlog, "ADVAPI32.dll", "CloseEventLog");
        if (read_slot && close_slot) return serve<true>(read_slot, close_slot);
    }
    return hook("event log", nullptr, nullptr, nullptr);
}

Fix fix_eventlog() { return {"read the Windows event log in bulk, ahead of time", apply}; }
