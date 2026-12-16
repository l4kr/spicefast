#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "art_place.h"
#include "boot_timing.h"
#include "fixes.h"
#include "game_id.h"
#include "ifs.h"
#include "spicesdk.h"
#include "splash_d3d.h"
#include "splash_layout.h"
#include "splash_paint.h"

struct Layer {
    const Art *art;
    int x, y;
};

struct Surface {
    HWND hwnd = nullptr, target = nullptr;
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
    bool handed_over = false;
    double usable_at = -1;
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
static std::atomic<double> monitor_hz{0.0}, monitor_done{-1.0}, monitor_seen{-1.0}, monitor_first{-1.0};
static std::atomic<bool> monitor_measuring{false};
static bool monitor_held = false;
static bool caching_shown = false, check_noted = false;
static std::wstring timing_file, window_file;
static LARGE_INTEGER freq, t0;
static double finish_at = -1.0;
static double progress_at_finish = 0.0;
static double appeared_at = -1.0;
static bool main_shown = false;
static bool first_boot = false;
static bool closed = false;
static HWINEVENTHOOK show_hook = nullptr, order_hook = nullptr, focus_hook = nullptr;
static RECT early_rect{}, saved_rect{}, last_main{}, last_seen{};
static bool have_saved = false;
static bool game_seen = false;
static bool early_logged = false;
static double d3d_checked = -1.0;
static HWND d3d_fg = nullptr;
static HWND last_fg = nullptr;

static const double blend_time = 0.22, appear_time = 0.15;

static double now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - t0.QuadPart) / freq.QuadPart;
}

