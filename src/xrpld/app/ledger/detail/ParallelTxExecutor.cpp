//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/xahau/xahaud
    Copyright (c) 2026, the Xahaud developers.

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

#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/ledger/ParallelTxExecutor.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/CanonicalTXSet.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/ledger/OpenView.h>
#include <xrpld/ledger/TrackingReadView.h>
#include <xrpl/basics/Number.h>
#include <xrpl/basics/contract.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ripple {

bool
isParallelSafeTxType(TxType type) noexcept
{
    switch (type)
    {
        case ttPAYMENT:
        case ttACCOUNT_SET:
        case ttREGULAR_KEY_SET:
        case ttSIGNER_LIST_SET:
        case ttTRUST_SET:
        case ttOFFER_CREATE:
        case ttOFFER_CANCEL:
        case ttTICKET_CREATE:
        case ttESCROW_CREATE:
        case ttESCROW_FINISH:
        case ttESCROW_CANCEL:
        case ttPAYCHAN_CREATE:
        case ttPAYCHAN_FUND:
        case ttPAYCHAN_CLAIM:
        case ttCHECK_CREATE:
        case ttCHECK_CASH:
        case ttCHECK_CANCEL:
        case ttDEPOSIT_PREAUTH:
        case ttACCOUNT_DELETE:
        case ttURITOKEN_MINT:
        case ttURITOKEN_BURN:
        case ttURITOKEN_BUY:
        case ttURITOKEN_CREATE_SELL_OFFER:
        case ttURITOKEN_CANCEL_SELL_OFFER:
        case ttINVOKE:
        case ttHOOK_SET:
        case ttREMIT:
        case ttREMARKS_SET:
            return true;

        default:
            // Unaudited, pseudo-tx, or ledger-global types (e.g. ttAMENDMENT,
            // ttFEE, ttUNL_MODIFY, ttUNL_REPORT, ttENTROPY, ttEMIT_FAILURE,
            // ttIMPORT, ttGENESIS_MINT, ttCLAIM_REWARD, ttCRON, ttMANIFEST_SET,
            // ttAMM_*, ttXCHAIN_*, ttNFTOKEN_*, ttORACLE_*, ttDID_*, ttMPT_*)
            // act as serial barriers.
            return false;
    }
}

// Emitted transactions (sfEmitDetails) must never run speculatively: an
// emitted tx checks SF_EMITTED in preflight1 before reading any ledger state,
// and speculative overlays hide HashRouter flags set by an emitting tx earlier
// in the same wave. Treat them as serial barriers.
bool
isParallelWaveCandidate(STTx const& tx) noexcept
{
    return isParallelSafeTxType(tx.getTxnType()) &&
        !tx.isFieldPresent(sfEmitDetails);
}

namespace {

// Fast O(1) hash for uint256 ledger keys (already SHA-512Half digests).
struct Uint256FastHash
{
    std::size_t
    operator()(uint256 const& k) const noexcept
    {
        std::size_t h = 0;
        std::memcpy(&h, k.data(), sizeof(h));
        return h;
    }
};

// Extract obvious conflict keys directly from an STTx prior to speculative
// dispatch so colliding transactions are chained rather than run concurrently.
void
extractPreGroupKeys(STTx const& tx, std::vector<uint256>& out)
{
    out.clear();
    AccountID const account = tx.getAccountID(sfAccount);
    out.push_back(keylet::account(account).key);

    std::optional<AccountID> dest;
    if (tx.isFieldPresent(sfDestination))
    {
        dest = tx.getAccountID(sfDestination);
        out.push_back(keylet::account(*dest).key);
    }

    if (tx.isFieldPresent(sfIssuer))
        out.push_back(keylet::account(tx.getAccountID(sfIssuer)).key);

    if (tx.isFieldPresent(sfOwner))
        out.push_back(keylet::account(tx.getAccountID(sfOwner)).key);

    if (tx.isFieldPresent(sfURITokenID))
        out.push_back(tx.getFieldH256(sfURITokenID));

    if (tx.isFieldPresent(sfCheckID))
        out.push_back(tx.getFieldH256(sfCheckID));

    if (tx.isFieldPresent(sfChannel))
        out.push_back(tx.getFieldH256(sfChannel));

    auto addIssueLines = [&](STAmount const& amt) {
        if (!amt.native() && amt.holds<Issue>())
        {
            auto const& iss = amt.get<Issue>();
            if (iss.account != account)
                out.push_back(
                    keylet::line(account, iss.account, iss.currency).key);
            if (dest && iss.account != *dest)
                out.push_back(
                    keylet::line(*dest, iss.account, iss.currency).key);
        }
    };

    if (tx.isFieldPresent(sfAmount))
        addIssueLines(tx.getFieldAmount(sfAmount));
    if (tx.isFieldPresent(sfSendMax))
        addIssueLines(tx.getFieldAmount(sfSendMax));
    if (tx.isFieldPresent(sfDeliverMin))
        addIssueLines(tx.getFieldAmount(sfDeliverMin));
    if (tx.isFieldPresent(sfLimitAmount))
        addIssueLines(tx.getFieldAmount(sfLimitAmount));

    // Group offers touching the same order-book pair (both directions).
    if (tx.isFieldPresent(sfTakerPays) && tx.isFieldPresent(sfTakerGets))
    {
        auto const pays = tx.getFieldAmount(sfTakerPays);
        auto const gets = tx.getFieldAmount(sfTakerGets);
        addIssueLines(pays);
        addIssueLines(gets);
        if (pays.holds<Issue>() && gets.holds<Issue>())
        {
            // Runs before preflight on untrusted tx fields: a malformed
            // same-issue offer (e.g. XAH for XAH) would trip the
            // isConsistent() assertion inside getBookBase(). Such an offer
            // is rejected by preflight anyway, so skip the book keys.
            Book const book{pays.get<Issue>(), gets.get<Issue>()};
            if (isConsistent(book))
            {
                auto const b1 = getBookBase(book);
                auto const b2 =
                    getBookBase(Book{gets.get<Issue>(), pays.get<Issue>()});
                out.push_back(b1 < b2 ? b1 : b2);
            }
        }
    }
}

// Persistent warm worker thread pool with caller-thread participation.
class ParallelTxPool
{
public:
    explicit ParallelTxPool(std::size_t numThreads)
    {
        std::size_t const bgCount = numThreads > 1 ? numThreads - 1 : 0;
        workers_.reserve(bgCount);
        try
        {
            for (std::size_t i = 0; i < bgCount; ++i)
            {
                workers_.emplace_back([this]() { workerLoop(); });
            }
        }
        catch (...)
        {
            // If launching a worker fails partway, the destructor never runs;
            // stop and join the workers already started so their std::thread
            // objects are not destroyed while still joinable (std::terminate).
            shutdown();
            throw;
        }
    }

