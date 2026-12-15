#include <windows.h>
#include <tlhelp32.h>

#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "MinHook.h"
#include "fixes.h"
#include "spicesdk.h"
#include "splash_d3d.h"
#include "std_relay.h"

using NextThreadFn = LONG(NTAPI *)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
using SnapFn = HANDLE(WINAPI *)(DWORD, DWORD);
using ThreadIterFn = BOOL(WINAPI *)(HANDLE, LPTHREADENTRY32);
using LoadWFn = HMODULE(WINAPI *)(LPCWSTR);
using LoadAFn = HMODULE(WINAPI *)(LPCSTR);

static NextThreadFn next_thread;
static SnapFn snap_orig;
static ThreadIterFn first_orig, next_orig;
static LoadWFn loadw_orig;
static LoadAFn loada_orig;

struct Snapshot {
    std::vector<DWORD> threads;
    size_t next = 0;
};

static std::mutex lock;
static std::map<HANDLE, Snapshot> snapshots;

static std::vector<DWORD> own_threads() {
    std::vector<DWORD> ids;
    HANDLE cur = nullptr, nxt = nullptr;
    while (next_thread(GetCurrentProcess(), cur, THREAD_QUERY_LIMITED_INFORMATION, 0, 0, &nxt) >= 0) {
        if (cur) CloseHandle(cur);
        cur = nxt;
        ids.push_back(GetThreadId(cur));
    }
    if (cur) CloseHandle(cur);
    return ids;
}

static HANDLE WINAPI snap_hook(DWORD flags, DWORD pid) {
    if (flags == TH32CS_SNAPTHREAD) {
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (h) {
            Snapshot s;
            s.threads = own_threads();
            std::lock_guard<std::mutex> g(lock);
            snapshots[h] = std::move(s);
            return h;
        }
    }
    HANDLE h = snap_orig(flags, pid);
    if (h != INVALID_HANDLE_VALUE) {
        std::lock_guard<std::mutex> g(lock);
        snapshots.erase(h);
    }
    return h;
}

