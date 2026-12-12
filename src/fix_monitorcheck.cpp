#include <windows.h>
#include <dxgi.h>
#include <d3d9.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>
#include <vector>

#include "fixes.h"
#include "refresh_judge.h"
#include "scan.h"
#include "spicesdk.h"

static const uint8_t *rip_target(const uint8_t *insn) {
    int32_t disp;
    std::memcpy(&disp, insn + 4, 4);
    return insn + 8 + disp;
}

static double rip_double(const uint8_t *insn) {
    double v;
    std::memcpy(&v, rip_target(insn), 8);
    return v;
}

static double *window = nullptr;
static double wide[3];
static uint32_t off_round = 0;
static int round_limit = 0;

static bool accepted(double hz) { return window && hz >= wide[0] && hz <= wide[2]; }

static void widen_window() {
    if (window) std::memcpy(window, wide, sizeof(wide));
}

static bool aim(const uint8_t *insn, const uint8_t *target) {
    int32_t disp = static_cast<int32_t>(target - (insn + 8));
    return patch_bytes("monitor check window", insn + 4, &disp, 4);
}

static bool apply(const Module &game) {
    const char *what = "monitor check window";
    auto refs = find_rip_refs(game, find_cstring(game, "MONITOR ERROR"));
    if (refs.size() != 1) return patch_bytes(what, nullptr, nullptr, 0);
    const uint8_t *fn;
    size_t len;
    if (!function_of(refs[0], fn, len)) return patch_bytes(what, nullptr, nullptr, 0);
    Pattern low, high, retry, error_low, error_high;
    parse_pattern("F2 0F 10 05 ?? ?? ?? ?? C6 44 24 ?? 01", low);
    parse_pattern("F2 0F 10 05 ?? ?? ?? ?? 66 0F 2F C1 0F 83", high);
    parse_pattern("83 BF ?? ?? 00 00 03 7D ?? 48 8B CF E8 ?? ?? ?? ?? FF 87 ?? ?? 00 00", retry);
    parse_pattern("F2 0F 10 05 ?? ?? ?? ?? 66 0F 2F C1 77", error_low);
    parse_pattern("66 0F 2F 0D ?? ?? ?? ?? 0F 86", error_high);
    auto l = find_all(fn, len, low);
    auto h = find_all(fn, len, high);
    auto r = find_all(fn, len, retry);
    auto el = find_all(fn, len, error_low);
    auto eh = find_all(fn, len, error_high);
    if (l.size() != 2 || h.size() != 1 || r.size() != 1 || el.size() != 1 || eh.size() != 1) return patch_bytes(what, nullptr, nullptr, 0);
    if (!(l[1] < h[0] && h[0] < r[0] && r[0] < el[0] && el[0] < eh[0])) return patch_bytes(what, nullptr, nullptr, 0);
    for (auto insn : {l[0], l[1], h[0], el[0], eh[0]})
        if (!in_rdata(game, rip_target(insn), 8)) return patch_bytes(what, nullptr, nullptr, 0);
    if (std::memcmp(r[0] + 2, r[0] + 19, 4) == 0) {
        std::memcpy(&off_round, r[0] + 2, 4);
        round_limit = r[0][6] + 1;
    }
    double floor = rip_double(el[0]), ceiling = rip_double(eh[0]);
    if (!(floor < ceiling && floor <= rip_double(l[0]) && floor <= rip_double(l[1]) && rip_double(h[0]) <= ceiling)) return patch_bytes(what, nullptr, nullptr, 0);
    auto slots = reinterpret_cast<double *>(near_alloc(fn, sizeof(wide)));
    if (!slots) return patch_bytes(what, nullptr, nullptr, 0);
    slots[0] = rip_double(l[0]);
    slots[1] = rip_double(l[1]);
    slots[2] = rip_double(h[0]);
    wide[0] = wide[1] = floor;
    wide[2] = ceiling;
    auto at = reinterpret_cast<const uint8_t *>(slots);
    if (!(aim(l[0], at) && aim(l[1], at + 8) && aim(h[0], at + 16))) return false;
    window = slots;
    return true;
}

Fix fix_monitorcheck() { return {"monitor check settles after one round", apply}; }

