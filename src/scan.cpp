#include "scan.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <sstream>

#include "hash_memo.h"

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

static std::vector<const uint8_t *> scan(const uint8_t *data, size_t size, const Pattern &p);

namespace {

struct Identity {
    const uint8_t *begin;
    uint64_t id;
};

thread_local ScanMemo *memo = nullptr;
std::atomic<bool> recording{false};
ScanMemoStats stats;
std::vector<Identity> identities;
std::vector<HMODULE> known_modules;
std::mutex touched_lock;
std::vector<std::pair<const uint8_t *, size_t>> touched;

void blank(std::vector<uint8_t> &copy, uint32_t rva0, uint32_t rva, size_t n) {
    if (rva + n <= rva0 || rva >= rva0 + copy.size()) return;
    uint32_t from = rva < rva0 ? rva0 : rva;
    uint64_t to = std::min<uint64_t>(uint64_t(rva) + n, uint64_t(rva0) + copy.size());
    std::memset(copy.data() + (from - rva0), 0, size_t(to - from));
}

IMAGE_DATA_DIRECTORY image_dir(const IMAGE_NT_HEADERS *nt, int i) {
    auto &o = nt->OptionalHeader;
    if (DWORD(i) >= o.NumberOfRvaAndSizes) return {};
    auto d = o.DataDirectory[i];
    if (!d.VirtualAddress || d.VirtualAddress >= o.SizeOfImage || d.Size > o.SizeOfImage - d.VirtualAddress) return {};
    return d;
}

uint64_t section_identity(const uint8_t *base, const IMAGE_NT_HEADERS *nt, const IMAGE_SECTION_HEADER &sec) {
    uint32_t rva0 = sec.VirtualAddress, image_size = nt->OptionalHeader.SizeOfImage;
    if (rva0 >= image_size) return 0;
    size_t n = std::min<size_t>(sec.Misc.VirtualSize, image_size - rva0);
    std::vector<uint8_t> copy(base + rva0, base + rva0 + n);
    auto rel = image_dir(nt, IMAGE_DIRECTORY_ENTRY_BASERELOC);
    for (uint32_t p = 0; rel.VirtualAddress && p + sizeof(IMAGE_BASE_RELOCATION) <= rel.Size;) {
        auto block = reinterpret_cast<const IMAGE_BASE_RELOCATION *>(base + rel.VirtualAddress + p);
        if (block->SizeOfBlock < sizeof(IMAGE_BASE_RELOCATION) || block->SizeOfBlock > rel.Size - p) break;
        auto entries = reinterpret_cast<const WORD *>(block + 1);
        size_t count = (block->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
        if (block->VirtualAddress + 0x1000 > rva0 && block->VirtualAddress < rva0 + n)
            for (size_t i = 0; i < count; i++) {
                int type = entries[i] >> 12;
                uint32_t at = block->VirtualAddress + (entries[i] & 0xfff);
                if (type == IMAGE_REL_BASED_DIR64) blank(copy, rva0, at, 8);
                else if (type == IMAGE_REL_BASED_HIGHLOW) blank(copy, rva0, at, 4);
            }
        p += block->SizeOfBlock;
    }
    auto iat = image_dir(nt, IMAGE_DIRECTORY_ENTRY_IAT);
    if (iat.VirtualAddress) blank(copy, rva0, iat.VirtualAddress, iat.Size);
    auto cfg = image_dir(nt, IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG);
    constexpr size_t needed = offsetof(IMAGE_LOAD_CONFIG_DIRECTORY64, GuardCFDispatchFunctionPointer) + 8;
    auto lc = reinterpret_cast<const IMAGE_LOAD_CONFIG_DIRECTORY64 *>(base + cfg.VirtualAddress);
    if (cfg.VirtualAddress && cfg.Size >= needed && lc->Size >= needed) {
        uint64_t image = uint64_t(base);
        for (uint64_t va : {lc->GuardCFCheckFunctionPointer, lc->GuardCFDispatchFunctionPointer, lc->SecurityCookie})
            if (va > image && va - image < image_size) blank(copy, rva0, uint32_t(va - image), 8);
    }
    return quick_hash(copy.data(), n) ^ (uint64_t(n) << 1) ^ (uint64_t(nt->FileHeader.TimeDateStamp) << 32);
}

bool section_of(const uint8_t *data, size_t size, const uint8_t *&begin, uint64_t &id) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(data), &mod) || !mod)
        return false;
    auto base = reinterpret_cast<const uint8_t *>(mod);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    if (std::find(known_modules.begin(), known_modules.end(), mod) == known_modules.end()) {
        known_modules.push_back(mod);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
            if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) continue;
            identities.push_back({base + sec[i].VirtualAddress, section_identity(base, nt, sec[i])});
        }
    }
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        const uint8_t *s = base + sec[i].VirtualAddress;
        size_t n = sec[i].Misc.VirtualSize;
        if (data < s || size > n || size_t(data - s) > n - size) continue;
        if (sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) return false;
        begin = s;
        for (auto &x : identities)
            if (x.begin == s) {
                id = x.id;
                return true;
            }
        id = section_identity(base, nt, sec[i]);
        identities.push_back({s, id});
        return true;
    }
    return false;
}

