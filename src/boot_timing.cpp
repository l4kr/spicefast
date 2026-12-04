#include <algorithm>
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

static constexpr double full = 0.95;

double BarPace::at(double t) const {
    if (t <= from_t_) return from_p_;
    if (until_ <= from_t_) return full;
    return std::min(full, from_p_ + (full - from_p_) * (t - from_t_) / (until_ - from_t_));
}

void BarPace::caching(double now) {
    if (until_ >= caching_time) return;
    from_p_ = at(now);
    from_t_ = now;
    until_ = std::max(caching_time, now + 1.0);
}

double BarPace::give_up() const { return std::max(15.0, until_ * 3); }

bool keep_boot_time(bool first, bool cached) { return first || !cached; }
