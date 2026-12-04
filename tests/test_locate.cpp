#include <windows.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include "../src/fixes.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

static uintptr_t rva(const void *p, const wchar_t *mod) {
    return reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(GetModuleHandleW(mod));
}

int main(int argc, char **argv) {
    if (argc < 2) {
        std::printf("usage: test_locate <folder with soundvoltex.dll, libaio.dll, libaio-iob.dll>\n");
        return 2;
    }
    char path[MAX_PATH];
    for (const char *name : {"avs2-core.dll", "libaio.dll", "libaio-iob.dll", "soundvoltex.dll"}) {
        std::snprintf(path, sizeof(path), "%s\\%s", argv[1], name);
        if (!LoadLibraryExA(path, nullptr, DONT_RESOLVE_DLL_REFERENCES)) {
            std::printf("cannot map %s (%lu)\n", path, GetLastError());
            return 2;
        }
    }
    g_dry_run = true;
    install();

    std::map<std::string, std::set<uintptr_t>> got;
    for (auto &p : g_planned) {
        const wchar_t *mod = p.first.rfind("card reader", 0) == 0 ? L"libaio-iob.dll" : p.first == "iat" ? L"libaio.dll" : L"soundvoltex.dll";
        got[p.first].insert(rva(p.second, mod));
        std::printf("%-18s %llx\n", p.first.c_str(), (unsigned long long)rva(p.second, mod));
    }

    const std::map<std::string, std::set<uintptr_t>> want = {
        {"camera", {0x656F70}},
        {"card reader", {0x9010}},
        {"card reader sync", {0x93F0, 0x133D0}},
        {"boot scene frame waits", {0x4DDAA3, 0x4DDC0B}},
        {"boot error screen", {0x4DDC50}},
        {"watchdog start sleep", {0x3F5BFB}},
        {"ifs load order", {0x65BFF0}},
        {"font init", {0x60E960}},
        {"group load", {0x661670}},
        {"main pump", {0x68D420}},
        {"backup prompt", {0x6020DD}},
        {"wave read timing", {0x673A50}},
        {"wave table timing", {0x53E720}},
        {"online update", {0x519510}},
        {"warning screen", {0x5A2647}},
        {"loader idle wait", {0x65AFA0}},
        {"boot end", {0x5A3550}},
        {"load poll wait", {0x660207}},
        {"display settle", {0x3F7D41}},
        {"sound bank", {0x64AF50}},
        {"sound decode", {0x6AA7C0}},
        {"sound file", {0x64A0C0}},
        {"outline glyphs", {0x60F4C0}},
        {"background wave data", {0x543150}},
        {"wave atexit", {0x7C4C10}},
    };
    for (auto &w : want) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "%s lands on the expected instruction(s)", w.first.c_str());
        check(got[w.first] == w.second, msg);
    }
    check(got["iat"].size() == 8, "all eight import slots found");
    {
        Module avs = load_module(L"avs2-core.dll");
        void **slot = nullptr;
        auto fn = find_tsc_calibration(avs, &slot);
        check(fn && rva(fn, L"avs2-core.dll") == 0x77640, "cpu clock calibration found");
        check(slot && rva(slot, L"avs2-core.dll") == 0xFA4A8, "rdtsc reader slot found");
        auto clear = find_heap_clear(avs);
        check(clear && rva(clear, L"avs2-core.dll") == 0x8D6A4, "avs heap clear call found");
    }
    if (failures == 0) std::printf("locate: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
