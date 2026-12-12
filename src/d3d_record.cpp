#include "d3d_record.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr int kHeads = 2, kRing = 3;
constexpr double kPeriod = 1.0 / 30;

struct Slot {
    IDirect3DSurface9 *rt = nullptr;
    IDirect3DQuery9 *done = nullptr;
    HANDLE shared = nullptr;
    ID3D11Texture2D *tex = nullptr, *staging = nullptr;
    long long seq = 0;
    std::atomic<int> state{0};
};

struct Head {
    int w = 0, h = 0;
    Slot slots[kRing];
    bool made = false, broken = false;
    long long seq = 0;
    bool chained = false;
    double due = 0;
    std::mutex lock;
    std::vector<uint8_t> latest;
    int lw = 0, lh = 0;
    HANDLE pipe = nullptr;
    long long written = 0;
    double last_read = 0, read_gap = 0, read_gap_at = 0, last_issue = 0, issue_gap = 0, issue_gap_at = 0;
    int calls = 0, early = 0, sized = 0, full = 0, failed = 0, pending = 0, waiting_read = 0;
};

Head heads[kHeads];
std::wstring dir, ffmpeg;
double limit = 150;
std::atomic<int> mode{0};
std::atomic<bool> writing{false};
IDirect3DDevice9 *owner = nullptr;
double started = -1;
HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
std::atomic<bool> reading{false};

double now() {
    static LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(freq.QuadPart);
}

long long epoch_ms() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (long long)(u.QuadPart / 10000ULL) - 11644473600000LL;
}

void note(const char *fmt, ...) {
    FILE *f = _wfopen((dir + L"\\rec.txt").c_str(), L"a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fclose(f);
}

HANDLE spawn(int index, int w, int h) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 24)) return nullptr;
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    HANDLE err = CreateFileW((dir + L"\\ffmpeg-" + std::to_wstring(index) + L".txt").c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
    wchar_t cmd[2048];
    std::swprintf(cmd, 2048,
                  L"\"%ls\" -hide_banner -loglevel error -f rawvideo -pix_fmt bgra -video_size %dx%d -framerate 30 -i - -c:v h264_nvenc -preset p5 -cq 16 -pix_fmt yuv420p -y \"%ls\\head%d.mkv\"",
                  ffmpeg.c_str(), w, h, dir.c_str(), index);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd;
    si.hStdOutput = err;
    si.hStdError = err;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(rd);
    if (err != INVALID_HANDLE_VALUE) CloseHandle(err);
    if (!ok) {
        CloseHandle(wr);
        return nullptr;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return wr;
}

void writer() {
    double t0 = now();
    long long n = 0;
    std::vector<uint8_t> frame;
    note("writer started at %lld", epoch_ms());
    while (now() - t0 < limit) {
        double due = t0 + double(n) * kPeriod;
        double wait = due - now();
        if (wait > 0) Sleep(DWORD(wait * 1000));
        for (int i = 0; i < kHeads; i++) {
            Head &h = heads[i];
            int w = 0, hh = 0;
            {
                std::lock_guard<std::mutex> g(h.lock);
                if (h.latest.empty()) continue;
                frame = h.latest;
                w = h.lw;
                hh = h.lh;
            }
            if (!h.pipe) {
                h.pipe = spawn(i, w, hh);
                note("head %d %dx%d first frame at writer frame %lld, %lld", i, w, hh, n, epoch_ms());
                if (!h.pipe) continue;
            }
            DWORD done = 0;
            if (!WriteFile(h.pipe, frame.data(), DWORD(frame.size()), &done, nullptr) || done != frame.size()) {
                CloseHandle(h.pipe);
                h.pipe = INVALID_HANDLE_VALUE;
                continue;
            }
            h.written++;
        }
        n++;
    }
    for (int i = 0; i < kHeads; i++) {
        if (heads[i].pipe && heads[i].pipe != INVALID_HANDLE_VALUE) CloseHandle(heads[i].pipe);
        note("head %d wrote %lld frames", i, heads[i].written);
    }
    note("writer stopped at %lld", epoch_ms());
}

bool settings() {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&settings), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return false;
    std::wstring file = path;
    file = file.substr(0, file.find_last_of(L"\\/") + 1) + L"record.txt";
    FILE *f = _wfopen(file.c_str(), L"r, ccs=UTF-8");
    if (!f) return false;
    wchar_t line[MAX_PATH];
    std::wstring lines[3];
    for (auto &l : lines) {
        if (!std::fgetws(line, MAX_PATH, f)) break;
        l = line;
        while (!l.empty() && (l.back() == L'\n' || l.back() == L'\r')) l.pop_back();
    }
    std::fclose(f);
    if (lines[0].empty()) return false;
    dir = lines[0];
    ffmpeg = lines[1].empty() ? L"ffmpeg.exe" : lines[1];
    if (!lines[2].empty()) limit = std::max(5.0, _wtof(lines[2].c_str()));
    CreateDirectoryW(dir.c_str(), nullptr);
    return true;
}

