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

#ifndef RIPPLE_NODESTORE_FLATSTATESTORE_H_INCLUDED
#define RIPPLE_NODESTORE_FLATSTATESTORE_H_INCLUDED

#include <xrpld/nodestore/detail/FlatFile.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/utility/Journal.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ripple {
namespace NodeStore {

/** A flat, mutable key/value store holding one ledger's state entries.

    Entries are keyed by their 256-bit ledger object key and hold the
    serialized SLE. There is exactly one version of each entry: an update
    overwrites the previous one and a delete removes it, so nothing ever
    has to be rotated or garbage collected by copying.

    Layout (all in one directory):

      slab-<size>.dat   Fixed-size slots of one size class each. An entry
                        lives in the smallest class it fits in, so an update
                        that does not change class is written in place. A
                        slot starts with a header (key, length, sequence,
                        checksum) so the index can be rebuilt by a scan.
      state.wal         Redo log. Each commit is one record holding every
                        put and erase that moves the store from one ledger
                        to the next, plus that ledger's header. It is
                        appended and synced before any slot is touched.
      state.meta        Checkpoint: the ledger sequence and header the slab
                        files are known to hold durably. Replaced by rename.

    A commit costs one append and one sync of the redo log; the slot writes
    that follow are not synced. Every checkpoint_commits commits (or when
    the redo log grows past its limit) the slab files are synced, the
    checkpoint is rewritten and the log is truncated. Recovery first syncs
    the log (a crash may have left a complete record that was never
    synced), then scans the slabs and replays the log records newer than
    the checkpoint, which
    repairs any slot torn by a crash, so the store always reopens holding
    exactly the state of the last commit whose log record is complete.

    The index (key to slot) and the free slot lists live in memory only.
*/
class FlatStateStore
{
public:
    struct Options
    {
        std::string path;
        flat::SyncMode syncMode = flat::SyncMode::data;
        /** Commits between checkpoints. 1 checkpoints every commit. */
        std::uint32_t checkpointCommits = 16;
        /** Checkpoint early once the redo log reaches this size. */
        std::uint64_t walMaxBytes = std::uint64_t{256} << 20;
        /** For tests: called with the store's mutex held at named points
            of open() ("open.walSynced" before the slabs are scanned,
            "open.replayed" after the redo log is applied and before the
            checkpoint). It may throw to simulate a crash at that point;
            it must not call back into the store. */
        std::function<void(char const*)> testHook;
    };

    /** One change. data must stay valid until commit returns. */
    struct Op
    {
        uint256 key;
        Slice data;
        bool erase = false;
    };

    struct Stats
    {
        std::uint64_t slabBytesWritten = 0;
        std::uint64_t walBytesWritten = 0;
        std::uint64_t metaBytesWritten = 0;
        std::uint64_t writeCalls = 0;
        std::uint64_t syncCalls = 0;
        /** Syncs of the redo log alone (included in syncCalls). */
        std::uint64_t walSyncCalls = 0;
        std::uint64_t commits = 0;
        std::uint64_t bulkLoads = 0;
        std::uint64_t checkpoints = 0;
        std::uint64_t inPlaceWrites = 0;
        std::uint64_t relocations = 0;
        std::uint64_t inserts = 0;
        std::uint64_t erases = 0;
        std::uint64_t walRecordsReplayed = 0;
        std::uint64_t liveObjects = 0;
        std::uint64_t liveBytes = 0;
        std::uint64_t allocatedBytes = 0;

        std::uint64_t
        bytesWritten() const
        {
            return slabBytesWritten + walBytesWritten + metaBytesWritten;
        }
    };

    FlatStateStore(Options options, beast::Journal journal);
    FlatStateStore(FlatStateStore const&) = delete;
    FlatStateStore&
    operator=(FlatStateStore const&) = delete;
    ~FlatStateStore();

    /** Open (creating if needed), rebuild the index and recover.

        Throws, leaving every file in place, if an existing checkpoint
        cannot be read.
    */
    void
    open();

    /** Checkpoint if needed and close. */
    void
    close();

    /** Close without checkpointing, as a crash would. For tests. */
    void
    abandon();

    /** Atomically move the store to the state of ledger seq. */
    void
    commit(std::vector<Op> const& ops, std::uint32_t seq, Slice header);

