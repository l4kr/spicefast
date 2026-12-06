#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "boot_timing.h"
#include "fixes.h"
#include "ifs.h"
#include "spicesdk.h"
#include "splash_layout.h"

struct Art {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
};

struct Layer {
    const Art *art;
    int x, y;
};

struct Surface {
    HWND hwnd = nullptr;
    std::vector<uint32_t> frame, from;
    int w = 0, h = 0;
    HBITMAP bmp = nullptr;
    HDC mem = nullptr;
    uint32_t *px = nullptr;
    RECT at{};
    int shown = -1;
    double placed = -1, blend_at = -1;
    bool with_art = false;
    bool logged = false;
    bool is_main = false;
    bool building = false;
    bool caption = false, next_caption = false;
    int next_w = 0, next_h = 0;
    std::vector<uint32_t> next;
    std::atomic<bool> next_ready{false};
};

static std::atomic<bool> started{false};
static std::atomic<bool> finished{false};
static std::atomic<bool> aborted{false};
static std::atomic<bool> art_ready{false};
static Art title_bg, chara_left, chara_right, sub_bg, fallback;
static std::vector<Layer> layers;
static Surface main_surface, sub_surface;
static BarPace pace(20.0);
static std::atomic<bool> caching_requested{false};
static bool caching_shown = false;
static std::wstring timing_file, window_file;
static LARGE_INTEGER freq, t0;
static double finish_at = -1.0;
static double progress_at_finish = 0.0;
static double appeared_at = -1.0;
static bool main_shown = false;
static bool first_boot = false;
static bool closed = false;
static HWINEVENTHOOK show_hook = nullptr;
static RECT early_rect{}, saved_rect{}, last_main{}, last_seen{};
static bool have_saved = false;
static bool game_seen = false;
static bool early_logged = false;
static double d3d_checked = -1.0;
static HWND d3d_fg = nullptr;
static HWND last_fg = nullptr;

static const int design_w = 1080, design_h = 1920;
static const uint32_t ground = 0x050a06;
static const double blend_time = 0.22, appear_time = 0.15;

static double now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - t0.QuadPart) / freq.QuadPart;
}

struct Found {
    std::vector<HWND> hwnds;
    std::vector<RECT> windows;
    bool dialog = false;
};

static BOOL CALLBACK find_game(HWND hwnd, LPARAM param) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || hwnd == main_surface.hwnd || hwnd == sub_surface.hwnd || !IsWindowVisible(hwnd)) return TRUE;
    wchar_t cls[64];
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"ConsoleWindowClass") == 0) return TRUE;
    auto found = reinterpret_cast<Found *>(param);
    if (wcscmp(cls, L"#32770") == 0) {
        found->dialog = true;
        return TRUE;
    }
    RECT r;
    if (GetWindowRect(hwnd, &r)) {
        found->hwnds.push_back(hwnd);
        found->windows.push_back(r);
    }
    return TRUE;
}

static BOOL CALLBACK add_monitor(HMONITOR m, HDC, LPRECT, LPARAM param) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(m, &mi)) reinterpret_cast<std::vector<RECT> *>(param)->push_back(mi.rcMonitor);
    return TRUE;
}

static RECT monitor_of(const RECT &r) {
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi)) return mi.rcMonitor;
    return {};
}

static HWND d3d_exclusive_window(double t, bool force) {
    HWND fg = GetForegroundWindow();
    if (!force && fg == last_fg && d3d_checked >= 0 && t - d3d_checked < 0.25) return d3d_fg;
    last_fg = fg;
    d3d_checked = t;
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    QUERY_USER_NOTIFICATION_STATE state{};
    bool full = fg && pid == GetCurrentProcessId() && SUCCEEDED(SHQueryUserNotificationState(&state)) && state == QUNS_RUNNING_D3D_FULL_SCREEN;
    d3d_fg = full ? fg : nullptr;
    return d3d_fg;
}

