//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
    Copyright (c) 2026 XRPL-Labs

    Permission to use, copy, modify, and/or distribute this software for any
    purpose  with  or without fee is hereby granted, provided that the above
    copyright notice and this permission notice appear in all copies.

    THE  SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
    WITH  REGARD  TO  THIS  SOFTWARE  INCLUDING  ALL  IMPLIED  WARRANTIES  OF
    MERCHANTABILITY  AND  FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
    ANY  SPECIAL ,  DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
    WHATSOEVER  RESULTING  FROM  LOSS  OF USE, DATA OR PROFITS, WHETHER IN AN
    ACTION  OF  CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
    OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
*/
//==============================================================================

// This file is compiled into its own region of the image (see
// cmake/XahauHotPatch.cmake) with no patch pads, no stack protector and no
// builtin expansion. Everything marked HP_WINDOW runs while every other
// thread of the process is stopped, possibly holding any lock, and on pages
// that are not being rewritten. Such code must not call anything outside
// this file: not libc, not the C++ runtime, not an inline function from a
// header that the compiler might emit out of line. It issues system calls
// directly and uses the compiler's atomic builtins.

#include <xrpld/app/misc/HotPatchCore.h>

namespace ripple {
namespace hotpatch {
namespace core {

char const*
to_string(Status s) noexcept
{
    switch (s)
    {
        case Status::ok:
            return "ok";
        case Status::unsupported:
            return "unsupported";
        case Status::badArena:
            return "payload does not fit in the arena";
        case Status::arenaInUse:
            return "payload overlaps one already mapped";
        case Status::badSite:
            return "site is not a patch pad";
        case Status::busy:
            return "busy";
        case Status::timeout:
            return "threads could not be stopped";
        case Status::sysError:
            return "system call failed";
    }
    return "unknown";
}

}  // namespace core
}  // namespace hotpatch
}  // namespace ripple

#if !XAHAU_HOTPATCH

namespace ripple {
namespace hotpatch {
namespace core {

bool
supported() noexcept
{
    return false;
}

bool
init() noexcept
{
    return false;
}

Image
image() noexcept
{
    return {};
}

std::size_t
activeSites() noexcept
{
    return 0;
}

Status
check(Payload const&) noexcept
{
    return Status::unsupported;
}

Status
apply(Payload const*, std::uint32_t, Stats* stats) noexcept
{
    if (stats)
        *stats = {};
    return Status::unsupported;
}

}  // namespace core
}  // namespace hotpatch
}  // namespace ripple

#else  // XAHAU_HOTPATCH

#if !defined(__linux__) || !defined(__x86_64__)
#error "The hot patch core is x86-64 Linux only."
#endif

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/membarrier.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>

// Defined by the linker and by cmake/hotpatch.lds.in.
extern "C" {
extern char __ehdr_start[] __attribute__((visibility("hidden")));
extern char __hp_core_start[] __attribute__((visibility("hidden")));
extern char __hp_core_end[] __attribute__((visibility("hidden")));
extern char __hp_text_start[] __attribute__((visibility("hidden")));
extern char __hp_text_end[] __attribute__((visibility("hidden")));
extern char __hp_arena_start[] __attribute__((visibility("hidden")));
extern char __hp_arena_end[] __attribute__((visibility("hidden")));

// libgcc: make the unwinder aware of code that is not part of any loaded
// object. The argument is a zero terminated .eh_frame.
void
__register_frame(void*);
void
__deregister_frame(void*);
}

// No function in this file has a patch pad, whatever the command line says.
#define HP_FN __attribute__((patchable_function_entry(0)))

// Marks code that runs inside the window. See the top of this file.
#define HP_WINDOW HP_FN __attribute__((noinline))

