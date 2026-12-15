#include <windows.h>
#include <dxgi.h>
#include <d3d9.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <cstring>
#include <vector>

#include "fixes.h"
#include "refresh_judge.h"
#include "scan.h"
#include "splash_d3d.h"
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
using ModeFn = uint8_t *(__fastcall *)();
static ModeFn mode_config = nullptr;
static uint8_t off_mode = 0;
static int32_t limited_mode = -1;

static bool game_limits() {
    if (!mode_config || limited_mode < 0) return true;
    return *reinterpret_cast<int32_t *>(mode_config() + off_mode) == limited_mode;
}

static bool accepted(double hz) { return window && monitor_window(game_limits(), wide[0], wide[2]).contains(hz); }

static int rounds_allowed() { return commit_rounds(game_limits(), round_limit); }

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
    Pattern mode;
    parse_pattern("E8 ?? ?? ?? ?? 83 78 ?? ?? 0F 85", mode);
    auto m = find_all(fn, l[0] - fn, mode);
    const uint8_t *accept_path = rel32_target(eh[0] + 8, 2, 6);
    if (m.size() == 1 && rel32_target(m[0] + 9, 2, 6) == accept_path && in_text(game, rel32_target(m[0], 1, 5), 8)) {
        mode_config = reinterpret_cast<ModeFn>(const_cast<uint8_t *>(rel32_target(m[0], 1, 5)));
        off_mode = m[0][7];
        limited_mode = m[0][8];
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

const void *monitor_mode_switch(uint8_t &offset, int32_t &mode) {
    offset = off_mode;
    mode = limited_mode;
    return reinterpret_cast<const void *>(mode_config);
}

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
    bool windowed = false;
    IDirect3DSwapChain9 *chain = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &chain)) && chain) {
        D3DPRESENT_PARAMETERS pp{};
        if (SUCCEEDED(chain->GetPresentParameters(&pp))) {
            if (pp.hDeviceWindow) window = pp.hDeviceWindow;
            windowed = pp.Windowed != FALSE;
        }
        chain->Release();
    }
    HMONITOR mon = windowed && window ? MonitorFromWindow(window, MONITOR_DEFAULTTONULL) : adapter;
    if (!mon) mon = adapter;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return L"";
    return mi.szDevice;
}

struct Vblanks {
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
    CadenceFit fit;
    Display display;
    uint64_t seq = 0;
    double last_vb = 0.0;
    volatile LONG stop = 0;
    volatile LONG keep_alive = 0;
    volatile LONG wake_check = 0;
};

Vblanks vblanks;
volatile LONG monitor_done = 0;
std::atomic<bool> vblanks_started{false};

std::wstring primary_monitor_name() {
    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return L"";
    return mi.szDevice;
}

void note_device(IDirect3DDevice9 *dev) {
    if (!dev) return;
    seen_device = dev;
    until_recheck = judged_scene ? 120 : 5;
    std::wstring name = monitor_of(dev);
    if (name.empty()) return;
    bool changed = false;
    AcquireSRWLockExclusive(&monitor_lock);
    if (game_monitor != name) {
        game_monitor = name;
        changed = true;
    }
    ReleaseSRWLockExclusive(&monitor_lock);
    if (changed) InterlockedExchange(&vblanks.wake_check, 1);
}

void note_monitor() {
    auto dev = device_slot ? static_cast<IDirect3DDevice9 *>(*device_slot) : nullptr;
    if (!dev || (dev == seen_device && until_recheck-- > 0)) return;
    note_device(dev);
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

double qpc_freq_hz() {
    static double freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return double(f.QuadPart);
    }();
    return freq;
}

double now_seconds() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / qpc_freq_hz();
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

void publish(const Display &display) {
    AcquireSRWLockExclusive(&vblanks.lock);
    vblanks.fit = CadenceFit();
    vblanks.display = display;
    vblanks.last_vb = 0.0;
    ReleaseSRWLockExclusive(&vblanks.lock);
}

