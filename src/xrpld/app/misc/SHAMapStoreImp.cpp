//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012, 2013 Ripple Labs Inc.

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

#include <xrpld/app/misc/SHAMapStoreImp.h>

#include <xrpld/app/ledger/TransactionMaster.h>
#include <xrpld/app/misc/NetworkOPs.h>
#include <xrpld/app/misc/detail/DatabaseFlatImp.h>
#include <xrpld/app/misc/detail/OnlineDeleteRanges.h>
#include <xrpld/app/rdb/State.h>
#include <xrpld/app/rdb/backend/SQLiteDatabase.h>
#include <xrpld/core/ConfigSections.h>
#include <xrpld/nodestore/Scheduler.h>
#include <xrpld/nodestore/detail/DatabasePinnedImp.h>
#include <xrpld/nodestore/detail/DatabaseRotatingImp.h>
#include <xrpld/shamap/SHAMapMissingNode.h>
#include <xrpl/beast/core/CurrentThreadName.h>

#include <boost/algorithm/string/predicate.hpp>
#include <iostream>

#include <xrpl/json/json_reader.h>

namespace ripple {
void
SHAMapStoreImp::SavedStateDB::init(
    BasicConfig const& config,
    std::string const& dbName)
{
    std::lock_guard lock(mutex_);
    initStateDB(sqlDb_, config, dbName);
}

LedgerIndex
SHAMapStoreImp::SavedStateDB::getCanDelete()
{
    std::lock_guard lock(mutex_);

    return ripple::getCanDelete(sqlDb_);
}

LedgerIndex
SHAMapStoreImp::SavedStateDB::setCanDelete(LedgerIndex canDelete)
{
    std::lock_guard lock(mutex_);

    return ripple::setCanDelete(sqlDb_, canDelete);
}

SavedState
SHAMapStoreImp::SavedStateDB::getState()
{
    std::lock_guard lock(mutex_);

    return ripple::getSavedState(sqlDb_);
}

void
SHAMapStoreImp::SavedStateDB::setState(SavedState const& state)
{
    std::lock_guard lock(mutex_);
    ripple::setSavedState(sqlDb_, state);
}

void
SHAMapStoreImp::SavedStateDB::setLastRotated(LedgerIndex seq)
{
    std::lock_guard lock(mutex_);
    ripple::setLastRotated(sqlDb_, seq);
}

std::string
SHAMapStoreImp::SavedStateDB::getPinnedRanges()
{
    std::lock_guard lock(mutex_);
    return ripple::getPinnedRanges(sqlDb_);
}

void
SHAMapStoreImp::SavedStateDB::setPinnedRanges(std::string const& ranges)
{
    std::lock_guard lock(mutex_);
    ripple::setPinnedRanges(sqlDb_, ranges);
}

//------------------------------------------------------------------------------

SHAMapStoreImp::SHAMapStoreImp(
    Application& app,
    NodeStore::Scheduler& scheduler,
    beast::Journal journal)
    : app_(app)
    , scheduler_(scheduler)
    , journal_(journal)
    , working_(true)
    , canDelete_(std::numeric_limits<LedgerIndex>::max())
{
    Config& config{app.config()};

    Section& section{config.section(ConfigSection::nodeDatabase())};
    if (section.empty())
    {
        Throw<std::runtime_error>(
            "Missing [" + ConfigSection::nodeDatabase() +
            "] entry in configuration file");
    }

    // RocksDB only. Use sensible defaults if no values specified.
    if (boost::iequals(get(section, "type"), "RocksDB"))
    {
        if (!section.exists("cache_mb"))
        {
            section.set(
                "cache_mb",
                std::to_string(config.getValueFor(SizedItem::hashNodeDBCache)));
        }

        if (!section.exists("filter_bits") && (config.NODE_SIZE >= 2))
            section.set("filter_bits", "10");
    }

    // An explicit online_delete=0 disables cleanup. Only a missing
    // key is defaulted below. get_if_exists cannot tell those apart.
    bool const onlineDeleteConfigured = section.exists("online_delete");
    if (onlineDeleteConfigured)
        get_if_exists(section, "online_delete", deleteInterval_);
    isNullBackend_ = config.nullBackend();
    isFlatBackend_ = config.flatBackend();

    if (isNullBackend_)
    {
        // Ledgers stay resident through LedgerMaster's retained window,
        // which is ledger_history long. Zero keeps nothing alive, and
        // "full" (uint32 max) never trims, so memory grows without bound.
        if (config.LEDGER_HISTORY == 0 ||
            config.LEDGER_HISTORY == std::numeric_limits<std::uint32_t>::max())
        {
            Throw<std::runtime_error>(
                isFlatBackend_
                    ? "[node_db] type=flat requires a finite ledger_history > 0"
                    : "RWDB null mode requires a finite ledger_history > 0");
        }
        if (isFlatBackend_)
        {
            JLOG(journal_.info())
                << "flat mode: state persisted as flat entries, retaining "
                << config.LEDGER_HISTORY << " ledgers in memory";
        }
        else
        {
            JLOG(journal_.info())
                << "RWDB null mode: node store is ephemeral, " << "retaining "
                << config.LEDGER_HISTORY << " ledgers in memory";
        }
    }

    // For RWDB and flat, default online_delete to ledger_history only when
    // the key is absent.  Clamp to the minimum so an implicit value never
    // triggers the "online_delete must be at least …" throw.
    if (isNullBackend_ && !onlineDeleteConfigured)
    {
        auto const minInterval = config.standalone()
            ? minimumDeletionIntervalSA_
            : minimumDeletionInterval_;
        deleteInterval_ = std::max(config.LEDGER_HISTORY, minInterval);
    }

    // Always initialize state database for pinned ranges persistence
    state_db_.init(config, dbName_);

    if (deleteInterval_)
    {
        // Configuration that affects the behavior of online delete
        get_if_exists(section, "delete_batch", deleteBatch_);
        std::uint32_t temp;
        if (get_if_exists(section, "back_off_milliseconds", temp) ||
            // Included for backward compaibility with an undocumented setting
            get_if_exists(section, "backOff", temp))
        {
            backOff_ = std::chrono::milliseconds{temp};
        }
        if (get_if_exists(section, "age_threshold_seconds", temp))
            ageThreshold_ = std::chrono::seconds{temp};
        if (get_if_exists(section, "recovery_wait_seconds", temp))
            recoveryWaitTime_ = std::chrono::seconds{temp};

        get_if_exists(section, "advisory_delete", advisoryDelete_);

        auto const minInterval = config.standalone()
            ? minimumDeletionIntervalSA_
            : minimumDeletionInterval_;
        if (deleteInterval_ < minInterval)
        {
            Throw<std::runtime_error>(
                "online_delete must be at least " +
                std::to_string(minInterval));
        }

        if (config.LEDGER_HISTORY > deleteInterval_)
        {
            Throw<std::runtime_error>(
                "online_delete must not be less than ledger_history "
                "(currently " +
                std::to_string(config.LEDGER_HISTORY) + ")");
        }

        if (!isNullBackend_)
            dbPaths();
    }
}

std::unique_ptr<NodeStore::Database>
SHAMapStoreImp::makeNodeStore(int readThreads)
{
    auto nscfg = app_.config().section(ConfigSection::nodeDatabase());

    // Provide default values:
    if (!nscfg.exists("cache_size"))
        nscfg.set(
            "cache_size",
            std::to_string(app_.config().getValueFor(
                SizedItem::treeCacheSize, std::nullopt)));

    if (!nscfg.exists("cache_age"))
        nscfg.set(
            "cache_age",
            std::to_string(app_.config().getValueFor(
                SizedItem::treeCacheAge, std::nullopt)));

    std::unique_ptr<NodeStore::Database> db;

    if (isFlatBackend_)
    {
        // Resident state trees, persisted as flat entries plus history
        // segments. No rotation and no object cache.
        auto dbf = std::make_unique<NodeStore::DatabaseFlatImp>(
            scheduler_,
            readThreads,
            nscfg,
            app_.logs().journal(nodeStoreName_));
        fdRequired_ += dbf->fdRequired();
        dbFlat_ = dbf.get();
        db = std::move(dbf);
    }
    else if (isNullBackend_)
    {
        // Tree-only: use the existing NullFactory (type=none). No
        // DatabaseRotatingImp, no rotation thread, no object cache.
        // A cached header would look like a full acquire and cannot
        // be rebuilt from this backend.
        nscfg.set("type", "none");
        nscfg.set("cache_size", "0");
        nscfg.set("cache_age", "0");
        db = NodeStore::Manager::instance().make_Database(
            megabytes(
                app_.config().getValueFor(SizedItem::burstSize, std::nullopt)),
            scheduler_,
            readThreads,
            nscfg,
            app_.logs().journal(nodeStoreName_));
        fdRequired_ += db->fdRequired();
    }
    else if (deleteInterval_)
    {
        SavedState state = state_db_.getState();

        // Create the rotation backends - needed for both DatabaseRotating and
        // DatabasePinned
        auto writableBackend = makeBackendRotating(state.writableDb);
        auto archiveBackend = makeBackendRotating(state.archiveDb);
        if (!state.writableDb.size())
        {
            state.writableDb = writableBackend->getName();
            state.archiveDb = archiveBackend->getName();
            state_db_.setState(state);
        }

        // Check if DatabasePinned should be created
        if (nscfg.exists("pinned_type"))
        {
            // DatabasePinned uses the same rotation backends as
            // DatabaseRotating but adds a persistent backend for pinned nodes

            // Create persistent backend for pinned data
            Section pinnedConfig = nscfg;
            pinnedConfig.set("type", *nscfg.get("pinned_type"));
            if (auto pinnedPath = nscfg.get("pinned_path"))
                pinnedConfig.set("path", *pinnedPath);
            auto pinnedBackend = NodeStore::Manager::instance().make_Backend(
                pinnedConfig,
                megabytes(app_.config().getValueFor(
                    SizedItem::burstSize, std::nullopt)),
                scheduler_,
                app_.logs().journal(nodeStoreName_));
            pinnedBackend->open();

            // Create DatabasePinned with rotation backends + persistent

            auto dbp = std::make_unique<NodeStore::DatabasePinnedImp>(
                [&app = app_] {
                    return app.getLedgerMaster().getPinnedLedgersRangeSet();
                },
                scheduler_,
                readThreads,
                std::move(writableBackend),
                std::move(archiveBackend),
                std::move(pinnedBackend),
                nscfg,
                app_.logs().journal(NodeStore::DatabasePinnedImp::JournalName));

            fdRequired_ += dbp->fdRequired();
            dbRotating_ =
                dbp.get();  // DatabasePinned inherits from DatabaseRotating
            db.reset(dynamic_cast<NodeStore::Database*>(dbp.release()));
        }
        else
        {
            // Create NodeStore with two backends to allow online deletion of
            // data
            auto dbr = std::make_unique<NodeStore::DatabaseRotatingImp>(
                scheduler_,
                readThreads,
                std::move(writableBackend),
                std::move(archiveBackend),
                nscfg,
                app_.logs().journal(nodeStoreName_));
            fdRequired_ += dbr->fdRequired();
            dbRotating_ = dbr.get();
            db.reset(dynamic_cast<NodeStore::Database*>(dbr.release()));
        }
    }
    else
    {
        db = NodeStore::Manager::instance().make_Database(
            megabytes(
                app_.config().getValueFor(SizedItem::burstSize, std::nullopt)),
            scheduler_,
            readThreads,
            nscfg,
            app_.logs().journal(nodeStoreName_));
        fdRequired_ += db->fdRequired();
    }
    return db;
}

void
SHAMapStoreImp::onLedgerClosed(std::shared_ptr<Ledger const> const& ledger)
{
    // The flat store persists the newest noted ledger when the node store
    // stops, which is after every producer of validated ledgers has.
    if (dbFlat_)
        dbFlat_->noteValidated(ledger);
    {
        std::lock_guard lock(mutex_);
        newLedger_ = ledger;
        working_ = true;
    }
    cond_.notify_one();
}

void
SHAMapStoreImp::rendezvous() const
{
    if (!working_)
        return;

    std::unique_lock<std::mutex> lock(mutex_);
    rendezvous_.wait(lock, [&] { return !working_; });
}

int
SHAMapStoreImp::fdRequired() const
{
    return fdRequired_;
}

bool
SHAMapStoreImp::copyNode(std::uint64_t& nodeCount, SHAMapTreeNode const& node)
{
    // Copy a single record from node to dbRotating_
    dbRotating_->fetchNodeObject(
        node.getHash().as_uint256(),
        0,
        NodeStore::FetchType::synchronous,
        true);
    if (!(++nodeCount % checkHealthInterval_))
    {
        if (healthWait() == stopping)
            return false;
    }

    return true;
}

void
SHAMapStoreImp::loadPinnedRanges()
{
    auto rangesStr = state_db_.getPinnedRanges();
    // "empty" is what to_string() renders for an empty set; accept it in
    // case it was stored before setPinnedRanges() learned to write "".
    if (rangesStr.empty() || rangesStr == "empty")
        return;

    auto const& nscfg = app_.config().section(ConfigSection::nodeDatabase());
    if (!nscfg.exists("pinned_type"))
    {
        JLOG(journal_.warn())
            << "Ignoring persisted pinned ranges because [node_db] "
               "pinned_type is not configured: "
            << rangesStr;
        return;
    }

    RangeSet<std::uint32_t> persistedRanges;
    if (!from_string(persistedRanges, rangesStr))
    {
        Throw<std::runtime_error>(
            "Failed to parse persisted pinned ranges in state.db: " +
            rangesStr);
    }

    // state.db alone is not sufficient evidence that pinned history is
    // available in the currently configured backend. Validate each interval
    // boundary against the actual node store before advertising it as pinned.
    auto const hasLedgerData = [this](std::uint32_t seq) {
        auto const hash = app_.getRelationalDatabase().getHashByIndex(seq);
        return hash.isNonZero() &&
            static_cast<bool>(app_.getNodeStore().fetchNodeObject(hash, seq));
    };

    //
    // catalogue_load records ranges at checkpoints, after handing the pinned
    // backend every node of the recorded ledgers, but not every backend can
    // make those writes durable on demand (NuDB commits on its own thread).
    // A crash can therefore leave the tail of an interval recorded but not
    // on disk. Each ledger's nodes reach the backend before its header, and
    // ledgers in sequence, so what survives is a prefix: trim the upper bound
    // back to the last ledger whose header is present instead of refusing to
    // start. A missing lower bound still means the configured pinned store
    // is not the one these ranges were loaded into.
    constexpr std::uint32_t maxTailTrim = 65536;

    RangeSet<std::uint32_t> verified;
    for (auto const& interval : persistedRanges)
    {
        auto const lower = interval.lower();
        auto upper = interval.upper();

        auto const notPresent = [&]() {
            return std::runtime_error(
                "Persisted pinned interval " + std::to_string(lower) + "-" +
                std::to_string(interval.upper()) +
                " is not present in the currently configured pinned store");
        };

        if (!hasLedgerData(lower))
            Throw<std::runtime_error>(notPresent());

        std::uint32_t trimmed = 0;
        while (upper > lower && !hasLedgerData(upper))
        {
            if (++trimmed > maxTailTrim)
                Throw<std::runtime_error>(notPresent());
            --upper;
        }

        if (trimmed)
        {
            JLOG(journal_.warn())
                << "Pinned interval " << lower << "-" << interval.upper()
                << " was recorded but its last " << trimmed
                << " ledger(s) are not in the pinned store (likely an "
                   "interrupted catalogue_load); trimmed to "
                << lower << "-" << upper
                << ". Re-run catalogue_load to restore them.";
        }

        verified.insert(range(lower, upper));
    }

    if (verified != persistedRanges)
        state_db_.setPinnedRanges(to_string(verified));

    JLOG(journal_.info()) << "Loaded pinned ranges from database: "
                          << to_string(verified);
    app_.getLedgerMaster().setPinnedLedgersRangeSet(verified);
}

void
SHAMapStoreImp::run()
{
    beast::setCurrentThreadName("SHAMapStore");
    LedgerIndex lastRotated = state_db_.getState().lastRotated;
    netOPs_ = &app_.getOPs();
    ledgerMaster_ = &app_.getLedgerMaster();
    fullBelowCache_ = &(*app_.getNodeFamily().getFullBelowCache());
    treeNodeCache_ = &(*app_.getNodeFamily().getTreeNodeCache());

    if (advisoryDelete_)
        canDelete_ = state_db_.getCanDelete();

    while (true)
    {
        healthy_ = true;
        std::shared_ptr<Ledger const> validatedLedger;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            // type=flat: a ledger noted while the last one was being
            // persisted is handled now rather than after the next close.
            // Other backends keep their established rotation timing.
            bool const queued = dbFlat_ && newLedger_;
            if (!queued || stop_)
            {
                working_ = false;
                rendezvous_.notify_all();
            }
            if (stop_)
            {
                return;
            }
            if (dbFlat_)
                cond_.wait(lock, [this] { return stop_ || newLedger_; });
            else
                cond_.wait(lock);
            if (newLedger_)
            {
                validatedLedger = std::move(newLedger_);
            }
            else
                continue;
        }

        if (dbFlat_)
        {
            persistFlat(validatedLedger);
            if (!deleteInterval_)
                continue;
        }

        LedgerIndex const validatedSeq = validatedLedger->info().seq;
        if (!lastRotated)
        {
            lastRotated = validatedSeq;
            state_db_.setLastRotated(lastRotated);
        }

        // Widen the sum: an online_delete near uint32 max would wrap a
        // 32-bit add and make this true on every ledger.
        bool const readyToRotate = std::uint64_t{validatedSeq} >=
                std::uint64_t{lastRotated} + deleteInterval_ &&
            canDelete_ >= lastRotated - 1 && healthWait() == keepGoing;

        // will delete up to (not including) lastRotated
        if (readyToRotate)
        {
            JLOG(journal_.debug())
                << "rotating  validatedSeq " << validatedSeq << " lastRotated "
                << lastRotated << " deleteInterval " << deleteInterval_
                << " canDelete_ " << canDelete_ << " state "
                << app_.getOPs().strOperatingMode(false) << " age "
                << ledgerMaster_->getValidatedLedgerAge().count() << 's';

            clearPrior(lastRotated);
            if (healthWait() == stopping)
                return;

            if (isNullBackend_)
            {
                // Null node store: nothing to copy or rotate. Resident
                // trees are kept alive by LedgerMaster's retained window,
                // so only the SQL cleanup above applies. The flat store
                // drops its history by unlinking whole segment files.
                if (dbFlat_)
                {
                    auto const removed = dbFlat_->expireHistory(lastRotated);
                    JLOG(journal_.info())
                        << "flat: unlinked " << removed
                        << " history segments before " << lastRotated;
                }
                lastRotated = validatedSeq;
                state_db_.setLastRotated(lastRotated);
                JLOG(journal_.info())
                    << "finished null-mode cleanup " << validatedSeq;
                continue;
            }

            JLOG(journal_.debug()) << "copying ledger " << validatedSeq;
            std::uint64_t nodeCount = 0;

            try
            {
                validatedLedger->stateMap().snapShot(false)->visitNodes(
                    std::bind(
                        &SHAMapStoreImp::copyNode,
                        this,
                        std::ref(nodeCount),
                        std::placeholders::_1));
            }
            catch (SHAMapMissingNode const& e)
            {
                JLOG(journal_.error())
                    << "Missing node while copying ledger before rotate: "
                    << e.what();
                continue;
            }

            if (healthWait() == stopping)
                return;
            // Only log if we completed without a "health" abort
            JLOG(journal_.debug()) << "copied ledger " << validatedSeq
                                   << " nodecount " << nodeCount;

            JLOG(journal_.debug()) << "freshening caches";
            freshenCaches();
            if (healthWait() == stopping)
                return;
            // Only log if we completed without a "health" abort
            JLOG(journal_.debug()) << validatedSeq << " freshened caches";

            JLOG(journal_.debug()) << "Making a new backend";
            auto newBackend = makeBackendRotating();
            JLOG(journal_.debug())
                << validatedSeq << " new backend " << newBackend->getName();

            clearCaches(validatedSeq);
            if (healthWait() == stopping)
                return;

            lastRotated = validatedSeq;

            dbRotating_->rotate(
                std::move(newBackend),
                [&](std::string const& writableName,
                    std::string const& archiveName) {
                    SavedState savedState;
                    savedState.writableDb = writableName;
                    savedState.archiveDb = archiveName;
                    savedState.lastRotated = lastRotated;
                    state_db_.setState(savedState);

                    clearCaches(validatedSeq);
                });

            JLOG(journal_.warn()) << "finished rotation " << validatedSeq;
        }
    }
}

