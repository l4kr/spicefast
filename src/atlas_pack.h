#pragma once

#include <cstdint>
#include <vector>

struct AtlasItem {
    uint32_t tag;
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
};

static_assert(sizeof(AtlasItem) == 20);

int atlas_pack_ref(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y);

class AtlasPacker {
public:
    int pack(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y);
    void clear();
    int rebuilds() const { return rebuilds_; }

private:
    static constexpr int kShift = 6;
    void rebuild(int tex_w, int tex_h, const AtlasItem *items, int count);
    void ingest(int idx, const AtlasItem &it);
    bool overlaps_after(int after, int x0, int y0, int x1, int y1) const;
    bool covered_after(int after, int px, int py) const;

    int tex_w_ = 0;
    int tex_h_ = 0;
    int synced_ = 0;
    int max_y_ = 0;
    int rebuilds_ = 0;
    bool all_nonneg_ = true;
    std::vector<AtlasItem> copy_;
    std::vector<int> prefix_y_;
    std::vector<int> live_nowrap_;
    std::vector<std::vector<int>> strips_;
};