void reader() {
    ID3D11Device *dev = nullptr;
    ID3D11DeviceContext *ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        note("reader: no D3D11 device");
        return;
    }
    IDXGIDevice *dx = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dx)))) {
        dx->SetGPUThreadPriority(7);
        dx->Release();
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    note("reader started");
    while (mode == 1) {
        WaitForSingleObject(wake, 50);
        for (int i = 0; i < kHeads; i++) {
            Head &h = heads[i];
            for (;;) {
                Slot *next = nullptr;
                for (auto &sl : h.slots)
                    if (sl.state == 2 && (!next || sl.seq < next->seq)) next = &sl;
                if (!next) break;
                Slot &sl = *next;
                if (!sl.tex && FAILED(dev->OpenSharedResource(sl.shared, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(&sl.tex)))) {
                    note("reader: head %d could not open the shared frame", i);
                    h.broken = true;
                    sl.state = 0;
                    continue;
                }
                if (!sl.staging) {
                    D3D11_TEXTURE2D_DESC d;
                    sl.tex->GetDesc(&d);
                    d.Usage = D3D11_USAGE_STAGING;
                    d.BindFlags = 0;
                    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    d.MiscFlags = 0;
                    if (FAILED(dev->CreateTexture2D(&d, nullptr, &sl.staging))) {
                        h.broken = true;
                        sl.state = 0;
                        continue;
                    }
                }
                ctx->CopyResource(sl.staging, sl.tex);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(ctx->Map(sl.staging, 0, D3D11_MAP_READ, 0, &m))) {
                    std::lock_guard<std::mutex> g(h.lock);
                    h.latest.resize(size_t(h.w) * h.h * 4);
                    for (int y = 0; y < h.h; y++)
                        std::memcpy(h.latest.data() + size_t(y) * h.w * 4, static_cast<uint8_t *>(m.pData) + size_t(y) * m.RowPitch, size_t(h.w) * 4);
                    h.lw = h.w;
                    h.lh = h.h;
                    ctx->Unmap(sl.staging, 0);
                    double t = now();
                    if (h.last_read > 0 && t - h.last_read > h.read_gap) {
                        h.read_gap = t - h.last_read;
                        h.read_gap_at = t - started;
                        if (h.read_gap > 0.3) note("head %d: %.2f s without a frame read, ending %.1f s in", i, h.read_gap, h.read_gap_at);
                    }
                    h.last_read = t;
                }
                sl.state = 0;
            }
        }
    }
}

bool make(IDirect3DDevice9 *dev, Head &h, int w, int hh) {
    h.made = true;
    h.w = w;
    h.h = hh;
    for (auto &sl : h.slots) {
        if (FAILED(dev->CreateRenderTarget(w, hh, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &sl.rt, &sl.shared)) || !sl.shared ||
            FAILED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &sl.done))) {
            note("head %dx%d: could not make shared frames", w, hh);
            h.broken = true;
            return false;
        }
    }
    return true;
}

