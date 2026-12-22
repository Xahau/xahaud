//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2018 Ripple Labs Inc.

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

#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/ledger/LedgerReplay.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/CanonicalTXSet.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/detail/Change.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/STTx.h>
#include <map>
#include <optional>

namespace ripple {

/* Generic buildLedgerImpl that dispatches to ApplyTxs invocable with signature
    void(OpenView&, std::shared_ptr<Ledger> const&)
   It is responsible for adding transactions to the open view to generate the
   new ledger. It is generic since the mechanics differ for consensus
   generated ledgers versus replayed ledgers.
*/
template <class ApplyTxs>
std::shared_ptr<Ledger>
buildLedgerImpl(
    std::shared_ptr<Ledger const> const& parent,
    NetClock::time_point closeTime,
    const bool closeTimeCorrect,
    NetClock::duration closeResolution,
    Application& app,
    beast::Journal j,
    ApplyTxs&& applyTxs)
{
    auto built = std::make_shared<Ledger>(*parent, closeTime);

    if (built->isFlagLedger() && built->rules().enabled(featureNegativeUNL))
    {
        built->updateNegativeUNL();
    }

    // Set up to write SHAMap changes to our database,
    //   perform updates, extract changes

    {
        OpenView accum(&*built);
        XRPL_ASSERT(
            !accum.open(), "ripple::buildLedgerImpl : valid ledger state");
        // The parent may have been acquired from the network (or replayed),
        // so neither the emitting hook nor TxQ::accept ran for it here and
        // the HashRouter lacks SF_EMITTED for its emitted txns. Re-derive the
        // flags from ledger state (flags only, null journal: accept already
        // logs). An emitted txn must still be in the emitted directory of the
        // ledger being built (Transactor preclaim). ttEMIT_FAILURE has no
        // such check, so the flag is its gate: safe because the flagged id is
        // the canonical pseudo-txn for this seq plus a real directory entry
        // whose LastLedgerSequence has passed, the id every node that opened
        // a ledger on this parent flags.
        TxQ::processEmittedDir(
            app, accum, nullptr, beast::Journal{beast::Journal::getNullSink()});
        applyTxs(accum, built);
        accum.apply(*built);
    }

    built->updateSkipList();
    {
        // Write the final version of all modified SHAMap
        // nodes to the node store to preserve the new LCL

        int const asf = built->stateMap().flushDirty(hotACCOUNT_NODE);
        int const tmf = built->txMap().flushDirty(hotTRANSACTION_NODE);
        JLOG(j.debug()) << "Flushed " << asf << " accounts and " << tmf
                        << " transaction nodes";
    }
    built->unshare();

    // Accept ledger
    XRPL_ASSERT(
        built->read(keylet::fees()),
        "ripple::buildLedgerImpl : valid ledger fees");
    built->setAccepted(closeTime, closeResolution, closeTimeCorrect);

    return built;
}

/** featureRNGV2: collapse the individual-form ttENTROPY items of a consensus
    set into one aggregate-form ttENTROPY.

    Every ttENTROPY is erased from txns, so none is retried or applied by the
    normal passes. An item contributes iff it is individual form, for this
    ledger, has a valid key that is on the UNLReport (when there is one), and
    is the first such item for its key. Everything else, including an
    aggregate-form item injected into the set, is ignored and its id put in
    failed: one bad item never voids the others.

    @return the aggregate, or nullopt if nothing contributed.
*/
static std::optional<STTx>
collapseEntropy(
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView const& view,
    beast::Journal j)
{
    // contributions by public key bytes, so they come out sorted
    std::map<Blob, STObject> contributions;

    for (auto it = txns.begin(); it != txns.end();)
    {
        if (it->second->getTxnType() != ttENTROPY)
        {
            ++it;
            continue;
        }

        auto const txid = it->first.getTXID();
        bool contributes = false;
        try
        {
            auto const& tx = *it->second;
            if (!tx.isFieldPresent(sfRandomDigests) &&
                tx.isFieldPresent(sfPublicKey) &&
                tx.isFieldPresent(sfNextRandomDigest) &&
                tx.getFieldU32(sfLedgerSequence) == view.seq())
            {
                auto pk = tx.getFieldVL(sfPublicKey);

                // Only the exact bytes a validator builds (as in
                // RCLConsensus::Adaptor::forcedTxOwner), which is everything
                // Change::preflight would have required of the item.
                STTx const canonical(ttENTROPY, [&](auto& obj) {
                    obj.setFieldU32(sfLedgerSequence, view.seq());
                    obj.setFieldVL(sfPublicKey, pk);
                    obj.setFieldH256(
                        sfNextRandomDigest,
                        tx.getFieldH256(sfNextRandomDigest));
                    if (tx.isFieldPresent(sfRandomData))
                        obj.setFieldH256(
                            sfRandomData, tx.getFieldH256(sfRandomData));
                });

                if (canonical.getTransactionID() == txid &&
                    publicKeyType(makeSlice(pk)) &&
                    Change::entropyKeyAllowed(view, makeSlice(pk)) &&
                    !contributions.count(pk))
                {
                    STObject entry(sfRandomDigestEntry);
                    entry.setFieldVL(sfPublicKey, pk);
                    entry.setFieldH256(
                        sfNextRandomDigest,
                        tx.getFieldH256(sfNextRandomDigest));
                    if (tx.isFieldPresent(sfRandomData))
                        entry.setFieldH256(
                            sfRandomData, tx.getFieldH256(sfRandomData));
                    contributions.emplace(std::move(pk), std::move(entry));
                    contributes = true;
                }
            }
        }
        catch (std::exception const& ex)
        {
            JLOG(j.warn()) << "Entropy " << txid << " throws: " << ex.what();
        }

        if (!contributes)
            failed.insert(txid);
        it = txns.erase(it);
    }

    if (contributions.empty())
        return std::nullopt;

    return STTx(ttENTROPY, [&](auto& obj) {
        obj.setFieldU32(sfLedgerSequence, view.seq());
        STArray digests(sfRandomDigests);
        for (auto& [pk, entry] : contributions)
            digests.push_back(std::move(entry));
        obj.setFieldArray(sfRandomDigests, digests);
    });
}

/** Apply a set of consensus transactions to a ledger.

  @param app Handle to application
  @param txns the set of transactions to apply,
  @param failed set of transactions that failed to apply
  @param view ledger to apply to
  @param j Journal for logging
  @return number of transactions applied; transactions to retry left in txns
*/

std::size_t
applyTransactions(
    Application& app,
    std::shared_ptr<Ledger const> const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j)
{
    bool certainRetry = true;
    std::size_t count = 0;

    // featureRNG: validator entropy contributions are applied before anything
    // else, so this ledger's seed is final before any Hook can draw from it.
    // Pseudo-transactions otherwise sort to an arbitrary position. Each is
    // attempted exactly once; one that fails is never retried later, where it
    // could change the seed after Hooks had drawn from it.
    if (view.rules().enabled(featureRNG) && view.rules().enabled(featureRNGV2))
    {
        // the ledger records one aggregate ttENTROPY, never the individual ones
        if (auto const agg = collapseEntropy(txns, failed, view, j))
        {
            try
            {
                if (applyTransaction(app, view, *agg, false, tapNONE, j) ==
                    ApplyTransactionResult::Success)
                    ++count;
            }
            catch (std::exception const& ex)
            {
                JLOG(j.warn()) << "Aggregate entropy throws: " << ex.what();
            }
        }
    }
    else if (view.rules().enabled(featureRNG))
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

    // Attempt to apply all of the retriable transactions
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

        // Accumulate changes.
        count += changes;

        // A non-retry pass made no changes
        if (!changes && !certainRetry)
            break;

        // Stop retriable passes
        if (!changes || (pass >= LEDGER_RETRY_PASSES))
            certainRetry = false;
    }

