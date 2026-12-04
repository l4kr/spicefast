#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct KNode {
    std::string name;
    uint8_t type = 1;
    bool array = false;
    std::vector<uint8_t> value;
    std::map<std::string, std::string> attrs;
    std::vector<KNode> children;

    const KNode *child(const std::string &n) const;
    uint32_t u32(size_t index) const;
    uint16_t u16(size_t index) const;
    std::string text() const;
};

bool kbin_parse(const uint8_t *data, size_t size, KNode &root);
