#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>

#include "fixes.h"
#include "scan.h"
#include "score_wait.h"
#include "spicesdk.h"

struct ServerJobs {
    void *vtable;
    int32_t shared_state;
    int32_t pad;
    int64_t shared_fetched_at;
    int32_t score_state;
    uint8_t rest[0x64];
    int32_t job_frames;
};
static_assert(offsetof(ServerJobs, score_state) == 0x18 && offsetof(ServerJobs, job_frames) == 0x80);

using SharedJobFn = void(__fastcall *)(ServerJobs *);
static SharedJobFn shared_job_orig = nullptr;
static SharedDataAge age;
static std::atomic<bool> logged{false};

static void __fastcall shared_job_hook(ServerJobs *jobs) {
    if (jobs->shared_state == 0) {
        if (jobs->job_frames == 0) {
            int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            int64_t before = jobs->shared_fetched_at;
            jobs->shared_fetched_at = age.on_start(before, now, jobs->score_state != 0);
            if (jobs->shared_fetched_at != before && !logged.exchange(true)) {
                fb_log(SPICE_SDK_LOG_LEVEL_INFO, "scores still downloading, reusing the server data fetched moments ago");
            }
        } else {
            age.on_done(jobs->shared_fetched_at);
        }
    }
    shared_job_orig(jobs);
}

static bool apply(const Module &game) {
    Pattern wait, shared;
    parse_pattern(score_wait_pattern, wait);
    parse_pattern("83 B9 80 00 00 00 00 75 0D 83 79 08 00 75 11 C7 41 08 01 00 00 00 83 79 08 00 0F 84 ?? ?? ?? ?? C3", shared);
    auto task = find_unique(game.text, game.text_size, wait);
    auto next_job = task ? rel32_target(task + 26, 2, 6) : nullptr;
    uint8_t code[score_wait_size];
    if (!next_job || !in_text(game, next_job, 5) || std::memcmp(next_job, "\x48\x83\x79\x38\x00", 5) != 0 || !unblock_score_wait(task, code)) {
        return patch_bytes("score download", nullptr, nullptr, 0);
    }
    auto job = find_unique(game.text, game.text_size, shared);
    if (!job || rel32_target(job + 26, 2, 6) != next_job) {
        return hook("shared server data", nullptr, nullptr, nullptr);
    }
    return hook("shared server data", job, reinterpret_cast<void *>(shared_job_hook), reinterpret_cast<void **>(&shared_job_orig)) &&
           patch_bytes("score download", task, code, sizeof(code));
}

Fix fix_scores() { return {"open the title screen while server scores still download", apply}; }
