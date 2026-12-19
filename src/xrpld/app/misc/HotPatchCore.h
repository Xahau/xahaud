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

#ifndef RIPPLE_APP_MISC_HOTPATCHCORE_H_INCLUDED
#define RIPPLE_APP_MISC_HOTPATCHCORE_H_INCLUDED

// The core is compiled into its own region of the image. This header and
// HotPatchCore.cpp include nothing but the C and system headers, so that no
// inline function from anywhere else is emitted there.
#include <cstddef>
#include <cstdint>

namespace ripple {
namespace hotpatch {

/** The part of xahaud that rewrites xahaud.

    The core redirects functions of the running process to replacement code
    carried by a blob (see xrpl/protocol/HotPatch.h, and toPayload() in
    HotPatchManager.cpp, which turns a checked blob into the Payload the
    core takes). It only works in a
    binary linked with the hot patch layout (cmake -Dhotpatch=ON, x86-64
    Linux): supported() is false everywhere else, and every other function
    then reports Status::unsupported.

    How a function is redirected
    ----------------------------
    Every patchable function starts with a five byte pad of NOPs. Applying a
    blob maps its payload into the arena, a reserved range at the end of the
    image, and overwrites the pad of each function it replaces with a jump to
    the replacement. The body of the old function is left where it is, and
    nothing the core maps is ever unmapped: code that is still running
    somewhere stays valid.

    A blob is cumulative. Applying one first undoes whatever the previous one
    redirected, so the process always runs the image plus exactly one blob.

    How it is made safe
    -------------------
    The pads are written with every other thread stopped. The core signals
    each thread and parks it in a handler, then looks at where each one was
    interrupted:

      - A thread stopped inside a pad that is about to change is moved back
        to the start of the pad. Nothing of the function has run yet.

      - Unless the payload is flagged immediate, the patch is only applied
        if no thread is executing, or will return into, code that is being
        replaced. This is decided conservatively: every word of every
        thread's stack is treated as a possible return address. A hit means
        Status::busy, and nothing is changed.

        Conservative means it errs towards busy. A return address left
        behind in a slot that a later, shallower call never overwrote still
        counts, for as long as the thread stays where it is. Functions close
        to the top of a thread's call chain are the ones this happens to.
        Call apply() from a thread that runs no patchable code of its own.

    The stack of a suspended coroutine belongs to no thread and is not
    examined. A coroutine suspended inside a replaced function finishes on
    the old code.

    Between stopping the threads and releasing them the core calls nothing
    outside this translation unit and takes no lock: a stopped thread may
    hold any lock, including malloc's.

    Threads that keep the core's signal blocked cannot be stopped. apply()
    then gives up with Status::timeout.
*/
namespace core {

/** Bytes of a patch site. Equal to hotpatch::siteBytes. */
std::size_t constexpr siteBytes = 5;

/** Most sites in a payload. Equal to hotpatch::maxSites. */
std::size_t constexpr maxSites = 4096;

/** No image relative address may exceed this. Equal to
    hotpatch::maxImageSpan. */
std::uint64_t constexpr maxImageSpan = 0x7FFF0000;

/** Payload::ehFrameOffset when there is no .eh_frame. */
std::uint32_t constexpr noEhFrame = 0xFFFFFFFF;

/** One function to redirect. */
struct PayloadSite
{
    /** Image relative address of the function's pad. */
    std::uint64_t siteOffset;
    /** Bytes from the start of the pad to the end of the function. */
    std::uint32_t funcSize;
    /** Payload relative offset of the replacement function. */
    std::uint32_t target;
};

/** A blob, decoded.

    Everything the pointers refer to must outlive the call it is passed to.
    The core trusts that the blob this was made from passed
    hotpatch::checkBlob() for this process's ImageID: sites ascend and do
    not overlap, every offset is in range.
*/
struct Payload
{
    /** Skip the stack check. */
    bool immediate = false;
    /** Image relative address the payload is mapped at. */
    std::uint64_t arenaOffset = 0;
    std::uint32_t codeSize = 0;
    /** Bytes at the start of the code that are instructions. */
    std::uint32_t textSize = 0;
    std::uint32_t dataSize = 0;
    std::uint32_t bssSize = 0;
    /** Payload relative offset of a zero terminated .eh_frame. */
    std::uint32_t ehFrameOffset = noEhFrame;