void
SHAMapStoreImp::dbPaths()
{
    Section section{app_.config().section(ConfigSection::nodeDatabase())};
    boost::filesystem::path dbPath = get(section, "path");

    if (boost::filesystem::exists(dbPath))
    {
        if (!boost::filesystem::is_directory(dbPath))
        {
            journal_.error()
                << "node db path must be a directory. " << dbPath.string();
            Throw<std::runtime_error>("node db path must be a directory.");
        }
    }
    else
    {
        boost::filesystem::create_directories(dbPath);
    }

    SavedState state = state_db_.getState();

    {
        auto update = [&dbPath](std::string& sPath) {
            if (sPath.empty())
                return false;

            // Check if configured "path" matches stored directory path
            using namespace boost::filesystem;
            auto const stored{path(sPath)};
            if (stored.parent_path() == dbPath)
                return false;

            sPath = (dbPath / stored.filename()).string();
            return true;
        };

        if (update(state.writableDb))
        {
            update(state.archiveDb);
            state_db_.setState(state);
        }
    }

    bool writableDbExists = false;
    bool archiveDbExists = false;

    std::vector<boost::filesystem::path> pathsToDelete;
    for (boost::filesystem::directory_iterator it(dbPath);
         it != boost::filesystem::directory_iterator();
         ++it)
    {
        if (!state.writableDb.compare(it->path().string()))
            writableDbExists = true;
        else if (!state.archiveDb.compare(it->path().string()))
            archiveDbExists = true;
        else if (!dbPrefix_.compare(it->path().stem().string()))
            pathsToDelete.push_back(it->path());
    }

    if ((!writableDbExists && state.writableDb.size()) ||
        (!archiveDbExists && state.archiveDb.size()) ||
        (writableDbExists != archiveDbExists) ||
        state.writableDb.empty() != state.archiveDb.empty())
    {
        boost::filesystem::path stateDbPathName =
            app_.config().legacy("database_path");
        stateDbPathName /= dbName_;
        stateDbPathName += "*";

        journal_.error()
            << "state db error:\n"
            << "  writableDbExists " << writableDbExists << " archiveDbExists "
            << archiveDbExists << '\n'
            << "  writableDb '" << state.writableDb << "' archiveDb '"
            << state.archiveDb << "\n\n"
            << "The existing data is in a corrupted state.\n"
            << "To resume operation, remove the files matching "
            << stateDbPathName.string() << " and contents of the directory "
            << get(section, "path") << '\n'
            << "Optionally, you can move those files to another\n"
            << "location if you wish to analyze or back up the data.\n"
            << "However, there is no guarantee that the data in its\n"
            << "existing form is usable.";

        Throw<std::runtime_error>("state db error");
    }

    // The necessary directories exist. Now, remove any others.
    for (boost::filesystem::path& p : pathsToDelete)
        boost::filesystem::remove_all(p);
}

