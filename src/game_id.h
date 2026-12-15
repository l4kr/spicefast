#pragma once

#include <windows.h>

#include <string>

enum class GameKind { Unknown, Vortex, Iidx, Gitadora };

struct GameDll {
    GameKind kind = GameKind::Unknown;
    HMODULE module = nullptr;
    const wchar_t *dll = nullptr;
    const wchar_t *model = nullptr;
};

GameKind game_kind_of(const wchar_t *dll_name);
const wchar_t *game_model(GameKind kind);
GameDll find_game_dll();
GameKind game_in_folder(const std::wstring &dir);
void set_current_game(GameKind kind);
GameKind current_game();
std::wstring cache_root();
std::wstring game_cache_dir(GameKind kind);
std::wstring cache_dir();