    /** Replace the whole contents, without logging every entry.

        Every entry put until endBulk() belongs to ledger seq. An empty
        store is loaded in place. A store that holds a ledger keeps it
        until the replacement, built and synced in a sibling directory,
        is published by endBulk(): a failure or crash before then leaves
        the previous ledger in place, and abortBulk() discards the partial
        load so a new one can start.
    */
    void
    beginBulk(std::uint32_t seq);

    void
    bulkPut(uint256 const& key, Slice data);

    void
    endBulk(Slice header);

    /** Discard an unfinished bulk load. */
    void
    abortBulk();

    /** Reopen from disk after a failed commit, discarding memory state.

        A commit that fails after its redo log append leaves the slots,
        the index and the log possibly disagreeing; the store refuses
        further commits until this rebuilds it by scan and replay.
    */
    void
    recover();

    /** True after a failure that requires recover(), including a failed
        open or recover() itself. */
    bool
    faulted() const;

    /** Sync the slabs, write the checkpoint and truncate the redo log. */
    void
    checkpoint();

    /** Remove every entry and file. */
    void
    clear();

    /** Sequence of the ledger the store holds, if it holds one. */
    std::optional<std::uint32_t>
    committedSeq() const;

    /** Serialized header (with hash) of the ledger the store holds. */
    Blob
    committedHeader() const;

    std::size_t
    size() const;

    bool
    fetch(uint256 const& key, Blob& out) const;

    /** Visit every entry, reading the slab files sequentially.

        f runs with the store's mutex held: it must not call back into
        the store (any public member locks the same mutex). The Slice
        points into a scan buffer that is reused for the next entry, so
        copy whatever must outlive the call.
    */
    void
    forEach(std::function<void(uint256 const&, Slice)> const& f) const;

    Stats
    stats() const;

    std::string const&
    path() const
    {
        return options_.path;
    }

    /** Slot sizes, smallest first. */
    static std::vector<std::uint32_t> const&
    sizeClasses();

    /** Bytes of slot header in front of every entry. */
    static constexpr std::size_t slotHeaderSize = 56;

private:
    struct Loc
    {
        std::uint32_t slot;
        std::uint32_t len;
        std::uint32_t seq;
        std::uint8_t cls;
    };

    struct Slab
    {
        flat::File file;
        std::uint32_t slotSize = 0;
        std::uint32_t highWater = 0;
        std::vector<std::uint32_t> free;
        bool dirty = false;
    };

    Options const options_;
    beast::Journal const j_;
    mutable std::mutex mutex_;

    std::vector<Slab> slabs_;
    std::unordered_map<uint256, Loc, hardened_hash<>> index_;
    flat::File wal_;
    std::uint64_t walSize_ = 0;
    std::uint32_t commitsSinceCheckpoint_ = 0;
    bool open_ = false;
    bool bulk_ = false;
    bool faulted_ = false;
    std::uint32_t bulkSeq_ = 0;
    // The replacement being built by a bulk load over a committed ledger.
    std::unique_ptr<FlatStateStore> staging_;

    std::optional<std::uint32_t> committedSeq_;
    Blob header_;
    std::optional<std::uint32_t> checkpointSeq_;

    std::uint64_t liveBytes_ = 0;

    flat::IoCounters slabIo_;
    flat::IoCounters walIo_;
    flat::IoCounters metaIo_;
    Stats counts_;

    std::string
    file(std::string const& name) const;

    std::string
    siblingPath(char const* suffix) const;

    std::string
    parentDir() const;

    Slab&
    slab(std::uint8_t cls);

    static std::optional<std::uint8_t>
    classFor(std::size_t len);

    std::uint32_t
    allocate(std::uint8_t cls);

    void
    writeSlot(
        std::uint8_t cls,
        std::uint32_t slot,
        uint256 const& key,
        Slice data,
        std::uint32_t seq);

    void
    freeSlot(std::uint8_t cls, std::uint32_t slot);

    void
    put(uint256 const& key, Slice data, std::uint32_t seq);

    void
    erase(uint256 const& key);

    void
    scanSlabs();

    void
    replayWal();

    bool
    readMeta();

    void
    writeMeta();

    void
    checkpointLocked();

    void
    clearLocked();

    void
    openLocked();

    void
    abortBulkLocked();

    void
    publishStagingLocked();

    void
    recoverSwap();

    void
    closeFiles();
};

}  // namespace NodeStore
}  // namespace ripple

#endif
