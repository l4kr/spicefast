#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "cache_prune.h"
#include "fixes.h"
#include "mfcache.h"
#include "spicesdk.h"

using CreateReaderFn = HRESULT(WINAPI *)(IMFByteStream *, IMFAttributes *, IMFSourceReader **);

static CreateReaderFn create_orig;
static std::wstring dir;
static bool verify = false;
static std::atomic<long> hits{0}, recorded{0}, verified{0}, differed{0}, proxied{0}, rejected_unusual{0}, rejected_open{0}, passthrough{0};

struct Context {
    uint64_t hash;
    uint32_t size;
    bool active;
};
static thread_local Context context{};

enum : uint8_t { GET_TYPE = 1, SET_TYPE = 2, READ = 3 };
static const uint32_t file_magic = 0x31434D46;

static std::atomic<bool> recording{true};
static std::mutex used_lock;
static std::set<std::wstring> used;

struct PendingWrite {
    uint64_t hash;
    uint32_t size;
    std::wstring path;
    std::vector<uint8_t> data;
};

static std::mutex writer_lock;
static std::condition_variable writer_cv;
static std::deque<PendingWrite> writer_queue;
static size_t writer_bytes = 0;
static bool writer_started = false;
static bool writer_busy = false;
static bool writer_armed = false;
static std::atomic<bool> deferring{false};

static std::wstring name_for(uint64_t hash, uint32_t size) {
    wchar_t name[64];
    swprintf(name, 64, L"%016llx-%08x.mfc", static_cast<unsigned long long>(hash), size);
    return name;
}

static std::wstring file_for(uint64_t hash, uint32_t size) { return dir + name_for(hash, size); }

static void mark_used(uint64_t hash, uint32_t size) {
    if (!recording) return;
    std::lock_guard<std::mutex> g(used_lock);
    used.insert(name_for(hash, size));
}

struct Writer {
    std::vector<uint8_t> data;
    template <typename T> void put(const T &v) {
        auto p = reinterpret_cast<const uint8_t *>(&v);
        data.insert(data.end(), p, p + sizeof(T));
    }
    void bytes(const void *p, uint32_t n) {
        put(n);
        data.insert(data.end(), static_cast<const uint8_t *>(p), static_cast<const uint8_t *>(p) + n);
    }
};

struct Reader {
    const uint8_t *p, *end;
    bool ok = true;
    template <typename T> T get() {
        T v{};
        if (size_t(end - p) < sizeof(T)) {
            ok = false;
            return v;
        }
        std::memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        return v;
    }
    const uint8_t *bytes(uint32_t &n) {
        n = get<uint32_t>();
        if (!ok || size_t(end - p) < n) {
            ok = false;
            return nullptr;
        }
        auto r = p;
        p += n;
        return r;
    }
};

static bool type_blob(IMFAttributes *type, std::vector<uint8_t> &out) {
    out.clear();
    if (!type) return true;
    UINT32 n = 0;
    if (FAILED(MFGetAttributesAsBlobSize(type, &n))) return false;
    out.resize(n);
    return SUCCEEDED(MFGetAttributesAsBlob(type, out.data(), n));
}

static bool write_file(const std::wstring &path, const std::vector<uint8_t> &data) {
    auto tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &put, nullptr) && put == data.size();
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