static BOOL step(HANDLE h, LPTHREADENTRY32 te, bool restart, bool &ours) {
    std::lock_guard<std::mutex> g(lock);
    auto it = snapshots.find(h);
    ours = it != snapshots.end();
    if (!ours) return FALSE;
    auto &s = it->second;
    if (restart) s.next = 0;
    if (!te || te->dwSize < sizeof(THREADENTRY32)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (s.next >= s.threads.size()) {
        SetLastError(ERROR_NO_MORE_FILES);
        return FALSE;
    }
    te->cntUsage = 0;
    te->th32ThreadID = s.threads[s.next++];
    te->th32OwnerProcessID = GetCurrentProcessId();
    te->tpBasePri = THREAD_PRIORITY_NORMAL + 8;
    te->tpDeltaPri = 0;
    te->dwFlags = 0;
    return TRUE;
}

static BOOL WINAPI first_hook(HANDLE h, LPTHREADENTRY32 te) {
    bool ours;
    BOOL r = step(h, te, true, ours);
    return ours ? r : first_orig(h, te);
}

static BOOL WINAPI next_hook(HANDLE h, LPTHREADENTRY32 te) {
    bool ours;
    BOOL r = step(h, te, false, ours);
    return ours ? r : next_orig(h, te);
}

using CreateFileWFn = HANDLE(WINAPI *)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileAFn = HANDLE(WINAPI *)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using HidStringFn = BOOLEAN(__stdcall *)(HANDLE, PVOID, ULONG);
using HidIndexedFn = BOOLEAN(__stdcall *)(HANDLE, ULONG, PVOID, ULONG);

static CreateFileWFn create_w_orig;
static CreateFileAFn create_a_orig;
static HidStringFn product_orig, maker_orig;
static HidIndexedFn indexed_orig;
static std::mutex hid_lock;
static std::map<HANDLE, std::wstring> hid_paths;
static std::map<std::wstring, std::wstring> hid_cache;
static bool hid_loaded = false;

static std::wstring hid_cache_file() {
    return cache_root() + L"hid.txt";
}

static bool is_hid_path(const std::wstring &p) {
    std::wstring up = p;
    for (auto &c : up) c = towupper(c);
    return up.rfind(L"\\\\?\\HID#", 0) == 0 || (up.find(L"#VID_") != std::wstring::npos && up.find(L"HID") != std::wstring::npos);
}

static void remember_handle(HANDLE h, const std::wstring &path) {
    if (h == INVALID_HANDLE_VALUE || !is_hid_path(path)) return;
    std::lock_guard<std::mutex> g(hid_lock);
    hid_paths[h] = path;
}

static HANDLE WINAPI create_w_hook(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = create_w_orig(name, access, share, sa, disp, flags, tmpl);
    if (name) remember_handle(h, name);
    return h;
}

static HANDLE WINAPI create_a_hook(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = create_a_orig(name, access, share, sa, disp, flags, tmpl);
    if (name && h != INVALID_HANDLE_VALUE) {
        wchar_t wide[1024];
        if (MultiByteToWideChar(CP_ACP, 0, name, -1, wide, 1024)) remember_handle(h, wide);
    }
    return h;
}

static void load_hid_cache() {
    if (hid_loaded) return;
    hid_loaded = true;
    FILE *f = _wfopen(hid_cache_file().c_str(), L"rt, ccs=UTF-8");
    if (!f) return;
    wchar_t line[2048];
    while (fgetws(line, 2048, f)) {
        std::wstring l = line;
        while (!l.empty() && (l.back() == L'\n' || l.back() == L'\r')) l.pop_back();
        auto tab = l.find(L'\t');
        if (tab != std::wstring::npos) hid_cache[l.substr(0, tab)] = l.substr(tab + 1);
    }
    fclose(f);
}

static void save_hid_entry(const std::wstring &key, const std::wstring &value) {
    splash_caching("input device names");
    FILE *f = _wfopen(hid_cache_file().c_str(), L"at, ccs=UTF-8");
    if (!f) return;
    fwprintf(f, L"%ls\t%ls\n", key.c_str(), value.c_str());
    fclose(f);
}

static BOOLEAN hid_string(HidStringFn real, const wchar_t *kind, HANDLE h, PVOID buf, ULONG len) {
    std::wstring key;
    {
        std::lock_guard<std::mutex> g(hid_lock);
        auto it = hid_paths.find(h);
        if (it != hid_paths.end()) {
            load_hid_cache();
            key = std::wstring(kind) + L" " + it->second;
            auto c = hid_cache.find(key);
            if (c != hid_cache.end()) {
                if (c->second == L"!") return FALSE;
                std::wstring v = c->second.substr(1);
                size_t room = len / sizeof(wchar_t);
                if (buf && room > v.size()) {
                    std::memcpy(buf, v.c_str(), (v.size() + 1) * sizeof(wchar_t));
                    return TRUE;
                }
            }
        }
    }
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    BOOLEAN ok = real(h, buf, len);
    QueryPerformanceCounter(&b);
    double took = double(b.QuadPart - a.QuadPart) / f.QuadPart;
    if (took > 0.5) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "input device took %.1f s to report its name: %ls", took, key.c_str());
    if (key.empty() || (!ok && took < 0.2)) return ok;
    std::wstring value = ok ? L"=" + std::wstring(static_cast<const wchar_t *>(buf), wcsnlen(static_cast<const wchar_t *>(buf), len / sizeof(wchar_t))) : L"!";
    if (value.find(L'\n') != std::wstring::npos || value.find(L'\t') != std::wstring::npos) return ok;
    std::lock_guard<std::mutex> g(hid_lock);
    if (hid_cache.emplace(key, value).second) save_hid_entry(key, value);
    return ok;
}

