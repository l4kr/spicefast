#include <windows.h>
#include <cwchar>
#include <mfapi.h>
#include <mfidl.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <share.h>
#include <mutex>
#include <string>
#include <algorithm>
#include <memory>
#include <atomic>
#include <vector>

#include "MinHook.h"
#include "spicesdk.h"
#include "scan.h"
#include "fixes.h"
#include "instance_lock.h"
#include "launch_args.h"
#include "game_id.h"
#include "splash_d3d.h"
#include "splash_paint.h"
#include "hang_report.h"
#include "std_relay.h"

static SPICE_SDK_V0 sdk{};
static bool sdk_ready = false;
static std::mutex log_mutex;
static std::vector<std::pair<int, std::string>> pending_logs;
static FILE *log_file = nullptr;
static bool log_file_tried = false;
static InstanceLock instance;
static DWORD main_thread = 0;

bool fb_off(const char *key) {
    static const std::string list = [] {
        char buf[512]{};
        DWORD n = GetEnvironmentVariableA("SPICEFAST_OFF", buf, sizeof(buf));
        return n && n < sizeof(buf) ? "," + std::string(buf, n) + "," : std::string();
    }();
    return !list.empty() && key && list.find("," + std::string(key) + ",") != std::string::npos;
}

double fb_uptime() {
    FILETIME created, exited, kernel, user, now;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    ULARGE_INTEGER a{created.dwLowDateTime, created.dwHighDateTime}, b{now.dwLowDateTime, now.dwHighDateTime};
    return (b.QuadPart - a.QuadPart) / 1e7;
}

void fb_log(int level, const char *fmt, ...) {
    char msg[1024], buf[1100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    snprintf(buf, sizeof(buf), "[%.3fs] %s", fb_uptime(), msg);
    std::lock_guard<std::mutex> lock(log_mutex);
    if (sdk_ready && sdk.log) {
        sdk.log(static_cast<SPICE_SDK_LOG_LEVEL>(level), "spicefast", buf);
    } else {
        if (pending_logs.size() < 256) pending_logs.emplace_back(level, buf);
        std::string line = std::string("[spicefast] ") + buf + "\n";
        OutputDebugStringA(line.c_str());
        if (!log_file_tried) {
            log_file_tried = true;
            wchar_t local[MAX_PATH];
            if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) {
                std::wstring dir = std::wstring(local) + L"\\spicefast";
                CreateDirectoryW(dir.c_str(), nullptr);
                log_file = _wfsopen((dir + L"\\log.txt").c_str(), L"w", _SH_DENYWR);
            }
        }
        if (log_file) {
            std::fputs(line.c_str() + 12, log_file);
            std::fflush(log_file);
        }
    }
}

