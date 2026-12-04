#pragma once

#include <string>

struct BootTiming {
    double expected = 20.0;
    bool first = true;
};

BootTiming read_boot_timing(const std::wstring &file);
