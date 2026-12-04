#include <windows.h>

#include "cache_prune.h"

size_t prune_dir(const std::wstring &dir, const std::wstring &ext, const std::set<std::wstring> &keep) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"*" + ext).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    size_t removed = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        if (name.size() < ext.size() || _wcsicmp(name.c_str() + name.size() - ext.size(), ext.c_str()) != 0) continue;
        if (keep.count(name)) continue;
        if (DeleteFileW((dir + name).c_str())) removed++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return removed;
}
