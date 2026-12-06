#pragma once

#include <windows.h>

#include <string>

class InstanceLock {
public:
    InstanceLock() = default;
    ~InstanceLock();
    InstanceLock(const InstanceLock &) = delete;
    InstanceLock &operator=(const InstanceLock &) = delete;

    bool acquire(const std::wstring &name);
    bool already_running() const { return exists_; }
    void publish_pid(DWORD pid);
    void mark_failed();
    bool share_with(HANDLE process) const;
    DWORD existing_pid(DWORD wait_ms = 2000) const;
    void release();

private:
    struct Shared {
        volatile LONG pid;
        volatile LONG failed;
    };

    HANDLE handle_ = nullptr;
    Shared *view_ = nullptr;
    bool exists_ = false;
};

bool window_normal_or_current_rect(HWND hwnd, RECT &r);
bool focus_process_window(DWORD pid);
