#include <windows.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include "../src/fixes.h"
#include "../src/game_id.h"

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

static bool map_all(const char *dir, std::initializer_list<const char *> names) {
    char path[MAX_PATH];
    for (const char *name : names) {
        std::snprintf(path, sizeof(path), "%s\\%s", dir, name);
        if (!LoadLibraryExA(path, nullptr, DONT_RESOLVE_DLL_REFERENCES)) {
            std::printf("cannot map %s (%lu)\n", path, GetLastError());
            return false;
        }
    }
    return true;
}

static const std::map<std::string, std::set<uintptr_t>> iidx_want = {
    {"scene CONFIGFILE_VERCHECK", {0x887bf0}},
    {"scene MONITOR_CHECK", {0x888330}},
    {"scene NETWORK_CONFIRM", {0x888450}},
    {"scene PACKAGE_DOWNLOAD", {0x8884b0}},
    {"scene LOGO", {0x8882b0}},
    {"scene TITLE", {0x889730}},
    {"scene CM", {0x887b30}},
    {"scene CM_MV", {0x887af0}},
    {"scene PLAY_DEMO", {0x888580}},
    {"scene TUTORIAL_DEMO", {0x889770}},
    {"scene CARD_ENTRY", {0x887b70}},
    {"boot check errors", {0x859340}},
    {"server reply cache", {0x67d00, 0x69820, 0x6aad0, 0x67c40}},
    {"monitor check window", {0x84df47, 0x84df6d, 0x84dfa4}},
    {"monitor check scene", {0x84de10}},
    {"logo screens", {0x84f2b0}},
    {"logo load", {0x84f310}},
    {"device check pauses", {0x85aa56, 0x85aae5, 0x85abce}},
    {"backup data pause", {0x85a17f}},
    {"outline passes", {0x33267a}},
    {"fast glyph atlas packer", {0x333670}},
    {"ifs load order", {0x33af10}},
    {"chart stats cache", {0x86cef6}},
    {"font uploads", {0x332ca4, 0x856ad1, 0x857ec0, 0x857ed1, 0x86ccf6}},
    {"monitor check frame rate", {0x85eb20}},
    {"monitor check frame times", {0x85ecb0}},
    {"card reader", {0x8f40}},
    {"card reader sync", {0x9320, 0x13240}},
    {"com2 break sleep", {0xa3841e, 0xa3845e}},
    {"iat libaio.dll", {0x14178, 0x14180}},
    {"iat bm2dx.dll", {0xb97008, 0xb97020, 0xb97030, 0xb97048, 0xb97050, 0xb970c0, 0xb970d8, 0xb97128, 0xb97258, 0xb97370, 0xb97398, 0xb97540, 0xb97558, 0xb975f8, 0xb97830, 0xb97838, 0xb97840, 0xb97848, 0xb97850, 0xb97858, 0xb97860, 0xb978f8}},
    {"iat avs2-core.dll", {0xaa210, 0xaa218, 0xaa220, 0xaa338}},
    {"iidx boot frame cap", {0x8923e0}},
    {"lz create", {0x64750}},
    {"lz operate", {0x648c0}},
    {"lz finish", {0x64900}},
    {"lz destroy", {0x64940}},
    {"avs memcpy", {0x800a0}},
};

static std::string module_of(const void *p, uintptr_t &rva_out) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(p), &m);
    char path[MAX_PATH] = {};
    GetModuleFileNameA(m, path, MAX_PATH);
    const char *leaf = std::strrchr(path, '\\');
    rva_out = reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m);
    return leaf ? leaf + 1 : path;
}

