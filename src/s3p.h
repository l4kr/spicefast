#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

std::vector<std::pair<const uint8_t *, uint32_t>> s3p_entries(const uint8_t *data, size_t size);
