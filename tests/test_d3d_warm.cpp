#include <windows.h>
#include <d3d9.h>

#include <cstdarg>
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

int main(int argc, char **argv) {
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
