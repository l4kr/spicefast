#include <windows.h>

#include <atomic>
#include <cstring>

#include "drive_ahead.h"
#include "fixes.h"
#include "game_id.h"
#include "spicesdk.h"

namespace {

constexpr DWORD kSmartRead = 0x7c088;

std::vector<uint8_t> smart_query() {
    std::vector<uint8_t> in(0x21, 0);
    DWORD size = 0x200;
    std::memcpy(in.data(), &size, 4);
    in[4] = 0xD0;
    in[7] = 0x4F;
    in[8] = 0xC2;
    in[9] = 0xA0;
    in[10] = 0xB0;
    return in;
}

DriveAhead &ahead() {
    static DriveAhead a("\\\\.\\PhysicalDrive0", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, kSmartRead, smart_query(), 0x210);
    return a;
}

DriveApi direct{CreateFileA, DeviceIoControl, CloseHandle};
DriveApi real = direct;
std::atomic<bool> started{false};

DWORD WINAPI read_drive(void *) {
    ahead().read(direct);
    return 0;
}

std::wstring marker() { return game_cache_dir(GameKind::Gitadora) + L"drive-health.txt"; }

HANDLE WINAPI open_hook(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition, DWORD flags, HANDLE tmpl) {
    HANDLE h = ahead().open(real, path, access, share, sa, disposition, flags, tmpl);
    static std::atomic<bool> told{false};
    if (ahead().waited_long() && !told.exchange(true)) {
        DWORD e = GetLastError();
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "drive health: the game waited on the drive, read ahead since spicefast loaded");
        SetLastError(e);
    }
    return h;
}

BOOL WINAPI ioctl_hook(HANDLE h, DWORD code, LPVOID in, DWORD in_size, LPVOID out, DWORD out_size, LPDWORD got, LPOVERLAPPED ov) {
    return ahead().ioctl(real, h, code, in, in_size, out, out_size, got, ov);
}

BOOL WINAPI close_hook(HANDLE h) { return ahead().close(real, h); }

const uint8_t *call_through(const uint8_t *begin, size_t len, void **slot) {
    const uint8_t *found = nullptr;
    for (size_t i = 0; i + 6 <= len; i++) {
        if (begin[i] != 0xFF || begin[i + 1] != 0x15) continue;
        int32_t disp;
        std::memcpy(&disp, begin + i + 2, 4);
        if (begin + i + 6 + disp != reinterpret_cast<const uint8_t *>(slot)) continue;
        if (found) return nullptr;
        found = begin + i;
    }
    return found;
}

bool has_bytes(const uint8_t *begin, size_t len, const uint8_t *bytes, size_t n) {
    for (size_t i = 0; i + n <= len; i++)
        if (std::memcmp(begin + i, bytes, n) == 0) return true;
    return false;
}

struct Sites {
    const uint8_t *open = nullptr, *ioctl = nullptr, *close = nullptr;
};

bool smart_read_sites(const Module &game, const uint8_t *ref, Sites &out) {
    const uint8_t *begin = nullptr;
    size_t len = 0;
    if (!function_span(ref, begin, len)) return false;
    const uint8_t smart_code[] = {0xBA, 0x88, 0xC0, 0x07, 0x00};
    if (!has_bytes(begin, len, smart_code, sizeof(smart_code))) return false;
    out.open = call_through(begin, len, find_iat_slot(game, "KERNEL32.dll", "CreateFileA"));
    out.ioctl = call_through(begin, len, find_iat_slot(game, "KERNEL32.dll", "DeviceIoControl"));
    out.close = call_through(begin, len, find_iat_slot(game, "KERNEL32.dll", "CloseHandle"));
    return out.open && out.ioctl && out.close && out.open < out.ioctl && out.ioctl < out.close;
}

bool apply(const Module &game) {
    const char *what = "drive health read ahead";
    Sites sites;
    int found = 0;
    for (auto ref : find_rip_refs(game, find_cstring(game, "\\\\.\\PhysicalDrive%d"))) {
        Sites s;
        if (!smart_read_sites(game, ref, s)) continue;
        if (found && s.open == sites.open) continue;
        sites = s;
        found++;
    }
    if (found != 1) {
        if (!g_dry_run) DeleteFileW(marker().c_str());
        return redirect_call6(what, nullptr, nullptr);
    }
    auto open_at = sites.open, ioctl_at = sites.ioctl, close_at = sites.close;
    if (!g_dry_run) {
        real.open = reinterpret_cast<decltype(real.open)>(*find_iat_slot(game, "KERNEL32.dll", "CreateFileA"));
        real.ioctl = reinterpret_cast<decltype(real.ioctl)>(*find_iat_slot(game, "KERNEL32.dll", "DeviceIoControl"));
        real.close = reinterpret_cast<decltype(real.close)>(*find_iat_slot(game, "KERNEL32.dll", "CloseHandle"));
    }
    bool on = redirect_call6(what, close_at, reinterpret_cast<const void *>(close_hook)) &&
              redirect_call6(what, ioctl_at, reinterpret_cast<const void *>(ioctl_hook)) &&
              redirect_call6(what, open_at, reinterpret_cast<const void *>(open_hook));
    if (!g_dry_run && on) {
        gd_drive_early();
        HANDLE m = CreateFileW(marker().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (m != INVALID_HANDLE_VALUE) CloseHandle(m);
    } else if (!g_dry_run) {
        DeleteFileW(marker().c_str());
    }
    return on;
}

}

void gd_drive_early_if_known() {
    if (GetFileAttributesW(marker().c_str()) != INVALID_FILE_ATTRIBUTES) gd_drive_early();
}

void gd_drive_early() {
    if (started.exchange(true)) return;
    if (HANDLE t = CreateThread(nullptr, 0, read_drive, nullptr, 0, nullptr)) CloseHandle(t);
    else ahead().abandon();
}

Fix fix_gddrive() { return {"read the drive health ahead of the game", apply}; }
