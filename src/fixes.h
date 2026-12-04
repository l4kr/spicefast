#pragma once
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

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
};

void fb_log(int level, const char *fmt, ...);
Module load_module(const wchar_t *name);
const uint8_t *find_cstring(const Module &m, const char *s);
std::vector<const uint8_t *> find_rip_refs(const Module &m, const uint8_t *target);
bool in_text(const Module &m, const uint8_t *p, size_t len);
bool in_rdata(const Module &m, const uint8_t *p, size_t len);
bool function_of(const uint8_t *p, const uint8_t *&begin, size_t &len);
const char *iat_slot_dll(const Module &m, void **slot);
void **find_iat_slot(const Module &m, const char *dll, const char *func);
bool patch_iat(void **slot, void *fn, void **original);
bool hook(const char *what, const void *target, void *detour, void **original);
bool patch_bytes(const char *what, const uint8_t *at, const void *bytes, size_t len);
bool is_entry(const uint8_t *fn);
uint8_t *near_alloc(const void *target, size_t size);
bool redirect_call(const char *what, const uint8_t *call, const void *to);
const uint8_t *warning_ready_callback(const Module &game);
std::vector<Fix> all_fixes();

extern bool g_dry_run;
extern std::vector<std::pair<std::string, const void *>> g_planned;
void install();
void install_spice_side();
void sound_boot_finished();
void lz_report();
void glyph_flush();
void glyph_report();
uint64_t font_epoch();
void outline_flush();
void splash_start();
void splash_finish();
void splash_abort();
void splash_caching(const char *what);
void trace_install(const Module &game);
void install_tsc();
class LzPrefetch;
LzPrefetch *lz_prefetch();
void lz_prefetch_boot_finished();
void group_preload_boot_finished();
void online_update_finished();
bool wait_online_update(unsigned ms);
void skip_spice_boot_sleep();
const uint8_t *find_sleep_100(const Module &m, const uint8_t *fn, size_t len);
const uint8_t *find_tsc_calibration(const Module &avs, void ***slot);
const uint8_t *find_heap_clear(const Module &avs);
