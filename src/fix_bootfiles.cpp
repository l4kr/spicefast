#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "boot_files.h"
#include "fixes.h"
#include "spicesdk.h"

double fb_uptime();

namespace {

using CreateWFn = HANDLE(WINAPI *)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateAFn = HANDLE(WINAPI *)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

CreateWFn create_w[2];
CreateAFn create_a[2];
std::unique_ptr<BootFiles> boot;
volatile LONG warm_busy = 0;
volatile LONG recording = 0;
std::mutex warm_lock;
bool warm_started = false;
bool warm_has_paths = false;
std::vector<std::wstring> queued;

std::wstring game_root() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring dir(exe, n);
    size_t cut = dir.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : dir.substr(0, cut);
}

std::wstring list_file() { return cache_dir() + L"boot-files.txt"; }

bool reads_existing(DWORD access, DWORD disposition, DWORD flags) {
    const DWORD writes = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE;
    return disposition == OPEN_EXISTING && !(access & writes) && !(flags & FILE_FLAG_BACKUP_SEMANTICS);
}

bool collided(HANDLE h) { return h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION && warm_busy; }

bool busy() { return warm_busy != 0; }

void remember(const wchar_t *name) {
    auto list = boot.get();
    if (!list || !name || !recording) return;
    wchar_t full[MAX_PATH];
    DWORD n = GetFullPathNameW(name, MAX_PATH, full, nullptr);
    if (n && n < MAX_PATH) list->record(full);
}

template <int I>
HANDLE WINAPI open_w(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = create_w[I](name, access, share, sa, disp, flags, tmpl);
    if (collided(h)) h = open_retrying([&] { return create_w[I](name, access, share, sa, disp, flags, tmpl); }, busy, 2000);
    if (h != INVALID_HANDLE_VALUE && recording && reads_existing(access, disp, flags)) {
        DWORD e = GetLastError();
        remember(name);
        SetLastError(e);
    }
    return h;
}

template <int I>
HANDLE WINAPI open_a(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = create_a[I](name, access, share, sa, disp, flags, tmpl);
    if (collided(h)) h = open_retrying([&] { return create_a[I](name, access, share, sa, disp, flags, tmpl); }, busy, 2000);
    if (h != INVALID_HANDLE_VALUE && name && recording && reads_existing(access, disp, flags)) {
        DWORD e = GetLastError();
        wchar_t wide[MAX_PATH];
        if (MultiByteToWideChar(CP_ACP, 0, name, -1, wide, MAX_PATH)) remember(wide);
        SetLastError(e);
    }
    return h;
}

bool open_once(const std::wstring &path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

std::string read_all(const std::wstring &path) {
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20)) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr)) got = 0;
        out.resize(got);
    }
    CloseHandle(f);
    return out;
}

DWORD WINAPI warm_thread(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    auto &paths = queued;
    double t0 = fb_uptime();
    size_t warmed = warm_files(paths, 4, open_once);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot files: opened %zu of %zu ahead of the game, %.2fs to %.2fs", warmed, paths.size(), t0, fb_uptime());
    Sleep(1000);
    InterlockedExchange(&warm_busy, 0);
    return 0;
}

bool start_warming(const std::wstring &root) {
    std::lock_guard<std::mutex> g(warm_lock);
    if (warm_started) return warm_has_paths;
    auto paths = parse_boot_files(read_all(list_file()), root);
    warm_started = true;
    warm_has_paths = !paths.empty();
    if (!warm_has_paths) return false;
    InterlockedExchange(&warm_busy, 1);
    queued = std::move(paths);
    HANDLE t = CreateThread(nullptr, 0, warm_thread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else InterlockedExchange(&warm_busy, 0);
    return true;
}

bool apply(const Module &game) {
    std::wstring root = game_root();
    if (root.empty()) return hook("boot files", nullptr, nullptr, nullptr);
    Module avs = load_module(L"avs2-core.dll");
    void **w[2] = {find_iat_slot(game, "KERNEL32.dll", "CreateFileW"), avs.base ? find_iat_slot(avs, "KERNEL32.dll", "CreateFileW") : nullptr};
    void **a[2] = {find_iat_slot(game, "KERNEL32.dll", "CreateFileA"), avs.base ? find_iat_slot(avs, "KERNEL32.dll", "CreateFileA") : nullptr};
    if ((!w[0] && !a[0]) || (!w[1] && !a[1])) return hook("boot files", nullptr, nullptr, nullptr);
    if (!g_dry_run) boot = std::make_unique<BootFiles>(root);
    bool ok = (!w[0] || patch_iat(w[0], reinterpret_cast<void *>(&open_w<0>), reinterpret_cast<void **>(&create_w[0]))) &&
              (!a[0] || patch_iat(a[0], reinterpret_cast<void *>(&open_a<0>), reinterpret_cast<void **>(&create_a[0]))) &&
              (!w[1] || patch_iat(w[1], reinterpret_cast<void *>(&open_w<1>), reinterpret_cast<void **>(&create_w[1]))) &&
              (!a[1] || patch_iat(a[1], reinterpret_cast<void *>(&open_a<1>), reinterpret_cast<void **>(&create_a[1])));
    if (!ok) {
        return hook("boot files", nullptr, nullptr, nullptr);
    }
    if (g_dry_run) return true;
    InterlockedExchange(&recording, 1);
    if (!start_warming(root)) splash_caching("the list of boot files");
    return true;
}

}

void boot_files_early(const std::wstring &root) {
    if (!root.empty()) start_warming(root);
}

void boot_files_finished() {
    auto list = boot.get();
    if (!list) return;
    InterlockedExchange(&recording, 0);
    list->finish();
    std::string text = list->text();
    if (text.empty() || boot_was_incomplete()) return;
    std::wstring path = list_file(), tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    bool ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &put, nullptr) && put == text.size();
    CloseHandle(f);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "boot files: %zu game files remembered for the next boot", list->size());
    else
        DeleteFileW(tmp.c_str());
}

Fix fix_bootfiles() { return {"open the game's boot files ahead of time on several threads", apply}; }
