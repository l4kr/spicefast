#include "atlas_pack.h"

#include <algorithm>
#include <cstring>

int atlas_pack_ref(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y) {
    int bw = w + 1;
    int bh = h + 1;
    if (count == 0) {
        if (bw >= tex_w || bh >= tex_h) return 1;
        out_x = 0;
        out_y = 0;
        return 0;
    }
    if (count < 0) return 1;
    int max_y = 0;
    int w2 = w + 2;
    for (int i = 0; i < count; i++) {
        int y_i = items[i].y;
        int x_i = items[i].x;
        int bottom = y_i + items[i].h + 1;
        if (bottom > max_y) max_y = bottom;
        int right = x_i + items[i].w;
        int cx, cy;
        if (right + w2 < tex_w) {
            cx = right + 1;
            cy = y_i;
        } else {
            cx = 0;
            cy = max_y;
        }
        int cr = cx + bw;
        int cb = cy + bh;
        if (cb >= tex_h) return 1;
        if (cr >= tex_w) continue;
        bool hit = false;
        for (int j = i + 1; j < count; j++) {
            int jx = items[j].x;
            if (jx >= cr) continue;
            if (jx + items[j].w + 1 <= cx) continue;
            int jy = items[j].y;
            if (jy >= cb) continue;
            if (jy + items[j].h >= cy) {
                hit = true;
                break;
            }
        }
        if (hit) continue;
        if (i >= count - 1 || max_y >= cb) {
            out_x = cx;
            out_y = cy;
            return 0;
        }
    }
    return 1;
}

void AtlasPacker::clear() {
    tex_w_ = 0;
    tex_h_ = 0;
    synced_ = 0;
    max_y_ = 0;
    all_nonneg_ = true;
    copy_.clear();
    prefix_y_.clear();
    live_nowrap_.clear();
    strips_.clear();
}

void AtlasPacker::ingest(int idx, const AtlasItem &it) {
    if (it.x < 0 || it.y < 0 || it.w < 0 || it.h < 0) all_nonneg_ = false;
    int bottom = it.y + it.h + 1;
    if (bottom > max_y_) max_y_ = bottom;
    prefix_y_.push_back(max_y_);
    copy_.push_back(it);
    if (all_nonneg_) {
        int s0 = std::max(0, it.y >> kShift);
        int s1 = std::max(s0, (it.y + it.h) >> kShift);
        if (s1 >= int(strips_.size())) strips_.resize(size_t(s1) + 1);
        for (int s = s0; s <= s1; s++) strips_[s].push_back(idx);

        size_t out = 0;
        for (size_t k = 0; k < live_nowrap_.size(); k++) {
            int i = live_nowrap_[k];
            int px = copy_[i].x + copy_[i].w + 1;
            int py = copy_[i].y;
            bool dead = it.x <= px && it.x + it.w + 1 > px && it.y <= py && it.y + it.h >= py;
            if (!dead) live_nowrap_[out++] = i;
        }
        live_nowrap_.resize(out);
        if (it.x + it.w + 2 < tex_w_) live_nowrap_.push_back(idx);
    }
}

void AtlasPacker::rebuild(int tex_w, int tex_h, const AtlasItem *items, int count) {
    clear();
    rebuilds_++;
    tex_w_ = tex_w;
    tex_h_ = tex_h;
    copy_.reserve(size_t(count));
    prefix_y_.reserve(size_t(count));
    for (int i = 0; i < count; i++) ingest(i, items[i]);
    synced_ = count;
}

bool AtlasPacker::overlaps_after(int after, int x0, int y0, int x1, int y1) const {
    if (strips_.empty()) return false;
    int s0 = std::max(0, y0 >> kShift);
    int s1 = std::min(int(strips_.size()) - 1, (y1 - 1) >> kShift);
    for (int s = s0; s <= s1; s++) {
        const auto &bucket = strips_[s];
        auto it = std::upper_bound(bucket.begin(), bucket.end(), after);
        for (; it != bucket.end(); ++it) {
            const AtlasItem &j = copy_[*it];
            if (j.x >= x1 || j.x + j.w + 1 <= x0 || j.y >= y1 || j.y + j.h < y0) continue;
            return true;
        }
    }
    return false;
}

int AtlasPacker::pack(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y) {
    int bw = w + 1;
    int bh = h + 1;
    if (count == 0) {
        clear();
        if (bw >= tex_w || bh >= tex_h) return 1;
        out_x = 0;
        out_y = 0;
        return 0;
    }
    if (count < 0 || w < 0 || h < 0 || tex_w <= 0 || tex_h <= 0) {
        return atlas_pack_ref(tex_w, tex_h, items, count, w, h, out_x, out_y);
    }
    bool appended = tex_w_ == tex_w && tex_h_ == tex_h && count >= synced_ && count - synced_ <= 64 && all_nonneg_;
    if (appended && synced_ > 0) {
        int probe[3] = {0, synced_ / 2, synced_ - 1};
        for (int p : probe) {
            if (copy_[p].x != items[p].x || copy_[p].y != items[p].y || copy_[p].w != items[p].w || copy_[p].h != items[p].h) {
                appended = false;
                break;
            }
        }
    }
    if (!appended) {
        rebuild(tex_w, tex_h, items, count);
    } else {
        for (int i = synced_; i < count; i++) ingest(i, items[i]);
        synced_ = count;
    }
    if (!all_nonneg_) return atlas_pack_ref(tex_w, tex_h, items, count, w, h, out_x, out_y);

    int w2 = w + 2;
    int stop_at = count;
    if (max_y_ + bh >= tex_h) {
        auto it = std::lower_bound(prefix_y_.begin(), prefix_y_.end(), tex_h - bh);
        int start = int(it - prefix_y_.begin());
        for (int i = start; i < count; i++) {
            int right = copy_[i].x + copy_[i].w;
            int cy = right + w2 < tex_w ? copy_[i].y : prefix_y_[i];
            if (cy + bh >= tex_h) {
                stop_at = i;
                break;
            }
        }
    }

    for (int i : live_nowrap_) {
        if (i >= stop_at) return 1;
        const AtlasItem &it = copy_[i];
        int right = it.x + it.w;
        if (right + w2 >= tex_w) continue;
        int cx = right + 1;
        int cy = it.y;
        int cr = cx + bw;
        int cb = cy + bh;
        if (cb >= tex_h) return 1;
        if (cr >= tex_w) continue;
        if (i < count - 1 && prefix_y_[i] < cb) continue;
        if (overlaps_after(i, cx, cy, cr, cb)) continue;
        out_x = cx;
        out_y = cy;
        return 0;
    }
    int last = count - 1;
    if (last < stop_at) {
        const AtlasItem &it = copy_[last];
        int right = it.x + it.w;
        int cx, cy;
        if (right + w2 < tex_w) {
            cx = right + 1;
            cy = it.y;
        } else {
            cx = 0;
            cy = prefix_y_[last];
        }
        int cr = cx + bw;
        int cb = cy + bh;
        if (cb < tex_h && cr < tex_w) {
            out_x = cx;
            out_y = cy;
            return 0;
        }
    }
    return 1;
}