bool module_section(HMODULE mod, const char *name, const uint8_t *&start, size_t &size) {
    auto base = reinterpret_cast<const uint8_t *>(mod);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (std::strncmp(reinterpret_cast<const char *>(sec->Name), name, 8) == 0) {
            start = base + sec->VirtualAddress;
            size = sec->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

Module load_module(const wchar_t *name) {
    Module m{};
    m.handle = GetModuleHandleW(name);
    if (!m.handle) return m;
    m.base = reinterpret_cast<const uint8_t *>(m.handle);
    module_section(m.handle, ".text", m.text, m.text_size);
    module_section(m.handle, ".rdata", m.rdata, m.rdata_size);
    return m;
}

const uint8_t *find_cstring(const Module &m, const char *s) {
    if (!m.rdata) return nullptr;
    Pattern p;
    for (const char *c = s; ; c++) {
        p.bytes.push_back(static_cast<uint8_t>(*c));
        p.mask.push_back(true);
        if (!*c) break;
    }
    for (auto hit : find_all(m.rdata, m.rdata_size, p)) {
        if (hit == m.rdata || hit[-1] == 0) return hit;
    }
    return nullptr;
}

struct RipIndex {
    const uint8_t *text = nullptr;
    size_t size = 0;
    std::vector<std::pair<const uint8_t *, const uint8_t *>> refs;
};

static const RipIndex &rip_index(const Module &m) {
    static std::mutex index_lock;
    static std::vector<std::unique_ptr<RipIndex>> indexes;
    std::lock_guard<std::mutex> g(index_lock);
    for (auto &ix : indexes)
        if (ix->text == m.text && ix->size == m.text_size) return *ix;
    auto ix = std::make_unique<RipIndex>();
    ix->text = m.text;
    ix->size = m.text_size;
    const uint8_t *p = m.text, *end = m.text_size >= 7 ? m.text + m.text_size - 5 : m.text;
    while (p < end) {
        auto hit = static_cast<const uint8_t *>(std::memchr(p + 1, 0x8D, size_t(end - p - 1)));
        if (!hit) break;
        const uint8_t *q = hit - 1;
        p = hit;
        if ((q[0] & 0xF8) != 0x48 && (q[0] & 0xF8) != 0x40) continue;
        if ((q[2] & 0xC7) != 0x05) continue;
        ix->refs.emplace_back(rel32_target(q, 3, 7), q);
    }
    std::sort(ix->refs.begin(), ix->refs.end());
    indexes.push_back(std::move(ix));
    return *indexes.back();
}

std::vector<const uint8_t *> find_rip_refs(const Module &m, const uint8_t *target) {
    if (!m.text || !target || m.text_size < 7) return {};
    auto is_ref = [&](const uint8_t *q) {
        return size_t(q - m.text) <= m.text_size - 7 && ((q[0] & 0xF8) == 0x48 || (q[0] & 0xF8) == 0x40) && q[1] == 0x8D && (q[2] & 0xC7) == 0x05 &&
               rel32_target(q, 3, 7) == target;
    };
    auto search = [&](size_t from, size_t to) {
        std::vector<const uint8_t *> refs;
        if (from != 0 || to != m.text_size) {
            for (size_t i = from; i < to; i++)
                if (is_ref(m.text + i)) refs.push_back(m.text + i);
            return refs;
        }
        const RipIndex &ix = rip_index(m);
        auto it = std::lower_bound(ix.refs.begin(), ix.refs.end(), std::make_pair(target, static_cast<const uint8_t *>(nullptr)));
        for (; it != ix.refs.end() && it->first == target; ++it) refs.push_back(it->second);
        return refs;
    };
    return find_remembered(m.text, m.text_size, 0x5249502D52454653ull ^ uint64_t(target - m.text), 7, is_ref, search);
}

bool in_text(const Module &m, const uint8_t *p, size_t len) {
    return m.text && p >= m.text && len <= m.text_size && size_t(p - m.text) <= m.text_size - len;
}

bool in_rdata(const Module &m, const uint8_t *p, size_t len) {
    return m.rdata && p >= m.rdata && len <= m.rdata_size && size_t(p - m.rdata) <= m.rdata_size - len;
}

bool function_of(const uint8_t *p, const uint8_t *&begin, size_t &len) {
    DWORD64 image = 0;
    auto rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(p), &image, nullptr);
    if (!rf) return false;
    begin = reinterpret_cast<const uint8_t *>(image + rf->BeginAddress);
    len = rf->EndAddress - rf->BeginAddress;
    return true;
}

static const RUNTIME_FUNCTION *chain_root(const RUNTIME_FUNCTION *rf, DWORD64 image) {
    for (int depth = 0; rf && depth < 32; depth++) {
        auto info = reinterpret_cast<const uint8_t *>(image + rf->UnwindData);
        if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) return rf;
        auto parent = reinterpret_cast<const RUNTIME_FUNCTION *>(info + 4 + ((info[2] + 1) & ~1) * 2);
        DWORD64 again = 0;
        rf = RtlLookupFunctionEntry(image + parent->BeginAddress, &again, nullptr);
    }
    return nullptr;
}

bool function_span(const uint8_t *p, const uint8_t *&begin, size_t &len) {
    DWORD64 image = 0;
    auto rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(p), &image, nullptr);
    auto root = rf ? chain_root(rf, image) : nullptr;
    if (!root) return false;
    auto base = reinterpret_cast<const uint8_t *>(image);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    auto table_end = reinterpret_cast<const RUNTIME_FUNCTION *>(base + dir.VirtualAddress + dir.Size);
    DWORD end = root->EndAddress;
    for (auto e = root + 1; e < table_end && chain_root(e, image) == root; e++) end = e->EndAddress;
    if (rf->EndAddress > end) return false;
    begin = base + root->BeginAddress;
    len = end - root->BeginAddress;
    return true;
}

