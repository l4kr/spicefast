#include "score_wait.h"

#include <cstring>

#include "scan.h"

bool unblock_score_wait(const uint8_t *task, uint8_t *out) {
    Pattern wait;
    if (!parse_pattern(score_wait_pattern, wait) || find_all(task, score_wait_size, wait).size() != 1) return false;
    std::memcpy(out, task, score_wait_size);
    out[14] = 0x07;
    out[26] = 0x90;
    out[27] = 0xE9;
    return true;
}

int64_t SharedDataAge::on_start(int64_t fetched_at, int64_t now, bool scores_downloading) {
    bool current = scores_downloading && arrived_ > 0 && now - arrived_ < shared_data_trusted_for;
    started_with_ = current ? now : fetched_at;
    return started_with_;
}

void SharedDataAge::on_done(int64_t fetched_at) {
    if (fetched_at != started_with_) arrived_ = started_with_ = fetched_at;
}