static BOOLEAN __stdcall product_hook(HANDLE h, PVOID buf, ULONG len) { return hid_string(product_orig, L"product", h, buf, len); }
static BOOLEAN __stdcall maker_hook(HANDLE h, PVOID buf, ULONG len) { return hid_string(maker_orig, L"maker", h, buf, len); }

static BOOLEAN __stdcall indexed_hook(HANDLE h, ULONG idx, PVOID buf, ULONG len) {
    std::wstring key;
    {
        std::lock_guard<std::mutex> g(hid_lock);
        auto it = hid_paths.find(h);
        if (it != hid_paths.end()) {
            load_hid_cache();
            key = L"idx" + std::to_wstring(idx) + L" " + it->second;
            auto c = hid_cache.find(key);
            if (c != hid_cache.end()) {
                if (c->second == L"!") return FALSE;
                std::wstring v = c->second.substr(1);
                size_t room = len / sizeof(wchar_t);
                if (buf && room > v.size()) {
                    std::memcpy(buf, v.c_str(), (v.size() + 1) * sizeof(wchar_t));
                    return TRUE;
                }
            }
        }
    }
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    BOOLEAN ok = indexed_orig(h, idx, buf, len);
    QueryPerformanceCounter(&b);
    double took = double(b.QuadPart - a.QuadPart) / f.QuadPart;
    if (key.empty() || (!ok && took < 0.2)) return ok;
    std::wstring value = ok ? L"=" + std::wstring(static_cast<const wchar_t *>(buf), wcsnlen(static_cast<const wchar_t *>(buf), len / sizeof(wchar_t))) : L"!";
    if (value.find(L'\n') != std::wstring::npos || value.find(L'\t') != std::wstring::npos) return ok;
    std::lock_guard<std::mutex> g(hid_lock);
    if (hid_cache.emplace(key, value).second) save_hid_entry(key, value);
    return ok;
}

static HMODULE self_module() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&self_module), &self);
    return self;
}

static void game_loaded(HMODULE m) {
    if (m && m == self_module() && find_game_dll().module) {
        DWORD err = GetLastError();
        install();
        SetLastError(err);
    }
}

using ProcFn = FARPROC(WINAPI *)(HMODULE, LPCSTR);
static ProcFn proc_orig;
static int init_lookups = 0, main_lookups = 0;

static FARPROC WINAPI proc_hook(HMODULE m, LPCSTR name) {
    FARPROC fn = proc_orig(m, name);
    if (fn && IS_INTRESOURCE(name) == FALSE && m && m == find_game_dll().module) {
        bool init = std::strcmp(name, "dll_entry_init") == 0 && ++init_lookups >= 2;
        bool main = std::strcmp(name, "dll_entry_main") == 0 && ++main_lookups >= 2;
        if (init || main) {
            DWORD err = GetLastError();
            install();
            SetLastError(err);
        }
    }
    return fn;
}

void relay_console() {
    if (std_relay_watch()) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "a plugin took over the console; spicefast relays it so the boot never waits on the plugin");
}

static void library_loaded(HMODULE m) {
    if (!m) return;
    DWORD err = GetLastError();
    relay_console();
    install_tsc();
    splash_d3d_arm();
    if (GetModuleHandleW(L"d3d9.dll")) splash_d3d_warm_driver();
    SetLastError(err);
    game_loaded(m);
}

static HMODULE WINAPI loadw_hook(LPCWSTR name) {
    HMODULE m = loadw_orig(name);
    library_loaded(m);
    return m;
}

static HMODULE WINAPI loada_hook(LPCSTR name) {
    HMODULE m = loada_orig(name);
    library_loaded(m);
    return m;
}

static FARPROC WINAPI late_proc_hook(HMODULE m, LPCSTR name) {
    FARPROC fn = proc_orig(m, name);
    if (fn && IS_INTRESOURCE(name) == FALSE && m && m == find_game_dll().module &&
        (std::strcmp(name, "dll_entry_init") == 0 || std::strcmp(name, "dll_entry_main") == 0)) {
        DWORD err = GetLastError();
        install();
        SetLastError(err);
    }
    return fn;
}