namespace ripple {
namespace hotpatch {
namespace core {

namespace {

constexpr std::size_t maxThreads = 4096;

// Payloads this process can map before it has to be restarted to take
// another. Nothing is ever unmapped, so this bounds a table, not memory.
constexpr std::size_t maxGenerations = 256;

// Never examine more than this much of one thread's stack.
constexpr std::uintptr_t scanCap = 64u * 1024 * 1024;

constexpr std::uintptr_t pageMask = 4095;

struct Site
{
    std::uintptr_t addr;
    std::uint32_t funcSize;
    // what the pad held in the unpatched image
    std::uint8_t saved[siteBytes];
    // what this blob wants it to hold
    std::uint8_t jump[siteBytes];
};

struct Range
{
    std::uintptr_t lo;
    std::uintptr_t hi;
};

struct Slot
{
    int tid;
    ucontext_t* uc;
    std::uintptr_t rsp;
    std::uintptr_t limit;
};

Image g_image;
int g_signal = 0;

// 1 while an apply() or check() is running.
int g_lock = 0;

// The sites of the blob this process is running, ascending.
Site g_active[maxSites];
std::size_t g_activeCount = 0;

// The sites of the blob being applied, ascending.
Site g_next[maxSites];
std::size_t g_nextCount = 0;

// Instructions of the blob this process is running: [lo, hi).
Range g_payload{0, 0};

// Every payload this process has mapped: [lo, hi).
Range g_mapped[maxGenerations];
std::size_t g_mappedCount = 0;

// Code that must not be in use for the apply in progress. A thread must not
// be executing in [lo, hi), nor hold a return address in (lo, hi].
Range g_forbidden[maxSites + 1];
std::size_t g_forbiddenCount = 0;

// One per stopped thread. The entry at index maxThreads is the caller's.
Slot g_slots[maxThreads + 1];
int g_slotCount = 0;
int g_overflow = 0;

int g_signalled[maxThreads];
std::size_t g_signalledCount = 0;

// Stop generation, and the last generation released. Handlers park while
// their generation is unreleased.
std::uint32_t g_gen = 0;
std::uint32_t g_releasedGen = 0;

// Bumped by every handler as it parks.
std::uint32_t g_parked = 0;

char g_buf[32768];

//------------------------------------------------------------------------------
//
// System calls, issued directly.
//

HP_FN inline long
sys6(long n, long a, long b, long c, long d, long e, long f) noexcept
{
    long ret;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile(
        "syscall"
        : "=a"(ret)
        : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory");
    return ret;
}

HP_FN inline long
sys3(long n, long a, long b, long c) noexcept
{
    return sys6(n, a, b, c, 0, 0, 0);
}

HP_FN inline void
futexWait(std::uint32_t* word, std::uint32_t seen, long timeoutNs) noexcept
{
    struct timespec ts;
    ts.tv_sec = timeoutNs / 1000000000L;
    ts.tv_nsec = timeoutNs % 1000000000L;
    sys6(
        SYS_futex,
        reinterpret_cast<long>(word),
        FUTEX_WAIT | FUTEX_PRIVATE_FLAG,
        static_cast<long>(seen),
        timeoutNs > 0 ? reinterpret_cast<long>(&ts) : 0,
        0,
        0);
}

HP_FN inline void
futexWakeAll(std::uint32_t* word) noexcept
{
    sys6(
        SYS_futex,
        reinterpret_cast<long>(word),
        FUTEX_WAKE | FUTEX_PRIVATE_FLAG,
        INT_MAX,
        0,
        0,
        0);
}

HP_FN inline std::uint64_t
nowNs() noexcept
{
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    sys3(SYS_clock_gettime, CLOCK_MONOTONIC, reinterpret_cast<long>(&ts), 0);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ULL +
        static_cast<std::uint64_t>(ts.tv_nsec);
}

HP_FN inline void
copyBytes(std::uint8_t* to, std::uint8_t const* from, std::size_t n) noexcept
{
    // Deliberately not memcpy. The volatile keeps the compiler from turning
    // the loop back into a call.
    std::uint8_t volatile* out = to;
    for (std::size_t i = 0; i < n; ++i)
        out[i] = from[i];
}

//------------------------------------------------------------------------------
//
// Stopping the world.
//

// Runs in every thread but the caller's.
HP_WINDOW void
parkHandler(int, siginfo_t*, void* context) noexcept
{
    std::uint32_t const gen = __atomic_load_n(&g_gen, __ATOMIC_SEQ_CST);

    // A signal from a stop that has already been released.
    if (__atomic_load_n(&g_releasedGen, __ATOMIC_SEQ_CST) == gen)
        return;

    int const i = __atomic_fetch_add(&g_slotCount, 1, __ATOMIC_SEQ_CST);
    if (i >= static_cast<int>(maxThreads))
    {
        __atomic_store_n(&g_overflow, 1, __ATOMIC_SEQ_CST);
    }
    else
    {
        auto const uc = static_cast<ucontext_t*>(context);
        g_slots[i].uc = uc;
        g_slots[i].rsp =
            static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]);
        g_slots[i].limit = 0;
        // Written last: a slot is valid once its tid is.
        __atomic_store_n(
            &g_slots[i].tid,
            static_cast<int>(sys3(SYS_gettid, 0, 0, 0)),
            __ATOMIC_SEQ_CST);
    }

