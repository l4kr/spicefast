#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "game_id.h"

struct Module {
    HMODULE handle;
    const uint8_t *base;
    const uint8_t *text;
    size_t text_size;
    const uint8_t *rdata;
    size_t rdata_size;
};

struct Fix {
    const char *name;
    bool (*apply)(const Module &game);
    const char *key = nullptr;
};

bool fb_off(const char *key);

void fb_log(int level, const char *fmt, ...);
Module load_module(const wchar_t *name);
const uint8_t *find_cstring(const Module &m, const char *s);
std::vector<const uint8_t *> find_rip_refs(const Module &m, const uint8_t *target);
bool in_text(const Module &m, const uint8_t *p, size_t len);
bool in_rdata(const Module &m, const uint8_t *p, size_t len);
bool function_of(const uint8_t *p, const uint8_t *&begin, size_t &len);
bool spice_emulated_handle(HANDLE h);
bool function_span(const uint8_t *p, const uint8_t *&begin, size_t &len);
const char *iat_slot_dll(const Module &m, void **slot);
void **find_iat_slot(const Module &m, const char *dll, const char *func);
bool patch_iat(void **slot, void *fn, void **original);
bool hook(const char *what, const void *target, void *detour, void **original);
bool patch_bytes(const char *what, const uint8_t *at, const void *bytes, size_t len);
bool is_entry(const uint8_t *fn);
uint8_t *near_alloc(const void *target, size_t size);
uint8_t *near_jump(const void *from, const void *to);
bool redirect_call(const char *what, const uint8_t *call, const void *to);
bool redirect_call6(const char *what, const uint8_t *site, const void *to);
const uint8_t *warning_ready_callback(const Module &game);
std::vector<Fix> fixes_for(GameKind kind);

extern bool g_dry_run;
extern std::vector<std::pair<std::string, const void *>> g_planned;
void install();
void install_spice_side();
void hold_hook_room();
void release_hook_room();
void install_late_hook();
void relay_console();
void sound_boot_finished();
void sound_prefetch_start();
void boot_files_early(const std::wstring &root);
void boot_files_finished();
void read_ahead_early(const std::wstring &root);
void read_ahead_finished();
void charts_preload_start();
void boot_incomplete();
bool boot_was_incomplete();
void charts_finished();
void font_prep_early(const std::wstring &root);
void fonts_finished();
void outline_preload_start();
void outline_report();
void lz_report();
void adpcm_report();
void atlas_pack_report();
void glyph_preload_start();
void glyph_flush();
void glyph_fonts_changed();
void gd_cache_report();
void gd_cache_flush();
void glyph_report();
uint64_t font_epoch();
void outline_flush();
void splash_start();
void splash_finish();
void splash_art_go();
void splash_abort();
bool splash_closed_early();
void report_stall(const char *why);
void report_stall_now();
void splash_caching(const char *what);
void splash_monitor(double hz, double done, bool measuring);
void monitor_vblanks_early();
void monitor_reset_sync();
void iidx_pace_pause(bool pause);
void iidx_pace_stop();
bool iidx_pace_hooks_ready();
void sdvx_pace_stop();
bool sdvx_boot_end_hooked();
void sdvx_loader_boot_abort();
void sdvx_pump_main();
void wave_preload_start();
void propcache_prefetch_start();
void propcache_boot_finished();
void trace_install(const Module &game);
void trace_flush();
void start_tsc_early();
void gd_afp_early();
void gd_drive_early();
void gd_drive_early_if_known();
void gd_give_up_boot();
void install_tsc();
class LzPrefetch;
LzPrefetch *lz_prefetch();
void lz_prefetch_early(const std::wstring &root, GameKind kind);
void lz_prefetch_boot_finished();
void group_preload_boot_finished();
void online_update_finished();
void waveasync_boot_finished();
bool wait_online_update(unsigned ms);
const uint8_t *find_sleep_100(const Module &m, const uint8_t *fn, size_t len);
const uint8_t *find_tsc_calibration(const Module &avs, void ***slot);
const uint8_t *find_inline_calibration(const Module &avs, const uint8_t **resume);
const uint8_t *find_heap_clear(const Module &avs);
void **find_device_slot(const Module &game);
const void *monitor_mode_switch(uint8_t &offset, int32_t &mode);
