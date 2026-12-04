#include <windows.h>

#include "launch_args.h"

static std::wstring trimmed(std::wstring path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    return path;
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
