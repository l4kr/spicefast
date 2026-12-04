#include "avslz.h"

#include <cstring>
#include <immintrin.h>

enum : uint8_t { NEXT, FLAG, READ1, LITERAL, READ2, COPY, END };

namespace {

struct Run {
    uint8_t *in, *in_end, *out, *out_end;
    uint32_t flags, copy_len, copy_dist;
    uint8_t state, held;
};

__forceinline void match(uint8_t *out, uint32_t dist, uint32_t len) {
    const uint8_t *src = out - dist;
    uint64_t v;
    if (dist >= 8) {
        std::memcpy(&v, src, 8);
        std::memcpy(out, &v, 8);
        std::memcpy(&v, src + 8, 8);
        std::memcpy(out + 8, &v, 8);
        std::memcpy(&v, src + 16, 8);
        std::memcpy(out + 16, &v, 8);
    } else if (dist == 1) {
        v = 0x0101010101010101ull * src[0];
        std::memcpy(out, &v, 8);
        std::memcpy(out + 8, &v, 8);
        std::memcpy(out + 16, &v, 8);
    } else if (dist == 4 || dist == 2) {
        uint32_t w;
        if (dist == 4) {
            std::memcpy(&w, src, 4);
        } else {
            uint16_t h;
            std::memcpy(&h, src, 2);
            w = h * 0x00010001u;
        }
        v = w * 0x0000000100000001ull;
        std::memcpy(out, &v, 8);
        std::memcpy(out + 8, &v, 8);
        std::memcpy(out + 16, &v, 8);
    } else {
        for (uint32_t i = 0; i < len; i++) out[i] = src[i];
    }
}

__declspec(noinline) bool fast(uint8_t *&in_ref, uint8_t *const in_end, uint8_t *&out_ref, uint8_t *const out_end) {
    uint8_t *in = in_ref, *out = out_ref;
    bool ended = false;
    while (in_end - in >= 32 && out_end - out >= 160) {
        uint32_t f = *in++;
        if (f == 0xFF) {
            std::memcpy(out, in, 8);
            in += 8;
            out += 8;
            continue;
        }
        for (uint32_t k = 0; k < 8; k++, f >>= 1) {
            if (f & 1) {
                uint32_t n = _tzcnt_u32(~f);
                if (n > 8 - k) n = 8 - k;
                uint64_t lits;
                std::memcpy(&lits, in, 8);
                std::memcpy(out, &lits, 8);
                in += n;
                out += n;
                k += n;
                if (k == 8) break;
                f >>= n;
            }
            uint32_t word = uint32_t(in[0]) << 8 | in[1];
            in += 2;
            uint32_t dist = word >> 4;
            if (!dist) {
                ended = true;
                break;
            }
            uint32_t len = (word & 15) + 3;
            match(out, dist, len);
            out += len;
        }
        if (ended) break;
    }
    in_ref = in;
    out_ref = out;
    return ended;
}

void decode(Run &r) {
    uint8_t *in = r.in, *const in_end = r.in_end;
    uint8_t *out = r.out, *const out_end = r.out_end;
    uint32_t flags = r.flags;
    uint8_t state = r.state, held = r.held;

    auto copy = [&](uint32_t dist, uint32_t len) {
        const uint8_t *src = out - dist;
        for (uint32_t i = 0; i < len; i++) out[i] = src[i];
        out += len;
    };

    for (;;) {
        if (state == FLAG && fast(in, in_end, out, out_end)) {
            state = END;
            break;
        }
        while ((state == NEXT || state == FLAG) && in_end - in >= 3 && out_end - out >= 32) {
            if (state == NEXT) {
                flags >>= 1;
                if (!(flags & 0x100)) state = FLAG;
            }
            if (state == FLAG) flags = *in++ | 0xFF00u;
            uint8_t t = *in++;
            if (flags & 1) {
                *out++ = t;
                state = NEXT;
                continue;
            }
            uint32_t word = uint32_t(t) << 8 | *in++;
            uint32_t dist = word >> 4;
            if (!dist) {
                state = END;
                break;
            }
            uint32_t len = (word & 15) + 3;
            match(out, dist, len);
            out += len;
            state = NEXT;
        }

        if (state == NEXT) {
            flags >>= 1;
            state = (flags & 0x100) ? READ1 : FLAG;
        }
        if (state == FLAG) {
            if (in == in_end) break;
            flags = *in++ | 0xFF00u;
            state = READ1;
        }
        if (state == READ1) {
            if (in == in_end) break;
            held = *in++;
            state = (flags & 1) ? LITERAL : READ2;
        }
        if (state == LITERAL) {
            if (out == out_end) break;
            *out++ = held;
            state = NEXT;
            continue;
        }
        if (state == READ2) {
            if (in == in_end) break;
            uint32_t word = uint32_t(held) << 8 | *in++;
            uint32_t dist = word >> 4;
            if (!dist) {
                state = END;
                break;
            }
            r.copy_dist = dist;
            r.copy_len = (word & 15) + 3;
            state = COPY;
        }
        if (state == COPY) {
            uint32_t n = r.copy_len;
            if (n > uint32_t(out_end - out)) n = uint32_t(out_end - out);
            copy(r.copy_dist, n);
            r.copy_len -= n;
            if (r.copy_len) break;
            state = NEXT;
            continue;
        }
        break;
    }

    r.in = in;
    r.out = out;
    r.flags = flags;
    r.state = state;
    r.held = held;
}

}

void avslz_init(AvsLz &z) {
    std::memset(&z, 0, sizeof(z));
    z.state = FLAG;
}

bool avslz_operate(AvsLz &z) {
    uint8_t *const user = z.io.out_buf;
    const uint32_t want = z.io.out_size;
    uint8_t *const stage = z.hist + AvsLz::kWindow;
    const uint32_t first = want < AvsLz::kWindow ? want : AvsLz::kWindow;

    Run r{z.io.in_buf, z.io.in_buf + z.io.in_size, stage, stage + first, z.flags, z.copy_len, z.copy_dist, z.state, z.held};
    decode(r);
    uint32_t got = uint32_t(r.out - stage);
    std::memcpy(user, stage, got);
    if (got == AvsLz::kWindow && want > got) {
        r.out = user + got;
        r.out_end = user + want;
        decode(r);
        got = uint32_t(r.out - user);
    }

    if (got >= AvsLz::kWindow) {
        std::memcpy(z.hist, user + got - AvsLz::kWindow, AvsLz::kWindow);
    } else {
        std::memmove(z.hist, z.hist + got, AvsLz::kWindow);
    }
    z.total += got;
    z.flags = r.flags;
    z.copy_len = r.copy_len;
    z.copy_dist = r.copy_dist;
    z.state = r.state;
    z.held = r.held;
    z.io.in_size = uint32_t(r.in_end - r.in);
    z.io.in_buf = r.in;
    z.io.out_size = want - got;
    z.io.out_buf = user + got;
    return z.state == END;
}