    ~ParallelTxPool()
    {
        shutdown();
    }

    ParallelTxPool(ParallelTxPool const&) = delete;
    ParallelTxPool&
    operator=(ParallelTxPool const&) = delete;

    void
    dispatch(std::size_t count, std::function<void(std::size_t)> const& fn)
    {
        if (count == 0)
            return;

        if (workers_.empty() || count == 1)
        {
            for (std::size_t i = 0; i < count; ++i)
                fn(i);
            return;
        }

        std::lock_guard<std::mutex> dispatchLock(dispatchMtx_);

        // Reset the exception slot BEFORE publishing the new generation_.
        // A worker may observe the new generation_ (even before notify_all)
        // and record an exception; resetting afterwards could erase it.
        {
            std::lock_guard<std::mutex> exLock(exceptionMutex_);
            firstException_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(mtx_);
            taskFn_ = &fn;
            taskCount_ = count;
            nextIdx_.store(0, std::memory_order_relaxed);
            pendingWorkers_.store(workers_.size(), std::memory_order_release);
            ++generation_;
        }
        cvStart_.notify_all();

        // Calling thread participates as a worker.
        try
        {
            runWork();
        }
        catch (...)
        {
            recordFirstException(std::current_exception());
        }

        // Always wait for every background worker before touching taskFn_,
        // even if the calling thread's callbacks threw, so no worker keeps
        // using caller-owned state after dispatch() returns or unwinds.
        std::unique_lock<std::mutex> lock(mtx_);
        cvDone_.wait(lock, [this]() {
            return pendingWorkers_.load(std::memory_order_acquire) == 0;
        });
        taskFn_ = nullptr;
        taskCount_ = 0;
        lock.unlock();
        std::exception_ptr ex;
        {
            std::lock_guard<std::mutex> exLock(exceptionMutex_);
            ex = std::exchange(firstException_, nullptr);
        }

        // Only rethrow once all workers are idle and taskFn_ is cleared.
        if (ex)
            std::rethrow_exception(ex);
    }

private:
    void
    shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            stop_ = true;
            ++generation_;
        }
        cvStart_.notify_all();
        for (auto& t : workers_)
        {
            if (t.joinable())
                t.join();
        }
    }

    void
    recordFirstException(std::exception_ptr ex)
    {
        std::lock_guard<std::mutex> lock(exceptionMutex_);
        if (!firstException_)
            firstException_ = std::move(ex);
    }

    void
    runWork()
    {
        auto const* fn = taskFn_;
        std::size_t const count = taskCount_;
        while (true)
        {
            std::size_t const idx =
                nextIdx_.fetch_add(1, std::memory_order_relaxed);
            if (idx >= count)
                break;
            try
            {
                (*fn)(idx);
            }
            catch (...)
            {
                // Record the first failure and keep draining tasks so every
                // worker finishes and dispatch() can join them before
                // rethrowing on the calling thread.
                recordFirstException(std::current_exception());
            }
        }
    }

    void
    workerLoop()
    {
        std::uint64_t seenGen = 0;
        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(mtx_);
                cvStart_.wait(lock, [this, seenGen]() {
                    return stop_ || generation_ != seenGen;
                });
                if (stop_)
                    return;
                seenGen = generation_;
            }

            try
            {
                runWork();
            }
            catch (...)
            {
                recordFirstException(std::current_exception());
            }

            // Completion accounting always runs so dispatch() never waits
            // forever on a worker that failed.
            if (pendingWorkers_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                std::lock_guard<std::mutex> lock(mtx_);
                cvDone_.notify_one();
            }
        }
    }

    std::mutex dispatchMtx_;
    std::mutex mtx_;
    std::condition_variable cvStart_;
    std::condition_variable cvDone_;
    std::vector<std::thread> workers_;

    std::function<void(std::size_t)> const* taskFn_ = nullptr;
    std::size_t taskCount_ = 0;
    std::atomic<std::size_t> nextIdx_{0};
    std::atomic<std::size_t> pendingWorkers_{0};
    std::mutex exceptionMutex_;
    std::exception_ptr firstException_;
    std::uint64_t generation_ = 0;
    bool stop_ = false;
};

ParallelTxPool&
getSharedPool(std::size_t numThreads)
{
    static std::mutex poolMapMtx;
    static std::unordered_map<std::size_t, std::unique_ptr<ParallelTxPool>>
        pools;

    std::lock_guard<std::mutex> lock(poolMapMtx);
    auto& ptr = pools[numThreads];
    if (!ptr)
        ptr = std::make_unique<ParallelTxPool>(numThreads);
    return *ptr;
}

// Per-transaction speculative execution buffer size (4 KB instead of 256 KB).
constexpr std::size_t kSpecOverlayBufferBytes = 4096;

