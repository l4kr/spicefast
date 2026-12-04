#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "avslz.h"
#include "lzprefetch.h"
#include "fixes.h"
#include "spicesdk.h"

using CreateFn = CStreamData *(__cdecl *)(int type);
using OpFn = bool(__cdecl *)(CStreamData *);

static CreateFn create_orig;
static OpFn operate_orig, finish_orig, destroy_orig;
static std::mutex lock;
static std::unordered_map<CStreamData *, LzStream *> sides;
static std::unordered_map<CStreamData *, AvsLz *> shadows;
static bool verify = false, verify_prefetch = false;
static std::atomic<long long> prefetch_mismatches{0};
static std::atomic<long long> lz_ticks{0}, lz_out{0};

void lz_report() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    double s = double(lz_ticks.load()) / f.QuadPart;
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "lz: %lld MB in %.3fs (%.0f MB/s)", lz_out.load() >> 20, s, s > 0 ? (lz_out.load() >> 20) / s : 0.0);
    if (verify_prefetch) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "lz prefetch verify: %lld mismatched so far", prefetch_mismatches.load());
}
static std::atomic<long long> checked{0}, mismatched{0}, avs_true{0}, ret_diff{0};

static LzStream *side_of(CStreamData *c) {
    std::lock_guard<std::mutex> g(lock);
    auto it = sides.find(c);
    return it == sides.end() ? nullptr : it->second;
}

static CStreamData *__cdecl create_hook(int type) {
    CStreamData *c = create_orig(type);
    if (type != 0 || !c) return c;
    std::lock_guard<std::mutex> g(lock);
    if (verify) {
        auto z = new AvsLz;
        avslz_init(*z);
        shadows[c] = z;
    } else {
        sides[c] = new LzStream(lz_prefetch(), verify_prefetch);
    }
    return c;
}

static void compare(CStreamData *c, const CStreamData &before, bool want_r) {
    AvsLz *z = nullptr;
    {
        std::lock_guard<std::mutex> g(lock);
        auto it = shadows.find(c);
        if (it == shadows.end()) return;
        z = it->second;
    }
    std::vector<uint8_t> out(before.out_size);
    z->io = {out.data(), before.in_buf, before.out_size, before.in_size};
    bool got_r = avslz_operate(*z);
    if (want_r) avs_true++;
    if (got_r != want_r) ret_diff++;
    uint32_t want_in = before.in_size - c->in_size, want_out = before.out_size - c->out_size;
    uint32_t got_in = before.in_size - z->io.in_size, got_out = before.out_size - z->io.out_size;
    bool same = want_out == got_out && std::memcmp(out.data(), before.out_buf, want_out) == 0 && want_in == got_in;
    long long n = ++checked;
    if (!same) {
        long long m = ++mismatched;
        if (m <= 8)
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "lz verify mismatch: in %u/%u out %u/%u ended %d total %llu", want_in, got_in, want_out,
                   got_out, int(z->state), (unsigned long long)z->total);
        std::lock_guard<std::mutex> g(lock);
        shadows.erase(c);
        delete z;
    }
    if (n % 5000 == 0) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "lz verify: %lld calls checked, %lld mismatched, avs true %lld, return differs %lld", n, mismatched.load(),
                                    avs_true.load(), ret_diff.load());
}

static bool __cdecl operate_hook(CStreamData *c) {
    if (LzStream *z = side_of(c)) {
        uint32_t before = c->out_size;
        LARGE_INTEGER a, b;
        QueryPerformanceCounter(&a);
        bool r = z->operate(*c);
        QueryPerformanceCounter(&b);
        lz_ticks += b.QuadPart - a.QuadPart;
        lz_out += before - c->out_size;
        if (r) reinterpret_cast<uint8_t *>(c)[0x19] = 0;
        return r;
    }
    if (!verify) return operate_orig(c);
    CStreamData before = *c;
    bool r = operate_orig(c);
    compare(c, before, r);
    return r;
}

static bool __cdecl finish_hook(CStreamData *c) {
    if (LzStream *z = side_of(c)) {
        if (z->operate(*c)) reinterpret_cast<uint8_t *>(c)[0x19] = 0;
        prefetch_mismatches += z->verify_failures();
        z->reset();
    }
    bool r = finish_orig(c);
    if (verify) {
        std::lock_guard<std::mutex> g(lock);
        auto it = shadows.find(c);
        if (it != shadows.end()) avslz_init(*it->second);
    }
    return r;
}

static bool __cdecl destroy_hook(CStreamData *c) {
    {
        std::lock_guard<std::mutex> g(lock);
        auto it = sides.find(c);
        if (it != sides.end()) {
            prefetch_mismatches += it->second->verify_failures();
            delete it->second;
            sides.erase(it);
        }
        auto sh = shadows.find(c);
        if (sh != shadows.end()) {
            delete sh->second;
            shadows.erase(sh);
        }
    }
    return destroy_orig(c);
}

static bool apply(const Module &) {
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    auto c = avs ? GetProcAddress(avs, "XCgsqzn0000130") : nullptr;
    auto o = avs ? GetProcAddress(avs, "XCgsqzn0000132") : nullptr;
    auto f = avs ? GetProcAddress(avs, "XCgsqzn0000133") : nullptr;
    auto d = avs ? GetProcAddress(avs, "XCgsqzn0000134") : nullptr;
    if (!c || !o || !f || !d) return hook("lz decoder", nullptr, nullptr, nullptr);
    wchar_t *local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
        verify = GetFileAttributesW((std::wstring(local) + L"\\spicefast\\cache\\verify-lz").c_str()) != INVALID_FILE_ATTRIBUTES;
        verify_prefetch = GetFileAttributesW((std::wstring(local) + L"\\spicefast\\cache\\verify-prefetch").c_str()) != INVALID_FILE_ATTRIBUTES;
        CoTaskMemFree(local);
    }
    return hook("lz create", c, reinterpret_cast<void *>(create_hook), reinterpret_cast<void **>(&create_orig)) &&
           hook("lz operate", o, reinterpret_cast<void *>(operate_hook), reinterpret_cast<void **>(&operate_orig)) &&
           hook("lz finish", f, reinterpret_cast<void *>(finish_hook), reinterpret_cast<void **>(&finish_orig)) &&
           hook("lz destroy", d, reinterpret_cast<void *>(destroy_hook), reinterpret_cast<void **>(&destroy_orig));
}

Fix fix_cstream() { return {"faster LZ decompression for game assets", apply}; }