struct Found {
    std::vector<HWND> hwnds;
    std::vector<RECT> windows;
    std::vector<std::wstring> titles;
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
        wchar_t title[16] = L"";
        InternalGetWindowText(hwnd, title, 16);
        found->hwnds.push_back(hwnd);
        found->windows.push_back(r);
        found->titles.push_back(title);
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

static std::atomic<int> shell_state{0};
static std::atomic<bool> shell_stop{false};
static HANDLE shell_wake = nullptr;

static DWORD WINAPI shell_thread(LPVOID) {
    while (!shell_stop) {
        QUERY_USER_NOTIFICATION_STATE state{};
        shell_state = SUCCEEDED(SHQueryUserNotificationState(&state)) ? int(state) : 0;
        WaitForSingleObject(shell_wake, 100);
    }
    return 0;
}

static HWND d3d_exclusive_window(double t, bool force) {
    HWND fg = GetForegroundWindow();
    if (force && shell_wake) SetEvent(shell_wake);
    if (!force && fg == last_fg && d3d_checked >= 0 && t - d3d_checked < 0.25) return d3d_fg;
    last_fg = fg;
    d3d_checked = t;
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    bool full = fg && pid == GetCurrentProcessId() && shell_state == QUNS_RUNNING_D3D_FULL_SCREEN;
    d3d_fg = full ? fg : nullptr;
    return d3d_fg;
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

static Art to_art(std::vector<uint8_t> &bgra, int w, int h) {
    Art art;
    art.w = w;
    art.h = h;
    art.px.resize(size_t(art.w) * art.h);
    for (size_t i = 0; i < art.px.size(); i++) {
        uint32_t a = bgra[i * 4 + 3];
        uint32_t b = bgra[i * 4] * a / 255, g = bgra[i * 4 + 1] * a / 255, r = bgra[i * 4 + 2] * a / 255;
        art.px[i] = a << 24 | r << 16 | g << 8 | b;
    }
    return art;
}

static Art load_art(const wchar_t *path, const char *name) {
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
    if (!ifs_image(path, name, bgra, w, h)) return {};
    return to_art(bgra, w, h);
}

static Art load_art(const IfsArchive &ifs, const char *name) {
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
    if (!ifs_get(ifs, name, bgra, w, h)) return {};
    return to_art(bgra, w, h);
}

static void draw(std::vector<uint32_t> &dst, int dw, int dh, const Art &src, int x0, int y0, int w, int h) {
    if (src.px.empty() || w <= 0 || h <= 0 || dst.size() != size_t(dw) * dh) return;
    Art canvas;
    canvas.w = dw;
    canvas.h = dh;
    canvas.px.swap(dst);
    art_place(canvas, src, {double(w) / src.w, 0, 0, double(h) / src.h, double(x0), double(y0)}, ArtBlend::Normal, 1.0, 0, dh, 0);
    canvas.px.swap(dst);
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

static void compose(std::vector<uint32_t> &dst, int dw, int dh, int ox, int oy, double scale) {
    const int design_w = splash_theme().design_w, design_h = splash_theme().design_h;
    auto at = [&](double v) { return int(std::lround(v * scale)); };
    for (auto &l : layers) draw(dst, dw, dh, *l.art, ox + at(l.x), oy + at(l.y), at(l.art->w), at(l.art->h));
    if (layers.empty() && !fallback.px.empty()) {
        double ch = design_h * 0.8, cw = ch * fallback.w / fallback.h;
        draw(dst, dw, dh, fallback, ox + at((design_w - cw) / 2), oy + at(design_h * 0.03), at(cw), at(ch));
    }
}

static void backdrop(std::vector<uint32_t> &frame, int w, int h, const SplashLayout &l) {
    const uint32_t ground = splash_theme().ground;
    const int design_w = splash_theme().design_w;
    cover(frame, w, h, title_bg);
    for (auto &p : frame) p = splash_mix(p, ground, 0.62);
    int edge = std::max(4, std::max(l.box.w, l.box.h) / 60);
    for (int y = std::max(0, l.box.y - edge); y < std::min(h, l.box.y + l.box.h + edge); y++)
        for (int x = std::max(0, l.box.x - edge); x < std::min(w, l.box.x + l.box.w + edge); x++) {
            int dx = std::max({l.box.x - x, 0, x - (l.box.x + l.box.w - 1)}), dy = std::max({l.box.y - y, 0, y - (l.box.y + l.box.h - 1)});
            int d = std::max(dx, dy);
            if (d > 0) frame[size_t(y) * w + x] = splash_mix(frame[size_t(y) * w + x], 0, 0.5 * (1.0 - double(d) / (edge + 1)));
        }
    std::vector<uint32_t> inner(size_t(l.box.w) * l.box.h, ground);
    compose(inner, l.box.w, l.box.h, 0, 0, double(l.box.w) / design_w);
    for (int y = l.vis.top; y < l.vis.bottom; y++) {
        auto row = inner.begin() + size_t(y - l.box.y) * l.box.w;
        std::copy(row + (l.vis.left - l.box.x), row + (l.vis.right - l.box.x), frame.begin() + size_t(y) * w + l.vis.left);
    }
}

static std::vector<uint32_t> build_main(int w, int h, bool art) {
    const SplashTheme &theme = splash_theme();
    std::vector<uint32_t> frame(size_t(w) * h, theme.ground);
    SplashLayout l = splash_layout(w, h);
    if (art && l.box.backdrop) backdrop(frame, w, h, l);
    else if (art) compose(frame, w, h, l.box.x, l.box.y, double(l.box.w) / theme.design_w);
    int fade_from = l.vis.top + (l.vis.bottom - l.vis.top) * 74 / 100;
    for (int y = fade_from; y < h; y++) {
        double t = std::min(1.0, double(y - fade_from) / std::max(1, h - fade_from) * 1.4) * theme.fade;
        for (int x = 0; x < w; x++) {
            uint32_t &p = frame[size_t(y) * w + x];
            p = splash_mix(p, theme.shade, t);
        }
    }
    return frame;
}

static std::vector<uint32_t> build_sub(int w, int h) {
    std::vector<uint32_t> frame(size_t(w) * h, 0);
    cover(frame, w, h, sub_bg);
    return frame;
}

static std::vector<uint32_t> plain(const Surface &s, int w, int h) {
    return s.is_main ? build_main(w, h, false) : std::vector<uint32_t>(size_t(w) * h, 0);
}

struct D3dHead {
    int w = 0, h = 0;
    bool sent = false, art = false, building = false;
    std::vector<uint32_t> next;
    std::atomic<bool> ready{false};
};

static D3dHead d3d_heads[2];
static bool d3d_logged = false;

static void feed_d3d(int n, const SIZE *sizes) {
    for (int i = 0; i < n; i++) {
        D3dHead &d = d3d_heads[i];
        bool is_main = i == 0;
        int w = sizes[i].cx, h = sizes[i].cy;
        if (d.building) {
            if (!d.ready) continue;
            d.building = false;
            d.ready = false;
            if (d.w == w && d.h == h) {
                splash_d3d_frame(i, d.next, w, h);
                d.art = true;
            }
            std::vector<uint32_t>().swap(d.next);
        }
        if (!d.sent || d.w != w || d.h != h) {
            d.w = w;
            d.h = h;
            d.sent = true;
            d.art = false;
            splash_d3d_frame(i, is_main ? build_main(w, h, false) : std::vector<uint32_t>(size_t(w) * h, 0), w, h);
        }
        if (art_ready && !d.art) {
            d.building = true;
            std::thread([&d, is_main, w, h] {
                d.next = is_main ? build_main(w, h, true) : build_sub(w, h);
                d.ready = true;
            }).detach();
        }
    }
}

static DWORD WINAPI build_thread(LPVOID param) {
    auto &s = *static_cast<Surface *>(param);
    s.next = s.is_main ? build_main(s.next_w, s.next_h, true) : build_sub(s.next_w, s.next_h);
    s.next_ready = true;
    return 0;
}

static void adopt(Surface &s, std::vector<uint32_t> &next, bool art, double t) {
    if (s.shown == 1 && s.frame.size() == next.size()) {
        s.from.swap(s.frame);
        s.blend_at = t;
    }
    s.frame.swap(next);
    s.with_art = art;
    s.shown = -1;
}

struct Subclassed {
    HWND hwnd = nullptr;
    WNDPROC orig = nullptr;
    std::atomic<bool> active{false};
};

static Subclassed subclassed[4];

static Subclassed *subclass_of(HWND hwnd) {
    for (auto &c : subclassed)
        if (c.hwnd == hwnd) return &c;
    return nullptr;
}

static LRESULT CALLBACK game_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Subclassed *c = subclass_of(hwnd);
    if (c && c->active) {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return CallWindowProcW(c ? c->orig : DefWindowProcW, hwnd, msg, wp, lp);
}

static void take_over(HWND hwnd) {
    if (Subclassed *c = subclass_of(hwnd)) {
        c->active = true;
        return;
    }
    for (auto &c : subclassed) {
        if (c.hwnd) continue;
        c.orig = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
        if (!c.orig) return;
        c.hwnd = hwnd;
        c.active = true;
        auto before = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&game_proc)));
        if (before && before != &game_proc) c.orig = before;
        return;
    }
}