struct SpecSlot
{
    std::optional<TrackingReadView> tracker;
    std::optional<OpenView> specView;
    std::vector<uint256> emittedTxIds;
    ApplyResult result{telFAILED_PROCESSING, false};
    bool threw = false;
    bool executed = false;
};

bool
hasConflict(
    SpecSlot const& slot,
    TxID const& txid,
    OpenView const& liveView,
    std::unordered_set<uint256, Uint256FastHash> const& committedWrites,
    std::set<uint256> const& committedWritesSorted)
{
    if (!slot.executed || slot.threw)
        return true;

    if (liveView.txExists(txid))
        return true;

    auto const& tracker = *slot.tracker;
    for (auto const& tk : tracker.txReadKeys())
    {
        if (liveView.txExists(tk))
            return true;
    }

    if (committedWrites.empty())
        return false;
    if (tracker.unboundedScan())
        return true;

    for (auto const& k : tracker.readKeys())
    {
        if (committedWrites.find(k) != committedWrites.end())
            return true;
    }

    for (auto const& r : tracker.succRanges())
    {
        auto const it = committedWritesSorted.upper_bound(r.start);
        if (it != committedWritesSorted.end())
        {
            if (r.hasResult)
            {
                if (*it <= r.end)
                    return true;
            }
            else if (r.hasLast)
            {
                if (*it < r.end)
                    return true;
            }
            else
            {
                return true;
            }
        }
    }

    // Extra WAW guard if liveView is open (closed ledgers always read every
    // written key in ApplyStateTable::generateTxMeta).
    if (liveView.open() && slot.result.applied && slot.specView)
    {
        bool waw = false;
        slot.specView->visitWrittenKeys([&](uint256 const& k) {
            if (committedWrites.find(k) != committedWrites.end())
                waw = true;
        });
        if (waw)
            return true;
    }

    return false;
}

std::size_t
applyTransactionsSequential(
    Application& app,
    std::shared_ptr<Ledger const> const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j)
{
    bool certainRetry = true;
    std::size_t count = 0;

    if (view.rules().enabled(featureRNG))
    {
        for (auto it = txns.begin(); it != txns.end();)
        {
            if (it->second->getTxnType() != ttENTROPY)
            {
                ++it;
                continue;
            }

            auto const txid = it->first.getTXID();
            try
            {
                if (applyTransaction(
                        app, view, *it->second, false, tapNONE, j) ==
                    ApplyTransactionResult::Success)
                    ++count;
                else
                    failed.insert(txid);
            }
            catch (std::exception const& ex)
            {
                JLOG(j.warn())
                    << "Transaction " << txid << " throws: " << ex.what();
                failed.insert(txid);
            }
            it = txns.erase(it);
        }
    }

    for (int pass = 0; pass < LEDGER_TOTAL_PASSES; ++pass)
    {
        JLOG(j.debug()) << (certainRetry ? "Pass: " : "Final pass: ") << pass
                        << " begins (" << txns.size() << " transactions)";
        int changes = 0;

        auto it = txns.begin();

        while (it != txns.end())
        {
            auto const txid = it->first.getTXID();

            try
            {
                if (pass == 0 && built->txExists(txid))
                {
                    it = txns.erase(it);
                    continue;
                }

                switch (applyTransaction(
                    app, view, *it->second, certainRetry, tapNONE, j))
                {
                    case ApplyTransactionResult::Success:
                        it = txns.erase(it);
                        ++changes;
                        break;

                    case ApplyTransactionResult::Fail:
                        failed.insert(txid);
                        it = txns.erase(it);
                        break;

                    case ApplyTransactionResult::Retry:
                        ++it;
                }
            }
            catch (std::exception const& ex)
            {
                JLOG(j.warn())
                    << "Transaction " << txid << " throws: " << ex.what();
                failed.insert(txid);
                it = txns.erase(it);
            }
        }

        JLOG(j.debug()) << (certainRetry ? "Pass: " : "Final pass: ") << pass
                        << " completed (" << changes << " changes)";

        count += changes;

        if (!changes && !certainRetry)
            break;

        if (!changes || (pass >= LEDGER_RETRY_PASSES))
            certainRetry = false;
    }

    XRPL_ASSERT(
        txns.empty() || !certainRetry,
        "ripple::applyTransactions : retry transactions");
    return count;
}

// Shadow-verify helper: compare two OpenViews materialized onto clones of
// built and assert bit-for-bit identical SHAMap roots and TxMeta bytes.
bool
verifyShadowMatch(
    std::shared_ptr<Ledger const> const& built,
    OpenView const& parallelView,
    CanonicalTXSet const& parallelRem,
    std::set<TxID> const& parallelFailed,
    OpenView const& serialView,
    CanonicalTXSet const& serialRem,
    std::set<TxID> const& serialFailed,
    beast::Journal j)
{
    if (parallelFailed != serialFailed)
    {
        JLOG(j.fatal()) << "ParallelTx shadowVerify: failed TxID set mismatch";
        return false;
    }
    if (parallelRem.size() != serialRem.size())
    {
        JLOG(j.fatal()) << "ParallelTx shadowVerify: retry set size mismatch";
        return false;
    }
    for (auto pIt = parallelRem.begin(), sIt = serialRem.begin();
         pIt != parallelRem.end();
         ++pIt, ++sIt)
    {
        if (pIt->first.getTXID() != sIt->first.getTXID())
        {
            JLOG(j.fatal()) << "ParallelTx shadowVerify: retry TxID mismatch";
            return false;
        }
    }
    if (parallelView.txCount() != serialView.txCount())
    {
        JLOG(j.fatal()) << "ParallelTx shadowVerify: txCount mismatch";
        return false;
    }

    // Materialize both views onto independent Ledger copies to compare exact
    // SHAMap accountHash, txHash, drops, and every serialized TxMeta.
    auto parLedger = std::make_shared<Ledger>(*built, built->info().closeTime);
    auto serLedger = std::make_shared<Ledger>(*built, built->info().closeTime);
    parallelView.apply(*parLedger);
    serialView.apply(*serLedger);
    parLedger->setAccepted(
        built->info().closeTime, built->info().closeTimeResolution, true);
    serLedger->setAccepted(
        built->info().closeTime, built->info().closeTimeResolution, true);

    if (parLedger->info().hash != serLedger->info().hash ||
        parLedger->info().accountHash != serLedger->info().accountHash ||
        parLedger->info().txHash != serLedger->info().txHash ||
        parLedger->info().drops != serLedger->info().drops)
    {
        JLOG(j.fatal()) << "ParallelTx shadowVerify: SHAMap root mismatch! par="
                        << parLedger->info().hash
                        << " ser=" << serLedger->info().hash;
        return false;
    }

    // Verify every serialized TxMeta byte matches.
    for (auto const& [stx, meta] : serLedger->txs)
    {
        auto const id = stx->getTransactionID();
        auto const [parTx, parMeta] = parallelView.txRaw(id);
        auto const [serTx, serMeta] = serialView.txRaw(id);
        if (!parTx || !serTx || parTx->slice() != serTx->slice())
        {
            JLOG(j.fatal())
                << "ParallelTx shadowVerify: serialized STTx mismatch for "
                << id;
            return false;
        }
        if ((parMeta != nullptr) != (serMeta != nullptr) ||
            (parMeta && parMeta->slice() != serMeta->slice()))
        {
            JLOG(j.fatal())
                << "ParallelTx shadowVerify: serialized TxMeta mismatch for "
                << id;
            return false;
        }
    }

    return true;
}

