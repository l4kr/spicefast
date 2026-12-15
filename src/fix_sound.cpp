#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "fixes.h"
#include "mfcache.h"
#include "s3p.h"
#include "scan.h"
#include "spicesdk.h"

using BankFn = void *(__fastcall *)(void *out, void *data, void *a3, uint32_t flags);
using DecodeFn = void *(__fastcall *)(void *out, const uint8_t *data, uint32_t size);
using FileFn = void *(__fastcall *)(void *out, const char *path, uint32_t flag, void *a4);
using OpenFn = int(__cdecl *)(const char *path, uint16_t mode, int flags);
using ReadFn = size_t(__cdecl *)(int file, uint8_t *data, uint32_t size);
using CloseFn = void(__cdecl *)(int file);
using ThreadCreateFn = int(__cdecl *)(int(__cdecl *)(void *), void *, int stack, int priority);

static BankFn bank_orig;
static DecodeFn decode_orig;
static FileFn file_orig;
static OpenFn fs_open;
static ReadFn fs_read;
static CloseFn fs_close;
static ThreadCreateFn avs_thread_create;

struct Job {
    const uint8_t *data;
    uint32_t size;
    uint64_t hash;
    alignas(16) uint8_t result[16] = {};
    int state = 0;
    bool failed = false;
    bool claimed = false;
    bool taken = false;
};

static std::mutex m;
static std::condition_variable cv;
static std::deque<Job *> queue;
static std::deque<std::unique_ptr<Job>> jobs;
static std::unordered_multimap<uint64_t, Job *> prefetched;
static std::vector<std::vector<uint8_t>> files;
static bool workers_started = false;
static int active_prefetched_banks = 0;
static std::atomic<bool> prefetch_started{false};
static std::atomic<bool> boot_ended{false};
static std::atomic<bool> prefetch_running{false};
static std::vector<std::string> default_banks;
static std::vector<std::string> seen_paths;
static std::wstring list_path;
static std::atomic<int> reused{0};

static uint64_t hash_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xBF58476D1CE4E5B9ull;
        h ^= h >> 31;
    }
    uint64_t w = 0;
    std::memcpy(&w, p + i, n - i);
    h = (h ^ w) * 0x94D049BB133111EBull;
    return h ^ (h >> 29);
}

static void *decode_cached(void *out, const uint8_t *data, uint32_t size, uint64_t hash) {
    mfcache_enter(hash, size);
    void *r;
    try {
        r = decode_orig(out, data, size);
    } catch (...) {
        mfcache_leave();
        throw;
    }
    mfcache_leave();
    return r;
}

static bool run_decode(Job &job) {
    try {
        decode_cached(job.result, job.data, job.size, job.hash);
        return true;
    } catch (...) {
        return false;
    }
}

static void execute(Job &job) {
    bool ok = run_decode(job);
    {
        std::lock_guard<std::mutex> g(m);
        job.failed = !ok;
        job.state = 2;
    }
    cv.notify_all();
}

static bool claim_run(Job &job) {
    std::lock_guard<std::mutex> g(m);
    if (job.state != 0) return false;
    job.state = 1;
    return true;
}

static void worker() {
    bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    for (;;) {
        Job *job = nullptr;
        {
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [] { return !queue.empty(); });
            job = queue.front();
            queue.pop_front();
            if (job->state != 0) continue;
            job->state = 1;
        }
        execute(*job);
    }
    if (com) CoUninitialize();
}

static void start_workers() {
    std::lock_guard<std::mutex> g(m);
    if (workers_started) return;
    workers_started = true;
    unsigned hw = std::thread::hardware_concurrency();
    unsigned n = std::clamp(hw, 4u, 16u) - 2;
    for (unsigned i = 0; i < n; i++) std::thread(worker).detach();
}

static void release(uint8_t *result) {
    struct RefCount {
        void **vtable;
        volatile long uses;
        volatile long weaks;
    };
    RefCount *rc;
    std::memcpy(&rc, result + 8, 8);
    if (!rc) return;
    using Fn = void(__fastcall *)(RefCount *);
    if (_InterlockedDecrement(&rc->uses) == 0) {
        reinterpret_cast<Fn>(rc->vtable[0])(rc);
        if (_InterlockedDecrement(&rc->weaks) == 0) reinterpret_cast<Fn>(rc->vtable[1])(rc);
    }
}

