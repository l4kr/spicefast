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
constexpr double kVblankMaxError = 0.003;
constexpr double kFrameSpan = 3.0;
constexpr double kLock = 0.02;
constexpr double kSignal = 0.1;
constexpr double kAnyDisplayLow = 20.0;
constexpr double kAnyDisplayHigh = 1000.0;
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
    mean_n_ = mean_t_ = cxx_ = cxt_ = ctt_ = 0;
    history_[0] = {0.0, 0.0};
    hist_head_ = 1;
    hist_count_ = 1;
}

bool CadenceFit::line(double &intercept, double &slope) const {
    if (points_ < 3 || cxx_ <= 0) return false;
    slope = cxt_ / cxx_;
    intercept = mean_t_ - slope * mean_n_;
    return slope > 0;
}

void CadenceFit::feed(double seconds) {
    constexpr int kRough = 24;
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
        if (++rejected_ > kRough && rejected_ * 4 > points_) {
            restart(seconds);
            points_ = 0;
            hist_head_ = 0;
            hist_count_ = 0;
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
    double dx = n - mean_n_;
    double dt = t - mean_t_;
    points_++;
    mean_n_ += dx / points_;
    mean_t_ += dt / points_;
    double dx2 = n - mean_n_;
    double dt2 = t - mean_t_;
    cxx_ += dx * dx2;
    cxt_ += dx * dt2;
    ctt_ += dt * dt2;
    history_[hist_head_] = {n, t};
    hist_head_ = (hist_head_ + 1) % kHistory;
    if (hist_count_ < kHistory) hist_count_++;
}

double CadenceFit::hz() const {
    double origin, slope;
    return line(origin, slope) ? 1.0 / slope : 0.0;
}

double CadenceFit::hz_error() const {
    double intercept = 0, slope = 0;
    if (points_ < 4 || !line(intercept, slope)) return 0.0;
    double rss = std::max(0.0, ctt_ - slope * cxt_);
    double slope_err = std::sqrt(rss / (points_ - 2) / cxx_);
    return slope_err / (slope * slope);
}

bool CadenceFit::phase_line(double &origin, double &period) const {
    double intercept = 0, slope = 0;
    if (!line(intercept, slope)) return false;
    origin = first_ + intercept;
    period = slope;
    return true;
}

double CadenceFit::span() const {
    return points_ > 1 ? last_ - first_ : 0.0;
}

CadenceFit::Sample CadenceFit::sample_at(int i) const {
    int base = hist_count_ < kHistory ? 0 : hist_head_;
    return history_[(base + i) % kHistory];
}

bool CadenceFit::eval_range(int lo, int hi, VBlankEstimate &out, int &jump_lo) const {
    constexpr int kMargin = 4;
    constexpr double kStepT2 = 20.0;
    constexpr double kLocalT2 = 25.0;
    jump_lo = -1;
    int n = hi - lo;
    if (n < 8) return false;
    Sample s0 = sample_at(lo);
    Sample s1 = sample_at(hi - 1);
    double sp = s1.t - s0.t;
    if (!(sp >= kVblankSpan)) return false;
    double mx = 0.0, my = 0.0;
    for (int i = lo; i < hi; i++) {
        Sample s = sample_at(i);
        mx += s.beat - s0.beat;
        my += s.t - s0.t;
    }
    mx /= n;
    my /= n;
    double cxx = 0.0, cxy = 0.0;
    for (int i = lo; i < hi; i++) {
        Sample s = sample_at(i);
        double dx = (s.beat - s0.beat) - mx;
        double dy = (s.t - s0.t) - my;
        cxx += dx * dx;
        cxy += dx * dy;
    }
    if (!(cxx > 0.0)) return false;
    double slope = cxy / cxx;
    if (!(slope > 0.0)) return false;
    double intercept = my - slope * mx;
    double rss = 0.0;
    double diff_sq = 0.0;
    double res[kHistory];
    double dxs[kHistory];
    for (int j = 0; j < n; j++) {
        Sample s = sample_at(lo + j);
        double x = s.beat - s0.beat;
        double y = s.t - s0.t;
        double r = y - (intercept + slope * x);
        dxs[j] = x - mx;
        res[j] = r;
        rss += r * r;
        if (j > 0) {
            double dr = r - res[j - 1];
            diff_sq += dr * dr;
        }
    }
    double total_var = rss / double(n - 2);
    double local_var = std::max(1e-24, diff_sq / (2.0 * double(n - 1)));
    double slope_err = std::sqrt(total_var / cxx);
    double hz = 1.0 / slope;
    double hz_err = slope_err / (slope * slope);
    out.hz = hz;
    out.origin = first_ + s0.t + intercept;
    out.span = sp;
    out.hz_error = hz_err;

    double pref_x = 0.0, pref_r = 0.0;
    double best_t2 = 0.0;
    int best_k = -1;
    double max_sig_bias = 0.0;
    double inv_slope2 = hz * hz;
    for (int k = 1; k < n; k++) {
        pref_x += dxs[k - 1];
        pref_r += res[k - 1];
        if (k < kMargin || n - k < kMargin) continue;
        double szz = double(k) * double(n - k) / double(n);
        double denom = szz - (pref_x * pref_x) / cxx;
        if (denom <= 1e-12) continue;
        double drss = (pref_r * pref_r) / denom;
        double rem = std::max(1e-24, rss - drss);
        double t2 = double(n - 3) * drss / rem;
        if (t2 > best_t2) {
            best_t2 = t2;
            best_k = k;
        }
        if (t2 >= kStepT2) {
            double delta = -pref_r / denom;
            double hz_bias = std::fabs(delta * (-pref_x) / cxx) * inv_slope2;
            if (hz_bias > max_sig_bias) max_sig_bias = hz_bias;
        }
    }

    if (total_var > 1.35 * local_var) {
        int lag = std::clamp(n / 12, 12, 32);
        if (lag < n - 4) {
            double slopes[kHistory];
            int m = 0;
            for (int j = 0; j + lag < n; j++) {
                double dx = dxs[j + lag] - dxs[j];
                if (dx > 0.0) slopes[m++] = (res[j + lag] - res[j]) / dx;
            }
            if (m >= 8) {
                std::nth_element(slopes, slopes + m / 2, slopes + m);
                double struct_bias = std::fabs(slopes[m / 2]) * inv_slope2;
                if (struct_bias > max_sig_bias) max_sig_bias = struct_bias;
            }
        }
    }

    if (hz_err >= 0.0 && 1.5 * max_sig_bias + 3.0 * hz_err <= kVblankMaxError) return true;

    constexpr int kSharp = 8;
    int last_sharp_k = -1;
    if (2 * kSharp < n) {
        double sum_l = 0.0, sum_r = 0.0;
        for (int j = 0; j < kSharp; j++) sum_l += res[j];
        for (int j = kSharp; j < 2 * kSharp; j++) sum_r += res[j];
        double peak_t2 = 0.0;
        int peak_k = -1;
        int peak_end = -1;
        for (int k = kSharp; k <= n - kSharp; k++) {
            double jump = (sum_r - sum_l) / double(kSharp);
            double lt2 = (jump * jump) * double(kSharp) / (2.0 * local_var);
            if (lt2 >= kLocalT2) {
                if (peak_k >= 0 && k > peak_end) {
                    last_sharp_k = peak_k;
                    peak_t2 = 0.0;
                    peak_k = -1;
                }
                if (lt2 > peak_t2) {
                    peak_t2 = lt2;
                    peak_k = k;
                }
                peak_end = k + kSharp;
            }
            if (k < n - kSharp) {
                sum_l += res[k] - res[k - kSharp];
                sum_r += res[k + kSharp] - res[k];
            }
        }
        if (peak_k >= 0) last_sharp_k = peak_k;
    }

    if (last_sharp_k >= kMargin && (best_t2 < kStepT2 || std::abs(last_sharp_k - best_k) > 16)) {
        jump_lo = lo + last_sharp_k;
    } else if (best_t2 >= kStepT2 && best_k >= kMargin) {
        jump_lo = lo + best_k;
    } else if (last_sharp_k >= kMargin) {
        jump_lo = lo + last_sharp_k;
    }
    return false;
}

bool CadenceFit::steady_estimate(VBlankEstimate &out) const {
    out = {};
    if (hist_count_ < 8) return false;
    double t_end = sample_at(hist_count_ - 1).t;
    if (t_end - sample_at(0).t < kVblankSpan) return false;
    int lo = 0;
    for (int iter = 0; iter < 16; iter++) {
        if (hist_count_ - lo < 8 || t_end - sample_at(lo).t < kVblankSpan) return false;
        int jump_lo = -1;
        if (eval_range(lo, hist_count_, out, jump_lo)) return true;
        if (jump_lo <= lo) return false;
        lo = jump_lo;
    }
    return false;
}

bool vblank_estimate(const CadenceFit &fit, VBlankEstimate &out) {
    return fit.steady_estimate(out);
}

bool vblank_rate(const CadenceFit &fit, double &hz) {
    VBlankEstimate est{};
    if (!vblank_estimate(fit, est)) {
        hz = fit.hz();
        return false;
    }
    hz = est.hz;
    return true;
}

bool vblank_matches(double hz, double signal_hz) {
    return hz > 0 && signal_hz > 0 && std::fabs(hz - signal_hz) <= kSignal;
}

bool FrameRun::locked(double vblank_hz, double &hz, double &span, double *restarted) const {
    constexpr int kSettle = 30;
    constexpr double kOnTime = 0.2, kSteady = 0.15, kSteadyShare = 0.9;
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
            if (i > 0 && slots[i] != prev + 1) bad = i;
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

bool early_commit_open(long rounds_decided, int rounds_allowed, int32_t frame, int32_t end) {
    return rounds_decided < rounds_allowed && frame + 1 < end;
}

void prepare_commit(int32_t &frame, int32_t end, int32_t &counted) {
    if (frame < end - 1) frame = end - 1;
    counted = 0;
}

RateWindow monitor_window(bool game_limits, double floor, double ceiling) {
    if (game_limits) return {floor, ceiling};
    return {kAnyDisplayLow, kAnyDisplayHigh};
}

int commit_rounds(bool game_limits, int round_limit) {
    return game_limits && round_limit > 1 ? round_limit : 1;
}

CommitAction decide_commit(bool locked, bool verify, bool verify_logged, bool (*validate)(void *), void *ctx) {
    if (!locked) return CommitAction::Wait;
    if (verify && verify_logged) return CommitAction::Wait;
    if (validate && !validate(ctx)) return CommitAction::Wait;
    return verify ? CommitAction::VerifyLog : CommitAction::Commit;
}

void PresentSync::reset() {
    has_prev_ = false;
    prev_ = {};
    prev_exit_ = 0.0;
}

bool PresentSync::feed(double enter_s, double exit_s, const PresentSample &stats, double vblank_hz) {
    (void)enter_s;
    if (!stats.valid || vblank_hz <= 0) {
        has_prev_ = false;
        return false;
    }
    if (!has_prev_) {
        prev_ = stats;
        prev_exit_ = exit_s;
        has_prev_ = true;
        return false;
    }
    uint32_t dp = stats.present_count - prev_.present_count;
    uint32_t dr = stats.present_refresh - prev_.present_refresh;
    uint32_t ds = stats.sync_refresh - prev_.sync_refresh;
    double dt_sync = stats.sync_qpc_s - prev_.sync_qpc_s;
    double dt_exit = exit_s - prev_exit_;
    prev_ = stats;
    prev_exit_ = exit_s;
    if (dp != 1 || dr != 1) return false;
    double period = 1.0 / vblank_hz;
    if (ds > 0 && (dt_sync <= 0 || std::fabs(dt_sync - double(ds) * period) > 0.002)) return false;
    if (dt_exit < 0.75 * period || dt_exit > 1.25 * period) return false;
    return true;
}

void VBlankPacer::reset() {
    active_ = false;
    has_paced_ = false;
    last_paced_seq_ = 0;
    seen_ = 0;
    slow_streak_ = 0;
    unsynced_fps_ = 0.0;
    win_count_ = 0;
    win_head_ = 0;
}

bool VBlankPacer::observe_present(double enter_s, double exit_s, uint64_t vblank_seq, double vblank_hz, bool display_matches_target) {
    if (!display_matches_target || vblank_hz <= 0) {
        active_ = false;
        slow_streak_ = 0;
        win_count_ = 0;
        return false;
    }
    double dur = std::max(0.0, exit_s - enter_s);
    double period = 1.0 / vblank_hz;
    if (active_) {
        if (dur >= 0.45 * period) {
            if (++slow_streak_ >= 6) {
                active_ = false;
                slow_streak_ = 0;
                win_count_ = 0;
            }
        } else {
            slow_streak_ = 0;
        }
        return active_;
    }
    if (seen_++ < 5) return false;
    win_exit_[win_head_] = exit_s;
    win_dur_[win_head_] = dur;
    win_seq_[win_head_] = vblank_seq;
    win_head_ = (win_head_ + 1) % kWin;
    if (win_count_ < kWin) {
        win_count_++;
        if (win_count_ < kWin) return false;
    }
    int oldest = win_head_;
    double dt_total = exit_s - win_exit_[oldest];
    if (dt_total <= 0) return false;
    double avg_fps = double(kWin - 1) / dt_total;
    int quick = 0;
    for (int i = 0; i < kWin; i++)
        if (win_dur_[i] < 0.002) quick++;
    uint64_t dseq = vblank_seq >= win_seq_[oldest] ? vblank_seq - win_seq_[oldest] : 0;
    if (avg_fps > vblank_hz + 0.8 && quick >= kWin - 2 && dseq < uint64_t(kWin - 1)) {
        active_ = true;
        unsynced_fps_ = avg_fps;
        has_paced_ = true;
        last_paced_seq_ = vblank_seq;
        slow_streak_ = 0;
        return true;
    }
    return false;
}

bool VBlankPacer::should_wait(uint64_t current_vblank_seq, bool display_matches_target) const {
    return active_ && display_matches_target && (!has_paced_ || current_vblank_seq == last_paced_seq_);
}

bool VBlankPacer::note_paced(uint64_t vblank_seq) {
    bool one_step = has_paced_ && vblank_seq == last_paced_seq_ + 1;
    has_paced_ = true;
    last_paced_seq_ = vblank_seq;
    return one_step;
}

bool FrameRun::locked_sync(double vblank_hz, double vblank_origin, double &hz, double &span, double *restarted) const {
    constexpr int kFastSettle = 6;
    constexpr double kOnTime = 0.2, kSteady = 0.15, kSteadyShare = 0.95, kFastSpan = 0.45, kFastLock = 0.03;
    hz = span = 0;
    if (vblank_hz <= 0 || count_ < kFastSettle + 10) return false;
    double period = 1.0 / vblank_hz;
    int start = kFastSettle, n = 0;
    double middle = 0;
    std::vector<double> offs, sorted, slots;
    for (;;) {
        int last_unsync = -1;
        for (int i = start; i < count_; i++)
            if (!synced_[i]) last_unsync = i;
        if (last_unsync >= 0) {
            if (restarted) *restarted = times_[last_unsync] - times_[0];
            start = last_unsync + 1 + kFastSettle;
        }
        n = count_ - start;
        if (n < 10) return false;
        offs.resize(n);
        slots.resize(n);
        for (int i = 0; i < n; i++) offs[i] = (times_[start + i] - vblank_origin) / period;
        sorted.resize(n);
        for (int i = 0; i < n; i++) sorted[i] = offs[i] - std::floor(offs[i] + 0.5);
        std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
        middle = sorted[n / 2];
        int bad = -1;
        double prev = 0;
        for (int i = 0; i < n; i++) {
            slots[i] = std::floor(offs[i] - middle + kOnTime);
            if (i > 0 && slots[i] != prev + 1) bad = i;
            prev = slots[i];
        }
        if (bad < 0) break;
        if (restarted) *restarted = times_[start + bad] - times_[0];
        start += bad + kFastSettle;
    }
    for (int i = 0; i < n; i++) offs[i] -= slots[i];
    sorted = offs;
    std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
    middle = sorted[n / 2];
    double used = 0, sx = 0, st = 0, sxx = 0, sxt = 0;
    double origin = times_[start];
    double slot0 = slots[0];
    for (int i = 0; i < n; i++) {
        if (std::fabs(offs[i] - middle) > kSteady) continue;
        double x = slots[i] - slot0, t = times_[start + i] - origin;
        used++;
        sx += x;
        st += t;
        sxx += x * x;
        sxt += x * t;
    }
    if (used < 10 || used < kSteadyShare * n) return false;
    double spread = sxx - sx * sx / used;
    if (spread <= 0) return false;
    double slope = (sxt - sx * st / used) / spread;
    double intercept = (st - slope * sx) / used;
    if (slope <= 0) return false;
    double squares = 0;
    for (int i = 0; i < n; i++) {
        if (std::fabs(offs[i] - middle) > kSteady) continue;
        double r = times_[start + i] - origin - intercept - slope * (slots[i] - slot0);
        squares += r * r;
    }
    double slope_error = std::sqrt(squares / (used - 2) / spread);
    hz = 1.0 / slope;
    span = times_[count_ - 1] - origin;
    double hz_error = slope_error / (slope * slope);
    return span >= kFastSpan && std::fabs(hz - vblank_hz) + 3.0 * hz_error <= kFastLock;
}

bool FrameRun::steady_round(double game_measured_hz, double &hz, double &span) const {
    constexpr int kSkip = 60;
    constexpr double kMinRoundSpan = 10.0, kMaxErr = 0.015, kMaxAgree = 0.02;
    hz = span = 0;
    if (game_measured_hz <= 1.0 || count_ < kSkip + 120) return false;
    std::vector<double> dts;
    dts.reserve(count_ - kSkip - 1);
    for (int i = kSkip + 1; i < count_; i++) dts.push_back(times_[i] - times_[i - 1]);
    std::nth_element(dts.begin(), dts.begin() + dts.size() / 2, dts.end());
    double med = dts[dts.size() / 2];
    if (med <= 0) return false;
    int last_bad = -1;
    for (int i = kSkip + 1; i < count_; i++) {
        double dt = times_[i] - times_[i - 1];
        if (dt < 0.75 * med || dt > 1.25 * med) last_bad = i;
    }
    int start = last_bad >= 0 ? last_bad + 10 : kSkip;
    int n = count_ - start;
    if (n < 120) return false;
    double origin = times_[start];
    double sx = 0, st = 0, sxx = 0, sxt = 0;
    for (int i = 0; i < n; i++) {
        double x = double(i), t = times_[start + i] - origin;
        sx += x;
        st += t;
        sxx += x * x;
        sxt += x * t;
    }
    double spread = sxx - sx * sx / n;
    if (spread <= 0) return false;
    double slope = (sxt - sx * st / n) / spread;
    double intercept = (st - slope * sx) / n;
    if (slope <= 0) return false;
    double squares = 0;
    for (int i = 0; i < n; i++) {
        double r = times_[start + i] - origin - intercept - slope * double(i);
        squares += r * r;
    }
    double slope_error = std::sqrt(squares / (n - 2) / spread);
    hz = 1.0 / slope;
    span = times_[count_ - 1] - origin;
    double hz_error = slope_error / (slope * slope);
    return span >= kMinRoundSpan && 3.0 * hz_error <= kMaxErr && std::fabs(hz - game_measured_hz) <= kMaxAgree;
}
