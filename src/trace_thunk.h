#pragma once

constexpr int trace_thunk_slots = 48;

extern "C" void *trace_orig[trace_thunk_slots];
extern "C" void *trace_thunk_table[trace_thunk_slots];
extern "C" void trace_record(int slot);

inline void *trace_thunk(int slot) { return slot >= 0 && slot < trace_thunk_slots ? trace_thunk_table[slot] : nullptr; }
