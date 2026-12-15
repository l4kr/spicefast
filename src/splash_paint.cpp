#include "splash_paint.h"

#include <algorithm>
#include <string>
#include <vector>

static const SplashTheme vortex{1080, 1920, 74, 0x050a06, 0x020604, 0x2a4a2c, 0x06100a, 0x1fbf4a, 0xc8ff3c, 0xeaffc0, 0xdcf6cc, 0.72, 0.25, 0.3};
static const SplashTheme iidx{1920, 1080, 50, 0x07040d, 0x030108, 0x4a2a6e, 0x0c0616, 0x8c3cff, 0xff6ad5, 0xffe2f6, 0xf3e4ff, 0.0, 0.25, 0.3};
static const SplashTheme gitadora{1920, 1080, 50, 0x1c1036, 0x130a28, 0x6a4fc4, 0x22143f, 0x7b4dff, 0xff8a2b, 0xffe6cc, 0xf2ecff, 0.85, 0.08, 0.12, true};
static const SplashTheme *current = &vortex;

const SplashTheme &vortex_theme() { return vortex; }
const SplashTheme &iidx_theme() { return iidx; }
const SplashTheme &gitadora_theme() { return gitadora; }
void splash_set_theme(const SplashTheme &theme) { current = &theme; }
const SplashTheme &splash_theme() { return *current; }

double splash_fade_start(const SplashTheme &theme) { return theme.fill_while_fading ? 0.0 : theme.finish_fill; }

SplashFinish splash_finish(const SplashTheme &theme, double since) {
    SplashFinish f;
    double start = splash_fade_start(theme);
    f.fill = std::min(1.0, std::max(0.0, since) / theme.finish_fill);
    if (since > start) f.alpha = std::max(0.0, 1.0 - (since - start) / theme.finish_fade);
    f.closed = since > std::max(theme.finish_fill, start + theme.finish_fade);
    return f;
}

SplashLayout splash_layout(int w, int h) {
    SplashLayout l;
    l.box = fit_art(w, h, current->design_w, current->design_h);
    l.vis = visible_art(w, h, l.box);
    int vw = l.vis.right - l.vis.left, vh = l.vis.bottom - l.vis.top;
    l.bar_w = vw * current->bar_percent / 100;
    l.bar_h = std::max(6, vh / 150);
    l.bar_x = l.vis.left + (vw - l.bar_w) / 2;
    l.bar_y = l.vis.top + vh * 90 / 100;
    return l;
}

RECT splash_bar_area(int w, int h) {
    SplashLayout l = splash_layout(w, h);
    if (l.bar_w <= 0) return {};
    return {std::max(l.bar_x - 2, 0), std::max(l.bar_y - 3, 0), std::min(l.bar_x + l.bar_w + 2, w), std::min(l.bar_y + l.bar_h + 3, h)};
}

uint32_t splash_mix(uint32_t a, uint32_t b, double t) {
    auto ch = [&](int s) { return uint32_t(((a >> s) & 255) * (1 - t) + ((b >> s) & 255) * t + 0.5) << s; };
    return ch(16) | ch(8) | ch(0);
}

void splash_fill(uint32_t *px, int w, int h, RECT r, uint32_t color) {
    r.left = std::max<LONG>(r.left, 0);
    r.top = std::max<LONG>(r.top, 0);
    r.right = std::min<LONG>(r.right, w);
    r.bottom = std::min<LONG>(r.bottom, h);
    for (int y = r.top; y < r.bottom; y++)
        for (int x = r.left; x < r.right; x++) px[size_t(y) * w + x] = color;
}

void splash_paint_bar(uint32_t *px, int w, int h, double p) {
    SplashLayout l = splash_layout(w, h);
    int bx = l.bar_x, by = l.bar_y, bw = l.bar_w, bh = l.bar_h;
    if (bw <= 0) return;
    const SplashTheme &t = *current;
    splash_fill(px, w, h, {bx - 2, by - 2, bx + bw + 2, by + bh + 2}, t.edge);
    splash_fill(px, w, h, {bx, by, bx + bw, by + bh}, t.track);
    int filled = int(bw * std::clamp(p, 0.0, 1.0));
    for (int x = 0; x < filled; x++) {
        uint32_t c = splash_mix(t.from, t.to, double(x) / bw);
        splash_fill(px, w, h, {bx + x, by, bx + x + 1, by + bh}, c);
        splash_fill(px, w, h, {bx + x, by, bx + x + 1, by + 1}, splash_mix(c, 0xffffff, 0.55));
    }
    if (filled > 0) splash_fill(px, w, h, {bx + filled - 2, by - 3, bx + filled, by + bh + 3}, t.head);
}

