#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include "toy.h"

std::mutex gate_m; std::condition_variable gate_cv; bool gate_open = false; bool gate_inside = false;

__attribute__((noinline)) int txValue(int x) { return x + 1; }
__attribute__((noinline)) static int txHidden(int x) { return x * 3; }
__attribute__((noinline)) int txViaHidden(int x) { return txHidden(x) + 1; }
__attribute__((noinline)) int txMayThrow(int x) { if (x < 0) throw std::runtime_error("base"); return x; }
// Parks inside the function until the gate opens, then returns a value
// computed by this (old or new) body.
__attribute__((noinline)) int txBlocking(int x)
{
    std::unique_lock l(gate_m);
    gate_inside = true; gate_cv.notify_all();
    gate_cv.wait(l, []{ return gate_open; });
    return x + 100;
}
// first instruction after the pad is a loop head
__attribute__((noinline)) unsigned txLoop(unsigned char const* p, unsigned n)
{
    unsigned s = 0;
    do { s += *p++; } while (--n);
    return s;
}
#include <cstdio>
__attribute__((noinline)) int txFormat(char* out, unsigned n, int x) { return std::snprintf(out, n, "%d", x); }
