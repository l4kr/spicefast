#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "MinHook.h"
#include "spicesdk.h"
#include "splash_d3d.h"
#include "splash_paint.h"

void fb_log(int level, const char *fmt, ...);
double fb_uptime();

using CreateExFn = HRESULT(WINAPI *)(UINT, IDirect3D9Ex **);
using CreateDeviceExFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3D9Ex *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, D3DDISPLAYMODEEX *,
                                                      IDirect3DDevice9Ex **);
using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
using PresentExFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9Ex *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
using SceneFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *);
using ChainPresentFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DSwapChain9 *, const RECT *, const RECT *, HWND, const RGNDATA *, DWORD);
using AddChainFn = HRESULT(STDMETHODCALLTYPE *)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *, IDirect3DSwapChain9 **);

struct Head {
    int w = 0, h = 0, bw = 0, bh = 0;
    bool bar = false, ready = false, full = false, drawn = false, reached = false;
    double painted = -1;
    int painted_px = -1;
    std::wstring painted_text;
    std::vector<uint32_t> base, shown;
    IDirect3DTexture9 *sys = nullptr, *vid = nullptr;
    IDirect3DSurface9 *plain = nullptr;
    IDirect3DSwapChain9 *chain = nullptr;
};

struct Vertex {
    float x, y, z, rhw, u, v;
};

static std::mutex gate;
static std::mutex observer_gate;
static PresentObserver observer{};
static std::atomic<void (*)(IDirect3DDevice9 *, IDirect3DSwapChain9 *, double, double, HRESULT)> observer_present{nullptr};
static std::atomic<bool> observer_active{false};
static std::atomic<IDirect3DDevice9 *> main_device{nullptr};
static std::atomic<IDirect3DSwapChain9 *> main_chain{nullptr};
static std::atomic<IDirect3DDevice9Ex *> device{nullptr};
static IDirect3DStateBlock9 *state = nullptr;
static bool threaded = false;
static std::atomic<bool> shrink_large{false};
static std::atomic<bool> active{false}, done{false}, release_pending{false}, in_scene{false};
static std::vector<Head> heads;
static double progress = 0;
static std::wstring status;
static uint8_t alpha = 255;
static std::atomic<LONGLONG> last_game{0}, last_show{0};
static std::atomic<int> self_count{0}, covered{0}, throttled_skips{0};
static std::atomic<bool> throttle_present{false};
static std::atomic<LONGLONG> last_throttled_present[2]{{0}, {0}};
static LONGLONG last_frame = 0, mid_frame_since = 0, bar_changed = 0;
static double longest_gap = 0, longest_mid_frame = 0, longest_still = 0;
static thread_local bool ours = false;

static CreateExFn create_ex_orig;
static CreateDeviceExFn device_ex_orig;
static PresentFn present_orig;
static PresentExFn present_ex_orig;
static SceneFn begin_orig, end_orig;
static ChainPresentFn chain_present_orig, extra_present_orig;
static AddChainFn add_chain_orig;

#ifdef SPICEFAST_RECORD
#include "d3d_record.h"
static void record(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain) {
    static thread_local bool busy = false;
    if (busy) return;
    busy = true;
    d3d_record(dev, chain);
    busy = false;
}
static constexpr bool recording = true;
#else
static void record(IDirect3DDevice9 *, IDirect3DSwapChain9 *) {}
static constexpr bool recording = false;
#endif

static LONGLONG ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static double qpc_seconds() {
    static double inv_freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * inv_freq;
}

static double since(LONGLONG then) {
    static LONGLONG freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return double(ticks() - then) / freq;
}

static void **vtable(void *obj) { return *static_cast<void ***>(obj); }

static bool hook_at(void *target, void *detour, void **orig) {
    MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) return false;
    return MH_CreateHook(target, detour, orig) == MH_OK && MH_EnableHook(target) == MH_OK;
}

template <class T> static void drop(T *&p) {
    if (p) p->Release();
    p = nullptr;
}

static void release_locked() {
    for (auto &h : heads) {
        drop(h.sys);
        drop(h.vid);
        drop(h.plain);
        drop(h.chain);
    }
    heads.clear();
    drop(state);
    if (auto dev = device.exchange(nullptr)) dev->Release();
    release_pending = false;
}

