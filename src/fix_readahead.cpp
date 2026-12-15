#include <windows.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "boot_files.h"
#include "fixes.h"
#include "read_ahead.h"
#include "spicesdk.h"

double fb_uptime();

namespace {

using CreateWFn = HANDLE(WINAPI *)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateAFn = HANDLE(WINAPI *)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using ReadFn = BOOL(WINAPI *)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using CloseFn = BOOL(WINAPI *)(HANDLE);

CreateWFn create_w[2];
CreateAFn create_a[2];
ReadFn read_orig[2];
CloseFn close_orig[2];

std::atomic<ReadLog *> log_of_reads{nullptr};
std::vector<ReadAheadEntry> queued;
std::wstring root_dir;
std::atomic<bool> early_started{false};
volatile LONG busy_reading = 0;
volatile LONG stop_reading = 0;
std::atomic<uint64_t> read_ahead_bytes{0};
std::atomic<size_t> read_ahead_files{0};
double read_ahead_start = 0;
double read_ahead_done = 0;

constexpr uint64_t floor_bytes = 256ull << 10;
constexpr uint64_t budget = 1536ull << 20;
constexpr DWORD chunk = 1 << 20;

std::wstring list_file() { return cache_dir() + L"read-ahead.txt"; }

std::wstring game_root() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring dir(exe, n);
    size_t cut = dir.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : dir.substr(0, cut);
}

bool busy() { return busy_reading != 0; }

void note_open(HANDLE h, const wchar_t *name) {
    auto *log = log_of_reads.load(std::memory_order_acquire);
    if (stop_reading || !log || h == INVALID_HANDLE_VALUE || !name) return;
    DWORD e = GetLastError();
    wchar_t full[MAX_PATH];
    DWORD n = GetFullPathNameW(name, MAX_PATH, full, nullptr);
    if (n && n < MAX_PATH) log->on_open(h, full);
    else log->on_close(h);
    SetLastError(e);
}

template <int I>
HANDLE WINAPI open_w(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = create_w[I](name, access, share, sa, disp, flags, tmpl);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION && busy())
        h = open_retrying([&] { return create_w[I](name, access, share, sa, disp, flags, tmpl); }, busy, 2000);
    if (h != INVALID_HANDLE_VALUE) {
        if (disp == OPEN_EXISTING && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE))) note_open(h, name);
        else if (auto *log = log_of_reads.load(std::memory_order_acquire); log && !stop_reading) log->on_close(h);
    }
    return h;
}

template <int I>
HANDLE WINAPI open_a(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = create_a[I](name, access, share, sa, disp, flags, tmpl);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION && busy())
        h = open_retrying([&] { return create_a[I](name, access, share, sa, disp, flags, tmpl); }, busy, 2000);
    if (h != INVALID_HANDLE_VALUE) {
        if (name && disp == OPEN_EXISTING && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE))) {
            DWORD e = GetLastError();
            wchar_t wide[MAX_PATH];
            if (MultiByteToWideChar(CP_ACP, 0, name, -1, wide, MAX_PATH)) note_open(h, wide);
            SetLastError(e);
        } else if (auto *log = log_of_reads.load(std::memory_order_acquire); log && !stop_reading) {
            log->on_close(h);
        }
    }
    return h;
}

template <int I>
BOOL WINAPI read_hook(HANDLE h, LPVOID buf, DWORD len, LPDWORD got, LPOVERLAPPED ov) {
    BOOL ok = read_orig[I](h, buf, len, got, ov);
    auto *log = log_of_reads.load(std::memory_order_acquire);
    if (ok && log && !stop_reading && got && *got) log->on_read(h, *got);
    return ok;
}

template <int I>
BOOL WINAPI close_hook(HANDLE h) {
    auto *log = log_of_reads.load(std::memory_order_acquire);
    if (log && !stop_reading) log->on_close(h);
    return close_orig[I](h);
}

std::string read_all(const std::wstring &path) {
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (16ll << 20)) {
        out.resize(size_t(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), DWORD(out.size()), &got, nullptr)) got = 0;
        out.resize(got);
    }
    CloseHandle(f);
    return out;
}

