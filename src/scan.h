#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "scan_memo.h"

struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<bool> mask;
};

bool parse_pattern(const std::string &text, Pattern &out);
std::vector<const uint8_t *> find_all(const uint8_t *data, size_t size, const Pattern &p);
const uint8_t *find_unique(const uint8_t *data, size_t size, const Pattern &p);
const uint8_t *rel32_target(const uint8_t *insn, size_t disp_offset, size_t insn_len);
bool has_external_hook(const uint8_t *fn, const uint8_t *text, size_t text_size, const uint8_t *rdata, size_t rdata_size);
bool hook_targets(const uint8_t *fn, const void *detour);
std::vector<const uint8_t *> find_remembered(const uint8_t *data, size_t size, uint64_t tag, size_t reach, const std::function<bool(const uint8_t *)> &check,
                                             const std::function<std::vector<const uint8_t *>(size_t, size_t)> &search);
void scan_memo_touch(const void *p, size_t len);
void scan_memo_use(ScanMemo *memo);
ScanMemoStats scan_memo_stats();