void capture(IDirect3DDevice9 *dev, int i, IDirect3DSurface9 *bb) {
    Head &h = heads[i];
    if (h.broken) return;
    bool woke = false;
    h.calls++;
    for (auto &sl : h.slots)
        if (sl.state == 1 && sl.done->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_OK) {
            sl.state = 2;
            woke = true;
        }
    if (woke) SetEvent(wake);
    double t = now();
    if (t < h.due) {
        h.early++;
        return;
    }
    D3DSURFACE_DESC d;
    if (FAILED(bb->GetDesc(&d))) return;
    if (!h.made && !make(dev, h, int(d.Width), int(d.Height))) return;
    if (int(d.Width) != h.w || int(d.Height) != h.h) {
        h.sized++;
        return;
    }
    Slot *free = nullptr;
    for (auto &sl : h.slots)
        if (sl.state == 0) {
            free = &sl;
            break;
        }
    if (!free) {
        h.full++;
        for (auto &sl : h.slots) {
            if (sl.state == 1) h.pending++;
            if (sl.state == 2) h.waiting_read++;
        }
        return;
    }
    h.due = t - h.due > 0.1 ? t + kPeriod : h.due + kPeriod;
    if (FAILED(dev->StretchRect(bb, nullptr, free->rt, nullptr, D3DTEXF_NONE))) {
        h.failed++;
        return;
    }
    free->done->Issue(D3DISSUE_END);
    if (h.last_issue > 0 && t - h.last_issue > h.issue_gap) {
        h.issue_gap = t - h.last_issue;
        h.issue_gap_at = t - started;
        if (h.issue_gap > 0.3)
            note("head %d: %.2f s without a frame captured, ending %.1f s in; calls %d, too soon %d, other size %d, no free slot %d (gpu %d, reader %d), copy failed %d", i, h.issue_gap,
                 h.issue_gap_at, h.calls, h.early, h.sized, h.full, h.pending, h.waiting_read, h.failed);
    }
    h.calls = h.early = h.sized = h.full = h.pending = h.waiting_read = h.failed = 0;
    h.last_issue = t;
    free->seq = ++h.seq;
    free->state = 1;
}
}

void d3d_record(IDirect3DDevice9 *dev, IDirect3DSwapChain9 *chain) {
    if (mode == 0) {
        mode = settings() ? 1 : 2;
        if (mode == 2) return;
    }
    if (mode != 1 || !dev) return;
    static std::mutex one;
    std::unique_lock<std::mutex> g(one, std::try_to_lock);
    if (!g.owns_lock()) return;
    if (!owner) owner = dev;
    if (owner != dev) return;
    if (started < 0) started = now();
    if (now() - started > limit) {
        mode = 2;
        return;
    }
    if (!writing.exchange(true)) std::thread(writer).detach();
    if (!reading.exchange(true)) std::thread(reader).detach();
    if (chain) {
        int found = -1;
        UINT n = std::min<UINT>(dev->GetNumberOfSwapChains(), kHeads);
        for (UINT i = 0; i < n && found < 0; i++) {
            IDirect3DSwapChain9 *c = nullptr;
            if (SUCCEEDED(dev->GetSwapChain(i, &c)) && c) {
                if (c == chain) found = int(i);
                c->Release();
            }
        }
        if (found < 0) return;
        heads[found].chained = true;
        IDirect3DSurface9 *bb = nullptr;
        if (SUCCEEDED(chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            capture(dev, found, bb);
            bb->Release();
        }
        return;
    }
    UINT n = std::min<UINT>(dev->GetNumberOfSwapChains(), kHeads);
    for (UINT i = 0; i < n; i++) {
        IDirect3DSurface9 *bb = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(i, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            capture(dev, int(i), bb);
            bb->Release();
        }
    }
}