    __atomic_fetch_add(&g_parked, 1, __ATOMIC_SEQ_CST);
    futexWakeAll(&g_parked);

    for (;;)
    {
        std::uint32_t const released =
            __atomic_load_n(&g_releasedGen, __ATOMIC_SEQ_CST);
        if (released == gen)
            break;
        futexWait(&g_releasedGen, released, 0);
    }

    // Returning restores the context the kernel saved, including any change
    // the caller made to the saved instruction pointer.
}

HP_WINDOW bool
isParked(int tid) noexcept
{
    int n = __atomic_load_n(&g_slotCount, __ATOMIC_SEQ_CST);
    if (n > static_cast<int>(maxThreads))
        n = static_cast<int>(maxThreads);
    for (int i = 0; i < n; ++i)
        if (__atomic_load_n(&g_slots[i].tid, __ATOMIC_SEQ_CST) == tid)
            return true;
    return false;
}

HP_WINDOW bool
wasSignalled(int tid) noexcept
{
    for (std::size_t i = 0; i < g_signalledCount; ++i)
        if (g_signalled[i] == tid)
            return true;
    return false;
}

// Signal every thread not yet signalled. Returns -1 on error, otherwise the
// number of threads newly signalled.
HP_WINDOW int
signalNewThreads(int pid, int self) noexcept
{
    static char const path[] = "/proc/self/task";
    long const fd = sys3(
        SYS_open,
        reinterpret_cast<long>(path),
        O_RDONLY | O_DIRECTORY | O_CLOEXEC,
        0);
    if (fd < 0)
        return -1;

    int fresh = 0;
    bool failed = false;

    for (;;)
    {
        long const n = sys3(
            SYS_getdents64, fd, reinterpret_cast<long>(g_buf), sizeof(g_buf));
        if (n < 0)
            failed = true;
        if (n <= 0)
            break;

        for (long pos = 0; pos < n;)
        {
            // struct linux_dirent64: ino(8) off(8) reclen(2) type(1) name
            unsigned short reclen;
            copyBytes(
                reinterpret_cast<std::uint8_t*>(&reclen),
                reinterpret_cast<std::uint8_t const*>(g_buf + pos + 16),
                sizeof(reclen));
            char const* name = g_buf + pos + 19;
            pos += reclen;

            int tid = 0;
            bool numeric = *name != 0;
            for (char const* c = name; *c; ++c)
            {
                if (*c < '0' || *c > '9')
                {
                    numeric = false;
                    break;
                }
                tid = tid * 10 + (*c - '0');
            }

            if (!numeric || tid == self || wasSignalled(tid))
                continue;

            if (g_signalledCount == maxThreads)
            {
                failed = true;
                break;
            }

            if (sys3(SYS_tgkill, pid, tid, g_signal) == 0)
            {
                g_signalled[g_signalledCount++] = tid;
                ++fresh;
            }
        }

        if (failed)
            break;
    }

    sys3(SYS_close, fd, 0, 0);
    return failed ? -1 : fresh;
}

// Stop every other thread of the process. On failure the caller must still
// call releaseWorld().
HP_WINDOW bool
stopWorld(std::uint64_t deadlineNs) noexcept
{
    int const pid = static_cast<int>(sys3(SYS_getpid, 0, 0, 0));
    int const self = static_cast<int>(sys3(SYS_gettid, 0, 0, 0));

    g_signalledCount = 0;
    __atomic_store_n(&g_overflow, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_slotCount, 0, __ATOMIC_SEQ_CST);
    for (std::size_t i = 0; i < maxThreads; ++i)
        __atomic_store_n(&g_slots[i].tid, 0, __ATOMIC_SEQ_CST);

    // From here on handlers park.
    __atomic_add_fetch(&g_gen, 1, __ATOMIC_SEQ_CST);

    for (;;)
    {
        std::uint32_t const seen = __atomic_load_n(&g_parked, __ATOMIC_SEQ_CST);

        int const fresh = signalNewThreads(pid, self);
        if (fresh < 0)
            return false;

        bool all = true;
        for (std::size_t i = 0; i < g_signalledCount;)
        {
            int const tid = g_signalled[i];
            if (isParked(tid))
            {
                ++i;
            }
            else if (sys3(SYS_tgkill, pid, tid, 0) == -ESRCH)
            {
                // It exited before the signal reached it. Forget it, so
                // that a new thread reusing the id is signalled.
                g_signalled[i] = g_signalled[--g_signalledCount];
            }
            else
            {
                all = false;
                ++i;
            }
        }

        if (__atomic_load_n(&g_overflow, __ATOMIC_SEQ_CST))
            return false;

        // Only a running thread can start another, so once a pass finds
        // every thread parked and none new, there are no others.
        if (all && fresh == 0)
            return true;

        if (nowNs() > deadlineNs)
            return false;

        if (!all)
            futexWait(&g_parked, seen, 1000000);
    }
}

HP_WINDOW void
releaseWorld() noexcept
{
    __atomic_store_n(
        &g_releasedGen,
        __atomic_load_n(&g_gen, __ATOMIC_SEQ_CST),
        __ATOMIC_SEQ_CST);
    futexWakeAll(&g_releasedGen);
}

//------------------------------------------------------------------------------
//
// Deciding whether replaced code is in use.
//

HP_WINDOW void
limitSlot(Slot& s, std::uintptr_t lo, std::uintptr_t hi) noexcept
{
    if (s.tid == 0 || s.rsp < lo || s.rsp >= hi)
        return;
    s.limit = (hi - s.rsp > scanCap) ? s.rsp + scanCap : hi;
}

// Every slot whose stack pointer is in the run [lo, hi) gets its scan limit.
HP_WINDOW void
limitSlots(std::uintptr_t lo, std::uintptr_t hi, int slots) noexcept
{
    if (hi <= lo)
        return;
    for (int i = 0; i < slots; ++i)
        limitSlot(g_slots[i], lo, hi);
    limitSlot(g_slots[maxThreads], lo, hi);
}

// Find where each stopped thread's stack ends: the end of the run of
// contiguous private, anonymous, read-write mappings its stack pointer is
// in. Only such memory is ever examined, so the scan cannot fault on a
// truncated file mapping that happens to follow a stack.
HP_WINDOW bool
findStackLimits(int slots) noexcept
{
    static char const path[] = "/proc/self/maps";
    long const fd =
        sys3(SYS_open, reinterpret_cast<long>(path), O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0)
        return false;

    // One line: "start-end perms offset dev inode path"
    int field = 0;
    bool inField = false;
    bool dash = false;
    int perm = 0;
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    bool readable = false;
    bool writable = false;
    bool hasInode = false;

    std::uintptr_t runLo = 0;
    std::uintptr_t runHi = 0;
    bool ok = true;

    for (;;)
    {
        long const n =
            sys3(SYS_read, fd, reinterpret_cast<long>(g_buf), sizeof(g_buf));
        if (n < 0)
            ok = false;
        if (n <= 0)
            break;

        for (long i = 0; i < n; ++i)
        {
            char const c = g_buf[i];

            if (c == '\n')
            {
                bool const usable = readable && writable && !hasInode;
                if (usable && runHi != 0 && start == runHi)
                {
                    runHi = end;
                }
                else
                {
                    limitSlots(runLo, runHi, slots);
                    runLo = usable ? start : 0;
                    runHi = usable ? end : 0;
                }

                field = 0;
                inField = dash = false;
                perm = 0;
                start = end = 0;
                readable = writable = hasInode = false;
                continue;
            }

            if (c == ' ')
            {
                if (inField)
                    ++field;
                inField = false;
                continue;
            }

            inField = true;

            if (field == 0)
            {
                int digit = -1;
                if (c >= '0' && c <= '9')
                    digit = c - '0';
                else if (c >= 'a' && c <= 'f')
                    digit = c - 'a' + 10;

                if (digit < 0)
                    dash = true;
                else if (dash)
                    end = (end << 4) | static_cast<unsigned>(digit);
                else
                    start = (start << 4) | static_cast<unsigned>(digit);
            }
            else if (field == 1)
            {
                if (perm == 0)
                    readable = (c == 'r');
                else if (perm == 1)
                    writable = (c == 'w');
                ++perm;
            }
            else if (field == 4)
            {
                if (c != '0')
                    hasInode = true;
            }
        }
    }

    limitSlots(runLo, runHi, slots);
    sys3(SYS_close, fd, 0, 0);
    return ok;
}

// A return address is the address after a call instruction, so it is never
// the first byte of a range and may be the byte after its last. An
// instruction pointer is the other way around. Telling them apart matters:
// the address of a payload, or of a function, is an ordinary pointer that
// turns up on stacks for reasons that have nothing to do with being inside
// it.
HP_WINDOW bool
isForbidden(std::uintptr_t w, bool isIP) noexcept
{
    for (std::size_t i = 0; i < g_forbiddenCount; ++i)
    {
        Range const& r = g_forbidden[i];
        if (isIP ? (w >= r.lo && w < r.hi) : (w > r.lo && w <= r.hi))
            return true;
    }
    return false;
}

HP_WINDOW bool
inImage(std::uintptr_t w) noexcept
{
    return (w - g_image.textStart < g_image.textEnd - g_image.textStart) ||
        (w - g_image.arenaStart < g_image.arenaEnd - g_image.arenaStart);
}

// Whether the thread in slot `s` is clear of forbidden code.
HP_WINDOW bool
slotIsClear(Slot const& s, bool checkIP, Stats& stats) noexcept
{
    if (checkIP)
    {
        auto const ip =
            static_cast<std::uintptr_t>(s.uc->uc_mcontext.gregs[REG_RIP]);
        if (inImage(ip) && isForbidden(ip, true))
        {
            stats.busyOffset = ip - g_image.base;
            stats.busyThread = s.tid;
            stats.busyDepth = -1;
            return false;
        }
    }

    // A stack we cannot bound is a stack we cannot clear.
    if (s.limit == 0)
    {
        stats.busyThread = s.tid;
        return false;
    }

    std::uintptr_t const from = s.rsp & ~std::uintptr_t{7};
    for (std::uintptr_t p = from; p + 8 <= s.limit; p += 8)
    {
        std::uintptr_t const w = *reinterpret_cast<std::uintptr_t const*>(p);
        if (inImage(w) && isForbidden(w, false))
        {
            stats.busyOffset = w - g_image.base;
            stats.busyThread = s.tid;
            stats.busyDepth = static_cast<std::int64_t>(p - s.rsp);
            return false;
        }
    }
    stats.stackBytes += s.limit - from;
    return true;
}

// Whether every stopped thread, and the caller, is neither executing nor
// going to return into forbidden code. Every word of every stack is taken
// to be a possible return address.
HP_WINDOW bool
worldIsClear(int slots, Stats& stats) noexcept
{
    if (g_forbiddenCount == 0)
        return true;

    if (!findStackLimits(slots))
        return false;

    for (int i = 0; i < slots; ++i)
        if (g_slots[i].tid != 0 && !slotIsClear(g_slots[i], true, stats))
            return false;

    return slotIsClear(g_slots[maxThreads], false, stats);
}

// The site in the ascending array `sites` whose pad `ip` is in, or nullptr.
HP_WINDOW Site const*
siteAt(Site const* sites, std::size_t count, std::uintptr_t ip) noexcept
{
    std::size_t lo = 0;
    std::size_t hi = count;
    while (lo < hi)
    {
        std::size_t const mid = lo + (hi - lo) / 2;
        if (sites[mid].addr <= ip)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0)
        return nullptr;
    Site const* s = &sites[lo - 1];
    return (ip - s->addr < siteBytes) ? s : nullptr;
}

// A thread stopped part way through a pad that is about to be rewritten has
// run nothing of its function yet. Put it back at the start of the pad.
//
// The address just past the pad is not treated this way: it can be the head
// of a loop, reached with the function's arguments already consumed.
HP_WINDOW void
rewindThreads(int slots, Stats& stats) noexcept
{
    for (int i = 0; i < slots; ++i)
    {
        if (g_slots[i].tid == 0)
            continue;

        auto& rip = g_slots[i].uc->uc_mcontext.gregs[REG_RIP];
        auto const ip = static_cast<std::uintptr_t>(rip);
        if (!inImage(ip))
            continue;

        Site const* s = siteAt(g_active, g_activeCount, ip);
        if (!s)
            s = siteAt(g_next, g_nextCount, ip);
        if (s && s->addr != ip)
        {
            rip = static_cast<greg_t>(s->addr);
            ++stats.redirected;
        }
    }
}

//------------------------------------------------------------------------------
//
// Rewriting the pads.
//

// Change the protection of the pages under the first `count` pads. Returns
// how many were changed before a failure.
HP_WINDOW std::size_t
protectSites(Site const* sites, std::size_t count, int prot) noexcept
{
    for (std::size_t i = 0; i < count; ++i)
    {
        std::uintptr_t const lo = sites[i].addr & ~pageMask;
        std::uintptr_t const hi =
            (sites[i].addr + siteBytes + pageMask) & ~pageMask;
        if (sys3(
                SYS_mprotect,
                static_cast<long>(lo),
                static_cast<long>(hi - lo),
                prot) != 0)
            return i;
    }
    return count;
}

HP_WINDOW void
protectOrDie(Site const* sites, std::size_t count) noexcept
{
    // The pages were executable a moment ago and nothing about the mapping
    // has changed. If this fails there is no state to return to.
    if (protectSites(sites, count, PROT_READ | PROT_EXEC) != count)
        __builtin_trap();
}

// Return the active pads to the unpatched image, then write the next blob's
// jumps, and make the next blob the active one.
HP_WINDOW bool
rewritePads(Stats& stats) noexcept
{
    // Every page is made writable before any byte is written, so that a
    // failure here leaves the text exactly as it was. While a page is
    // writable it is not executable: the only code running is in the core's
    // own pages.
    std::size_t done =
        protectSites(g_active, g_activeCount, PROT_READ | PROT_WRITE);
    if (done != g_activeCount)
    {
        protectOrDie(g_active, done);
        return false;
    }

    done = protectSites(g_next, g_nextCount, PROT_READ | PROT_WRITE);
    if (done != g_nextCount)
    {
        protectOrDie(g_next, done);
        protectOrDie(g_active, g_activeCount);
        return false;
    }

    for (std::size_t i = 0; i < g_activeCount; ++i)
        copyBytes(
            reinterpret_cast<std::uint8_t*>(g_active[i].addr),
            g_active[i].saved,
            siteBytes);

    for (std::size_t i = 0; i < g_nextCount; ++i)
        copyBytes(
            reinterpret_cast<std::uint8_t*>(g_next[i].addr),
            g_next[i].jump,
            siteBytes);

    protectOrDie(g_active, g_activeCount);
    protectOrDie(g_next, g_nextCount);

    stats.sitesWritten =
        static_cast<std::uint32_t>(g_activeCount + g_nextCount);

    copyBytes(
        reinterpret_cast<std::uint8_t*>(g_active),
        reinterpret_cast<std::uint8_t const*>(g_next),
        g_nextCount * sizeof(Site));
    g_activeCount = g_nextCount;

    // Every stopped thread goes back to user mode through an IRET, which
    // serialises its core. This covers cores that were mid speculation.
    sys3(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0);
    return true;
}

// Everything that happens while the other threads are stopped.
HP_WINDOW Status
window(std::uint32_t stopTimeoutMs, Stats& stats) noexcept
{
    std::uint64_t const started = nowNs();
    Status result = Status::ok;

    if (!stopWorld(started + std::uint64_t{stopTimeoutMs} * 1000000ULL))
    {
        result = Status::timeout;
    }
    else
    {
        int slots = __atomic_load_n(&g_slotCount, __ATOMIC_SEQ_CST);
        if (slots > static_cast<int>(maxThreads))
            slots = static_cast<int>(maxThreads);
        stats.threads = static_cast<std::uint32_t>(g_signalledCount);

        // The caller's own stack is examined like any other.
        Slot& me = g_slots[maxThreads];
        me.tid = -1;
        me.uc = nullptr;
        me.rsp = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
        me.limit = 0;

        if (!worldIsClear(slots, stats))
        {
            result = Status::busy;
        }
        else
        {
            rewindThreads(slots, stats);
            if (!rewritePads(stats))
                result = Status::sysError;
        }
    }

    releaseWorld();
    stats.stoppedMicros = (nowNs() - started) / 1000;
    return result;
}

//------------------------------------------------------------------------------
//
// Outside the window. From here on ordinary rules apply.
//

HP_FN bool
overlaps(Range const& r, std::uintptr_t lo, std::uintptr_t hi) noexcept
{
    return lo < r.hi && r.lo < hi;
}

HP_FN Site const*
activeSite(std::uintptr_t addr) noexcept
{
    Site const* s = siteAt(g_active, g_activeCount, addr);
    return (s && s->addr == addr) ? s : nullptr;
}

// Check `payload` against this image and turn its sites into g_next.
HP_FN Status
prepare(Payload const* payload) noexcept
{
    g_nextCount = 0;
    if (!payload)
        return Status::ok;

    auto const& h = *payload;
    if (h.siteCount > maxSites || h.arenaOffset > maxImageSpan ||
        h.mem() > maxImageSpan || h.textSize > h.codeSize)
        return Status::badArena;

    std::uintptr_t const lo = g_image.base + h.arenaOffset;
    std::uintptr_t const hi = lo + h.mem();

    if (h.mem() != 0)
    {
        if (lo < g_image.arenaStart || hi > g_image.arenaEnd)
            return Status::badArena;

        for (std::size_t i = 0; i < g_mappedCount; ++i)
            if (overlaps(g_mapped[i], lo, hi))
                return Status::arenaInUse;

        if (g_mappedCount == maxGenerations)
            return Status::arenaInUse;
    }

    static std::uint8_t const pad[siteBytes] = {0x90, 0x90, 0x90, 0x90, 0x90};

    for (std::size_t i = 0; i < h.siteCount; ++i)
    {
        PayloadSite const& bs = h.sites[i];
        if (bs.siteOffset > maxImageSpan || bs.funcSize > maxImageSpan ||
            bs.target >= h.textSize)
            return Status::badSite;

        Site& s = g_next[i];
        s.addr = g_image.base + bs.siteOffset;
        s.funcSize = bs.funcSize;

        if (s.addr < g_image.textStart || s.addr + s.funcSize > g_image.textEnd)
            return Status::badSite;

        if (Site const* a = activeSite(s.addr))
        {
            std::memcpy(s.saved, a->saved, siteBytes);
        }
        else
        {
            // Anything but a pad here means the blob was not built against
            // this image, whatever its header says.
            if (std::memcmp(
                    reinterpret_cast<void const*>(s.addr), pad, siteBytes) != 0)
                return Status::badSite;
            std::memcpy(s.saved, pad, siteBytes);
        }

        // jmp rel32. Every image relative address is below 2 GiB, so the
        // displacement fits.
        std::int64_t const rel = static_cast<std::int64_t>(lo + bs.target) -
            static_cast<std::int64_t>(s.addr + siteBytes);
        auto const rel32 = static_cast<std::int32_t>(rel);
        s.jump[0] = 0xE9;
        std::memcpy(s.jump + 1, &rel32, 4);
    }

    g_nextCount = h.siteCount;
    return Status::ok;
}

HP_FN void
reserve(std::uintptr_t lo, std::size_t size) noexcept
{
    ::mmap(
        reinterpret_cast<void*>(lo),
        size,
        PROT_NONE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
        -1,
        0);
}

// Map the payload where it was linked to run.
HP_FN bool
stage(Payload const& h) noexcept
{
    std::size_t const mem = h.mem();
    if (mem == 0)
        return true;

    auto const at =
        reinterpret_cast<std::uint8_t*>(g_image.base + h.arenaOffset);

    if (::mmap(
            at,
            mem,
            PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
            -1,
            0) != at)
        return false;

    if (h.codeSize != 0)
        std::memcpy(at, h.code, h.codeSize);
    if (h.dataSize != 0)
        std::memcpy(at + h.dataOffset(), h.data, h.dataSize);

    for (std::size_t i = 0; i < h.fixupCount; ++i)
    {
        // checkBlob keeps every fixup inside the code or the data
        if (std::uint64_t{h.fixups[i]} + 8 > mem)
            continue;

        std::uint64_t v;
        std::uint8_t* const slot = at + h.fixups[i];
        std::memcpy(&v, slot, 8);
        v += g_image.base;
        std::memcpy(slot, &v, 8);
    }

    if (h.codeSize != 0 &&
        ::mprotect(at, h.dataOffset(), PROT_READ | PROT_EXEC) != 0)
    {
        reserve(g_image.base + h.arenaOffset, mem);
        return false;
    }

    // Exceptions must be able to unwind through the new code. Registering
    // it before any thread can reach it is harmless.
    if (h.ehFrameOffset != noEhFrame)
        __register_frame(at + h.ehFrameOffset);

    return true;
}

HP_FN void
unstage(Payload const& h) noexcept
{
    std::size_t const mem = h.mem();
    if (mem == 0)
        return;

    std::uintptr_t const at = g_image.base + h.arenaOffset;
    if (h.ehFrameOffset != noEhFrame)
        __deregister_frame(reinterpret_cast<void*>(at + h.ehFrameOffset));
    reserve(at, mem);
}

// The code that must not be in use when the pads change.
HP_FN void
setForbidden(Payload const* payload) noexcept
{
    g_forbiddenCount = 0;
    if (payload && payload->immediate)
        return;

    // The blob being replaced, whole.
    if (g_payload.hi > g_payload.lo)
        g_forbidden[g_forbiddenCount++] = g_payload;

    // The image's own body of each function that is about to be redirected
    // and is not already. The pad itself is not forbidden: see
    // rewindThreads.
    for (std::size_t i = 0; i < g_nextCount; ++i)
    {
        Site const& s = g_next[i];
        if (activeSite(s.addr) || s.funcSize <= siteBytes)
            continue;
        g_forbidden[g_forbiddenCount++] =
            Range{s.addr + siteBytes, s.addr + s.funcSize};
    }
}

HP_FN bool
doInit() noexcept
{
    Image im;
    im.base = reinterpret_cast<std::uintptr_t>(__ehdr_start);
    im.coreStart = reinterpret_cast<std::uintptr_t>(__hp_core_start);
    im.coreEnd = reinterpret_cast<std::uintptr_t>(__hp_core_end);
    im.textStart = reinterpret_cast<std::uintptr_t>(__hp_text_start);
    im.textEnd = reinterpret_cast<std::uintptr_t>(__hp_text_end);
    im.arenaStart = reinterpret_cast<std::uintptr_t>(__hp_arena_start);
    im.arenaEnd = reinterpret_cast<std::uintptr_t>(__hp_arena_end);

    // The layout the rest of this file relies on.
    auto const handler = reinterpret_cast<std::uintptr_t>(&parkHandler);
    bool const sane = im.base != 0 && im.coreStart < im.coreEnd &&
        (im.coreStart & pageMask) == 0 && (im.coreEnd & pageMask) == 0 &&
        handler >= im.coreStart && handler < im.coreEnd &&
        im.coreEnd <= im.textStart && im.textStart < im.textEnd &&
        im.textEnd <= im.arenaStart && im.arenaStart < im.arenaEnd &&
        (im.arenaStart & pageMask) == 0 && (im.arenaEnd & pageMask) == 0 &&
        im.arenaEnd - im.base <= maxImageSpan;
    if (!sane)
        return false;

    // The arena is part of the image's bss so that nothing else can be
    // mapped there. Hand its memory back and keep only the addresses.
    if (::mmap(
            reinterpret_cast<void*>(im.arenaStart),
            im.arenaEnd - im.arenaStart,
            PROT_NONE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE,
            -1,
            0) != reinterpret_cast<void*>(im.arenaStart))
        return false;

    // Take a real time signal nobody else is using.
    int chosen = 0;
    for (int sig = SIGRTMIN + 5; sig <= SIGRTMAX; ++sig)
    {
        struct sigaction old;
        if (::sigaction(sig, nullptr, &old) != 0)
            continue;
        if ((old.sa_flags & SA_SIGINFO) || old.sa_handler != SIG_DFL)
            continue;

        struct sigaction sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = &parkHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        ::sigfillset(&sa.sa_mask);
        if (::sigaction(sig, &sa, nullptr) == 0)
        {
            chosen = sig;
            break;
        }
    }
    if (!chosen)
        return false;

    // Best effort. Absent on kernels before 4.16.
    sys3(
        SYS_membarrier,
        MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE,
        0,
        0);

    g_signal = chosen;
    g_image = im;
    return true;
}

struct Lock
{
    bool const held;

