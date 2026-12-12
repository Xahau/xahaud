//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2015 Ripple Labs Inc.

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

#ifndef RIPPLE_SHAMAP_LARGELEAFSTORE_H_INCLUDED
#define RIPPLE_SHAMAP_LARGELEAFSTORE_H_INCLUDED

#include <xrpl/basics/BasicConfig.h>
#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/utility/Journal.h>

#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace ripple {

class SHAMapTreeNode;

/** Node-local home for SHAMap leaves larger than SHAMap::residentLeafBytes.

    Such leaves (in practice the 46.7 KB post-quantum key records,
    ltPUBLIC_KEY / sfPQPublicKey) are not kept attached to their parent
    inner node once they can be read back. This class holds the two
    things that make that cheap and, with [node_db] type=rwdb, possible:

    - A bounded hot-key cache: the most recently used large leaves, by
      hash, least recently used dropped first. It keeps the keys of
      active signers in memory so that consensus does not wait on a disk
      read for them, while bounding what large leaves can cost in memory
      to about hotKeys * 47 KB. [node_db] hot_key_cache, default 10000
      (about 470 MB); 0 turns it off.

    - A spill file, for a node whose node store keeps nothing
      ([node_db] type=rwdb, Family::isNullBackend()). A large leaf is
      written here before it is let go, and read back from here. The file
      lives only as long as the process: it is unlinked as soon as it is
      opened, as rwdb keeps nothing across restarts either. Entries are
      never removed, so the file grows with each distinct version of a
      large leaf the node writes or reads while it runs.

    Thread safe.
*/
class LargeLeafStore
{
public:
    static constexpr std::size_t defaultHotKeys = 10000;
    static constexpr std::size_t maxHotKeys = 10'000'000;
    static constexpr char const* spillFileName = "large_leaves.spill";

    struct Setup
    {
        /** Entries in the hot-key cache; 0 turns it off. */
        std::size_t hotKeys = defaultHotKeys;
        /** Directory for the spill file; empty for none. */
        std::string spillDir;
    };

    /** Read [node_db]:

        hot_key_cache          entries in the hot-key cache (default 10000,
                               0 turns it off)
        large_leaf_spill_path  directory for the spill file (rwdb only;
                               default: [node_db] path, else
                               [database_path]; none if neither is set)

        Throws std::runtime_error on a value that is not a number or is
        larger than maxHotKeys.
    */
    static Setup
    setup(
        Section const& nodeDb,
        std::string const& databasePath,
        bool nullBackend);

    LargeLeafStore(Setup const& setup, beast::Journal j);
    ~LargeLeafStore();

    LargeLeafStore(LargeLeafStore const&) = delete;
    LargeLeafStore&
    operator=(LargeLeafStore const&) = delete;

    //--- hot-key cache -------------------------------------------------------

    /** The cached leaf with this hash, or null. A hit makes it the most
        recently used. */
    std::shared_ptr<SHAMapTreeNode>
    hot(uint256 const& hash);

    /** Make `node` the most recently used entry for `hash`, dropping the
        least recently used beyond the limit. Does nothing when the cache is
        off. */
    void
    remember(uint256 const& hash, std::shared_ptr<SHAMapTreeNode> node);

    std::size_t
    hotCapacity() const
    {
        return hotKeys_;
    }

    std::size_t
    hotSize() const;

    //--- spill file ----------------------------------------------------------

    /** True when the spill file is open. */
    bool
    canSpill() const
    {
        return fd_ >= 0;
    }

    /** True when an entry for `hash` is in the spill file. */
    bool
    spilled(uint256 const& hash) const;

    /** Write `data` (a node serialized with its prefix) under `hash`.
        True if it is in the file afterwards. */
    bool
    spill(uint256 const& hash, Slice data);

    /** The data written under `hash`, if any. */
    std::optional<Blob>
    readSpill(uint256 const& hash) const;

    struct Stats
    {
        std::uint64_t hotHits = 0;
        std::uint64_t hotMisses = 0;
        std::uint64_t hotEvictions = 0;
        std::uint64_t spillWrites = 0;
        std::uint64_t spillReads = 0;
        std::uint64_t spillBytes = 0;
    };

    Stats
    stats() const;

private:
    using Entry = std::pair<uint256, std::shared_ptr<SHAMapTreeNode>>;

    struct Extent
    {
        std::uint64_t offset;
        std::uint32_t size;
    };

    std::size_t const hotKeys_;
    beast::Journal const j_;

    mutable std::mutex hotMutex_;
    std::list<Entry> lru_;
    std::unordered_map<uint256, std::list<Entry>::iterator, hardened_hash<>>
        hotIndex_;

    int fd_ = -1;
    mutable std::mutex spillMutex_;
    std::uint64_t end_ = 0;
    std::unordered_map<uint256, Extent, hardened_hash<>> spillIndex_;

    mutable Stats stats_;
};

}  // namespace ripple

#endif
