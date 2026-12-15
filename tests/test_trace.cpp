#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

#include "../src/trace_thunk.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

static std::vector<int> seen;
static volatile double sink = 0;

extern "C" void trace_record(int slot) {
    seen.push_back(slot);
    volatile double a = slot + 0.5, b = 3.25, c = 7.75, d = -1.5, e = 11.0, f = 13.0;
    sink = std::sqrt(a * b + c / d) + e * f;
}

static double mixed(int a, double b, int64_t c, float d, double e, int f) {
    return a + b * 10 + c * 100 + d * 1000 + e * 10000 + f * 100000;
}

static int64_t many(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h, int64_t i, int64_t j, int64_t k, int64_t l) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h + 9 * i + 10 * j + 11 * k + 12 * l;
}

static float halve(float x) { return x / 2; }

static __declspec(noinline) int thrower(int x) {
    if (x > 0) throw std::runtime_error("boom");
    return x;
}

template <class F> static F through(int slot, F target) {
    trace_orig[slot] = reinterpret_cast<void *>(target);
    return reinterpret_cast<F>(trace_thunk(slot));
}

int main() {
    auto m = through(0, &mixed);
    seen.clear();
    double r = m(1, 2.5, 3, 4.25f, 5.5, 6);
    check(r == mixed(1, 2.5, 3, 4.25f, 5.5, 6), "a traced function gets its decimal arguments unchanged");
    check(seen.size() == 2 && seen[0] == 0 && seen[1] == trace_thunk_slots, "a traced call is logged once going in and once coming out");

    auto h = through(1, &halve);
    check(h(9.0f) == 4.5f, "a traced function's decimal result comes back unchanged");

    auto n = through(2, &many);
    check(n(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) == many(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12), "a traced function with twelve arguments gets all of them");

    auto t = through(3, &thrower);
    bool caught = false;
    try {
        t(1);
    } catch (const std::runtime_error &) {
        caught = true;
    }
    check(caught, "an error the game raises inside a traced function still reaches the game's own handler");
    check(t(-4) == -4, "a traced function still works after an error passed through it");

    for (int s = 0; s < trace_thunk_slots; s++) check(trace_thunk(s) != nullptr, "every trace slot has an entry");
    check(trace_thunk(trace_thunk_slots) == nullptr, "no entry past the last trace slot");

    if (failures) return 1;
    std::printf("trace: all checks passed\n");
    return 0;
}