DWORD WINAPI reader_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    read_ahead_start = fb_uptime();
    std::atomic<size_t> next{0};
    auto work = [&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        std::vector<uint8_t> buf(chunk);
        for (size_t i; !stop_reading && (i = next.fetch_add(1)) < queued.size();) {
            std::wstring full = root_dir + L"\\" + queued[i].rel_path;
            HANDLE f = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (f == INVALID_HANDLE_VALUE) continue;
            uint64_t left = queued[i].bytes;
            uint64_t done = 0;
            while (!stop_reading && left > 0) {
                DWORD want = left > chunk ? chunk : DWORD(left);
                DWORD got = 0;
                if (!ReadFile(f, buf.data(), want, &got, nullptr) || !got) break;
                done += got;
                left = got < left ? left - got : 0;
            }
            CloseHandle(f);
            if (done) {
                read_ahead_bytes += done;
                read_ahead_files++;
            }
        }
    };
    unsigned workers = 2;
    if (workers > queued.size()) workers = unsigned(queued.size());
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < workers; t++) {
        try {
            pool.emplace_back(work);
        } catch (...) {
            break;
        }
    }
    work();
    for (auto &t : pool)
        if (t.joinable()) t.join();
    read_ahead_done = fb_uptime();
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "read ahead: %llu MB of %zu files, %.2fs to %.2fs", (unsigned long long)(read_ahead_bytes.load() >> 20),
           read_ahead_files.load(), read_ahead_start, read_ahead_done);
    InterlockedExchange(&busy_reading, 0);
    return 0;
}

void start_reading(const std::wstring &root) {
    if (early_started.exchange(true)) return;
    if (root.empty()) return;
    auto list = parse_read_ahead(read_all(list_file()), root, floor_bytes, budget);
    if (list.empty()) return;
    root_dir = root;
    queued = std::move(list);
    InterlockedExchange(&busy_reading, 1);
    HANDLE t = CreateThread(nullptr, 0, reader_thread, nullptr, 0, nullptr);
    if (t)
        CloseHandle(t);
    else
        InterlockedExchange(&busy_reading, 0);
}

bool apply(const Module &game) {
    std::wstring root = game_root();
    if (root.empty()) return hook("read ahead", nullptr, nullptr, nullptr);
    Module avs = load_module(L"avs2-core.dll");
    void **w[2] = {find_iat_slot(game, "KERNEL32.dll", "CreateFileW"), avs.base ? find_iat_slot(avs, "KERNEL32.dll", "CreateFileW") : nullptr};
    void **a[2] = {find_iat_slot(game, "KERNEL32.dll", "CreateFileA"), avs.base ? find_iat_slot(avs, "KERNEL32.dll", "CreateFileA") : nullptr};
    void **r[2] = {find_iat_slot(game, "KERNEL32.dll", "ReadFile"), avs.base ? find_iat_slot(avs, "KERNEL32.dll", "ReadFile") : nullptr};
    void **c[2] = {find_iat_slot(game, "KERNEL32.dll", "CloseHandle"), avs.base ? find_iat_slot(avs, "KERNEL32.dll", "CloseHandle") : nullptr};
    if ((!w[0] && !a[0]) || (!w[1] && !a[1]) || !r[0] || !r[1] || !c[0] || !c[1]) return hook("read ahead", nullptr, nullptr, nullptr);
    if (!g_dry_run) {
        log_of_reads.store(new ReadLog(root, floor_bytes, budget), std::memory_order_release);
        start_reading(root);
    }
    bool ok = (!w[0] || patch_iat(w[0], reinterpret_cast<void *>(&open_w<0>), reinterpret_cast<void **>(&create_w[0]))) &&
              (!a[0] || patch_iat(a[0], reinterpret_cast<void *>(&open_a<0>), reinterpret_cast<void **>(&create_a[0]))) &&
              patch_iat(r[0], reinterpret_cast<void *>(&read_hook<0>), reinterpret_cast<void **>(&read_orig[0])) &&
              patch_iat(c[0], reinterpret_cast<void *>(&close_hook<0>), reinterpret_cast<void **>(&close_orig[0])) &&
              (!w[1] || patch_iat(w[1], reinterpret_cast<void *>(&open_w<1>), reinterpret_cast<void **>(&create_w[1]))) &&
              (!a[1] || patch_iat(a[1], reinterpret_cast<void *>(&open_a<1>), reinterpret_cast<void **>(&create_a[1]))) &&
              patch_iat(r[1], reinterpret_cast<void *>(&read_hook<1>), reinterpret_cast<void **>(&read_orig[1])) &&
              patch_iat(c[1], reinterpret_cast<void *>(&close_hook<1>), reinterpret_cast<void **>(&close_orig[1]));
    return ok;
}

}

void read_ahead_early(const std::wstring &root) { start_reading(root); }

void read_ahead_finished() {
    InterlockedExchange(&stop_reading, 1);
    auto *log = log_of_reads.load(std::memory_order_acquire);
    if (!log) return;
    log->finish();
    auto list = log->entries();
    if (list.empty() || boot_was_incomplete()) return;
    std::string text = format_read_ahead(list);
    std::wstring path = list_file(), tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    bool ok = WriteFile(f, text.data(), DWORD(text.size()), &put, nullptr) && put == text.size();
    CloseHandle(f);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "read ahead: %zu files remembered for the next boot", list.size());
    else
        DeleteFileW(tmp.c_str());
}

Fix fix_readahead() { return {"read the boot's game data ahead of the game", apply}; }