namespace {

using SceneFn = uint64_t(__fastcall *)(uint8_t *, uint64_t, uint64_t, uint64_t);
using SampleFn = double(__fastcall *)(void *, int);

SceneFn orig_scene;
SampleFn orig_sample;
uint32_t off_frame, off_end, off_sample;
uint8_t off_committed;
using ConfigFn = uint8_t *(__fastcall *)();
ConfigFn config_of;
uint8_t *judged_scene;
RefreshJudge *judge;
thread_local bool forcing;
double forced_hz;
bool verify;
volatile LONG rounds_logged = 0;
using TickFn = void(__fastcall *)(void *);
TickFn orig_tick;
FrameRun frames;
int32_t averaging_from;
uint32_t off_counted;
using SettingFn = int(__fastcall *)(uint8_t *);
SettingFn average_setting;

bool before_averaging(uint8_t *self) {
    int32_t frame = *reinterpret_cast<int32_t *>(self + off_frame);
    int32_t counted = frame >= averaging_from ? *reinterpret_cast<int32_t *>(self + off_counted) : 0;
    long long after = 10ll * average_setting(config_of());
    return counted + 1 < after;
}

struct Display {
    double signal = 0.0;
    std::wstring device;
    std::string mode;
};

void **device_slot;
void *seen_device;
int until_recheck;
SRWLOCK monitor_lock = SRWLOCK_INIT;
std::wstring game_monitor;

std::wstring monitor_of(IDirect3DDevice9 *dev) {
    D3DDEVICE_CREATION_PARAMETERS cp{};
    IDirect3D9 *d3d = nullptr;
    if (FAILED(dev->GetCreationParameters(&cp)) || FAILED(dev->GetDirect3D(&d3d)) || !d3d) return L"";
    HMONITOR adapter = d3d->GetAdapterMonitor(cp.AdapterOrdinal);
    d3d->Release();
    HWND window = cp.hFocusWindow;
    IDirect3DSwapChain9 *chain = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &chain)) && chain) {
        D3DPRESENT_PARAMETERS pp{};
        if (SUCCEEDED(chain->GetPresentParameters(&pp)) && pp.hDeviceWindow) window = pp.hDeviceWindow;
        chain->Release();
    }
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!adapter || !window || MonitorFromWindow(window, MONITOR_DEFAULTTONULL) != adapter || !GetMonitorInfoW(adapter, &mi)) return L"";
    return mi.szDevice;
}

void note_monitor() {
    auto dev = static_cast<IDirect3DDevice9 *>(*device_slot);
    if (!dev || (dev == seen_device && until_recheck-- > 0)) return;
    seen_device = dev;
    until_recheck = 120;
    std::wstring name = monitor_of(dev);
    AcquireSRWLockExclusive(&monitor_lock);
    game_monitor = name;
    ReleaseSRWLockExclusive(&monitor_lock);
}

Display display_of_game() {
    Display d;
    AcquireSRWLockShared(&monitor_lock);
    std::wstring name = game_monitor;
    ReleaseSRWLockShared(&monitor_lock);
    if (name.empty()) return d;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    std::wcsncpy(mi.szDevice, name.c_str(), CCHDEVICENAME - 1);
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return d;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return d;
    for (UINT32 i = 0; i < np; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS || _wcsicmp(src.viewGdiDeviceName, mi.szDevice) != 0) continue;
        UINT32 idx = paths[i].targetInfo.modeInfoIdx;
        if (idx >= nm || modes[idx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) return d;
        auto &signal = modes[idx].targetMode.targetVideoSignalInfo;
        d.signal = refresh_hz(signal.vSyncFreq.Numerator, signal.vSyncFreq.Denominator);
        d.device = mi.szDevice;
        char mode[96];
        std::snprintf(mode, sizeof(mode), "%u/%u|%ux%u", signal.vSyncFreq.Numerator, signal.vSyncFreq.Denominator, signal.activeSize.cx, signal.activeSize.cy);
        d.mode = mode;
        return d;
    }
    return d;
}

double now_seconds() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(freq.QuadPart);
}

IDXGIOutput *output_named(const std::wstring &device) {
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory)))) return nullptr;
    IDXGIOutput *found = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT a = 0; !found && factory->EnumAdapters1(a, &adapter) == S_OK; a++) {
        IDXGIOutput *out = nullptr;
        for (UINT o = 0; !found && adapter->EnumOutputs(o, &out) == S_OK; o++) {
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(out->GetDesc(&desc)) && _wcsicmp(desc.DeviceName, device.c_str()) == 0)
                found = out;
            else
                out->Release();
        }
        adapter->Release();
    }
    factory->Release();
    return found;
}

