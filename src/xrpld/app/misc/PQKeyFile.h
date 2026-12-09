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

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/utility/Journal.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ripple {

/** A file of recently used post-quantum public keys (featurePQSignatures).

    The second-level cache behind the expanded keys held in memory. A bound
    key is 46 KB of ledger state, and state that has been read stays in
    memory. Most keys are used rarely, so the node keeps the ones it has
    used lately here, on local storage, and reads the ledger object only for
    a key that is not here either:

        memory (expanded, a few hundred keys)
          -> this file (compressed, tens of thousands)
            -> the ledger

    It is a cache and nothing else. Entries are addressed by the fingerprint
    of the key (pq::keyHash) and every read is checked against it, so
    whatever is wrong with the file (a torn write after a crash, a stale
    index, bit rot, another process's file) is a miss, never a wrong key.
    Nothing is synced, and deleting the file costs only the misses that
    refill it.

    Layout: a header, an index of `slots` entries (fingerprint, length), and
    `slots` fixed-size data slots. The index is loaded into memory when the
    file is opened. A full file replaces the entry the clock hand finds that
    has not been read since the hand last passed.

    Thread safe. If the file cannot be opened or an I/O call fails, the
    object turns itself off: get() misses and put() does nothing.
*/
class PQKeyFile
{
public:
    /// Bytes reserved for each key. The largest key that fits is this size.
    static constexpr std::uint32_t slotBytes = 49152;

    struct Stats
    {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t writes = 0;
        std::uint64_t evictions = 0;
        /// entries whose bytes did not hash to their fingerprint
        std::uint64_t rejected = 0;
    };

    /** Open, or create, the file at `path` with room for `slots` keys. An
        existing file with another geometry or an unknown header is
        replaced. */
    PQKeyFile(std::string const& path, std::uint32_t slots, beast::Journal j);

    ~PQKeyFile();

    PQKeyFile(PQKeyFile const&) = delete;
    PQKeyFile&
    operator=(PQKeyFile const&) = delete;

    bool
    isOpen() const;

    /** The key with this fingerprint, if the file holds it. The bytes
        returned have been hashed and do have this fingerprint. */
    std::optional<Blob>
    get(uint256 const& hash);

    /** Remember `key` under `hash`, which the caller asserts is its
        fingerprint. Already present: marked as recently used. */
    void
    put(uint256 const& hash, Slice const& key);

    std::uint32_t
    slots() const
    {
        return slotCount_;
    }

    /// Number of keys currently held
    std::uint32_t
    size() const;

    Stats
    stats() const;

    std::string const&
    path() const
    {
        return path_;
    }

private:
    struct Slot
    {
        uint256 hash;
        std::uint32_t length = 0;  // 0: empty
        bool referenced = false;
    };

    void
    fail(char const* what);

    bool
    create();

    bool
    load();

    bool
    writeIndexEntry(std::uint32_t slot);

    std::uint64_t
    dataOffset(std::uint32_t slot) const;

    std::string const path_;
    std::uint32_t const slotCount_;
    beast::Journal const j_;

    mutable std::mutex mutex_;
    int fd_ = -1;
    std::vector<Slot> slots_;
    std::unordered_map<uint256, std::uint32_t, hardened_hash<>> index_;
    std::uint32_t hand_ = 0;
    Stats stats_;
};

}  // namespace ripple

#endif
