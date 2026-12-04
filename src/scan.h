#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<bool> mask;
};

bool parse_pattern(const std::string &text, Pattern &out);
std::vector<const uint8_t *> find_all(const uint8_t *data, size_t size, const Pattern &p);
const uint8_t *find_unique(const uint8_t *data, size_t size, const Pattern &p);
const uint8_t *rel32_target(const uint8_t *insn, size_t disp_offset, size_t insn_len);
