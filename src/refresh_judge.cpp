#include "refresh_judge.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
constexpr int kWarm = 10;
constexpr int kWindow = 60;
constexpr int kTries = 8;
constexpr double kTolerance = 0.5;
constexpr double kSpread = 0.15;
constexpr int kSteady = 54;
constexpr double kOffBeat = 0.3;
constexpr double kVblankSpan = 2.0;
constexpr double kFrameSpan = 3.0;
constexpr double kLock = 0.02;
constexpr double kSignal = 0.1;
}

double refresh_hz(uint32_t numerator, uint32_t denominator) {
    if (!denominator) return 0.0;
    return double(numerator) / double(denominator);
}

RefreshJudge::RefreshJudge(double target_hz) : target_(target_hz), state_(target_hz > 0 ? Pending : Stock) {}

RefreshJudge::State RefreshJudge::feed(double seconds) {
    if (state_ != Pending) return state_;
    frames_++;
    double interval = seconds - last_;
    last_ = seconds;
    if (frames_ <= kWarm) {
        first_ = seconds;
        return state_;
    }
    counted_++;
    intervals_[count_++] = interval;
    if (count_ < kWindow) return state_;
    count_ = 0;
    double sorted[kWindow];
    std::copy(intervals_, intervals_ + kWindow, sorted);
    std::sort(sorted, sorted + kWindow);
    double median = (sorted[kWindow / 2 - 1] + sorted[kWindow / 2]) / 2;
    measured_ = median > 0 ? 1.0 / median : 0.0;
    double period = 1.0 / target_;
    int steady = 0;
    for (double v : sorted)
        if (std::fabs(v - period) <= kSpread * period) steady++;
    double average = seconds > first_ ? counted_ / (seconds - first_) : 0.0;
    bool paced = steady >= kSteady || std::fabs(average - target_) <= kTolerance;
    if (std::fabs(measured_ - target_) <= kTolerance && paced) {
        state_ = Exact;
    } else if (++tries_ >= kTries) {
        state_ = Stock;
    }
    return state_;
}

void CadenceFit::restart(double seconds) {
    first_ = last_ = seconds;
    beat_ = 0;
    dropped_ = 0;
    off_run_ = 0;
    rejected_ = 0;
    points_ = 1;
    sn_ = st_ = snn_ = snt_ = 0;
}

bool CadenceFit::line(double &intercept, double &slope) const {
    double n = points_;
    double den = n * snn_ - sn_ * sn_;
    if (points_ < 3 || den <= 0) return false;
    slope = (n * snt_ - sn_ * st_) / den;
    intercept = (st_ - slope * sn_) / n;
    return slope > 0;
}

void CadenceFit::feed(double seconds) {
    constexpr int kRough = 64;
    constexpr int kSettled = 30;
    constexpr int kOffRun = 8;
    if (period_ <= 0) {
        if (rough_count_ > 0) rough_[rough_count_ - 1] = seconds - last_;
        last_ = seconds;
        if (++rough_count_ <= kRough) return;
        double sorted[kRough];
        std::copy(rough_, rough_ + kRough, sorted);
        std::sort(sorted, sorted + kRough);
        period_ = (sorted[kRough / 2 - 1] + sorted[kRough / 2]) / 2;
        if (period_ <= 0) {
            rough_count_ = 0;
            return;
        }
        restart(seconds);
        return;
    }
    double t = seconds - first_;
    double origin = 0, period = period_;
    double beats;
    if (points_ >= kSettled && line(origin, period)) {
        beats = (t - origin) / period;
    } else {
        beats = double(beat_) + (seconds - last_) / period_;
    }
    long long whole = std::llround(beats);
    if (whole <= beat_ || std::fabs(beats - double(whole)) > kOffBeat) {
        if (++rejected_ > kRough / 2 && rejected_ * 4 > points_) {
            restart(seconds);
            points_ = 0;
            period_ = 0;
            rough_count_ = 1;
            return;
        }
        if (++off_run_ >= kOffRun) restart(seconds);
        return;
    }
    if (points_ >= kSettled) period_ = period;
    long long missing = whole - beat_ - 1 - off_run_;
    if (missing > 0) dropped_ += int(missing);
    off_run_ = 0;
    beat_ = whole;
    last_ = seconds;
    double n = double(beat_);
    sn_ += n;
    st_ += t;
    snn_ += n * n;
    snt_ += n * t;
    points_++;
}

