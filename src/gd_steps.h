#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

struct GdLimiter {
    const uint8_t *clock = nullptr;
    const uint8_t *cap = nullptr;
    const uint8_t *present = nullptr;
};

constexpr size_t gd_no_table = size_t(-1);
GdLimiter gd_frame_limiter(const uint8_t *text, size_t size);
const uint8_t *gd_foreign_pacer(const uint8_t *cap);
size_t gd_step_table(const std::vector<int> &ids);
size_t gd_title_step(const std::vector<int> &ids);
size_t gd_scene_table(const std::vector<int> &ids);
bool gd_present_due(int64_t now, int64_t last, int64_t freq);
bool gd_keep_stepping(uint64_t result, int runs, int64_t elapsed, int64_t freq);
bool gd_skipped_at_boot(int id);
bool gd_title_repeat(int32_t wipe_before, int32_t wipe_after, int32_t state);
bool gd_backup_notice(int32_t state);
bool gd_title_shown(uint64_t result, int32_t wipe, int64_t since_title, int64_t freq);
bool gd_ends_boot(int id);
bool gd_boot_overdue(double uptime);
bool gd_test_gate(int id);
bool gd_bank_pause(bool booting, bool read_chunk, bool passed_finished);
