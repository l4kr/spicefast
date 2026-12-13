#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "fixes.h"
#include "spicesdk.h"

using LoadFn = void *(__cdecl *)(const char *path, uint32_t flags, void *buf, uint32_t size);
using ReaderFn = int(__cdecl *)(uint32_t ctx, void *dst, size_t count);
using CreateFn = void *(__cdecl *)(int flags, void *buf, uint32_t size);
using InsertFn = int(__cdecl *)(void *prop, void *node, ReaderFn reader, uint32_t ctx);
using MemsizeFn = int(__cdecl *)(ReaderFn reader, uint32_t ctx, DWORD *, DWORD *);
using SetFlagFn = uint32_t(__cdecl *)(void *prop, uint32_t set, uint32_t clear);
using QuerySizeFn = int(__cdecl *)(void *prop);
using MemWriteFn = int32_t(__cdecl *)(void *prop, uint8_t *data, uint32_t size);
using DestroyFn = int(__cdecl *)(void *prop);
using LstatFn = int(__cdecl *)(const char *path, void *stat);
using OpenFn = int(__cdecl *)(const char *path, uint16_t mode, int flags);
using ReadFn = size_t(__cdecl *)(int file, uint8_t *data, uint32_t size);
using CloseFn = void(__cdecl *)(int file);
using MemsizeLongFn = int(__cdecl *)(void *reader, int file, DWORD *a, DWORD *b, DWORD *c);
using PropReaderFn = int(__cdecl *)(int file, void *dst, size_t count);

struct AvsStat {
    uint64_t atime, mtime, ctime;
    uint32_t unk, filesize;
    uint8_t padding[64];
};

static LoadFn load_orig;
static CreateFn create;
static InsertFn insert;
static SetFlagFn set_flag;
static QuerySizeFn query_size;
static MemWriteFn mem_write;
static DestroyFn destroy;
static LstatFn lstat;
static OpenFn fs_open, open_orig;
static ReadFn fs_read;
static CloseFn fs_close, close_orig;
static MemsizeLongFn memsize_orig;
static std::map<int, std::string> handle_paths;
static std::map<std::string, std::pair<uint64_t, uint32_t>> content_keys;
static bool verify_all = false;
static DWORD tls = TLS_OUT_OF_INDEXES;
static std::wstring dir;
static std::mutex lock;
static std::set<std::string> converting;

struct Reader {
    const uint8_t *data;
    size_t pos, len;
};

static int __cdecl read_mem(uint32_t ctx, void *dst, size_t count) {
    auto r = static_cast<Reader *>(TlsGetValue(ctx));
    size_t n = std::min(count, r->len - r->pos);
    std::memcpy(dst, r->data + r->pos, n);
    r->pos += n;
    return static_cast<int>(n);
}

static const uint32_t magic = 0x324B4246;

struct Header {
    uint32_t magic;
    uint32_t filesize;
    uint64_t mtime;
    uint32_t length;
    uint32_t fits;
    uint32_t fails;
    uint32_t reserved;
};

static std::map<std::string, uint32_t> failed_at;

static std::wstring cache_file(const std::string &path) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : path) h = (h ^ c) * 1099511628211ull;
    wchar_t name[32];
    swprintf(name, 32, L"%016llx.kbin", static_cast<unsigned long long>(h));
    return dir + name;
}

struct StreamHash {
    uint64_t hash = 0xCBF29CE484222325ull;
    uint32_t size = 0;
    uint8_t tail[8]{};
    size_t tail_len = 0;

