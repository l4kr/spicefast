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

class CadenceFit {
public:
    void feed(double seconds);
    double hz() const;
    double span() const;
    int dropped() const { return dropped_; }

private:
    void restart(double seconds);
    double period_ = 0;
    double first_ = 0;
    double last_ = 0;
    long long beat_ = 0;
    int dropped_ = 0;
    int off_run_ = 0;
    int rejected_ = 0;
    int points_ = 0;
    double sn_ = 0, st_ = 0, snn_ = 0, snt_ = 0;
    double rough_[64] = {};
    bool line(double &intercept, double &slope) const;
    int rough_count_ = 0;
};

bool vblank_rate(const CadenceFit &fit, double &hz);
bool vblank_matches(double hz, double signal_hz);

class FrameRun {
public:
    void clear() { count_ = 0; }
    void feed(double seconds) {
        if (count_ < kCap) times_[count_++] = seconds;
    }
    int count() const { return count_; }
    bool locked(double vblank_hz, double &hz, double &span, double *restarted = nullptr) const;

private:
    static constexpr int kCap = 4096;
    double times_[kCap];
    int count_ = 0;
};