struct Vblanks {
    SRWLOCK lock = SRWLOCK_INIT;
    CadenceFit fit;
    Display display;
    volatile LONG stop = 0;
};

Vblanks vblanks;

void publish(const Display &display) {
    AcquireSRWLockExclusive(&vblanks.lock);
    vblanks.fit = CadenceFit();
    vblanks.display = display;
    ReleaseSRWLockExclusive(&vblanks.lock);
}

DWORD WINAPI time_vblanks(void *) {
    IDXGIOutput *out = nullptr;
    Display seen;
    int until_check = 0;
    double started = now_seconds();
    while (!vblanks.stop && now_seconds() - started < 180) {
        if (until_check-- <= 0) {
            until_check = 60;
            Display now = display_of_game();
            if (!out || now.device != seen.device || now.mode != seen.mode) {
                if (out) out->Release();
                out = now.device.empty() ? nullptr : output_named(now.device);
                seen = out ? now : Display();
                publish(seen);
            }
        }
        if (!out || FAILED(out->WaitForVBlank())) {
            if (out) out->Release();
            out = nullptr;
            seen = Display();
            publish(seen);
            Sleep(100);
            until_check = 0;
            continue;
        }
        double t = now_seconds();
        AcquireSRWLockExclusive(&vblanks.lock);
        vblanks.fit.feed(t);
        ReleaseSRWLockExclusive(&vblanks.lock);
    }
    if (out) out->Release();
    return 0;
}

Display judged;

bool vblank_reading(double &hz, double &span, int &missed) {
    AcquireSRWLockShared(&vblanks.lock);
    bool ok = vblank_rate(vblanks.fit, hz) && vblanks.display.device == judged.device && vblanks.display.mode == judged.mode && vblank_matches(hz, judged.signal);
    span = vblanks.fit.span();
    missed = vblanks.fit.dropped();
    ReleaseSRWLockShared(&vblanks.lock);
    return ok;
}

void show_progress(uint8_t *self, RefreshJudge::State state, int32_t frame, int32_t end) {
    bool quick = state != RefreshJudge::Stock && judge->target() > 0;
    double live = *reinterpret_cast<double *>(self + off_sample);
    if (!(live > 1.0 && live < 1000.0)) live = judge->measured();
    double within = end > 0 ? std::clamp(double(frame) / end, 0.0, 1.0) : 0.0;
    double done = within;
    if (off_round && round_limit > 0) {
        int32_t round = std::clamp(*reinterpret_cast<int32_t *>(self + off_round), 0, round_limit - 1);
        done = (round + within) / round_limit;
    }
    double hz = 0, span = 0;
    int missed = 0;
    if (quick && !vblank_reading(hz, span, missed)) hz = 0;
    splash_monitor(quick ? hz : live, done, !quick);
}