static void hand_back(HWND hwnd) {
    Subclassed *c = subclass_of(hwnd);
    if (c && c->active.exchange(false)) InvalidateRect(hwnd, nullptr, FALSE);
}

static void hand_back_all() {
    for (auto &c : subclassed) {
        if (c.hwnd && c.active.exchange(false)) InvalidateRect(c.hwnd, nullptr, FALSE);
    }
}

static HWND paint_window(const Surface &s) { return s.target ? s.target : s.hwnd; }

static void draw_status(Surface &s, double p, const wchar_t *text, bool restore) {
    int w = s.w, h = s.h;
    RECT area = splash_status_area(w, h);
    if (area.right <= area.left) return;
    if (restore)
        for (int y = area.top; y < area.bottom; y++)
            std::copy(s.frame.begin() + size_t(y) * w + area.left, s.frame.begin() + size_t(y) * w + area.right, s.px + size_t(y) * w + area.left);
    splash_paint_status(s.px, w, h, p, text);
    HWND into = paint_window(s);
    HDC dc = GetDC(into);
    BitBlt(dc, area.left, area.top, area.right - area.left, area.bottom - area.top, s.mem, area.left, area.top, SRCCOPY);
    ReleaseDC(into, dc);
}

static void blit_all(Surface &s) {
    HWND into = paint_window(s);
    HDC dc = GetDC(into);
    BitBlt(dc, 0, 0, s.w, s.h, s.mem, 0, 0, SRCCOPY);
    ReleaseDC(into, dc);
}

static void resize(Surface &s, int w, int h) {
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
        s.frame = plain(s, w, h);
    }
    s.with_art = false;
    s.shown = -1;
}

