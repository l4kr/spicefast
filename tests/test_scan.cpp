#include "../src/scan.h"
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

    if (failures == 0) std::printf("scan: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