    // If there are any transactions left, we must have
    // tried them in at least one final pass
    XRPL_ASSERT(
        txns.empty() || !certainRetry,
        "ripple::applyTransactions : retry transactions");
    return count;
}

// Build a ledger from consensus transactions
std::shared_ptr<Ledger>
buildLedger(
    std::shared_ptr<Ledger const> const& parent,
    NetClock::time_point closeTime,
    const bool closeTimeCorrect,
    NetClock::duration closeResolution,
    Application& app,
    CanonicalTXSet& txns,
    std::set<TxID>& failedTxns,
    beast::Journal j)
{
    JLOG(j.debug()) << "Report: Transaction Set = " << txns.key() << ", close "
                    << closeTime.time_since_epoch().count()
                    << (closeTimeCorrect ? "" : " (incorrect)");

    return buildLedgerImpl(
        parent,
        closeTime,
        closeTimeCorrect,
        closeResolution,
        app,
        j,
        [&](OpenView& accum, std::shared_ptr<Ledger> const& built) {
            JLOG(j.debug())
                << "Attempting to apply " << txns.size() << " transactions";

            auto const applied =
                applyTransactions(app, built, txns, failedTxns, accum, j);

            if (!txns.empty() || !failedTxns.empty())
                JLOG(j.debug()) << "Applied " << applied << " transactions; "
                                << failedTxns.size() << " failed and "
                                << txns.size() << " will be retried.";
            else
                JLOG(j.debug()) << "Applied " << applied << " transactions.";
        });
}

// Build a ledger by replaying
std::shared_ptr<Ledger>
buildLedger(
    LedgerReplay const& replayData,
    ApplyFlags applyFlags,
    Application& app,
    beast::Journal j)
{
    auto const& replayLedger = replayData.replay();

    JLOG(j.debug()) << "Report: Replay Ledger " << replayLedger->info().hash;

    return buildLedgerImpl(
        replayData.parent(),
        replayLedger->info().closeTime,
        ((replayLedger->info().closeFlags & sLCF_NoConsensusTime) == 0),
        replayLedger->info().closeTimeResolution,
        app,
        j,
        [&](OpenView& accum, std::shared_ptr<Ledger> const& built) {
            for (auto& tx : replayData.orderedTxns())
                applyTransaction(app, accum, *tx.second, false, applyFlags, j);
        });
}

}  // namespace ripple