std::atomic<std::size_t> gDefaultParallelThreads{[]() {
    auto const hw = std::thread::hardware_concurrency();
    return hw > 1 ? std::min<std::size_t>(hw, 8) : std::size_t{0};
}()};

std::atomic<bool> gDefaultShadowVerify{false};

}  // namespace

std::size_t
getDefaultParallelTxThreads() noexcept
{
    return gDefaultParallelThreads.load(std::memory_order_relaxed);
}

void
setDefaultParallelTxThreads(std::size_t numThreads) noexcept
{
    gDefaultParallelThreads.store(numThreads, std::memory_order_relaxed);
}

bool
getDefaultParallelShadowVerify() noexcept
{
    return gDefaultShadowVerify.load(std::memory_order_relaxed);
}

void
setDefaultParallelShadowVerify(bool enable) noexcept
{
    gDefaultShadowVerify.store(enable, std::memory_order_relaxed);
}

std::size_t
applyTransactionsParallel(
    Application& app,
    std::shared_ptr<Ledger const> const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j,
    std::size_t numThreads,
    ParallelExecStats* stats)
{
    ParallelExecConfig cfg;
    cfg.numThreads = numThreads;
    cfg.shadowVerify = getDefaultParallelShadowVerify();
    return applyTransactionsParallel(
        app, built, txns, failed, view, j, cfg, stats);
}