const char *iat_slot_dll(const Module &m, void **slot) {
    auto base = m.base;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); imp->Name; imp++) {
        auto slots = reinterpret_cast<void **>(const_cast<uint8_t *>(base) + imp->FirstThunk);
        for (size_t i = 0; slots[i]; i++) {
            if (&slots[i] == slot) return reinterpret_cast<const char *>(base + imp->Name);
        }
    }
    return nullptr;
}

void **find_iat_slot(const Module &m, const char *dll, const char *func) {
    auto base = m.base;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp(reinterpret_cast<const char *>(base + imp->Name), dll) != 0) continue;
        auto names = reinterpret_cast<const IMAGE_THUNK_DATA *>(base + imp->OriginalFirstThunk);
        auto slots = reinterpret_cast<void **>(const_cast<uint8_t *>(base) + imp->FirstThunk);
        for (size_t i = 0; names[i].u1.AddressOfData; i++) {
            if (IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal)) continue;
            auto byname = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + names[i].u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char *>(byname->Name), func) == 0) return &slots[i];
        }
    }
    return nullptr;
}

bool g_dry_run = false;
std::vector<std::pair<std::string, const void *>> g_planned;

bool hook(const char *what, const void *target, void *detour, void **original) {
    if (!target) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "%s: code not found in this game version, skipped", what);
        return false;
    }
    if (g_dry_run) {
        g_planned.emplace_back(what, target);
        return true;
    }
    auto t = const_cast<void *>(target);
    if (MH_CreateHook(t, detour, original) != MH_OK || MH_QueueEnableHook(t) != MH_OK) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "%s: hook failed, skipped", what);
        return false;
    }
    return true;
}

static bool install_in_loader = false;

static std::vector<uint8_t> read_small(const std::wstring &path) {
    std::vector<uint8_t> data;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return data;
    LARGE_INTEGER size{};
    DWORD got = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart < (16 << 20)) {
        data.resize(size_t(size.QuadPart));
        if (!data.empty() && (!ReadFile(f, data.data(), DWORD(data.size()), &got, nullptr) || got != data.size())) data.clear();
    }
    CloseHandle(f);
    return data;
}

static void write_small(const std::wstring &path, const std::vector<uint8_t> &data) {
    std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    bool ok = data.empty() || (WriteFile(f, data.data(), DWORD(data.size()), &put, nullptr) && put == data.size());
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
}

void install() {
    enum class InstallState { Idle, Active, Failed };
    static std::mutex install_lock;
    static std::atomic<InstallState> state{InstallState::Idle};
    std::unique_lock<std::mutex> guard(install_lock, std::defer_lock);
    if (!g_dry_run) {
        if (state.load(std::memory_order_acquire) != InstallState::Idle) return;
        guard.lock();
        if (state.load(std::memory_order_relaxed) != InstallState::Idle) return;
    }
    if (!g_dry_run) relay_console();
    MH_STATUS mh = g_dry_run ? MH_OK : MH_Initialize();
    if (mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "MinHook init failed, nothing applied");
        return;
    }
    GameDll found = find_game_dll();
    if (!found.module) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "no game spicefast knows is loaded, only spice's own startup is sped up");
        return;
    }
    set_current_game(found.kind);
    if (!g_dry_run) release_hook_room();
    Module game = load_module(found.dll);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "game %ls (%ls)", found.dll, found.model);
    if (!g_dry_run && found.kind == GameKind::Gitadora && !fb_off("d3d")) {
        if (!install_in_loader && warm_up_safe(GetCommandLineW(), GetModuleHandleW(L"unisintr.dll") != nullptr)) splash_d3d_warm_driver();
        else fb_log(SPICE_SDK_LOG_LEVEL_INFO, "graphics driver warm-up skipped: spice still patches modules after the game loads");
    }
    int applied = 0, total = 0;
    ScanMemo scans;
    std::wstring scans_path = game_cache_dir(found.kind) + L"scans.bin";
    bool memo = !g_dry_run && !fb_off("hooks");
    if (memo) {
        scans.adopt(read_small(scans_path));
        scan_memo_use(&scans);
    }
    for (auto fix : fixes_for(found.kind)) {
        if (fix.key && fb_off(fix.key)) {
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "%s: off by SPICEFAST_OFF", fix.name);
            continue;
        }
        total++;
        if (fix.apply(game)) {
            applied++;
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "%s: on", fix.name);
        }
    }
    if (memo) {
        ScanMemoStats s = scan_memo_stats();
        scan_memo_use(nullptr);
        fb_log(SPICE_SDK_LOG_LEVEL_MISC, "code search: %zu of %zu found from the last boot", s.hits, s.hits + s.misses);
    }
    if (!g_dry_run) trace_install(game);
    bool enabled = g_dry_run || MH_ApplyQueued() == MH_OK || MH_ApplyQueued() == MH_OK;
    if (!enabled) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "hooks could not be enabled");
        if (found.kind == GameKind::Gitadora) gd_give_up_boot();
        sdvx_loader_boot_abort();
        sdvx_pace_stop();
        iidx_pace_stop();
        splash_d3d_throttle_present(false);
        splash_abort();
    }
    if (!g_dry_run) state.store(enabled ? InstallState::Active : InstallState::Failed, std::memory_order_release);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, enabled ? "%d of %d boot fixes active" : "%d of %d boot fixes prepared, but hook activation failed", applied, total);
    if (memo && enabled && scans.dirty()) {
        auto job = new std::pair<std::wstring, std::vector<uint8_t>>(scans_path, scans.blob());
        HANDLE t = CreateThread(nullptr, 0, [](void *arg) -> DWORD {
            auto j = static_cast<std::pair<std::wstring, std::vector<uint8_t>> *>(arg);
            write_small(j->first, j->second);
            delete j;
            return 0;
        }, job, 0, nullptr);
        if (t) CloseHandle(t);
        else {
            write_small(job->first, job->second);
            delete job;
        }
    }
    if (!g_dry_run) splash_art_go();
}

