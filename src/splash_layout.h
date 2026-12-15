#pragma once

#include <windows.h>

#include <string>
#include <vector>

struct GameWindows {
    RECT main{}, sub{};
    int main_index = -1, sub_index = -1;
};

GameWindows classify_game_windows(const std::vector<RECT> &windows, const std::vector<std::wstring> &titles = {});

SIZE overlay_size(int w, int h, bool shrink);

bool exclusive_fullscreen(const RECT &window, const RECT &monitor, bool d3d_full_screen);

RECT first_splash_rect(const RECT &work, int aspect_w = 9, int aspect_h = 16);
RECT choose_splash_rect(bool has_saved, const RECT &saved, const std::vector<RECT> &monitors, const RECT &primary_work, int aspect_w = 9, int aspect_h = 16);

bool window_above(HWND mine, HWND other);

bool load_window_rect(const std::wstring &file, RECT &r);
bool save_window_rect(const std::wstring &file, const RECT &r);

struct ArtBox {
    int x = 0, y = 0, w = 0, h = 0;
    bool backdrop = false;
};

ArtBox fit_art(int frame_w, int frame_h, int art_w, int art_h);
RECT visible_art(int frame_w, int frame_h, const ArtBox &box);
