#include <windows.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include "../src/fixes.h"
#include "../src/game_id.h"

Fix fix_gdboot();
size_t fontprep_discovered(const Module &game, const std::wstring &game_dir);

static std::wstring parent_of(const char *dir) {
    std::string d(dir);
    size_t cut = d.find_last_of("\\/");
    d = cut == std::string::npos ? d : d.substr(0, cut);
    return std::wstring(d.begin(), d.end());
}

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
    check(fontprep_discovered(load_module(L"bm2dx.dll"), parent_of(dir)) == 15, "on a first boot IIDX gets the same 15 fonts ready that the game registers");
    {
        uint8_t off = 0;
        int32_t mode = -1;
        const void *getter = monitor_mode_switch(off, mode);
        check(getter && rva(static_cast<const uint8_t *>(getter), L"bm2dx.dll") == 0x8556e0 && off == 8 && mode == 3, "the game's 120 Hz mode switch found, so 60 Hz mode is told apart");
    }
    if (failures == 0) std::printf("locate iidx: all tests passed\n");
    return failures == 0 ? 0 : 1;
}

static const std::map<std::string, std::set<uintptr_t>> gd_want = {
    {"title step", {0x230da0}},
    {"title wipe", {0x230b70}},
    {"boot step updates", {0x225a10, 0x226190, 0x2279f0, 0x228b90, 0x229230, 0x2299d0, 0x22a630, 0x22b1d0, 0x22b7a0, 0x22c7e0, 0x22cc20, 0x22de30, 0x22e870}},
    {"boot skips", {0x22de30, 0x22e870}},
    {"test menu watch", {0x22cc20}},
    {"backup RAM notice watch", {0x225790}},
    {"boot path exits", {0x231520, 0x2316d0, 0x2320a0, 0x232d10, 0x2330e0, 0x243340, 0x243850, 0x243c70, 0x24af90, 0x24dd50, 0x24fb60, 0x2513c0, 0x253300, 0x2589c0, 0x259800, 0x25a670, 0x25ac40, 0x25af30, 0x25eb30, 0x261220, 0x261ee0, 0x2623f0, 0x1e4370, 0x1e4b00, 0x1e5240}},
    {"boot frame cap", {0x420360}},
    {"boot frame delay", {0x1489c3, 0x1c9413}},
    {"boot frame clock", {0x1a39f1}},
    {"boot yield", {0x1489d2, 0x1c9422}},
    {"boot error", {0x1a5b40}},
    {"error screen", {0x1a61c0}},
    {"drive health read ahead", {0x14bc46, 0x14bccf, 0x14bcd8}},
    {"sound bank reads", {0x413fca, 0x414087, 0x41417a}},
    {"warning wait", {0x22cf50}},
    {"jacket warm-up", {0x1bc2f0}},
    {"jacket worker done flag", {0x22bbdc}},
    {"missing file retries", {0x14d901, 0x14d9c4}},
    {"coin settings pause", {0x196ac3}},
    {"glyph image uploads", {0xa7b2d, 0xa7d3b, 0xa7d6c}},
    {"prebaked glyph images", {0xa70d3, 0xa7216, 0xa7a1d}},
    {"glyph image memory ahead", {0xa6e8c}},
    {"glyph atlas packer", {0xa7dd0}},
    {"texture decoder", {0x183520}},
    {"afp archives read ahead", {0xd63f2, 0xd641f, 0xd643c, 0xd6458, 0xd646c}},
    {"io board reset", {0x1707f0}},
    {"iat win10actlog.dll", {0x3000, 0x3008}},
    {"asio driver lookup", {0x15e3ec, 0x15e441, 0x15e739, 0x15e794}},
    {"card reader", {0xf740}},
    {"card reader sync", {0xb3d0, 0x11260}},
    {"iat libaio.dll", {0x18278, 0x18280}},
    {"iat gdxg.dll", {0x5840b8, 0x5840c0, 0x5840e0, 0x584100, 0x584148, 0x584168, 0x584178, 0x5841a0, 0x5843c0, 0x584418, 0x584420, 0x584450, 0x584520, 0x584880, 0x584888, 0x584940, 0x584948}},
    {"iat avs2-core.dll", {0xaa210, 0xaa218, 0xaa220, 0xaa338}},
    {"lz create", {0x64750}},
    {"lz operate", {0x648c0}},
    {"lz finish", {0x64900}},
    {"lz destroy", {0x64940}},
    {"avs memcpy", {0x800a0}},
};

