#pragma comment(lib, "advapi32.lib")
#include <mutex>
#include <thread>

#include "eventlog_cache.h"
#include "fixes.h"
#include "spicesdk.h"

using CloseFn = BOOL(WINAPI *)(HANDLE);

static ReadEventLogFn read_orig = nullptr;
static CloseFn close_orig = nullptr;
static EventLogCache cache;
static std::mutex lock;

static constexpr DWORD kScanFlags = EVENTLOG_SEQUENTIAL_READ | EVENTLOG_BACKWARDS_READ;
static std::vector<uint8_t> snapshot;
static DWORD snapshot_oldest = 0, snapshot_count = 0;
static bool snapshot_ok = false;
static HANDLE snapshot_ready = nullptr;

static bool log_shape(HANDLE h, DWORD &oldest, DWORD &count) {
    return GetOldestEventLogRecord(h, &oldest) && GetNumberOfEventLogRecords(h, &count);
}

static void take_snapshot() {
    HANDLE h = OpenEventLogA(nullptr, "Application");
    if (h) {
        DWORD oldest = 0, count = 0, oldest2 = 0, count2 = 0;
        std::vector<uint8_t> all, buf(0x7FFFF);
        bool ok = log_shape(h, oldest, count);
        while (ok) {
            DWORD got = 0, need = 0;
            if (ReadEventLogA(h, kScanFlags, 0, buf.data(), DWORD(buf.size()), &got, &need)) {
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
            snapshot = std::move(all);
            snapshot_oldest = oldest;
            snapshot_count = count;
            snapshot_ok = true;
        }
        CloseEventLog(h);
    }
    SetEvent(snapshot_ready);
}

static const std::vector<uint8_t> *snapshot_for(HANDLE h, DWORD flags) {
    if (flags != kScanFlags || !snapshot_ready || WaitForSingleObject(snapshot_ready, 10000) != WAIT_OBJECT_0 || !snapshot_ok) return nullptr;
    DWORD oldest = 0, count = 0;
    if (!log_shape(h, oldest, count) || oldest != snapshot_oldest || count != snapshot_count) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log changed since the early read, reading it live");
        return nullptr;
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log: %lu records served from the early read", count);
    return &snapshot;
}

static BOOL WINAPI read_hook(HANDLE h, DWORD flags, DWORD offset, LPVOID buf, DWORD size, DWORD *got, DWORD *need) {
    std::lock_guard<std::mutex> guard(lock);
    return cache.read(read_orig, h, flags, offset, buf, size, got, need);
}

static BOOL WINAPI close_hook(HANDLE h) {
    {
        std::lock_guard<std::mutex> guard(lock);
        cache.forget(h);
    }
    return close_orig(h);
}

static bool apply(const Module &game) {
    auto read_slot = find_iat_slot(game, "ADVAPI32.dll", "ReadEventLogA");
    auto close_slot = find_iat_slot(game, "ADVAPI32.dll", "CloseEventLog");
    if (!read_slot || !close_slot) return hook("event log", nullptr, nullptr, nullptr);
    if (spice_handles_event_log(*read_slot)) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "event log: spice already skips the scan");
        return true;
    }
    if (!g_dry_run) {
        snapshot_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        cache.set_snapshot(snapshot_for);
        std::thread(take_snapshot).detach();
    }
    return patch_iat(close_slot, reinterpret_cast<void *>(close_hook), reinterpret_cast<void **>(&close_orig)) &&
           patch_iat(read_slot, reinterpret_cast<void *>(read_hook), reinterpret_cast<void **>(&read_orig));
}

Fix fix_eventlog() { return {"read the Windows event log in bulk, ahead of time", apply}; }
