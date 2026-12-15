#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>

class PreparedMemory {
public:
    HANDLE start(size_t bytes, bool suspended = false) {
        if (mem_ || !bytes) return nullptr;
        auto mem = static_cast<uint8_t *>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!mem) return nullptr;
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready_) {
            VirtualFree(mem, 0, MEM_RELEASE);
            return nullptr;
        }
        bytes_ = bytes;
        refs_ = 2;
        base_ = mem;
        mem_ = mem;
        HANDLE t = CreateThread(nullptr, 0, touch, this, suspended ? CREATE_SUSPENDED : 0, nullptr);
        if (t) return t;
        mem_ = nullptr;
        VirtualFree(mem, 0, MEM_RELEASE);
        CloseHandle(ready_);
        ready_ = nullptr;
        return nullptr;
    }

    uint8_t *take(size_t bytes) {
        if (!mem_ || bytes != bytes_) return nullptr;
        auto mem = static_cast<uint8_t *>(InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&mem_), nullptr));
        if (mem) WaitForSingleObject(ready_, INFINITE);
        return mem;
    }

    void drop() {
        auto mem = static_cast<uint8_t *>(InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&mem_), nullptr));
        if (mem && InterlockedDecrement(&refs_) == 0) VirtualFree(mem, 0, MEM_RELEASE);
    }

private:
    static DWORD WINAPI touch(void *arg) {
        auto self = static_cast<PreparedMemory *>(arg);
        auto p = static_cast<volatile uint8_t *>(self->base_);
        for (size_t i = 0; i < self->bytes_; i += 4096) p[i] = 0;
        if (InterlockedDecrement(&self->refs_) == 0) VirtualFree(self->base_, 0, MEM_RELEASE);
        else SetEvent(self->ready_);
        return 0;
    }

    uint8_t *volatile mem_ = nullptr;
    uint8_t *base_ = nullptr;
    size_t bytes_ = 0;
    volatile LONG refs_ = 0;
    HANDLE ready_ = nullptr;
};
