#include <windows.h>

#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "../src/avslz.h"
#include "../src/lzprefetch.h"
#include "../src/memory_room.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

static std::vector<uint8_t> compress(const std::vector<uint8_t> &src) {
    std::vector<uint8_t> out;
    std::vector<int> head(1 << 16, -1), prev(src.size(), -1);
    size_t i = 0;
    for (;;) {
        size_t flag_at = out.size();
        out.push_back(0);
        uint8_t flag = 0;
        for (int bit = 0; bit < 8; bit++) {
            if (i >= src.size()) {
                out.push_back(0);
                out.push_back(0);
                out[flag_at] = flag;
                return out;
            }
            int best = 0, best_d = 0;
            if (i + 3 <= src.size()) {
                uint32_t h = (src[i] << 8 ^ src[i + 1] << 4 ^ src[i + 2]) & 0xFFFF;
                for (int c = head[h], tries = 0; c >= 0 && i - c < 4096 && tries < 16; c = prev[c], tries++) {
                    int n = 0;
                    while (n < 18 && i + n < src.size() && src[c + n] == src[i + n]) n++;
                    if (n > best) best = n, best_d = int(i - c);
                }
            }
            auto add = [&](size_t p) {
                if (p + 3 <= src.size()) {
                    uint32_t h = (src[p] << 8 ^ src[p + 1] << 4 ^ src[p + 2]) & 0xFFFF;
                    prev[p] = head[h];
                    head[h] = int(p);
                }
            };
            if (best >= 3) {
                uint16_t w = uint16_t(best_d << 4 | (best - 3));
                out.push_back(uint8_t(w >> 8));
                out.push_back(uint8_t(w));
                for (int k = 0; k < best; k++) add(i + k);
                i += best;
            } else {
                flag |= 1 << bit;
                out.push_back(src[i]);
                add(i);
                i++;
            }
        }
        out[flag_at] = flag;
    }
}

static std::vector<uint8_t> image(std::mt19937 &rng, size_t n) {
    std::vector<uint8_t> v(n);
    uint32_t pixel = rng();
    for (size_t i = 0; i < n; i += 4) {
        if (rng() % 7 == 0) pixel = rng();
        uint32_t p = pixel ^ (rng() % 11 == 0 ? rng() & 0x0F0F0F0F : 0);
        std::memcpy(&v[i], &p, std::min<size_t>(4, n - i));
    }
    return v;
}

struct AfpResult {
    std::vector<uint8_t> out;
    bool ended = false;
};

static AfpResult afp_load(LzStream &s, const std::vector<uint8_t> &comp, uint32_t band) {
    AfpResult r;
    std::vector<uint8_t> in_buf(band), out_buf(band);
    size_t remaining = comp.size(), read = 0;
    CStreamData io{};
    for (;;) {
        uint32_t n = uint32_t(std::min<size_t>(remaining, band));
        std::memcpy(in_buf.data(), comp.data() + read, n);
        read += n;
        remaining -= n;
        io.in_buf = in_buf.data();
        io.in_size = n;
        if (!io.out_buf) {
            io.out_buf = out_buf.data();
            io.out_size = band;
        }
        bool stop = false;
        for (int guard = 0; guard < 1000000; guard++) {
            bool end = s.operate(io);
            if (!end && io.in_size == 0) break;
            size_t produced = band - io.out_size;
            r.out.insert(r.out.end(), out_buf.begin(), out_buf.begin() + produced);
            io.out_buf = out_buf.data();
            io.out_size = band;
            if (end) {
                r.ended = true;
                stop = true;
                break;
            }
        }
        if (stop || remaining == 0) break;
    }
    return r;
}

static std::vector<uint8_t> direct(const std::vector<uint8_t> &comp, size_t dec) {
    std::vector<uint8_t> out(dec);
    AvsLz z;
    avslz_init(z);
    z.io = {out.data(), const_cast<uint8_t *>(comp.data()), uint32_t(dec), uint32_t(comp.size())};
    avslz_operate(z);
    out.resize(dec - z.io.out_size);
    return out;
}

