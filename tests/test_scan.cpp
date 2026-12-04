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

    if (failures == 0) std::printf("scan: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