static bool upload(IDirect3DDevice9Ex *dev, Head &h) {
    if (!h.vid) {
        if (FAILED(dev->CreateTexture(h.w, h.h, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &h.sys, nullptr)) ||
            FAILED(dev->CreateTexture(h.w, h.h, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &h.vid, nullptr)) ||
            FAILED(dev->CreateOffscreenPlainSurface(h.w, h.h, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &h.plain, nullptr))) {
            drop(h.sys);
            drop(h.vid);
            drop(h.plain);
            return false;
        }
        h.full = true;
    }
    bool moved = h.bar && (progress != h.painted || status != h.painted_text);
    if (!h.full && !moved) return true;
    RECT area = h.full ? RECT{0, 0, h.w, h.h} : splash_status_area(h.w, h.h);
    if (area.right <= area.left || area.bottom <= area.top) return true;
    if (h.bar) {
        for (int y = area.top; y < area.bottom; y++)
            std::memcpy(&h.shown[size_t(y) * h.w + area.left], &h.base[size_t(y) * h.w + area.left], size_t(area.right - area.left) * 4);
        splash_paint_status(h.shown.data(), h.w, h.h, progress, status.c_str());
        SplashLayout l = splash_layout(h.w, h.h);
        int px = int(l.bar_w * std::clamp(progress, 0.0, 1.0));
        if (px != h.painted_px) {
            if (bar_changed) longest_still = std::max(longest_still, since(bar_changed));
            bar_changed = ticks();
            h.painted_px = px;
        }
        h.painted = progress;
        h.painted_text = status;
    }
    D3DLOCKED_RECT lr;
    if (FAILED(h.sys->LockRect(0, &lr, &area, 0))) return false;
    for (int y = area.top; y < area.bottom; y++)
        std::memcpy(static_cast<uint8_t *>(lr.pBits) + size_t(y - area.top) * lr.Pitch, &h.shown[size_t(y) * h.w + area.left], size_t(area.right - area.left) * 4);
    h.sys->UnlockRect(0);
    h.sys->AddDirtyRect(&area);
    IDirect3DSurface9 *level = nullptr;
    POINT at{area.left, area.top};
    bool ok = SUCCEEDED(dev->UpdateTexture(h.sys, h.vid)) && SUCCEEDED(h.sys->GetSurfaceLevel(0, &level)) &&
              SUCCEEDED(dev->UpdateSurface(level, &area, h.plain, &at));
    if (level) level->Release();
    if (!ok) return false;
    h.full = false;
    return true;
}

static void draw(IDirect3DDevice9Ex *dev, Head &h, IDirect3DSurface9 *target) {
    dev->SetRenderTarget(0, target);
    D3DVIEWPORT9 vp{0, 0, DWORD(h.bw), DWORD(h.bh), 0.0f, 1.0f};
    dev->SetViewport(&vp);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    dev->SetTexture(0, h.vid);
    for (DWORD s = 1; s < 8; s++) dev->SetTexture(s, nullptr);
    const DWORD rs[][2] = {
        {D3DRS_ZENABLE, FALSE}, {D3DRS_ZWRITEENABLE, FALSE}, {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE},
        {D3DRS_CULLMODE, D3DCULL_NONE}, {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_LIGHTING, FALSE}, {D3DRS_FOGENABLE, FALSE},
        {D3DRS_SCISSORTESTENABLE, FALSE}, {D3DRS_COLORWRITEENABLE, 0xF}, {D3DRS_SRGBWRITEENABLE, FALSE}, {D3DRS_CLIPPING, TRUE},
        {D3DRS_SEPARATEALPHABLENDENABLE, FALSE}, {D3DRS_ALPHABLENDENABLE, alpha < 255}, {D3DRS_SRCBLEND, D3DBLEND_SRCALPHA},
        {D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA}, {D3DRS_BLENDOP, D3DBLENDOP_ADD}, {D3DRS_TEXTUREFACTOR, D3DCOLOR_ARGB(alpha, 255, 255, 255)},
    };
    for (auto &r : rs) dev->SetRenderState(D3DRENDERSTATETYPE(r[0]), r[1]);
    dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
    dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    D3DTEXTUREFILTERTYPE filter = h.bw == h.w && h.bh == h.h ? D3DTEXF_POINT : D3DTEXF_LINEAR;
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, filter);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, filter);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    float w = float(h.bw) - 0.5f, hh = float(h.bh) - 0.5f;
    Vertex v[4] = {{-0.5f, -0.5f, 0, 1, 0, 0}, {w, -0.5f, 0, 1, 1, 0}, {-0.5f, hh, 0, 1, 0, 1}, {w, hh, 0, 1, 1, 1}};
    if (SUCCEEDED(begin_orig(dev))) {
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vertex));
        end_orig(dev);
    }
}