uint64_t __fastcall scene(uint8_t *self, uint64_t a, uint64_t b, uint64_t c) {
    if (self != judged_scene) {
        judged_scene = self;
        delete judge;
        judged = display_of_game();
        judge = new RefreshJudge(accepted(judged.signal) ? judged.signal : 0.0);
        frames.clear();
        HWND focus = nullptr;
        if (auto dev = device_slot ? static_cast<IDirect3DDevice9 *>(*device_slot) : nullptr) {
            D3DDEVICE_CREATION_PARAMETERS cp{};
            if (SUCCEEDED(dev->GetCreationParameters(&cp))) focus = cp.hFocusWindow;
        }
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: display signal %.6f Hz%s%s, game window %s", judged.signal, accepted(judged.signal) ? "" : ", outside the range the game accepts, measuring as usual",
               verify ? ", verifying against the game's own measurement" : "", focus && GetForegroundWindow() == focus ? "in front" : "not in front");
    }
    auto before = judge->state();
    auto state = judge->feed(now_seconds());
    if (state != before && state == RefreshJudge::Stock && judge->target() > 0) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game draws at %.4f fps, not at the display's %.6f Hz, measuring as usual", judge->measured(), judge->target());
    }
    auto *frame = reinterpret_cast<int32_t *>(self + off_frame);
    int32_t end = *reinterpret_cast<int32_t *>(self + off_end);
    show_progress(self, state, *frame, end);
    double hz = 0, span = 0, frame_hz = 0, frame_span = 0;
    int missed = 0;
    bool ready = state == RefreshJudge::Exact && *frame + 1 < end && before_averaging(self) && vblank_reading(hz, span, missed) && accepted(hz) &&
                 frames.locked(hz, frame_hz, frame_span);
    if (ready && !verify) {
        Display now = display_of_game();
        auto dev = static_cast<IDirect3DDevice9 *>(*device_slot);
        ready = now.device == judged.device && now.mode == judged.mode && dev && monitor_of(dev) == judged.device;
    }
    if (!ready || verify) {
        bool deciding = *frame + 1 >= end;
        uint64_t r = orig_scene(self, a, b, c);
        if (deciding && InterlockedIncrement(&rounds_logged) <= 4) {
            if (!verify) InterlockedExchange(&vblanks.stop, 1);
            double measured = *reinterpret_cast<double *>(self + off_sample);
            bool valid = vblank_reading(hz, span, missed);
            if (valid)
            {
                bool lock = frames.locked(hz, frame_hz, frame_span);
                fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game measured %.9g Hz (drawing at %.4f fps); vblanks over %.1f s say %.6f Hz (%+.1f ppm, %d missed); game frames over %.1f s say %.6f Hz%s",
                       measured, judge->measured(), span, hz, (measured / hz - 1) * 1e6, missed, frame_span, frame_hz, lock ? ", one per refresh" : "");
            }
            else
                fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game measured %.9g Hz (drawing at %.4f fps); no vblank timing was available", measured, judge->measured());
        }
        return r;
    }
    if (*frame < end - 1) *frame = end - 1;
    forced_hz = hz;
    widen_window();
    forcing = true;
    uint64_t r = orig_scene(self, a, b, c);
    forcing = false;
    InterlockedExchange(&vblanks.stop, 1);
    double restarted = -1;
    frames.locked(hz, frame_hz, frame_span, &restarted);
    char why[64] = "";
    if (restarted >= 0) std::snprintf(why, sizeof(why), ", restarted %.2f s in,", restarted);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game frames over %.1f s%s say %.6f Hz; vblanks over %.1f s say %.6f Hz (%d missed); game stored %.9g Hz", frame_span, why, frame_hz, span,
           hz, missed, *reinterpret_cast<float *>(config_of() + off_committed));
    return r;
}

void __fastcall tick(void *timer) {
    frames.feed(now_seconds());
    note_monitor();
    orig_tick(timer);
}

double __fastcall sample(void *timer, int frames) {
    if (forcing) return forced_hz;
    return orig_sample(timer, frames);
}

const uint8_t *find_stamp(const Module &game, const uint8_t *timer_of, const uint8_t *sampler) {
    static const uint8_t ring[3] = {0x44, 0x8B, 0x91};
    static const uint8_t head[13] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x63, 0x81};
    if (std::memcmp(sampler, ring, 3) != 0) return nullptr;
    auto qpc = find_iat_slot(game, "KERNEL32.dll", "QueryPerformanceCounter");
    if (!qpc) return nullptr;
    const uint8_t *found = nullptr;
    for (size_t i = 0; i + 13 <= game.text_size; i++) {
        auto at = game.text + i;
        if (at[0] != 0xE8 || rel32_target(at, 1, 5) != timer_of || at[5] != 0x48 || at[6] != 0x8B || at[7] != 0xC8 || at[8] != 0xE8) continue;
        auto fn = rel32_target(at + 8, 1, 5);
        if (!in_text(game, fn, 0x30) || std::memcmp(fn, head, sizeof(head)) != 0 || std::memcmp(fn + 13, sampler + 3, 4) != 0) continue;
        bool calls_qpc = false;
        for (size_t k = 17; k + 6 <= 0x30 && !calls_qpc; k++)
            calls_qpc = fn[k] == 0xFF && fn[k + 1] == 0x15 && reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(fn + k, 2, 6))) == qpc;
        if (!calls_qpc) continue;
        if (found && found != fn) return nullptr;
        found = fn;
    }
    return found;
}