void install_late_hook() {
    Module exe = load_module(nullptr);
    if (auto gp = find_iat_slot(exe, "KERNEL32.dll", "GetProcAddress"))
        patch_iat(gp, reinterpret_cast<void *>(late_proc_hook), reinterpret_cast<void **>(&proc_orig));
}

void install_spice_side() {
    Module exe = load_module(nullptr);
    next_thread = reinterpret_cast<NextThreadFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread"));
    auto snap = find_iat_slot(exe, "KERNEL32.dll", "CreateToolhelp32Snapshot");
    auto first = find_iat_slot(exe, "KERNEL32.dll", "Thread32First");
    auto next = find_iat_slot(exe, "KERNEL32.dll", "Thread32Next");
    if (next_thread && snap && first && next &&
        patch_iat(first, reinterpret_cast<void *>(first_hook), reinterpret_cast<void **>(&first_orig)) &&
        patch_iat(next, reinterpret_cast<void *>(next_hook), reinterpret_cast<void **>(&next_orig)) &&
        patch_iat(snap, reinterpret_cast<void *>(snap_hook), reinterpret_cast<void **>(&snap_orig))) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "hook installs pause only spice's own threads: on");
        wchar_t path[MAX_PATH];
        if (GetModuleFileNameW(self_module(), path, MAX_PATH)) {
            Module self = load_module(path);
            void *unused;
            for (auto [fn, hk] : {std::pair{"CreateToolhelp32Snapshot", reinterpret_cast<void *>(snap_hook)},
                                  std::pair{"Thread32First", reinterpret_cast<void *>(first_hook)},
                                  std::pair{"Thread32Next", reinterpret_cast<void *>(next_hook)}}) {
                if (auto slot = find_iat_slot(self, "KERNEL32.dll", fn)) patch_iat(slot, hk, &unused);
            }
        }

    } else {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "thread list shortcut: imports not found, skipped");
    }
    auto cw = find_iat_slot(exe, "KERNEL32.dll", "CreateFileW");
    auto ca = find_iat_slot(exe, "KERNEL32.dll", "CreateFileA");
    auto hp = find_iat_slot(exe, "HID.DLL", "HidD_GetProductString");
    auto hm = find_iat_slot(exe, "HID.DLL", "HidD_GetManufacturerString");
    auto hi = find_iat_slot(exe, "HID.DLL", "HidD_GetIndexedString");
    if (cw && ca && hp && hm && patch_iat(cw, reinterpret_cast<void *>(create_w_hook), reinterpret_cast<void **>(&create_w_orig)) &&
        patch_iat(ca, reinterpret_cast<void *>(create_a_hook), reinterpret_cast<void **>(&create_a_orig)) &&
        patch_iat(hp, reinterpret_cast<void *>(product_hook), reinterpret_cast<void **>(&product_orig)) &&
        patch_iat(hm, reinterpret_cast<void *>(maker_hook), reinterpret_cast<void **>(&maker_orig))) {
        if (hi) patch_iat(hi, reinterpret_cast<void *>(indexed_hook), reinterpret_cast<void **>(&indexed_orig));
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "input device names come from the last boot instead of asking each device: on");
    }
    auto lw = find_iat_slot(exe, "KERNEL32.dll", "LoadLibraryW");
    auto la = find_iat_slot(exe, "KERNEL32.dll", "LoadLibraryA");
    if (lw) patch_iat(lw, reinterpret_cast<void *>(loadw_hook), reinterpret_cast<void **>(&loadw_orig));
    if (la) patch_iat(la, reinterpret_cast<void *>(loada_hook), reinterpret_cast<void **>(&loada_orig));
    auto gp = find_iat_slot(exe, "KERNEL32.dll", "GetProcAddress");
    if (!gp || !patch_iat(gp, reinterpret_cast<void *>(proc_hook), reinterpret_cast<void **>(&proc_orig)))
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "could not watch for the game starting; boot fixes stay off");
}