std::unique_ptr<NodeStore::Backend>
SHAMapStoreImp::makeBackendRotating(std::string path)
{
    Section section{app_.config().section(ConfigSection::nodeDatabase())};
    boost::filesystem::path newPath;

    if (!path.empty())
    {
        newPath = path;
    }
    else
    {
        // Create new empty backend with unique path
        boost::filesystem::path p = get(section, "path");
        p /= dbPrefix_;
        p += ".%%%%";
        newPath = boost::filesystem::unique_path(p);
    }

    section.set("path", newPath.string());

    auto backend{NodeStore::Manager::instance().make_Backend(
        section,
        megabytes(
            app_.config().getValueFor(SizedItem::burstSize, std::nullopt)),
        scheduler_,
        app_.logs().journal(nodeStoreName_))};
    backend->open();
    return backend;
}

void
SHAMapStoreImp::clearSqlRanges(
    LedgerIndex lastRotated,
    RangeSet<std::uint32_t> const& pinned,
    std::string const& tableName,
    std::function<std::optional<LedgerIndex>()> const& getMinSeq,
    std::function<void(RangeSet<std::uint32_t> const&)> const& deleteInRanges)
{
    XRPL_ASSERT(
        deleteInterval_,
        "ripple::SHAMapStoreImp::clearSql : nonzero delete interval");
    auto m = getMinSeq();
    if (!m)
        return;

    if (healthWait() == stopping)
        return;

    // The pure interval-math is in detail::computeOnlineDeleteTargets so
    // it can be unit-tested without spinning up SHAMapStoreImp. It
    // returns the disjoint deletable intervals after subtracting pinned
    // ranges from the base window [minSeq, lastRotated - 1].
    auto const target =
        detail::computeOnlineDeleteTargets(*m, lastRotated, pinned);
    if (target.empty())
    {
        JLOG(journal_.trace()) << "Nothing to delete from " << tableName
                               << " after considering pins.";
        return;
    }

    JLOG(journal_.debug()) << "Pruning " << tableName
                           << ". Target ranges: " << to_string(target);

    // The deleteInRanges lambda will handle the actual database operations
    deleteInRanges(target);

    JLOG(journal_.debug()) << "finished deleting from: " << tableName;
}

