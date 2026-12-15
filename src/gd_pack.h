#pragma once
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "atlas_pack.h"

int gd_pack_ref(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y);

class GdPacker {
public:
    int pack(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y);
    int rebuilds() const { return rebuilds_; }

    struct Row {
        int idx, y, dep;
    };

private:
    struct Memo {
        std::vector<Row> rows;
        int count = 0;
        size_t seen = 0;
    };
    void sync(int tex_w, int tex_h, const AtlasItem *items, int count);
    void reset(int tex_w, int tex_h, const AtlasItem *items, int count);
    int tex_w_ = -1, tex_h_ = -1, rebuilds_ = 0;
    std::vector<AtlasItem> copy_;
    std::vector<int> middle_;
    std::unordered_map<uint64_t, Memo> memos_;
};
