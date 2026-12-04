#include <cstdio>

#include "boot_timing.h"

BootTiming read_boot_timing(const std::wstring &file) {
    BootTiming timing;
    FILE *f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"r") != 0 || !f) return timing;
    timing.first = false;
    double s = 0;
    if (std::fscanf(f, "%lf", &s) == 1 && s > 3 && s < 300) timing.expected = s;
    std::fclose(f);
    return timing;
}
