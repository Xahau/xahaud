//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 Ripple Labs Inc.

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

#ifndef RIPPLE_APP_MISC_DATABASEFLATIMP_H_INCLUDED
#define RIPPLE_APP_MISC_DATABASEFLATIMP_H_INCLUDED

#include <xrpld/nodestore/Database.h>
#include <xrpld/nodestore/detail/FlatStateStore.h>
#include <xrpld/nodestore/detail/HistorySegmentStore.h>

#include <xrpl/json/json_value.h>

#include <atomic>
#include <memory>
#include <mutex>

namespace ripple {

class Config;
class Family;
class Ledger;

namespace NodeStore {

/** Node store for [node_db] type=flat.

    State trees stay resident in memory (as with type=rwdb) and are never
    written as tree nodes. Instead the current validated state is persisted
    entry by entry in a FlatStateStore, keyed by ledger object key, by
    diffing each flushed ledger's state map against the previously flushed
    one. Ledger headers and transaction tree nodes go to an append-only
    HistorySegmentStore partitioned by ledger sequence, and online_delete
    expires history by unlinking whole segment files.

    On startup the state map of the last flushed ledger is rebuilt from the
    flat store and checked against that ledger's account hash.
*/
class DatabaseFlatImp : public Database
{
public:
    static constexpr auto JournalName = "NodeStore";

    struct Stats
    {
        FlatStateStore::Stats state;
        HistorySegmentStore::Stats history;
        std::uint64_t stateNodesDropped = 0;
        std::uint64_t stateFlushes = 0;
        std::uint64_t fullReloads = 0;
        std::uint64_t entriesWritten = 0;
        std::uint64_t entriesErased = 0;
        std::uint32_t lastFlushedSeq = 0;
    };

    DatabaseFlatImp(
        Scheduler& scheduler,
        int readThreads,
        Section const& config,
        beast::Journal j);

    ~DatabaseFlatImp() override;

    std::string
    getName() const override;

    void
    importDatabase(Database& source) override;

    std::int32_t
    getWriteLoad() const override;

    void
    store(
        NodeObjectType type,
        Blob&& data,
        uint256 const& hash,
        std::uint32_t ledgerSeq) override;

    bool
    isSameDB(std::uint32_t, std::uint32_t) override
    {
        return true;
    }

    void
    sync() override;

    bool
    storeLedger(std::shared_ptr<Ledger const> const& srcLedger) override;

    void
    sweep() override
    {
    }

    /** Persist the newest noted ledger and flush history.

        Called once validation producers have stopped, so a restart
        resumes from the last validated ledger.
    */
    void
    stop() override;

    /** Remember a validated ledger as the next one to persist.

        Cheap and never blocked by a flush in progress.
    */
    void
    noteValidated(std::shared_ptr<Ledger const> const& ledger);

    /** noteValidated, then flush if flush_ledgers have passed. */
    void
    onLedgerValidated(std::shared_ptr<Ledger const> const& ledger);

    /** Persist the last noted ledger: history first, then state.

        @return true if anything was written.
    */
    bool
    flush();

    /** Unlink history segments wholly before seq (never the segment of
        the last flushed ledger).

        @return The number of segment files removed.
    */
    std::size_t
    expireHistory(std::uint32_t seq);

    /** Rebuild the last flushed ledger from disk.

        The state map is built from the flat store and must hash to the
        header's account hash; the transaction map is read from history.
        The result becomes the base that later flushes diff against.

        @return nullptr if there is no persisted ledger or it fails checks
                (stateStore().committedSeq() tells the two apart).
    */
    std::shared_ptr<Ledger>
    rebuildLedger(Config const& config, Family& family);

    Stats
    stats() const;

    Json::Value
    getJson() const;

    FlatStateStore&
    stateStore()
    {
        return state_;
    }

    HistorySegmentStore&
    historyStore()
    {
        return history_;
    }

    std::uint32_t
    flushLedgers() const
    {
        return flushLedgers_;
    }

private:
    std::string const path_;
    std::uint32_t const flushLedgers_;
    FlatStateStore state_;
    HistorySegmentStore history_;

    std::mutex mutable flushMutex_;
    // Guards pending_ alone, so noting a ledger never waits for a flush.
    // Taken after flushMutex_ when both are held.
    std::mutex mutable pendingMutex_;
    std::shared_ptr<Ledger const> pending_;
    // A failed recovery of state_ must be retried before the next write.
    bool stateNeedsRecovery_ = false;
    std::shared_ptr<Ledger const> base_;
    std::uint32_t lastFlushedSeq_ = 0;

    std::atomic<std::uint64_t> stateNodesDropped_{0};
    std::uint64_t stateFlushes_ = 0;
    std::uint64_t fullReloads_ = 0;
    std::uint64_t entriesWritten_ = 0;
    std::uint64_t entriesErased_ = 0;

    std::shared_ptr<NodeObject>
    fetchNodeObject(
        uint256 const& hash,
        std::uint32_t,
        FetchReport& fetchReport,
        bool duplicate) override;

    void
    for_each(std::function<void(std::shared_ptr<NodeObject>)> f) override;

    void
    storeLedgerHistory(Ledger const& ledger);

    /** Return the state store to a usable state after a failed flush. */
    void
    recoverState(bool bulk);
};

}  // namespace NodeStore
}  // namespace ripple

#endif