static bool uploaded(IDirect3DDevice9Ex *dev) {
    if (!dev || !active || alpha == 0 || since(last_show) > 1.0) return false;
    bool any = false;
    for (auto &h : heads) any |= h.ready && upload(dev, h);
    return any;
}

static HRESULT back_buffer(IDirect3DDevice9Ex *dev, const Head &h, UINT i, IDirect3DSurface9 **bb) {
    return h.chain ? h.chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, bb) : dev->GetBackBuffer(i, 0, D3DBACKBUFFER_TYPE_MONO, bb);
}

static bool copy_locked() {
    IDirect3DDevice9Ex *dev = device;
    if (alpha != 255 || !uploaded(dev)) return false;
    bool drew = false;
    for (UINT i = 0; i < heads.size(); i++) {
        Head &h = heads[i];
        IDirect3DSurface9 *bb = nullptr;
        if (h.chain || !h.ready || !h.plain || FAILED(dev->GetBackBuffer(i, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) continue;
        D3DSURFACE_DESC desc;
        if (SUCCEEDED(bb->GetDesc(&desc)) && int(desc.Width) == h.bw && int(desc.Height) == h.bh &&
            SUCCEEDED(dev->StretchRect(h.plain, nullptr, bb, nullptr, h.bw == h.w && h.bh == h.h ? D3DTEXF_NONE : D3DTEXF_LINEAR)))
            drew = h.drawn = true;
        bb->Release();
    }
    return drew;
}

constexpr int no_heads = -2, device_heads = -1;

static void presented_locked(HRESULT hr, int scope) {
    if (SUCCEEDED(hr) && active) {
        if (last_frame) longest_gap = std::max(longest_gap, since(last_frame));
        last_frame = ticks();
    }
    for (UINT i = 0; i < heads.size(); i++) {
        Head &h = heads[i];
        if (scope == no_heads || (scope == device_heads ? h.chain != nullptr : int(i) != scope)) continue;
        if (h.drawn && SUCCEEDED(hr)) h.reached = true;
        h.drawn = false;
    }
}

static bool render_locked(int only) {
    IDirect3DDevice9Ex *dev = device;
    if (!uploaded(dev) || !state || FAILED(state->Capture())) return false;
    IDirect3DSurface9 *targets[4] = {}, *depth = nullptr;
    for (DWORD i = 0; i < 4; i++) dev->GetRenderTarget(i, &targets[i]);
    dev->GetDepthStencilSurface(&depth);
    dev->SetDepthStencilSurface(nullptr);
    for (DWORD i = 1; i < 4; i++)
        if (targets[i]) dev->SetRenderTarget(i, nullptr);
    bool drew = false;
    for (UINT i = 0; i < heads.size(); i++) {
        Head &h = heads[i];
        if ((only >= 0 && int(i) != only) || (only < 0 && h.chain) || !h.ready || !h.vid) continue;
        IDirect3DSurface9 *bb = nullptr;
        if (FAILED(back_buffer(dev, h, i, &bb))) continue;
        D3DSURFACE_DESC desc;
        if (SUCCEEDED(bb->GetDesc(&desc)) && int(desc.Width) == h.bw && int(desc.Height) == h.bh) {
            draw(dev, h, bb);
            drew = h.drawn = true;
        }
        bb->Release();
    }
    if (targets[0]) dev->SetRenderTarget(0, targets[0]);
    for (DWORD i = 1; i < 4; i++)
        if (targets[i]) dev->SetRenderTarget(i, targets[i]);
    dev->SetDepthStencilSurface(depth);
    state->Apply();
    for (auto t : targets)
        if (t) t->Release();
    if (depth) depth->Release();
    return drew;
}

static int chain_head_locked(IDirect3DSwapChain9 *chain) {
    int found = -1;
    for (UINT i = 0; i < heads.size() && found < 0; i++) {
        if (heads[i].chain) {
            if (heads[i].chain == chain) found = int(i);
            continue;
        }
        IDirect3DSwapChain9 *c = nullptr;
        if (SUCCEEDED(device.load()->GetSwapChain(i, &c)) && c) {
            if (c == chain) found = int(i);
            c->Release();
        }
    }
    return found;
}

static bool extra_chain_locked(IDirect3DSwapChain9 *chain) {
    for (auto &h : heads)
        if (chain && h.chain == chain) return true;
    return false;
}

static int before_present(IDirect3DDevice9 *self, IDirect3DSwapChain9 *chain) {
    if (ours) return no_heads;
    std::lock_guard<std::mutex> g(gate);
    if (!device.load() || (self != static_cast<IDirect3DDevice9 *>(device.load()) && !extra_chain_locked(chain))) return no_heads;
    if (release_pending) {
        release_locked();
        return no_heads;
    }
    int only = chain ? chain_head_locked(chain) : device_heads;
    if (chain && only < 0) return no_heads;
    if (render_locked(only)) covered++;
    if (only < 0 || !heads[only].chain) last_game = ticks();
    return only;
}

static void after_present(HRESULT hr, int scope) {
    std::lock_guard<std::mutex> g(gate);
    presented_locked(hr, scope);
}

static bool should_throttle_present(bool observe, int head_idx, DWORD flags) {
    if (!throttle_present.load(std::memory_order_acquire) || observe || flags != 0 || !active || release_pending) return false;
    int slot = (head_idx == 1) ? 1 : 0;
    LONGLONG prev = last_throttled_present[slot].load(std::memory_order_relaxed);
    if (!prev) return false;
    if (since(prev) >= 0.05) return false;
    std::lock_guard<std::mutex> g(gate);
    if (!active || release_pending || heads.empty()) return false;
    if (head_idx >= 0) {
        if (head_idx >= int(heads.size()) || !heads[head_idx].reached) return false;
    } else {
        for (const auto &h : heads)
            if (!h.reached) return false;
    }
    last_game = ticks();
    throttled_skips++;
    return true;
}

static HRESULT STDMETHODCALLTYPE present_hook(IDirect3DDevice9 *self, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty) {
    IDirect3DDevice9Ex *cur = device.load(std::memory_order_acquire);
    if (ours || !cur || self != static_cast<IDirect3DDevice9 *>(cur)) {
        if (!ours) record(self, nullptr);
        return present_orig(self, src, dst, wnd, dirty);
    }
    if (should_throttle_present(false, -1, 0)) return D3D_OK;
    int scope = before_present(self, nullptr);
    record(self, nullptr);
    ours = true;
    HRESULT hr = present_orig(self, src, dst, wnd, dirty);
    ours = false;
    LONGLONG now_t = ticks();
    last_throttled_present[0].store(now_t, std::memory_order_relaxed);
    last_throttled_present[1].store(now_t, std::memory_order_relaxed);
    after_present(hr, scope);
    return hr;
}

static HRESULT STDMETHODCALLTYPE present_ex_hook(IDirect3DDevice9Ex *self, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty, DWORD flags) {
    IDirect3DDevice9Ex *cur = device.load(std::memory_order_acquire);
    if (ours || !cur || self != cur) {
        if (!ours) record(self, nullptr);
        return present_ex_orig(self, src, dst, wnd, dirty, flags);
    }
    if (should_throttle_present(false, -1, flags)) return D3D_OK;
    int scope = before_present(self, nullptr);
    record(self, nullptr);
    ours = true;
    HRESULT hr = present_ex_orig(self, src, dst, wnd, dirty, flags);
    ours = false;
    LONGLONG now_t = ticks();
    last_throttled_present[0].store(now_t, std::memory_order_relaxed);
    last_throttled_present[1].store(now_t, std::memory_order_relaxed);
    after_present(hr, scope);
    return hr;
}

static HRESULT STDMETHODCALLTYPE chain_present_hook(IDirect3DSwapChain9 *self, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty, DWORD flags) {
    auto obs_fn = (!ours && observer_active.load(std::memory_order_acquire)) ? observer_present.load(std::memory_order_acquire) : nullptr;
    bool observe = obs_fn != nullptr && self == main_chain.load(std::memory_order_acquire);
    IDirect3DDevice9Ex *cur = device.load(std::memory_order_acquire);
    if (ours || !cur) {
        IDirect3DDevice9 *dev = nullptr;
        if (recording && !ours && SUCCEEDED(self->GetDevice(&dev)) && dev) {
            record(dev, self);
            dev->Release();
        }
        double enter_s = observe ? qpc_seconds() : 0.0;
        HRESULT hr = chain_present_orig(self, src, dst, wnd, dirty, flags);
        if (observe) obs_fn(main_device.load(std::memory_order_acquire), self, enter_s, qpc_seconds(), hr);
        return hr;
    }
    IDirect3DDevice9 *owner = nullptr;
    bool owned = SUCCEEDED(self->GetDevice(&owner)) && owner && owner == static_cast<IDirect3DDevice9 *>(cur);
    if (!owned) {
        if (owner) {
            if (recording) record(owner, self);
            owner->Release();
        }
        double enter_s = observe ? qpc_seconds() : 0.0;
        HRESULT hr = chain_present_orig(self, src, dst, wnd, dirty, flags);
        if (observe) obs_fn(main_device.load(std::memory_order_acquire), self, enter_s, qpc_seconds(), hr);
        return hr;
    }
    int head_idx = -1;
    {
        std::lock_guard<std::mutex> g(gate);
        head_idx = chain_head_locked(self);
    }
    if (head_idx >= 0 && should_throttle_present(observe, head_idx, flags)) {
        owner->Release();
        return D3D_OK;
    }
    int scope = before_present(owner, self);
    record(owner, self);
    owner->Release();
    ours = true;
    double enter_s = observe ? qpc_seconds() : 0.0;
    HRESULT hr = chain_present_orig(self, src, dst, wnd, dirty, flags);
    double exit_s = observe ? qpc_seconds() : 0.0;
    ours = false;
    if (head_idx == 0 || head_idx == 1) last_throttled_present[head_idx].store(ticks(), std::memory_order_relaxed);
    after_present(hr, scope);
    if (observe) obs_fn(main_device.load(std::memory_order_acquire), self, enter_s, exit_s, hr);
    return hr;
}

static HRESULT STDMETHODCALLTYPE extra_present_hook(IDirect3DSwapChain9 *self, const RECT *src, const RECT *dst, HWND wnd, const RGNDATA *dirty, DWORD flags) {
    if (ours || !device.load()) return extra_present_orig(self, src, dst, wnd, dirty, flags);
    int scope = before_present(nullptr, self);
    ours = true;
    HRESULT hr = extra_present_orig(self, src, dst, wnd, dirty, flags);
    ours = false;
    after_present(hr, scope);
    return hr;
}

static bool touch_window(HWND w) {
    wchar_t title[16] = L"";
    return w && InternalGetWindowText(w, title, 16) && std::wcscmp(title, L"SMALL") == 0;
}

static bool patch_slot(void **slot, void *fn, void **orig);

static void add_touch_head(IDirect3DSwapChain9 *chain, const D3DPRESENT_PARAMETERS &pp) {
    void **slot = &vtable(chain)[3];
    bool ours_already = *slot == reinterpret_cast<void *>(chain_present_hook) || *slot == reinterpret_cast<void *>(extra_present_hook);
    if (!ours_already && extra_present_orig) return;
    if (!ours_already &&
        !patch_slot(slot, reinterpret_cast<void *>(extra_present_hook), reinterpret_cast<void **>(&extra_present_orig)))
        return;
    std::lock_guard<std::mutex> g(gate);
    if (!active || heads.size() != 1) return;
    Head h;
    h.bw = h.w = int(pp.BackBufferWidth);
    h.bh = h.h = int(pp.BackBufferHeight);
    if (h.w <= 0 || h.h <= 0) return;
    chain->AddRef();
    h.chain = chain;
    heads.push_back(std::move(h));
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "loading screen also drawn inside the game's touch screen");
}

static HRESULT STDMETHODCALLTYPE add_chain_hook(IDirect3DDevice9 *self, D3DPRESENT_PARAMETERS *pp, IDirect3DSwapChain9 **out) {
    HRESULT hr = add_chain_orig(self, pp, out);
    if (SUCCEEDED(hr) && pp && out && *out && !done && self == static_cast<IDirect3DDevice9 *>(device.load()) &&
        (touch_window(pp->hDeviceWindow) || (pp->BackBufferWidth == 800 && pp->BackBufferHeight == 1280)))
        add_touch_head(*out, *pp);
    return hr;
}

static HRESULT STDMETHODCALLTYPE begin_hook(IDirect3DDevice9 *self) {
    if (ours || !active || self != static_cast<IDirect3DDevice9 *>(device.load())) return begin_orig(self);
    std::lock_guard<std::mutex> g(gate);
    HRESULT hr = begin_orig(self);
    if (SUCCEEDED(hr)) in_scene = true;
    return hr;
}

static HRESULT STDMETHODCALLTYPE end_hook(IDirect3DDevice9 *self) {
    HRESULT hr = end_orig(self);
    if (!ours && self == static_cast<IDirect3DDevice9 *>(device.load())) in_scene = false;
    return hr;
}

static bool patch_slot(void **slot, void *fn, void **orig) {
    if (*slot == fn) return true;
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) return false;
    *orig = *slot;
    InterlockedExchangePointer(slot, fn);
    VirtualProtect(slot, sizeof(void *), old, &old);
    return true;
}

