#pragma once
#include <cstdint>

void mfcache_enter(uint64_t hash, uint32_t size);
void mfcache_leave();
void mfcache_report();
void mfcache_boot_finished();
void mfcache_defer_writes();