void
SHAMapStoreImp::clearCaches(LedgerIndex validatedSeq)
{
    ledgerMaster_->clearLedgerCachePrior(validatedSeq);
    fullBelowCache_->clear();
}

void
SHAMapStoreImp::freshenCaches()
{
    if (freshenCache(*treeNodeCache_))
        return;
    if (freshenCache(app_.getMasterTransaction().getCache()))
        return;
}

void
SHAMapStoreImp::clearPrior(LedgerIndex lastRotated)
{
    // Get pinned ranges to exclude from deletion
    auto pinnedRanges = app_.getLedgerMaster().getPinnedLedgersRangeSet();
    if (!pinnedRanges.empty())
    {
        JLOG(journal_.info())
            << "Online delete with pinned ranges: " << to_string(pinnedRanges);
    }

    // Do not allow ledgers to be acquired from the network
    // that are about to be deleted.
    minimumOnline_ = lastRotated + 1;
    JLOG(journal_.trace()) << "Begin: Clear internal ledgers up to "
                           << lastRotated;
    ledgerMaster_->clearPriorLedgers(lastRotated);
    JLOG(journal_.trace()) << "End: Clear internal ledgers up to "
                           << lastRotated;
    if (healthWait() == stopping)
        return;

    SQLiteDatabase* const db =
        dynamic_cast<SQLiteDatabase*>(&app_.getRelationalDatabase());

    if (!db)
        Throw<std::runtime_error>("Failed to get relational database");

    if (app_.config().useTxTables())
    {
        clearSqlRanges(
            lastRotated,
            pinnedRanges,
            "Transactions",
            [&db]() -> std::optional<LedgerIndex> {
                return db->getTransactionsMinLedgerSeq();
            },
            [this, &db](RangeSet<std::uint32_t> const& ranges) -> void {
                for (auto const& interval : ranges)
                {
                    // Simple delete loop with LIMIT
                    while (true)
                    {
                        if (healthWait() == stopping)
                            return;

                        auto deleted = db->deleteTransactionsInRange(
                            interval.lower(), interval.upper(), deleteBatch_);

                        if (deleted == 0)
                            break;

                        JLOG(journal_.trace()) << "Deleted " << deleted
                                               << " rows from Transactions";
                        std::this_thread::sleep_for(backOff_);
                    }
                }
            });
        if (healthWait() == stopping)
            return;

        clearSqlRanges(
            lastRotated,
            pinnedRanges,
            "AccountTransactions",
            [&db]() -> std::optional<LedgerIndex> {
                return db->getAccountTransactionsMinLedgerSeq();
            },
            [this, &db](RangeSet<std::uint32_t> const& ranges) -> void {
                for (auto const& interval : ranges)
                {
                    // Simple delete loop with LIMIT
                    while (true)
                    {
                        if (healthWait() == stopping)
                            return;

                        auto deleted = db->deleteAccountTransactionsInRange(
                            interval.lower(), interval.upper(), deleteBatch_);

                        if (deleted == 0)
                            break;

                        JLOG(journal_.trace())
                            << "Deleted " << deleted
                            << " rows from AccountTransactions";
                        std::this_thread::sleep_for(backOff_);
                    }
                }
            });
        if (healthWait() == stopping)
            return;
    }

    clearSqlRanges(
        lastRotated,
        pinnedRanges,
        "Ledgers",
        [db]() -> std::optional<LedgerIndex> { return db->getMinLedgerSeq(); },
        [this, db](RangeSet<std::uint32_t> const& ranges) -> void {
            for (auto const& interval : ranges)
            {
                // Simple delete loop with LIMIT
                while (true)
                {
                    if (healthWait() == stopping)
                        return;

                    auto deleted = db->deleteLedgersInRange(
                        interval.lower(), interval.upper(), deleteBatch_);

                    if (deleted == 0)
                        break;

                    JLOG(journal_.trace())
                        << "Deleted " << deleted << " rows from Ledgers";
                    std::this_thread::sleep_for(backOff_);
                }
            }
        });
    if (healthWait() == stopping)
        return;
}

