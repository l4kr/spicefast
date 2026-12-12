#include "game_id.h"

#include <shlobj.h>

#include <cwchar>

namespace {

struct Known {
    GameKind kind;
    const wchar_t *dll;
    const wchar_t *model;
};

const Known known[] = {
    {GameKind::Vortex, L"soundvoltex.dll", L"KFC"},
    {GameKind::Iidx, L"bm2dx.dll", L"LDJ"},
};

GameKind running = GameKind::Unknown;

const wchar_t *file_part(const wchar_t *path) {
    const wchar_t *name = path;
    for (const wchar_t *c = path; *c; c++)
        if (*c == L'\\' || *c == L'/') name = c + 1;
    return name;
}

}

GameKind game_kind_of(const wchar_t *dll_name) {
    if (!dll_name) return GameKind::Unknown;
    const wchar_t *name = file_part(dll_name);
    for (auto &k : known)
        if (_wcsicmp(name, k.dll) == 0) return k.kind;
    return GameKind::Unknown;
}

const wchar_t *game_model(GameKind kind) {
    for (auto &k : known)
        if (k.kind == kind) return k.model;
    return L"";
}

GameDll find_game_dll() {
    for (auto &k : known) {
        HMODULE m = GetModuleHandleW(k.dll);
        if (m && GetProcAddress(m, "dll_entry_init")) return {k.kind, m, k.dll, k.model};
    }
    return {};
}

GameKind game_in_folder(const std::wstring &dir) {
    std::wstring base = dir;
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
    for (auto &k : known) {
        for (const wchar_t *sub : {L"\\modules\\", L"\\"}) {
            if (GetFileAttributesW((base + sub + k.dll).c_str()) != INVALID_FILE_ATTRIBUTES) return k.kind;
        }
    }
    return GameKind::Unknown;
}

void set_current_game(GameKind kind) { running = kind; }

GameKind current_game() { return running; }

std::wstring cache_root() {
    wchar_t local[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (!n || n >= MAX_PATH) return L".\\spicefast-cache\\";
    return std::wstring(local) + L"\\spicefast\\cache\\";
}

std::wstring game_cache_dir(GameKind kind) {
    std::wstring root = cache_root();
    const wchar_t *model = game_model(kind);
    if (!*model) return root;
    return root + model + L"\\";
}

std::wstring cache_dir() {
    std::wstring dir = game_cache_dir(running);
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}
