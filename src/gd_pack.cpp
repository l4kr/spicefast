#include "gd_pack.h"

#include <algorithm>
#include <climits>

namespace {

bool same(const AtlasItem &a, const AtlasItem &b) {
    return a.tag == b.tag && a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

int scan(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, GdPacker::Row from, std::vector<GdPacker::Row> *rows, int &out_x,
         int &out_y) {
    const int bw = w + 1, bh = h + 1;
    const int limit = tex_h - bh;
    if (limit <= 0) return 1;
    const int xlimit = tex_w - bw;
    int idx = from.idx, y = from.y, ny = from.y, dep = from.dep;
    for (;;) {
        if (rows) rows->push_back({idx, y, dep});
        int x = 0;
        if (xlimit > 0) {
            for (;;) {
                for (;;) {
                    if (idx >= count) {
                        out_x = x;
                        out_y = y;
                        return 0;
                    }
                    const AtlasItem &r = items[idx];
                    if (idx > dep) dep = idx;
                    if (r.x < x + bw && r.w + 1 + r.x > x && r.y < y + bh && r.h + r.y >= y) break;
                    idx++;
                }
                const AtlasItem &r = items[idx];
                y = std::max(r.y, y);
                ny = std::max(r.h + r.y + 1, ny);
                x = r.w + 1 + r.x;
                if (x >= xlimit) break;
            }
        }
        if (x + bw >= tex_w) {
            const int half = tex_w / 2;
            for (;;) {
                if (idx + 1 > dep) dep = idx + 1;
                if (idx + 1 >= count || items[idx + 1].x <= half) break;
                idx++;
                ny = std::max(items[idx].h + 1 + items[idx].y, ny);
            }
        }
        y = ny;
        if (ny >= limit) return 1;
    }
}

}

int gd_pack_ref(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y) {
    return scan(tex_w, tex_h, items, count, w, h, {0, 0, -1}, nullptr, out_x, out_y);
}

void GdPacker::reset(int tex_w, int tex_h, const AtlasItem *items, int count) {
    tex_w_ = tex_w;
    tex_h_ = tex_h;
    copy_.assign(items, items + count);
    middle_.clear();
    memos_.clear();
    rebuilds_++;
}

void GdPacker::sync(int tex_w, int tex_h, const AtlasItem *items, int count) {
    const int have = int(copy_.size());
    if (tex_w != tex_w_ || tex_h != tex_h_ || (count != have && count != have + 1)) return reset(tex_w, tex_h, items, count);
    if (count == have) {
        if (have > 0 && (!same(items[0], copy_[0]) || !same(items[have / 2], copy_[have / 2]) || !same(items[have - 1], copy_[have - 1])))
            reset(tex_w, tex_h, items, count);
        return;
    }
    int lo = 0, hi = have;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (same(items[mid], copy_[mid]))
            lo = mid + 1;
        else
            hi = mid;
    }
    const int p = lo;
    bool ok = (p == 0 || (same(items[0], copy_[0]) && same(items[p - 1], copy_[p - 1])));
    if (ok && p < have) {
        int mid = p + 1 + (count - 1 - (p + 1)) / 2;
        ok = same(items[p + 1], copy_[p]) && same(items[count - 1], copy_[have - 1]) && same(items[mid], copy_[mid - 1]);
    }
    if (!ok) return reset(tex_w, tex_h, items, count);
    copy_.insert(copy_.begin() + p, items[p]);
    if (p < have) middle_.push_back(p);
}

int GdPacker::pack(int tex_w, int tex_h, const AtlasItem *items, int count, int w, int h, int &out_x, int &out_y) {
    if (count < 0 || (count > 0 && !items) || tex_w - (w + 1) <= 0) return gd_pack_ref(tex_w, tex_h, items, count, w, h, out_x, out_y);
    sync(tex_w, tex_h, items, count);
    Memo &m = memos_[(uint64_t(uint32_t(w)) << 32) | uint32_t(h)];
    if (m.rows.empty()) {
        m.rows.push_back({0, 0, -1});
    } else if (count != m.count) {
        int valid = m.count;
        for (size_t i = m.seen; i < middle_.size(); i++) valid = std::min(valid, middle_[i]);
        auto keep = std::partition_point(m.rows.begin(), m.rows.end(), [valid](const Row &r) { return r.dep < valid; });
        m.rows.erase(keep == m.rows.begin() ? keep + 1 : keep, m.rows.end());
    }
    m.count = count;
    m.seen = middle_.size();
    Row from = m.rows.back();
    m.rows.pop_back();
    return scan(tex_w, tex_h, copy_.data(), count, w, h, from, &m.rows, out_x, out_y);
}
