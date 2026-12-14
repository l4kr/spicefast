#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

struct StuckThread {
    DWORD id = 0;
    std::vector<uintptr_t> frames;
};

std::vector<StuckThread> capture_threads(DWORD skip);
std::string frame_name(uintptr_t pc);
std::string hang_line(const StuckThread &thread, bool main);
