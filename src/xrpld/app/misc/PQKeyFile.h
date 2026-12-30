//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
    Copyright (c) 2026 XRPL Labs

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

#ifndef RIPPLE_APP_MISC_PQKEYFILE_H_INCLUDED
#define RIPPLE_APP_MISC_PQKEYFILE_H_INCLUDED

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/utility/Journal.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ripple {

/** A memory-mapped file of expanded post-quantum public keys
    (featurePQSignatures).

    A bound key is 46 KB in the ledger and 321 KB in the form verification
    needs, and expanding one takes three times as long as using it. This
    file keeps the keys a node has used lately already expanded, on local
    storage, mapped into the process:

        verification  ->  a pointer into this file  ->  the ledger

    A hit is a pointer straight into the mapping. Nothing is copied or
    expanded, and the operating system's page cache decides which keys are
    actually in memory: the ones in use stay resident, the rest cost
    nothing but disk, and come back with a page fault. Only a key that is
    not in the file at all is read from the ledger and expanded.

    Entries are addressed by the fingerprint of the key (pq::keyHash) and
    all have the same size, fixed when the file is created.

    What a caller gets (Data) holds its slot in place: a slot is not given
    to another key while anyone holds a pointer into it. That matters for
    more than tidiness. If a slot could change under a reader, a signature
    being checked against one key could end up checked against another.

    It is a cache and nothing else, and it is not trusted blindly:

      - Each entry has a checksum, of its bytes under its fingerprint (an
        expanded key cannot itself be checked against the fingerprint it is
        filed under). It is checked the first time the entry is
        used in the life of the process, so whatever a crash left behind is
        found before it is used, and again by intact() whenever a
        verification against the entry fails, so damage can never turn a
        good signature into a bad one. That second check is of the bytes
        the verification read, through the pointer it still holds, not of
        whatever is filed under the fingerprint by then.
      - Writes go through pwrite(), not through the mapping, so a full disk
        is an error this class handles (it turns itself off) and not a
        fault. The mapping is read-only.
      - Nothing is synced. Deleting the file while the server is stopped
        costs only the misses that refill it.
      - One process at a time. The index is held in memory, so two
        processes writing one file would each give away slots the other
        believes it knows the contents of. The file is locked (flock) for
        as long as it is open, and a second opener gets a file that is off.

    Reading through a mapping does have one failure that cannot be handled:
    if the file is truncated by something else while the server runs, or
    the device returns a read error, the process is sent SIGBUS. Do not
    truncate it under a running server.

    Layout: a header, an index of `slots` entries (fingerprint, checksum),
    and `slots` data slots. The index is held in memory. A full file
    replaces the entry the clock hand finds that has not been read since
    the hand last passed and that nobody holds.

    Thread safe. Linux and macOS.
*/
class PQKeyFile : public std::enable_shared_from_this<PQKeyFile>
{
public:
    /// `entryBytes()` bytes in the mapping, held in place while this lives
    using Data = std::shared_ptr<std::uint8_t const[]>;

    struct Stats
    {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t writes = 0;
        std::uint64_t evictions = 0;
        /// entries whose bytes did not match their checksum
        std::uint64_t rejected = 0;
    };

    /** Open, or create, the file at `path` with room for `slots` entries of
        `entryBytes` each. An existing file with another geometry or an
        unknown header is replaced. Always returns an object; isOpen() says
        whether it is usable. It is not if the file is already open, in
        this process or another.

        `j` is used while opening only. The file can outlive whoever opened
        it (it is shared by the process, and every Data keeps it alive), so
        a failure later on is reported to the process's debug log. */
    static std::shared_ptr<PQKeyFile>
    open(
        std::string const& path,
        std::uint32_t slots,
        std::uint32_t entryBytes,
        beast::Journal j);

    ~PQKeyFile();

    PQKeyFile(PQKeyFile const&) = delete;
    PQKeyFile&
    operator=(PQKeyFile const&) = delete;

    bool
    isOpen() const;

    /// The entry filed under this fingerprint, or nullptr
    Data
    get(uint256 const& hash);

    /** File `entryBytes()` bytes at `data` under `hash` and return the
        file's copy. Already there: that one is returned. nullptr if the
        file is off, or every slot is held. */
    Data
    put(uint256 const& hash, std::uint8_t const* data);

    /** Is the entry filed under this fingerprint what was stored? True if
        it is, and also if there is no such entry. A damaged entry is
        discarded and the answer is false.

        This is about the entry the file holds now. It is not what to ask
        after a verification has failed: by then the entry that was used
        may have been discarded, or replaced by a sound copy in another
        slot, and the answer would be "nothing is wrong". Ask about the
        bytes that were used, below. */
    bool
    intact(uint256 const& hash);

    /** Are the bytes at `data`, which the caller got from get() or put()
        under this fingerprint and still holds, what was stored?

        True if they are, and also if `data` does not point into this file
        (a key expanded on the heap is not this file's to vouch for, and
        nothing here can have damaged it). False if the bytes no longer
        match the checksum they were filed with; the entry is then
        discarded if the file still has it in that slot.

        Unlike intact(hash) the answer does not depend on what has happened
        to the index since: a held slot is never given to another key, and
        keeps the fingerprint and checksum it was filed with, whether or
        not the entry has been discarded or the file turned off. This is
        what a failed verification must ask (pq::KeyRecheck). */
    bool
    intact(uint256 const& hash, std::uint8_t const* data);

    std::uint32_t
    slots() const
    {
        return slotCount_;
    }

    std::uint32_t
    entryBytes() const
    {
        return entryBytes_;
    }

    /// Bytes of file each slot takes (the entry, rounded up to 4 KiB)
    static std::uint64_t
    slotStride(std::uint32_t entryBytes);

    /// Number of entries currently held
    std::uint32_t
    size() const;

    Stats
    stats() const;

    std::string const&
    path() const
    {
        return path_;
    }

    /// Offset in the file of the first data slot. For tests.
    std::uint64_t
    dataStart() const;

private:
    struct Slot
    {
        uint256 hash;
        std::uint64_t checksum = 0;
        std::uint32_t pins = 0;
        bool used = false;
        bool referenced = false;
        bool verified = false;  // checksum checked by this process
    };

    PQKeyFile(
        std::string const& path,
        std::uint32_t slots,
        std::uint32_t entryBytes);

    void
    init(beast::Journal j);

    void
    fail(char const* what, beast::Journal j);

    // fail(), reported to the debug log: for use after init()
    void
    fail(char const* what);

    bool
    create();

    bool
    load();

    bool
    writeIndexEntry(std::uint32_t slot);

    std::uint8_t const*
    slotData(std::uint32_t slot) const;

    Data
    lease(std::uint32_t slot);

    void
    unpin(std::uint32_t slot);

    /** Tell the kernel nobody here needs the pages of `slot` now: drop them
        from this process's mapping. They stay in the page cache, which the
        kernel reclaims as it needs, so a key used again soon does not go to
        disk. Called without the lock when the last pin on a slot goes. The
        mapping is read-only and shared, so this frees memory only: a reader
        that pins the slot again faults the same bytes back in. */
    void
    release(std::uint32_t slot) const;

    /** Ask the kernel to write back, and not keep cached, the `bytes` just
        written at `offset`. Pages still dirty or mapped are kept. */
    void
    dropCached(std::uint64_t offset, std::uint64_t bytes) const;

    void
    discard(std::uint32_t slot, uint256 const& hash);

    std::string const path_;
    std::uint32_t const slotCount_;
    std::uint32_t const entryBytes_;

    mutable std::mutex mutex_;
    int fd_ = -1;
    bool usable_ = false;
    std::uint8_t const* map_ = nullptr;
    std::uint64_t mapBytes_ = 0;
    std::vector<Slot> slots_;
    std::unordered_map<uint256, std::uint32_t, hardened_hash<>> index_;
    std::uint32_t hand_ = 0;
    Stats stats_;
};

}  // namespace ripple

#endif
