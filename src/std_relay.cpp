#include "std_relay.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

const size_t backlog_cap = 16u << 20;

struct Relay {
    HANDLE target = nullptr;
    HANDLE read = nullptr;
    HANDLE write = nullptr;
    std::mutex lock;
    std::condition_variable ready;
    std::deque<std::string> queue;
    size_t queued = 0;
    bool target_gone = false;
};

void drain(Relay *r) {
    std::vector<char> buf(1 << 16);
    DWORD got = 0;
    while (ReadFile(r->read, buf.data(), DWORD(buf.size()), &got, nullptr)) {
        if (!got) continue;
        std::lock_guard<std::mutex> g(r->lock);
        if (r->target_gone || r->queued + got > backlog_cap) continue;
        r->queue.emplace_back(buf.data(), got);
        r->queued += got;
        r->ready.notify_one();
    }
}

void forward(Relay *r) {
    for (;;) {
        std::string chunk;
        {
            std::unique_lock<std::mutex> g(r->lock);
            r->ready.wait(g, [r] { return !r->queue.empty(); });
            chunk = std::move(r->queue.front());
            r->queue.pop_front();
            r->queued -= chunk.size();
        }
        size_t off = 0;
        while (off < chunk.size()) {
            DWORD put = 0;
            if (!WriteFile(r->target, chunk.data() + off, DWORD(chunk.size() - off), &put, nullptr)) {
                std::lock_guard<std::mutex> g(r->lock);
                r->target_gone = true;
                r->queue.clear();
                r->queued = 0;
                return;
            }
            off += put;
        }
    }
}

std::mutex relays_lock;
Relay *relays[4];
int relay_count = 0;
HANDLE start_out = nullptr, start_err = nullptr;

bool is_pipe(HANDLE h) { return h && h != INVALID_HANDLE_VALUE && GetFileType(h) == FILE_TYPE_PIPE; }

bool is_relay_input(HANDLE h) {
    for (int i = 0; i < relay_count; i++)
        if (relays[i]->write == h) return true;
    return false;
}

HANDLE open_relay(HANDLE target) {
    if (!target || target == INVALID_HANDLE_VALUE || relay_count == int(sizeof(relays) / sizeof(relays[0]))) return nullptr;
    auto r = new Relay;
    r->target = target;
    if (!CreatePipe(&r->read, &r->write, nullptr, 1 << 16)) {
        delete r;
        return nullptr;
    }
    std::thread(drain, r).detach();
    std::thread(forward, r).detach();
    relays[relay_count++] = r;
    return r->write;
}

HANDLE relay_for(HANDLE target) {
    for (int i = 0; i < relay_count; i++)
        if (relays[i]->target == target) return relays[i]->write;
    return open_relay(target);
}

}

void std_relay_remember() {
    std::lock_guard<std::mutex> g(relays_lock);
    start_out = GetStdHandle(STD_OUTPUT_HANDLE);
    start_err = GetStdHandle(STD_ERROR_HANDLE);
}

bool std_relay_watch() {
    std::lock_guard<std::mutex> g(relays_lock);
    bool placed = false;
    for (auto [which, start] : {std::pair{STD_OUTPUT_HANDLE, start_out}, std::pair{STD_ERROR_HANDLE, start_err}}) {
        HANDLE now = GetStdHandle(which);
        if (now == start || is_relay_input(now) || !is_pipe(now)) continue;
        HANDLE w = relay_for(now);
        if (w && SetStdHandle(which, w)) placed = true;
    }
    return placed;
}