    void update(const uint8_t *p, size_t n) {
        size += uint32_t(n);
        if (tail_len > 0) {
            size_t take = std::min(8 - tail_len, n);
            std::memcpy(tail + tail_len, p, take);
            tail_len += take;
            p += take;
            n -= take;
            if (tail_len == 8) {
                uint64_t w;
                std::memcpy(&w, tail, 8);
                hash = (hash ^ w) * 0x100000001B3ull;
                hash ^= hash >> 29;
                tail_len = 0;
            }
        }
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint64_t w;
            std::memcpy(&w, p + i, 8);
            hash = (hash ^ w) * 0x100000001B3ull;
            hash ^= hash >> 29;
        }
        if (i < n) {
            tail_len = n - i;
            std::memcpy(tail, p + i, tail_len);
        }
    }

    uint64_t finish() {
        uint64_t h = hash;
        for (size_t i = 0; i < tail_len; i++) h = (h ^ tail[i]) * 0x100000001B3ull;
        return h;
    }
};

struct HashReaderState {
    PropReaderFn real = nullptr;
    StreamHash sh;
};

static thread_local HashReaderState hash_state;

static int __cdecl hashing_reader(int file, void *dst, size_t count) {
    int n = hash_state.real(file, dst, count);
    if (n > 0 && dst) hash_state.sh.update(static_cast<const uint8_t *>(dst), size_t(n));
    return n;
}

static void hash_fd(int file, uint64_t &hash, uint32_t &size) {
    StreamHash sh;
    std::vector<uint8_t> chunk(1 << 20);
    for (size_t n; (n = fs_read(file, chunk.data(), uint32_t(chunk.size()))) > 0 && n <= chunk.size();) {
        sh.update(chunk.data(), n);
    }
    hash = sh.finish();
    size = sh.size;
}

static bool content_key(const std::string &path, uint64_t &hash, uint32_t &size) {
    {
        std::lock_guard<std::mutex> g(lock);
        auto it = content_keys.find(path);
        if (it != content_keys.end()) {
            hash = it->second.first;
            size = it->second.second;
            return size != 0;
        }
    }
    int file = fs_open(path.c_str(), 1, 0x1A4);
    hash = 0xCBF29CE484222325ull;
    size = 0;
    if (file > 0) {
        hash_fd(file, hash, size);
        fs_close(file);
    }
    std::lock_guard<std::mutex> g(lock);
    content_keys[path] = {hash, size};
    return size != 0;
}

static bool cacheable(const char *path, AvsStat &st) {
    if (!path) return false;
    std::memset(&st, 0, sizeof(st));
    if (std::strncmp(path, "/data/sound/automa/", 19) == 0) return lstat(path, &st) >= 0 && st.filesize >= 64 * 1024;
    if (std::strncmp(path, "/data/others/", 13) != 0 || !fs_open) return false;
    {
        std::lock_guard<std::mutex> g(lock);
        auto it = content_keys.find(path);
        if (it != content_keys.end()) {
            if (it->second.second < (1u << 20)) return false;
            st.filesize = it->second.second;
            st.mtime = it->second.first;
            return true;
        }
    }
    if (lstat(path, &st) < 0 || st.filesize < (1u << 20)) return false;
    uint64_t hash;
    uint32_t size;
    if (!content_key(path, hash, size)) return false;
    st.filesize = size;
    st.mtime = hash;
    return true;
}

struct SizeRecord {
    uint32_t magic, filesize;
    uint64_t mtime;
    int32_t result;
    uint32_t present;
    DWORD a, b, c;
};

static std::wstring size_file(const std::string &path) {
    auto f = cache_file(path);
    return f.substr(0, f.size() - 5) + L".size";
}

static int __cdecl open_hook(const char *path, uint16_t mode, int flags) {
    int r = open_orig(path, mode, flags);
    if (r > 0 && path && std::strncmp(path, "/data/others/", 13) == 0) {
        std::lock_guard<std::mutex> g(lock);
        handle_paths[r] = path;
    }
    return r;
}

static void __cdecl close_hook(int file) {
    {
        std::lock_guard<std::mutex> g(lock);
        handle_paths.erase(file);
    }
    close_orig(file);
}