struct CaptionBox {
    RECT area{};
    int font = 0, shadow = 0;
};

static CaptionBox caption_box(int w, int h) {
    SplashLayout l = splash_layout(w, h);
    CaptionBox c;
    if (l.bar_w <= 0) return c;
    int vh = l.vis.bottom - l.vis.top;
    c.font = std::max(14, vh / 42);
    c.shadow = std::max(1, vh / 640);
    int bottom = l.bar_y - std::max(8, vh / 70) + c.shadow;
    c.area = {std::max<LONG>(l.vis.left, 0), std::max(0, bottom - c.font * 3 / 2 - c.shadow), std::min<LONG>(l.vis.right, w), std::max(0, bottom)};
    return c;
}

RECT splash_status_area(int w, int h) {
    RECT bar = splash_bar_area(w, h);
    CaptionBox c = caption_box(w, h);
    if (bar.right <= bar.left || c.area.right <= c.area.left) return bar;
    return {std::min(bar.left, c.area.left), std::min(bar.top, c.area.top), std::max(bar.right, c.area.right), std::max(bar.bottom, c.area.bottom)};
}

struct CaptionMask {
    std::wstring text;
    int w = 0, h = 0;
    const SplashTheme *theme = nullptr;
    RECT area{};
    std::vector<uint8_t> shade, ink;
};

static void render_mask(CaptionMask &m, const CaptionBox &c) {
    int cw = c.area.right - c.area.left, ch = c.area.bottom - c.area.top;
    m.area = c.area;
    m.shade.assign(size_t(std::max(0, cw)) * std::max(0, ch), 0);
    m.ink = m.shade;
    if (m.text.empty() || cw <= 0 || ch <= 0) return;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), cw, -ch, 1, 32, BI_RGB};
    void *bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) {
        DeleteDC(dc);
        return;
    }
    HGDIOBJ old_bmp = SelectObject(dc, bmp);
    HFONT font = CreateFontW(-c.font, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                             DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ old_font = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    auto px = static_cast<uint32_t *>(bits);
    for (int pass = 0; pass < 2; pass++) {
        std::fill(px, px + size_t(cw) * ch, 0u);
        int o = pass == 0 ? c.shadow : 0;
        RECT r{o, 0, cw + o, ch - c.shadow + o};
        DrawTextW(dc, m.text.c_str(), -1, &r, DT_CENTER | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
        GdiFlush();
        auto &dst = pass == 0 ? m.shade : m.ink;
        for (size_t i = 0; i < dst.size(); i++) dst[i] = uint8_t((px[i] >> 8) & 255);
    }
    SelectObject(dc, old_font);
    SelectObject(dc, old_bmp);
    DeleteObject(font);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void splash_paint_status(uint32_t *px, int w, int h, double p, const wchar_t *text) {
    thread_local CaptionMask mask;
    std::wstring want = text ? text : L"";
    if (mask.text != want || mask.w != w || mask.h != h || mask.theme != current) {
        mask.text = want;
        mask.w = w;
        mask.h = h;
        mask.theme = current;
        render_mask(mask, caption_box(w, h));
    }
    int cw = mask.area.right - mask.area.left;
    if (!mask.text.empty())
        for (int y = mask.area.top; y < mask.area.bottom; y++)
            for (int x = mask.area.left; x < mask.area.right; x++) {
                size_t i = size_t(y - mask.area.top) * cw + (x - mask.area.left);
                if (!mask.shade[i] && !mask.ink[i]) continue;
                uint32_t &d = px[size_t(y) * w + x];
                uint32_t v = splash_mix(d & 0xffffff, 0, mask.shade[i] / 255.0);
                d = splash_mix(v, current->caption, mask.ink[i] / 255.0);
            }
    splash_paint_bar(px, w, h, p);
}
