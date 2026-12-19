// Self test for the hot patch core. Links the real HotPatchCore.cpp into a
// small program laid out by the real cmake/XahauHotPatch.cmake, builds blobs
// for it with hpbuild.py, and patches it while its threads are running.
// See run.sh.
#include <xrpld/app/misc/HotPatchCore.h>
#include "toy.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <link.h>
#include <openssl/sha.h>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace ripple::hotpatch;
extern std::mutex gate_m; extern std::condition_variable gate_cv; extern bool gate_open, gate_inside;

struct Loaded
{
    std::vector<std::uint8_t> raw;
    std::vector<core::PayloadSite> sites;
    std::vector<std::uint32_t> fixups;
    core::Payload p;
};

static std::uint32_t le32(std::uint8_t const* p) { std::uint32_t v; memcpy(&v, p, 4); return v; }
static std::uint64_t le64(std::uint8_t const* p) { std::uint64_t v; memcpy(&v, p, 8); return v; }

static Loaded* load(char const* path)
{
    auto L = new Loaded;
    std::ifstream f(path, std::ios::binary);
    L->raw.assign(std::istreambuf_iterator<char>(f), {});
    auto const* b = L->raw.data();
    assert(L->raw.size() >= 80 && memcmp(b, "XHP1", 4) == 0);
    L->p.immediate = le32(b + 4) & 1;
    L->p.arenaOffset = le64(b + 40);
    L->p.codeSize = le32(b + 48); L->p.dataSize = le32(b + 52); L->p.bssSize = le32(b + 56);
    std::uint32_t ns = le32(b + 60), nf = le32(b + 64);
    L->p.ehFrameOffset = le32(b + 68); L->p.textSize = le32(b + 72);
    auto const* q = b + 80;
    for (std::uint32_t i = 0; i < ns; ++i, q += 16) L->sites.push_back({le64(q), le32(q + 8), le32(q + 12)});
    for (std::uint32_t i = 0; i < nf; ++i, q += 4) L->fixups.push_back(le32(q));
    L->p.code = q; L->p.data = q + L->p.codeSize;
    L->p.sites = L->sites.data(); L->p.siteCount = ns;
    L->p.fixups = L->fixups.data(); L->p.fixupCount = nf;
    return L;
}

// Two frames of ordinary size between a caller and the code under test, as
// there are (and many more) between a job loop and a transactor. Without
// them the test would only measure how well a return address survives in
// the dead slots of the very next call's frames.
template <class F>
__attribute__((noinline)) auto level2(F&& f)
{
    unsigned char volatile pad[768];
    for (unsigned i = 0; i < sizeof(pad); ++i) pad[i] = (unsigned char)i;
    auto r = f();
    return r + (pad[5] - 5);
}
template <class F>
__attribute__((noinline)) auto deep(F&& f)
{
    unsigned char volatile pad[768];
    for (unsigned i = 0; i < sizeof(pad); ++i) pad[i] = (unsigned char)i;
    auto r = level2(f);
    return r + (pad[7] - 7);
}
static int throwsWhat(int x)   // 0: no throw, 1: "base", 2: "patched alpha"
{
    try { txMayThrow(x); return 0; }
    catch (std::runtime_error const& e) { return !strcmp(e.what(), "base") ? 1 : !strcmp(e.what(), "patched alpha") ? 2 : 99; }
}

// The ImageID exactly as computeImageID() in HotPatchManager.cpp takes it
// from the running process. hpbuild.py takes it from the file, and wrote
// that into every blob.
static int hashImage(struct dl_phdr_info* info, size_t, void* data)
{
    auto* h = static_cast<SHA512_CTX*>(data);
    for (int i = 0; i < info->dlpi_phnum; ++i)
    {
        auto const& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || (ph.p_flags & PF_W)) continue;
        std::uint64_t const head[2] = {ph.p_vaddr, ph.p_filesz};
        SHA512_Update(h, head, sizeof(head));
        SHA512_Update(h, reinterpret_cast<void const*>(info->dlpi_addr + ph.p_vaddr), ph.p_filesz);
    }
    return 1;
}

