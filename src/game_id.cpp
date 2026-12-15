#include "game_id.h"

#include <atomic>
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
    {GameKind::Gitadora, L"gdxg.dll", L"M32"},
};

std::atomic<GameKind> running{GameKind::Unknown};

const wchar_t *file_part(const wchar_t *path) {
    const wchar_t *name = path;
    for (const wchar_t *c = path; *c; c++)
        if (*c == L'\\' || *c == L'/') name = c + 1;
    return name;
}

void ensure_dir(const std::wstring &dir) {
    if (dir.empty()) return;
    for (size_t i = 0; i < dir.size(); i++) {
        if ((dir[i] == L'\\' || dir[i] == L'/') && i > 2) {
            CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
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

void set_current_game(GameKind kind) { running.store(kind, std::memory_order_release); }

GameKind current_game() { return running.load(std::memory_order_acquire); }

std::wstring cache_root() {
    wchar_t local[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    std::wstring dir = (!n || n >= MAX_PATH) ? L".\\spicefast-cache\\" : std::wstring(local) + L"\\spicefast\\cache\\";
    ensure_dir(dir);
    return dir;
}

std::wstring game_cache_dir(GameKind kind) {
    std::wstring root = cache_root();
    const wchar_t *model = game_model(kind);
    if (!*model) return root;
    return root + model + L"\\";
}

std::wstring cache_dir() {
    std::wstring dir = game_cache_dir(current_game());
    ensure_dir(dir);
    return dir;
}
