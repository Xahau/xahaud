//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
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

#ifndef RIPPLE_NODESTORE_HISTORYSEGMENTSTORE_H_INCLUDED
#define RIPPLE_NODESTORE_HISTORYSEGMENTSTORE_H_INCLUDED

#include <xrpld/nodestore/NodeObject.h>
#include <xrpld/nodestore/detail/FlatFile.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/utility/Journal.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ripple {
namespace NodeStore {

/** Append-only store for ledger history: headers and transaction trees.

    Objects are appended to the segment file that covers their ledger
    sequence, seg-<first>.hist covering [first, first + segment_ledgers).
    Each record carries its type, ledger sequence, hash and a checksum, so
    the in-memory hash index is rebuilt by scanning the files and a torn
    tail is detected and cut off.

    Appends are buffered in memory (and readable from there) until flush(),
    which writes each segment's buffer with one write and syncs it once.
    Expiring history unlinks whole segment files: nothing is ever copied
    or rewritten.

    At most maxOpenFiles segment files are open at once; the least recently
    used are closed (after a sync, if they need one) and reopened on use.
    The segment width is recorded in the directory and cannot change once
    history has been written.
*/
class HistorySegmentStore
{
public:
    struct Options
    {
        std::string path;
        std::uint32_t segmentLedgers = 256;
        flat::SyncMode syncMode = flat::SyncMode::data;
        /** Write buffered records out (without syncing) past this size. */
        std::size_t maxPendingBytes = std::size_t{16} << 20;
        /** Segment files kept open at once. */
        std::uint32_t maxOpenFiles = 32;
    };

    struct Stats
    {
        std::uint64_t bytesWritten = 0;
        std::uint64_t writeCalls = 0;
        std::uint64_t syncCalls = 0;
        std::uint64_t records = 0;
        std::uint64_t duplicates = 0;
        /** Appends that arrived without a ledger sequence. */
        std::uint64_t unsequenced = 0;
        std::uint64_t flushes = 0;
        std::uint64_t segmentsCreated = 0;
        std::uint64_t segmentsUnlinked = 0;
        std::uint64_t bytesUnlinked = 0;
        std::uint64_t liveSegments = 0;
        std::uint64_t indexedObjects = 0;
        std::uint64_t openFiles = 0;
        std::uint64_t allocatedBytes = 0;
    };

    HistorySegmentStore(Options options, beast::Journal journal);
    HistorySegmentStore(HistorySegmentStore const&) = delete;
    HistorySegmentStore&
    operator=(HistorySegmentStore const&) = delete;
    ~HistorySegmentStore();

    void
    open();

    /** Flush and close. */
    void
    close();

    /** Close, dropping buffered records, as a crash would. For tests. */
    void
    abandon();

    /** Append an object for ledger seq.

        seq should be the ledger the object belongs to. An object passed
        with seq 0 is kept one segment past the newest history seen (and
        counted in Stats::unsequenced), so it can never expire before the
        ledger it belongs to.

        @return false if the segment for seq already holds it.
    */
    bool
    append(
        NodeObjectType type,
        uint256 const& hash,
        Slice data,
        std::uint32_t seq);

    std::shared_ptr<NodeObject>
    fetch(uint256 const& hash) const;

    /** True if the object is stored in the segment that covers seq. */
    bool
    contains(uint256 const& hash, std::uint32_t seq) const;

    /** Write out and sync everything appended so far. */
    void
    flush();

    /** Unlink every segment whose ledgers all precede seq.

        @return The number of segment files removed.
    */
    std::size_t
    expireBefore(std::uint32_t seq);

    /** First ledger sequence of each segment, ascending. */
    std::vector<std::uint32_t>
    segments() const;

    void
    forEach(std::function<void(std::shared_ptr<NodeObject>)> const& f) const;

    std::size_t
    pendingBytes() const;

    Stats
    stats() const;

    std::uint32_t
    segmentFirst(std::uint32_t seq) const
    {
        return seq - seq % options_.segmentLedgers;
    }

    std::uint32_t
    segmentLedgers() const
    {
        return options_.segmentLedgers;
    }

    std::uint32_t
    maxOpenFiles() const
    {
        return options_.maxOpenFiles;
    }

    static constexpr std::size_t recordHeaderSize = 56;

private:
    struct Loc
    {
        std::uint64_t offset;  // of the record header
        std::uint32_t segment;
        std::uint32_t len;
    };

    struct Segment
    {
        flat::File file;
        std::uint64_t written = 0;  // bytes in the file
        std::string pending;        // appended, not yet written
        std::vector<uint256> keys;
        bool needsSync = false;
        std::uint64_t lastUse = 0;
    };

    Options const options_;
    beast::Journal const j_;
    mutable std::mutex mutex_;

    // Mutable: reads open (and evict) file handles.
    mutable std::map<std::uint32_t, Segment> segments_;
    std::unordered_map<uint256, Loc, hardened_hash<>> index_;
    std::size_t pendingBytes_ = 0;
    std::uint32_t maxSeq_ = 0;
    bool open_ = false;
    // A segment file was created since the directory was last synced.
    bool dirNeedsSync_ = false;
    mutable std::size_t openFiles_ = 0;
    mutable std::uint64_t useClock_ = 0;

    mutable flat::IoCounters io_;
    Stats counts_;

    std::string
    segmentPath(std::uint32_t first) const;

    Segment&
    segmentFor(std::uint32_t first);

    /** The segment's file, opened (closing others if needed). */
    flat::File&
    handle(std::uint32_t first, Segment& seg) const;

    /** Close least recently used files until one more may open. */
    void
    evict(std::uint32_t keep) const;

    void
    closeHandle(Segment& seg) const;

    /** Check (or record) the segment width the files were written with. */
    void
    checkLayout(std::vector<std::uint32_t> const& firsts);

    void
    scan(std::uint32_t first, Segment& seg);

    void
    writePending(std::uint32_t first, Segment& seg);

    void
    flushLocked();

    std::shared_ptr<NodeObject>
    read(Loc const& loc, uint256 const& hash) const;
};

}  // namespace NodeStore
}  // namespace ripple

#endif
