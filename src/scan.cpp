#include "scan.h"
#include <cstring>
#include <sstream>

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parse_pattern(const std::string &text, Pattern &out) {
    out.bytes.clear();
    out.mask.clear();
    std::istringstream in(text);
    std::string tok;
    while (in >> tok) {
        if (tok == "?" || tok == "??") {
            out.bytes.push_back(0);
            out.mask.push_back(false);
            continue;
        }
        if (tok.size() != 2) return false;
        int hi = hexval(tok[0]), lo = hexval(tok[1]);
        if (hi < 0 || lo < 0) return false;
        out.bytes.push_back(static_cast<uint8_t>(hi << 4 | lo));
        out.mask.push_back(true);
    }
    return !out.bytes.empty();
}

static const uint8_t code_rank[256] = {
    255, 245, 223, 225, 215, 238, 188, 178, 237, 157, 160, 142, 180, 210, 108, 249, 240, 204, 98, 94, 149, 207, 87, 84, 209, 171, 70, 93, 109, 89, 51, 182,
    234, 40, 64, 75, 248, 72, 33, 110, 226, 145, 63, 176, 106, 60, 47, 91, 227, 76, 88, 224, 103, 73, 44, 35, 205, 148, 115, 218, 101, 92, 32, 125,
    230, 243, 172, 196, 241, 231, 138, 166, 254, 239, 116, 151, 244, 221, 112, 127, 217, 85, 48, 136, 184, 185, 143, 192, 198, 140, 42, 146, 206, 161, 150, 177,
    187, 30, 27, 134, 119, 58, 203, 36, 167, 80, 14, 66, 141, 39, 54, 86, 183, 37, 139, 126, 235, 228, 65, 111, 190, 122, 28, 102, 169, 130, 104, 154,
    219, 175, 56, 242, 213, 236, 124, 153, 193, 247, 164, 253, 159, 251, 90, 100, 222, 9, 8, 16, 67, 114, 17, 29, 129, 26, 2, 1, 95, 22, 11, 31,
    147, 10, 0, 5, 107, 3, 4, 13, 144, 6, 55, 15, 117, 20, 19, 133, 181, 77, 12, 25, 52, 21, 165, 96, 195, 173, 189, 78, 49, 50, 61, 74,
    232, 229, 197, 220, 208, 131, 200, 233, 212, 201, 152, 186, 252, 79, 155, 162, 194, 132, 174, 118, 46, 45, 99, 121, 179, 120, 82, 128, 41, 23, 53, 83,
    163, 57, 81, 62, 68, 7, 18, 38, 246, 211, 123, 202, 191, 59, 24, 69, 199, 113, 170, 216, 43, 34, 137, 135, 214, 158, 156, 97, 71, 105, 168, 250,
};

std::vector<const uint8_t *> find_all(const uint8_t *data, size_t size, const Pattern &p) {
    std::vector<const uint8_t *> hits;
    const size_t n = p.bytes.size();
    if (n == 0 || size < n) return hits;
    size_t anchor = n;
    for (size_t j = 0; j < n; j++) {
        if (p.mask[j] && (anchor == n || code_rank[p.bytes[j]] < code_rank[p.bytes[anchor]])) anchor = j;
    }
    for (size_t i = 0; i + n <= size; i++) {
        if (anchor < n) {
            const void *at = std::memchr(data + i + anchor, p.bytes[anchor], size - n - i + 1);
            if (!at) break;
            i = static_cast<const uint8_t *>(at) - data - anchor;
        }
        bool ok = true;
        for (size_t j = 0; j < n; j++) {
            if (p.mask[j] && data[i + j] != p.bytes[j]) {
                ok = false;
                break;
            }
        }
        if (ok) hits.push_back(data + i);
    }
    return hits;
}

const uint8_t *find_unique(const uint8_t *data, size_t size, const Pattern &p) {
    auto hits = find_all(data, size, p);
    return hits.size() == 1 ? hits[0] : nullptr;
}

const uint8_t *rel32_target(const uint8_t *insn, size_t disp_offset, size_t insn_len) {
    int32_t disp;
    std::memcpy(&disp, insn + disp_offset, sizeof(disp));
    return insn + insn_len + disp;
}

bool has_external_hook(const uint8_t *fn, const uint8_t *text, size_t text_size, const uint8_t *rdata, size_t rdata_size) {
    if (!fn || !text || fn < text || text_size < 14 || static_cast<size_t>(fn - text) > text_size - 14) return true;
    const uint8_t *text_end = text + text_size;
    if (fn[0] == 0xCC) return true;
    if (fn[0] == 0xE9) {
        const uint8_t *dst = rel32_target(fn, 1, 5);
        return dst < text || dst >= text_end;
    }
    if (fn[0] == 0xEB) {
        int8_t disp = static_cast<int8_t>(fn[1]);
        const uint8_t *dst = fn + 2 + disp;
        return disp < 0 || dst < text || dst >= text_end;
    }
    if (fn[0] == 0xFF && fn[1] == 0x25) {
        const uint8_t *slot = rel32_target(fn, 2, 6);
        return !rdata || rdata_size < 8 || slot < rdata || static_cast<size_t>(slot - rdata) > rdata_size - 8;
    }
    if (fn[0] == 0x48 && fn[1] == 0xB8 && fn[10] == 0xFF && fn[11] == 0xE0) return true;
    if (fn[0] == 0x49 && fn[1] == 0xBA && fn[10] == 0x41 && fn[11] == 0xFF && fn[12] == 0xE2) return true;
    if (fn[0] == 0x68 && (fn[5] == 0xC3 || (fn[5] == 0xC7 && fn[6] == 0x44 && fn[7] == 0x24 && fn[8] == 0x04 && fn[13] == 0xC3))) return true;
    return false;
}

bool hook_targets(const uint8_t *fn, const void *detour) {
    if (!fn || !detour) return false;
    const uint8_t *cur = fn;
    for (int hops = 0; hops < 3; hops++) {
        if (cur == static_cast<const uint8_t *>(detour)) return true;
        if (cur[0] == 0xE9) {
            cur = rel32_target(cur, 1, 5);
        } else if (cur[0] == 0xEB) {
            cur = cur + 2 + static_cast<int8_t>(cur[1]);
        } else if (cur[0] == 0xFF && cur[1] == 0x25) {
            const uint8_t *slot = rel32_target(cur, 2, 6);
            const uint8_t *next = nullptr;
            std::memcpy(&next, slot, sizeof(next));
            if (!next) return false;
            cur = next;
        } else {
            return false;
        }
    }
    return cur == static_cast<const uint8_t *>(detour);
}