static void wait_done(Job &job) {
    if (claim_run(job)) execute(job);
    std::unique_lock<std::mutex> lock(m);
    cv.wait(lock, [&] { return job.state == 2; });
}

static void prefetch(const std::vector<std::string> &paths) {
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    size_t count = 0, bytes = 0, bank_count = 0;
    for (auto &path : paths) {
        if (boot_ended.load()) break;
        int file = fs_open(path.c_str(), 1, 0x1A4);
        if (file <= 0) continue;
        std::vector<uint8_t> data;
        uint8_t chunk[1 << 16];
        for (size_t n; (n = fs_read(file, chunk, sizeof(chunk))) > 0 && n <= sizeof(chunk);) data.insert(data.end(), chunk, chunk + n);
        fs_close(file);
        auto entries = s3p_entries(data.data(), data.size());
        if (entries.empty()) continue;
        bytes += data.size();
        {
            std::lock_guard<std::mutex> g(m);
            if (boot_ended.load()) break;
            files.push_back(std::move(data));
            auto &kept = files.back();
            bank_count++;
            for (auto &e : s3p_entries(kept.data(), kept.size())) {
                auto job = std::make_unique<Job>();
                job->data = e.first;
                job->size = e.second;
                job->hash = hash_bytes(e.first, e.second);
                prefetched.emplace(job->hash, job.get());
                queue.push_back(job.get());
                jobs.push_back(std::move(job));
                count++;
            }
        }
        cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> g(m);
        prefetch_running.store(false);
    }
    cv.notify_all();
    QueryPerformanceCounter(&t1);
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "sound prefetch: %zu sounds from %zu banks (%zu MB) queued in %.3fs", count, bank_count, bytes >> 20,
           double(t1.QuadPart - t0.QuadPart) / f.QuadPart);
}

static std::vector<std::string> learned_banks() {
    std::vector<std::string> learned;
    std::unordered_map<std::string, int> counts;
    std::ifstream in(list_path);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.size() < 4 || _stricmp(line.c_str() + line.size() - 4, ".s3p") != 0) continue;
        if (counts[line]++ < 4) learned.push_back(std::move(line));
    }
    return learned;
}

static void remember_path(const char *path) {
    if (!path) return;
    std::string p(path);
    if (p.size() < 4 || _stricmp(p.c_str() + p.size() - 4, ".s3p") != 0) return;
    std::lock_guard<std::mutex> g(m);
    int c = 0;
    for (const auto &s : seen_paths)
        if (s == p) c++;
    if (c < 4) seen_paths.push_back(std::move(p));
}

static std::vector<std::string> prefetch_paths;

static int __cdecl prefetch_avs_entry(void *) {
    prefetch(prefetch_paths);
    return 0;
}

void sound_prefetch_start() {
    if (!fs_open || !fs_read || !fs_close || list_path.empty()) return;
    if (prefetch_started.exchange(true)) return;
    start_workers();
    auto paths = learned_banks();
    if (paths.empty()) paths = default_banks;
    if (paths.empty()) return;
    prefetch_paths = std::move(paths);
    prefetch_running.store(true);
    if (!avs_thread_create || avs_thread_create(prefetch_avs_entry, nullptr, 0x100000, 1) <= 0) {
        {
            std::lock_guard<std::mutex> g(m);
            prefetch_running.store(false);
        }
        cv.notify_all();
    }
}

static void *__fastcall file_hook(void *out, const char *path, uint32_t flag, void *a4) {
    sound_prefetch_start();
    if (path) remember_path(path);
    return file_orig(out, path, flag, a4);
}

struct Bank {
    std::vector<std::pair<std::pair<const uint8_t *, uint32_t>, Job *>> map;
};

static thread_local Bank *active = nullptr;

static void *__fastcall decode_hook(void *out, const uint8_t *data, uint32_t size) {
    if (Bank *b = active) {
        for (auto &entry : b->map) {
            Job &job = *entry.second;
            if (job.taken || entry.first.first != data || entry.first.second != size) continue;
            job.taken = true;
            wait_done(job);
            if (job.failed) break;
            std::memcpy(out, job.result, 16);
            return out;
        }
    }
    return decode_cached(out, data, size, hash_bytes(data, size));
}

