#pragma once

#include <windows.h>

#include <cstring>
#include <iterator>
#include <unordered_map>

#include "font_memo.h"

inline bool read_logfont(HGDIOBJ font, LOGFONTA &lf) {
    std::memset(&lf, 0, sizeof(lf));
    return GetObjectA(font, sizeof(lf), &lf) == sizeof(lf);
}

struct FontFacts {
    LOGFONTA lf;
    FontIdentity id;
};

class DcFonts {
public:
    void selected(const void *dc, const void *font, const LOGFONTA *lf) {
        if (!lf) return;
        ExclusiveLock g(lock_);
        dcs_[dc] = font;
        auto f = facts_.find(font);
        if (f != facts_.end() && std::memcmp(&f->second.lf, lf, sizeof(LOGFONTA)) != 0) {
            facts_.erase(f);
            generation_++;
        }
    }

    bool find(const void *dc, const void *&font, FontFacts &out) {
        SharedLock g(lock_);
        auto d = dcs_.find(dc);
        if (d == dcs_.end()) return false;
        auto f = facts_.find(d->second);
        if (f == facts_.end()) return false;
        font = d->second;
        out = f->second;
        return true;
    }

    uint64_t generation() {
        SharedLock g(lock_);
        return generation_;
    }

    void learn(const void *dc, const void *font, const FontFacts &facts, uint64_t seen) {
        ExclusiveLock g(lock_);
        if (seen != generation_) return;
        auto d = dcs_.find(dc);
        if (d != dcs_.end() && d->second == font) facts_[font] = facts;
    }

    void dc_deleted(const void *dc) {
        ExclusiveLock g(lock_);
        dcs_.erase(dc);
    }

    void object_deleted(const void *obj) {
        ExclusiveLock g(lock_);
        generation_++;
        facts_.erase(obj);
        dcs_.erase(obj);
        for (auto it = dcs_.begin(); it != dcs_.end();) it = it->second == obj ? dcs_.erase(it) : std::next(it);
    }

    void fonts_changed() {
        ExclusiveLock g(lock_);
        generation_++;
        facts_.clear();
    }

private:
    struct SharedLock {
        SRWLOCK &l;
        explicit SharedLock(SRWLOCK &x) : l(x) { AcquireSRWLockShared(&l); }
        ~SharedLock() { ReleaseSRWLockShared(&l); }
    };
    struct ExclusiveLock {
        SRWLOCK &l;
        explicit ExclusiveLock(SRWLOCK &x) : l(x) { AcquireSRWLockExclusive(&l); }
        ~ExclusiveLock() { ReleaseSRWLockExclusive(&l); }
    };
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::unordered_map<const void *, const void *> dcs_;
    std::unordered_map<const void *, FontFacts> facts_;
    uint64_t generation_ = 0;
};
