#pragma once

#include <string>

struct BootTiming {
    double expected = 20.0;
    bool first = true;
};

BootTiming read_boot_timing(const std::wstring &file);

class BarPace {
public:
    static constexpr double caching_time = 20.0;

    explicit BarPace(double expected) : until_(expected) {}
    double at(double t) const;
    void caching(double now);
    double give_up() const;

private:
    double from_t_ = 0.0, from_p_ = 0.0, until_;
};

bool keep_boot_time(bool first, bool cached);
