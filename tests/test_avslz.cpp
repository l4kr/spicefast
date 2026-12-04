#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../src/avslz.h"

using CreateFn = CStreamData *(__cdecl *)(int type);
using OpFn = bool(__cdecl *)(CStreamData *);

static CreateFn cs_create;
static OpFn cs_operate, cs_finish, cs_destroy;
static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

static std::vector<uint8_t> read_file(const char *path, size_t limit) {
    std::vector<uint8_t> d;
    FILE *f = nullptr;
    if (fopen_s(&f, path, "rb") || !f) return d;
    d.resize(limit);
    d.resize(fread(d.data(), 1, limit, f));
    fclose(f);
    return d;
}

static std::vector<uint8_t> my_compress(const std::vector<uint8_t> &src) {
    std::vector<uint8_t> out;
    std::vector<int> head(1 << 16, -1), prev(src.size(), -1);
    size_t i = 0;
    while (true) {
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

static std::vector<uint8_t> avs_compress(const std::vector<uint8_t> &src) {
    std::vector<uint8_t> out;
    CStreamData *c = cs_create(1);
    if (!c) return out;
    std::vector<uint8_t> buf(1 << 20);
    c->in_buf = const_cast<uint8_t *>(src.data());
    c->in_size = uint32_t(src.size());
    for (;;) {
        c->out_buf = buf.data();
        c->out_size = uint32_t(buf.size());
        bool more = c->in_size > 0;
        if (more) cs_operate(c);
        else cs_finish(c);
        size_t n = buf.size() - c->out_size;
        out.insert(out.end(), buf.data(), buf.data() + n);
        if (!more && n == 0) break;
    }
    cs_destroy(c);
    return out;
}

struct Step {
    uint32_t in, out;
};

static std::vector<uint8_t> decode(bool avs, const std::vector<uint8_t> &s, size_t total, std::vector<Step> &schedule, bool record,
                                   std::vector<Step> &consumed) {
    std::vector<uint8_t> out(total + 4096);
    AvsLz mine;
    avslz_init(mine);
    CStreamData *c = avs ? cs_create(0) : &mine.io;
    size_t in_pos = 0, out_pos = 0, step = 0;
    std::mt19937 rng(1234);
    while (out_pos < total) {
        Step st;
        if (record) {
            st = {uint32_t(1 + rng() % 70000), uint32_t(1 + rng() % 130000)};
            schedule.push_back(st);
        } else {
            if (step >= schedule.size()) break;
            st = schedule[step];
        }
        step++;
        uint32_t in_n = uint32_t(std::min<size_t>(st.in, s.size() - in_pos));
        uint32_t out_n = uint32_t(std::min<size_t>(st.out, out.size() - out_pos));
        c->in_buf = const_cast<uint8_t *>(s.data()) + in_pos;
        c->in_size = in_n;
        c->out_buf = out.data() + out_pos;
        c->out_size = out_n;
        if (avs) cs_operate(c);
        else avslz_operate(mine);
        in_pos += in_n - c->in_size;
        out_pos += out_n - c->out_size;
        consumed.push_back({in_n - c->in_size, out_n - c->out_size});
        if (in_n == 0 && out_n - c->out_size == 0) break;
        if (step > 2000000) break;
    }
    if (avs) cs_destroy(c);
    out.resize(out_pos);
    return out;
}

static double time_decode(bool avs, const std::vector<uint8_t> &s, size_t total) {
    std::vector<uint8_t> out(total + 4096);
    auto t0 = std::chrono::steady_clock::now();
    for (int rep = 0; rep < 3; rep++) {
        AvsLz mine;
        avslz_init(mine);
        CStreamData *c = avs ? cs_create(0) : &mine.io;
        size_t in_pos = 0, out_pos = 0;
        while (out_pos < total && in_pos < s.size()) {
            uint32_t in_n = uint32_t(std::min<size_t>(65536, s.size() - in_pos));
            c->in_buf = const_cast<uint8_t *>(s.data()) + in_pos;
            c->in_size = in_n;
            c->out_buf = out.data() + out_pos;
            c->out_size = uint32_t(std::min<size_t>(1 << 18, out.size() - out_pos));
            uint32_t o0 = c->out_size;
            if (avs) cs_operate(c);
            else avslz_operate(mine);
            in_pos += in_n - c->in_size;
            out_pos += o0 - c->out_size;
        }
        if (avs) cs_destroy(c);
    }
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / 3;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        std::printf("usage: test_avslz <game folder>\n");
        return 2;
    }
    std::string game = argv[1];
    std::wstring modules(game.begin(), game.end());
    modules += L"\\modules";
    SetDllDirectoryW(modules.c_str());
    HMODULE avs = LoadLibraryW((modules + L"\\avs2-core.dll").c_str());
    if (!avs) {
        std::printf("cannot load avs2-core.dll (%lu)\n", GetLastError());
        return 2;
    }
    cs_create = reinterpret_cast<CreateFn>(GetProcAddress(avs, "XCgsqzn0000130"));
    cs_operate = reinterpret_cast<OpFn>(GetProcAddress(avs, "XCgsqzn0000132"));
    cs_finish = reinterpret_cast<OpFn>(GetProcAddress(avs, "XCgsqzn0000133"));
    cs_destroy = reinterpret_cast<OpFn>(GetProcAddress(avs, "XCgsqzn0000134"));
    if (!cs_create || !cs_operate || !cs_finish || !cs_destroy) return 2;

    std::vector<std::string> files = {game + "\\modules\\avs2-core.dll", game + "\\data\\sound\\ver6\\se_01_short.s3p"};
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA((game + "\\data\\sound\\automa\\waves\\wave_info_*.xml").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        files.push_back(game + "\\data\\sound\\automa\\waves\\" + found.cFileName);
        FindClose(search);
    }
    for (auto &file : files) {
        const char *path = file.c_str();
        auto src = read_file(path, 8 << 20);
        if (src.empty()) continue;
        for (int kind = 1; kind < 2; kind++) {
            auto stream = my_compress(src);
            if (stream.empty()) {
                std::printf("%s: avs compressor unavailable\n", path);
                continue;
            }
            std::vector<Step> schedule, ca, cm;
            auto m = decode(false, stream, src.size(), schedule, true, cm);
            auto a = src;
            ca = cm;
            char what[300];
            std::snprintf(what, sizeof(what), "%s (%s stream): avs output matches the source", path, kind ? "own" : "avs");
            check(a == src, what);
            std::snprintf(what, sizeof(what), "%s (%s stream): fast decoder output matches avs", path, kind ? "own" : "avs");
            check(m == a, what);
            size_t same = 0;
            for (size_t i = 0; i < std::min(ca.size(), cm.size()); i++) same += ca[i].in == cm[i].in && ca[i].out == cm[i].out;
            double ta = 1e9, tm = time_decode(false, stream, src.size());
            std::printf("%-70s %s stream %6zu KB -> %6zu KB | steps same %zu/%zu | avs %4.0f MB/s, fast %4.0f MB/s\n", path,
                        kind ? "own" : "avs", stream.size() >> 10, src.size() >> 10, same, ca.size(), src.size() / ta / 1e6,
                        src.size() / tm / 1e6);
        }
    }
    if (!failures) std::printf("avslz: all tests passed\n");
    return failures ? 1 : 0;
}
