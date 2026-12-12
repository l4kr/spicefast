#pragma once

#include <string>

enum class BootStep { screen, check, end };

constexpr int boot_steps = 3;

struct BootPlan {
    double at[boot_steps] = {-1.0, -1.0, -1.0};
    bool known() const { return at[int(BootStep::end)] > 0; }
    bool operator==(const BootPlan &o) const;
};

BootPlan boot_plan(double screen, double check, double end);

struct BootTiming {
    BootPlan warm, cold;
    bool first = true;
    double expected() const;
};

BootTiming read_boot_timing(const std::wstring &timeline, const std::wstring &legacy);
void save_boot_timing(const std::wstring &timeline, const BootTiming &timing);

class BarPace {
public:
    static constexpr double caching_time = 20.0;

    explicit BarPace(double expected);
    explicit BarPace(const BootTiming &timing, const BootTiming &usual = BootTiming());
    double at(double t) const;
    void caching(double now);
    void reached(BootStep step, double now);
    void hold(double now, double fraction);
    void release(double now);
    double held_seconds() const;
    double give_up() const;
    BootTiming record() const;

private:
    void aim(double now, double until);
    const BootPlan &plan() const { return cold_ ? cold_plan_ : warm_; }

    BootTiming timing_;
    BootPlan warm_, cold_plan_, seen_;
    bool cold_ = false;
    double from_t_ = 0.0, from_p_ = 0.0, until_;
    bool holding_ = false;
    double hold_t_ = 0.0, hold_p_ = 0.0, hold_last_ = 0.0, hold_frac_ = 0.0, held_ = 0.0;
};
