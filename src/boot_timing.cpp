#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "boot_timing.h"

static constexpr double full = 0.95, top = 0.99, creep_time = 4.0;
static const char *step_names[boot_steps] = {"screen", "check", "end"};

static bool plausible(double s) { return s > 0 && s < 300; }

bool BootPlan::operator==(const BootPlan &o) const {
    for (int i = 0; i < boot_steps; i++)
        if (std::abs(at[i] - o.at[i]) > 0.005) return false;
    return true;
}

BootPlan boot_plan(double screen, double check, double end) {
    BootPlan p;
    p.at[int(BootStep::screen)] = screen;
    p.at[int(BootStep::check)] = check;
    p.at[int(BootStep::end)] = end;
    return p;
}

static void tidy(BootPlan &p) {
    double end = p.at[int(BootStep::end)];
    if (!(end > 0.5 && end < 300)) {
        p = BootPlan();
        return;
    }
    for (int i = 0; i < int(BootStep::end); i++)
        if (!plausible(p.at[i]) || p.at[i] >= end) p.at[i] = -1.0;
}

double BootTiming::expected() const { return warm.known() ? warm.at[int(BootStep::end)] : BarPace::caching_time; }

BootTiming read_boot_timing(const std::wstring &timeline, const std::wstring &legacy) {
    BootTiming timing;
    FILE *f = nullptr;
    if (_wfopen_s(&f, timeline.c_str(), L"r") == 0 && f) {
        timing.first = false;
        char line[128];
        while (std::fgets(line, sizeof line, f)) {
            char kind[16], name[16];
            double s = 0;
            if (std::sscanf(line, "%15s %15s %lf", kind, name, &s) != 3) continue;
            BootPlan *plan = std::strcmp(kind, "warm") == 0 ? &timing.warm : std::strcmp(kind, "cold") == 0 ? &timing.cold : nullptr;
            for (int i = 0; plan && i < boot_steps; i++)
                if (std::strcmp(name, step_names[i]) == 0) plan->at[i] = s;
        }
        std::fclose(f);
        tidy(timing.warm);
        tidy(timing.cold);
        return timing;
    }
    if (_wfopen_s(&f, legacy.c_str(), L"r") != 0 || !f) return timing;
    timing.first = false;
    double s = 0;
    if (std::fscanf(f, "%lf", &s) == 1) timing.warm.at[int(BootStep::end)] = s;
    std::fclose(f);
    tidy(timing.warm);
    return timing;
}

void save_boot_timing(const std::wstring &timeline, const BootTiming &timing) {
    FILE *f = nullptr;
    if (_wfopen_s(&f, timeline.c_str(), L"w") != 0 || !f) return;
    const BootPlan *plans[2] = {&timing.warm, &timing.cold};
    const char *kinds[2] = {"warm", "cold"};
    for (int k = 0; k < 2; k++)
        for (int i = 0; i < boot_steps; i++)
            if (plans[k]->at[i] > 0) std::fprintf(f, "%s %s %.2f\n", kinds[k], step_names[i], plans[k]->at[i]);
    std::fclose(f);
}

BarPace::BarPace(double expected) : warm_(boot_plan(-1, -1, expected)), cold_plan_(boot_plan(-1, -1, caching_time)), until_(expected) {
    timing_.first = false;
    timing_.warm = warm_;
}

static BootPlan pick(const BootPlan &mine, const BootPlan &usual) {
    if (mine.known()) return mine;
    return usual.known() ? usual : boot_plan(-1, -1, BarPace::caching_time);
}

BarPace::BarPace(const BootTiming &timing, const BootTiming &usual) : timing_(timing), cold_(timing.first) {
    warm_ = pick(timing.warm, usual.warm);
    cold_plan_ = pick(timing.cold, usual.cold);
    until_ = plan().at[int(BootStep::end)];
}

double BarPace::at(double t) const {
    if (holding_) {
        double target = hold_p_ < full ? full : hold_p_ + (top - hold_p_) * 0.5;
        return hold_p_ + (target - hold_p_) * hold_frac_;
    }
    if (t <= from_t_) return from_p_;
    if (from_p_ < full && t < until_) return from_p_ + (full - from_p_) * (t - from_t_) / (until_ - from_t_);
    double base = std::max(from_p_, full), start = from_p_ < full ? std::max(until_, from_t_) : from_t_;
    return base + (top - base) * (1.0 - std::exp(-(t - start) / creep_time));
}

void BarPace::aim(double now, double until) {
    if (holding_ || until <= now) return;
    double p = at(now);
    if (p >= full) return;
    from_t_ = now;
    from_p_ = p;
    until_ = until;
}

void BarPace::caching(double now) {
    if (cold_) return;
    cold_ = true;
    double end = plan().at[int(BootStep::end)] + held_seconds();
    if (until_ >= end) return;
    aim(now, std::max(end, now + 1.0));
}

void BarPace::reached(BootStep step, double now) {
    int i = int(step);
    if (seen_.at[i] < 0) seen_.at[i] = now - held_seconds();
    if (step == BootStep::end) return;
    double at_step = plan().at[i], end = plan().at[int(BootStep::end)];
    if (at_step <= 0 || end <= at_step) return;
    aim(now, now + (end - at_step));
}

void BarPace::hold(double now, double fraction) {
    if (!holding_) {
        hold_p_ = at(now);
        hold_t_ = now;
        hold_frac_ = 0.0;
        holding_ = true;
    }
    hold_frac_ = std::max(hold_frac_, std::clamp(fraction, 0.0, 1.0));
    hold_last_ = std::max(hold_last_, now);
}

void BarPace::release(double now) {
    if (!holding_) return;
    double p = at(now), remaining = std::max(0.0, until_ - hold_t_);
    holding_ = false;
    held_ += now - hold_t_;
    from_t_ = now;
    from_p_ = p;
    until_ = now + remaining;
}

double BarPace::held_seconds() const { return held_ + (holding_ ? hold_last_ - hold_t_ : 0.0); }

double BarPace::give_up() const { return std::max(15.0, (until_ - held_) * 3) + held_seconds(); }

BootTiming BarPace::record() const {
    BootTiming out = timing_;
    out.first = false;
    if (!seen_.known()) return out;
    (cold_ ? out.cold : out.warm) = seen_;
    return out;
}
