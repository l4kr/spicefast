#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

struct DriveApi {
    HANDLE(WINAPI *open)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
    BOOL(WINAPI *ioctl)(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
    BOOL(WINAPI *close)(HANDLE);
};

class DriveAhead {
public:
    DriveAhead(std::string path, DWORD access, DWORD share, DWORD disposition, DWORD code, std::vector<uint8_t> in, DWORD out_size)
        : path_(std::move(path)), access_(access), share_(share), disposition_(disposition), code_(code), in_(std::move(in)), out_size_(out_size),
          ready_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

    ~DriveAhead() {
        if (ready_) CloseHandle(ready_);
    }

    void read(const DriveApi &api) {
        HANDLE h = api.open(path_.c_str(), access_, share_, nullptr, disposition_, 0, nullptr);
        open_error_ = GetLastError();
        opened_ = h != INVALID_HANDLE_VALUE;
        if (opened_) {
            out_.assign(out_size_, 0);
            std::vector<uint8_t> in = in_;
            got_ = 0;
            ok_ = api.ioctl(h, code_, in.data(), DWORD(in.size()), out_.data(), out_size_, &got_, nullptr);
            error_ = GetLastError();
            close_ok_ = api.close(h);
            close_error_ = GetLastError();
        }
        have_ = true;
        SetEvent(ready_);
    }

    void abandon() { SetEvent(ready_); }

    bool waited_long() const { return waited_long_; }

    HANDLE open(const DriveApi &api, LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition, DWORD flags, HANDLE tmpl) {
        {
            std::lock_guard<std::mutex> g(lock_);
            if (ready_ && !used_ && path && path_ == path && access == access_ && share == share_ && !sa && disposition == disposition_ && !flags && !tmpl) {
                used_ = true;
                ULONGLONG start = GetTickCount64();
                bool ready = WaitForSingleObject(ready_, INFINITE) == WAIT_OBJECT_0;
                waited_long_ = GetTickCount64() - start > 100;
                if (ready && have_) {
                    if (!opened_) {
                        SetLastError(open_error_);
                        return INVALID_HANDLE_VALUE;
                    }
                    served_ = true;
                    SetLastError(open_error_);
                    return token();
                }
            }
        }
        return api.open(path, access, share, sa, disposition, flags, tmpl);
    }

    BOOL ioctl(const DriveApi &api, HANDLE h, DWORD code, LPVOID in, DWORD in_size, LPVOID out, DWORD out_size, LPDWORD got, LPOVERLAPPED ov) {
        if (h != token()) return api.ioctl(h, code, in, in_size, out, out_size, got, ov);
        std::lock_guard<std::mutex> g(lock_);
        if (!served_) {
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        if (!asked_ && code == code_ && out_size == out_size_ && !ov && got && (out || !got_) && in_size == in_.size() && (in_size == 0 || (in && std::memcmp(in, in_.data(), in_size) == 0))) {
            asked_ = true;
            if (got_ && out) std::memcpy(out, out_.data(), got_);
            *got = got_;
            SetLastError(error_);
            return ok_;
        }
        asked_ = true;
        HANDLE live = api.open(path_.c_str(), access_, share_, nullptr, disposition_, 0, nullptr);
        if (live == INVALID_HANDLE_VALUE) return FALSE;
        BOOL r = api.ioctl(live, code, in, in_size, out, out_size, got, ov);
        DWORD err = GetLastError();
        api.close(live);
        SetLastError(err);
        return r;
    }

    BOOL close(const DriveApi &api, HANDLE h) {
        if (h == token()) {
            std::lock_guard<std::mutex> g(lock_);
            if (served_) {
                served_ = false;
                SetLastError(close_error_);
                return close_ok_;
            }
        }
        return api.close(h);
    }

private:
    HANDLE token() const { return reinterpret_cast<HANDLE>(const_cast<DriveAhead *>(this)); }

    std::string path_;
    DWORD access_, share_, disposition_, code_;
    std::vector<uint8_t> in_;
    DWORD out_size_;
    HANDLE ready_;
    std::mutex lock_;
    bool have_ = false, opened_ = false, used_ = false, served_ = false, asked_ = false;
    std::atomic<bool> waited_long_{false};
    DWORD open_error_ = 0, error_ = 0, got_ = 0;
    BOOL ok_ = FALSE, close_ok_ = TRUE;
    DWORD close_error_ = 0;
    std::vector<uint8_t> out_;
};