std::size_t
applyTransactionsParallel(
    Application& app,
    std::shared_ptr<Ledger const> const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j,
    ParallelExecConfig const& config,
    ParallelExecStats* stats)
{
    if (config.numThreads == 0)
        return applyTransactionsSequential(app, built, txns, failed, view, j);

    ParallelExecStats localStats;
    auto& st = stats ? *stats : localStats;

    // Optional shadow-verify: run the sequential baseline BEFORE parallel
    // execution against a clean HashRouter, capturing emitted tx IDs into a
    // local sink so the baseline does not pollute HashRouter for the parallel
    // run (and parallel cannot mask leaks into the baseline).
    std::optional<OpenView> shadowView;
    std::optional<CanonicalTXSet> shadowTxns;
    std::set<TxID> shadowFailed;
    std::vector<uint256> shadowEmittedIds;
    std::vector<uint256> parallelEmittedIds;
    if (config.shadowVerify)
    {
        shadowView.emplace(view);
        shadowTxns.emplace(txns);
        shadowFailed = failed;
        shadowView->setEmittedTxSink(&shadowEmittedIds);
        // The sink keeps the baseline from writing SF_EMITTED into HashRouter,
        // but the baseline must still observe its own emissions the way
        // production sequential execution does (e.g. an emitted tx later in the
        // same ledger). Expose the captured IDs through a thread-local
        // HashRouter overlay for the duration of the baseline pass only.
        HashRouter::ScopedEmittedOverlay const shadowOverlay(shadowEmittedIds);
        applyTransactionsSequential(
            app, built, *shadowTxns, shadowFailed, *shadowView, j);
        shadowView->setEmittedTxSink(nullptr);
    }

    bool certainRetry = true;
    std::size_t count = 0;

    // featureRNG: apply validator entropy contributions sequentially first,
    // identical to sequential applyTransactions.
    if (view.rules().enabled(featureRNG))
    {
        for (auto it = txns.begin(); it != txns.end();)
        {
            if (it->second->getTxnType() != ttENTROPY)
            {
                ++it;
                continue;
            }

            auto const txid = it->first.getTXID();
            try
            {
                if (applyTransaction(
                        app, view, *it->second, false, tapNONE, j) ==
                    ApplyTransactionResult::Success)
                    ++count;
                else
                    failed.insert(txid);
            }
            catch (std::exception const& ex)
            {
                JLOG(j.warn())
                    << "Transaction " << txid << " throws: " << ex.what();
                failed.insert(txid);
            }
            it = txns.erase(it);
        }
    }

    auto& pool = getSharedPool(config.numThreads);
    std::size_t const maxWaveSize =
        std::max<std::size_t>(64, config.numThreads * 16);

    struct PassEntry
    {
        CanonicalTXSet::const_iterator it;
        TxID txid;
        std::shared_ptr<STTx const> tx;
    };

    std::vector<PassEntry> passEntries;
    std::vector<uint256> reexecWrites;
    reexecWrites.reserve(16);
    std::vector<uint256> preKeys;
    preKeys.reserve(8);

    std::vector<uint256> serialEmittedBuf;
    auto runOneSerial = [&](PassEntry const& entry,
                            int& changes,
                            std::vector<uint256>* writeSink) {
        if (writeSink)
        {
            writeSink->clear();
            view.setWriteObserver(writeSink);
        }
        if (config.shadowVerify)
        {
            serialEmittedBuf.clear();
            view.setEmittedTxSink(&serialEmittedBuf);
        }
        try
        {
            auto const res = applyTransaction(
                app, view, *entry.tx, certainRetry, tapNONE, j);
            if (writeSink)
                view.setWriteObserver(nullptr);
            if (config.shadowVerify)
            {
                view.setEmittedTxSink(nullptr);
                for (auto const& emittedId : serialEmittedBuf)
                {
                    app.getHashRouter().setFlags(emittedId, SF_EMITTED);
                    parallelEmittedIds.push_back(emittedId);
                }
            }

            switch (res)
            {
                case ApplyTransactionResult::Success:
                    txns.erase(entry.it);
                    ++changes;
                    break;

                case ApplyTransactionResult::Fail:
                    failed.insert(entry.txid);
                    txns.erase(entry.it);
                    break;

                case ApplyTransactionResult::Retry:
                    break;
            }
        }
        catch (std::exception const& ex)
        {
            if (writeSink)
                view.setWriteObserver(nullptr);
            if (config.shadowVerify)
                view.setEmittedTxSink(nullptr);
            JLOG(j.warn()) << "Transaction " << entry.txid
                           << " throws: " << ex.what();
            failed.insert(entry.txid);
            txns.erase(entry.it);
        }
    };

    for (int pass = 0; pass < LEDGER_TOTAL_PASSES; ++pass)
    {
        JLOG(j.debug()) << (certainRetry ? "Pass: " : "Final pass: ") << pass
                        << " begins (" << txns.size() << " transactions)";
        int changes = 0;

        passEntries.clear();
        passEntries.reserve(txns.size());

        for (auto it = txns.begin(); it != txns.end();)
        {
            auto const txid = it->first.getTXID();
            if (pass == 0 && built->txExists(txid))
            {
                it = txns.erase(it);
                continue;
            }
            passEntries.push_back(PassEntry{it, txid, it->second});
            ++it;
        }

        ApplyFlags const flags = certainRetry ? tapRETRY : tapNONE;
        std::size_t const total = passEntries.size();
        std::size_t pos = 0;

        // Adaptive batch threshold: bypass parallel dispatch on small ledgers
        // unless forceParallel is enabled (tests/benchmarks).
        bool serialRestOfPass = (total < 2) ||
            (!config.forceParallel && total < config.minBatchSize);

        while (pos < total)
        {
            if (serialRestOfPass)
            {
                auto const& entry = passEntries[pos++];
                ++st.totalAttempts;
                ++st.serialFallbackTxs;
                runOneSerial(entry, changes, nullptr);
                continue;
            }

            // Serial barrier for unaudited / ledger-global / pseudo tx types.
            if (!isParallelWaveCandidate(*passEntries[pos].tx))
            {
                auto const& entry = passEntries[pos++];
                ++st.totalAttempts;
                ++st.serialBarriers;
                runOneSerial(entry, changes, nullptr);
                continue;
            }

            // Build wave up to maxWaveSize, stopping before any serial barrier,
            // and pre-grouping obvious conflicts so colliding txs are chained
            // in canonical commit rather than wasted on speculative workers.
            std::size_t waveEnd = pos;
            std::size_t const limit = std::min(pos + maxWaveSize, total);

            std::unordered_set<uint256, Uint256FastHash> waveClaimedKeys;
            waveClaimedKeys.reserve((limit - pos) * 3);

            std::vector<std::size_t> specLocalIndices;
            specLocalIndices.reserve(limit - pos);

            while (waveEnd < limit &&
                   isParallelWaveCandidate(*passEntries[waveEnd].tx))
            {
                extractPreGroupKeys(*passEntries[waveEnd].tx, preKeys);
                bool collides = false;
                for (auto const& k : preKeys)
                {
                    if (waveClaimedKeys.find(k) != waveClaimedKeys.end())
                    {
                        collides = true;
                        break;
                    }
                }
                if (!collides)
                {
                    for (auto const& k : preKeys)
                        waveClaimedKeys.insert(k);
                    specLocalIndices.push_back(waveEnd - pos);
                }
                else
                {
                    // Still claim its keys so later txs touching any of its
                    // secondary accounts/books don't speculate past it.
                    for (auto const& k : preKeys)
                        waveClaimedKeys.insert(k);
                }
                ++waveEnd;
            }

            std::size_t const waveLen = waveEnd - pos;
            std::size_t const specCount = specLocalIndices.size();

            // Adaptive wave parallelism threshold: if pre-grouping found too
            // few independent transactions (e.g. single hot-account workload),
            // execute this wave serially without thread-pool overhead.
            if (!config.forceParallel && specCount < config.minWaveParallelism)
            {
                for (std::size_t localIdx = 0; localIdx < waveLen; ++localIdx)
                {
                    ++st.totalAttempts;
                    ++st.serialFallbackTxs;
                    runOneSerial(passEntries[pos + localIdx], changes, nullptr);
                }
                pos = waveEnd;
                continue;
            }

            ++st.waves;
            st.preGroupDeferrals += (waveLen - specCount);

            // Pre-allocate slots so &(*slots[i].tracker) stays valid across
            // all worker threads.
            std::vector<SpecSlot> slots(waveLen);

            auto const p1Start = std::chrono::steady_clock::now();
            // Phase 1: Speculative parallel execution of non-colliding txs
            // against immutable view.
            pool.dispatch(specCount, [&](std::size_t taskIdx) {
                std::size_t const localIdx = specLocalIndices[taskIdx];
                auto const& entry = passEntries[pos + localIdx];
                auto& slot = slots[localIdx];
                slot.tracker.emplace(&view);
                slot.specView.emplace(
                    &(*slot.tracker), kSpecOverlayBufferBytes);
                slot.specView->setEmittedTxSink(&slot.emittedTxIds);
                slot.executed = true;
                try
                {
                    slot.result =
                        apply(app, *slot.specView, *entry.tx, flags, j);
                }
                catch (std::exception const&)
                {
                    slot.threw = true;
                }
                slot.specView->setEmittedTxSink(nullptr);
            });

            auto const p1End = std::chrono::steady_clock::now();
            st.phase1Ms +=
                std::chrono::duration<double, std::milli>(p1End - p1Start)
                    .count();

            // Only maintain sorted write set if any speculative tx used succ().
            bool anySucc = false;
            for (std::size_t const localIdx : specLocalIndices)
            {
                if (slots[localIdx].tracker &&
                    !slots[localIdx].tracker->succRanges().empty())
                {
                    anySucc = true;
                    break;
                }
            }

            std::unordered_set<uint256, Uint256FastHash> committedWrites;
            committedWrites.reserve(waveLen * 4);
            std::set<uint256> committedWritesSorted;

            auto recordWrite = [&](uint256 const& k) {
                committedWrites.insert(k);
                if (anySucc)
                    committedWritesSorted.insert(k);
            };

            std::size_t waveRuntimeConflicts = 0;

            // Phase 2: Canonical order validation and commit.
            for (std::size_t localIdx = 0; localIdx < waveLen; ++localIdx)
            {
                auto const& entry = passEntries[pos + localIdx];
                auto& slot = slots[localIdx];
                ++st.totalAttempts;

                if (!slot.executed)
                {
                    // Pre-grouped colliding tx: execute directly on liveView
                    // in canonical order without wasted speculative work.
                    runOneSerial(entry, changes, &reexecWrites);
                    for (auto const& k : reexecWrites)
                        recordWrite(k);
                    continue;
                }

                bool const conflict = hasConflict(
                    slot,
                    entry.txid,
                    view,
                    committedWrites,
                    committedWritesSorted);

                if (!conflict)
                {
                    ++st.speculativeCommits;
                    for (auto const& emittedId : slot.emittedTxIds)
                    {
                        app.getHashRouter().setFlags(emittedId, SF_EMITTED);
                        if (config.shadowVerify)
                            parallelEmittedIds.push_back(emittedId);
                    }
                    if (slot.result.applied)
                    {
                        slot.specView->visitWrittenKeys(recordWrite);

                        auto [sTx, sMeta] = slot.specView->txRaw(entry.txid);
                        if (!view.open())
                        {
                            auto const txIndex =
                                static_cast<std::uint32_t>(view.txCount());
                            if (txIndex != 0 && slot.result.metadata)
                            {
                                auto newMeta = std::make_shared<Serializer>();
                                slot.result.metadata->addRaw(
                                    *newMeta, slot.result.ter, txIndex);
                                sMeta = std::move(newMeta);
                            }
                        }

                        slot.specView->applyStateOnly(view);
                        view.rawTxInsert(entry.txid, sTx, sMeta);

                        txns.erase(entry.it);
                        ++changes;
                    }
                    else if (
                        isTefFailure(slot.result.ter) ||
                        isTemMalformed(slot.result.ter) ||
                        isTelLocal(slot.result.ter))
                    {
                        failed.insert(entry.txid);
                        txns.erase(entry.it);
                    }
                    // else Retry: leave in txns
                }
                else
                {
                    ++waveRuntimeConflicts;
                    ++st.conflicts;
                    ++st.reexecutions;

                    runOneSerial(entry, changes, &reexecWrites);
                    for (auto const& k : reexecWrites)
                        recordWrite(k);
                }
            }

            auto const p2End = std::chrono::steady_clock::now();
            st.phase2Ms +=
                std::chrono::duration<double, std::milli>(p2End - p1End)
                    .count();
            pos = waveEnd;

            // Abort-rate circuit breaker: if >= 75% of speculatively executed
            // txs in a wave conflicted at runtime (e.g. hidden dynamic Hook or
            // DEX dependencies), fall back to serial for the rest of this pass.
            if (specCount >= 16 && waveRuntimeConflicts * 100 >= specCount * 75)
            {
                ++st.circuitBreakerTrips;
                serialRestOfPass = true;
            }
        }

        JLOG(j.debug()) << (certainRetry ? "Pass: " : "Final pass: ") << pass
                        << " completed (" << changes << " changes)";

        count += changes;

        if (!changes && !certainRetry)
            break;

        if (!changes || (pass >= LEDGER_RETRY_PASSES))
            certainRetry = false;
    }

    XRPL_ASSERT(
        txns.empty() || !certainRetry,
        "ripple::applyTransactions : retry transactions");

    // Shadow-verify: compare parallel result against the pre-run sequential
    // baseline (SHAMap state root, TxMeta bytes, and committed SF_EMITTED IDs).
    if (config.shadowVerify)
    {
        ++st.shadowChecks;
        bool ok = verifyShadowMatch(
            built,
            view,
            txns,
            failed,
            *shadowView,
            *shadowTxns,
            shadowFailed,
            j);
        if (ok && parallelEmittedIds != shadowEmittedIds)
        {
            JLOG(j.fatal())
                << "ParallelTx shadowVerify: SF_EMITTED txid list mismatch";
            ok = false;
        }
        if (!ok)
        {
            ++st.shadowMismatches;
            LogicError("ParallelTxExecutor shadowVerify detected mismatch");
        }
    }

    return count;
}