static bool hook_device(IDirect3DDevice9Ex *dev) {
    static std::mutex once;
    static void **patched = nullptr;
    std::lock_guard<std::mutex> g(once);
    void **vt = vtable(dev);
    if (patched) return patched == vt;
    bool ok = patch_slot(&vt[17], reinterpret_cast<void *>(present_hook), reinterpret_cast<void **>(&present_orig)) &&
              patch_slot(&vt[121], reinterpret_cast<void *>(present_ex_hook), reinterpret_cast<void **>(&present_ex_orig)) &&
              patch_slot(&vt[41], reinterpret_cast<void *>(begin_hook), reinterpret_cast<void **>(&begin_orig)) &&
              patch_slot(&vt[42], reinterpret_cast<void *>(end_hook), reinterpret_cast<void **>(&end_orig)) &&
              patch_slot(&vt[13], reinterpret_cast<void *>(add_chain_hook), reinterpret_cast<void **>(&add_chain_orig));
    IDirect3DSwapChain9 *chain = nullptr;
    if (ok && SUCCEEDED(dev->GetSwapChain(0, &chain)) && chain) {
        ok = patch_slot(&vtable(chain)[3], reinterpret_cast<void *>(chain_present_hook), reinterpret_cast<void **>(&chain_present_orig));
        chain->Release();
    }
    if (!ok) {
        fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "loading screen: could not hook the game's display");
        return false;
    }
    patched = vt;
    return true;
}

