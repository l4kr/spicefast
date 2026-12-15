#include <windows.h>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "../src/fixes.h"

Fix fix_eventlog();

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        failures++;
        std::printf("FAIL: %s\n", what);
    }
}

using ActLogFn = void(__cdecl *)(void *);

static double timed(ActLogFn fn, void *out) {
    auto t = std::chrono::steady_clock::now();
    fn(out);
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "%s\\win10actlog.dll", argv[1]);
    HMODULE m = LoadLibraryA(path);
    auto fn = m ? reinterpret_cast<ActLogFn>(GetProcAddress(m, "Win10ActLog_GetLastActLog")) : nullptr;
    if (!fn) {
        std::printf("cannot load %s\n", path);
        return 2;
    }
    alignas(8) unsigned char live[8] = {}, early[8] = {}, again[8] = {};
    double t_live = timed(fn, live);
    check(fix_eventlog().apply(load_module(L"win10actlog.dll")), "the event log fix applies to GITADORA's activity log check");
    double t_early = timed(fn, early);
    double t_again = timed(fn, again);
    check(std::memcmp(early, live, sizeof(live)) == 0, "the game's activity log check gives the same answer from the early read");
    check(std::memcmp(again, live, sizeof(live)) == 0, "a repeated activity log check gives the same answer");
    std::printf("activity log check: %.1f ms live, %.1f ms from the early read, %.1f ms repeated\n", t_live, t_early, t_again);
    if (failures == 0) std::printf("actlog: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