static bool read_file(const std::wstring &path, std::vector<uint8_t> &data) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 8 && size.QuadPart < (1ll << 31);
    if (ok) {
        data.resize(size_t(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(f, data.data(), DWORD(size.QuadPart), &got, nullptr) && got == size.QuadPart;
    }
    CloseHandle(f);
    return ok;
}

static void writer_loop() {
    for (;;) {
        PendingWrite item;
        {
            std::unique_lock<std::mutex> g(writer_lock);
            writer_cv.wait(g, [] { return writer_armed && !writer_queue.empty(); });
            item = std::move(writer_queue.front());
            writer_queue.pop_front();
            writer_busy = true;
        }
        size_t sz = item.data.size();
        if (write_file(item.path, item.data)) recorded++;
        {
            std::lock_guard<std::mutex> g(writer_lock);
            writer_bytes -= sz;
            writer_busy = false;
        }
        writer_cv.notify_all();
    }
}

static bool find_pending(uint64_t hash, uint32_t size, std::vector<uint8_t> &out) {
    std::lock_guard<std::mutex> g(writer_lock);
    for (const auto &item : writer_queue) {
        if (item.hash == hash && item.size == size) {
            out = item.data;
            return true;
        }
    }
    return false;
}

static void enqueue_write(uint64_t hash, uint32_t size, const std::wstring &path, std::vector<uint8_t> &&data) {
    size_t sz = data.size();
    if (deferring.load()) {
        std::lock_guard<std::mutex> g(writer_lock);
        if (writer_bytes + sz <= (512u << 20)) {
            if (!writer_started) {
                writer_started = true;
                std::thread(writer_loop).detach();
            }
            writer_bytes += sz;
            writer_queue.push_back({hash, size, path, std::move(data)});
            if (writer_armed) writer_cv.notify_one();
            return;
        }
    }
    if (write_file(path, data)) recorded++;
}

class Recorder : public IMFSourceReader {
public:
    Recorder(IMFSourceReader *real, uint64_t hash, uint32_t size) : real(real), hash(hash), size(size) {
        log.data.reserve(std::min<size_t>(size_t(size) * 8 + 65536, 4u << 20));
        log.put(file_magic);
        log.put(hash);
        log.put(size);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReader)) {
            *out = static_cast<IMFSourceReader *>(this);
            AddRef();
            return S_OK;
        }
        mark(129);
        return real->QueryInterface(iid, out);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n) {
            finish();
            real->Release();
            delete this;
        }
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetStreamSelection(DWORD s, BOOL *sel) override {
        mark(143);
        return real->GetStreamSelection(s, sel);
    }
    HRESULT STDMETHODCALLTYPE SetStreamSelection(DWORD s, BOOL sel) override {
        mark(147);
        return real->SetStreamSelection(s, sel);
    }
    HRESULT STDMETHODCALLTYPE GetNativeMediaType(DWORD s, DWORD i, IMFMediaType **t) override {
        mark(151);
        return real->GetNativeMediaType(s, i, t);
    }
    HRESULT STDMETHODCALLTYPE GetCurrentMediaType(DWORD s, IMFMediaType **t) override {
        HRESULT hr = real->GetCurrentMediaType(s, t);
        std::vector<uint8_t> blob;
        if (!type_blob(SUCCEEDED(hr) && t ? *t : nullptr, blob)) mark(157);
        log.put(GET_TYPE);
        log.put(uint32_t(s));
        log.put(int32_t(hr));
        log.bytes(blob.data(), uint32_t(blob.size()));
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentMediaType(DWORD s, DWORD *reserved, IMFMediaType *t) override {
        std::vector<uint8_t> blob;
        if (reserved || !type_blob(t, blob)) mark(166);
        HRESULT hr = real->SetCurrentMediaType(s, reserved, t);
        log.put(SET_TYPE);
        log.put(uint32_t(s));
        log.put(int32_t(hr));
        log.bytes(blob.data(), uint32_t(blob.size()));
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentPosition(REFGUID g, REFPROPVARIANT v) override {
        mark(175);
        return real->SetCurrentPosition(g, v);
    }
    HRESULT STDMETHODCALLTYPE ReadSample(DWORD s, DWORD flags, DWORD *actual, DWORD *stream_flags, LONGLONG *ts, IMFSample **sample) override {
        uint8_t present = uint8_t((actual ? 1 : 0) | (stream_flags ? 2 : 0) | (ts ? 4 : 0) | (sample ? 8 : 0));
        HRESULT hr = real->ReadSample(s, flags, actual, stream_flags, ts, sample);
        log.put(READ);
        log.put(uint32_t(s));
        log.put(uint32_t(flags));
        log.put(present);
        log.put(int32_t(hr));
        log.put(uint32_t(actual ? *actual : 0));
        log.put(uint32_t(stream_flags ? *stream_flags : 0));
        log.put(int64_t(ts ? *ts : 0));
        IMFSample *smp = SUCCEEDED(hr) && sample ? *sample : nullptr;
        log.put(uint8_t(smp != nullptr));
        if (smp) {
            LONGLONG time = 0, duration = 0;
            DWORD sflags = 0, count = 0;
            log.put(int32_t(smp->GetSampleTime(&time)));
            log.put(int64_t(time));
            log.put(int32_t(smp->GetSampleDuration(&duration)));
            log.put(int64_t(duration));
            log.put(int32_t(smp->GetSampleFlags(&sflags)));
            log.put(uint32_t(sflags));
            std::vector<uint8_t> attrs;
            if (!type_blob(smp, attrs)) mark(200);
            log.bytes(attrs.data(), uint32_t(attrs.size()));
            if (FAILED(smp->GetBufferCount(&count))) mark(202);
            log.put(uint32_t(count));
            for (DWORD i = 0; i < count; i++) {
                IMFMediaBuffer *buf = nullptr;
                BYTE *data = nullptr;
                DWORD max = 0, cur = 0;
                if (FAILED(smp->GetBufferByIndex(i, &buf)) || FAILED(buf->Lock(&data, &max, &cur))) {
                    mark(209);
                    if (buf) buf->Release();
                    log.put(uint32_t(0));
                    log.bytes(nullptr, 0);
                    continue;
                }
                log.put(uint32_t(max));
                log.bytes(data, cur);
                buf->Unlock();
                buf->Release();
            }
        }
        if (stream_flags && (*stream_flags & MF_SOURCE_READERF_ENDOFSTREAM)) ended = true;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Flush(DWORD s) override {
        mark(225);
        return real->Flush(s);
    }
    HRESULT STDMETHODCALLTYPE GetServiceForStream(DWORD s, REFGUID g, REFIID i, LPVOID *o) override {
        mark(229);
        return real->GetServiceForStream(s, g, i, o);
    }
    HRESULT STDMETHODCALLTYPE GetPresentationAttribute(DWORD s, REFGUID g, PROPVARIANT *v) override {
        mark(233);
        return real->GetPresentationAttribute(s, g, v);
    }

private:
    void finish() {
        if (unusual) rejected_unusual++;
        else if (!ended) rejected_open++;
        if (unusual || !ended) return;
        auto path = file_for(hash, size);
        if (verify) {
            std::vector<uint8_t> old;
            if (read_file(path, old)) {
                bool same = old == log.data;
                (same ? verified : differed)++;
                if (!same) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "sound cache verify: %016llx differs", static_cast<unsigned long long>(hash));
                return;
            }
        }
        enqueue_write(hash, size, path, std::move(log.data));
    }

    IMFSourceReader *real;
    uint64_t hash;
    uint32_t size;
    std::atomic<ULONG> refs{1};
    Writer log;
    bool unusual = false;
    bool ended = false;
    void mark(int line) {
        if (!unusual) {
            static std::atomic<int> shown{0};
            if (shown++ < 4) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "sound cache: unusual reader use at line %d", line);
        }
        unusual = true;
    }
};