int main() {
    std::mt19937 rng(77);
    struct Blob {
        std::vector<uint8_t> raw, comp;
    };
    std::vector<Blob> blobs;
    for (size_t size : {640u, 7168u, 65272u, 184672u, 318400u, 1369440u}) {
        Blob b;
        b.raw = image(rng, size);
        b.comp = compress(b.raw);
        blobs.push_back(std::move(b));
    }
    check(direct(blobs[3].comp, blobs[3].raw.size()) == blobs[3].raw, "reference decoder round-trips");

    LzPrefetch pre(4, 64ull << 20);
    for (auto &b : blobs) pre.add(b.comp.data(), uint32_t(b.comp.size()), uint32_t(b.raw.size()), 0);
    Blob altered = blobs[5];
    altered.raw[altered.raw.size() - 100] ^= 0x55;
    altered.comp = compress(altered.raw);
    Blob unknown;
    unknown.raw = image(rng, 200000);
    unknown.comp = compress(unknown.raw);
    pre.start();
    for (int i = 0; i < 20000 && pre.stats().decoded < blobs.size(); i++) Sleep(1);
    check(pre.stats().decoded == blobs.size(), "workers decode every queued blob");

    {
        LzPrefetch one(1, 64ull << 20);
        const Blob &b = blobs[5];
        one.add(b.comp.data(), uint32_t(b.comp.size()), uint32_t(b.raw.size()), 0);
        one.start();
        for (int i = 0; i < 20000 && one.stats().decoded < 1; i++) Sleep(1);
        auto *e = one.bind(b.comp.data(), uint32_t(b.comp.size()), uint32_t(b.raw.size()));
        check(e && one.wait_ready(e) && uintptr_t(e->out) >= high_memory_start, "decoded textures stay far above the game's DLLs");
        if (e) one.release(e, false);
    }

    for (uint32_t band : {63400u, 65272u, 4096u, 1500u, 1u << 22}) {
        {
            LzStream s(&pre, true);
            auto r = afp_load(s, blobs[4].comp, band);
            check(r.ended && r.out == blobs[4].raw && s.verify_failures() == 0, "verify mode agrees");
        }
        {
            LzStream s(&pre, false);
            auto r = afp_load(s, altered.comp, band);
            char what[128];
            std::snprintf(what, sizeof(what), "altered blob band %u decodes its own bytes", band);
            check(r.ended && r.out == altered.raw, what);
        }
        for (size_t i = 0; i < blobs.size(); i++) {
            LzStream s(&pre, false);
            auto r = afp_load(s, blobs[i].comp, band);
            char what[128];
            std::snprintf(what, sizeof(what), "blob %zu band %u replays byte-identical", i, band);
            check(r.ended && r.out == blobs[i].raw, what);
        }
        {
            LzStream s(&pre, false);
            auto r = afp_load(s, unknown.comp, band);
            char what[128];
            std::snprintf(what, sizeof(what), "unknown blob band %u decodes normally", band);
            check(r.ended && r.out == unknown.raw, what);
        }
    }
    auto st = pre.stats();
    check(st.replayed > 0, "prefetched blobs were replayed");
    check(st.fallbacks > 0, "altered blob fell back");
    pre.stop();

    {
        std::vector<std::string> seed = {"data/graphic/0/missing.ifs", "data/graphic/0/active.ifs", "data/graphic/0/later.ifs"};
        auto fake_exists = [](const std::wstring &p) -> bool { return p.find(L"missing.ifs") == std::wstring::npos; };
        bool any = false;
        auto paths = resolve_prefetch_paths(L"C:\\game\\", seed, any, fake_exists);
        check(any && paths.size() == seed.size() && paths[0].empty() && paths[1] == L"C:\\game\\data\\graphic\\0\\active.ifs" &&
                  paths[2] == L"C:\\game\\data\\graphic\\0\\later.ifs",
              "missing archives leave empty placeholders so prefetch group indices match learned indices");
        LzPrefetch grouped(2, 64ull << 20);
        for (size_t i = 0; i < paths.size(); i++) {
            if (paths[i].empty()) continue;
            if (paths[i].find(L"active.ifs") != std::wstring::npos)
                grouped.add(blobs[1].comp.data(), uint32_t(blobs[1].comp.size()), uint32_t(blobs[1].raw.size()), int(i));
            if (paths[i].find(L"later.ifs") != std::wstring::npos)
                grouped.add(blobs[2].comp.data(), uint32_t(blobs[2].comp.size()), uint32_t(blobs[2].raw.size()), int(i));
        }
        grouped.start();
        for (int i = 0; i < 20000 && grouped.stats().decoded < 2; i++) Sleep(1);
        grouped.advance(1);
        check(grouped.stats().evicted == 0, "advancing to an archive after a missing one does not evict the current archive");
        LzStream s(&grouped, false);
        auto r = afp_load(s, blobs[1].comp, 65272);
        check(r.ended && r.out == blobs[1].raw && grouped.stats().replayed == 1, "current archive replays after a missing earlier archive");
        grouped.stop();
        check(grouped.bind(blobs[2].comp.data(), uint32_t(blobs[2].comp.size()), uint32_t(blobs[2].raw.size())) == nullptr, "bind returns null after stop");
    }

    {
        LzPrefetch live(2, 64ull << 20);
        live.add(blobs[3].comp.data(), uint32_t(blobs[3].comp.size()), uint32_t(blobs[3].raw.size()), 0);
        live.add(blobs[4].comp.data(), uint32_t(blobs[4].comp.size()), uint32_t(blobs[4].raw.size()), 0);
        live.start();
        for (int i = 0; i < 20000 && live.stats().decoded < 2; i++) Sleep(1);
        auto *e = live.bind(blobs[3].comp.data(), uint32_t(blobs[3].comp.size()), uint32_t(blobs[3].raw.size()));
        check(e != nullptr, "entry binds before stop");
        live.stop();
        check(live.bind(blobs[4].comp.data(), uint32_t(blobs[4].comp.size()), uint32_t(blobs[4].raw.size())) == nullptr, "remaining entries cannot bind after stop");
        std::atomic<bool> drained{false};
        std::thread waiter([&] {
            live.wait_drained();
            drained.store(true, std::memory_order_release);
        });
        Sleep(20);
        check(!drained.load(std::memory_order_acquire), "wait_drained blocks while a bound entry is still active");
        live.release(e, true);
        waiter.join();
        check(drained.load(std::memory_order_acquire), "wait_drained unblocks once active entries are released");
    }

    if (failures == 0) std::printf("lzprefetch: all tests passed (replayed %llu, fallbacks %llu)\n", (unsigned long long)st.replayed,
                                   (unsigned long long)st.fallbacks);
    return failures == 0 ? 0 : 1;
}
