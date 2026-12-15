#include "splash_layout.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

static const long min_side = 320;

static long width(const RECT &r) { return r.right - r.left; }
static long height(const RECT &r) { return r.bottom - r.top; }
static long long area(const RECT &r) { return (long long)width(r) * height(r); }
static bool usable(const RECT &r) { return width(r) >= min_side && height(r) >= min_side; }

SIZE overlay_size(int w, int h, bool shrink) {
    while (shrink && std::max(w, h) > 2560 && w % 2 == 0 && h % 2 == 0) {
        w /= 2;
        h /= 2;
    }
    return {w, h};
}

static int titled(const std::vector<RECT> &windows, const std::vector<std::wstring> &titles, const wchar_t *name) {
    for (int i = 0; i < int(windows.size()) && i < int(titles.size()); i++)
        if (titles[i] == name) return i;
    return -1;
}

GameWindows classify_game_windows(const std::vector<RECT> &windows, const std::vector<std::wstring> &titles) {
    GameWindows g;
    int cabinet = titled(windows, titles, L"GITADORA");
    if (cabinet >= 0) {
        g.main = windows[cabinet];
        g.main_index = cabinet;
        int touch = titled(windows, titles, L"SMALL");
        if (touch >= 0) {
            g.sub = windows[touch];
            g.sub_index = touch;
        }
        return g;
    }
    int portrait = -1, first = -1, second = -1;
    for (int i = 0; i < int(windows.size()); i++) {
        auto &r = windows[i];
        if (!usable(r)) continue;
        if (height(r) > width(r)) {
            if (portrait < 0 || area(r) > area(windows[portrait])) portrait = i;
        } else if (first < 0 || area(r) > area(windows[first])) {
            second = first;
            first = i;
        } else if (second < 0 || area(r) > area(windows[second])) {
            second = i;
        }
    }
    if (portrait >= 0) {
        g.main = windows[portrait];
        g.main_index = portrait;
        if (first >= 0) {
            g.sub = windows[first];
            g.sub_index = first;
        }
    } else if (first >= 0) {
        g.main = windows[first];
        g.main_index = first;
        if (second >= 0) {
            g.sub = windows[second];
            g.sub_index = second;
        }
    }
    return g;
}

bool exclusive_fullscreen(const RECT &window, const RECT &monitor, bool d3d_full_screen) {
    bool fills = width(monitor) > 0 && window.left <= monitor.left && window.top <= monitor.top && window.right >= monitor.right && window.bottom >= monitor.bottom;
    return d3d_full_screen && fills;
}

RECT first_splash_rect(const RECT &work, int aspect_w, int aspect_h) {
    long h = height(work) * 80 / 100;
    long w = h * aspect_w / aspect_h;
    long max_w = width(work) * 90 / 100;
    if (w > max_w) {
        w = max_w;
        h = w * aspect_h / aspect_w;
    }
    long x = work.left + (width(work) - w) / 2, y = work.top + (height(work) - h) / 2;
    return {x, y, x + w, y + h};
}

RECT choose_splash_rect(bool has_saved, const RECT &saved, const std::vector<RECT> &monitors, const RECT &primary_work, int aspect_w, int aspect_h) {
    if (has_saved && usable(saved)) {
        long cx = saved.left + width(saved) / 2, cy = saved.top + height(saved) / 2;
        for (auto &m : monitors)
            if (cx >= m.left && cx < m.right && cy >= m.top && cy < m.bottom) return saved;
    }
    return first_splash_rect(primary_work, aspect_w, aspect_h);
}

bool load_window_rect(const std::wstring &file, RECT &r) {
    FILE *f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"r") != 0 || !f) return false;
    long v[4];
    bool ok = fscanf_s(f, "%ld %ld %ld %ld", &v[0], &v[1], &v[2], &v[3]) == 4;
    std::fclose(f);
    RECT got{v[0], v[1], v[2], v[3]};
    if (!ok || !usable(got) || width(got) > 32768 || height(got) > 32768) return false;
    r = got;
    return true;
}

bool save_window_rect(const std::wstring &file, const RECT &r) {
    FILE *f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"w") != 0 || !f) return false;
    bool ok = std::fprintf(f, "%ld %ld %ld %ld\n", r.left, r.top, r.right, r.bottom) > 0;
    return std::fclose(f) == 0 && ok;
}

ArtBox fit_art(int frame_w, int frame_h, int art_w, int art_h) {
    ArtBox box;
    if (frame_w <= 0 || frame_h <= 0 || art_w <= 0 || art_h <= 0) return box;
    double cover = std::max(double(frame_w) / art_w, double(frame_h) / art_h);
    double shown = double(frame_w) * frame_h / (art_w * cover * art_h * cover);
    double scale = cover;
    if (shown < 0.85) {
        scale = std::min(double(frame_w) / art_w, double(frame_h) / art_h);
        box.backdrop = true;
    }
    box.w = int(std::lround(art_w * scale));
    box.h = int(std::lround(art_h * scale));
    box.x = (frame_w - box.w) / 2;
    box.y = (frame_h - box.h) / 2;
    return box;
}

RECT visible_art(int frame_w, int frame_h, const ArtBox &box) {
    return {std::max(0, box.x), std::max(0, box.y), std::min(frame_w, box.x + box.w), std::min(frame_h, box.y + box.h)};
}

bool window_above(HWND mine, HWND other) {
    if (!other) return true;
    for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
        if (h == mine) return true;
        if (h == other) return false;
    }
    return true;
}