static int __cdecl memsize_hook(void *reader, int file, DWORD *a, DWORD *b, DWORD *c) {
    std::string path;
    bool have_key = false;
    uint64_t hash = 0;
    uint32_t size = 0;
    {
        std::lock_guard<std::mutex> g(lock);
        auto it = handle_paths.find(file);
        if (it != handle_paths.end()) {
            path = it->second;
            auto kit = content_keys.find(path);
            if (kit != content_keys.end()) {
                have_key = true;
                hash = kit->second.first;
                size = kit->second.second;
            }
        }
    }
    if (path.empty()) return memsize_orig(reader, file, a, b, c);
    uint32_t present = (a ? 1 : 0) | (b ? 2 : 0) | (c ? 4 : 0);
    SizeRecord rec{};
    bool have_rec = false;
    HANDLE f = CreateFileW(size_file(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD got = 0;
        have_rec = ReadFile(f, &rec, sizeof(rec), &got, nullptr) && got == sizeof(rec) && rec.magic == magic && rec.present == present;
        CloseHandle(f);
    }
    if (!verify_all && have_rec) {
        bool consumed = false;
        if (!have_key && fs_read) {
            hash_fd(file, hash, size);
            consumed = true;
            have_key = true;
            std::lock_guard<std::mutex> g(lock);
            content_keys[path] = {hash, size};
        }
        if (have_key && size >= (1u << 20) && rec.filesize == size && rec.mtime == hash) {
            if (a) *a = rec.a;
            if (b) *b = rec.b;
            if (c) *c = rec.c;
            return rec.result;
        }
        if (consumed) {
            int f2 = fs_open ? fs_open(path.c_str(), 1, 0x1A4) : -1;
            if (f2 > 0) {
                if (size >= (1u << 20)) splash_caching("game data");
                int r = memsize_orig(reader, f2, a, b, c);
                fs_close(f2);
                if (size >= (1u << 20)) {
                    SizeRecord now{magic, size, hash, r, present, a ? *a : 0, b ? *b : 0, c ? *c : 0};
                    HANDLE w = CreateFileW(size_file(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
                    if (w != INVALID_HANDLE_VALUE) {
                        DWORD put = 0;
                        WriteFile(w, &now, sizeof(now), &put, nullptr);
                        CloseHandle(w);
                    }
                }
                return r;
            }
        }
        return memsize_orig(reader, file, a, b, c);
    }
    if (!have_rec) splash_caching("game data");
    hash_state.real = reinterpret_cast<PropReaderFn>(reader);
    hash_state.sh = StreamHash{};
    int r = reader ? memsize_orig(reinterpret_cast<void *>(hashing_reader), file, a, b, c) : memsize_orig(reader, file, a, b, c);
    if (reader && hash_state.sh.size > 0) {
        hash = hash_state.sh.finish();
        size = hash_state.sh.size;
        have_key = true;
        std::lock_guard<std::mutex> g(lock);
        content_keys[path] = {hash, size};
    }
    if (!have_key || size < (1u << 20)) return r;
    SizeRecord now{};
    now.magic = magic;
    now.filesize = size;
    now.mtime = hash;
    now.result = r;
    now.present = present;
    now.a = a ? *a : 0;
    now.b = b ? *b : 0;
    now.c = c ? *c : 0;
    if (have_rec && verify_all) {
        bool same = rec.filesize == now.filesize && rec.mtime == now.mtime && rec.result == now.result &&
                    rec.present == now.present && rec.a == now.a && rec.b == now.b && rec.c == now.c;
        fb_log(SPICE_SDK_LOG_LEVEL_INFO, "verify size %s: %s (sz=%u/%u res=%d/%d)", path.c_str(), same ? "identical" : "DIFFERENT",
               now.filesize, rec.filesize, now.result, rec.result);
        return r;
    }
    HANDLE w = CreateFileW(size_file(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (w != INVALID_HANDLE_VALUE) {
        DWORD put = 0;
        WriteFile(w, &now, sizeof(now), &put, nullptr);
        CloseHandle(w);
    }
    return r;
}

static bool read_cache(const std::string &path, const AvsStat &st, Header &h, std::vector<uint8_t> &out) {
    HANDLE f = CreateFileW(cache_file(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    bool ok = ReadFile(f, &h, sizeof(h), &got, nullptr) && got == sizeof(h) && h.magic == magic &&
              h.filesize == st.filesize && h.mtime == st.mtime && h.length > 0;
    if (ok) {
        out.resize(h.length);
        ok = ReadFile(f, out.data(), h.length, &got, nullptr) && got == h.length;
    }
    CloseHandle(f);
    return ok;
}

static void write_cache(std::string path, Header h, std::vector<uint8_t> kbin) {
    auto target = cache_file(path);
    auto tmp = target + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD put = 0;
        bool ok = WriteFile(f, &h, sizeof(h), &put, nullptr) && WriteFile(f, kbin.data(), static_cast<DWORD>(kbin.size()), &put, nullptr);
        CloseHandle(f);
        if (!ok || !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
    }
    std::lock_guard<std::mutex> g(lock);
    converting.erase(path);
}

static void remember(const char *path, const AvsStat &st, void *prop, uint32_t fits) {
    uint32_t fails = 0;
    {
        std::lock_guard<std::mutex> g(lock);
        if (!converting.insert(path).second) return;
        auto it = failed_at.find(path);
        if (it != failed_at.end()) fails = it->second;
    }
    const uint32_t binary = 0x1008;
    uint32_t old = set_flag(prop, binary, 0);
    std::vector<uint8_t> kbin;
    int need = query_size(prop);
    if (need > 0) {
        kbin.resize(need);
        if (mem_write(prop, kbin.data(), need) < 0) kbin.clear();
    }
    set_flag(prop, old & binary, binary & ~old);
    if (kbin.empty()) {
        std::lock_guard<std::mutex> g(lock);
        converting.erase(path);
        return;
    }
    Header h{magic, st.filesize, st.mtime, static_cast<uint32_t>(kbin.size()), fits, fails, 0};
    std::thread(write_cache, std::string(path), h, std::move(kbin)).detach();
}

static std::vector<uint8_t> as_binary(void *prop) {
    const uint32_t binary = 0x1008;
    uint32_t old = set_flag(prop, binary, 0);
    std::vector<uint8_t> out;
    int need = query_size(prop);
    if (need > 0) {
        out.resize(need);
        if (mem_write(prop, out.data(), need) < 0) out.clear();
    }
    set_flag(prop, old & binary, binary & ~old);
    return out;
}

static void verify(const char *path, uint32_t flags, uint32_t size, void *cached) {
    void *buf = std::malloc(size);
    void *native = buf ? load_orig(path, flags, buf, size) : nullptr;
    bool same = native && as_binary(native) == as_binary(cached);
    if (native) destroy(native);
    std::free(buf);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "verify %s: %s", path, same ? "identical" : "DIFFERENT");
}

static void *__cdecl load_hook(const char *path, uint32_t flags, void *buf, uint32_t size) {
    AvsStat st;
    if (!cacheable(path, st)) return load_orig(path, flags, buf, size);
    Header h{};
    std::vector<uint8_t> kbin;
    if (read_cache(path, st, h, kbin)) {
        if (h.fails && size <= h.fails) return nullptr;
        if (size >= h.fits) {
            Reader r{kbin.data(), 0, kbin.size()};
            TlsSetValue(tls, &r);
            void *prop = create(static_cast<int>(flags), buf, size);
            if (prop && insert(prop, nullptr, read_mem, tls) > 0) {
                if (verify_all) verify(path, flags, size, prop);
                return prop;
            }
            if (prop) destroy(prop);
            fb_log(SPICE_SDK_LOG_LEVEL_WARNING, "cached %s did not load, reading the original", path);
        }
    }
    splash_caching("game data");
    void *prop = load_orig(path, flags, buf, size);
    if (prop) {
        remember(path, st, prop, size);
    } else {
        std::lock_guard<std::mutex> g(lock);
        auto &f = failed_at[path];
        f = std::max(f, size);
    }
    return prop;
}

static FARPROC avs_export(HMODULE avs, const char *name) { return avs ? GetProcAddress(avs, name) : nullptr; }

static bool apply(const Module &game) {
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    auto load = avs_export(avs, "XCgsqzn00000b5");
    create = reinterpret_cast<CreateFn>(avs_export(avs, "XCgsqzn0000090"));
    insert = reinterpret_cast<InsertFn>(avs_export(avs, "XCgsqzn0000094"));
    set_flag = reinterpret_cast<SetFlagFn>(avs_export(avs, "XCgsqzn000009a"));
    query_size = reinterpret_cast<QuerySizeFn>(avs_export(avs, "XCgsqzn000009f"));
    mem_write = reinterpret_cast<MemWriteFn>(avs_export(avs, "XCgsqzn00000b8"));
    destroy = reinterpret_cast<DestroyFn>(avs_export(avs, "XCgsqzn0000091"));
    lstat = reinterpret_cast<LstatFn>(avs_export(avs, "XCgsqzn0000063"));
    if (!load || !create || !insert || !set_flag || !query_size || !mem_write || !destroy || !lstat)
        return hook("property cache", nullptr, nullptr, nullptr);
    auto memsize_fn = avs_export(avs, "XCgsqzn00000b1");
    auto open_fn = avs_export(avs, "XCgsqzn000004e");
    auto close_fn = avs_export(avs, "XCgsqzn0000055");
    fs_open = reinterpret_cast<OpenFn>(open_fn);
    fs_read = reinterpret_cast<ReadFn>(avs_export(avs, "XCgsqzn0000051"));
    fs_close = reinterpret_cast<CloseFn>(close_fn);
    void **slot = nullptr, **memsize_slot = nullptr, **open_slot = nullptr, **close_slot = nullptr;
    auto base = game.base;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
    auto &d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + d.VirtualAddress); d.VirtualAddress && imp->Name; imp++) {
        if (_stricmp(reinterpret_cast<const char *>(base + imp->Name), "avs2-core.dll") != 0) continue;
        auto slots = reinterpret_cast<void **>(const_cast<uint8_t *>(base) + imp->FirstThunk);
        for (size_t i = 0; slots[i]; i++) {
            if (slots[i] == reinterpret_cast<void *>(load)) slot = &slots[i];
            if (memsize_fn && slots[i] == reinterpret_cast<void *>(memsize_fn)) memsize_slot = &slots[i];
            if (open_fn && slots[i] == reinterpret_cast<void *>(open_fn)) open_slot = &slots[i];
            if (close_fn && slots[i] == reinterpret_cast<void *>(close_fn)) close_slot = &slots[i];
        }
    }
    if (!slot) return hook("property cache", nullptr, nullptr, nullptr);
    dir = cache_dir();
    tls = TlsAlloc();
    if (tls == TLS_OUT_OF_INDEXES) return hook("property cache", nullptr, nullptr, nullptr);
    verify_all = GetFileAttributesW((dir + L"verify").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!fs_read || !open_slot || !close_slot || !memsize_slot) {
        fs_open = nullptr;
    } else {
        patch_iat(open_slot, reinterpret_cast<void *>(open_hook), reinterpret_cast<void **>(&open_orig));
        patch_iat(close_slot, reinterpret_cast<void *>(close_hook), reinterpret_cast<void **>(&close_orig));
        patch_iat(memsize_slot, reinterpret_cast<void *>(memsize_hook), reinterpret_cast<void **>(&memsize_orig));
    }
    return patch_iat(slot, reinterpret_cast<void *>(load_hook), reinterpret_cast<void **>(&load_orig));
}

Fix fix_propcache() { return {"load big XML files from a binary cache", apply}; }