    HP_FN
    Lock() noexcept
        : held(__atomic_exchange_n(&g_lock, 1, __ATOMIC_SEQ_CST) == 0)
    {
    }

    HP_FN ~Lock()
    {
        if (held)
            __atomic_store_n(&g_lock, 0, __ATOMIC_SEQ_CST);
    }
};

}  // namespace

HP_FN bool
supported() noexcept
{
    return true;
}

HP_FN bool
init() noexcept
{
    static bool const ok = doInit();
    return ok;
}

HP_FN Image
image() noexcept
{
    return init() ? g_image : Image{};
}

HP_FN std::size_t
activeSites() noexcept
{
    return __atomic_load_n(&g_activeCount, __ATOMIC_SEQ_CST);
}

HP_FN Status
check(Payload const& payload) noexcept
{
    if (!init())
        return Status::unsupported;

    Lock const lock;
    if (!lock.held)
        return Status::busy;

    Status const result = prepare(&payload);
    g_nextCount = 0;
    return result;
}

HP_FN Status
apply(
    Payload const* payload,
    std::uint32_t stopTimeoutMs,
    Stats* stats) noexcept
{
    Stats local;
    Stats& st = stats ? *stats : local;
    st = {};

    if (!init())
        return Status::unsupported;

    Lock const lock;
    if (!lock.held)
        return Status::busy;

    if (Status const result = prepare(payload); result != Status::ok)
        return result;

    if (payload && !stage(*payload))
        return Status::sysError;

    setForbidden(payload);

    Status const result = window(stopTimeoutMs, st);

    if (result != Status::ok)
    {
        if (payload)
            unstage(*payload);
        g_nextCount = 0;
        return result;
    }

    g_payload = Range{0, 0};
    if (payload && payload->mem() != 0)
    {
        std::uintptr_t const lo = g_image.base + payload->arenaOffset;
        g_payload = Range{lo, lo + payload->textSize};
        g_mapped[g_mappedCount++] = Range{lo, lo + payload->mem()};
    }

    return Status::ok;
}

}  // namespace core
}  // namespace hotpatch
}  // namespace ripple

#endif  // XAHAU_HOTPATCH