DWORD WINAPI time_vblanks(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    IDXGIOutput *out = nullptr;
    Display seen;
    int until_check = 0;
    int spin_count = 0;
    double prev_vb = 0.0;
    double started = now_seconds();
    while (!vblanks.stop && (vblanks.keep_alive || now_seconds() - started < 180)) {
        if (InterlockedExchange(&vblanks.wake_check, 0) || until_check-- <= 0) {
            until_check = 60;
            Display now = display_of_game();
            if (!out || now.device != seen.device || now.mode != seen.mode) {
                if (out) out->Release();
                out = now.device.empty() ? nullptr : output_named(now.device);
                seen = out ? now : Display();
                publish(seen);
                spin_count = 0;
                prev_vb = 0.0;
            }
        }
        if (!out || FAILED(out->WaitForVBlank())) {
            if (out) out->Release();
            out = nullptr;
            seen = Display();
            publish(seen);
            spin_count = 0;
            prev_vb = 0.0;
            for (int i = 0; i < 10 && !vblanks.stop && !vblanks.wake_check; i++) Sleep(10);
            until_check = 0;
            continue;
        }
        double t = now_seconds();
        if (prev_vb > 0.0 && t - prev_vb < 0.0005) {
            if (++spin_count >= 4) {
                out->Release();
                out = nullptr;
                seen = Display();
                publish(seen);
                spin_count = 0;
                prev_vb = 0.0;
                for (int i = 0; i < 50 && !vblanks.stop && !vblanks.wake_check; i++) Sleep(10);
                until_check = 0;
            }
            continue;
        }
        spin_count = 0;
        prev_vb = t;
        AcquireSRWLockExclusive(&vblanks.lock);
        vblanks.fit.feed(t);
        vblanks.seq++;
        vblanks.last_vb = t;
        ReleaseSRWLockExclusive(&vblanks.lock);
        WakeAllConditionVariable(&vblanks.cv);
    }
    if (out) out->Release();
    return 0;
}

Display judged;
SRWLOCK sync_lock = SRWLOCK_INIT;
PresentSync present_sync;
VBlankPacer pacer;
uint64_t last_present_seq = 0;
uint64_t seen_present_seq = 0;
double last_present_exit = 0.0;
bool last_present_synced = false;
int last_present_kind = 0;

bool vblank_for_pacer(double target_hz, double &hz, uint64_t &seq) {
    if (target_hz <= 0 || vblanks.stop) return false;
    double now = now_seconds();
    AcquireSRWLockShared(&vblanks.lock);
    seq = vblanks.seq;
    double fit_hz = vblanks.fit.hz();
    double sig = vblanks.display.signal;
    bool fresh = vblanks.last_vb > 0.0 && now - vblanks.last_vb <= 0.15;
    bool ok = fresh && fit_hz > 0 && vblanks.fit.span() >= 0.3 && vblank_matches(fit_hz, sig) && std::fabs(fit_hz - target_hz) <= 1.0;
    if (ok) hz = fit_hz;
    ReleaseSRWLockShared(&vblanks.lock);
    return ok;
}

void on_device_created(IDirect3DDevice9 *dev) {
    note_device(dev);
}

int present_recheck = 0;