    std::uint8_t const* code = nullptr;
    std::uint8_t const* data = nullptr;

    PayloadSite const* sites = nullptr;
    std::size_t siteCount = 0;

    /** Payload relative offsets of the 8 byte slots to add the image base
        to. */
    std::uint32_t const* fixups = nullptr;
    std::size_t fixupCount = 0;

    /** Payload relative offset of the data section. */
    std::uint64_t
    dataOffset() const noexcept
    {
        return (std::uint64_t{codeSize} + 4095) & ~std::uint64_t{4095};
    }

    /** Bytes of memory the payload occupies. */
    std::uint64_t
    mem() const noexcept
    {
        return dataOffset() + dataSize + bssSize;
    }
};

enum class Status {
    ok = 0,
    /** Not a hot patch build, or init() failed. */
    unsupported,
    /** The payload does not fit in the arena. */
    badArena,
    /** The payload overlaps one this process has already mapped. It can
        still be applied by a freshly started process. */
    arenaInUse,
    /** A site is outside the patchable text or is not a pad. */
    badSite,
    /** Replaced code is in use, or another apply is running. Try again. */
    busy,
    /** The other threads could not all be stopped in time. */
    timeout,
    /** A system call failed. */
    sysError,
};

char const*
to_string(Status s) noexcept;

/** Where the pieces of this process's image are. Absolute addresses. */
struct Image
{
    std::uintptr_t base = 0;
    /** Patchable text. */
    std::uintptr_t textStart = 0;
    std::uintptr_t textEnd = 0;
    /** The core itself. Never patchable. */
    std::uintptr_t coreStart = 0;
    std::uintptr_t coreEnd = 0;
    std::uintptr_t arenaStart = 0;
    std::uintptr_t arenaEnd = 0;
};

/** What the last apply() did. */
struct Stats
{
    /** Threads stopped, not counting the caller. */
    std::uint32_t threads = 0;
    /** Threads moved back to the start of a pad. */
    std::uint32_t redirected = 0;
    /** Bytes of stack examined. */
    std::uint64_t stackBytes = 0;
    /** Microseconds the other threads were stopped for. */
    std::uint64_t stoppedMicros = 0;
    /** Sites written, counting those returned to their pad. */
    std::uint32_t sitesWritten = 0;
    /** On Status::busy: the image relative address, inside replaced code,
        that a thread was executing or had on its stack. Zero if the apply
        was refused because a thread's stack could not be bounded, or
        another apply was running.

        Image relative on purpose. This struct usually lives on a stack, and
        the absolute address stored there would be found by the next apply
        and taken for a return address.
    */
    std::uint64_t busyOffset = 0;
    /** On Status::busy: the thread that address belongs to. */
    int busyThread = 0;
    /** On Status::busy: how far above the thread's stack pointer the
        address was found, or -1 if the thread was executing there. */
    std::int64_t busyDepth = 0;
};

/** Whether this binary was linked with the hot patch layout. */
bool
supported() noexcept;

/** Prepare the core. Idempotent and thread safe.

    Releases the arena's memory back to the system, installs the signal
    handler used to stop threads, and checks the layout. Call it once early,
    before the ImageID is computed.

    @return false if this is not a hot patch build or the layout is unusable
*/
bool
init() noexcept;

/** The layout of this process's image. Zeroes before init(). */
Image
image() noexcept;

/** The number of functions currently redirected. */
std::size_t
activeSites() noexcept;

/** Check that `payload` could be applied to this process, without applying
    it. */
Status
check(Payload const& payload) noexcept;

/** Make `payload` the one blob this process runs.

    Passing nullptr returns the process to the unpatched image.

    On any result other than Status::ok nothing has changed.

    @param stopTimeoutMs how long to wait for the other threads to stop
    @param stats if not null, filled in whatever the result
*/
Status
apply(
    Payload const* payload,
    std::uint32_t stopTimeoutMs = 500,
    Stats* stats = nullptr) noexcept;

}  // namespace core
}  // namespace hotpatch
}  // namespace ripple

#endif