struct Claim {
    uintptr_t at;
    size_t len;
    const char *what;
};

static const Claim handsync_claims[] = {
    {0x271cd0, 16, "Hand Sync's neck check"},
    {0x4414a0, 16, "Hand Sync's pick check"},
    {0x2744e0, 16, "Hand Sync's judgment"},
    {0x275190, 24, "Hand Sync's play loop"},
    {0x2ea860, 24, "Hand Sync's options load"},
    {0x2efc60, 16, "Hand Sync's second options load"},
    {0x2ea030, 24, "Hand Sync's options start"},
    {0x2eab00, 16, "Hand Sync's options save"},
    {0x2ef1b0, 16, "Hand Sync's slider"},
    {0x1a39fe, 22, "the 120 Hz mod's frame limiter"},
    {0x57c3c, 8, "the 120 Hz mod's refresh rate"},
    {0x286ec0, 16, "the 120 Hz mod's song clock"},
    {0x2d46e0, 14, "the 120 Hz mod's countdown"},
    {0x2b5760, 17, "the 120 Hz mod's song screen"},
};

static void hz120_first() {
    uint8_t block[22] = {0x48, 0x89, 0xC1, 0x48, 0xB8, 1, 2, 3, 4, 5, 6, 7, 8, 0xFF, 0xD0, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    auto at = reinterpret_cast<uint8_t *>(GetModuleHandleW(L"gdxg.dll")) + 0x1a39fe;
    DWORD old;
    check(VirtualProtect(at, sizeof(block), PAGE_EXECUTE_READWRITE, &old) != 0, "the frame limiter can be replaced");
    std::memcpy(at, block, sizeof(block));
}

static int gd_main(const char *dir, bool modded) {
    if (!map_all(dir, {"avs2-core.dll", "avs2-ea3.dll", "libaio.dll", "libaio-iob.dll", "win10actlog.dll", "gdxg.dll"})) return 2;
    if (modded) hz120_first();
    g_dry_run = true;
    install();
    check(current_game() == GameKind::Gitadora, "the Gitadora game DLL is detected");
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
        std::snprintf(msg, sizeof(msg), "%s is a Gitadora fix", g.first.c_str());
        check(gd_want.count(g.first) == 1, msg);
    }
    for (auto &p : g_planned) {
        uintptr_t r = 0;
        if (module_of(p.second, r) != "gdxg.dll") continue;
        for (auto &c : handsync_claims) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "%s at %llx leaves %s alone", p.first.c_str(), (unsigned long long)r, c.what);
            check(r + 14 <= c.at || r >= c.at + c.len || (p.first == "boot frame clock" && r + 6 <= c.at), msg);
        }
    }
    for (auto &w : gd_want) {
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
        auto list = fixes_for(GameKind::Gitadora);
        check(!list.empty() && std::strcmp(list.back().name, fix_gdboot().name) == 0, "a boot fix that gives up still stops every boot-time fix it finishes");
    }
    check(fontprep_discovered(load_module(L"gdxg.dll"), parent_of(dir)) == 13, "on a first boot Gitadora gets all 13 font files ready that the game registers");
    if (failures == 0) std::printf("locate gitadora%s: all tests passed\n", modded ? " with the 120 Hz mod loaded first" : "");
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
    std::snprintf(probe, sizeof(probe), "%s\\gdxg.dll", argv[1]);
    if (GetFileAttributesA(probe) != INVALID_FILE_ATTRIBUTES) return gd_main(argv[1], argc > 2 && std::strcmp(argv[2], "hz120") == 0);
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

    const std::map<std::string, std::set<uintptr_t>> older = {
        {"shared server data", {0x235460}},
        {"score download", {0x235490}},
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
        {"warning screen", {0x5A2644}},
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
        {"internet clock wait", {0x33D30}},
    };
    const std::map<std::string, std::set<uintptr_t>> current = {
        {"akaname font preload", {0x333769}},
        {"appeal card font preload", {0x1E931B, 0x5F8E88}},
        {"camera", {0x6823A0}},
        {"card reader", {0x9010}},
        {"card reader sync", {0x93F0, 0x133D0}},
        {"backup prompt", {0x62D4FD}},
        {"wave sv7 update", {0x5701A0}},
        {"wave clear skip", {0x5701D9}},
        {"wave read timing", {0x69EFE0}},
        {"wave table timing", {0x5689B0}},
        {"online update", {0x5438E0}},
        {"warning screen", {0x5CD284}},
        {"boot end", {0x5CE190}},
        {"loader idle wait", {0x6863D0}},
        {"load poll wait", {0x68B635}},
        {"display settle", {0x423111}},
        {"sound decode", {0x6D5F10}},
        {"sound bank", {0x676380}},
        {"sound file", {0x6754F0}},
        {"lz create", {0x31200}},
        {"lz operate", {0x313A0}},
        {"lz finish", {0x31450}},
        {"lz destroy", {0x31500}},
        {"avs memcpy", {0x25960}},
        {"wave atexit", {0x7F0220}},
        {"background wave data", {0x56D3E0}},
        {"outline glyphs", {0x63A900}},
        {"boot error screen", {0x507640}},
        {"boot scene frame waits", {0x507493, 0x5075FB}},
        {"watchdog start sleep", {0x420FCB}},
        {"ifs load order", {0x687420}},
        {"sdvx boot frame cap", {0x5DFBE0}},
        {"internet clock wait", {0x33D30}},
        {"shared server data", {0x25C260}},
        {"score download", {0x25C290}},
    };
    auto image = reinterpret_cast<const uint8_t *>(load_module(L"soundvoltex.dll").base);
    auto header = reinterpret_cast<const IMAGE_NT_HEADERS *>(image + reinterpret_cast<const IMAGE_DOS_HEADER *>(image)->e_lfanew);
    bool is_current = header->FileHeader.TimeDateStamp == 0x6B2265BA;
    const auto &want = is_current ? current : older;
    for (auto &w : want) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "%s lands on the expected instruction(s)", w.first.c_str());
        check(got[w.first] == w.second, msg);
    }
    check(got["iat libaio.dll"] == std::set<uintptr_t>({0x14190, 0x14198}), "libaio import slots found");
    check(got["iat avs2-core.dll"] == std::set<uintptr_t>({0xaf2b0, 0xaf2c0, 0xaf2e8}), "avs2-core import slots found");
    check(got["iat soundvoltex.dll"] == (is_current ? std::set<uintptr_t>({0x8CB000, 0x8CB010, 0x8CB018, 0x8CB038, 0x8CB048, 0x8CB100, 0x8CB118, 0x8CB388, 0x8CB5D0, 0x8CB5D8, 0x8CB5E8, 0x8CB720, 0x8CB738, 0x8CB740, 0x8CB748, 0x8CB750, 0x8CB758, 0x8CB760, 0x8CB768, 0x8CB868, 0x8CC0C8}) : std::set<uintptr_t>({0x89d008, 0x89d010, 0x89d030, 0x89d038, 0x89d058, 0x89d0a0, 0x89d120, 0x89d3d0, 0x89d5e0, 0x89d5e8, 0x89d5f8, 0x89d728, 0x89d738, 0x89d740, 0x89d748, 0x89d750, 0x89d758, 0x89d760, 0x89d768, 0x89d878, 0x89e188})), "all soundvoltex import slots found");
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
