#include "instance_lock.h"

#include <cwchar>
#include <vector>

#include "splash_layout.h"

InstanceLock::~InstanceLock() { release(); }

bool InstanceLock::acquire(const std::wstring &name) {
    release();
    handle_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name.c_str());
    if (!handle_) return false;
    exists_ = GetLastError() == ERROR_ALREADY_EXISTS;
    view_ = static_cast<Shared *>(MapViewOfFile(handle_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!view_) {
        release();
        return false;
    }
    return true;
}

void InstanceLock::publish_pid(DWORD pid) {
    if (view_) InterlockedExchange(&view_->pid, static_cast<LONG>(pid));
}

DWORD InstanceLock::existing_pid(DWORD wait_ms) const {
    if (!view_) return 0;
    ULONGLONG deadline = GetTickCount64() + wait_ms;
    for (;;) {
        LONG pid = InterlockedCompareExchange(&view_->pid, 0, 0);
        if (pid != 0) return static_cast<DWORD>(pid);
        if (GetTickCount64() >= deadline) return 0;
        Sleep(20);
    }
}

void InstanceLock::release() {
    if (view_) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
    }
    if (handle_) {
        CloseHandle(handle_);
        handle_ = nullptr;
    }
    exists_ = false;
}

bool yield_to_running(InstanceLock &lock, const std::wstring &name, DWORD self, DWORD &other) {
    other = 0;
    if (!lock.acquire(name)) return false;
    DWORD pid = lock.already_running() ? lock.existing_pid(2000) : 0;
    HANDLE process = pid && pid != self ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
    bool alive = process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    if (process) CloseHandle(process);
    if (!alive) {
        lock.publish_pid(self);
        return false;
    }
    other = pid;
    return true;
}

struct WindowSearch {
    DWORD pid = 0;
    HWND dialog = nullptr;
    std::vector<HWND> hwnds;
    std::vector<RECT> rects;
    HWND fallback = nullptr;
    long long fallback_area = -1;
    HWND splash = nullptr;
};

bool window_normal_or_current_rect(HWND hwnd, RECT &r) {
    if (IsIconic(hwnd)) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (GetWindowPlacement(hwnd, &wp)) {
            r = wp.rcNormalPosition;
            return true;
        }
    }
    return GetWindowRect(hwnd, &r) != 0;
}

static BOOL CALLBACK find_process_window(HWND hwnd, LPARAM param) {
    auto &search = *reinterpret_cast<WindowSearch *>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != search.pid || !IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[64];
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"ConsoleWindowClass") == 0) return TRUE;
    if (wcscmp(cls, L"spicefast-loading") == 0) {
        if (!search.splash) search.splash = hwnd;
        return TRUE;
    }
    if (wcscmp(cls, L"#32770") == 0) {
        if (!search.dialog) search.dialog = hwnd;
        return TRUE;
    }
    RECT r{};
    if (!window_normal_or_current_rect(hwnd, r)) return TRUE;
    search.hwnds.push_back(hwnd);
    search.rects.push_back(r);
    long long area = static_cast<long long>(r.right - r.left) * (r.bottom - r.top);
    if (area > search.fallback_area) {
        search.fallback_area = area;
        search.fallback = hwnd;
    }
    return TRUE;
}

bool focus_process_window(DWORD pid) {
    if (pid == 0) return false;
    WindowSearch search;
    search.pid = pid;
    EnumWindows(find_process_window, reinterpret_cast<LPARAM>(&search));
    HWND target = search.dialog;
    if (!target) {
        GameWindows game = classify_game_windows(search.rects);
        if (game.main_index >= 0) target = search.hwnds[game.main_index];
        else target = search.fallback;
    }
    if (target) {
        AllowSetForegroundWindow(pid);
        if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
        SetForegroundWindow(target);
        BringWindowToTop(target);
        return true;
    }
    if (search.splash) {
        SetWindowPos(search.splash, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        return true;
    }
    return false;
}