static int iidx_main(const char *dir) {
    if (!map_all(dir, {"avs2-core.dll", "libaio.dll", "libaio-iob.dll", "bm2dx.dll"})) return 2;
    g_dry_run = true;
    install();
    check(current_game() == GameKind::Iidx, "the IIDX game DLL is detected");
    std::map<std::string, std::set<uintptr_t>> got;
    for (auto &p : g_planned) {
        uintptr_t r = 0;
        std::string mod = module_of(p.second, r);
        std::string name = p.first == "iat" ? "iat " + mod : p.first;
        got[name].insert(r);
        std::printf("%-26s %-16s %llx\n", name.c_str(), mod.c_str(), (unsigned long long)r);
    }
    for (auto &g : got) {
        char msg[160];
        std::snprintf(msg, sizeof(msg), "%s is an IIDX fix", g.first.c_str());
        check(iidx_want.count(g.first) == 1, msg);
    }
    for (auto &w : iidx_want) {
        char msg[160];
        std::snprintf(msg, sizeof(msg), "%s lands on the expected instruction(s)", w.first.c_str());
        check(got[w.first] == w.second, msg);
    }
    {
        Module avs = load_module(L"avs2-core.dll");
        const uint8_t *resume = nullptr;
        auto site = find_inline_calibration(avs, &resume);
        check(site && rva(site, L"avs2-core.dll") == 0x56247, "inline cpu clock calibration found");
        check(resume && rva(resume, L"avs2-core.dll") == 0x56398, "the code after the calibration found");
    }
    {
        Module game = load_module(L"bm2dx.dll");
        auto slot = find_device_slot(game);
        check(slot && rva(reinterpret_cast<const uint8_t *>(slot), L"bm2dx.dll") == 0xc1eb440, "the game's graphics device found");
    }
    {
        uint8_t off = 0;
        int32_t mode = -1;
        const void *getter = monitor_mode_switch(off, mode);
        check(getter && rva(static_cast<const uint8_t *>(getter), L"bm2dx.dll") == 0x8556e0 && off == 8 && mode == 3, "the game's 120 Hz mode switch found, so 60 Hz mode is told apart");
    }
    if (failures == 0) std::printf("locate iidx: all tests passed\n");
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        std::printf("usage: test_locate <game modules folder>\n");
        return 2;
    }
    char probe[MAX_PATH];
    std::snprintf(probe, sizeof(probe), "%s\\bm2dx.dll", argv[1]);
    if (GetFileAttributesA(probe) != INVALID_FILE_ATTRIBUTES) return iidx_main(argv[1]);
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
    check(current_game() == GameKind::Vortex, "the Vortex game DLL is detected");

    std::map<std::string, std::set<uintptr_t>> got;
    for (auto &p : g_planned) {
        uintptr_t r = 0;
        std::string mod = module_of(p.second, r);
        std::string name = p.first == "iat" ? "iat " + mod : p.first;
        got[name].insert(r);
        std::printf("%-26s %-16s %llx\n", name.c_str(), mod.c_str(), (unsigned long long)r);
    }

    const std::map<std::string, std::set<uintptr_t>> want = {
        {"camera", {0x656F70}},
        {"akaname font preload", {0x30ACD9}},
        {"appeal card font preload", {0x1C8DBB, 0x5CE1E8}},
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
        {"wave sv7 update", {0x545F10}},
        {"wave clear skip", {0x545F49}},
        {"online update", {0x519510}},
        {"warning screen", {0x5A2647}},
        {"loader idle wait", {0x65AFA0}},
        {"boot end", {0x5A3550}},
        {"load poll wait", {0x660207}},
        {"load pump wait", {0x660B21, 0x660C51, 0x660D81, 0x660EB1, 0x6611BF, 0x661576}},
        {"display settle", {0x3F7D41}},
        {"sound bank", {0x64AF50}},
        {"sound decode", {0x6AA7C0}},
        {"sound file", {0x64A0C0}},
        {"outline glyphs", {0x60F4C0}},
        {"background wave data", {0x543150}},
        {"wave atexit", {0x7C4C10}},
        {"sdvx boot frame cap", {0x5B5000}},
    };
    for (auto &w : want) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "%s lands on the expected instruction(s)", w.first.c_str());
        check(got[w.first] == w.second, msg);
    }
    check(got["iat libaio.dll"] == std::set<uintptr_t>({0x14190, 0x14198}), "libaio import slots found");
    check(got["iat avs2-core.dll"] == std::set<uintptr_t>({0xaf2b0, 0xaf2c0, 0xaf2e8}), "avs2-core import slots found");
    check(got["iat soundvoltex.dll"] == std::set<uintptr_t>({0x89d008, 0x89d010, 0x89d030, 0x89d038, 0x89d058, 0x89d0a0, 0x89d120, 0x89d3d0, 0x89d5e0, 0x89d5e8, 0x89d5f8, 0x89d728, 0x89d738, 0x89d740, 0x89d748, 0x89d750, 0x89d758, 0x89d760, 0x89d768, 0x89d878, 0x89e188}), "all soundvoltex import slots found");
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
