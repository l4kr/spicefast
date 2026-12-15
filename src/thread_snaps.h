#pragma once

#include <windows.h>
#include <tlhelp32.h>

class ThreadSnaps {
public:
    static constexpr size_t slots = 8;
    static constexpr size_t capacity = 4096;

    using NextThreadFn = LONG(NTAPI *)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);

    bool ready() {
        return next_thread() != nullptr;
    }

    bool open(HANDLE h) { return open(h, next_thread()); }

    bool open(HANDLE h, NextThreadFn next) {
        if (!h || !next) return false;
        forget(h);
        Snap *s = claim(GetCurrentThreadId());
        if (!s) return false;
        InterlockedExchangePointer(&s->handle, nullptr);
        s->next = 0;
        bool fits = collect(next, *s);
        if (fits) InterlockedExchangePointer(&s->handle, h);
        else InterlockedExchange(&s->owner, 0);
        return fits;
    }

    void forget(HANDLE h) {
        if (!h) return;
        for (auto &s : snaps_) {
            LONG was = s.owner;
            if (InterlockedCompareExchangePointer(&s.handle, nullptr, h) == h) InterlockedCompareExchange(&s.owner, 0, was);
        }
    }

    BOOL step(HANDLE h, LPTHREADENTRY32 te, bool restart, bool &ours) {
        Snap *s = find(h);
        ours = s != nullptr;
        if (!ours) return FALSE;
        if (restart) s->next = 0;
        if (!te || te->dwSize < sizeof(THREADENTRY32)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        size_t i = s->next;
        if (i >= s->count) {
            InterlockedExchange(&s->owner, 0);
            SetLastError(ERROR_NO_MORE_FILES);
            return FALSE;
        }
        DWORD id = s->threads[i];
        if (s->handle != h) {
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        s->next = i + 1;
        te->cntUsage = 0;
        te->th32ThreadID = id;
        te->th32OwnerProcessID = GetCurrentProcessId();
        te->tpBasePri = THREAD_PRIORITY_NORMAL + 8;
        te->tpDeltaPri = 0;
        te->dwFlags = 0;
        return TRUE;
    }

private:
    struct Snap {
        void *volatile handle = nullptr;
        volatile LONG owner = 0;
        volatile size_t count = 0;
        volatile size_t next = 0;
        DWORD threads[capacity];
    };

    static NextThreadFn next_thread() {
        static NextThreadFn fn = reinterpret_cast<NextThreadFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread"));
        return fn;
    }

    static bool alive(DWORD tid) {
        HANDLE t = OpenThread(SYNCHRONIZE, FALSE, tid);
        if (!t) return GetLastError() != ERROR_INVALID_PARAMETER;
        bool running = WaitForSingleObject(t, 0) == WAIT_TIMEOUT;
        CloseHandle(t);
        return running;
    }

    Snap *claim(DWORD me) {
        LONG self = LONG(me);
        for (auto &s : snaps_)
            if (InterlockedCompareExchange(&s.owner, self, 0) == 0) return &s;
        for (auto &s : snaps_) {
            LONG was = s.owner;
            if (was && was != self && !alive(DWORD(was)) && InterlockedCompareExchange(&s.owner, self, was) == was) return &s;
        }
        return nullptr;
    }

    static bool collect(NextThreadFn next, Snap &s) {
        size_t count = 0;
        bool fits = true;
        HANDLE cur = nullptr, nxt = nullptr;
        LONG status;
        while ((status = next(GetCurrentProcess(), cur, THREAD_QUERY_LIMITED_INFORMATION, 0, 0, &nxt)) >= 0) {
            if (cur) CloseHandle(cur);
            cur = nxt;
            if (count < capacity) s.threads[count++] = GetThreadId(cur);
            else fits = false;
        }
        if (cur) CloseHandle(cur);
        s.count = count;
        return fits && status == LONG(0x8000001A);
    }

    Snap *find(HANDLE h) {
        if (!h) return nullptr;
        Snap *mine = nullptr, *any = nullptr;
        LONG self = LONG(GetCurrentThreadId());
        for (auto &s : snaps_)
            if (s.handle == h) {
                if (s.owner == self) mine = &s;
                else if (!any) any = &s;
            }
        return mine ? mine : any;
    }

    Snap snaps_[slots];
};
