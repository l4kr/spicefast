#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <initializer_list>
#include <string>
#include <vector>

#include "launch_args.h"

static std::wstring trimmed(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
}

static bool is_flag(const wchar_t *arg, std::initializer_list<const wchar_t *> names) {
    if (!arg || arg[0] != L'-') return false;
    while (*arg == L'-') arg++;
    for (auto name : names)
        if (_wcsicmp(arg, name) == 0) return true;
    return false;
}

static bool has_flag(const wchar_t *cmdline, std::initializer_list<const wchar_t *> names) {
    if (!cmdline) return false;
    const wchar_t *p = cmdline;
    int index = 0;
    while (*p) {
        while (*p == L' ' || *p == L'\t') p++;
        if (!*p) break;
        std::wstring token;
        bool in_quotes = false;
        while (*p && (in_quotes || (*p != L' ' && *p != L'\t'))) {
            if (*p == L'"') {
                in_quotes = !in_quotes;
                p++;
                continue;
            }
            token += *p++;
        }
        if (index > 0 && is_flag(token.c_str(), names)) return true;
        index++;
    }
    return false;
}

bool is_utility_cmdline(const wchar_t *cmdline) { return has_flag(cmdline, {L"cfg"}); }

bool warm_up_safe(const wchar_t *cmdline, bool unisintr) { return !unisintr && !has_flag(cmdline, {L"pebprint", L"automap", L"netdump"}); }

std::wstring instance_lock_name(const std::wstring &spice_path) {
    std::wstring full = spice_path;
    DWORD needed = GetFullPathNameW(spice_path.c_str(), 0, nullptr, nullptr);
    if (needed > 0) {
        std::vector<wchar_t> buf(needed + 1);
        DWORD got = GetFullPathNameW(spice_path.c_str(), needed + 1, buf.data(), nullptr);
        if (got > 0 && got <= needed) full.assign(buf.data(), got);
    }
    full = trimmed(full);
    for (wchar_t &c : full) {
        if (c == L'/') c = L'\\';
        else c = static_cast<wchar_t>(towlower(c));
    }
    uint64_t h = 14695981039346656037ull;
    for (wchar_t c : full) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ull;
    }
    wchar_t out[64];
    swprintf(out, 64, L"Local\\spicefast-run-%016llx", static_cast<unsigned long long>(h));
    return out;
}