static std::atomic<const char *> stall_reason{nullptr};

void report_stall(const char *why) {
    const char *none = nullptr;
    stall_reason.compare_exchange_strong(none, why);
}

void report_stall_now() {
    const char *why = stall_reason.exchange(nullptr);
    if (!why) return;
    fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "%s; where each thread is waiting:", why);
    for (auto &t : capture_threads(0)) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "%s", hang_line(t, t.id == main_thread).c_str());
}

static void __cdecl on_destroy() {
    std::lock_guard<std::mutex> lock(log_mutex);
    sdk_ready = false;
}

static std::atomic<bool> late_loaded{false};

SPICE_SDK_ENTRY_POINT spice_sdk_entry_point(spice_sdk_init_func *init) {
    sdk.size = sizeof(sdk);
    if (init(0, on_destroy, &sdk) != SPICE_SDK_STATUS_SUCCESS) return 0;
    {
        std::lock_guard<std::mutex> lock(log_mutex);
        sdk_ready = sdk.log != nullptr;
        if (sdk.log) for (auto &l : pending_logs) sdk.log(static_cast<SPICE_SDK_LOG_LEVEL>(l.first), "spicefast", l.second.c_str());
        pending_logs.clear();
        SPICE_SDK_AVS_INFO avs{};
        if (sdk.log && sdk.get_avs_info && sdk.get_avs_info(&avs) == SPICE_SDK_STATUS_SUCCESS) {
            wchar_t model[8]{};
            MultiByteToWideChar(CP_ACP, 0, avs.model, -1, model, 8);
            const wchar_t *expected = game_model(current_game());
            char line[160];
            snprintf(line, sizeof(line), "[%.3fs] spice reports %s:%c:%c:%c:%s%s", fb_uptime(), avs.model, avs.dest, avs.spec, avs.rev, avs.ext,
                     *expected && _wcsicmp(model, expected) != 0 ? ", which is not the game spicefast detected" : "");
            sdk.log(SPICE_SDK_LOG_LEVEL_INFO, "spicefast", line);
        }
    }
    if (late_loaded.load(std::memory_order_acquire)) install();
    return 1;
}

struct EarlyBootstrapArgs {
    GameKind kind;
    std::wstring folder;
};

