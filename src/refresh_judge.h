#pragma once

#include <cstdint>
#include <string>

double refresh_hz(uint32_t numerator, uint32_t denominator);

class RefreshJudge {
public:
    enum State { Pending, Exact, Stock };
    explicit RefreshJudge(double target_hz);
    State feed(double seconds);
    State state() const { return state_; }
    int frames() const { return frames_; }
    double target() const { return target_; }
    double measured() const { return measured_; }

private:
    double target_;
    State state_;
    int frames_ = 0;
    int tries_ = 0;
    double last_ = 0;
    double measured_ = 0;
    int count_ = 0;
    int counted_ = 0;
    double first_ = 0;
    double intervals_[60] = {};
};

struct VBlankEstimate {
    double hz = 0.0;
    double origin = 0.0;
    double span = 0.0;
    double hz_error = 0.0;
};

class CadenceFit {
public:
    void feed(double seconds);
    double hz() const;
    double hz_error() const;
    double span() const;
    int dropped() const { return dropped_; }
    bool phase_line(double &origin, double &period) const;
    bool steady_estimate(VBlankEstimate &out) const;

private:
    struct Sample {
        double beat;
        double t;
    };
    static constexpr int kHistory = 2048;
    void restart(double seconds);
    Sample sample_at(int i) const;
    bool eval_range(int lo, int hi, VBlankEstimate &out, int &jump_lo) const;
    double period_ = 0;
    double first_ = 0;
    double last_ = 0;
    long long beat_ = 0;
    int dropped_ = 0;
    int off_run_ = 0;
    int rejected_ = 0;
    int points_ = 0;
    double mean_n_ = 0, mean_t_ = 0, cxx_ = 0, cxt_ = 0, ctt_ = 0;
    double rough_[24] = {};
    bool line(double &intercept, double &slope) const;
    int rough_count_ = 0;
    Sample history_[kHistory] = {};
    int hist_head_ = 0;
    int hist_count_ = 0;
};

bool vblank_estimate(const CadenceFit &fit, VBlankEstimate &out);
bool vblank_rate(const CadenceFit &fit, double &hz);
bool vblank_matches(double hz, double signal_hz);
bool early_commit_open(long rounds_decided, int rounds_allowed, int32_t frame, int32_t end);
void prepare_commit(int32_t &frame, int32_t end, int32_t &counted);

struct RateWindow {
    double lo = 0.0;
    double hi = 0.0;
    bool contains(double hz) const { return hz >= lo && hz <= hi; }
};
RateWindow monitor_window(bool game_limits, double floor, double ceiling);
int commit_rounds(bool game_limits, int round_limit);

enum class CommitAction { Wait, VerifyLog, Commit };
CommitAction decide_commit(bool locked, bool verify, bool verify_logged, bool (*validate)(void *), void *ctx);

struct PresentSample {
    uint32_t present_count = 0;
    uint32_t present_refresh = 0;
    uint32_t sync_refresh = 0;
    double sync_qpc_s = 0.0;
    bool valid = false;
};

class PresentSync {
public:
    void reset();
    bool feed(double enter_s, double exit_s, const PresentSample &stats, double vblank_hz);

private:
    bool has_prev_ = false;
    PresentSample prev_{};
    double prev_exit_ = 0.0;
};

class VBlankPacer {
public:
    void reset();
    bool active() const { return active_; }
    double unsynced_fps() const { return unsynced_fps_; }
    bool observe_present(double enter_s, double exit_s, uint64_t vblank_seq, double vblank_hz, bool display_matches_target);
    bool should_wait(uint64_t current_vblank_seq, bool display_matches_target) const;
    bool note_paced(uint64_t vblank_seq);

private:
    static constexpr int kWin = 24;
    bool active_ = false;
    bool has_paced_ = false;
    uint64_t last_paced_seq_ = 0;
    int seen_ = 0;
    int slow_streak_ = 0;
    double unsynced_fps_ = 0.0;
    double win_exit_[kWin] = {};
    double win_dur_[kWin] = {};
    uint64_t win_seq_[kWin] = {};
    int win_count_ = 0;
    int win_head_ = 0;
};

class FrameRun {
public:
    void clear() { count_ = 0; }
    void feed(double seconds) { feed_sync(seconds, false); }
    void feed_sync(double seconds, bool synced) {
        if (count_ < kCap) {
            times_[count_] = seconds;
            synced_[count_] = synced ? 1 : 0;
            count_++;
        }
    }
    int count() const { return count_; }
    bool locked(double vblank_hz, double &hz, double &span, double *restarted = nullptr) const;
    bool locked_sync(double vblank_hz, double vblank_origin, double &hz, double &span, double *restarted = nullptr) const;
    bool steady_round(double game_measured_hz, double &hz, double &span) const;

private:
    static constexpr int kCap = 4096;
    double times_[kCap];
    uint8_t synced_[kCap];
    int count_ = 0;
};
