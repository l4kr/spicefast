#pragma once
#include <windows.h>
#include <cstdint>
#include <vector>

using ReadEventLogFn = BOOL(WINAPI *)(HANDLE, DWORD, DWORD, LPVOID, DWORD, DWORD *, DWORD *);
using EventLogSnapshotFn = const std::vector<uint8_t> *(*)(HANDLE, DWORD);

class EventLogCache {
public:
    BOOL read(ReadEventLogFn real, HANDLE h, DWORD flags, DWORD offset, void *buf, DWORD size, DWORD *got, DWORD *need);
    void forget(HANDLE h);
    void set_snapshot(EventLogSnapshotFn fn) { snapshot = fn; }

private:
    bool refill(ReadEventLogFn real, DWORD *need);
    HANDLE handle = nullptr;
    DWORD flags = 0;
    std::vector<uint8_t> data;
    const uint8_t *view = nullptr;
    size_t pos = 0;
    size_t len = 0;
    bool from_snapshot = false;
    EventLogSnapshotFn snapshot = nullptr;
};

bool spice_handles_event_log(const void *read_target);