static Job *find_prefetched(const uint8_t *data, uint32_t size, uint64_t h) {
    auto range = prefetched.equal_range(h);
    for (auto it = range.first; it != range.second; ++it) {
        Job *job = it->second;
        if (!job->claimed && job->size == size && std::memcmp(job->data, data, size) == 0) {
            job->claimed = true;
            return job;
        }
    }
    return nullptr;
}

static void *__fastcall bank_hook(void *out, void *data, void *a3, uint32_t flags) {
    auto vec = static_cast<uint8_t **>(data);
    auto entries = data ? s3p_entries(vec[0], vec[1] - vec[0]) : decltype(s3p_entries(nullptr, 0)){};
    if (active || entries.empty()) return bank_orig(out, data, a3, flags);
    start_workers();

    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    Bank bank;
    std::vector<std::unique_ptr<Job>> own;
    int hits = 0;
    bool used_prefetch = false;
    struct BankGuard {
        Bank *b;
        std::vector<std::unique_ptr<Job>> *own;
        bool *used_prefetch;
        ~BankGuard() {
            active = nullptr;
            {
                std::lock_guard<std::mutex> g(m);
                for (auto &job : *own) {
                    queue.erase(std::remove(queue.begin(), queue.end(), job.get()), queue.end());
                    if (job->state == 0) {
                        job->failed = true;
                        job->state = 2;
                    }
                }
            }
            for (auto &entry : b->map) {
                Job &job = *entry.second;
                if (job.taken) continue;
                wait_done(job);
                if (!job.failed) release(job.result);
                job.taken = true;
            }
            if (*used_prefetch) {
                std::lock_guard<std::mutex> g(m);
                active_prefetched_banks--;
                cv.notify_all();
            }
        }
    };
    void *ret = nullptr;
    {
        BankGuard guard{&bank, &own, &used_prefetch};
        {
            std::vector<uint64_t> hashes;
            for (auto &e : entries) hashes.push_back(hash_bytes(e.first, e.second));
            std::lock_guard<std::mutex> g(m);
            for (size_t i = 0; i < entries.size(); i++) {
                Job *job = find_prefetched(entries[i].first, entries[i].second, hashes[i]);
                if (job) {
                    hits++;
                } else {
                    own.push_back(std::make_unique<Job>());
                    job = own.back().get();
                    job->data = entries[i].first;
                    job->size = entries[i].second;
                    job->hash = hashes[i];
                }
                bank.map.push_back({entries[i], job});
            }
            if (hits > 0) {
                active_prefetched_banks++;
                used_prefetch = true;
            }
            for (auto it = own.rbegin(); it != own.rend(); ++it) queue.push_front(it->get());
        }
        cv.notify_all();
        active = &bank;
        ret = bank_orig(out, data, a3, flags);
    }
    QueryPerformanceCounter(&t1);
    reused += hits;
    fb_log(SPICE_SDK_LOG_LEVEL_MISC, "sound bank: %zu sounds, %d prefetched, %.3fs", entries.size(), hits,
           double(t1.QuadPart - t0.QuadPart) / f.QuadPart);
    sdvx_pump_main();
    return ret;
}

void sound_boot_finished() {
    boot_ended.store(true);
    std::vector<Job *> running_leftover;
    std::vector<Job *> finished_leftover;
    std::vector<std::string> paths_to_save;
    size_t unused_count = 0;
    {
        std::unique_lock<std::mutex> g(m);
        cv.wait(g, [] { return !prefetch_running.load(); });
        paths_to_save = seen_paths;
        for (auto &p : prefetched) {
            Job *job = p.second;
            if (job->claimed) continue;
            job->claimed = true;
            unused_count++;
            if (job->state == 0) {
                queue.erase(std::remove(queue.begin(), queue.end(), job), queue.end());
                job->failed = true;
                job->state = 2;
            } else if (job->state == 1) {
                running_leftover.push_back(job);
            } else if (!job->failed) {
                finished_leftover.push_back(job);
            }
        }
        prefetched.clear();
    }
    if (!paths_to_save.empty() && !list_path.empty()) {
        std::ofstream out(list_path, std::ios::trunc);
        for (auto &p : paths_to_save) out << p << "\n";
    }
    for (Job *job : running_leftover) {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return job->state == 2; });
        if (!job->failed) finished_leftover.push_back(job);
    }
    for (Job *job : finished_leftover) release(job->result);
    {
        std::unique_lock<std::mutex> g(m);
        cv.wait(g, [] {
            if (active_prefetched_banks > 0) return false;
            for (const auto &j : jobs)
                if (j->state == 1) return false;
            return true;
        });
        for (const auto &j : jobs) queue.erase(std::remove(queue.begin(), queue.end(), j.get()), queue.end());
        jobs.clear();
        files.clear();
        files.shrink_to_fit();
    }
    fb_log(SPICE_SDK_LOG_LEVEL_INFO, "sound prefetch: %d sounds reused, %zu unused", reused.load(), unused_count);
    mfcache_report();
}