static void present(Surface &s, RECT r, BYTE alpha, double p, const wchar_t *text, HWND into) {
    double t = now();
    if (into != s.target) {
        if (s.target) hand_back(s.target);
        s.target = into;
        s.at = {};
        s.shown = -1;
    }
    if (into) {
        take_over(into);
        GetClientRect(into, &r);
    }
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return;
    bool moved = !EqualRect(&r, &s.at);
    if (into) {
        s.at = r;
    } else if (moved || t - s.placed > 0.5 || !window_above(s.hwnd, nullptr)) {
        SetWindowPos(s.hwnd, HWND_TOPMOST, r.left, r.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        s.at = r;
        s.placed = t;
    }
    if (!into) SetLayeredWindowAttributes(s.hwnd, 0, alpha, LWA_ALPHA);
    if (w != s.w || h != s.h || !s.bmp) resize(s, w, h);
    if (s.building && s.next_ready) {
        s.building = false;
        s.next_ready = false;
        if (s.next_w == w && s.next_h == h) adopt(s, s.next, true, t);
    }
    if (!s.with_art && !s.building && art_ready) {
        s.building = true;
        s.next_w = w;
        s.next_h = h;
        if (HANDLE th = CreateThread(nullptr, 0, build_thread, &s, 0, nullptr)) CloseHandle(th);
        else {
            s.building = false;
            std::vector<uint32_t> f = s.is_main ? build_main(w, h, true) : build_sub(w, h);
            adopt(s, f, true, t);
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
    if (s.is_main) draw_status(s, p, text, !blending);
    if (into && !blending) blit_all(s);
    if (into && IsWindowVisible(s.hwnd) && s.shown >= 0 && IsWindowVisible(into) && !IsIconic(into)) {
        RECT game{}, early{};
        GetWindowRect(into, &game);
        GetWindowRect(s.hwnd, &early);
        if (s.usable_at < 0) s.usable_at = t;
        if ((game.left <= early.left && game.top <= early.top && game.right >= early.right && game.bottom >= early.bottom) || t - s.usable_at > 1.0) {
            ShowWindow(s.hwnd, SW_HIDE);
            s.handed_over = true;
        }
    }
}

static void remember_window() {
    if (window_file.empty() || IsRectEmpty(&last_main)) return;
    if (have_saved && EqualRect(&last_main, &saved_rect)) return;
    save_window_rect(window_file, last_main);
}

static void hide(Surface &s) {
    if (s.hwnd && IsWindowVisible(s.hwnd)) ShowWindow(s.hwnd, SW_HIDE);
    if (s.target) hand_back(s.target);
    s.target = nullptr;
    s.at = {};
}

static void close_all() {
    closed = true;
    sdvx_pace_stop();
    iidx_pace_stop();
    shell_stop = true;
    if (shell_wake) SetEvent(shell_wake);
    hand_back_all();
    splash_d3d_close();
    remember_window();
    if (show_hook) UnhookWinEvent(show_hook);
    if (order_hook) UnhookWinEvent(order_hook);
    if (focus_hook) UnhookWinEvent(focus_hook);
    if (sub_surface.hwnd) DestroyWindow(sub_surface.hwnd);
    DestroyWindow(main_surface.hwnd);
    PostQuitMessage(0);
}

static void covers(Surface &s, const char *what) {
    if (s.logged) return;
    s.logged = true;
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen painted into the game's %s window", what);
}

static void tick() {
    if (closed) return;
    double t = now();
    Found found;
    EnumWindows(find_game, reinterpret_cast<LPARAM>(&found));
    if (found.dialog && !aborted.exchange(true)) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "a message box opened during boot; loading screen closed so it shows");
        report_stall("a message box opened during boot");
    }
    if (caching_requested && !caching_shown && finish_at < 0) {
        caching_shown = true;
        pace.caching(t);
    }
    double seen = monitor_seen, first_seen = monitor_first;
    if (first_seen >= 0 && !check_noted && finish_at < 0) {
        check_noted = true;
        pace.reached(BootStep::check, first_seen);
    }
    bool monitor = seen >= 0 && t - seen < 0.5 && finish_at < 0;
    if (monitor && monitor_measuring && monitor_done >= 0) {
        pace.hold(t, monitor_done);
        monitor_held = true;
    } else if (monitor_held) {
        pace.release(std::min(t, seen));
        monitor_held = false;
    }
    wchar_t status[64] = L"";
    if (monitor && monitor_hz > 0)
        std::swprintf(status, 64, monitor_measuring ? L"Measuring display: %.4f Hz" : L"Checking display: %.4f Hz", monitor_hz.load());
    else if (monitor)
        std::wcscpy(status, L"Checking display...");
    else if (first_boot || caching_shown)
        std::wcscpy(status, L"Caching...");
    if (finish_at < 0 && !finished && t > pace.give_up() && !fb_off("giveup") && !aborted.exchange(true)) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "boot is taking unusually long; loading screen closed");
        report_stall("boot stalled");
    }
    if (aborted) {
        close_all();
        return;
    }
    if (finished && finish_at < 0) {
        finish_at = t;
        progress_at_finish = pace.at(t);
        pace.reached(BootStep::end, t);
        if (!timing_file.empty() && !boot_was_incomplete()) save_boot_timing(timing_file, pace.record());
    }
    double p = pace.at(t);
    double fade = 1.0;
    if (finish_at >= 0) {
        SplashFinish f = splash_finish(splash_theme(), t - finish_at);
        p = progress_at_finish + (1.0 - progress_at_finish) * f.fill;
        fade = f.alpha;
        if (f.closed) {
            close_all();
            return;
        }
    }
    if (appeared_at >= 0) fade *= std::min(1.0, (t - appeared_at) / appear_time);
    BYTE alpha = BYTE(std::lround(255 * fade));
    GameWindows game = classify_game_windows(found.windows, found.titles);
    bool has_main = game.main_index >= 0;
    bool has_sub = game.sub_index >= 0;
    HWND main_hwnd = has_main ? found.hwnds[game.main_index] : nullptr;
    HWND sub_hwnd = has_sub ? found.hwnds[game.sub_index] : nullptr;
    HWND d3d_win = d3d_exclusive_window(t, has_main && !EqualRect(&game.main, &last_seen));
    last_seen = game.main;
    if (has_main) game_seen = true;
    bool have_main = has_main && !exclusive_fullscreen(game.main, monitor_of(game.main), d3d_win != nullptr && d3d_win == main_hwnd);
    bool have_sub = sub_surface.hwnd && has_sub && !exclusive_fullscreen(game.sub, monitor_of(game.sub), d3d_win != nullptr && d3d_win == sub_hwnd);
    bool early = (!game_seen || (!have_main && !main_surface.handed_over)) && d3d_win == nullptr && !IsRectEmpty(&early_rect);
    SIZE heads[2];
    int d3d = splash_d3d_heads(heads, 2);
    if (appeared_at < 0 && (have_main || early || d3d > 0)) {
        appeared_at = t;
        alpha = 0;
    }
    if (d3d > 0) {
        if (!d3d_logged) {
            d3d_logged = true;
            pace.reached(BootStep::screen, t);
            fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen covers %d screen(s) from inside the game", d3d);
        }
        feed_d3d(d3d, heads);
        splash_d3d_show(p, alpha, status);
    }
    if (have_main) last_main = game.main;
    if (d3d > 0 && splash_d3d_covering(0)) have_main = early = false;
    if (d3d > 1 && splash_d3d_covering(1)) have_sub = false;
    if (finish_at >= 0 && t - finish_at >= splash_fade_start(splash_theme())) have_main = have_sub = early = false;
    if (have_main) {
        covers(main_surface, "main");
        present(main_surface, game.main, alpha, p, status, main_hwnd);
        main_shown = true;
    } else if (early) {
        if (!early_logged) {
            early_logged = true;
            fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen shown before the game window");
        }
        present(main_surface, early_rect, alpha, p, status, nullptr);
        main_shown = true;
    } else {
        hide(main_surface);
    }
    if (have_sub) {
        covers(sub_surface, "sub");
        present(sub_surface, game.sub, alpha, p, status, sub_hwnd);
    } else {
        hide(sub_surface);
    }
}