static void fill(uint32_t *px, int w, int h, RECT r, uint32_t color) {
    r.left = std::max<LONG>(r.left, 0);
    r.top = std::max<LONG>(r.top, 0);
    r.right = std::min<LONG>(r.right, w);
    r.bottom = std::min<LONG>(r.bottom, h);
    for (int y = r.top; y < r.bottom; y++)
        for (int x = r.left; x < r.right; x++) px[size_t(y) * w + x] = color;
}

static uint32_t mix(uint32_t a, uint32_t b, double t) {
    auto ch = [&](int s) { return uint32_t(((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t + 0.5) << s; };
    return ch(16) | ch(8) | ch(0);
}

static void blend(uint32_t *dst, const std::vector<uint32_t> &a, const std::vector<uint32_t> &b, double t) {
    uint32_t k = uint32_t(std::clamp(t, 0.0, 1.0) * 256), j = 256 - k;
    for (size_t i = 0; i < b.size(); i++) {
        uint32_t x = a[i], y = b[i];
        uint32_t rb = (((x & 0xff00ff) * j + (y & 0xff00ff) * k) >> 8) & 0xff00ff;
        uint32_t g = (((x & 0x00ff00) * j + (y & 0x00ff00) * k) >> 8) & 0x00ff00;
        dst[i] = rb | g;
    }
}

static Art load_art(const wchar_t *path, const char *name) {
    Art art;
    std::vector<uint8_t> bgra;
    if (!ifs_image(path, name, bgra, art.w, art.h)) return {};
    art.px.resize(size_t(art.w) * art.h);
    for (size_t i = 0; i < art.px.size(); i++) {
        uint32_t a = bgra[i * 4 + 3];
        uint32_t b = bgra[i * 4] * a / 255, g = bgra[i * 4 + 1] * a / 255, r = bgra[i * 4 + 2] * a / 255;
        art.px[i] = a << 24 | r << 16 | g << 8 | b;
    }
    return art;
}

static void draw(std::vector<uint32_t> &dst, int dw, int dh, const Art &src, int x0, int y0, int w, int h) {
    if (src.px.empty() || w <= 0 || h <= 0) return;
    double sx = double(src.w) / w, sy = double(src.h) / h;
    for (int y = std::max(0, y0); y < std::min(dh, y0 + h); y++) {
        int ya = int((y - y0) * sy), yb = std::max(ya + 1, std::min(src.h, int((y - y0 + 1) * sy)));
        for (int x = std::max(0, x0); x < std::min(dw, x0 + w); x++) {
            int xa = int((x - x0) * sx), xb = std::max(xa + 1, std::min(src.w, int((x - x0 + 1) * sx)));
            uint32_t sum[4] = {};
            for (int yy = ya; yy < yb; yy++)
                for (int xx = xa; xx < xb; xx++) {
                    uint32_t v = src.px[size_t(yy) * src.w + xx];
                    for (int c = 0; c < 4; c++) sum[c] += (v >> (c * 8)) & 255;
                }
            uint32_t n = uint32_t((yb - ya) * (xb - xa));
            uint32_t a = sum[3] / n, inv = 255 - a, &d = dst[size_t(y) * dw + x], out = 0;
            for (int c = 0; c < 3; c++) out |= std::min<uint32_t>(255, sum[c] / n + ((d >> (c * 8)) & 255) * inv / 255) << (c * 8);
            d = out;
        }
    }
}

static void cover(std::vector<uint32_t> &dst, int w, int h, const Art &art) {
    if (art.px.empty()) return;
    double scale = std::max(double(w) / art.w, double(h) / art.h);
    int aw = int(art.w * scale + 0.5), ah = int(art.h * scale + 0.5);
    draw(dst, w, h, art, (w - aw) / 2, (h - ah) / 2, aw, ah);
}

static std::vector<uint32_t> rescale(const std::vector<uint32_t> &src, int sw, int sh, int w, int h) {
    std::vector<uint32_t> out(size_t(w) * h);
    for (int y = 0; y < h; y++) {
        const uint32_t *row = src.data() + size_t(y * sh / h) * sw;
        for (int x = 0; x < w; x++) out[size_t(y) * w + x] = row[x * sw / w];
    }
    return out;
}

struct Layout {
    ArtBox box;
    RECT vis{};
    int bar_x = 0, bar_y = 0, bar_w = 0, bar_h = 0;
};

static Layout layout(int w, int h) {
    Layout l;
    l.box = fit_art(w, h, design_w, design_h);
    l.vis = visible_art(w, h, l.box);
    int vw = l.vis.right - l.vis.left, vh = l.vis.bottom - l.vis.top;
    l.bar_w = vw * 74 / 100;
    l.bar_h = std::max(6, vh / 150);
    l.bar_x = l.vis.left + (vw - l.bar_w) / 2;
    l.bar_y = l.vis.top + vh * 90 / 100;
    return l;
}

static void draw_caption(std::vector<uint32_t> &frame, int w, int h, const Layout &l, const wchar_t *text) {
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void *bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(dc);
        return;
    }
    auto px = static_cast<uint32_t *>(bits);
    std::copy(frame.begin(), frame.end(), px);
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    int vh = l.vis.bottom - l.vis.top;
    HFONT font = CreateFontW(-std::max(14, vh / 42), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    int bottom = l.bar_y - std::max(8, vh / 70);
    int shadow = std::max(1, vh / 640);
    RECT r{l.vis.left, 0, l.vis.right, bottom};
    RECT rs{l.vis.left + shadow, shadow, l.vis.right + shadow, bottom + shadow};
    SetTextColor(dc, RGB(0, 0, 0));
    DrawTextW(dc, text, -1, &rs, DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
    SetTextColor(dc, RGB(0xdc, 0xf6, 0xcc));
    DrawTextW(dc, text, -1, &r, DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
    GdiFlush();
    for (size_t i = 0; i < frame.size(); i++) frame[i] = px[i] & 0xffffff;
    SelectObject(dc, old_font);
    SelectObject(dc, old_bmp);
    DeleteObject(font);
    DeleteObject(bmp);
    DeleteDC(dc);
}

static void compose(std::vector<uint32_t> &dst, int dw, int dh, int ox, int oy, double scale) {
    auto at = [&](double v) { return int(std::lround(v * scale)); };
    for (auto &l : layers) draw(dst, dw, dh, *l.art, ox + at(l.x), oy + at(l.y), at(l.art->w), at(l.art->h));
    if (layers.empty() && !fallback.px.empty()) {
        double ch = design_h * 0.8, cw = ch * fallback.w / fallback.h;
        draw(dst, dw, dh, fallback, ox + at((design_w - cw) / 2), oy + at(design_h * 0.03), at(cw), at(ch));
    }
}

static void backdrop(std::vector<uint32_t> &frame, int w, int h, const Layout &l) {
    cover(frame, w, h, title_bg);
    for (auto &p : frame) p = mix(p, ground, 0.62);
    int edge = std::max(4, std::max(l.box.w, l.box.h) / 60);
    for (int y = std::max(0, l.box.y - edge); y < std::min(h, l.box.y + l.box.h + edge); y++)
        for (int x = std::max(0, l.box.x - edge); x < std::min(w, l.box.x + l.box.w + edge); x++) {
            int dx = std::max({l.box.x - x, 0, x - (l.box.x + l.box.w - 1)}), dy = std::max({l.box.y - y, 0, y - (l.box.y + l.box.h - 1)});
            int d = std::max(dx, dy);
            if (d > 0) frame[size_t(y) * w + x] = mix(frame[size_t(y) * w + x], 0, 0.5 * (1.0 - double(d) / (edge + 1)));
        }
    std::vector<uint32_t> inner(size_t(l.box.w) * l.box.h, ground);
    compose(inner, l.box.w, l.box.h, 0, 0, double(l.box.w) / design_w);
    for (int y = l.vis.top; y < l.vis.bottom; y++) {
        auto row = inner.begin() + size_t(y - l.box.y) * l.box.w;
        std::copy(row + (l.vis.left - l.box.x), row + (l.vis.right - l.box.x), frame.begin() + size_t(y) * w + l.vis.left);
    }
}

static std::vector<uint32_t> build_main(int w, int h, bool caption, bool art) {
    std::vector<uint32_t> frame(size_t(w) * h, ground);
    Layout l = layout(w, h);
    if (art && l.box.backdrop) backdrop(frame, w, h, l);
    else if (art) compose(frame, w, h, l.box.x, l.box.y, double(l.box.w) / design_w);
    int fade_from = l.vis.top + (l.vis.bottom - l.vis.top) * 74 / 100;
    for (int y = fade_from; y < h; y++) {
        double t = std::min(1.0, double(y - fade_from) / std::max(1, h - fade_from) * 1.4) * 0.72;
        for (int x = 0; x < w; x++) {
            uint32_t &p = frame[size_t(y) * w + x];
            p = mix(p, 0x020604, t);
        }
    }
    if (caption) draw_caption(frame, w, h, l, L"Caching...");
    return frame;
}

static std::vector<uint32_t> build_sub(int w, int h) {
    std::vector<uint32_t> frame(size_t(w) * h, 0);
    cover(frame, w, h, sub_bg);
    return frame;
}

static std::vector<uint32_t> plain(const Surface &s, int w, int h, bool caption) {
    return s.is_main ? build_main(w, h, caption, false) : std::vector<uint32_t>(size_t(w) * h, 0);
}

static DWORD WINAPI build_thread(LPVOID param) {
    auto &s = *static_cast<Surface *>(param);
    s.next = s.is_main ? build_main(s.next_w, s.next_h, s.next_caption, true) : build_sub(s.next_w, s.next_h);
    s.next_ready = true;
    return 0;
}

static void adopt(Surface &s, std::vector<uint32_t> &next, bool caption, bool art, double t) {
    if (s.shown == 1 && s.frame.size() == next.size()) {
        s.from.swap(s.frame);
        s.blend_at = t;
    }
    s.frame.swap(next);
    s.caption = caption;
    s.with_art = art;
    s.shown = -1;
}

static void draw_bar(Surface &s, double p, bool restore) {
    int w = s.w, h = s.h;
    Layout l = layout(w, h);
    int bx = l.bar_x, by = l.bar_y, bw = l.bar_w, bh = l.bar_h;
    if (bw <= 0) return;
    RECT area{std::max(bx - 2, 0), std::max(by - 3, 0), std::min(bx + bw + 2, w), std::min(by + bh + 3, h)};
    if (restore)
        for (int y = area.top; y < area.bottom; y++)
            std::copy(s.frame.begin() + size_t(y) * w + area.left, s.frame.begin() + size_t(y) * w + area.right, s.px + size_t(y) * w + area.left);
    fill(s.px, w, h, {bx - 2, by - 2, bx + bw + 2, by + bh + 2}, 0x2a4a2c);
    fill(s.px, w, h, {bx, by, bx + bw, by + bh}, 0x06100a);
    int filled = int(bw * std::clamp(p, 0.0, 1.0));
    for (int x = 0; x < filled; x++) {
        uint32_t c = mix(0x1fbf4a, 0xc8ff3c, double(x) / bw);
        fill(s.px, w, h, {bx + x, by, bx + x + 1, by + bh}, c);
        fill(s.px, w, h, {bx + x, by, bx + x + 1, by + 1}, mix(c, 0xffffff, 0.55));
    }
    if (filled > 0) fill(s.px, w, h, {bx + filled - 2, by - 3, bx + filled, by + bh + 3}, 0xeaffc0);
    HDC dc = GetDC(s.hwnd);
    BitBlt(dc, area.left, area.top, area.right - area.left, area.bottom - area.top, s.mem, area.left, area.top, SRCCOPY);
    ReleaseDC(s.hwnd, dc);
}

static void blit_all(Surface &s) {
    HDC dc = GetDC(s.hwnd);
    BitBlt(dc, 0, 0, s.w, s.h, s.mem, 0, 0, SRCCOPY);
    ReleaseDC(s.hwnd, dc);
}

static void resize(Surface &s, int w, int h, bool caption) {
    std::vector<uint32_t> old;
    old.swap(s.frame);
    int ow = s.w, oh = s.h;
    bool had_art = s.with_art;
    s.w = w;
    s.h = h;
    if (s.mem) DeleteDC(s.mem);
    if (s.bmp) DeleteObject(s.bmp);
    s.mem = nullptr;
    s.bmp = nullptr;
    HDC dc = GetDC(s.hwnd);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void *bits = nullptr;
    s.bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (s.bmp) {
        s.mem = CreateCompatibleDC(dc);
        SelectObject(s.mem, s.bmp);
        s.px = static_cast<uint32_t *>(bits);
    }
    ReleaseDC(s.hwnd, dc);
    std::vector<uint32_t>().swap(s.from);
    s.blend_at = -1;
    double aspect = double(w) / h;
    bool similar = had_art && ow > 0 && oh > 0 && old.size() == size_t(ow) * oh && std::abs(double(ow) / oh - aspect) < 0.05 * aspect;
    if (similar) {
        s.frame = rescale(old, ow, oh, w, h);
    } else {
        s.frame = plain(s, w, h, caption);
        s.caption = caption;
    }
    s.with_art = false;
    s.shown = -1;
}

static void present(Surface &s, const RECT &r, BYTE alpha, double p) {
    int w = r.right - r.left, h = r.bottom - r.top;
    double t = now();
    bool moved = !EqualRect(&r, &s.at);
    if (moved || t - s.placed > 0.5) {
        SetWindowPos(s.hwnd, HWND_TOPMOST, r.left, r.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        s.at = r;
        s.placed = t;
    }
    SetLayeredWindowAttributes(s.hwnd, 0, alpha, LWA_ALPHA);
    bool caption = s.is_main && (first_boot || caching_shown);
    if (w != s.w || h != s.h || !s.bmp) resize(s, w, h, caption);
    if (s.building && s.next_ready) {
        s.building = false;
        s.next_ready = false;
        if (s.next_w == w && s.next_h == h) adopt(s, s.next, s.next_caption, true, t);
    }
    if (s.with_art && !s.building && s.caption != caption) s.with_art = false;
    if (!s.with_art && !s.building) {
        if (art_ready) {
            s.building = true;
            s.next_caption = caption;
            s.next_w = w;
            s.next_h = h;
            if (HANDLE th = CreateThread(nullptr, 0, build_thread, &s, 0, nullptr)) CloseHandle(th);
            else {
                s.building = false;
                std::vector<uint32_t> f = s.is_main ? build_main(w, h, caption, true) : build_sub(w, h);
                adopt(s, f, caption, true, t);
            }
        } else if (s.caption != caption) {
            std::vector<uint32_t> f = plain(s, w, h, caption);
            adopt(s, f, caption, false, t);
        }
    }
    if (!s.bmp) return;
    int show = s.is_main || main_shown ? 1 : 0;
    bool blending = false;
    if (show && s.blend_at >= 0 && s.from.size() == s.frame.size()) {
        double k = (t - s.blend_at) / blend_time;
        if (k < 1) {
            blend(s.px, s.from, s.frame, k * k * (3 - 2 * k));
            blit_all(s);
            s.shown = show;
            blending = true;
        }
    }
    if (!blending && s.blend_at >= 0) {
        s.blend_at = -1;
        std::vector<uint32_t>().swap(s.from);
        s.shown = -1;
    }
    if (!blending && (show != s.shown || moved)) {
        if (show) std::copy(s.frame.begin(), s.frame.end(), s.px);
        else std::fill(s.px, s.px + size_t(w) * h, 0u);
        blit_all(s);
        s.shown = show;
    }
    if (s.is_main) draw_bar(s, p, !blending);
}

static void save_timing(double seconds) {
    if (timing_file.empty()) return;
    FILE *f = nullptr;
    if (_wfopen_s(&f, timing_file.c_str(), L"w") == 0 && f) {
        std::fprintf(f, "%.2f\n", seconds);
        std::fclose(f);
    }
}

static void remember_window() {
    if (window_file.empty() || IsRectEmpty(&last_main)) return;
    if (have_saved && EqualRect(&last_main, &saved_rect)) return;
    save_window_rect(window_file, last_main);
}

static void hide(Surface &s) {
    if (s.hwnd && IsWindowVisible(s.hwnd)) ShowWindow(s.hwnd, SW_HIDE);
    s.at = {};
}

static void close_all() {
    closed = true;
    remember_window();
    if (show_hook) UnhookWinEvent(show_hook);
    if (sub_surface.hwnd) DestroyWindow(sub_surface.hwnd);
    DestroyWindow(main_surface.hwnd);
    PostQuitMessage(0);
}

static void covers(Surface &s, const char *what) {
    if (s.logged) return;
    s.logged = true;
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen covers the %s screen", what);
}

static void tick() {
    if (closed) return;
    double t = now();
    Found found;
    EnumWindows(find_game, reinterpret_cast<LPARAM>(&found));
    if (found.dialog && !aborted.exchange(true)) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "a message box opened during boot; loading screen closed so it shows");
    if (caching_requested && !caching_shown && finish_at < 0) {
        caching_shown = true;
        pace.caching(t);
    }
    if (finish_at < 0 && !finished && t > pace.give_up() && !aborted.exchange(true))
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "boot is taking unusually long; loading screen closed");
    if (aborted) {
        close_all();
        return;
    }
    if (finished && finish_at < 0) {
        finish_at = t;
        progress_at_finish = pace.at(t);
        if (keep_boot_time(first_boot, caching_requested)) save_timing(t);
    }
    double p = pace.at(t);
    double fade = 1.0;
    if (finish_at >= 0) {
        double d = t - finish_at;
        p = progress_at_finish + (1.0 - progress_at_finish) * std::min(1.0, d / 0.25);
        if (d > 0.25) fade = std::max(0.0, 1.0 - (d - 0.25) / 0.3);
        if (d > 0.55) {
            close_all();
            return;
        }
    }
    if (appeared_at >= 0) fade *= std::min(1.0, (t - appeared_at) / appear_time);
    BYTE alpha = BYTE(std::lround(255 * fade));
    GameWindows game = classify_game_windows(found.windows);
    bool has_main = game.main_index >= 0;
    bool has_sub = game.sub_index >= 0;
    HWND main_hwnd = has_main ? found.hwnds[game.main_index] : nullptr;
    HWND sub_hwnd = has_sub ? found.hwnds[game.sub_index] : nullptr;
    HWND d3d_win = d3d_exclusive_window(t, has_main && !EqualRect(&game.main, &last_seen));
    last_seen = game.main;
    if (has_main) game_seen = true;
    bool have_main = has_main && !exclusive_fullscreen(game.main, monitor_of(game.main), d3d_win != nullptr && d3d_win == main_hwnd);
    bool have_sub = sub_surface.hwnd && has_sub && !exclusive_fullscreen(game.sub, monitor_of(game.sub), d3d_win != nullptr && d3d_win == sub_hwnd);
    bool early = !game_seen && d3d_win == nullptr && !IsRectEmpty(&early_rect);
    if (appeared_at < 0 && (have_main || early)) {
        appeared_at = t;
        alpha = 0;
    }
    if (have_main) {
        covers(main_surface, "main");
        last_main = game.main;
        present(main_surface, game.main, alpha, p);
        main_shown = true;
    } else if (early) {
        if (!early_logged) {
            early_logged = true;
            fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen shown before the game window");
        }
        present(main_surface, early_rect, alpha, p);
        main_shown = true;
    } else {
        hide(main_surface);
    }
    if (have_sub) {
        covers(sub_surface, "sub");
        present(sub_surface, game.sub, alpha, p);
    } else {
        hide(sub_surface);
    }
}

static void CALLBACK on_show(HWINEVENTHOOK, DWORD, HWND hwnd, LONG obj, LONG, DWORD, DWORD) {
    if (obj == OBJID_WINDOW && hwnd && hwnd != main_surface.hwnd && hwnd != sub_surface.hwnd && GetAncestor(hwnd, GA_ROOT) == hwnd) tick();
}

static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (hwnd == main_surface.hwnd) tick();
        return 0;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND make_window(const wchar_t *cls) {
    HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, cls, L"", WS_POPUP, 0, 0, 16, 16,
                             nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (h) SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
    return h;
}

static DWORD WINAPI art_thread(LPVOID) {
    const wchar_t *title = L"data\\graphics\\ver07\\title.ifs";
    title_bg = load_art(title, "bg_iseki");
    chara_left = load_art(title, "title_chara_rasis");
    chara_right = load_art(title, "title_chara_grace");
    sub_bg = load_art(L"data\\graphics\\ver07\\submonitor.ifs", "bg_smmain");
    if (!title_bg.px.empty()) layers.push_back({&title_bg, -1, -1});
    if (!chara_left.px.empty()) layers.push_back({&chara_left, -343, -69});
    if (!chara_right.px.empty()) layers.push_back({&chara_right, -19, 320});
    if (chara_left.px.empty() && chara_right.px.empty()) {
        layers.clear();
        fallback = load_art(L"data\\graphics\\ver06\\result_chara\\20_pur_konoha.ifs", "chara_illust");
    }
    art_ready = true;
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen art ready");
    return 0;
}

static void place_early() {
    std::vector<RECT> monitors;
    EnumDisplayMonitors(nullptr, nullptr, add_monitor, reinterpret_cast<LPARAM>(&monitors));
    MONITORINFO primary{sizeof(primary)};
    if (!GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &primary)) return;
    early_rect = choose_splash_rect(have_saved, saved_rect, monitors, primary.rcWork);
}

static DWORD WINAPI splash_thread(LPVOID) {
    wchar_t *local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
        std::wstring dir = std::wstring(local) + L"\\spicefast\\cache\\";
        CoTaskMemFree(local);
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        timing_file = dir + L"boot_seconds.txt";
        window_file = dir + L"window_rect.txt";
        BootTiming timing = read_boot_timing(timing_file);
        pace = BarPace(timing.expected);
        first_boot = timing.first;
        have_saved = load_window_rect(window_file, saved_rect);
    }
    place_early();
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"spicefast-loading";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    main_surface.is_main = true;
    main_surface.hwnd = make_window(wc.lpszClassName);
    sub_surface.hwnd = make_window(wc.lpszClassName);
    if (!main_surface.hwnd) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "loading screen could not be created (%lu)", GetLastError());
        return 0;
    }
    SetTimer(main_surface.hwnd, 1, 16, nullptr);
    show_hook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, on_show, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
    if (HANDLE h = CreateThread(nullptr, 0, art_thread, nullptr, 0, nullptr)) CloseHandle(h);
    tick();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

void splash_start() {
    if (started.exchange(true)) return;
    QueryPerformanceFrequency(&freq);
    FILETIME created, exited, kernel, user, nowft;
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&nowft);
    ULARGE_INTEGER a{created.dwLowDateTime, created.dwHighDateTime}, b{nowft.dwLowDateTime, nowft.dwHighDateTime};
    QueryPerformanceCounter(&t0);
    t0.QuadPart -= LONGLONG(double(b.QuadPart - a.QuadPart) / 1e7 * freq.QuadPart);
    if (HANDLE h = CreateThread(nullptr, 0, splash_thread, nullptr, 0, nullptr)) CloseHandle(h);
}

void splash_finish() { finished = true; }

void splash_abort() { aborted = true; }

void splash_caching(const char *what) {
    if (finished || caching_requested.exchange(true)) return;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "caching %s; the loading screen says Caching...", what);
}