void on_present(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain, double enter_s, double exit_s, HRESULT hr) {
    if (vblanks.stop) return;
    if (dev && (++present_recheck >= (judged_scene ? 120 : 5))) {
        present_recheck = 0;
        note_device(dev);
    }
    if (FAILED(hr) || hr == S_PRESENT_OCCLUDED) {
        AcquireSRWLockExclusive(&sync_lock);
        present_sync.reset();
        last_present_synced = false;
        last_present_kind = 0;
        ReleaseSRWLockExclusive(&sync_lock);
        return;
    }
    double target_hz = (config_of && average_setting) ? double(average_setting(config_of())) : 0.0;
    double vb_hz = 0.0;
    uint64_t vb_seq = 0;
    bool matches = accepted(target_hz) && vblank_for_pacer(target_hz, vb_hz, vb_seq);
    bool hw_synced = false;
    if (!monitor_done) {
        PresentSample ps_sample{};
        if (chain && matches) {
            IDirect3DSwapChain9Ex *chain_ex = nullptr;
            if (SUCCEEDED(chain->QueryInterface(__uuidof(IDirect3DSwapChain9Ex), reinterpret_cast<void **>(&chain_ex))) && chain_ex) {
                D3DPRESENTSTATS st{};
                if (SUCCEEDED(chain_ex->GetPresentStats(&st)) && st.PresentCount > 0 && st.SyncQPCTime.QuadPart > 0) {
                    ps_sample.valid = true;
                    ps_sample.present_count = st.PresentCount;
                    ps_sample.present_refresh = st.PresentRefreshCount;
                    ps_sample.sync_refresh = st.SyncRefreshCount;
                    ps_sample.sync_qpc_s = double(st.SyncQPCTime.QuadPart) / qpc_freq_hz();
                }
                chain_ex->Release();
            }
        }
        AcquireSRWLockExclusive(&sync_lock);
        hw_synced = present_sync.feed(enter_s, exit_s, ps_sample, vb_hz);
        ReleaseSRWLockExclusive(&sync_lock);
    }
    bool pace = matches && game_limits();
    bool was_active = pacer.active();
    pacer.observe_present(enter_s, exit_s, vb_seq, vb_hz, pace);
    if (!was_active && pacer.active()) {
        InterlockedExchange(&vblanks.keep_alive, 1);
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game was not syncing to display vblanks (%.1f fps on %.6f Hz display), pacing frames to vblank", pacer.unsynced_fps(), vb_hz);
    } else if (was_active && !pacer.active()) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: vblank pacing disengaged");
    }
    bool pacer_synced = false;
    if (pacer.should_wait(vb_seq, pace)) {
        double deadline = now_seconds() + 0.020;
        AcquireSRWLockExclusive(&vblanks.lock);
        uint64_t waited_seq = vblanks.seq;
        while (waited_seq == vb_seq && !vblanks.stop) {
            double left = deadline - now_seconds();
            if (left <= 0.0) break;
            DWORD wait_ms = std::max<DWORD>(1, DWORD(left * 1000.0 + 0.5));
            SleepConditionVariableSRW(&vblanks.cv, &vblanks.lock, wait_ms, 0);
            waited_seq = vblanks.seq;
        }
        ReleaseSRWLockExclusive(&vblanks.lock);
        if (waited_seq != vb_seq) {
            pacer_synced = pacer.note_paced(waited_seq);
            exit_s = now_seconds();
        }
    } else if (pacer.active() && pace) {
        pacer_synced = pacer.note_paced(vb_seq);
    }
    AcquireSRWLockExclusive(&sync_lock);
    last_present_seq++;
    last_present_exit = exit_s;
    last_present_synced = hw_synced || pacer_synced;
    last_present_kind = pacer_synced ? 2 : (hw_synced ? 1 : 0);
    ReleaseSRWLockExclusive(&sync_lock);
}

bool vblank_reading(double &hz, double &origin, double &span, double &hz_err, int &missed) {
    double now = now_seconds();
    AcquireSRWLockShared(&vblanks.lock);
    bool fresh = vblanks.last_vb > 0.0 && now - vblanks.last_vb <= 0.15;
    VBlankEstimate est{};
    bool rated = vblank_estimate(vblanks.fit, est);
    hz = est.hz;
    origin = est.origin;
    span = rated ? est.span : vblanks.fit.span();
    hz_err = rated ? est.hz_error : vblanks.fit.hz_error();
    bool ok = fresh && rated && vblanks.display.device == judged.device &&
              vblanks.display.mode == judged.mode && vblank_matches(hz, judged.signal);
    missed = vblanks.fit.dropped();
    ReleaseSRWLockShared(&vblanks.lock);
    return ok;
}

