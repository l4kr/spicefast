#pragma once
#include <utility>
#include <vector>

struct Upload {
    void *device, *src, *dst;
};

class UploadQueue {
public:
    void enter() { depth_++; }
    bool leave() { return --depth_ == 0; }
    bool active() const { return depth_ > 0; }
    bool add(void *device, void *src, void *dst) {
        for (auto &u : held_)
            if (u.device == device && u.src == src && u.dst == dst) return false;
        held_.push_back({device, src, dst});
        return true;
    }
    std::vector<Upload> take() { return std::exchange(held_, {}); }

private:
    int depth_ = 0;
    std::vector<Upload> held_;
};