static DWORD WINAPI early_bootstrap(void *param) {
    std::unique_ptr<EarlyBootstrapArgs> args(static_cast<EarlyBootstrapArgs *>(param));
    if (!args || args->kind == GameKind::Unknown) return 0;
    if (!fb_off("tsc")) start_tsc_early();
    if (!GetModuleHandleW(L"d3d9.dll")) LoadLibraryW(L"d3d9.dll");
    splash_d3d_arm();
    if (!fb_off("d3d")) splash_d3d_warm_driver();
    if (!fb_off("glyphs")) glyph_preload_start();
    if (args->kind == GameKind::Vortex) outline_preload_start();
    if (args->kind == GameKind::Iidx) {
        if (!fb_off("monitor")) monitor_vblanks_early();
        if (!fb_off("charts")) charts_preload_start();
    }
    if (!args->folder.empty()) {
        if (!fb_off("files")) boot_files_early(args->folder);
        if (!fb_off("files")) read_ahead_early(args->folder);
        if (!fb_off("fonts")) font_prep_early(args->folder);
        if (!fb_off("lz")) lz_prefetch_early(args->folder, args->kind);
    }
    return 0;
}
static volatile LONG incomplete_boot = 0;

void boot_incomplete() { InterlockedExchange(&incomplete_boot, 1); }

bool boot_was_incomplete() { return incomplete_boot != 0; }

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        main_thread = GetCurrentThreadId();
        std_relay_remember();
        wchar_t name[64];
        swprintf(name, 64, L"Local\\spicefast-%lu", GetCurrentProcessId());
        CreateMutexW(nullptr, FALSE, name);
        if (GetLastError() == ERROR_ALREADY_EXISTS) return TRUE;
        if (is_utility_cmdline(GetCommandLineW())) return TRUE;
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        DWORD other = 0;
        if (n && n < MAX_PATH && yield_to_running(instance, instance_lock_name(exe), GetCurrentProcessId(), other)) {
            focus_process_window(other);
            TerminateProcess(GetCurrentProcess(), 0);
        }
        DWORD attached[2];
        HWND console = GetConsoleWindow();
        if (console && GetConsoleProcessList(attached, 2) == 1) ShowWindow(console, SW_HIDE);
        std::wstring folder(exe, n && n < MAX_PATH ? n : 0);
        folder = folder.substr(0, folder.find_last_of(L"\\/") == std::wstring::npos ? 0 : folder.find_last_of(L"\\/"));
        GameDll loaded = find_game_dll();
        set_current_game(loaded.module ? loaded.kind : game_in_folder(folder));
        if (!loaded.module && current_game() != GameKind::Unknown) hold_hook_room();
        if (current_game() == GameKind::Gitadora) {
            if (!fb_off("tsc")) start_tsc_early();
            if (!fb_off("files")) gd_afp_early();
            splash_set_theme(gitadora_theme());
            splash_d3d_shrink_large(true);
            splash_start();
            splash_d3d_arm();
            if (!loaded.module && !fb_off("checks")) gd_drive_early_if_known();
        } else if (current_game() != GameKind::Unknown) {
            GameKind kind = current_game();
            splash_set_theme(kind == GameKind::Iidx ? iidx_theme() : vortex_theme());
            splash_start();
            auto *args = new EarlyBootstrapArgs{kind, folder};
            if (HANDLE t = CreateThread(nullptr, 0, early_bootstrap, args, 0, nullptr))
                CloseHandle(t);
            else
                delete args;
        }
        if (loaded.module) {
            late_loaded.store(true, std::memory_order_release);
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "loaded after the game; put spicefast.dll under Inject Early DLL Hooks (-z) for the full speedup");
            install_in_loader = true;
            install_late_hook();
        } else {
            install_spice_side();
        }
    }
    return TRUE;
}

bool patch_iat(void **slot, void *fn, void **original) {
    if (g_dry_run) {
        g_planned.emplace_back("iat", slot);
        return slot != nullptr;
    }
    DWORD old;
    if (!slot || !VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) return false;
    *original = *slot;
    *slot = fn;
    VirtualProtect(slot, sizeof(void *), old, &old);
    scan_memo_touch(slot, sizeof(void *));
    return true;
}

bool is_entry(const uint8_t *fn) {
    const uint8_t *begin;
    size_t len;
    if (!function_of(fn, begin, len) || begin != fn) return false;
    DWORD64 image = 0;
    auto rf = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(fn), &image, nullptr);
    auto info = reinterpret_cast<const uint8_t *>(image + rf->UnwindData);
    return !((info[0] >> 3) & UNW_FLAG_CHAININFO);
}