uint64_t pattern_key(const Pattern &p) {
    std::vector<uint8_t> mask(p.mask.begin(), p.mask.end());
    return quick_hash(p.bytes.data(), p.bytes.size()) * 31 + quick_hash(mask.data(), mask.size());
}

bool matches(const uint8_t *at, const Pattern &p) {
    for (size_t j = 0; j < p.bytes.size(); j++)
        if (p.mask[j] && at[j] != p.bytes[j]) return false;
    return true;
}

}

void scan_memo_use(ScanMemo *m) {
    memo = m;
    stats = {};
    identities.clear();
    known_modules.clear();
    std::lock_guard<std::mutex> g(touched_lock);
    touched.clear();
    recording = m != nullptr;
}

void scan_memo_touch(const void *p, size_t len) {
    if (!recording || !p || !len) return;
    std::lock_guard<std::mutex> g(touched_lock);
    if (recording) touched.emplace_back(static_cast<const uint8_t *>(p), len);
}

ScanMemoStats scan_memo_stats() { return stats; }

std::vector<const uint8_t *> find_remembered(const uint8_t *data, size_t size, uint64_t tag, size_t reach, const std::function<bool(const uint8_t *)> &check,
                                             const std::function<std::vector<const uint8_t *>(size_t, size_t)> &search) {
    const uint8_t *begin = nullptr;
    uint64_t id = 0;
    if (!memo || size == 0 || !section_of(data, size, begin, id)) return search(0, size);
    ScanMemo::Ranges now;
    {
        std::lock_guard<std::mutex> g(touched_lock);
        for (auto &[p, len] : touched) {
            if (p + len <= data || p >= data + size) continue;
            uint64_t from = uint64_t(std::max<ptrdiff_t>(0, (p - data) - ptrdiff_t(reach ? reach - 1 : 0)));
            uint64_t to = std::min<uint64_t>(size, uint64_t((p + len) - data));
            now.emplace_back(from, to);
        }
    }
    ScanMemo::Key key{id, uint64_t(data - begin), uint64_t(size), tag};
    std::vector<uint64_t> offsets;
    ScanMemo::Ranges before;
    if (memo->get(key, offsets, before)) {
        ScanMemo::Ranges redo = now;
        for (auto &r : before)
            if (r.first < r.second && r.second <= size) redo.push_back(r);
        std::sort(redo.begin(), redo.end());
        ScanMemo::Ranges merged;
        for (auto &r : redo) {
            if (!merged.empty() && r.first <= merged.back().second) merged.back().second = std::max(merged.back().second, r.second);
            else merged.push_back(r);
        }
        auto unsure = [&](uint64_t o) {
            auto it = std::upper_bound(merged.begin(), merged.end(), std::make_pair(o, UINT64_MAX));
            return it != merged.begin() && o < std::prev(it)->second;
        };
        std::vector<const uint8_t *> hits;
        bool ok = true;
        for (uint64_t o : offsets) {
            if (o >= size) {
                ok = false;
                break;
            }
            if (unsure(o)) continue;
            if (!check(data + o)) {
                ok = false;
                break;
            }
            hits.push_back(data + o);
        }
        if (ok) {
            for (auto &r : merged) {
                auto more = search(size_t(r.first), size_t(r.second));
                hits.insert(hits.end(), more.begin(), more.end());
            }
            std::sort(hits.begin(), hits.end());
            hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
            stats.hits++;
            return hits;
        }
    }
    auto hits = search(0, size);
    offsets.clear();
    for (auto h : hits) offsets.push_back(uint64_t(h - data));
    memo->put(key, offsets, now);
    stats.misses++;
    return hits;
}

std::vector<const uint8_t *> find_all(const uint8_t *data, size_t size, const Pattern &p) {
    size_t n = p.bytes.size();
    if (!memo || n == 0 || size < n) return scan(data, size, p);
    return find_remembered(
        data, size, pattern_key(p), n, [&](const uint8_t *at) { return size_t(at - data) <= size - n && matches(at, p); },
        [&](size_t from, size_t to) {
            std::vector<const uint8_t *> out;
            if (from >= to || from > size - n) return out;
            size_t span = std::min(size, to + n - 1) - from;
            return scan(data + from, span, p);
        });
}

static std::vector<const uint8_t *> scan(const uint8_t *data, size_t size, const Pattern &p) {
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