static void CALLBACK on_show(HWINEVENTHOOK, DWORD, HWND hwnd, LONG obj, LONG, DWORD, DWORD) {
    if (obj == OBJID_WINDOW && hwnd && hwnd != main_surface.hwnd && hwnd != sub_surface.hwnd && GetAncestor(hwnd, GA_ROOT) == hwnd) tick();
}

static void CALLBACK on_order(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD) {
    if (hwnd != main_surface.hwnd && hwnd != sub_surface.hwnd) tick();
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

struct Placed {
    const char *name;
    Affine m;
};

struct Glint {
    int art;
    Affine m;
    double alpha, hue, sat;
};

static const char *const iidx_glint_art[] = {"frame_chara_noise_square", "34sh_dot_05", "frame_chara_noise_glitch02", "frame_chara_noise_blossom"};

static const Glint iidx_glints[] = {
    {0, {0.59998, 0, 0, 0.59998, 470.0501, 82.70007}, 0.21176, 1.125, 0},
    {0, {1, 0, 0, 1, 555.3, 98.9}, 0.21176, 1.29167, 0},
    {0, {0.59998, 0, 0, 0.59998, 532.8501, 82.70007}, 0.73725, 0.93611, 0},
    {0, {0.59998, 0, 0, 0.59998, 507.9501, 63.75007}, 0.05098, 1.18333, 0},
    {0, {0.59998, 0, 0, 0.59998, 457.7001, 62.20007}, 0.73725, 0.93611, 0},
    {0, {0.59998, 0, 0, 0.59998, 564.4501, 92.05007}, 0.21176, 1.125, 0},
    {0, {0.59998, 0, 0, 0.59998, 549.9501, 38.40007}, 0.36863, 1.06944, 0},
    {0, {1, 0, 0, 1, 469.95, 65.55}, 0.21176, 1.29167, 0},
    {1, {0.39999, 0, 0, 0.39999, 467.10009, 29.95009}, 0.52549, 1.43611, 0.18},
    {3, {-0.4252, 0.26303, -0.26303, -0.4252, 550.09226, 148.25906}, 0.09412, 2.71944, 0},
    {3, {-0.24634, 0.1712, -0.1712, -0.24634, 614.0873, 44.15845}, 0.20784, 2.37778, 0},
    {3, {-0.21066, -0.21356, 0.21356, -0.21066, 482.66687, 103.61796}, 0.07059, 0.93056, 0},
    {2, {1, 0, 0, 1, 163, 674.6}, 1, 0.91667, 0},
    {0, {1, 0, 0, 1, 121.55, 590.7}, 0.94902, 0.65833, 0},
    {0, {0.59998, 0, 0, 0.59998, 74.9001, 580.60007}, 0.94902, 0.86111, 0},
    {0, {0.59998, 0, 0, 0.59998, 175.1001, 666.45007}, 0.94902, 0.86111, 0},
    {0, {0.59998, 0, 0, 0.59998, 102.0501, 637.25007}, 1, 0.69167, 0},
    {0, {0.59998, 0, 0, 0.59998, 115.6501, 658.80007}, 0.50196, 0.74722, 0},
    {0, {0.59998, 0, 0, 0.59998, 99.8501, 563.65007}, 0.50196, 0.74722, 0},
    {0, {0.59998, 0, 0, 0.59998, 166.2001, 641.25007}, 0.50196, 0.74722, 0},
    {0, {0.59998, 0, 0, 0.59998, 131.0501, 569.10007}, 1, 1.27222, 0},
    {0, {0.59998, 0, 0, 0.59998, 144.8001, 615.25007}, 1, 0.31389, 0},
    {0, {0.59998, 0, 0, 0.59998, 128.2501, 596.30007}, 0.50196, 0.56111, 0},
    {0, {0.59998, 0, 0, 0.59998, 69.6501, 594.75007}, 1, 0.31389, 0},
    {0, {0.59998, 0, 0, 0.59998, 167.3001, 570.95007}, 0.50196, 0.44722, 0},
    {0, {1, 0, 0, 1, 159.55, 701.45}, 0.50196, 0.83889, 0},
    {0, {1, 0, 0, 1, 203.85, 608.3}, 0.50196, 0.87778, 0},
    {1, {0.5, 0, 0, 0.5, 87.2, 685.95}, 0.50196, 1.24444, 0},
    {1, {0.29999, 0, 0, 0.29999, 136.55017, 614.30017}, 0.50196, 0.84722, 0.81},
    {1, {0.29999, 0, 0, 0.29999, 213.70017, 647.50017}, 0.50196, 1.00278, 0.23},
    {1, {0.39999, 0, 0, 0.39999, 75.50009, 562.50009}, 1, 0.51111, 0.81},
    {3, {-0.2496, 0.4332, -0.4332, -0.2496, 161.14914, 672.51407}, 0.53333, 1.4, 0},
    {3, {0.06219, 0.29346, -0.29346, 0.06219, 212.19127, 566.19873}, 0.77647, 0.67222, 0},
    {3, {-0.28073, 0.10574, -0.10574, -0.28073, 103.54512, 630.57215}, 0.63529, 0.36111, 0},
    {0, {1, 0, 0, 1, 517.7, 798.35}, 1, 0.26389, 0},
    {0, {0.59998, 0, 0, 0.59998, 476.4501, 788.25007}, 1, 0.46667, 0},
    {0, {0.59998, 0, 0, 0.59998, 576.6501, 874.10007}, 1, 0.46667, 0},
    {0, {0.59998, 0, 0, 0.59998, 497.8001, 844.90007}, 0.50196, 0.29444, 0},
    {0, {0.59998, 0, 0, 0.59998, 526.7501, 776.75007}, 0.50196, 0.875, 0},
    {0, {1, 0, 0, 1, 535.55, 759.75}, 0.50196, 0.425, 0},
    {0, {1, 0, 0, 1, 591.25, 815.95}, 1, 0.48056, 0},
    {3, {0.18066, 0.46619, -0.46619, 0.18066, 529.27608, 868.67014}, 0.81176, 0.55833, 0},
    {3, {0.29999, 0, 0, 0.29999, 443.40028, 826.1653}, 1, 0, 0},
};

static const Placed iidx_front_petals[] = {
    {"34bg_cbb_petal_01", {0.47919, -0.36102, 0.36102, 0.47919, 1190.12513, 306.12733}},
    {"34bg_cbb_petal_06", {0.02042, -0.59964, 0.59964, 0.02042, 188.24521, 158.57347}},
};

static const Placed iidx_lights[] = {
    {"34decide_zinrai_06", {1, 0, 0, 1, -672.45, 628}}, {"34decide_zinrai_06", {1, 0, 0, 1, 736, -44}},  {"34decide_zinrai_06", {1, 0, 0, 1, -5, -203}},
    {"34decide_zinrai_06", {1, 0, 0, 1, 794, -3}},      {"34decide_zinrai_01b", {1, 0, 0, 1, 769, 671}}, {"34decide_zinrai_09", {1, 0, 0, 1, 638, -1}},
};

static const Placed iidx_petals[] = {
    {"34bg_cbb_petal_06", {-0.09158, -0.30823, 0.30823, -0.09158, 1128.41304, 736.38683}},
    {"34bg_cbb_petal_05", {-0.05203, -0.39658, 0.39658, -0.05203, 1622.50399, 813.24424}},
    {"34bg_cbb_petal_04", {-0.48865, -0.07758, 0.07758, -0.48865, 1642.28026, 683.1236}},
    {"34bg_cbb_petal_03", {0.09671, -0.44879, 0.44879, 0.09671, 1137.99327, 1015.68597}},
    {"34bg_cbb_petal_02", {0.37906, -0.25653, 0.25653, 0.37906, 1523.33144, 439.00842}},
    {"34bg_cbb_petal_06", {-0.26028, 0.2627, -0.2627, -0.26028, 966.25416, 358.89789}},
    {"34bg_cbb_petal_05", {-0.14087, 0.37436, -0.37436, -0.14087, 1227.95244, 733.20072}},
    {"34bg_cbb_petal_04", {0.04544, -0.47345, 0.47345, 0.04544, 1275.25945, 499.40038}},
    {"34bg_cbb_petal_03", {-0.06641, 0.37561, -0.37561, -0.06641, 851.98497, 832.07456}},
    {"34bg_cbb_petal_02", {-0.3782, 0.04062, -0.04062, -0.3782, 1382.16776, 276.74915}},
    {"34bg_cbb_petal_01", {0.29126, -0.23843, 0.23843, 0.29126, 1326.87671, 910.86063}},
    {"34bg_cbb_petal_02", {0.43674, -0.01398, 0.01398, 0.43674, 571.14117, 981.86405}},
    {"34bg_cbb_petal_06", {0.05927, 0.38852, -0.38852, 0.05927, 700.77585, 228.28674}},
    {"34bg_cbb_petal_05", {-0.01785, 0.33084, -0.33084, -0.01785, 563.71507, 241.4524}},
    {"34bg_cbb_petal_04", {0.29944, 0.15329, -0.15329, 0.29944, 429.99947, 445.0105}},
    {"34bg_cbb_petal_03", {0.08801, -0.23148, 0.23148, 0.08801, 256.09869, 766.35723}},
    {"34bg_cbb_petal_02", {0.16861, 0.20178, -0.20178, 0.16861, 921.14883, 87.90776}},
    {"34bg_cbb_petal_01", {-0.1835, 0.14407, -0.14407, -0.1835, 326.68638, 179.21217}},
    {"34bg_cbb_petal_03", {0.68753, 0.40897, -0.40897, 0.68753, 463.97246, 66.05659}},
};

static Art iidx_title(const wchar_t *path) {
    IfsArchive file;
    if (!ifs_open(path, file)) return {};
    Art bg = load_art(file, "34title_bg"), chara = load_art(file, "chara_01b");
    if (bg.px.empty() || chara.px.empty()) return {};
    Art c;
    c.w = 1920;
    c.h = 1080;
    c.px.assign(size_t(c.w) * c.h, 0xff000000u);
    auto put = [&](const Art &a, const Affine &m, ArtBlend blend = ArtBlend::Normal, int top = 0, int bottom = 1080, double alpha = 1.0) {
        if (!a.px.empty()) art_place(c, a, m, blend, alpha, top, bottom, 1);
    };
    std::map<std::string, Art> seen;
    auto art = [&](const char *name) -> const Art & {
        auto it = seen.find(name);
        if (it == seen.end()) it = seen.emplace(name, load_art(file, name)).first;
        return it->second;
    };
    put(bg, {1.00098, 0, 0, 1.00098, -0.9375, -0.52734});
    for (auto &l : iidx_lights) put(art_hue(art(l.name), 0.19444), l.m, ArtBlend::Add);
    Art paper = load_art(file, "34title_papertex"), pattern = load_art(file, "34title_patternbg"), line = load_art(file, "34title_gradeline");
    const double sa = 1.00195, sb = -0.00034, sc = 0.00034;
    put(paper, {sa, sb, sc, sa, -1.74442, 930.08203}, ArtBlend::Normal, 928, 972);
    art_shade(c, 973, 1080, 0, 1.0);
    for (int k = 0; k < 18; k++) put(pattern, {sa, sb, sc, sa, -3.14594 + k * 0.0283, 933.68953 + k * 84.51475}, ArtBlend::Normal, 973, 1080);
    art_shade(c, 973, 1080, 0, 0.6);
    put(paper, {sa, sb, sc, sa, -2.25737, -600.95244}, ArtBlend::Normal, 106, 151);
    art_shade(c, 0, 106, 0, 1.0);
    for (int k = 0; k < 18; k++) put(pattern, {sa, sb, sc, sa, -3.68777 + k * 0.0283, -683.51291 + k * 84.51475}, ArtBlend::Normal, 0, 106);
    art_shade(c, 0, 106, 0, 0.6);
    put(art_hue(line, 0.23056), {-sa, -sb, 0.00024, 0.72113, 1922.01952, 971.02912});
    put(line, {sa, sb, 0.00024, 0.72113, -2.02059, 105.78576});
    put(load_art(file, "34title_cb02"), {1, 0, 0, 1, 1.0, 426.3});
    put(load_art(file, "34title_cb01"), {1, 0, 0, 1, 883.65, -1.7});
    for (auto &p : iidx_petals) put(art(p.name), p.m);
    put(chara, {1, 0, 0, 1, -534.0, 10.0});
    for (auto &g : iidx_glints) {
        const Art &a = art(iidx_glint_art[g.art]);
        put(g.hue || g.sat ? art_hue(a, g.hue, g.sat) : a, g.m, ArtBlend::Add, 0, 1080, g.alpha);
    }
    for (auto &p : iidx_front_petals) put(art(p.name), p.m);
    return c;
}

static void iidx_art() {
    title_bg = iidx_title(L"data\\graphic\\0\\title.ifs");
    sub_bg = load_art(L"data\\graphic\\0\\sub_demo.ifs", "34_submonitor");
    if (!title_bg.px.empty()) layers.push_back({&title_bg, 0, 0});
}

static Art art_canvas(int w, int h) {
    Art c;
    c.w = w;
    c.h = h;
    c.px.assign(size_t(w) * h, 0xff000000u);
    return c;
}

static void put_art(Art &c, const Art &a, double s, double x, double y) {
    if (!a.px.empty()) art_place(c, a, {s, 0, 0, s, x, y}, ArtBlend::Normal, 1.0, 0, c.h, 0);
}

static void gitadora_art() {
    IfsArchive ifs;
    if (!ifs_open(L"data\\product\\afp\\afp_title_10_c.ifs", ifs)) return;
    Art bg = load_art(ifs, "tit_warning_bg");
    if (bg.px.empty()) return;
    Art guy = load_art(ifs, "tit_mchr02_00"), drums = load_art(ifs, "tit_mchr01_00"), lead = load_art(ifs, "tit_mchr00_00"), logo = load_art(ifs, "tit_logo_main");
    title_bg = art_canvas(1920, 1080);
    put_art(title_bg, bg, 1, 0, 0);
    put_art(title_bg, guy, 1, 0, 85);
    put_art(title_bg, drums, 1, 1259, 10);
    put_art(title_bg, lead, 1, 73, 26);
    put_art(title_bg, logo, 1, 522, 405);
    layers.push_back({&title_bg, 0, 0});
    sub_bg = art_canvas(800, 1280);
    double cover = 1280.0 / bg.h;
    put_art(sub_bg, bg, cover, (800 - bg.w * cover) / 2, 0);
    put_art(sub_bg, lead, 1, -452, 1280 - lead.h);
    double fit = 760.0 / std::max(1, logo.w);
    put_art(sub_bg, logo, fit, 20, 1280 - logo.h * fit - 60);
}

static HANDLE art_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);

