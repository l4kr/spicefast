#include "eventlog_cache.h"

#include <cstring>

static constexpr DWORD max_read = 0x7FFFF;

void EventLogCache::forget(HANDLE h) {
    if (h != handle) return;
    handle = nullptr;
    pos = len = 0;
    from_snapshot = false;
}

bool EventLogCache::refill(ReadEventLogFn real, DWORD *need) {
    if (data.size() < max_read) data.resize(max_read);
    DWORD got = 0, needed = 0;
    if (!real(handle, flags, 0, data.data(), static_cast<DWORD>(data.size()), &got, &needed)) {
        DWORD err = GetLastError();
        if (err != ERROR_INSUFFICIENT_BUFFER || needed <= data.size()) {
            if (need) *need = needed;
            SetLastError(err);
            return false;
        }
        data.resize(needed);
        if (!real(handle, flags, 0, data.data(), needed, &got, &needed)) {
            if (need) *need = needed;
            return false;
        }
    }
    view = data.data();
    pos = 0;
    len = got;
    return true;
}

BOOL EventLogCache::read(ReadEventLogFn real, HANDLE h, DWORD flg, DWORD offset, void *buf, DWORD size, DWORD *got, DWORD *need) {
    if (!(flg & EVENTLOG_SEQUENTIAL_READ) || (flg & EVENTLOG_SEEK_READ)) {
        forget(h);
        return real(h, flg, offset, buf, size, got, need);
    }
    if (h != handle || flg != flags) {
        handle = h;
        flags = flg;
        pos = len = 0;
        from_snapshot = false;
        if (snapshot) {
            if (const std::vector<uint8_t> *s = snapshot(h, flg)) {
                view = s->data();
                len = s->size();
                from_snapshot = true;
            }
        }
    }
    if (pos >= len) {
        if (from_snapshot) {
            if (got) *got = 0;
            SetLastError(ERROR_HANDLE_EOF);
            return FALSE;
        }
        if (!refill(real, need)) {
            if (got) *got = 0;
            return FALSE;
        }
    }
    auto record_at = [&](size_t p) -> DWORD {
        if (len - p < sizeof(EVENTLOGRECORD)) return 0;
        DWORD l = reinterpret_cast<const EVENTLOGRECORD *>(view + p)->Length;
        return l >= sizeof(EVENTLOGRECORD) && l <= len - p ? l : 0;
    };
    DWORD first = record_at(pos);
    if (!first) {
        handle = nullptr;
        pos = len = 0;
        if (from_snapshot) {
            from_snapshot = false;
            if (got) *got = 0;
            SetLastError(ERROR_HANDLE_EOF);
            return FALSE;
        }
        return real(h, flg, offset, buf, size, got, need);
    }
    if (!buf) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (size < first) {
        if (got) *got = 0;
        if (need) *need = first;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    DWORD total = 0;
    for (DWORD l = first; l && l <= size - total; l = pos < len ? record_at(pos) : 0) {
        std::memcpy(static_cast<uint8_t *>(buf) + total, view + pos, l);
        total += l;
        pos += l;
    }
    if (got) *got = total;
    if (need) *need = 0;
    return TRUE;
}

bool spice_handles_event_log(const void *read_target) {
    HMODULE owner = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(read_target), &owner) &&
           owner == GetModuleHandleW(nullptr);
}