double CadenceFit::hz() const {
    double origin, slope;
    return line(origin, slope) ? 1.0 / slope : 0.0;
}

double CadenceFit::span() const {
    return points_ > 1 ? last_ - first_ : 0.0;
}

bool vblank_rate(const CadenceFit &fit, double &hz) {
    hz = fit.hz();
    return hz > 0 && fit.span() >= kVblankSpan;
}

bool vblank_matches(double hz, double signal_hz) {
    return hz > 0 && signal_hz > 0 && std::fabs(hz - signal_hz) <= kSignal;
}

bool FrameRun::locked(double vblank_hz, double &hz, double &span, double *restarted) const {
    constexpr int kSettle = 30;
    constexpr double kOnTime = 0.2, kSteady = 0.15, kSteadyShare = 0.9, kMissedShare = 0.05;
    hz = span = 0;
    if (vblank_hz <= 0 || count_ < kSettle + 3) return false;
    double period = 1.0 / vblank_hz;
    int start = kSettle, n = 0;
    double middle = 0;
    std::vector<double> offs, sorted, slots;
    for (;;) {
        n = count_ - start;
        if (n < 3) return false;
        offs.resize(n);
        slots.resize(n);
        for (int i = 0; i < n; i++) offs[i] = (times_[start + i] - times_[start]) / period;
        sorted.resize(n);
        for (int i = 0; i < n; i++) sorted[i] = offs[i] - std::floor(offs[i] + 0.5);
        std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
        middle = sorted[n / 2];
        int bad = -1;
        double prev = 0;
        for (int i = 0; i < n; i++) {
            slots[i] = std::floor(offs[i] - middle + kOnTime);
            if (i > 0 && slots[i] <= prev) bad = i;
            prev = slots[i];
        }
        if (bad < 0) break;
        if (restarted) *restarted = times_[start + bad] - times_[0];
        start += bad + kSettle;
    }
    for (int i = 0; i < n; i++) offs[i] -= slots[i];
    sorted = offs;
    std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
    middle = sorted[n / 2];
    double missed = slots[n - 1] - slots[0] + 1 - n;
    if (missed > kMissedShare * (slots[n - 1] - slots[0] + 1)) return false;
    double used = 0, sx = 0, st = 0, sxx = 0, sxt = 0;
    double origin = times_[start];
    for (int i = 0; i < n; i++) {
        if (std::fabs(offs[i] - middle) > kSteady) continue;
        double x = slots[i], t = times_[start + i] - origin;
        used++;
        sx += x;
        st += t;
        sxx += x * x;
        sxt += x * t;
    }
    if (used < 3 || used < kSteadyShare * n) return false;
    double spread = sxx - sx * sx / used;
    if (spread <= 0) return false;
    double slope = (sxt - sx * st / used) / spread;
    double intercept = (st - slope * sx) / used;
    if (slope <= 0) return false;
    double squares = 0;
    for (int i = 0; i < n; i++) {
        if (std::fabs(offs[i] - middle) > kSteady) continue;
        double r = times_[start + i] - origin - intercept - slope * slots[i];
        squares += r * r;
    }
    double slope_error = std::sqrt(squares / (used - 2) / spread);
    hz = 1.0 / slope;
    span = times_[count_ - 1] - origin;
    double hz_error = slope_error / (slope * slope);
    return span >= kFrameSpan && std::fabs(hz - vblank_hz) + 3 * hz_error <= kLock;
}
