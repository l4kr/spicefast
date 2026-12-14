#include "hang_report.h"

#include <psapi.h>
#include <tlhelp32.h>

#include <cstdio>

namespace {

constexpr int max_frames = 24;

bool readable(DWORD64 at) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void *>(at), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return at + 8 <= reinterpret_cast<DWORD64>(mbi.BaseAddress) + mbi.RegionSize;
}

PRUNTIME_FUNCTION image_entry(DWORD64 pc, DWORD64 *image) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void *>(pc), &mbi, sizeof(mbi)) || mbi.Type != MEM_IMAGE) return nullptr;
    auto base = reinterpret_cast<DWORD64>(mbi.AllocationBase);
    if (!readable(base)) return nullptr;
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || !readable(base + dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) - 8)) return nullptr;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return nullptr;
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) return nullptr;
    auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    auto table = reinterpret_cast<PRUNTIME_FUNCTION>(base + dir.VirtualAddress);
    size_t lo = 0, hi = dir.Size / sizeof(RUNTIME_FUNCTION);
    auto rva = static_cast<DWORD>(pc - base);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (!readable(reinterpret_cast<DWORD64>(&table[mid]))) return nullptr;
        if (rva < table[mid].BeginAddress) hi = mid;
        else if (rva >= table[mid].EndAddress) lo = mid + 1;
        else {
            *image = base;
            return &table[mid];
        }
    }
    return nullptr;
}

int unwind(CONTEXT &ctx, uintptr_t *out) {
    int n = 0;
    __try {
        while (n < max_frames && ctx.Rip && readable(ctx.Rsp)) {
            out[n++] = static_cast<uintptr_t>(ctx.Rip);
            DWORD64 image = 0;
            auto fn = image_entry(ctx.Rip, &image);
            if (fn) {
                void *handler = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler, &frame, nullptr);
            } else {
                ctx.Rip = *reinterpret_cast<DWORD64 *>(ctx.Rsp);
                ctx.Rsp += 8;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}


}

std::vector<StuckThread> capture_threads(DWORD skip) {
    std::vector<DWORD> ids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{sizeof(te)};
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != skip && te.th32ThreadID != GetCurrentThreadId())
                ids.push_back(te.th32ThreadID);
            te.dwSize = sizeof(te);
        }
        CloseHandle(snap);
    }
    std::vector<StuckThread> out;
    out.reserve(ids.size());
    for (DWORD id : ids) {
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
        if (!h) continue;
        StuckThread t;
        t.id = id;
        uintptr_t frames[max_frames];
        int n = 0;
        if (SuspendThread(h) != DWORD(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx)) n = unwind(ctx, frames);
            ResumeThread(h);
        }
        CloseHandle(h);
        t.frames.assign(frames, frames + n);
        out.push_back(std::move(t));
    }
    return out;
}

std::string frame_name(uintptr_t pc) {
    char buf[MAX_PATH + 32];
    MEMORY_BASIC_INFORMATION mbi;
    wchar_t path[MAX_PATH];
    if (VirtualQuery(reinterpret_cast<void *>(pc), &mbi, sizeof(mbi)) && mbi.Type == MEM_IMAGE &&
        K32GetMappedFileNameW(GetCurrentProcess(), mbi.AllocationBase, path, MAX_PATH)) {
        const wchar_t *file = path;
        for (const wchar_t *c = path; *c; c++)
            if (*c == L'\\' || *c == L'/') file = c + 1;
        std::snprintf(buf, sizeof(buf), "%ls+0x%llx", file, static_cast<unsigned long long>(pc - reinterpret_cast<uintptr_t>(mbi.AllocationBase)));
    } else {
        std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(pc));
    }
    return buf;
}

std::string hang_line(const StuckThread &thread, bool main) {
    char head[160];
    std::snprintf(head, sizeof(head), "thread %lu%s:", thread.id, main ? " (main)" : "");
    std::string line = head;
    for (size_t i = 0; i < thread.frames.size(); i++) line += (i ? " < " : " ") + frame_name(thread.frames[i]);
    if (thread.frames.empty()) line += " (no stack)";
    return line;
}
