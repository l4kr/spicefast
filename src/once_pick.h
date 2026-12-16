#pragma once
#include <cstddef>
#include <cstdint>

constexpr size_t once_pick_size = 64;
void write_once_pick(uint8_t *stub, const void *first, const void *later, const void *resume);