static std::atomic<bool> stop{false};
static std::atomic<unsigned long> calls{0};
static int fails = 0;
#define CHECK(c) do { if (!(c)) { ++fails; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)

[[noreturn]] static void corrupt(char const* what, long v) { printf("CORRUPTION %s %ld\n", what, v); fflush(stdout); _exit(3); }

static int batch(int i, unsigned char const* buf, unsigned base)
{
    int a = txValue(i) - i;             if (a < 1 || a > 3) corrupt("txValue", a);
    int r = rpcValue(i) - i;            if (r != 1000 && r != 2000) corrupt("rpcValue", r);
    int p = protoValue(i);              if (p != (i ^ 0x55)) corrupt("protoValue", p);
    int h = txViaHidden(i & 0xff);      if (h != (i & 0xff) * 3 + 1 && h != (i & 0xff) * 5 + 1) corrupt("txViaHidden", h);
    unsigned s = txLoop(buf, 64);       if (s != base && s != base + 1000000) corrupt("txLoop", s);
    if (i & 15) { int t = txMayThrow(i & 0xffff); if (t != (i & 0xffff) && t != (i & 0xffff) + 1) corrupt("txMayThrow", t); }
    else { int w = throwsWhat(-1); if (w != 1 && w != 2) corrupt("what", w); }
    return 0;
}

static void worker(int id)
{
    unsigned char buf[64]; unsigned base = 0;
    for (int i = 0; i < 64; ++i) { buf[i] = (unsigned char)(i * 7 + id); base += buf[i]; }
    volatile unsigned spin = 0;
    for (int i = 0; !stop.load(std::memory_order_relaxed); ++i)
    {
        deep([&] { return batch(i, buf, base); });
        calls.fetch_add(1, std::memory_order_relaxed);
        // most of a real thread's time is spent elsewhere
        int n = (id % 3 == 0) ? 20 : 2000;
        for (int k = 0; k < n; ++k) spin = spin + k;
        if (id % 4 == 3 && (i & 1023) == 0) usleep(200);
    }
}

static core::Status applyOnce(core::Payload const* p, std::uint32_t ms, core::Stats* st)
{
    core::Status r{};
    std::thread t([&] { r = core::apply(p, ms, st); });
    t.join();
    return r;
}

static core::Status applyRetry(core::Payload const* p, int max, int& attempts, core::Stats& last, unsigned& redirected)
{
    core::Status st = core::Status::busy;
    for (attempts = 1; attempts <= max; ++attempts)
    {
        st = applyOnce(p, 500, &last);
        redirected += last.redirected;
        if (st == core::Status::busy && attempts <= 2 && max < 400)
            printf("    busy: thread %d at image+%#lx, %ld bytes up its stack\n", last.busyThread, last.busyOffset, (long)last.busyDepth);
        if (st != core::Status::busy) break;
        usleep(500);
    }
    return st;
}

