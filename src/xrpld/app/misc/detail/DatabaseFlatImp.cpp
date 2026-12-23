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

#include <xrpld/app/misc/detail/DatabaseFlatImp.h>

#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/core/Config.h>
#include <xrpld/shamap/Family.h>
#include <xrpld/shamap/SHAMap.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/LedgerHeader.h>
#include <xrpl/protocol/Serializer.h>

#include <boost/filesystem.hpp>

#include <chrono>
#include <limits>

namespace ripple {
namespace NodeStore {

namespace {

std::string
requirePath(Section const& config)
{
    auto const path = get(config, "path");
    if (path.empty())
        Throw<std::runtime_error>("[node_db] type=flat requires a path");
    return path;
}

FlatStateStore::Options
stateOptions(Section const& config, std::string const& path)
{
    FlatStateStore::Options o;
    o.path = (boost::filesystem::path(path) / "state").string();
    o.syncMode = flat::parseSyncMode(get(config, "sync_mode"));
    o.checkpointCommits =
        get<std::uint32_t>(config, "checkpoint_flushes", o.checkpointCommits);
    auto const walMaxMb = get<std::uint64_t>(config, "wal_max_mb", 256);
    if (walMaxMb == 0)
        Throw<std::runtime_error>("wal_max_mb must be at least 1");
    if (walMaxMb > (std::numeric_limits<std::uint64_t>::max() >> 20))
        Throw<std::runtime_error>("wal_max_mb is too large");
    o.walMaxBytes = walMaxMb << 20;
    return o;
}

HistorySegmentStore::Options
historyOptions(Section const& config, std::string const& path)
{
    HistorySegmentStore::Options o;
    o.path = (boost::filesystem::path(path) / "history").string();
    o.syncMode = flat::parseSyncMode(get(config, "sync_mode"));
    o.segmentLedgers =
        get<std::uint32_t>(config, "segment_ledgers", o.segmentLedgers);
    return o;
}

std::uint32_t
flushLedgersFrom(Section const& config)
{
    auto const n = get<std::uint32_t>(config, "flush_ledgers", 16);
    if (n == 0)
        Throw<std::runtime_error>("flush_ledgers must be at least 1");
    return n;
}

}  // namespace

DatabaseFlatImp::DatabaseFlatImp(
    Scheduler& scheduler,
    int readThreads,
    Section const& config,
    beast::Journal j)
    : Database(scheduler, readThreads, config, j)
    , path_(requirePath(config))
    , flushLedgers_(flushLedgersFrom(config))
    , state_(stateOptions(config, path_), j)
    , history_(historyOptions(config, path_), j)
{
    state_.open();
    history_.open();
    // One file per state slab class (opened as used), the redo log and a
    // checkpoint being written, and the history files (bounded).
    fdRequired_ = static_cast<int>(
        FlatStateStore::sizeClasses().size() + 2 + history_.maxOpenFiles());
}

DatabaseFlatImp::~DatabaseFlatImp()
{
    // Reader threads may still be fetching: stop them before closing.
    Database::stop();
    try
    {
        history_.close();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat node store history close: " << e.what();
    }
    try
    {
        state_.close();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat node store state close: " << e.what();
    }
}

std::string
DatabaseFlatImp::getName() const
{
    return path_;
}

void
DatabaseFlatImp::importDatabase(Database&)
{
    Throw<std::runtime_error>(
        "import is not supported by [node_db] type=flat: it keeps no tree "
        "nodes, so start it from the network or a ledger instead");
}

std::int32_t
DatabaseFlatImp::getWriteLoad() const
{
    // Appends only fill a memory buffer (written out past 16 MiB), so
    // report it in 4 KiB pages: it stays well under the level at which
    // LedgerMaster stops acquiring history (MAX_WRITE_LOAD_ACQUIRE).
    return static_cast<std::int32_t>(history_.pendingBytes() >> 12);
}

void
DatabaseFlatImp::store(
    NodeObjectType type,
    Blob&& data,
    uint256 const& hash,
    std::uint32_t ledgerSeq)
{
    switch (type)
    {
        case hotACCOUNT_NODE:
        case pinnedACCOUNT_NODE:
            // State tree nodes are never written: the tree stays resident
            // and its leaves are persisted by flush().
            ++stateNodesDropped_;
            return;
        case hotLEDGER:
        case pinnedLEDGER:
            history_.append(hotLEDGER, hash, makeSlice(data), ledgerSeq);
            break;
        case hotTRANSACTION_NODE:
        case pinnedTRANSACTION_NODE:
            history_.append(
                hotTRANSACTION_NODE, hash, makeSlice(data), ledgerSeq);
            break;
        default:
            history_.append(type, hash, makeSlice(data), ledgerSeq);
            break;
    }
    storeStats(1, data.size());
}

void
DatabaseFlatImp::sync()
{
    history_.flush();
}

void
DatabaseFlatImp::stop()
{
    // The application stops the job queue (and with it every producer of
    // validated ledgers) before the node store, so this persists the
    // newest validated ledger.
    try
    {
        flush();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.fatal()) << "flat node store: final flush failed: " << e.what();
    }
    Database::stop();
    // An I/O error such as ENOSPC must not escape shutdown.
    try
    {
        history_.flush();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat node store: history flush on stop: "
                         << e.what();
    }
}

std::shared_ptr<NodeObject>
DatabaseFlatImp::fetchNodeObject(
    uint256 const& hash,
    std::uint32_t,
    FetchReport& fetchReport,
    bool)
{
    auto obj = history_.fetch(hash);
    fetchReport.wasFound = static_cast<bool>(obj);
    return obj;
}

void
DatabaseFlatImp::for_each(std::function<void(std::shared_ptr<NodeObject>)> f)
{
    history_.forEach(f);
}

void
DatabaseFlatImp::storeLedgerHistory(Ledger const& ledger)
{
    auto const& info = ledger.info();
    if (!history_.contains(info.hash, info.seq))
    {
        Serializer s(128);
        s.add32(HashPrefix::ledgerMaster);
        addRaw(info, s);
        history_.append(hotLEDGER, info.hash, s.slice(), info.seq);
    }

    if (info.txHash.isZero())
        return;

    // Normally already stored when the ledger was built or acquired; this
    // guarantees the persisted state always has its transaction tree.
    ledger.txMap().visitNodes([&](SHAMapTreeNode& node) {
        auto const hash = node.getHash().as_uint256();
        if (!history_.contains(hash, info.seq))
        {
            Serializer s;
            node.serializeWithPrefix(s);
            history_.append(hotTRANSACTION_NODE, hash, s.slice(), info.seq);
        }
        return true;
    });
}

bool
DatabaseFlatImp::storeLedger(std::shared_ptr<Ledger const> const& srcLedger)
{
    try
    {
        storeLedgerHistory(*srcLedger);
        return true;
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat storeLedger " << srcLedger->info().seq << ": "
                         << e.what();
        return false;
    }
}

void
DatabaseFlatImp::noteValidated(std::shared_ptr<Ledger const> const& ledger)
{
    if (!ledger)
        return;
    std::lock_guard lock(pendingMutex_);
    if (!pending_ || ledger->info().seq > pending_->info().seq)
        pending_ = ledger;
}

void
DatabaseFlatImp::onLedgerValidated(std::shared_ptr<Ledger const> const& ledger)
{
    noteValidated(ledger);
    bool due;
    {
        std::lock_guard lock(flushMutex_);
        std::lock_guard pendingLock(pendingMutex_);
        due = pending_ &&
            (!lastFlushedSeq_ ||
             std::uint64_t{pending_->info().seq} >=
                 std::uint64_t{lastFlushedSeq_} + flushLedgers_);
    }
    if (due)
        flush();
}

bool
DatabaseFlatImp::flush()
{
    using namespace std::chrono;
    std::lock_guard lock(flushMutex_);
    std::shared_ptr<Ledger const> ledger;
    {
        std::lock_guard pendingLock(pendingMutex_);
        ledger = pending_;
    }
    if (!ledger || (base_ && base_->info().hash == ledger->info().hash))
        return false;

    auto const start = steady_clock::now();
    auto const& info = ledger->info();

    // History first, so the transaction tree of every ledger the state
    // store can be at is already on disk.
    storeLedgerHistory(*ledger);
    history_.flush();

    Serializer header;
    addRaw(info, header, true);

    if (stateNeedsRecovery_ || state_.faulted())
    {
        // A recovery that failed earlier is retried before any state is
        // written; if it fails again nothing is.
        state_.recover();
        stateNeedsRecovery_ = false;
    }

    auto const committed = state_.committedSeq();
    bool full = !base_ || !committed || *committed != base_->info().seq ||
        info.seq <= *committed;

    std::size_t written = 0;
    std::size_t erased = 0;
    bool bulk = false;
    try
    {
        if (!full)
        {
            SHAMap::Delta delta;
            if (ledger->stateMap().compare(
                    base_->stateMap(), delta, std::numeric_limits<int>::max()))
            {
                std::vector<FlatStateStore::Op> ops;
                ops.reserve(delta.size());
                for (auto const& [key, items] : delta)
                {
                    if (items.first)
                    {
                        ops.push_back({key, items.first->slice(), false});
                        ++written;
                    }
                    else
                    {
                        ops.push_back({key, Slice{}, true});
                        ++erased;
                    }
                }
                state_.commit(ops, info.seq, header.slice());
            }
            else
            {
                full = true;
            }
        }

        if (full)
        {
            state_.beginBulk(info.seq);
            bulk = true;
            for (auto const& item : ledger->stateMap())
            {
                state_.bulkPut(item.key(), item.slice());
                ++written;
            }
            state_.endBulk(header.slice());
            bulk = false;
            ++fullReloads_;
        }
    }
    catch (...)
    {
        recoverState(bulk);
        throw;
    }

    base_ = ledger;
    lastFlushedSeq_ = info.seq;
    ++stateFlushes_;
    entriesWritten_ += written;
    entriesErased_ += erased;

    JLOG(j_.debug())
        << "flat: persisted ledger " << info.seq << (full ? " (full)" : "")
        << ": " << written << " written, " << erased << " erased in "
        << duration_cast<milliseconds>(steady_clock::now() - start).count()
        << "ms";
    return true;
}

void
DatabaseFlatImp::recoverState(bool bulk)
{
    // base_ is left alone: the next flush compares it with whatever the
    // store holds afterwards and reloads in full if they differ.
    bool reopen = false;
    try
    {
        if (bulk)
            state_.abortBulk();
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat: cannot discard failed bulk load: "
                         << e.what();
        reopen = true;
    }
    if (!reopen && !state_.faulted())
        return;
    // Recovery stays required until a reopen succeeds; the next flush
    // retries it before writing.
    stateNeedsRecovery_ = true;
    try
    {
        state_.recover();
        stateNeedsRecovery_ = false;
    }
    catch (std::exception const& e)
    {
        JLOG(j_.fatal()) << "flat: cannot recover state store: " << e.what();
    }
}

std::size_t
DatabaseFlatImp::expireHistory(std::uint32_t seq)
{
    {
        std::lock_guard lock(flushMutex_);
        // Keep the transaction tree of the ledger a restart would load.
        if (lastFlushedSeq_)
            seq = std::min(seq, lastFlushedSeq_);
        else
            return 0;
    }
    return history_.expireBefore(seq);
}

std::shared_ptr<Ledger>
DatabaseFlatImp::rebuildLedger(Config const& config, Family& family)
{
    using namespace std::chrono;
    auto const seq = state_.committedSeq();
    if (!seq)
        return {};

    auto const start = steady_clock::now();
    auto const headerBlob = state_.committedHeader();
    LedgerInfo info;
    try
    {
        info = deserializeHeader(makeSlice(headerBlob), true);
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat: unreadable persisted header: " << e.what();
        return {};
    }

    if (info.seq != *seq || calculateLedgerHash(info) != info.hash)
    {
        JLOG(j_.error()) << "flat: persisted header for ledger " << *seq
                         << " is inconsistent";
        return {};
    }

    SHAMap map(SHAMapType::STATE, family);
    std::size_t entries = 0;
    state_.forEach([&](uint256 const& key, Slice data) {
        map.addGiveItem(
            SHAMapNodeType::tnACCOUNT_STATE, make_shamapitem(key, data));
        ++entries;
    });
    map.unshare();

    if (map.getHash().as_uint256() != info.accountHash)
    {
        JLOG(j_.error()) << "flat: state rebuilt for ledger " << info.seq
                         << " hashes to " << map.getHash()
                         << ", header expects " << info.accountHash;
        return {};
    }
    map.setImmutable();

    std::shared_ptr<Ledger> ledger;
    try
    {
        ledger = std::make_shared<Ledger>(info, config, family, map, j_);
    }
    catch (std::exception const& e)
    {
        JLOG(j_.error()) << "flat: cannot load ledger " << info.seq << ": "
                         << e.what();
        return {};
    }

    // The constructor read the transaction root only: a missing child
    // would surface later, after the ledger was handed out as full.
    if (info.txHash.isNonZero())
    {
        std::vector<SHAMapMissingNode> missing;
        try
        {
            ledger->txMap().walkMap(missing, 1);
        }
        catch (std::exception const& e)
        {
            JLOG(j_.error()) << "flat: cannot read the transaction tree of "
                             << "ledger " << info.seq << ": " << e.what();
            return {};
        }
        if (!missing.empty())
        {
            JLOG(j_.error()) << "flat: transaction tree of ledger " << info.seq
                             << " is incomplete: " << missing.front().what();
            return {};
        }
    }
    ledger->setFull();

    {
        std::lock_guard lock(flushMutex_);
        std::lock_guard pendingLock(pendingMutex_);
        base_ = ledger;
        pending_ = ledger;
        lastFlushedSeq_ = info.seq;
    }

    JLOG(j_.info())
        << "flat: rebuilt ledger " << info.seq << " (" << info.hash << ") from "
        << entries << " entries in "
        << duration_cast<milliseconds>(steady_clock::now() - start).count()
        << "ms";
    return ledger;
}

DatabaseFlatImp::Stats
DatabaseFlatImp::stats() const
{
    Stats s;
    s.state = state_.stats();
    s.history = history_.stats();
    s.stateNodesDropped = stateNodesDropped_;
    std::lock_guard lock(flushMutex_);
    s.stateFlushes = stateFlushes_;
    s.fullReloads = fullReloads_;
    s.entriesWritten = entriesWritten_;
    s.entriesErased = entriesErased_;
    s.lastFlushedSeq = lastFlushedSeq_;
    return s;
}

Json::Value
DatabaseFlatImp::getJson() const
{
    auto const s = stats();
    auto str = [](std::uint64_t v) { return std::to_string(v); };
    Json::Value j(Json::objectValue);
    j["last_flushed_ledger"] = s.lastFlushedSeq;
    j["flush_ledgers"] = flushLedgers_;
    j["state_flushes"] = str(s.stateFlushes);
    j["state_full_reloads"] = str(s.fullReloads);
    j["state_entries"] = str(s.state.liveObjects);
    j["state_entry_bytes"] = str(s.state.liveBytes);
    j["state_entries_written"] = str(s.entriesWritten);
    j["state_entries_erased"] = str(s.entriesErased);
    j["state_nodes_dropped"] = str(s.stateNodesDropped);
    j["state_slab_bytes_written"] = str(s.state.slabBytesWritten);
    j["state_wal_bytes_written"] = str(s.state.walBytesWritten);
    j["state_meta_bytes_written"] = str(s.state.metaBytesWritten);
    j["state_in_place_writes"] = str(s.state.inPlaceWrites);
    j["state_relocations"] = str(s.state.relocations);
    j["state_syncs"] = str(s.state.syncCalls);
    j["state_checkpoints"] = str(s.state.checkpoints);
    j["state_disk_bytes"] = str(s.state.allocatedBytes);
    j["history_bytes_written"] = str(s.history.bytesWritten);
    j["history_records"] = str(s.history.records);
    j["history_syncs"] = str(s.history.syncCalls);
    j["history_segments"] = str(s.history.liveSegments);
    j["history_segments_unlinked"] = str(s.history.segmentsUnlinked);
    j["history_bytes_unlinked"] = str(s.history.bytesUnlinked);
    j["history_disk_bytes"] = str(s.history.allocatedBytes);
    return j;
}

}  // namespace NodeStore
}  // namespace ripple