static std::vector<std::string> discover_default_banks(const Module &game) {
    std::vector<std::string> out;
    auto anchor = find_cstring(game, "/data/sound/ver6/bgm_00.s3p");
    auto refs = anchor ? find_rip_refs(game, anchor) : std::vector<const uint8_t *>{};
    if (refs.empty()) return out;
    const uint8_t *begin = nullptr;
    size_t len = 0;
    if (!function_of(refs[0], begin, len)) return out;
    for (const uint8_t *p = begin; p + 7 <= begin + len; p++) {
        if (((p[0] & 0xF8) != 0x48 && (p[0] & 0xF8) != 0x40) || p[1] != 0x8D || (p[2] & 0xC7) != 0x05) continue;
        const uint8_t *tgt = rel32_target(p, 3, 7);
        if (!in_rdata(game, tgt, 16)) continue;
        auto s = reinterpret_cast<const char *>(tgt);
        if (std::strncmp(s, "/data/sound/", 12) != 0) continue;
        size_t slen = 0;
        while (slen < 128 && in_rdata(game, tgt + slen, 1) && s[slen]) slen++;
        if (slen < 16 || slen >= 128 || s[slen] != 0) continue;
        if (std::strcmp(s + slen - 4, ".s3p") != 0) continue;
        std::string path(s, slen);
        if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(std::move(path));
    }
    return out;
}

static bool apply(const Module &game) {
    Pattern p;
    parse_pattern("3D 53 33 56 30 0F 85 ?? ?? ?? ?? 44 8B 45 ?? 48 C1 E8 20 49 8D 14 01 49 03 D2 48 8D 4D ?? E8", p);
    auto at = find_unique(game.text, game.text_size, p);
    const uint8_t *bank = nullptr;
    size_t len;
    if (!at || !function_of(at, bank, len) || !is_entry(bank)) return hook("sound bank", nullptr, nullptr, nullptr);
    auto decode = rel32_target(at + 30, 1, 5);
    if (!in_text(game, decode, 16) || !is_entry(decode)) return hook("sound bank", nullptr, nullptr, nullptr);

    const uint8_t *loader = nullptr;
    for (size_t i = 0; i + 5 <= game.text_size; i++) {
        if (game.text[i] != 0xE8 || rel32_target(game.text + i, 1, 5) != bank) continue;
        const uint8_t *fn;
        size_t fl;
        if (loader || !function_of(game.text + i, fn, fl) || !is_entry(fn)) return hook("sound bank", nullptr, nullptr, nullptr);
        loader = fn;
    }
    HMODULE avs = GetModuleHandleW(L"avs2-core.dll");
    fs_open = reinterpret_cast<OpenFn>(avs ? GetProcAddress(avs, "XCgsqzn000004e") : nullptr);
    fs_read = reinterpret_cast<ReadFn>(avs ? GetProcAddress(avs, "XCgsqzn0000051") : nullptr);
    fs_close = reinterpret_cast<CloseFn>(avs ? GetProcAddress(avs, "XCgsqzn0000055") : nullptr);
    avs_thread_create = reinterpret_cast<ThreadCreateFn>(avs ? GetProcAddress(avs, "XCgsqzn0000004") : nullptr);
    list_path = cache_dir() + L"banks.txt";
    if (!g_dry_run) default_banks = discover_default_banks(game);
    bool ok = hook("sound decode", decode, reinterpret_cast<void *>(decode_hook), reinterpret_cast<void **>(&decode_orig)) &&
              hook("sound bank", bank, reinterpret_cast<void *>(bank_hook), reinterpret_cast<void **>(&bank_orig));
    if (ok && loader && fs_open && fs_read && fs_close && !list_path.empty())
        hook("sound file", loader, reinterpret_cast<void *>(file_hook), reinterpret_cast<void **>(&file_orig));
    return ok;
}

Fix fix_sound() { return {"decode sounds in parallel, prefetching every bank from the last boot", apply}; }
