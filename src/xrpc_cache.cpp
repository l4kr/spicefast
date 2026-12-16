#include "xrpc_cache.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstring>
#include <memory>
#include <thread>

#include "avslz.h"
#include "kbin.h"

namespace {

const uint8_t secret[26] = {0x69, 0xD7, 0x46, 0x27, 0xD9, 0x85, 0xEE, 0x21, 0x87, 0x16, 0x15, 0x70, 0xD0,
                            0x8D, 0x93, 0xB1, 0x24, 0x55, 0x03, 0x5B, 0x6D, 0xF0, 0xD8, 0x20, 0x5D, 0xF5};

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool md5(const uint8_t *data, size_t len, uint8_t out[16]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = BCryptHash(alg, nullptr, 0, const_cast<uint8_t *>(data), static_cast<ULONG>(len), out, 16) == 0;
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

void rc4(const uint8_t *key, size_t key_len, std::vector<uint8_t> &data) {
    uint8_t s[256];
    for (int i = 0; i < 256; i++) s[i] = static_cast<uint8_t>(i);
    for (int i = 0, j = 0; i < 256; i++) {
        j = (j + s[i] + key[i % key_len]) & 255;
        std::swap(s[i], s[j]);
    }
    int i = 0, j = 0;
    for (auto &b : data) {
        i = (i + 1) & 255;
        j = (j + s[i]) & 255;
        std::swap(s[i], s[j]);
        b ^= s[(s[i] + s[j]) & 255];
    }
}

bool lz_decode(const std::vector<uint8_t> &in, std::vector<uint8_t> &out) {
    std::vector<uint8_t> padded(in);
    padded.resize(in.size() + 32, 0);
    auto z = std::make_unique<AvsLz>();
    avslz_init(*z);
    z->io.in_buf = padded.data();
    z->io.in_size = static_cast<uint32_t>(in.size());
    out.clear();
    const size_t step = 1 << 16, cap = 64u << 20;
    for (;;) {
        size_t at = out.size();
        if (at >= cap) return false;
        out.resize(at + step);
        z->io.out_buf = out.data() + at;
        z->io.out_size = static_cast<uint32_t>(step);
        uint32_t before_in = z->io.in_size;
        bool ended = avslz_operate(*z);
        out.resize(at + (step - z->io.out_size));
        if (ended) return true;
        if (z->io.in_size == 0 || (z->io.in_size == before_in && out.size() == at)) return false;
    }
}

bool iequal_prefix(const char *line, const char *name, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char a = line[i], b = name[i];
        if (!a) return false;
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

void put_u32(std::string &s, uint32_t v) { s.append(reinterpret_cast<const char *>(&v), 4); }
void put_u64(std::string &s, uint64_t v) { s.append(reinterpret_cast<const char *>(&v), 8); }
void put_str(std::string &s, const std::string &v) {
    put_u32(s, static_cast<uint32_t>(v.size()));
    s += v;
}

struct Reader {
    const std::string &s;
    size_t pos = 0;
    bool ok = true;
    bool raw(void *out, size_t n) {
        if (!ok || pos + n > s.size()) return ok = false;
        std::memcpy(out, s.data() + pos, n);
        pos += n;
        return true;
    }
    uint32_t u32() {
        uint32_t v = 0;
        raw(&v, 4);
        return v;
    }
    uint64_t u64() {
        uint64_t v = 0;
        raw(&v, 8);
        return v;
    }
    std::string str() {
        uint32_t n = u32();
        if (!ok || pos + n > s.size()) {
            ok = false;
            return {};
        }
        std::string v = s.substr(pos, n);
        pos += n;
        return v;
    }
};

uint64_t fnv(const char *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ static_cast<uint8_t>(p[i])) * 1099511628211ull;
    return h;
}

void canonical(const KNode &n, std::string &out) {
    put_str(out, n.name);
    out += static_cast<char>(n.type);
    out += n.array ? '1' : '0';
    put_str(out, std::string(n.value.begin(), n.value.end()));
    put_u32(out, static_cast<uint32_t>(n.attrs.size()));
    for (auto &a : n.attrs) {
        put_str(out, a.first);
        put_str(out, a.second);
    }
    put_u32(out, static_cast<uint32_t>(n.children.size()));
    for (auto &c : n.children) canonical(c, out);
}

bool reply_says_failure(const XrpcReply &r) {
    std::string info, compress;
    for (auto &h : r.headers) {
        if (h.ret <= 0) continue;
        std::string v = h.value.substr(0, static_cast<size_t>(h.ret) < h.value.size() ? static_cast<size_t>(h.ret) : h.value.size());
        if (_stricmp(h.name.c_str(), "X-Eamuse-Info") == 0) info = v;
        if (_stricmp(h.name.c_str(), "X-Compress") == 0) compress = v;
    }
    std::vector<uint8_t> plain;
    KNode root;
    if (!eamuse_decode(info, compress, r.body.data(), r.body.size(), plain) || !kbin_parse(plain.data(), plain.size(), root)) return false;
    for (auto &c : root.children) {
        auto it = c.attrs.find("status");
        if (it != c.attrs.end() && it->second != "0") return true;
    }
    return false;
}

bool write_atomic(const std::wstring &path, const std::string &bytes) {
    auto tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    bool ok = WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) && wrote == bytes.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool read_all(const std::wstring &path, std::string &out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart < (64ll << 20);
    if (ok) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = out.empty() || (ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
    }
    CloseHandle(f);
    return ok;
}

uint64_t unix_now() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = (uint64_t(ft.dwHighDateTime) << 32 | ft.dwLowDateTime) / 10000000ull;
    return t > 11644473600ull ? t - 11644473600ull : 0;
}

}