// The checks run patched code on a thread of their own, so that the main
// thread, like the threads that wait on the manager in a real server, has
// never had replaced code on its stack.
template <class F>
static auto onThread(F f)
{
    decltype(f()) r{};
    std::thread t([&] { r = deep(f); });
    t.join();
    return r;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    assert(argc == 6);
    CHECK(core::supported());
    CHECK(core::init());
    auto const im = core::image();
    printf("image base %#lx core +%#lx..+%#lx text +%#lx..+%#lx arena +%#lx..+%#lx\n", im.base,
        im.coreStart - im.base, im.coreEnd - im.base, im.textStart - im.base, im.textEnd - im.base,
        im.arenaStart - im.base, im.arenaEnd - im.base);
    auto off = [&](void* f) { return (std::uintptr_t)f - im.base; };
    printf("protoValue +%#lx txValue +%#lx rpcValue +%#lx main +%#lx\n", off((void*)&protoValue), off((void*)&txValue), off((void*)&rpcValue), off((void*)&main));
    // cmake/XahauHotPatch.cmake: region n is at origin + n * size. protocol is
    // region 2, tx region 5, rpc region 9.
    auto region = [&](void* f) { return (off(f) - 0x02000000) / 0x02000000; };
    CHECK(region((void*)&protoValue) == 2);
    CHECK(region((void*)&txValue) == 5);
    CHECK(region((void*)&rpcValue) == 9);
    CHECK(im.coreStart - im.base == 0x02000000);

    {
        SHA512_CTX h; SHA512_Init(&h); SHA512_Update(&h, "XHPI", 4);
        dl_iterate_phdr(&hashImage, &h);
        unsigned char digest[64]; SHA512_Final(digest, &h);
        std::ifstream f(argv[1], std::ios::binary); char head[40] = {}; f.read(head, 40);
        CHECK(memcmp(digest, head + 8, 32) == 0);   // runtime ImageID == hpbuild's
        printf("image id %s the one hpbuild computed from the file\n", memcmp(digest, head + 8, 32) ? "DIFFERS FROM" : "matches");
    }

    Loaded* fix1 = load(argv[1]); Loaded* fix1i = load(argv[2]); Loaded* fix2 = load(argv[3]); Loaded* fix3 = load(argv[4]);
    int const nworkers = atoi(argv[5]);

    std::vector<std::thread> ws;
    for (int i = 0; i < nworkers; ++i) ws.emplace_back(worker, i);
    // a thread blocked in read(), one asleep, one creating threads all the time
    int pfd[2]; CHECK(pipe(pfd) == 0);
    std::thread reader([&] { char c; while (read(pfd[0], &c, 1) == 1 && c != 'q') {} });
    std::thread sleeper([] { while (!stop) usleep(100000); });
    std::thread churn([] { while (!stop) { std::thread t([] { volatile int x = 0; for (int i = 0; i < 20000; ++i) x = x + i; }); t.join(); } });
    usleep(20000);

    core::Stats st; int attempts; unsigned redirected = 0;

    puts("[a] thread inside txBlocking: non-immediate apply must be refused");
    std::atomic<int> blockedResult{0};
    std::thread blocked([&] { blockedResult = txBlocking(1); });
    { std::unique_lock l(gate_m); gate_cv.wait(l, [] { return gate_inside; }); }
    CHECK(core::check(fix1->p) == core::Status::ok);
    bool allBusy = true;
    for (int i = 0; i < 20; ++i) { auto s = applyOnce(&fix1->p, 500, &st); if (s != core::Status::busy) { allBusy = false; printf("  got %s\n", core::to_string(s)); } }
    CHECK(allBusy); CHECK(core::activeSites() == 0); CHECK(onThread([&] { return txValue(1); }) == 2);
    printf("  refused 20/20, threads stopped %u, stack scanned %lu bytes, stopped %lu us\n", st.threads, st.stackBytes, st.stoppedMicros);

    puts("[b] immediate blob applies with the thread still inside");
    auto s = applyRetry(&fix1i->p, 1, attempts, st, redirected);
    printf("  %s threads %u stopped %lu us sites %u\n", core::to_string(s), st.threads, st.stoppedMicros, st.sitesWritten);
    CHECK(s == core::Status::ok); CHECK(core::activeSites() == 3);
    CHECK(onThread([&] { return txValue(1); }) == 3); CHECK(onThread([&] { return txMayThrow(5); }) == 6);
    CHECK(onThread([&] { return throwsWhat(-1); }) == 2);
    CHECK(onThread([&] { return txBlocking(1); }) == 201);
    { std::lock_guard l(gate_m); gate_open = true; } gate_cv.notify_all(); blocked.join();
    CHECK(blockedResult == 101);   // finished on the old body
    CHECK(applyOnce(&fix1->p, 500, &st) == core::Status::arenaInUse);

    puts("[c] cumulative replace under load (stack checked)");
    s = applyRetry(&fix2->p, 300, attempts, st, redirected);
    printf("  %s after %d attempt(s), threads %u, scanned %lu bytes, stopped %lu us, sites %u\n", core::to_string(s), attempts, st.threads, st.stackBytes, st.stoppedMicros, st.sitesWritten);
    CHECK(s == core::Status::ok); CHECK(core::activeSites() == 3);
    CHECK(onThread([&] { return rpcValue(1); }) == 2001); CHECK(onThread([&] { return txValue(1); }) == 4); CHECK(onThread([&] { return txBlocking(1); }) == 101);
    CHECK(onThread([&] { return throwsWhat(-1); }) == 1);

    puts("[d] replace a static function; everything else returns to the image");
    s = applyRetry(&fix3->p, 300, attempts, st, redirected);
    printf("  %s after %d attempt(s), stopped %lu us\n", core::to_string(s), attempts, st.stoppedMicros);
    CHECK(s == core::Status::ok); CHECK(core::activeSites() == 1);
    CHECK(onThread([&] { return txViaHidden(2); }) == 11); CHECK(onThread([&] { return rpcValue(1); }) == 1001); CHECK(onThread([&] { return txValue(1); }) == 2);

    puts("[e] back to the unpatched image");
    s = applyRetry(nullptr, 300, attempts, st, redirected);
    printf("  %s after %d attempt(s)\n", core::to_string(s), attempts);
    CHECK(s == core::Status::ok); CHECK(core::activeSites() == 0); CHECK(onThread([&] { return txViaHidden(2); }) == 7);

    puts("[f] a site that is not a pad is refused");
    { Loaded bad = *fix3; bad.sites[0].siteOffset += 1; bad.p.sites = bad.sites.data(); bad.p.arenaOffset += 0x100000;
      CHECK(core::check(bad.p) == core::Status::badSite); CHECK(applyOnce(&bad.p, 500, &st) == core::Status::badSite); }
    { Loaded bad = *fix3; bad.p.arenaOffset = 0x1000; CHECK(core::check(bad.p) == core::Status::badArena); }

    puts("[g] a thread that blocks every signal cannot be stopped: timeout, nothing changed");
    std::atomic<bool> deafDone{false};
    std::thread deaf([&] { sigset_t all; sigfillset(&all); pthread_sigmask(SIG_BLOCK, &all, nullptr); while (!deafDone) usleep(1000); });
    usleep(5000);
    { Loaded again = *fix3; again.p.sites = again.sites.data(); again.p.fixups = again.fixups.data(); again.p.arenaOffset += 0x200000;
      // payload is position dependent, so this copy would not run correctly; it is never applied
      s = applyOnce(&again.p, 100, &st); }
    printf("  %s after %lu us\n", core::to_string(s), st.stoppedMicros);
    CHECK(s == core::Status::timeout); CHECK(core::activeSites() == 0);
    deafDone = true; deaf.join();

    puts("[h] 150 generations applied and reverted under load (stack checked)");
    // fix2 refers to nothing outside itself, so it runs wherever it is mapped
    int busyc = 0, okc = 0; unsigned long maxStop = 0, sumStop = 0;
    for (int i = 0; i < 150; ++i)
    {
        Loaded gen = *fix2;
        gen.p.sites = gen.sites.data(); gen.p.fixups = gen.fixups.data();
        gen.p.arenaOffset = fix3->p.arenaOffset + 0x10000 * (i + 1);
        s = applyRetry(&gen.p, 400, attempts, st, redirected);
        busyc += attempts - 1; if (s == core::Status::ok) ++okc;
        if (st.stoppedMicros > maxStop) maxStop = st.stoppedMicros;
        sumStop += st.stoppedMicros;
        if (i == 75) { CHECK(onThread([&] { return rpcValue(1); }) == 2001); CHECK(onThread([&] { return txValue(1); }) == 4); }
        s = applyRetry(nullptr, 400, attempts, st, redirected);
        busyc += attempts - 1; if (s == core::Status::ok) ++okc;
        if (i == 75) { CHECK(onThread([&] { return rpcValue(1); }) == 1001); }
    }
    printf("  %d of 300 applied, %d busy retries, stop mean %lu us, longest %lu us\n", okc, busyc, sumStop / 150, maxStop);
    CHECK(okc == 300);

    stop = true; (void)!write(pfd[1], "q", 1);
    for (auto& t : ws) t.join();
    reader.join(); sleeper.join(); churn.join();
    printf("worker iterations %lu, threads moved back to a pad start %u\n", calls.load(), redirected);
    printf(fails ? "FAILED (%d)\n" : "ALL OK\n", fails);
    return fails ? 1 : 0;
}