bool splash_d3d_attach(IDirect3DDevice9Ex *dev, bool multithreaded) {
    if (!dev || done || !hook_device(dev)) return false;
    std::lock_guard<std::mutex> g(gate);
    if (done) return false;
    if (device.load() == dev) return true;
    release_locked();
    UINT n = std::min<UINT>(dev->GetNumberOfSwapChains(), 2);
    for (UINT i = 0; i < n; i++) {
        IDirect3DSurface9 *bb = nullptr;
        D3DSURFACE_DESC desc;
        if (FAILED(dev->GetBackBuffer(i, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) break;
        bool ok = SUCCEEDED(bb->GetDesc(&desc));
        bb->Release();
        if (!ok) break;
        Head h;
        h.bw = int(desc.Width);
        h.bh = int(desc.Height);
        SIZE drawn = overlay_size(h.bw, h.bh, shrink_large);
        h.w = int(drawn.cx);
        h.h = int(drawn.cy);
        h.bar = i == 0;
        heads.push_back(std::move(h));
    }
    if (heads.empty() || FAILED(dev->CreateStateBlock(D3DSBT_ALL, &state))) {
        heads.clear();
        return false;
    }
    dev->AddRef();
    device = dev;
    threaded = multithreaded;
    in_scene = false;
    last_game = 0;
    last_show = ticks();
    active = true;
    return true;
}

int splash_d3d_heads(SIZE *sizes, int max) {
    std::lock_guard<std::mutex> g(gate);
    if (!active) return 0;
    int n = std::min<int>(max, int(heads.size()));
    for (int i = 0; i < n; i++) sizes[i] = {heads[i].w, heads[i].h};
    return n;
}

void splash_d3d_frame(int head, const std::vector<uint32_t> &frame, int w, int h) {
    std::lock_guard<std::mutex> g(gate);
    if (head < 0 || head >= int(heads.size())) return;
    Head &hd = heads[head];
    if (hd.w != w || hd.h != h || frame.size() != size_t(w) * h) return;
    hd.base = frame;
    hd.shown = frame;
    hd.painted = -1;
    hd.full = true;
    hd.ready = true;
}

void splash_d3d_show(double p, uint8_t a, const wchar_t *text) {
    std::lock_guard<std::mutex> g(gate);
    progress = p;
    status = text ? text : L"";
    alpha = a;
    last_show = ticks();
    IDirect3DDevice9Ex *dev = device;
    if (active && in_scene) {
        if (!mid_frame_since) mid_frame_since = ticks();
        longest_mid_frame = std::max(longest_mid_frame, since(mid_frame_since));
    } else {
        mid_frame_since = 0;
    }
    if (!active || !dev || !threaded || in_scene) return;
    if (last_game != 0 && since(last_game) < 0.05) return;
    ours = true;
    if (copy_locked()) {
        record(dev, nullptr);
        HRESULT hr = present_orig(dev, nullptr, nullptr, nullptr, nullptr);
        presented_locked(hr, device_heads);
        if (SUCCEEDED(hr)) self_count++;
    }
    ours = false;
}

static thread_local bool warming = false;
static std::atomic<bool> warm_started{false}, warm_held{false};
static std::atomic<HANDLE> warm_done{nullptr};
static std::atomic<HANDLE> warm_created{nullptr};
static std::mutex warm_gate;
static bool warm_barred = false;

static void warm_creation_over() {
    if (HANDLE c = warm_created.load()) SetEvent(c);
}

void splash_d3d_close() {
    throttle_present.store(false, std::memory_order_release);
    done = true;
    if (HANDLE w = warm_done.load()) SetEvent(w);
    std::lock_guard<std::mutex> g(gate);
    if (!active) return;
    active = false;
    if (bar_changed) longest_still = std::max(longest_still, since(bar_changed));
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "in-game loading screen closed: drawn over %d game frames (%d throttled), %d frames shown while the game drew nothing; longest wait for a new frame %.2f s, longest the game stayed mid-frame %.2f s, longest the bar stood still %.2f s",
           int(covered), int(throttled_skips), int(self_count), longest_gap, longest_mid_frame, longest_still);
    if (threaded) release_locked();
    else release_pending = true;
}

void splash_d3d_throttle_present(bool on) {
    throttle_present.store(on, std::memory_order_release);
}

int splash_d3d_self_presents() { return self_count; }

bool splash_d3d_covering(int head) {
    std::lock_guard<std::mutex> g(gate);
    return active && head >= 0 && head < int(heads.size()) && heads[head].reached;
}

void splash_d3d_set_observing(bool on) {
    observer_active.store(on, std::memory_order_release);
}

void splash_d3d_set_observer(const PresentObserver &obs) {
    IDirect3DDevice9 *cur = nullptr;
    {
        std::lock_guard<std::mutex> g(observer_gate);
        observer = obs;
        observer_present.store(obs.on_present, std::memory_order_release);
        cur = main_device.load(std::memory_order_acquire);
    }
    if (obs.on_device && cur) obs.on_device(cur);
}

bool splash_d3d_warm_holding() { return warm_held; }

struct DllNote {
    ULONG flags;
    const void *full_name;
    const void *base_name;
    void *base;
    ULONG size;
};
using NoteFn = VOID(CALLBACK *)(ULONG, const DllNote *, void *);
using RegisterNoteFn = LONG(NTAPI *)(ULONG, NoteFn, void *, void **);
using UnregisterNoteFn = LONG(NTAPI *)(void *);
using AddRefDllFn = LONG(NTAPI *)(ULONG, void *);
static AddRefDllFn add_ref_dll = nullptr;

static VOID CALLBACK pin_loaded(ULONG reason, const DllNote *note, void *) {
    if (reason == 1 && warming && note && add_ref_dll) add_ref_dll(1, note->base);
}

static DWORD warm_with(void *create);

static DWORD WINAPI warm_driver(void *create) {
    warming = true;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto reg = reinterpret_cast<RegisterNoteFn>(GetProcAddress(ntdll, "LdrRegisterDllNotification"));
    auto unreg = reinterpret_cast<UnregisterNoteFn>(GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
    add_ref_dll = reinterpret_cast<AddRefDllFn>(GetProcAddress(ntdll, "LdrAddRefDll"));
    void *cookie = nullptr;
    if (!reg || !unreg || !add_ref_dll || reg(0, pin_loaded, nullptr, &cookie) != 0) {
        warm_creation_over();
        return 0;
    }
    DWORD r = warm_with(create);
    warm_creation_over();
    unreg(cookie);
    return r;
}

static DWORD warm_with(void *create) {
    HANDLE done = warm_done.load();
    double start = fb_uptime();
    IDirect3D9Ex *d3d = nullptr;
    if (FAILED(reinterpret_cast<HRESULT(WINAPI *)(UINT, IDirect3D9Ex **)>(create)(D3D_SDK_VERSION, &d3d)) || !d3d) return 0;
    HWND wnd = GetDesktopWindow();
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = 1;
    pp.BackBufferHeight = 1;
    pp.hDeviceWindow = wnd;
    IDirect3DDevice9Ex *dev = nullptr;
    bool made = wnd && !::done && WaitForSingleObject(done, 0) != WAIT_OBJECT_0 &&
                SUCCEEDED(d3d->CreateDeviceEx(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | D3DCREATE_NOWINDOWCHANGES, &pp, nullptr, &dev));
    warm_creation_over();
    if (made) {
        warm_held = true;
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "graphics driver loaded ahead of the game, %.2fs to %.2fs", start, fb_uptime());
        if (!::done) WaitForSingleObject(done, 30000);
        dev->Release();
    }
    d3d->Release();
    warm_held = false;
    return 0;
}

static HRESULT STDMETHODCALLTYPE device_ex_hook(IDirect3D9Ex *self, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS *pp,
                                                D3DDISPLAYMODEEX *modes, IDirect3DDevice9Ex **out) {
    if (warming) return device_ex_orig(self, adapter, type, focus, flags, pp, modes, out);
    if (HANDLE c = warm_created.load()) WaitForSingleObject(c, 3000);
    HRESULT hr = device_ex_orig(self, adapter, type, focus, flags, pp, modes, out);
    if (HANDLE done = warm_done.load()) SetEvent(done);
    if (SUCCEEDED(hr) && out && *out && pp && (GetModuleHandleW(L"soundvoltex.dll") || GetModuleHandleW(L"bm2dx.dll") || GetModuleHandleW(L"gdxg.dll"))) {
        IDirect3DSwapChain9 *chain = nullptr;
        if (SUCCEEDED((*out)->GetSwapChain(0, &chain)) && chain) {
            main_chain.store(chain, std::memory_order_release);
            chain->Release();
        }
        main_device.store(*out, std::memory_order_release);
        hook_device(*out);
        if (splash_d3d_attach(*out, (flags & D3DCREATE_MULTITHREADED) != 0))
            fb_log(SPICE_SDK_LOG_LEVEL_MISC, pp->Windowed ? "loading screen drawn inside the game's window" : "loading screen drawn inside the game's fullscreen display");
        void (*dev_cb)(IDirect3DDevice9 *) = nullptr;
        {
            std::lock_guard<std::mutex> g(observer_gate);
            dev_cb = observer.on_device;
        }
        if (dev_cb) dev_cb(*out);
    }
    return hr;
}

static HRESULT WINAPI create_ex_hook(UINT version, IDirect3D9Ex **out) {
    HRESULT hr = create_ex_orig(version, out);
    static std::once_flag hooked;
    if (SUCCEEDED(hr) && out && *out)
        std::call_once(hooked, [&] { patch_slot(&vtable(*out)[20], reinterpret_cast<void *>(device_ex_hook), reinterpret_cast<void **>(&device_ex_orig)); });
    return hr;
}

void splash_d3d_shrink_large(bool on) { shrink_large = on; }

static bool system_d3d9(HMODULE d3d9) {
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    DWORD m = GetModuleFileNameW(d3d9, path, MAX_PATH);
    return n && n < MAX_PATH && m && m < MAX_PATH && m > n && _wcsnicmp(path, dir, n) == 0 && path[n] == L'\\' && _wcsicmp(path + n + 1, L"d3d9.dll") == 0;
}

void splash_d3d_warm_driver() {
    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    if (!d3d9 || !system_d3d9(d3d9)) {
        if (!warm_started) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "graphics driver warm-up skipped: %s", d3d9 ? "Direct3D 9 is not Windows' own" : "Direct3D 9 is not loaded yet");
        return;
    }
    void *create = create_ex_orig ? reinterpret_cast<void *>(create_ex_orig) : reinterpret_cast<void *>(GetProcAddress(d3d9, "Direct3DCreate9Ex"));
    std::lock_guard<std::mutex> g(warm_gate);
    if (!create || done || warm_barred || warm_started.exchange(true)) return;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE created = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!done || !created) {
        if (done) CloseHandle(done);
        if (created) CloseHandle(created);
        return;
    }
    warm_created = created;
    warm_done = done;
    if (HANDLE t = CreateThread(nullptr, 0, warm_driver, create, 0, nullptr)) CloseHandle(t);
    else warm_creation_over();
}

bool splash_d3d_finish_warm_up(DWORD limit_ms) {
    {
        std::lock_guard<std::mutex> g(warm_gate);
        warm_barred = true;
    }
    HANDLE c = warm_created.load();
    return !c || WaitForSingleObject(c, limit_ms) == WAIT_OBJECT_0;
}

void splash_d3d_arm() {
    static std::atomic<bool> armed{false};
    if (armed || done) return;
    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    if (!d3d9 || armed.exchange(true)) return;
    if (auto fn = GetProcAddress(d3d9, "Direct3DCreate9Ex"))
        hook_at(reinterpret_cast<void *>(fn), reinterpret_cast<void *>(create_ex_hook), reinterpret_cast<void **>(&create_ex_orig));
}