class Replay : public IMFSourceReader {
public:
    explicit Replay(std::vector<uint8_t> &&data) : data(std::move(data)) {
        in.p = this->data.data() + 16;
        in.end = this->data.data() + this->data.size();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReader)) {
            *out = static_cast<IMFSourceReader *>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = --refs;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE GetStreamSelection(DWORD, BOOL *) override { return broken(); }
    HRESULT STDMETHODCALLTYPE SetStreamSelection(DWORD, BOOL) override { return broken(); }
    HRESULT STDMETHODCALLTYPE GetNativeMediaType(DWORD, DWORD, IMFMediaType **) override { return broken(); }
    HRESULT STDMETHODCALLTYPE GetCurrentMediaType(DWORD s, IMFMediaType **t) override {
        if (!t || !expect(GET_TYPE, s)) return broken();
        HRESULT hr = in.get<int32_t>();
        uint32_t n;
        auto blob = in.bytes(n);
        if (!in.ok) return broken();
        *t = nullptr;
        if (FAILED(hr)) return hr;
        IMFMediaType *type = nullptr;
        if (FAILED(MFCreateMediaType(&type)) || FAILED(MFInitAttributesFromBlob(type, blob, n))) {
            if (type) type->Release();
            return broken();
        }
        *t = type;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentMediaType(DWORD s, DWORD *reserved, IMFMediaType *t) override {
        if (reserved || !expect(SET_TYPE, s)) return broken();
        HRESULT hr = in.get<int32_t>();
        uint32_t n;
        auto blob = in.bytes(n);
        std::vector<uint8_t> mine;
        if (!in.ok || !type_blob(t, mine) || mine.size() != n || (n && std::memcmp(mine.data(), blob, n) != 0)) return broken();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentPosition(REFGUID, REFPROPVARIANT) override { return broken(); }
    HRESULT STDMETHODCALLTYPE ReadSample(DWORD s, DWORD flags, DWORD *actual, DWORD *stream_flags, LONGLONG *ts, IMFSample **sample) override {
        uint8_t present = uint8_t((actual ? 1 : 0) | (stream_flags ? 2 : 0) | (ts ? 4 : 0) | (sample ? 8 : 0));
        if (!expect(READ, s) || in.get<uint32_t>() != flags || in.get<uint8_t>() != present) return broken();
        HRESULT hr = in.get<int32_t>();
        uint32_t a = in.get<uint32_t>(), f = in.get<uint32_t>();
        int64_t t = in.get<int64_t>();
        bool has = in.get<uint8_t>() != 0;
        if (!in.ok) return broken();
        if (actual) *actual = a;
        if (stream_flags) *stream_flags = f;
        if (ts) *ts = t;
        if (sample) *sample = nullptr;
        if (has && !sample) return broken();
        if (!has) return hr;
        HRESULT time_hr = in.get<int32_t>();
        int64_t time = in.get<int64_t>();
        HRESULT dur_hr = in.get<int32_t>();
        int64_t duration = in.get<int64_t>();
        HRESULT flags_hr = in.get<int32_t>();
        uint32_t sflags = in.get<uint32_t>();
        uint32_t attr_n;
        auto attrs = in.bytes(attr_n);
        uint32_t count = in.get<uint32_t>();
        IMFSample *smp = nullptr;
        if (!in.ok || FAILED(MFCreateSample(&smp))) return broken();
        if (attr_n && FAILED(MFInitAttributesFromBlob(smp, attrs, attr_n))) {
            smp->Release();
            return broken();
        }
        if (SUCCEEDED(time_hr)) smp->SetSampleTime(time);
        if (SUCCEEDED(dur_hr)) smp->SetSampleDuration(duration);
        if (SUCCEEDED(flags_hr) && sflags) smp->SetSampleFlags(sflags);
        for (uint32_t i = 0; i < count; i++) {
            uint32_t max = in.get<uint32_t>(), n;
            auto bytes = in.bytes(n);
            IMFMediaBuffer *buf = nullptr;
            BYTE *dst = nullptr;
            if (!in.ok || FAILED(MFCreateMemoryBuffer(std::max(max, n), &buf)) || FAILED(buf->Lock(&dst, nullptr, nullptr))) {
                if (buf) buf->Release();
                smp->Release();
                return broken();
            }
            if (n) std::memcpy(dst, bytes, n);
            buf->Unlock();
            buf->SetCurrentLength(n);
            smp->AddBuffer(buf);
            buf->Release();
        }
        *sample = smp;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Flush(DWORD) override { return broken(); }
    HRESULT STDMETHODCALLTYPE GetServiceForStream(DWORD, REFGUID, REFIID, LPVOID *) override { return broken(); }
    HRESULT STDMETHODCALLTYPE GetPresentationAttribute(DWORD, REFGUID, PROPVARIANT *) override { return broken(); }

private:
    bool expect(uint8_t kind, DWORD s) {
        if (failed) return false;
        uint8_t k = in.get<uint8_t>();
        uint32_t stream = in.get<uint32_t>();
        return in.ok && k == kind && stream == s;
    }
    HRESULT broken() {
        if (!failed) fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "sound cache replay did not match the game's calls");
        failed = true;
        return MF_E_INVALIDREQUEST;
    }

    std::vector<uint8_t> data;
    Reader in{};
    std::atomic<ULONG> refs{1};
    bool failed = false;
};

static HRESULT WINAPI create_hook(IMFByteStream *stream, IMFAttributes *attrs, IMFSourceReader **out) {
    if (!context.active || !out) {
        passthrough++;
        return create_orig(stream, attrs, out);
    }
    Context c = context;
    if (!verify) {
        std::vector<uint8_t> data;
        if ((find_pending(c.hash, c.size, data) || read_file(file_for(c.hash, c.size), data)) && data.size() >= 16) {
            uint32_t m;
            uint64_t h;
            uint32_t s;
            std::memcpy(&m, data.data(), 4);
            std::memcpy(&h, data.data() + 4, 8);
            std::memcpy(&s, data.data() + 12, 4);
            if (m == file_magic && h == c.hash && s == c.size) {
                hits++;
                mark_used(c.hash, c.size);
                *out = new Replay(std::move(data));
                return S_OK;
            }
        }
    }
    if (!recording) {
        passthrough++;
        return create_orig(stream, attrs, out);
    }
    IMFSourceReader *real = nullptr;
    HRESULT hr = create_orig(stream, attrs, &real);
    if (FAILED(hr) || !real) {
        *out = real;
        return hr;
    }
    proxied++;
    mark_used(c.hash, c.size);
    splash_caching("sounds");
    *out = new Recorder(real, c.hash, c.size);
    return hr;
}

void mfcache_enter(uint64_t hash, uint32_t size) { context = {hash, size, create_orig != nullptr}; }
void mfcache_leave() { context.active = false; }

void mfcache_defer_writes() { deferring.store(true); }

void mfcache_boot_finished() {
    if (!recording.exchange(false) || dir.empty()) return;
    {
        std::lock_guard<std::mutex> g(writer_lock);
        writer_armed = true;
    }
    writer_cv.notify_all();
    std::set<std::wstring> keep;
    {
        std::lock_guard<std::mutex> g(used_lock);
        keep.swap(used);
    }
    if (keep.empty()) return;
    std::thread([keep = std::move(keep)] {
        {
            std::unique_lock<std::mutex> g(writer_lock);
            writer_cv.wait(g, [] { return writer_queue.empty() && !writer_busy; });
        }
        size_t removed = prune_dir(dir, L".mfc", keep);
        if (removed) fb_log(SPICE_SDK_LOG_LEVEL_INFO, "sound cache: removed %zu sounds this boot did not use", removed);
    }).detach();
}

void mfcache_report() {
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "sound cache: %ld replayed, %ld recorded, %ld verified, %ld differed; %ld proxied, %ld unusual, %ld unfinished, %ld passthrough",
           hits.load(), recorded.load(), verified.load(), differed.load(), proxied.load(), rejected_unusual.load(), rejected_open.load(), passthrough.load());
}

static bool apply(const Module &game) {
    void **slot = find_iat_slot(game, "MFReadWrite.dll", "MFCreateSourceReaderFromByteStream");
    if (!slot) return hook("sound cache", nullptr, nullptr, nullptr);
    std::wstring base = cache_dir();
    dir = base + L"pcm\\";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    verify = GetFileAttributesW((base + L"verify-pcm").c_str()) != INVALID_FILE_ATTRIBUTES;
    return patch_iat(slot, reinterpret_cast<void *>(create_hook), reinterpret_cast<void **>(&create_orig));
}

Fix fix_mfcache() { return {"replay decoded sounds from the cache of the last boot", apply}; }