void
SHAMapStoreImp::persistFlat(std::shared_ptr<Ledger const> const& ledger)
{
    try
    {
        dbFlat_->onLedgerValidated(ledger);
    }
    catch (std::exception const& e)
    {
        JLOG(journal_.fatal()) << "flat node store: cannot persist ledger "
                               << ledger->info().seq << ": " << e.what();
    }
}

SHAMapStoreImp::HealthResult
SHAMapStoreImp::healthWait()
{
    auto age = ledgerMaster_->getValidatedLedgerAge();
    OperatingMode mode = netOPs_->getOperatingMode();
    std::unique_lock lock(mutex_);
    while (!stop_ && (mode != OperatingMode::FULL || age > ageThreshold_))
    {
        // type=flat: online_delete waits for a healthy node, but ledgers
        // validated meanwhile are still persisted.
        std::shared_ptr<Ledger const> pending;
        if (dbFlat_)
            pending = std::move(newLedger_);
        lock.unlock();
        if (pending)
            persistFlat(pending);
        JLOG(journal_.warn()) << "Waiting " << recoveryWaitTime_.count()
                              << "s for node to stabilize. state: "
                              << app_.getOPs().strOperatingMode(mode, false)
                              << ". age " << age.count() << 's';
        std::this_thread::sleep_for(recoveryWaitTime_);
        age = ledgerMaster_->getValidatedLedgerAge();
        mode = netOPs_->getOperatingMode();
        lock.lock();
    }

    return stop_ ? stopping : keepGoing;
}

void
SHAMapStoreImp::stop()
{
    if (thread_.joinable())
    {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
            cond_.notify_one();
        }
        thread_.join();
    }
    // type=flat: the final flush of the newest validated ledger happens in
    // the node store's stop(), after the job queue (whose accept jobs
    // validate ledgers) has stopped.
}

std::optional<LedgerIndex>
SHAMapStoreImp::minimumOnline() const
{
    // minimumOnline_ with 0 value is equivalent to unknown/not set.
    // Don't attempt to acquire ledgers if that value is unknown.
    if (deleteInterval_ && minimumOnline_)
        return minimumOnline_.load();
    return app_.getLedgerMaster().minSqlSeq();
}

//------------------------------------------------------------------------------

std::unique_ptr<SHAMapStore>
make_SHAMapStore(
    Application& app,
    NodeStore::Scheduler& scheduler,
    beast::Journal journal)
{
    return std::make_unique<SHAMapStoreImp>(app, scheduler, journal);
}

}  // namespace ripple
