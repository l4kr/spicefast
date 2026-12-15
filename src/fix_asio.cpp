#include <windows.h>

#include <cstring>

#include "fixes.h"

namespace {

using LowerFn = DWORD(WINAPI *)(LPSTR, DWORD);
using OpenKeyFn = LONG(WINAPI *)(HKEY, LPCSTR, PHKEY);
using EnumKeyFn = LONG(WINAPI *)(HKEY, DWORD, LPSTR, DWORD);
using CloseKeyFn = LONG(WINAPI *)(HKEY);

LowerFn lower_real = nullptr;
OpenKeyFn open_real = nullptr;
EnumKeyFn enum_real = nullptr;
CloseKeyFn close_real = nullptr;

thread_local char pending_clsid[64];
thread_local bool have_clsid = false;
thread_local HKEY pending_key = nullptr;
thread_local HKEY injected_key = nullptr;
thread_local char injected_clsid[64];
thread_local bool injected_seen = false;

bool looks_like_clsid(const char *s, DWORD len) {
    if (!s || len != 38 || s[0] != '{' || s[37] != '}') return false;
    return s[9] == '-' && s[14] == '-' && s[19] == '-' && s[24] == '-';
}

DWORD WINAPI lower_hook(LPSTR text, DWORD len) {
    DWORD r = lower_real(text, len);
    if (looks_like_clsid(text, len)) {
        std::memcpy(pending_clsid, text, 38);
        pending_clsid[38] = 0;
        have_clsid = true;
        pending_key = nullptr;
    }
    return r;
}

LONG WINAPI close_hook(HKEY hKey) {
    if (hKey && hKey == pending_key) pending_key = nullptr;
    if (hKey && hKey == injected_key) {
        injected_key = nullptr;
        injected_seen = false;
    }
    return close_real(hKey);
}

LONG WINAPI open_hook(HKEY hKey, LPCSTR subKey, PHKEY result) {
    LONG r = open_real(hKey, subKey, result);
    if (r == ERROR_SUCCESS && have_clsid && hKey == HKEY_CLASSES_ROOT && subKey && _stricmp(subKey, "clsid") == 0 && result) {
        pending_key = *result;
        injected_key = nullptr;
        injected_seen = false;
    } else {
        if (have_clsid && hKey != pending_key) pending_key = nullptr;
        if (r == ERROR_SUCCESS && result && *result == injected_key) {
            injected_key = nullptr;
            injected_seen = false;
        }
    }
    return r;
}

LONG WINAPI enum_hook(HKEY hKey, DWORD index, LPSTR name, DWORD size) {
    if (index == 0) {
        if (hKey && hKey == injected_key) {
            injected_key = nullptr;
            injected_seen = false;
        }
        if (have_clsid && hKey && hKey == pending_key && name && size > 38) {
            have_clsid = false;
            pending_key = nullptr;
            HKEY probe = nullptr;
            LONG r = RegOpenKeyExA(hKey, pending_clsid, 0, KEY_READ, &probe);
            if (r == ERROR_SUCCESS) {
                RegCloseKey(probe);
                std::memcpy(name, pending_clsid, 39);
                std::memcpy(injected_clsid, pending_clsid, 39);
                injected_key = hKey;
                injected_seen = false;
                return ERROR_SUCCESS;
            }
            if (r == ERROR_FILE_NOT_FOUND) return ERROR_NO_MORE_ITEMS;
        }
    }
    if (hKey && hKey == injected_key && index > 0) {
        DWORD real_idx = index - 1 + (injected_seen ? 1u : 0u);
        LONG r = enum_real(hKey, real_idx, name, size);
        if (r == ERROR_SUCCESS && !injected_seen && name && _stricmp(name, injected_clsid) == 0) {
            injected_seen = true;
            r = enum_real(hKey, real_idx + 1, name, size);
        }
        if (r != ERROR_SUCCESS) {
            injected_key = nullptr;
            injected_seen = false;
        }
        return r;
    }
    return enum_real(hKey, index, name, size);
}

bool apply(const Module &game) {
    void **lower_slot = find_iat_slot(game, "USER32.dll", "CharLowerBuffA");
    void **open_slot = find_iat_slot(game, "ADVAPI32.dll", "RegOpenKeyA");
    void **enum_slot = find_iat_slot(game, "ADVAPI32.dll", "RegEnumKeyA");
    void **close_slot = find_iat_slot(game, "ADVAPI32.dll", "RegCloseKey");
    if (!lower_slot || !open_slot || !enum_slot) return hook("asio driver lookup", nullptr, nullptr, nullptr);
    bool ok = patch_iat(lower_slot, reinterpret_cast<void *>(&lower_hook), reinterpret_cast<void **>(&lower_real)) &&
              patch_iat(open_slot, reinterpret_cast<void *>(&open_hook), reinterpret_cast<void **>(&open_real)) &&
              patch_iat(enum_slot, reinterpret_cast<void *>(&enum_hook), reinterpret_cast<void **>(&enum_real));
    if (ok && close_slot) patch_iat(close_slot, reinterpret_cast<void *>(&close_hook), reinterpret_cast<void **>(&close_real));
    return ok;
}

}

Fix fix_asio() { return {"open the ASIO driver's class directly instead of walking every registered class", apply}; }