bool apply_rate(const Module &game) {
    const char *what = "monitor check rate";
    auto refs = find_rip_refs(game, find_cstring(game, "MONITOR ERROR"));
    const uint8_t *fn = nullptr;
    size_t len = 0;
    if (refs.size() != 1 || !function_of(refs[0], fn, len) || !is_entry(fn)) return hook(what, nullptr, nullptr, nullptr);
    Pattern step, counters, bump;
    parse_pattern("BA ?? ?? 00 00 48 8B C8 E8 ?? ?? ?? ?? F2 0F 11 87 ?? ?? 00 00", step);
    parse_pattern("8B 87 ?? ?? 00 00 39 87 ?? ?? 00 00 0F 8C", counters);
    parse_pattern("FF 81 ?? ?? 00 00", bump);
    auto s = find_all(fn, len, step);
    auto c = find_all(fn, len, counters);
    auto b = find_all(fn, std::min<size_t>(len, 0x60), bump);
    if (s.size() != 1 || c.size() != 1 || b.size() != 1 || std::memcmp(b[0] + 2, c[0] + 8, 4) != 0) return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&off_end, c[0] + 2, 4);
    std::memcpy(&off_frame, c[0] + 8, 4);
    Pattern warm;
    parse_pattern("81 BF ?? ?? 00 00 ?? ?? 00 00 0F 8C", warm);
    auto w = find_all(fn, std::min<size_t>(len, 0x100), warm);
    if (w.size() != 1 || std::memcmp(w[0] + 2, &off_frame, 4) != 0) return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&averaging_from, w[0] + 6, 4);
    if (averaging_from < 60 || averaging_from > 100000 || w[0][16] != 0xFF || w[0][17] != 0x87) return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&off_counted, w[0] + 18, 4);
    Pattern setting;
    parse_pattern("E8 ?? ?? ?? ?? 48 8B C8 E8 ?? ?? ?? ?? 8D 0C 80 03 C9", setting);
    auto st = find_all(w[0], std::min<size_t>(fn + len - w[0], 0x80), setting);
    if (st.size() != 1) return hook(what, nullptr, nullptr, nullptr);
    average_setting = reinterpret_cast<SettingFn>(const_cast<uint8_t *>(rel32_target(st[0] + 8, 1, 5)));
    auto setting_config = rel32_target(st[0], 1, 5);
    std::memcpy(&off_sample, s[0] + 17, 4);
    int32_t rel;
    Pattern commit;
    parse_pattern("E8 ?? ?? ?? ?? F2 0F 10 87 ?? ?? 00 00 66 0F 5A C0 F3 0F 11 40 ??", commit);
    auto k = find_all(fn, len, commit);
    if (k.size() != 1 || std::memcmp(k[0] + 9, &off_sample, 4) != 0) return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&rel, k[0] + 1, 4);
    config_of = reinterpret_cast<ConfigFn>(const_cast<uint8_t *>(k[0] + 5 + rel));
    off_committed = k[0][21];
    if (!in_text(game, reinterpret_cast<const uint8_t *>(config_of), 8) || setting_config != reinterpret_cast<const uint8_t *>(config_of) ||
        !in_text(game, reinterpret_cast<const uint8_t *>(average_setting), 16))
        return hook(what, nullptr, nullptr, nullptr);
    std::memcpy(&rel, s[0] + 9, 4);
    const uint8_t *sampler = s[0] + 13 + rel;
    if (!in_text(game, sampler, 16) || s[0][-5] != 0xE8) return hook(what, nullptr, nullptr, nullptr);
    auto stamp = find_stamp(game, rel32_target(s[0] - 5, 1, 5), sampler);
    device_slot = find_device_slot(game);
    if (!stamp || !device_slot) return hook(what, nullptr, nullptr, nullptr);
    if (!hook("monitor check frame times", stamp, reinterpret_cast<void *>(&tick), reinterpret_cast<void **>(&orig_tick)) ||
        !hook("monitor check frame rate", sampler, reinterpret_cast<void *>(&sample), reinterpret_cast<void **>(&orig_sample)) ||
        !hook("monitor check scene", fn, reinterpret_cast<void *>(&scene), reinterpret_cast<void **>(&orig_scene)))
        return false;
    verify = GetFileAttributesW((cache_dir() + L"verify-monitor").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (g_dry_run) return true;
    HANDLE thread = CreateThread(nullptr, 0, time_vblanks, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    return true;
}

}

void **find_device_slot(const Module &game) {
    Pattern p;
    parse_pattern("48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 90 F8 00 00 00", p);
    void **slot = nullptr;
    for (auto at : find_all(game.text, game.text_size, p)) {
        auto here = reinterpret_cast<void **>(const_cast<uint8_t *>(rel32_target(at, 3, 7)));
        if (slot && here != slot) return nullptr;
        slot = here;
    }
    return slot;
}

Fix fix_monitorrate() { return {"monitor check uses the display's exact refresh rate", apply_rate}; }
