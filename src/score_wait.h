#pragma once
#include <cstddef>
#include <cstdint>

constexpr size_t score_wait_size = 33;
constexpr const char *score_wait_pattern = "83 B9 80 00 00 00 00 75 0D 83 79 18 00 75 11 C7 41 18 01 00 00 00 83 79 18 00 0F 84 ?? ?? ?? ?? C3";
bool unblock_score_wait(const uint8_t *task, uint8_t *out);

constexpr int64_t shared_data_stale_after = 60'000'000'000;
constexpr int64_t shared_data_trusted_for = 300'000'000'000;

class SharedDataAge {
public:
    int64_t on_start(int64_t fetched_at, int64_t now, bool scores_downloading);
    void on_done(int64_t fetched_at);

private:
    int64_t started_with_ = 0;
    int64_t arrived_ = 0;
};