void
runOnParallelTxPool(
    std::size_t numThreads,
    std::size_t count,
    std::function<void(std::size_t)> const& fn)
{
    if (count == 0)
        return;
    if (numThreads <= 1 || count == 1)
    {
        for (std::size_t i = 0; i < count; ++i)
            fn(i);
        return;
    }
    getSharedPool(numThreads).dispatch(count, fn);
}

void
extractTxPreGroupKeys(STTx const& tx, std::vector<uint256>& out)
{
    extractPreGroupKeys(tx, out);
}

std::vector<OpenLedgerApplyResult>
applyOpenLedgerTxsParallel(
    Application& app,
    OpenView& view,
    std::vector<std::shared_ptr<STTx const>> const& txs,
    bool retry,
    ApplyFlags flags,
    beast::Journal j,
    ParallelExecConfig const& config,
    ParallelExecStats* stats)
{
    std::vector<OpenLedgerApplyResult> outcomes;
    outcomes.reserve(txs.size());
    if (txs.empty())
        return outcomes;

    ApplyFlags const txFlags = retry ? (flags | tapRETRY) : flags;

    auto classify = [](ApplyResult const& r) -> OpenLedgerApplyResult {
        if (r.applied || r.ter == terQUEUED)
            return OpenLedgerApplyResult::success;
        if (isTefFailure(r.ter) || isTemMalformed(r.ter) || isTelLocal(r.ter))
            return OpenLedgerApplyResult::failure;
        return OpenLedgerApplyResult::retry;
    };

    auto applyOneSerial =
        [&](std::shared_ptr<STTx const> const& tx,
            std::vector<uint256>* writeSink) -> OpenLedgerApplyResult {
        if (checkValidity(app.getHashRouter(), *tx, view.rules(), app.config())
                .first == Validity::SigGoodOnly)
            return OpenLedgerApplyResult::failure;
        if (writeSink)
        {
            writeSink->clear();
            view.setWriteObserver(writeSink);
        }
        auto const r = ripple::apply(app, view, *tx, txFlags, j);
        if (writeSink)
            view.setWriteObserver(nullptr);
        return classify(r);
    };

    if ((!config.forceParallel &&
         (config.numThreads <= 1 || txs.size() < config.minBatchSize)) ||
        config.numThreads == 0)
    {
        for (auto const& tx : txs)
            outcomes.push_back(applyOneSerial(tx, nullptr));
        return outcomes;
    }

    ParallelExecStats localStats;
    ParallelExecStats& st = stats ? *stats : localStats;

    std::size_t const maxWave =
        std::max<std::size_t>(config.numThreads * 8, 64);
    std::unordered_set<uint256, Uint256FastHash> waveKeys;
    waveKeys.reserve(maxWave * 4);
    std::vector<uint256> keyBuf;
    keyBuf.reserve(8);
    std::vector<std::uint8_t> sigGoodOnlyFlags;
    std::unordered_set<uint256, Uint256FastHash> committedWrites;
    std::set<uint256> committedWritesSorted;
    std::vector<uint256> reexecWrites;
    reexecWrites.reserve(16);

    bool serialRest = false;
    std::size_t cursor = 0;

    while (cursor < txs.size())
    {
        if (serialRest || !isParallelWaveCandidate(*txs[cursor]))
        {
            if (!serialRest)
                ++st.serialBarriers;
            else
                ++st.serialFallbackTxs;
            outcomes.push_back(applyOneSerial(txs[cursor], nullptr));
            ++cursor;
            continue;
        }

        // Build contiguous non-colliding wave starting at cursor.
        waveKeys.clear();
        std::size_t waveEnd = cursor;
        while (waveEnd < txs.size() && (waveEnd - cursor) < maxWave)
        {
            auto const& tx = *txs[waveEnd];
            if (!isParallelWaveCandidate(tx))
                break;
            extractPreGroupKeys(tx, keyBuf);
            bool collides = false;
            for (auto const& k : keyBuf)
            {
                if (waveKeys.find(k) != waveKeys.end())
                {
                    collides = true;
                    break;
                }
            }
            if (collides)
                break;
            for (auto const& k : keyBuf)
                waveKeys.insert(k);
            ++waveEnd;
        }

        std::size_t const waveLen = waveEnd - cursor;
        if (!config.forceParallel && waveLen < config.minWaveParallelism)
        {
            ++st.serialFallbackTxs;
            outcomes.push_back(applyOneSerial(txs[cursor], nullptr));
            ++cursor;
            continue;
        }

        ++st.waves;
        std::vector<SpecSlot> slots(waveLen);
        sigGoodOnlyFlags.assign(waveLen, 0);

        // Phase 1: Speculative parallel execution.
        auto const p1Start = std::chrono::steady_clock::now();
        runOnParallelTxPool(config.numThreads, waveLen, [&](std::size_t idx) {
            auto const& tx = *txs[cursor + idx];
            auto& slot = slots[idx];
            if (checkValidity(
                    app.getHashRouter(), tx, view.rules(), app.config())
                    .first == Validity::SigGoodOnly)
            {
                sigGoodOnlyFlags[idx] = 1;
                slot.executed = true;
                return;
            }
            slot.tracker.emplace(&view);
            slot.specView.emplace(&*slot.tracker, kSpecOverlayBufferBytes);
            slot.specView->setEmittedTxSink(&slot.emittedTxIds);
            try
            {
                slot.result =
                    ripple::apply(app, *slot.specView, tx, txFlags, j);
                slot.executed = true;
            }
            catch (std::exception const&)
            {
                slot.threw = true;
                slot.executed = true;
            }
        });
        auto const p1End = std::chrono::steady_clock::now();
        st.phase1Ms +=
            std::chrono::duration<double, std::milli>(p1End - p1Start).count();

        // Phase 2: Canonical sequential validation & commit.
        committedWrites.clear();
        committedWritesSorted.clear();
        auto recordWrite = [&](uint256 const& k) {
            if (committedWrites.insert(k).second)
                committedWritesSorted.insert(k);
        };

        std::size_t waveConflicts = 0;
        for (std::size_t idx = 0; idx < waveLen; ++idx)
        {
            auto const& tx = txs[cursor + idx];
            auto const txid = tx->getTransactionID();
            auto& slot = slots[idx];
            ++st.totalAttempts;

            if (sigGoodOnlyFlags[idx])
            {
                outcomes.push_back(OpenLedgerApplyResult::failure);
                continue;
            }

            if (!hasConflict(
                    slot, txid, view, committedWrites, committedWritesSorted))
            {
                ++st.speculativeCommits;
                if (slot.result.applied)
                {
                    for (auto const& emittedId : slot.emittedTxIds)
                        app.getHashRouter().setFlags(emittedId, SF_EMITTED);
                    slot.specView->visitWrittenKeys(recordWrite);
                    auto [sTx, sMeta] = slot.specView->txRaw(txid);
                    slot.specView->applyStateOnly(view);
                    view.rawTxInsert(txid, sTx, sMeta);
                }
                outcomes.push_back(classify(slot.result));
            }
            else
            {
                ++waveConflicts;
                ++st.conflicts;
                ++st.reexecutions;
                auto const res = applyOneSerial(tx, &reexecWrites);
                for (auto const& k : reexecWrites)
                    recordWrite(k);
                outcomes.push_back(res);
            }
        }
        auto const p2End = std::chrono::steady_clock::now();
        st.phase2Ms +=
            std::chrono::duration<double, std::milli>(p2End - p1End).count();

        cursor = waveEnd;

        if (waveLen >= 16 && waveConflicts * 100 >= waveLen * 75)
        {
            ++st.circuitBreakerTrips;
            serialRest = true;
        }
    }

    return outcomes;
}