uint8_t *near_alloc(const void *target, size_t size) {
    static uint8_t *block = nullptr;
    static size_t used = 0;
    static const size_t block_size = 0x1000;
    size = (size + 15) & ~size_t(15);
    auto t = reinterpret_cast<uintptr_t>(target);
    auto reachable = [&](uintptr_t p) { return p + block_size - t < 0x70000000 || t - p < 0x70000000; };
    if (!block || used + size > block_size || !reachable(reinterpret_cast<uintptr_t>(block))) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        uintptr_t gran = si.dwAllocationGranularity;
        uint8_t *found = nullptr;
        auto try_at = [&](uintptr_t a) {
            found = static_cast<uint8_t *>(VirtualAlloc(reinterpret_cast<void *>(a), block_size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
            return found != nullptr;
        };
        MEMORY_BASIC_INFORMATION mbi;
        for (uintptr_t a = t & ~(gran - 1); !found && reachable(a) && VirtualQuery(reinterpret_cast<void *>(a), &mbi, sizeof(mbi));) {
            auto base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            if (mbi.State == MEM_FREE) {
                auto start = (base + gran - 1) & ~(gran - 1);
                if (start + block_size <= base + mbi.RegionSize && reachable(start) && try_at(start)) break;
            }
            a = base + mbi.RegionSize;
        }
        for (uintptr_t a = t & ~(gran - 1); !found && a > gran && reachable(a) && VirtualQuery(reinterpret_cast<void *>(a), &mbi, sizeof(mbi));) {
            auto base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            if (mbi.State == MEM_FREE) {
                auto start = (base + mbi.RegionSize - block_size) & ~(gran - 1);
                if (start >= base && reachable(start) && try_at(start)) break;
            }
            auto alloc = mbi.State == MEM_FREE ? base : reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            if (alloc < gran) break;
            a = (alloc - 1) & ~(gran - 1);
        }
        if (!found) return nullptr;
        block = found;
        used = 0;
    }
    auto p = block + used;
    used += size;
    return p;
}

uint8_t *near_jump(const void *from, const void *to) {
    auto p = near_alloc(from, 14);
    if (!p) return nullptr;
    const uint8_t jmp[6] = {0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(p, jmp, 6);
    std::memcpy(p + 6, &to, 8);
    return p;
}

bool redirect_call(const char *what, const uint8_t *call, const void *to) {
    if (!call || call[0] != 0xE8) return patch_bytes(what, nullptr, nullptr, 0);
    if (g_dry_run) return patch_bytes(what, call, nullptr, 0);
    auto thunk = near_jump(call, to);
    if (!thunk) return patch_bytes(what, nullptr, nullptr, 0);
    int64_t delta = thunk - (call + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) return patch_bytes(what, nullptr, nullptr, 0);
    auto disp = static_cast<int32_t>(delta);
    return patch_bytes(what, call + 1, &disp, sizeof(disp));
}

bool redirect_call6(const char *what, const uint8_t *site, const void *to) {
    if (!site || site[0] != 0xFF) return patch_bytes(what, nullptr, nullptr, 0);
    if (g_dry_run) return patch_bytes(what, site, nullptr, 0);
    auto thunk = near_jump(site, to);
    if (!thunk) return patch_bytes(what, nullptr, nullptr, 0);
    uint8_t call[6] = {0xE8, 0, 0, 0, 0, 0x90};
    auto disp = static_cast<int32_t>(thunk - (site + 5));
    std::memcpy(call + 1, &disp, 4);
    return patch_bytes(what, site, call, sizeof(call));
}

bool patch_bytes(const char *what, const uint8_t *at, const void *bytes, size_t len) {
    if (!at) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "%s: code not found in this game version, skipped", what);
        return false;
    }
    if (g_dry_run) {
        g_planned.emplace_back(what, at);
        return true;
    }
    auto p = const_cast<uint8_t *>(at);
    DWORD old;
    if (!VirtualProtect(p, len, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(p, bytes, len);
    VirtualProtect(p, len, old, &old);
    scan_memo_touch(p, len);
    FlushInstructionCache(GetCurrentProcess(), p, len);
    return true;
}