void show_progress(uint8_t *self, RefreshJudge::State state, int32_t frame, int32_t end) {
    bool quick = judge->target() > 0 && early_commit_open(rounds_logged, rounds_allowed(), frame, end) && (state != RefreshJudge::Stock || pacer.active());
    double live = *reinterpret_cast<double *>(self + off_sample);
    if (!(live > 1.0 && live < 1000.0)) live = judge->measured();
    double within = end > 0 ? std::clamp(double(frame) / end, 0.0, 1.0) : 0.0;
    double done = within;
    if (off_round && round_limit > 0) {
        int32_t round = std::clamp(*reinterpret_cast<int32_t *>(self + off_round), 0, round_limit - 1);
        done = (round + within) / round_limit;
    }
    double hz = 0, origin = 0, span = 0, hz_err = 0;
    int missed = 0;
    if (quick && !vblank_reading(hz, origin, span, hz_err, missed)) hz = 0;
    splash_monitor(quick ? hz : live, done, !quick);
}

static bool error_shown = false;
static double scene_started_at = 0.0;
static bool verify_logged = false;
static int display_recheck = 0;

uint64_t __fastcall scene(uint8_t *self, uint64_t a, uint64_t b, uint64_t c) {
    if (self != judged_scene) {
        splash_d3d_set_observing(true);
        judged_scene = self;
        delete judge;
        if (device_slot && *device_slot) note_device(static_cast<IDirect3DDevice9 *>(*device_slot));
        judged = display_of_game();
        judge = new RefreshJudge(accepted(judged.signal) ? judged.signal : 0.0);
        AcquireSRWLockExclusive(&sync_lock);
        frames.clear();
        ReleaseSRWLockExclusive(&sync_lock);
        scene_started_at = now_seconds();
        verify_logged = false;
        display_recheck = 30;
        HWND focus = nullptr;
        if (auto dev = device_slot ? static_cast<IDirect3DDevice9 *>(*device_slot) : nullptr) {
            D3DDEVICE_CREATION_PARAMETERS cp{};
            if (SUCCEEDED(dev->GetCreationParameters(&cp))) focus = cp.hFocusWindow;
        }
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: display signal %.6f Hz%s%s, game window %s", judged.signal, accepted(judged.signal) ? "" : ", outside the range the game accepts, measuring as usual",
               verify ? ", verifying against the game's own measurement" : "", focus && GetForegroundWindow() == focus ? "in front" : "not in front");
    } else if (display_recheck-- <= 0 && rounds_logged < rounds_allowed()) {
        display_recheck = 30;
        Display now = display_of_game();
        if (!now.device.empty() && (now.device != judged.device || now.mode != judged.mode)) {
            judged = now;
            delete judge;
            judge = new RefreshJudge(accepted(judged.signal) ? judged.signal : 0.0);
            AcquireSRWLockExclusive(&sync_lock);
            frames.clear();
            ReleaseSRWLockExclusive(&sync_lock);
            fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: display signal updated to %.6f Hz", judged.signal);
        }
    }
    if (*reinterpret_cast<int32_t *>(self + off_frame) >= *reinterpret_cast<int32_t *>(self + off_end) + 30 && !error_shown) {
        error_shown = true;
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: the game stayed on the check after its last round, showing its own error screen");
        splash_abort();
    }
    auto before = judge->state();
    auto state = judge->feed(now_seconds());
    if (state != before && state == RefreshJudge::Stock && judge->target() > 0 && !pacer.active()) {
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game draws at %.4f fps, not at the display's %.6f Hz, measuring as usual", judge->measured(), judge->target());
    }
    auto *frame = reinterpret_cast<int32_t *>(self + off_frame);
    int32_t end = *reinterpret_cast<int32_t *>(self + off_end);
    show_progress(self, state, *frame, end);
    double hz = 0, origin = 0, span = 0, hz_err = 0, frame_hz = 0, frame_span = 0, restarted = -1;
    int missed = 0;
    bool open = early_commit_open(rounds_logged, rounds_allowed(), *frame, end);
    bool vb_ok = open && vblank_reading(hz, origin, span, hz_err, missed) && accepted(hz);
    bool fast_lock = false;
    bool slow_lock = false;
    int present_kind = 0;
    if (vb_ok) {
        AcquireSRWLockShared(&sync_lock);
        fast_lock = frames.locked_sync(hz, origin, frame_hz, frame_span, &restarted);
        slow_lock = !fast_lock && frames.locked(hz, frame_hz, frame_span, &restarted);
        present_kind = last_present_kind;
        ReleaseSRWLockShared(&sync_lock);
    }
    bool ready = fast_lock || slow_lock;
    const char *lock_path = fast_lock ? (present_kind == 2 ? "paced" : "hardware") : "frames";
    auto validate_display = [](void *) -> bool {
        Display now = display_of_game();
        auto dev = device_slot ? static_cast<IDirect3DDevice9 *>(*device_slot) : nullptr;
        return now.device == judged.device && now.mode == judged.mode && dev && monitor_of(dev) == judged.device;
    };
    CommitAction action = decide_commit(ready, verify, verify_logged, validate_display, nullptr);
    if (action == CommitAction::VerifyLog) {
        verify_logged = true;
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: verify would commit %.6f Hz after %.2f s (%s, frames %.6f Hz over %.2f s, vblanks %.6f +/- %.6f Hz over %.1f s)",
               hz, now_seconds() - scene_started_at, lock_path, frame_hz, frame_span, hz, hz_err, span);
    }
    if (action != CommitAction::Commit) {
        bool deciding = *frame + 1 >= end;
        double pre_measured = deciding ? *reinterpret_cast<double *>(self + off_sample) : 0.0;
        if (deciding && !verify && rounds_logged + 1 < rounds_allowed() && accepted(pre_measured)) {
            double r_hz = 0, r_span = 0;
            AcquireSRWLockShared(&sync_lock);
            bool steady = frames.steady_round(pre_measured, r_hz, r_span);
            ReleaseSRWLockShared(&sync_lock);
            if (steady) {
                widen_window();
                fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: round %d steady (%.6f Hz over %.1f s), settling early", int(rounds_logged) + 1, r_hz, r_span);
            }
        }
        uint64_t r = orig_scene(self, a, b, c);
        bool retry = deciding && *frame == 0;
        if (deciding && InterlockedIncrement(&rounds_logged) <= 4) {
            if (!verify && !retry) {
                InterlockedExchange(&monitor_done, 1);
                if (!vblanks.keep_alive) {
                    InterlockedExchange(&vblanks.stop, 1);
                    splash_d3d_set_observing(false);
                }
            }
            double post_measured = *reinterpret_cast<double *>(self + off_sample);
            double measured = (pre_measured > 1.0 && pre_measured < 1000.0) ? pre_measured : post_measured;
            bool valid = vblank_reading(hz, origin, span, hz_err, missed);
            if (valid) {
                AcquireSRWLockShared(&sync_lock);
                bool lock = frames.locked(hz, frame_hz, frame_span);
                ReleaseSRWLockShared(&sync_lock);
                fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game measured %.9g Hz (drawing at %.4f fps); vblanks over %.1f s say %.6f +/- %.6f Hz (%+.1f ppm, %d missed); game frames over %.1f s say %.6f Hz%s",
                       measured, judge->measured(), span, hz, hz_err, (measured / hz - 1) * 1e6, missed, frame_span, frame_hz, lock ? ", one per refresh" : "");
            } else {
                fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: game measured %.9g Hz (drawing at %.4f fps); no vblank timing was available", measured, judge->measured());
            }
        }
        if (deciding) {
            AcquireSRWLockExclusive(&sync_lock);
            frames.clear();
            ReleaseSRWLockExclusive(&sync_lock);
        }
        return r;
    }
    prepare_commit(*frame, end, *reinterpret_cast<int32_t *>(self + off_counted));
    forced_hz = hz;
    widen_window();
    forcing = true;
    uint64_t r = orig_scene(self, a, b, c);
    forcing = false;
    InterlockedExchange(&monitor_done, 1);
    if (!vblanks.keep_alive) {
        InterlockedExchange(&vblanks.stop, 1);
        splash_d3d_set_observing(false);
    }
    char why[64] = "";
    if (restarted >= 0) std::snprintf(why, sizeof(why), ", restarted %.2f s in,", restarted);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "monitor check: committed in %.2f s (%s); game frames over %.2f s%s say %.6f Hz; vblanks over %.1f s say %.6f +/- %.6f Hz (%d missed); game stored %.9g Hz",
           now_seconds() - scene_started_at, lock_path, frame_span, why, frame_hz, span, hz, hz_err, missed, *reinterpret_cast<float *>(config_of() + off_committed));
    return r;
}

