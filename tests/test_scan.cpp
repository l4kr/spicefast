#include "../src/scan.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

int main() {
    const unsigned char hay[] = {
        0x90, 0x48, 0x8B, 0x05, 0x11, 0x22, 0x33, 0x44, 0xC3,
        0x48, 0x8B, 0x05, 0xAA, 0xBB, 0xCC, 0xDD, 0xCC, 0x90,
    };

    Pattern p;
    check(parse_pattern("48 8B 05 ?? ?? ?? ?? C3", p), "parse valid pattern");
    check(p.bytes.size() == 8, "pattern length");
    check(find_all(hay, sizeof(hay), p).size() == 1, "wildcards match once");
    check(find_unique(hay, sizeof(hay), p) == hay + 1, "unique match address");

    Pattern q;
    check(parse_pattern("48 8B 05 ? ? ? ?", q), "single ? wildcard");
    check(find_all(hay, sizeof(hay), q).size() == 2, "two matches found");
    check(find_unique(hay, sizeof(hay), q) == nullptr, "ambiguous pattern rejected");

    Pattern r;
    check(parse_pattern("DE AD BE EF", r), "parse missing pattern");
    check(find_unique(hay, sizeof(hay), r) == nullptr, "missing pattern returns null");

    Pattern bad;
    check(!parse_pattern("48 8G", bad), "invalid hex rejected");
    check(!parse_pattern("", bad), "empty rejected");

    Pattern tail;
    check(parse_pattern("CC 90", tail), "pattern at end");
    check(find_unique(hay, sizeof(hay), tail) == hay + 16, "match at buffer end");

    const unsigned char call[] = {0xE8, 0x10, 0x00, 0x00, 0x00};
    check(rel32_target(call, 1, 5) == call + 5 + 0x10, "rel32 call target");
    const unsigned char lea[] = {0x48, 0x8D, 0x15, 0xFC, 0xFF, 0xFF, 0xFF};
    check(rel32_target(lea, 3, 7) == lea + 7 - 4, "negative rel32");

    {
        uint8_t text[128]{};
        uint8_t rdata[32]{};
        const uint8_t prologue[16] = {0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x90, 0x90};
        std::memcpy(text + 16, prologue, sizeof(prologue));
        check(!has_external_hook(text + 16, text, sizeof(text), rdata, sizeof(rdata)), "normal prologue is not hooked");

        text[32] = 0xE9;
        int32_t local_disp = 16;
        std::memcpy(text + 33, &local_disp, 4);
        check(!has_external_hook(text + 32, text, sizeof(text), rdata, sizeof(rdata)), "intra-text jmp is not an external hook");

        text[48] = 0xE9;
        int32_t ext_disp = 0x10000;
        std::memcpy(text + 49, &ext_disp, 4);
        check(has_external_hook(text + 48, text, sizeof(text), rdata, sizeof(rdata)), "jmp outside text is detected as external hook");

        text[64] = 0xFF;
        text[65] = 0x25;
        int32_t zero_disp = 0;
        std::memcpy(text + 66, &zero_disp, 4);
        check(has_external_hook(text + 64, text, sizeof(text), rdata, sizeof(rdata)), "inline ff 25 trampoline is detected as external hook");

        int32_t iat_disp = static_cast<int32_t>(rdata - (text + 80 + 6));
        text[80] = 0xFF;
        text[81] = 0x25;
        std::memcpy(text + 82, &iat_disp, 4);
        check(!has_external_hook(text + 80, text, sizeof(text), rdata, sizeof(rdata)), "iat ff 25 thunk pointing into rdata is not external hook");

        text[96] = 0xEB;
        text[97] = 0xF9;
        check(has_external_hook(text + 96, text, sizeof(text), rdata, sizeof(rdata)), "backward hotpatch short jmp is detected");

        const uint8_t mov_jmp[14] = {0x48, 0xB8, 1, 2, 3, 4, 5, 6, 7, 8, 0xFF, 0xE0, 0x90, 0x90};
        std::memcpy(text + 112, mov_jmp, sizeof(mov_jmp));
        check(has_external_hook(text + 112, text, sizeof(text), rdata, sizeof(rdata)), "movabs rax jmp rax trampoline is detected");

        uint8_t chain[64]{};
        int target_marker = 0;
        int other_marker = 0;
        const void *detour_ptr = &target_marker;
        const void *other_ptr = &other_marker;
        chain[16] = 0xE9;
        int32_t to_relay = 16 - 5;
        std::memcpy(chain + 17, &to_relay, 4);
        chain[32] = 0xFF;
        chain[33] = 0x25;
        int32_t zero_d = 0;
        std::memcpy(chain + 34, &zero_d, 4);
        std::memcpy(chain + 38, &detour_ptr, sizeof(detour_ptr));
        check(hook_targets(chain + 16, detour_ptr), "standard minhook jmp to ff 25 relay matches own detour");
        check(!hook_targets(chain + 16, other_ptr), "standard minhook relay rejects foreign detour");

        chain[21] = 0xEB;
        chain[22] = 0xF9;
        check(hook_targets(chain + 21, detour_ptr), "hotpatch short jmp through minhook relay matches own detour");
        std::memcpy(chain + 38, &other_ptr, sizeof(other_ptr));
        check(!hook_targets(chain + 21, detour_ptr), "replaced relay target is detected as foreign");
    }
    auto base = reinterpret_cast<const uint8_t *>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    const uint8_t *text = base + sec->VirtualAddress;
    size_t text_size = sec->Misc.VirtualSize;
    Pattern prologue, absent, often;
    parse_pattern("48 83 EC ?? 48", prologue);
    parse_pattern("0F 0B 0F 0B 0F 0B 0F 0B 0F 0B CC CC 0F 0B", absent);
    parse_pattern("CC CC", often);
    auto plain_prologue = find_all(text, text_size, prologue);
    auto plain_often = find_all(text, text_size, often);
    ScanMemo memo;
    scan_memo_use(&memo);
    auto first = find_all(text, text_size, prologue);
    auto first_absent = find_all(text, text_size, absent);
    auto first_often = find_all(text, text_size, often);
    ScanMemoStats s1 = scan_memo_stats();
    scan_memo_use(nullptr);
    check(first == plain_prologue && first_absent.empty() && first_often == plain_often && s1.misses == 3 && s1.hits == 0, "a first boot scans the game and finds what a plain scan finds");
    ScanMemo next;
    next.adopt(memo.blob());
    scan_memo_use(&next);
    auto again = find_all(text, text_size, prologue);
    auto again_absent = find_all(text, text_size, absent);
    auto again_often = find_all(text, text_size, often);
    auto part = find_all(text + 16, text_size - 16, prologue);
    ScanMemoStats s2 = scan_memo_stats();
    scan_memo_use(nullptr);
    check(again == plain_prologue && again_absent.empty() && again_often == plain_often && s2.hits == 3,
          "the next boot finds the same code from what it remembered");
    check(part == find_all(text + 16, text_size - 16, prologue) && s2.misses == 1, "a different stretch of the game is scanned, not taken from memory");
    std::vector<uint8_t> stack_copy(text, text + 4096);
    ScanMemo third;
    third.adopt(next.blob());
    scan_memo_use(&third);
    auto heap_hits = find_all(stack_copy.data(), stack_copy.size(), prologue);
    ScanMemoStats s3 = scan_memo_stats();
    scan_memo_use(nullptr);
    check(heap_hits == find_all(stack_copy.data(), stack_copy.size(), prologue) && s3.hits == 0 && s3.misses == 0, "memory outside a loaded module is always scanned");
    ScanMemo broken;
    std::vector<uint8_t> cut = next.blob();
    cut.resize(cut.size() - 3);
    broken.adopt(cut);
    scan_memo_use(&broken);
    check(find_all(text, text_size, prologue) == plain_prologue && find_all(text, text_size, often) == plain_often, "a damaged memory file still finds the right code");
    scan_memo_use(nullptr);
    uint8_t *mid = const_cast<uint8_t *>(plain_often[plain_often.size() / 2]);
    DWORD old = 0;
    auto set_mid = [&](uint8_t v) {
        VirtualProtect(mid, 2, PAGE_EXECUTE_READWRITE, &old);
        mid[0] = v;
        VirtualProtect(mid, 2, old, &old);
    };
    std::vector<std::vector<const uint8_t *>> fixed_runs[2];
    ScanMemoStats fixed_stats[2];
    ScanMemo fixing;
    for (int boot = 0; boot < 2; boot++) {
        ScanMemo fresh;
        fresh.adopt(fixing.blob());
        fixing = fresh;
        scan_memo_use(&fixing);
        fixed_runs[boot].push_back(find_all(text, text_size, often));
        set_mid(0x90);
        scan_memo_touch(mid, 1);
        fixed_runs[boot].push_back(find_all(text, text_size, often));
        fixed_runs[boot].push_back(find_all(text, text_size, prologue));
        fixed_stats[boot] = scan_memo_stats();
        scan_memo_use(nullptr);
        set_mid(0xCC);
    }
    check(fixed_runs[1] == fixed_runs[0] && fixed_runs[0][1].size() + std::count_if(plain_often.begin(), plain_often.end(), [&](const uint8_t *h) { return h == mid || h + 1 == mid; }) == plain_often.size() && fixed_stats[1].hits == 3 && fixed_stats[1].misses == 0,
          "code patched between two searches in one boot is still found from memory on the next boot");
    int searched = 0;
    auto checks_cc = [](const uint8_t *at) { return at[0] == 0xCC && at[1] == 0xCC; };
    auto search_cc = [&](size_t from, size_t to) {
        searched++;
        std::vector<const uint8_t *> out;
        for (size_t i = from; i < to && i + 1 < text_size; i++)
            if (text[i] == 0xCC && text[i + 1] == 0xCC) out.push_back(text + i);
        return out;
    };
    ScanMemo own;
    scan_memo_use(&own);
    auto own_first = find_remembered(text, text_size, 77, 2, checks_cc, search_cc);
    scan_memo_use(nullptr);
    ScanMemo own_next;
    own_next.adopt(own.blob());
    scan_memo_use(&own_next);
    auto own_again = find_remembered(text, text_size, 77, 2, checks_cc, search_cc);
    auto own_other = find_remembered(text, text_size, 78, 2, [](const uint8_t *) { return false; }, search_cc);
    scan_memo_use(nullptr);
    check(own_first == plain_often && own_again == plain_often && own_other == plain_often && searched == 2,
          "a search of spicefast's own kind is remembered for the next boot and searched again when its check fails");
    ScanMemo asym;
    scan_memo_use(&asym);
    find_all(text, text_size, often);
    set_mid(0x90);
    scan_memo_touch(mid, 1);
    find_all(text, text_size, often);
    scan_memo_use(nullptr);
    set_mid(0xCC);
    ScanMemo asym_next;
    asym_next.adopt(asym.blob());
    scan_memo_use(&asym_next);
    auto asym_first = find_all(text, text_size, often);
    auto asym_second = find_all(text, text_size, often);
    scan_memo_use(nullptr);
    check(asym_first == plain_often && asym_second == plain_often, "code patched between searches last boot but left alone this boot is searched in full");
    const uint8_t *triple = nullptr;
    for (auto h : plain_often)
        if (h + 2 < text + text_size && h[2] == 0xCC) {
            triple = h;
            break;
        }
    Pattern made;
    uint8_t made_byte = 0x91;
    for (; made_byte < 0xFF; made_byte++) {
        char spec[16];
        std::snprintf(spec, sizeof(spec), "CC %02X CC", made_byte);
        parse_pattern(spec, made);
        if (find_all(text, text_size, made).empty()) break;
    }
    ScanMemo empty_memo;
    scan_memo_use(&empty_memo);
    auto none_yet = find_all(text, text_size, made);
    scan_memo_use(nullptr);
    ScanMemo empty_next;
    empty_next.adopt(empty_memo.blob());
    scan_memo_use(&empty_next);
    uint8_t *made_at = const_cast<uint8_t *>(triple) + 1;
    VirtualProtect(made_at, 1, PAGE_EXECUTE_READWRITE, &old);
    *made_at = made_byte;
    VirtualProtect(made_at, 1, old, &old);
    scan_memo_touch(made_at, 1);
    auto made_now = find_all(text, text_size, made);
    scan_memo_use(nullptr);
    VirtualProtect(made_at, 1, PAGE_EXECUTE_READWRITE, &old);
    *made_at = 0xCC;
    VirtualProtect(made_at, 1, old, &old);
    check(triple && none_yet.empty() && made_now.size() == 1 && made_now[0] == triple, "code that nothing matched last boot is still found once a patch this boot makes it match");
    std::vector<uint8_t> flipped = memo.blob();
    flipped[flipped.size() / 2] ^= 1;
    ScanMemo flip;
    flip.adopt(flipped);
    scan_memo_use(&flip);
    auto flip_prologue = find_all(text, text_size, prologue);
    auto flip_often = find_all(text, text_size, often);
    ScanMemoStats flip_stats = scan_memo_stats();
    scan_memo_use(nullptr);
    check(flip_prologue == plain_prologue && flip_often == plain_often && flip_stats.hits == 0, "a memory file with one damaged byte is not trusted at all");
    ScanMemo swap;
    ScanMemoStats swap_stats[6];
    bool swap_right = true;
    for (int boot = 0; boot < 6; boot++) {
        ScanMemo fresh;
        fresh.adopt(swap.blob());
        swap = fresh;
        set_mid(boot % 2 ? 0x90 : 0xCC);
        scan_memo_use(&swap);
        auto got = find_all(text, text_size, often);
        swap_stats[boot] = scan_memo_stats();
        scan_memo_use(nullptr);
        set_mid(0xCC);
        swap_right = swap_right && got.size() == (boot % 2 ? fixed_runs[0][1].size() : plain_often.size());
    }
    check(swap_right && swap_stats[2].hits == 1 && swap_stats[3].hits == 1 && swap_stats[5].hits == 1, "a module that alternates between two states from boot to boot is remembered in both");
    ScanMemo aging;
    aging.adopt(memo.blob());
    for (uint32_t boot = 0; boot < ScanMemo::max_age; boot++) {
        ScanMemo fresh;
        fresh.adopt(aging.blob());
        aging = fresh;
    }
    ScanMemo aged;
    aged.adopt(aging.blob());
    scan_memo_use(&aged);
    find_all(text, text_size, prologue);
    ScanMemoStats aged_stats = scan_memo_stats();
    scan_memo_use(nullptr);
    check(aged_stats.hits == 0, "searches the game stopped making are forgotten after a few boots");
    uint8_t *pad = const_cast<uint8_t *>(plain_often.back());
    VirtualProtect(pad, 2, PAGE_EXECUTE_READWRITE, &old);
    pad[0] = 0x90;
    VirtualProtect(pad, 2, old, &old);
    ScanMemo changed;
    changed.adopt(memo.blob());
    scan_memo_use(&changed);
    auto after = find_all(text, text_size, often);
    ScanMemoStats s4 = scan_memo_stats();
    scan_memo_use(nullptr);
    check(after.size() < plain_often.size() && s4.hits == 0 && s4.misses == 1, "a changed game is scanned again instead of trusting last boot");

    if (failures == 0) std::printf("scan: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
