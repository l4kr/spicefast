#include <windows.h>
#include <d3d9.h>

#include <cstdarg>
#include <cstdio>
#include <vector>

#include "../src/splash_d3d.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

void fb_log(int, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}

double fb_uptime() { return GetTickCount64() / 1000.0; }

static const int W = 3840, H = 2160, SW = 800, SH = 1280;
static const uint32_t art = 0xc03020, touch_art = 0x2040c0, game = 0x0000ff;

static uint32_t pixel(IDirect3DDevice9Ex *dev, IDirect3DSurface9 *bb, int x, int y) {
    D3DSURFACE_DESC desc;
    IDirect3DSurface9 *sys = nullptr;
    uint32_t out = 0xdeadbeef;
    if (SUCCEEDED(bb->GetDesc(&desc)) && SUCCEEDED(dev->CreateOffscreenPlainSurface(desc.Width, desc.Height, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            out = static_cast<uint32_t *>(lr.pBits)[size_t(y) * (lr.Pitch / 4) + x] & 0xffffff;
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release();
    return out;
}

static uint32_t main_pixel(IDirect3DDevice9Ex *dev, int x, int y) {
    IDirect3DSurface9 *bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return 0xdeadbeef;
    uint32_t c = pixel(dev, bb, x, y);
    bb->Release();
    return c;
}

static uint32_t chain_pixel(IDirect3DDevice9Ex *dev, IDirect3DSwapChain9 *chain, int x, int y) {
    IDirect3DSurface9 *bb = nullptr;
    if (FAILED(chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb))) return 0xdeadbeef;
    uint32_t c = pixel(dev, bb, x, y);
    bb->Release();
    return c;
}

static void touch_frame(IDirect3DDevice9Ex *dev, IDirect3DSwapChain9 *chain) {
    IDirect3DSurface9 *bb = nullptr, *old = nullptr;
    dev->GetRenderTarget(0, &old);
    if (SUCCEEDED(chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
        dev->SetRenderTarget(0, bb);
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000 | game, 1.0f, 0);
        bb->Release();
    }
    if (old) {
        dev->SetRenderTarget(0, old);
        old->Release();
    }
    chain->Present(nullptr, nullptr, nullptr, nullptr, 0);
}

static HWND window(const wchar_t *cls, const wchar_t *title, int w, int h) {
    return CreateWindowExW(0, cls, title, WS_POPUP, 0, 0, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

static IDirect3DSwapChain9 *add_chain(IDirect3DDevice9Ex *dev, D3DPRESENT_PARAMETERS pp, HWND hwnd, int w, int h) {
    pp.BackBufferWidth = w;
    pp.BackBufferHeight = h;
    pp.hDeviceWindow = hwnd;
    IDirect3DSwapChain9 *chain = nullptr;
    if (FAILED(dev->CreateAdditionalSwapChain(&pp, &chain))) return nullptr;
    return chain;
}

int main() {
    if (!LoadLibraryA("out\\gdxg.dll")) {
        std::printf("FAIL: build out\\gdxg.dll first\n");
        return 1;
    }
    splash_d3d_shrink_large(true);
    splash_d3d_arm();
    splash_d3d_warm_driver();
    for (int i = 0; i < 300 && !splash_d3d_warm_holding(); i++) Sleep(10);
    check(splash_d3d_warm_holding(), "the graphics driver is loaded ahead of the game");
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"spicefast-d3d-gitadora";
    RegisterClassW(&wc);
    HWND hwnd = window(wc.lpszClassName, L"GITADORA", 960, 540);
    IDirect3D9Ex *d3d = nullptr;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d))) {
        std::printf("SKIP: no Direct3D 9Ex\n");
        return 0;
    }
    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = W;
    pp.BackBufferHeight = H;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_COPY;
    pp.hDeviceWindow = hwnd;
    pp.Windowed = TRUE;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9Ex *dev = nullptr;
    if (FAILED(d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_MULTITHREADED | D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, nullptr, &dev))) {
        std::printf("SKIP: no Direct3D 9Ex device\n");
        return 0;
    }
    for (int i = 0; i < 200 && splash_d3d_warm_holding(); i++) Sleep(10);
    check(!splash_d3d_warm_holding(), "the warm-up gives its device back once the game has its own");
    SIZE sizes[4];
    check(splash_d3d_heads(sizes, 4) == 1, "Gitadora gets the loading screen drawn inside its own display");
    check(sizes[0].cx == W / 2 && sizes[0].cy == H / 2, "Gitadora's 4K screen gets a 1080p loading screen, a quarter of the memory");
    splash_d3d_frame(0, std::vector<uint32_t>(size_t(W / 2) * (H / 2), art), W / 2, H / 2);

    IDirect3DSwapChain9 *left = add_chain(dev, pp, window(wc.lpszClassName, L"LEFT", 64, 64), 108, 192);
    check(left && splash_d3d_heads(sizes, 4) == 1, "the side panels never take the loading screen");
    IDirect3DSwapChain9 *touch = add_chain(dev, pp, window(wc.lpszClassName, L"SMALL", 80, 128), SW, SH);
    check(touch && splash_d3d_heads(sizes, 4) == 2 && sizes[1].cx == SW && sizes[1].cy == SH, "the touch screen gets the loading screen at its own size");
    splash_d3d_frame(1, std::vector<uint32_t>(size_t(SW) * SH, touch_art), SW, SH);

    splash_d3d_show(0.5, 255, L"");
    check(main_pixel(dev, W / 2, H / 3) == art, "the 4K screen shows the loading screen while the game is busy");
    check(main_pixel(dev, W - 2, 2) == art && main_pixel(dev, 1, H / 2) == art, "the scaled-up loading screen fills the whole 4K screen");
    check(!splash_d3d_covering(1), "the touch screen is not counted as covered before the game draws it");

    splash_d3d_show(0.5, 255, L"");
    if (touch) touch_frame(dev, touch);
    check(touch && chain_pixel(dev, touch, SW / 2, SH / 2) == touch_art, "frames the game draws on the touch screen stay covered by the loading screen");
    check(splash_d3d_covering(1), "once drawn, the touch screen counts as covered so the separate loading window can go");
    if (left) touch_frame(dev, left);
    check(left && chain_pixel(dev, left, 50, 50) == game, "the side panels show what the game draws");

    splash_d3d_close();
    if (touch) touch_frame(dev, touch);
    check(touch && chain_pixel(dev, touch, SW / 2, SH / 2) == game, "after the loading screen closes the touch screen shows the game untouched");

    if (touch) touch->Release();
    if (left) left->Release();
    dev->Release();
    d3d->Release();
    DestroyWindow(hwnd);
    if (failures) {
        std::printf("%d gitadora d3d check(s) failed\n", failures);
        return 1;
    }
    std::printf("gitadora d3d splash ok\n");
    return 0;
}