std::string httpac_header(const char *const *headers, const char *name) {
    if (!headers || !name) return {};
    size_t n = std::strlen(name);
    for (; *headers; headers++) {
        const char *line = *headers;
        if (!iequal_prefix(line, name, n) || line[n] != ':') continue;
        const char *v = line + n + 1;
        while (*v == ' ' || *v == '\t') v++;
        std::string out(v);
        while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ')) out.pop_back();
        return out;
    }
    return {};
}

bool eamuse_decode(const std::string &info, const std::string &compress, const uint8_t *body, size_t len, std::vector<uint8_t> &plain) {
    std::vector<uint8_t> data(body, body + len);
    if (!info.empty()) {
        if (info.size() != 15 || info[0] != '1' || info[1] != '-' || info[10] != '-') return false;
        const std::string hex = info.substr(2, 8) + info.substr(11, 4);
        uint8_t material[6 + sizeof(secret)];
        for (size_t i = 0; i < 6; i++) {
            int hi = hex_digit(hex[i * 2]), lo = hex_digit(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            material[i] = static_cast<uint8_t>(hi << 4 | lo);
        }
        std::memcpy(material + 6, secret, sizeof(secret));
        uint8_t key[16];
        if (!md5(material, sizeof(material), key)) return false;
        rc4(key, sizeof(key), data);
    }
    if (_stricmp(compress.c_str(), "lz77") == 0) return lz_decode(data, plain);
    if (compress.empty() || _stricmp(compress.c_str(), "none") == 0) {
        plain = std::move(data);
        return true;
    }
    return false;
}

bool xrpc_request_key(const std::string &url, const std::vector<uint8_t> &kbin, std::string &key) {
    KNode root;
    if (kbin.empty() || !kbin_parse(kbin.data(), kbin.size(), root) || root.children.empty()) return false;
    key.clear();
    put_str(key, url);
    for (auto &c : root.children) canonical(c, key);
    return true;
}

bool xrpc_cacheable_url(const char *url) {
    if (!url) return false;
    const char *f = std::strstr(url, "f=");
    while (f && f != url && f[-1] != '?' && f[-1] != '&') f = std::strstr(f + 2, "f=");
    if (!f) return false;
    std::string call(f + 2, std::strcspn(f + 2, "&#"));
    const std::string want = "music.crate";
    return call.size() > want.size() && call.compare(call.size() - want.size(), want.size(), want) == 0;
}

std::string xrpc_reply_save(const std::string &key, const XrpcReply &r) {
    std::string s = "SFX2";
    put_str(s, key);
    put_u32(s, static_cast<uint32_t>(r.request_ret));
    put_u32(s, static_cast<uint32_t>(r.status));
    put_u32(s, static_cast<uint32_t>(r.headers.size()));
    for (auto &h : r.headers) {
        put_str(s, h.name);
        put_u32(s, static_cast<uint32_t>(h.ret));
        put_str(s, h.value);
    }
    put_u32(s, static_cast<uint32_t>(r.body_ret));
    put_str(s, std::string(r.body.begin(), r.body.end()));
    put_u64(s, r.saved_at);
    put_u32(s, r.took_ms);
    put_u64(s, fnv(s.data(), s.size()));
    return s;
}

bool xrpc_reply_load(const std::string &bytes, const std::string &key, XrpcReply &r) {
    if (bytes.size() < 12 || bytes.compare(0, 4, "SFX2") != 0) return false;
    uint64_t sum;
    std::memcpy(&sum, bytes.data() + bytes.size() - 8, 8);
    if (sum != fnv(bytes.data(), bytes.size() - 8)) return false;
    std::string body = bytes.substr(0, bytes.size() - 8);
    Reader in{body, 4};
    if (in.str() != key || !in.ok) return false;
    XrpcReply out;
    out.request_ret = static_cast<int>(in.u32());
    out.status = static_cast<int>(in.u32());
    uint32_t n = in.u32();
    for (uint32_t i = 0; i < n && in.ok; i++) {
        XrpcHeader h;
        h.name = in.str();
        h.ret = static_cast<int>(in.u32());
        h.value = in.str();
        out.headers.push_back(std::move(h));
    }
    out.body_ret = static_cast<int>(in.u32());
    std::string b = in.str();
    out.body.assign(b.begin(), b.end());
    out.saved_at = in.u64();
    out.took_ms = in.u32();
    if (!in.ok || in.pos != body.size()) return false;
    r = std::move(out);
    return true;
}

XrpcCache::XrpcCache(const HttpacApi &real, std::wstring dir, bool async_writes) : real_(real), dir_(std::move(dir)), async_(async_writes) {}

std::wstring XrpcCache::path_of(const std::string &key) const {
    wchar_t name[32];
    swprintf(name, 32, L"%016llx.bin", static_cast<unsigned long long>(fnv(key.data(), key.size())));
    return dir_ + name;
}

uint64_t XrpcCache::now() const { return GetTickCount64(); }

int XrpcCache::boot_finished() {
    std::vector<Pending> jobs;
    {
        std::lock_guard<std::mutex> g(lock_);
        booting_ = false;
        jobs.swap(pending_);
    }
    int n = static_cast<int>(jobs.size());
    return start_refresh(std::move(jobs)) ? n : 0;
}

bool XrpcCache::start_refresh(std::vector<Pending> jobs) {
    if (jobs.empty()) return false;
    if (!async_) {
        refresh(std::move(jobs));
        return true;
    }
    struct Work {
        XrpcCache *self;
        std::vector<Pending> jobs;
    };
    auto *work = new Work{this, std::move(jobs)};
    auto run = [](void *arg) -> int {
        std::unique_ptr<Work> w(static_cast<Work *>(arg));
        w->self->refresh(std::move(w->jobs));
        return 0;
    };
    if (spawn && spawn(run, work) > 0) return true;
    for (auto &job : work->jobs) real_.destroy(job.h);
    delete work;
    return false;
}

void XrpcCache::refresh(std::vector<Pending> jobs) {
    int saved = 0;
    for (auto &job : jobs) {
        Session &s = job.s;
        std::vector<const char *> lines;
        for (auto &l : s.header_lines) lines.push_back(l.c_str());
        lines.push_back(nullptr);
        auto caps = s.header_caps;
        if (caps.empty())
            for (auto &hd : s.reply.headers) caps.push_back({hd.name, 0x40});
        uintptr_t body_cap = s.body_cap;
        XrpcReply fresh;
        uint64_t started = now();
        fresh.request_ret = real_.request(job.h, s.method, s.url.c_str(), lines.data(), s.body.data(), s.body.size());
        if (fresh.request_ret >= 0) {
            fresh.status = real_.ctrl(job.h, 2, 0, 0);
            for (auto &c : caps) {
                std::vector<char> hbuf(static_cast<size_t>(c.second) + 1);
                int r = real_.get(job.h, 1, hbuf.data(), c.second, c.first.c_str());
                size_t keep = r < 0 ? 0 : static_cast<size_t>(r) + 1;
                if (keep > c.second) keep = static_cast<size_t>(c.second);
                fresh.headers.push_back({c.first, r, std::string(hbuf.data(), keep)});
            }
            std::vector<uint8_t> bbuf(static_cast<size_t>(body_cap) + 1);
            int r = real_.get(job.h, 2, bbuf.data(), body_cap + 1, nullptr);
            bool fits = r >= 0 && static_cast<uintptr_t>(r) <= body_cap;
            fresh.body_ret = fits ? r : -1;
            if (fits) fresh.body.assign(bbuf.begin(), bbuf.begin() + r);
            fresh.took_ms = static_cast<uint32_t>(now() - started);
        }
        real_.destroy(job.h);
        Session done;
        done.key = std::move(s.key);
        done.reply = std::move(fresh);
        if (finish(done, false)) {
            refreshed_++;
            saved++;
        }
    }
    if (on_refreshed) on_refreshed(saved, static_cast<int>(jobs.size()));
}

int XrpcCache::request(void *h, uintptr_t method, const char *url, const char *const *headers, const void *body, uintptr_t len) {
    {
        std::lock_guard<std::mutex> g(lock_);
        auto it = sessions_.find(h);
        if (it != sessions_.end()) {
            finish(it->second);
            sessions_.erase(it);
        }
    }
    auto pass = [&] { return real_.request(h, method, url, headers, body, len); };
    if (method != 2 || !body || !xrpc_cacheable_url(url)) return pass();
    std::vector<uint8_t> plain;
    std::string key, server;
    if (!real_.origin(h, server) || server.empty() ||
        !eamuse_decode(httpac_header(headers, "X-Eamuse-Info"), httpac_header(headers, "X-Compress"), static_cast<const uint8_t *>(body),
                       static_cast<size_t>(static_cast<uint32_t>(len)), plain) ||
        !xrpc_request_key(server + url, plain, key))
        return pass();
    if (booting_) {
        std::string bytes;
        XrpcReply cached;
        if (read_all(path_of(key), bytes) && xrpc_reply_load(bytes, key, cached)) {
            int ret = cached.request_ret;
            saved_ms_ += cached.took_ms;
            {
                std::lock_guard<std::mutex> g(lock_);
                Session &s = sessions_[h];
                s.replay = true;
                s.key = std::move(key);
                s.reply = std::move(cached);
                s.method = method;
                s.url = url;
                for (const char *const *p = headers; p && *p; ++p) s.header_lines.emplace_back(*p);
                s.body.assign(static_cast<const uint8_t *>(body), static_cast<const uint8_t *>(body) + static_cast<uint32_t>(len));
            }
            replayed_++;
            return ret;
        }
        missed_++;
        if (on_miss) on_miss();
    }
    Session s;
    s.key = std::move(key);
    s.started_ms = now();
    int r = pass();
    s.reply.request_ret = r;
    if (r >= 0) {
        std::lock_guard<std::mutex> g(lock_);
        sessions_[h] = std::move(s);
    }
    return r;
}

int XrpcCache::ctrl(void *h, uintptr_t cmd, uintptr_t a, uintptr_t b) {
    Session *s = nullptr;
    {
        std::lock_guard<std::mutex> g(lock_);
        auto it = sessions_.find(h);
        if (it != sessions_.end()) s = &it->second;
    }
    if (s && s->replay && cmd == 2) return s->reply.status;
    int r = real_.ctrl(h, cmd, a, b);
    if (s && !s->replay && cmd == 2) s->reply.status = r;
    return r;
}

int XrpcCache::get(void *h, uintptr_t kind, void *buf, uintptr_t size, const char *name) {
    Session *s = nullptr;
    {
        std::lock_guard<std::mutex> g(lock_);
        auto it = sessions_.find(h);
        if (it != sessions_.end()) s = &it->second;
    }
    if (!s || (kind != 1 && kind != 2) || (kind == 1 && !name)) return real_.get(h, kind, buf, size, name);
    if (s->replay) {
        if (kind == 1) s->header_caps.push_back({name, size});
        if (kind == 2) s->body_cap = size;
        if (kind == 1) {
            for (auto &hd : s->reply.headers) {
                if (hd.name != name) continue;
                std::memcpy(buf, hd.value.data(), hd.value.size() < size ? hd.value.size() : static_cast<size_t>(size));
                return hd.ret;
            }
            return -1;
        }
        if (s->reply.body.size() > size) return -1;
        std::memcpy(buf, s->reply.body.data(), s->reply.body.size());
        return s->reply.body_ret;
    }
    int r = real_.get(h, kind, buf, size, name);
    if (kind == 1) {
        size_t keep = r < 0 ? 0 : static_cast<size_t>(r) + 1;
        if (keep > size) keep = static_cast<size_t>(size);
        s->reply.headers.push_back({name, r, std::string(static_cast<const char *>(buf), keep)});
    } else {
        bool fits = r >= 0 && static_cast<uintptr_t>(r) <= size;
        s->reply.body_ret = fits ? r : -1;
        if (fits) s->reply.body.assign(static_cast<const uint8_t *>(buf), static_cast<const uint8_t *>(buf) + r);
        s->reply.took_ms = static_cast<uint32_t>(now() - s->started_ms);
    }
    return r;
}

void XrpcCache::destroy(void *h) {
    std::vector<Pending> jobs;
    bool kept = false;
    {
        std::lock_guard<std::mutex> g(lock_);
        auto it = sessions_.find(h);
        if (it != sessions_.end()) {
            if (it->second.replay && it->second.body_cap) {
                kept = true;
                (booting_ ? pending_ : jobs).push_back({h, std::move(it->second)});
            } else {
                finish(it->second);
            }
            sessions_.erase(it);
        }
    }
    if (!kept) real_.destroy(h);
    start_refresh(std::move(jobs));
}

bool XrpcCache::finish(Session &s, bool async) {
    if (s.replay || s.reply.status != 200 || s.reply.body_ret <= 0 || s.reply.body.empty()) return false;
    if (reply_says_failure(s.reply)) return false;
    s.reply.saved_at = unix_now();
    std::string bytes = xrpc_reply_save(s.key, s.reply);
    std::wstring path = path_of(s.key);
    std::wstring dir = dir_;
    recorded_++;
    auto write = [dir, path, bytes] {
        CreateDirectoryW(dir.c_str(), nullptr);
        return write_atomic(path, bytes);
    };
    if (async && async_) {
        std::thread(write).detach();
        return true;
    }
    return write();
}