void splash_art_go() {
    if (art_go) SetEvent(art_go);
}

static DWORD WINAPI art_thread(LPVOID) {
    if (current_game() == GameKind::Gitadora) {
        if (art_go) WaitForSingleObject(art_go, 3000);
        gitadora_art();
        art_ready = true;
        fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen art ready (%zu layers)", layers.size());
        return 0;
    }
    if (current_game() == GameKind::Iidx) {
        iidx_art();
        art_ready = true;
        fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen art ready (%zu layers)", layers.size());
        return 0;
    }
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
    early_rect = choose_splash_rect(have_saved, saved_rect, monitors, primary.rcWork, splash_theme().design_w, splash_theme().design_h);
}

static DWORD WINAPI splash_thread(LPVOID) {
    {
        std::wstring dir = cache_dir();
        timing_file = dir + L"boot_timeline.txt";
        window_file = dir + L"window_rect.txt";
        BootTiming timing = read_boot_timing(timing_file, dir + L"boot_seconds.txt");
        BootTiming usual;
        if (current_game() == GameKind::Iidx) {
            usual.warm = boot_plan(6.5, 12.0, 18.4);
            usual.cold = boot_plan(6.9, 20.9, 24.7);
        } else if (current_game() == GameKind::Gitadora) {
            usual.warm = boot_plan(-1, -1, 4.0);
            usual.cold = boot_plan(-1, -1, 9.0);
        }
        pace = BarPace(timing, usual);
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
    order_hook = SetWinEventHook(EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER, nullptr, on_order, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
    focus_hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, on_order, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT);
    if (HANDLE h = CreateThread(nullptr, 0, art_thread, nullptr, 0, nullptr)) {
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(h);
    }
    shell_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (HANDLE h = CreateThread(nullptr, 0, shell_thread, nullptr, 0, nullptr)) CloseHandle(h);
    tick();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    report_stall_now();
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

void splash_finish() {
    sdvx_pace_stop();
    iidx_pace_stop();
    splash_d3d_throttle_present(false);
    finished = true;
}

void splash_abort() {
    sdvx_pace_stop();
    iidx_pace_stop();
    splash_d3d_throttle_present(false);
    aborted = true;
}

bool splash_closed_early() { return aborted; }

void splash_monitor(double hz, double done, bool measuring) {
    if (!started || finished) return;
    monitor_hz = hz;
    monitor_done = done;
    monitor_measuring = measuring;
    double t = now();
    double unset = -1.0;
    monitor_first.compare_exchange_strong(unset, t);
    monitor_seen = t;
}

void splash_caching(const char *what) {
    if (finished || caching_requested.exchange(true)) return;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "caching %s; the loading screen says Caching...", what);
}