std::size_t
applyTxQWaveParallel(
    Application& app,
    OpenView& view,
    std::vector<TxQWaveItem> const& wave,
    std::vector<TxQWaveOutcome>& outcomes,
    std::function<bool(std::size_t)> const& shouldApply,
    beast::Journal j,
    std::size_t numThreads)
{
    outcomes.clear();
    if (wave.empty())
        return 0;

    outcomes.resize(wave.size());
    std::vector<SpecSlot> slots(wave.size());
    auto const& rules = view.rules();
    bool const fixCanonicalize = rules.enabled(fixSTAmountCanonicalize);
    bool const fixUnivNumber = rules.enabled(fixUniversalNumber);

    // Phase 1: Speculative parallel execution against immutable view snapshot.
    runOnParallelTxPool(numThreads, wave.size(), [&](std::size_t idx) {
        auto const& item = wave[idx];
        auto& slot = slots[idx];
        auto& out = outcomes[idx];

        STAmountSO stAmountSO{fixCanonicalize};
        NumberSO stNumberSO{fixUnivNumber};

        slot.tracker.emplace(&view);
        slot.specView.emplace(&*slot.tracker, kSpecOverlayBufferBytes);
        slot.specView->setEmittedTxSink(&slot.emittedTxIds);

        try
        {
            PreflightResult const* pf = item.pfresult;
            if (pf->rules != rules || pf->flags != item.flags)
            {
                out.updatedPreflight.emplace(
                    preflight(app, rules, pf->tx, item.flags, pf->j));
                pf = &*out.updatedPreflight;
            }
            auto pcresult = preclaim(*pf, app, *slot.specView);
            slot.result = doApply(pcresult, app, *slot.specView);
            slot.executed = true;
        }
        catch (std::exception const&)
        {
            slot.threw = true;
            slot.executed = true;
        }
    });

    // Phase 2: Exact byFee_ sequential validation, fee-cutoff check, and
    // commit.
    std::unordered_set<uint256, Uint256FastHash> committedWrites;
    std::set<uint256> committedWritesSorted;
    auto recordWrite = [&](uint256 const& k) {
        if (committedWrites.insert(k).second)
            committedWritesSorted.insert(k);
    };
    std::vector<uint256> reexecWrites;
    reexecWrites.reserve(16);

    STAmountSO stAmountSO{fixCanonicalize};
    NumberSO stNumberSO{fixUnivNumber};

    std::size_t processed = 0;
    for (std::size_t idx = 0; idx < wave.size(); ++idx)
    {
        if (!shouldApply(idx))
            break;

        auto const& item = wave[idx];
        auto const txid = item.tx->getTransactionID();
        auto& slot = slots[idx];
        auto& out = outcomes[idx];

        if (!hasConflict(
                slot, txid, view, committedWrites, committedWritesSorted))
        {
            if (slot.result.applied)
            {
                for (auto const& emittedId : slot.emittedTxIds)
                    app.getHashRouter().setFlags(emittedId, SF_EMITTED);
                slot.specView->visitWrittenKeys(recordWrite);
                auto [sTx, sMeta] = slot.specView->txRaw(txid);
                slot.specView->applyStateOnly(view);
                view.rawTxInsert(txid, sTx, sMeta);
            }
            out.result = slot.result;
        }
        else
        {
            PreflightResult const* pf =
                out.updatedPreflight ? &*out.updatedPreflight : item.pfresult;
            if (pf->rules != rules || pf->flags != item.flags)
            {
                out.updatedPreflight.emplace(
                    preflight(app, rules, pf->tx, item.flags, pf->j));
                pf = &*out.updatedPreflight;
            }
            reexecWrites.clear();
            view.setWriteObserver(&reexecWrites);
            auto pcresult = preclaim(*pf, app, view);
            out.result = doApply(pcresult, app, view);
            view.setWriteObserver(nullptr);
            for (auto const& k : reexecWrites)
                recordWrite(k);
        }

        ++processed;
    }

    return processed;
}

}  // namespace ripple
