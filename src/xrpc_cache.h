#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct HttpacApi {
    int (*request)(void *h, uintptr_t method, const char *url, const char *const *headers, const void *body, uintptr_t len);
    int (*get)(void *h, uintptr_t kind, void *buf, uintptr_t size, const char *name);
    int (*ctrl)(void *h, uintptr_t cmd, uintptr_t a, uintptr_t b);
    void (*destroy)(void *h);
    bool (*origin)(void *h, std::string &out);
};

struct XrpcHeader {
    std::string name;
    int ret;
    std::string value;
};

struct XrpcReply {
    int request_ret = 0;
    int status = 0;
    std::vector<XrpcHeader> headers;
    int body_ret = -1;
    std::vector<uint8_t> body;
    uint64_t saved_at = 0;
    uint32_t took_ms = 0;
};

std::string httpac_header(const char *const *headers, const char *name);
bool eamuse_decode(const std::string &info, const std::string &compress, const uint8_t *body, size_t len, std::vector<uint8_t> &plain);
bool xrpc_request_key(const std::string &url, const std::vector<uint8_t> &kbin, std::string &key);
bool xrpc_cacheable_url(const char *url);
std::string xrpc_reply_save(const std::string &key, const XrpcReply &reply);
bool xrpc_reply_load(const std::string &bytes, const std::string &key, XrpcReply &reply);

class XrpcCache {
public:
    XrpcCache(const HttpacApi &real, std::wstring dir, bool async_writes);
    int request(void *h, uintptr_t method, const char *url, const char *const *headers, const void *body, uintptr_t len);
    int get(void *h, uintptr_t kind, void *buf, uintptr_t size, const char *name);
    int ctrl(void *h, uintptr_t cmd, uintptr_t a, uintptr_t b);
    void destroy(void *h);
    int boot_finished();
    bool booting() const { return booting_; }
    int replayed() const { return replayed_; }
    int recorded() const { return recorded_; }
    int refreshed() const { return refreshed_; }
    int missed() const { return missed_; }
    uint32_t saved_ms() const { return saved_ms_; }
    void (*on_miss)() = nullptr;
    void (*on_refreshed)(int saved, int tried) = nullptr;
    int (*spawn)(int (*fn)(void *), void *arg) = nullptr;

private:
    struct Session {
        bool replay = false;
        std::string key;
        XrpcReply reply;
        uint64_t started_ms = 0;
        uintptr_t method = 0;
        std::string url;
        std::vector<std::string> header_lines;
        std::vector<uint8_t> body;
        uintptr_t body_cap = 0;
        std::vector<std::pair<std::string, uintptr_t>> header_caps;
    };
    struct Pending {
        void *h;
        Session s;
    };
    bool finish(Session &s, bool async = true);
    void refresh(std::vector<Pending> jobs);
    bool start_refresh(std::vector<Pending> jobs);
    std::wstring path_of(const std::string &key) const;
    uint64_t now() const;

    HttpacApi real_;
    std::wstring dir_;
    bool async_;
    std::mutex lock_;
    std::unordered_map<void *, Session> sessions_;
    std::vector<Pending> pending_;
    std::atomic<bool> booting_{true};
    std::atomic<int> replayed_{0}, recorded_{0}, missed_{0}, refreshed_{0};
    std::atomic<uint32_t> saved_ms_{0};
};