void __fastcall tick(void *timer) {
    double t = now_seconds();
    AcquireSRWLockExclusive(&sync_lock);
    bool synced = (last_present_seq == seen_present_seq + 1) && last_present_synced && t >= last_present_exit && (t - last_present_exit) <= 0.005;
    seen_present_seq = last_present_seq;
    frames.feed_sync(t, synced);
    ReleaseSRWLockExclusive(&sync_lock);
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
    if (w.size() != 1 || w[0] + 22 > fn + len || std::memcmp(w[0] + 2, &off_frame, 4) != 0) return hook(what, nullptr, nullptr, nullptr);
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
    if (!in_text(game, sampler, 16) || s[0] < fn + 5 || s[0][-5] != 0xE8) return hook(what, nullptr, nullptr, nullptr);
    auto stamp = find_stamp(game, rel32_target(s[0] - 5, 1, 5), sampler);
    device_slot = find_device_slot(game);
    if (!stamp || !device_slot) return hook(what, nullptr, nullptr, nullptr);
    if (!hook("monitor check frame times", stamp, reinterpret_cast<void *>(&tick), reinterpret_cast<void **>(&orig_tick)) ||
        !hook("monitor check frame rate", sampler, reinterpret_cast<void *>(&sample), reinterpret_cast<void **>(&orig_sample)) ||
        !hook("monitor check scene", fn, reinterpret_cast<void *>(&scene), reinterpret_cast<void **>(&orig_scene)))
        return false;
    verify = GetFileAttributesW((cache_dir() + L"verify-monitor").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (g_dry_run) return true;
    PresentObserver obs{};
    obs.on_device = on_device_created;
    obs.on_present = on_present;
    splash_d3d_set_observing(false);
    splash_d3d_set_observer(obs);
    if (!vblanks_started.exchange(true)) {
        HANDLE thread = CreateThread(nullptr, 0, time_vblanks, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return true;
}

}

void monitor_vblanks_early() {
    if (vblanks_started.exchange(true)) return;
    std::wstring prim = primary_monitor_name();
    if (!prim.empty()) {
        AcquireSRWLockExclusive(&monitor_lock);
        if (game_monitor.empty()) game_monitor = prim;
        ReleaseSRWLockExclusive(&monitor_lock);
    }
    HANDLE thread = CreateThread(nullptr, 0, time_vblanks, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
}

void monitor_reset_sync() {
    AcquireSRWLockExclusive(&sync_lock);
    present_sync.reset();
    frames.clear();
    last_present_synced = false;
    last_present_kind = 0;
    ReleaseSRWLockExclusive(&sync_lock);
    splash_d3d_set_observing(true);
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
