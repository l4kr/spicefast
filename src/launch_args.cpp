#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <string>
#include <vector>

#include "launch_args.h"

static std::wstring trimmed(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
}

static bool is_utility_flag(const wchar_t *arg) {
    if (!arg || arg[0] != L'-') return false;
    while (*arg == L'-') arg++;
    return _wcsicmp(arg, L"cfg") == 0;
}

std::wstring hook_arg(const std::wstring &dll, const std::wstring &spice_dir) {
    auto cut = dll.find_last_of(L"\\/");
    std::wstring folder = cut == std::wstring::npos ? L"" : dll.substr(0, cut);
    std::wstring name = cut == std::wstring::npos ? dll : dll.substr(cut + 1);
    if (_wcsicmp(trimmed(folder).c_str(), trimmed(spice_dir).c_str()) == 0 && name.find(L' ') == std::wstring::npos) return name;
    if (dll.find(L' ') == std::wstring::npos) return dll;
    wchar_t buf[MAX_PATH];
    DWORD n = GetShortPathNameW(dll.c_str(), buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    std::wstring shortened(buf, n);
    return shortened.find(L' ') == std::wstring::npos ? shortened : L"";
}

bool is_utility_launch(int argc, const wchar_t *const *argv, int first) {
    for (int i = first; i < argc; i++) {
        if (is_utility_flag(argv[i])) return true;
    }
    return false;
}

bool is_utility_cmdline(const wchar_t *cmdline) {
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
        if (index > 0 && is_utility_flag(token.c_str())) return true;
        index++;
    }
    return false;
}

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
