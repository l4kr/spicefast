#include "kbin.h"

#include <cstring>

namespace {

struct KindInfo {
    uint8_t size;
    uint8_t count;
};

KindInfo kind_of(uint8_t t) {
    switch (t) {
    case 2: case 3: case 52: return {1, 1};
    case 4: case 5: return {2, 1};
    case 6: case 7: case 12: case 13: case 14: return {4, 1};
    case 8: case 9: case 15: return {8, 1};
    case 16: case 17: case 53: return {1, 2};
    case 18: case 19: return {2, 2};
    case 20: case 21: case 24: return {4, 2};
    case 22: case 23: case 25: return {8, 2};
    case 26: case 27: case 54: return {1, 3};
    case 28: case 29: return {2, 3};
    case 30: case 31: case 34: return {4, 3};
    case 32: case 33: case 35: return {8, 3};
    case 36: case 37: case 55: return {1, 4};
    case 38: case 39: return {2, 4};
    case 40: case 41: case 44: return {4, 4};
    case 42: case 43: case 45: return {8, 4};
    case 48: case 49: case 56: return {1, 16};
    case 50: case 51: return {2, 8};
    default: return {0, 0};
    }
}

uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

struct Data {
    const uint8_t *p;
    size_t size;
    size_t pos = 0, byte_pos = 0, word_pos = 0;
    bool ok = true;

    const uint8_t *take(size_t n) {
        if (pos + n > size) {
            ok = false;
            return nullptr;
        }
        auto r = p + pos;
        pos += (n + 3) & ~size_t(3);
        return r;
    }
    const uint8_t *small(size_t n) {
        size_t &cur = n == 1 ? byte_pos : word_pos;
        if (cur % 4 == 0) {
            cur = pos;
            if (!take(4)) return nullptr;
        }
        if (cur + n > size) {
            ok = false;
            return nullptr;
        }
        auto r = p + cur;
        cur += n;
        return r;
    }
    bool sized(std::vector<uint8_t> &out) {
        auto l = take(4);
        if (!l) return false;
        pos -= 4;
        uint32_t n = be32(p + pos);
        pos += 4;
        auto b = take(n);
        if (!b) return false;
        out.assign(b, b + n);
        return true;
    }
};

}

const KNode *KNode::child(const std::string &n) const {
    for (auto &c : children)
        if (c.name == n) return &c;
    return nullptr;
}

uint32_t KNode::u32(size_t i) const { return (i + 1) * 4 <= value.size() ? be32(&value[i * 4]) : 0; }

uint16_t KNode::u16(size_t i) const { return (i + 1) * 2 <= value.size() ? uint16_t(value[i * 2] << 8 | value[i * 2 + 1]) : 0; }

std::string KNode::text() const {
    std::string s(value.begin(), value.end());
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
}

bool kbin_parse(const uint8_t *buf, size_t size, KNode &root) {
    if (size < 12 || buf[0] != 0xA0 || (buf[1] != 0x42 && buf[1] != 0x45)) return false;
    bool sixbit = buf[1] == 0x42;
    size_t node_len = be32(buf + 4);
    if (size_t(12) + node_len > size) return false;
    const uint8_t *nodes = buf + 8, *nodes_end = nodes + node_len;
    size_t data_len = be32(buf + 8 + node_len);
    if (size_t(12) + node_len + data_len > size) return false;
    Data data{buf + 12 + node_len, data_len};
    static const char sixbit_chars[] = "0123456789:ABCDEFGHIJKLMNOPQRSTUVWXYZ_abcdefghijklmnopqrstuvwxyz";

    auto read_name = [&](std::string &out) -> bool {
        if (nodes >= nodes_end) return false;
        uint8_t len = *nodes++;
        out.clear();
        if (sixbit) {
            size_t bytes = (size_t(len) * 6 + 7) / 8;
            if (nodes + bytes > nodes_end) return false;
            for (size_t i = 0; i < len; i++) {
                size_t bit = i * 6, byte = bit / 8, shift = bit % 8;
                uint32_t v = uint32_t(nodes[byte]) << 8 | (byte + 1 < bytes ? nodes[byte + 1] : 0);
                out += sixbit_chars[(v >> (10 - shift)) & 0x3F];
            }
            nodes += bytes;
        } else {
            size_t n = (len & ~0x40) + 1;
            if (nodes + n > nodes_end) return false;
            out.assign(reinterpret_cast<const char *>(nodes), n);
            nodes += n;
        }
        return true;
    };

    std::vector<KNode *> stack;
    KNode top;
    stack.push_back(&top);
    while (nodes < nodes_end && data.ok) {
        uint8_t raw = *nodes++;
        uint8_t type = raw & ~0x40;
        bool array = (raw & 0x40) != 0;
        if (type == 191) break;
        if (type == 190) {
            if (stack.size() > 1) stack.pop_back();
            continue;
        }
        std::string name;
        if (!read_name(name)) return false;
        if (type == 46) {
            std::vector<uint8_t> v;
            if (!data.sized(v)) return false;
            std::string s(v.begin(), v.end());
            while (!s.empty() && s.back() == 0) s.pop_back();
            stack.back()->attrs[name] = s;
            continue;
        }
        KNode node;
        node.name = name;
        node.type = type;
        node.array = array;
        if (type == 10 || type == 11 || array) {
            if (!data.sized(node.value)) return false;
        } else if (type != 1) {
            KindInfo t = kind_of(type);
            size_t n = size_t(t.size) * t.count;
            if (!n) return false;
            const uint8_t *v = n <= 2 ? data.small(n) : data.take(n);
            if (!v) return false;
            node.value.assign(v, v + n);
        }
        stack.back()->children.push_back(std::move(node));
        stack.push_back(&stack.back()->children.back());
    }
    if (top.children.empty()) return false;
    root = std::move(top.children.front());
    return true;
}
