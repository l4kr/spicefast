#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <thread>
#include <vector>

#include "../src/splash_d3d.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) failures++;
}

void fb_log(int, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vprintf(fmt, ap);
    va_end(ap);
    std::printf("\n");
}

double fb_uptime() { return GetTickCount64() / 1000.0; }

static const uint32_t art = 0xc03020;

static uint32_t on_screen(IDirect3DDevice9Ex *dev, int w, int h) {
    IDirect3DSurface9 *sys = nullptr;
    uint32_t out = 0xdeadbeef;
    if (SUCCEEDED(dev->CreateOffscreenPlainSurface(w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && SUCCEEDED(dev->GetFrontBufferData(0, sys))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            out = static_cast<uint32_t *>(lr.pBits)[size_t(h / 3) * (lr.Pitch / 4) + w / 2] & 0xffffff;
            sys->UnlockRect();
        }
    }
    if (sys) sys->Release();
    return out;
}

static void black_frames(IDirect3DDevice9Ex *dev, int ms) {
    ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
        dev->BeginScene();
        dev->EndScene();
        dev->Present(nullptr, nullptr, nullptr, nullptr);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(16);
    }
}

static void idle(int ms) {
    ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(16);
    }
}

int main(int argc, char **argv) {
    splash_d3d_arm();
    if (!LoadLibraryA(argc > 1 ? argv[1] : "out\\soundvoltex.dll")) {
        std::printf("FAIL: stand-in game module missing\n");
        return 1;
    }
    IDirect3D9Ex *d3d = nullptr;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d))) {
        std::printf("SKIP: no Direct3D 9Ex\n");
        return 0;
    }
    D3DDISPLAYMODEEX mode{sizeof(mode)};
    d3d->GetAdapterDisplayModeEx(D3DADAPTER_DEFAULT, &mode, nullptr);
    int w = int(mode.Width), h = int(mode.Height);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"spicefast-fullscreen-test";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"spicefast fullscreen test", WS_POPUP | WS_VISIBLE, 0, 0, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    SetForegroundWindow(hwnd);

    std::atomic<bool> stop{false};
    std::thread splash([&] {
        bool sent = false;
        while (!stop) {
            SIZE sizes[2];
            int n = splash_d3d_heads(sizes, 2);
            if (n > 0 && !sent) {
                splash_d3d_frame(0, std::vector<uint32_t>(size_t(sizes[0].cx) * sizes[0].cy, art), sizes[0].cx, sizes[0].cy);
                sent = true;
            }
            if (n > 0) splash_d3d_show(0.5, 255, L"");
            Sleep(16);
        }
    });

    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = w;
    pp.BackBufferHeight = h;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 1;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;
    pp.Windowed = FALSE;
    pp.FullScreen_RefreshRateInHz = mode.RefreshRate;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9Ex *dev = nullptr;
    HRESULT hr = d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd, D3DCREATE_MULTITHREADED | D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &mode, &dev);
    if (FAILED(hr)) {
        stop = true;
        splash.join();
        std::printf("SKIP: could not go exclusive fullscreen (0x%08lx)\n", hr);
        return 0;
    }
    SIZE sizes[2];
    check(splash_d3d_heads(sizes, 2) == 1, "the loading screen takes over the screen when the game goes exclusive fullscreen");

    idle(1500);
    check(on_screen(dev, w, h) == art, "while the fullscreen game draws nothing, the screen shows the loading screen instead of black");

    black_frames(dev, 1000);
    check(on_screen(dev, w, h) == art, "black frames the fullscreen game draws during boot are covered by the loading screen");

    stop = true;
    splash.join();
    splash_d3d_close();
    black_frames(dev, 300);
    check(on_screen(dev, w, h) == 0, "after boot the fullscreen game's own frames are on screen");

    dev->Release();
    d3d->Release();
    DestroyWindow(hwnd);
    if (failures) {
        std::printf("%d fullscreen check(s) failed\n", failures);
        return 1;
    }
    std::printf("fullscreen splash ok\n");
    return 0;
}
