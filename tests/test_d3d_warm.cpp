#include <windows.h>
#include <d3d9.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../src/splash_d3d.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

void fb_log(int, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}

double fb_uptime() { return GetTickCount64() / 1000.0; }

static BOOL CALLBACK count_ours(HWND w, LPARAM n) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId()) ++*reinterpret_cast<int *>(n);
    return TRUE;
}

static int our_windows() {
    int n = 0;
    EnumWindows(count_ours, reinterpret_cast<LPARAM>(&n));
    for (HWND w = FindWindowExW(HWND_MESSAGE, nullptr, nullptr, nullptr); w; w = FindWindowExW(HWND_MESSAGE, w, nullptr, nullptr)) count_ours(w, reinterpret_cast<LPARAM>(&n));
    return n;
}

struct DllNote {
    ULONG flags;
    const void *full_name;
    const void *base_name;
    void *base;
    ULONG size;
};
using NoteFn = VOID(CALLBACK *)(ULONG, const DllNote *, void *);
using RegisterFn = LONG(NTAPI *)(ULONG, NoteFn, void *, void **);
static volatile LONG unloads = 0;

static VOID CALLBACK on_dll(ULONG reason, const DllNote *, void *) {
    if (reason == 2) InterlockedIncrement(&unloads);
}

static volatile LONG unready_calls = 0;
static BOOL(WINAPI *volatile enum_real)(LPCSTR, DWORD, PDISPLAY_DEVICEA, DWORD) = nullptr;
static volatile LONG hook_ready = 0;

static BOOL WINAPI enum_hook(LPCSTR device, DWORD index, PDISPLAY_DEVICEA out, DWORD flags) {
    if (!hook_ready) InterlockedIncrement(&unready_calls);
    return enum_real(device, index, out, flags);
}

static void **import_slot(HMODULE module, const char *name) {
    auto base = reinterpret_cast<uint8_t *>(module);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + reinterpret_cast<IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        auto names = reinterpret_cast<IMAGE_THUNK_DATA *>(base + d->OriginalFirstThunk);
        auto slots = reinterpret_cast<IMAGE_THUNK_DATA *>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (std::strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + names->u1.AddressOfData)->Name, name) == 0) return reinterpret_cast<void **>(&slots->u1.Function);
        }
    }
    return nullptr;
}

static int hooks_after_warm_up() {
    HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
    void **slot = import_slot(d3d9, "EnumDisplayDevicesA");
    if (!slot) {
        std::printf("SKIP: Direct3D 9 does not import EnumDisplayDevicesA\n");
        return 0;
    }
    enum_real = reinterpret_cast<BOOL(WINAPI *)(LPCSTR, DWORD, PDISPLAY_DEVICEA, DWORD)>(*slot);
    splash_d3d_warm_driver();
    check(splash_d3d_finish_warm_up(30000), "the warm-up finishes before spice gets the game back");
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    *slot = reinterpret_cast<void *>(enum_hook);
    Sleep(1500);
    check(unready_calls == 0, "the warm-up never calls a hook spice is still installing");
    hook_ready = 1;
    std::printf("calls into the unfinished hook: %ld\n", unready_calls);
    splash_d3d_close();
    for (int i = 0; i < 100 && splash_d3d_warm_holding(); i++) Sleep(10);
    if (failures == 0) std::printf("d3d warm-up before hooks ok\n");
    return failures == 0 ? 0 : 1;
}

static int late_warm_up() {
    LoadLibraryW(L"d3d9.dll");
    check(splash_d3d_finish_warm_up(30000), "a boot that never warmed up has nothing to wait for");
    splash_d3d_warm_driver();
    bool held = false;
    for (int i = 0; i < 200 && !held; i++) {
        held = splash_d3d_warm_holding();
        Sleep(10);
    }
    check(!held, "no warm-up starts once spice is installing its hooks");
    if (failures == 0) std::printf("d3d late warm-up ok\n");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "hooks") == 0) return hooks_after_warm_up();
    if (argc > 1 && std::strcmp(argv[1], "late") == 0) return late_warm_up();
    if (argc > 1) {
        if (!GetModuleHandleW(L"d3d9.dll")) LoadLibraryW(L"d3d9.dll");
        splash_d3d_arm();
        splash_d3d_close();
        splash_d3d_warm_driver();
        bool held = false;
        for (int i = 0; i < 100 && !held; i++) {
            held = splash_d3d_warm_holding();
            Sleep(10);
        }
        check(!held, "a loading screen that already closed leaves no throwaway device behind");
        if (failures == 0) std::printf("d3d warm-up after close ok\n");
        return failures == 0 ? 0 : 1;
    }
    int before = our_windows();
    void *cookie = nullptr;
    auto reg = reinterpret_cast<RegisterFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    check(reg && reg(0, on_dll, nullptr, &cookie) == 0, "the test can watch DLLs come and go");
    LoadLibraryW(L"d3d9.dll");
    splash_d3d_warm_driver();
    for (int i = 0; i < 300 && !splash_d3d_warm_holding(); i++) Sleep(10);
    if (!splash_d3d_warm_holding()) {
        std::printf("SKIP: no Direct3D 9Ex device\n");
        return 0;
    }
    check(unloads == 0, "no DLL is unloaded while the warm-up loads the driver, so spice's module walks never meet one going away");
    check(our_windows() == before, "the driver warm-up opens no window that spice would count as the game's");
    splash_d3d_close();
    for (int i = 0; i < 100 && splash_d3d_warm_holding(); i++) Sleep(10);
    check(!splash_d3d_warm_holding(), "the warm-up gives its device back when the loading screen closes, even if the game never made its own display");
    if (failures == 0) std::printf("d3d warm-up ok\n");
    return failures == 0 ? 0 : 1;
}
