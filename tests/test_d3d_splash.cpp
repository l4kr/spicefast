#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstdarg>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../src/splash_d3d.h"
#include "../src/splash_paint.h"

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

static const int W = 270, H = 480;
static const uint32_t art = 0xc03020, game = 0x0000ff;

static uint32_t pixel(IDirect3DDevice9Ex *dev, int x, int y) {
    IDirect3DSurface9 *bb = nullptr, *sys = nullptr;
    uint32_t out = 0xdeadbeef;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) &&
        SUCCEEDED(dev->CreateOffscreenPlainSurface(W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            out = static_cast<uint32_t *>(lr.pBits)[size_t(y) * (lr.Pitch / 4) + x] & 0xffffff;
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release();
    if (bb) bb->Release();
    return out;
}

static int differing(IDirect3DDevice9Ex *dev, RECT r, uint32_t from) {
    IDirect3DSurface9 *bb = nullptr, *sys = nullptr;
    int n = -1;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) &&
        SUCCEEDED(dev->CreateOffscreenPlainSurface(W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            n = 0;
            for (int y = r.top; y < r.bottom; y++)
                for (int x = r.left; x < r.right; x++)
                    if ((static_cast<uint32_t *>(lr.pBits)[size_t(y) * (lr.Pitch / 4) + x] & 0xffffff) != from) n++;
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release();
    if (bb) bb->Release();
    return n;
}

static bool near_color(uint32_t a, uint32_t b, int tol) {
    for (int s = 0; s < 24; s += 8)
        if (std::abs(int((a >> s) & 255) - int((b >> s) & 255)) > tol) return false;
    return true;
}

static void game_frame(IDirect3DDevice9Ex *dev) {
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000 | game, 1.0f, 0);
    dev->BeginScene();
    dev->EndScene();
    dev->Present(nullptr, nullptr, nullptr, nullptr);
}

int main() {
    if (!LoadLibraryA("out\\soundvoltex.dll")) {
        std::printf("FAIL: build out\\soundvoltex.dll first\n");
        return 1;
    }
    splash_d3d_arm();
    splash_d3d_warm_driver();
    splash_d3d_warm_driver();
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"spicefast-d3d-test";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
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
    HMODULE self = GetModuleHandleW(nullptr), owner = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>((*reinterpret_cast<void ***>(d3d))[20]), &owner);
    check(owner == self, "the loading screen watches the game create its display");
    for (int i = 0; i < 300 && splash_d3d_warm_holding(); i++) Sleep(10);
    check(!splash_d3d_warm_holding(), "a driver warm-up racing the game's own display gives its device back");
    SIZE sizes[4];
    check(splash_d3d_heads(sizes, 4) == 1, "a windowed game gets the loading screen drawn inside its own display");
    check(splash_d3d_attach(dev, true), "the loading screen stays attached to the game's display");
    check(splash_d3d_heads(sizes, 4) == 1 && sizes[0].cx == W && sizes[0].cy == H, "the loading screen learns the game's screen size");
    check(!splash_d3d_covering(0), "the game's screen is not counted as covered before the loading screen reaches it");
    splash_d3d_frame(0, std::vector<uint32_t>(size_t(W) * H, art), W, H);

    splash_d3d_show(0.5, 255, L"");
    check(splash_d3d_self_presents() == 1, "while the game shows nothing, the loading screen presents itself");
    check(splash_d3d_covering(0), "once presented, the game's screen counts as covered so the separate loading window can go");
    check(!splash_d3d_covering(1), "a screen the game does not have is never counted as covered");
    check(pixel(dev, W / 2, H / 3) == art, "the loading screen fills the game's screen while the game is busy");
    RECT bar = splash_bar_area(W, H);
    int bx = (bar.left + bar.right) / 2 - (bar.right - bar.left) / 4, by = (bar.top + bar.bottom) / 2;
    check(pixel(dev, bx, by) != art, "the progress bar is drawn on the game's screen");

    game_frame(dev);
    check(pixel(dev, W / 2, H / 3) == art, "frames the game draws during boot stay covered by the loading screen");
    IDirect3DSwapChain9 *chain = nullptr;
    dev->GetSwapChain(0, &chain);
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000 | game, 1.0f, 0);
    chain->Present(nullptr, nullptr, nullptr, nullptr, 0);
    chain->Release();
    check(pixel(dev, W / 2, H / 3) == art, "frames the game presents through its screen's swap chain stay covered too");
    splash_d3d_show(0.5, 255, L"");
    check(splash_d3d_self_presents() == 1, "the loading screen does not present over a game that is presenting");

    Sleep(80);
    dev->BeginScene();
    splash_d3d_show(0.6, 255, L"");
    check(splash_d3d_self_presents() == 1, "the loading screen never presents in the middle of the game's frame");
    dev->EndScene();
    splash_d3d_show(0.6, 255, L"");
    check(splash_d3d_self_presents() == 2, "the loading screen presents again once the game's frame is done");

    RECT status = splash_status_area(W, H);
    status.bottom = bar.top;
    check(differing(dev, status, art) == 0, "without a caption the space above the bar shows the art");
    Sleep(80);
    splash_d3d_show(0.6, 255, L"Checking display: 120.0064 Hz");
    check(differing(dev, status, art) > 50, "a caption appears above the bar on the game's screen as soon as it is set");
    Sleep(80);
    splash_d3d_show(0.6, 255, L"");
    check(differing(dev, status, art) == 0, "a cleared caption leaves the art clean again");

    Sleep(80);
    std::atomic<bool> stop{false};
    std::atomic<int> clobbered{0};
    std::thread game_thread([&] {
        for (DWORD i = 0; !stop; i++) {
            dev->SetRenderState(D3DRS_TEXTUREFACTOR, i);
            dev->SetRenderState(D3DRS_ALPHABLENDENABLE, i & 1);
            DWORD factor = 0, blend = 0;
            dev->GetRenderState(D3DRS_TEXTUREFACTOR, &factor);
            dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
            if (factor != i || blend != (i & 1)) clobbered++;
        }
    });
    int before = splash_d3d_self_presents();
    for (int i = 0; i < 300; i++) splash_d3d_show(0.7, 255, L"");
    stop = true;
    game_thread.join();
    check(splash_d3d_self_presents() > before, "the loading screen keeps presenting while the game sets up its frame on another thread");
    check(clobbered == 0, "presenting the loading screen never changes the game's render state under it");

    HWND sub = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    D3DPRESENT_PARAMETERS sp = pp;
    sp.BackBufferWidth = sp.BackBufferHeight = 64;
    sp.hDeviceWindow = sub;
    IDirect3DSwapChain9 *extra = nullptr;
    check(SUCCEEDED(dev->CreateAdditionalSwapChain(&sp, &extra)) && extra, "a second window gets its own swap chain like spice's windowed sub screen");
    splash_d3d_show(0.9, 128, L"");
    dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000 | game, 1.0f, 0);
    if (extra) extra->Present(nullptr, nullptr, nullptr, nullptr, 0);
    dev->Present(nullptr, nullptr, nullptr, nullptr);
    if (extra) extra->Release();
    uint32_t half = 0x60188f;
    check(near_color(pixel(dev, W / 2, H / 3), half, 3), "the fade out blends the loading screen over the game");

    int presented = splash_d3d_self_presents();
    splash_d3d_close();
    game_frame(dev);
    check(pixel(dev, W / 2, H / 3) == game, "after the loading screen closes the game's frames show untouched");
    Sleep(80);
    splash_d3d_show(1.0, 255, L"");
    check(splash_d3d_self_presents() == presented, "a closed loading screen never presents again");
    check(!splash_d3d_attach(dev, true), "a closed loading screen never comes back on a new display");

    dev->Release();
    d3d->Release();
    DestroyWindow(hwnd);
    if (failures) {
        std::printf("%d d3d splash check(s) failed\n", failures);
        return 1;
    }
    std::printf("d3d splash ok\n");
    return 0;
}
