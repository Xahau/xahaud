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

#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/detail/ApplyContext.h>
#include <xrpld/app/tx/detail/InvariantCheck.h>
#include <xrpld/app/tx/detail/Transactor.h>
#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/TxFlags.h>

namespace ripple {

namespace {

// Forwards state changes to another RawView, but not destroyed XRP: an open
// ledger never destroys fees (see Transactor::finishApply).
class StateOnly final : public RawView
{
public:
    explicit StateOnly(RawView& to) : to_(to)
    {
    }

    void
    rawErase(std::shared_ptr<SLE> const& sle) override
    {
        to_.rawErase(sle);
    }

    void
    rawInsert(std::shared_ptr<SLE> const& sle) override
    {
        to_.rawInsert(sle);
    }

    void
    rawReplace(std::shared_ptr<SLE> const& sle) override
    {
        to_.rawReplace(sle);
    }

    void
    rawDestroyXRP(XRPAmount const&) override
    {
    }

private:
    RawView& to_;
};

}  // namespace

ApplyContext::ApplyContext(
    Application& app_,
    OpenView& base,
    STTx const& tx_,
    TER preclaimResult_,
    XRPAmount baseFee_,
    ApplyFlags flags,
    beast::Journal journal_)
    : app(app_)
    , tx(tx_)
    , preclaimResult(preclaimResult_)
    , baseFee(baseFee_)
    , journal(journal_)
    , base_(base)
    , flags_(flags)
{
    view_.emplace(&base_, flags_);

    // see endStrongPhase(). An inner transaction draws from its parent's
    // cursors (subledgerRng()).
    if (base_.rules().enabled(featureAtomicEmit) && !(flags_ & tapATOMIC_EMIT))
        rng_ =
            std::make_unique<SubledgerRng>(tx.getTransactionID(), base_.open());
}

void
ApplyContext::discard()
{
    // featureRNG: Hook draws are never undone. If this transaction (or one
    // of its inner transactions) drew from the RNG, the advanced state
    // survives the discard (as does the record of what its Hooks were
    // given), so a rollback cannot preserve an RNG state for whatever
    // executes next. Draws made after the strong phase are in the Random
    // object of the working view: read it before the view is dropped. Draws
    // made during the strong phase are still in the cursor (closeRng).
    std::optional<uint256> const randomData = view_->getRandomData();
    std::optional<uint256> rngState;
    if (randomData || subledgerRngDrawn())
    {
        if (auto const sle = view_->read(keylet::random()))
            rngState = sle->getFieldH256(sfRandomData);
    }

    // the working view may sit on a subledger: replace it before dropping
    // the subledgers
    view_.emplace(&base_, flags_);
    subledger_.reset();
    subledgerEntries_.clear();
    realSubledger_.reset();
    realEntries_.clear();
    indeterminate_ = false;
    diverged_ = false;

    if (randomData)
        view_->setRandomData(*randomData);

    if (rngState)
    {
        if (auto sle = view_->peek(keylet::random()))
        {
            sle->setFieldH256(sfRandomData, *rngState);
            view_->update(sle);
        }
    }

    closeRng();
}

ApplyOutcome
ApplyContext::apply(TER ter)
{
    // endStrongPhase() or discard() already did, on every path that leads
    // here from Transactor: no draw may ever be left out of the ledger
    closeRng();

    if (subledger_)
        return commitSubledger(ter);
    return view_->apply(base_, tx, ter, flags_ & tapDRY_RUN, journal);
}

SubledgerRng*
ApplyContext::subledgerRng(bool& shadow) const
{
    if (flags_ & tapATOMIC_EMIT)
    {
        shadow = base_.subledgerRngShadow();
        return base_.subledgerRng();
    }

    shadow = false;
    return rng_.get();
}

void
ApplyContext::closeRng()
{
    if (!rng_)
        return;

    if (rng_->realDrawn && rng_->real)
    {
        if (auto sle = view_->peek(keylet::random()))
        {
            sle->setFieldH256(sfRandomData, *rng_->real);
            view_->update(sle);
        }
    }

    rngDrawn_ = rngDrawn_ || rng_->realDrawn;
    rng_.reset();
}

bool
ApplyContext::stillApplies(ReadView const& after) const
{
    auto const id = tx.getAccountID(sfAccount);
    auto const before = base_.read(keylet::account(id));
    auto const sle = after.read(keylet::account(id));

    // an account that did not exist (e.g. a first Import) must still not
    // exist, and one that did must not have been deleted
    if (!before || !sle)
        return !before && !sle;

    // e.g. an emitted TicketCreate moves the account's sequence: consuming
    // this transaction's sequence afterwards would move it back
    if (!isTesSuccess(Transactor::checkSeqProxy(after, tx, journal)))
        return false;

    // the fee is charged after the subledger (Transactor::apply)
    return sle->getFieldAmount(sfBalance).xrp() >=
        tx.getFieldAmount(sfFee).xrp();
}

std::shared_ptr<STObject const>
ApplyContext::makeSubledgerEntry(
    STTx const& stx,
    TxMeta const& meta,
    bool indeterminate) const
{
    auto entry = std::make_shared<STObject>(sfSubledgerTransaction);
    entry->setFieldH256(sfEmittedTxnID, stx.getTransactionID());
    if (indeterminate)
        entry->setFieldU32(sfFlags, stfIndeterminate);
    {
        Serializer s;
        stx.add(s);
        SerialIter sit(s.slice());
        entry->emplace_back(STObject(sit, sfEmittedTxn));
    }
    entry->emplace_back(meta.getAsObject());
    return entry;
}

ApplyContext::SubledgerResult
ApplyContext::applyToSubledger(std::shared_ptr<STTx const> const& stx)
{
    XRPL_ASSERT(
        !(flags_ & tapATOMIC_EMIT),
        "ripple::ApplyContext::applyToSubledger : not inside a subledger");

    // emit_atomic is only reachable during the strong phase
    if (!rng_)
    {
        // LCOV_EXCL_START
        UNREACHABLE(
            "ripple::ApplyContext::applyToSubledger : in the strong phase");
        return {tefINTERNAL, nullptr};
        // LCOV_EXCL_STOP
    }

    // The working view buffers whole entries, so the subledger must not
    // change underneath anything it holds. It holds nothing: whatever this
    // transaction writes during the strong phase is deferred to the end of
    // it (the RNG draws, see endStrongPhase(); the TSH TouchCounts, see
    // Transactor::doTSH). Refuse the inner transaction rather than move a
    // change that belongs to no transaction into the subledger.
    if (view_->size() != 0)
    {
        JLOG(journal.error())
            << "Subledger[" << tx.getTransactionID()
            << "]: the transaction has pending changes of its own";
        return {tefINTERNAL, nullptr};
    }

    if (!subledger_)
        subledger_ = std::make_unique<OpenView>(subledger_view, base_);

    // continue on top of the subledger, and forget the entries the working
    // view only read: they are about to go stale
    view_->rebase(subledger_.get());

    auto const id = stx->getTransactionID();

    // The visible application. No tapDRY_RUN: the inner must really apply
    // to the child (the whole subledger is discarded or committed with this
    // transaction, which honours tapDRY_RUN). No tapRETRY / tapFAIL_HARD: a
    // tec inner is final. Its Hooks draw from the shadow RNG.
    rng_->shadowDrawn = false;
    OpenView child(closed_view, *subledger_, rng_.get(), /*shadow=*/true);
    auto const result =
        ripple::apply(app, child, *stx, tapATOMIC_EMIT, journal);

    if (!result.applied)
    {
        JLOG(journal.debug())
            << "Subledger[" << tx.getTransactionID() << "]: " << id
            << " not applied: " << transToken(result.ter);
        return {result.ter, nullptr};
    }

    if (!stillApplies(child))
    {
        JLOG(journal.debug())
            << "Subledger[" << tx.getTransactionID() << "]: " << id
            << " refused: the transaction could not be applied after it";
        return {result.ter, nullptr};
    }

    // the child is closed, so metadata is always generated
    if (!result.metadata)
    {
        // LCOV_EXCL_START
        UNREACHABLE(
            "ripple::ApplyContext::applyToSubledger : missing metadata");
        return {tefINTERNAL, nullptr};
        // LCOV_EXCL_STOP
    }

    // Taint by order only: whether the real outcome turns out to differ must
    // never reach the Hooks.
    if (rng_->shadowDrawn)
        indeterminate_ = true;

    // The real application, needed once the subledgers can differ: this
    // inner drew (the subledgers fork here, from the subledger as it is
    // before this inner), or they already have.
    if (indeterminate_ && !diverged_)
    {
        OpenView& realBase = realSubledger_ ? *realSubledger_ : *subledger_;
        OpenView realChild(closed_view, realBase, rng_.get(), false);
        auto const real =
            ripple::apply(app, realChild, *stx, tapATOMIC_EMIT, journal);

        if (!real.applied || !real.metadata || !stillApplies(realChild))
        {
            JLOG(journal.debug())
                << "Subledger[" << tx.getTransactionID() << "]: " << id
                << " could not be applied to the real subledger: "
                << transToken(real.ter);
            diverged_ = true;
        }
        else
        {
            if (!realSubledger_)
            {
                // fork: the subledgers were the same up to this inner (the
                // copy shares the unchanged entries, which are never modified
                // in place)
                realSubledger_ = std::make_unique<OpenView>(*subledger_);
                realEntries_ = subledgerEntries_;
            }
            realChild.apply(*realSubledger_);
            realEntries_.push_back(
                makeSubledgerEntry(*stx, *real.metadata, true));
        }
    }

    child.apply(*subledger_);

    auto entry = makeSubledgerEntry(*stx, *result.metadata, indeterminate_);
    subledgerEntries_.push_back(entry);
    // keep the provisional metadata in step with what is visible
    syncSubledgerMetaData();

    JLOG(journal.trace()) << "Subledger[" << tx.getTransactionID()
                          << "]: " << id
                          << " applied: " << transToken(result.ter)
                          << (indeterminate_ ? " (indeterminate)" : "");
    return {result.ter, std::move(entry)};
}

bool
ApplyContext::endStrongPhase()
{
    if (diverged_)
    {
        JLOG(journal.debug())
            << "Subledger[" << tx.getTransactionID() << "]: diverged";
        return false;
    }

    if (realSubledger_)
    {
        // nothing is buffered (see applyToSubledger()), so the working view
        // can simply move over
        if (view_->size() != 0 || !stillApplies(*realSubledger_))
        {
            JLOG(journal.debug()) << "Subledger[" << tx.getTransactionID()
                                  << "]: cannot continue on the real subledger";
            return false;
        }

        view_->rebase(realSubledger_.get());
        subledger_ = std::move(realSubledger_);
        subledgerEntries_ = std::move(realEntries_);
        realEntries_.clear();
        syncSubledgerMetaData();

        JLOG(journal.trace()) << "Subledger[" << tx.getTransactionID()
                              << "]: continuing on the real subledger";
    }

    closeRng();
    return true;
}

ApplyOutcome
ApplyContext::commitSubledger(TER ter)
{
    // Every path that turns a transaction with a subledger into a tec goes
    // through discard(), which drops it: reset() on a doApply tec, invariant
    // failure or oversize, and the dedicated weak-phase oversize block in
    // Transactor::finishApply.
    XRPL_ASSERT(
        isTesSuccess(ter),
        "ripple::ApplyContext::commitSubledger : transaction succeeded");
    // endStrongPhase() ran
    XRPL_ASSERT(
        !realSubledger_,
        "ripple::ApplyContext::commitSubledger : subledger is concrete");

    bool const dryRun = flags_ & tapDRY_RUN;

    if (base_.open() && !dryRun)
    {
        // An open ledger's transaction list is what gets proposed, so only
        // this transaction may enter it: fold the subledger's state, then
        // apply this transaction on top. No metadata is built here, so
        // nothing can refuse the transaction after the fold.
        StateOnly to(base_);
        subledger_->applyState(to);
        return view_->apply(base_, tx, ter, false, journal);
    }

    // Apply this transaction to the subledger like any other, after its
    // inner transactions, then fold the subledger into the base with its
    // transactions. Nothing reaches the base if this transaction's metadata
    // is too large (the caller discards), or in a dry run.
    auto outcome = view_->apply(*subledger_, tx, ter, dryRun, journal);
    if (!outcome.metaDataTooLarge && !dryRun)
        subledger_->apply(base_);
    return outcome;
}

void
ApplyContext::syncSubledgerMetaData()
{
    // the inner transactions are in the ledger's transaction list with
    // their own metadata: only refer to them
    std::vector<STObject> subledger;
    subledger.reserve(subledgerEntries_.size());
    for (auto const& entry : subledgerEntries_)
    {
        STObject ref(sfSubledgerTransaction);
        ref.setFieldH256(sfEmittedTxnID, entry->getFieldH256(sfEmittedTxnID));
        if (entry->isFieldPresent(sfFlags))
            ref.setFieldU32(sfFlags, entry->getFieldU32(sfFlags));
        subledger.push_back(std::move(ref));
    }
    view_->setSubledgerMetaData(std::move(subledger));
}

std::size_t
ApplyContext::size()
{
    return view_->size();
}

void
ApplyContext::visit(std::function<void(
                        uint256 const&,
                        bool,
                        std::shared_ptr<SLE const> const&,
                        std::shared_ptr<SLE const> const&)> const& func)
{
    view_->visit(viewBase(), func);
}

TER
ApplyContext::failInvariantCheck(TER const result)
{
    // If we already failed invariant checks before and we are now attempting to
    // only charge a fee, and even that fails the invariant checks something is
    // very wrong. We switch to tefINVARIANT_FAILED, which does NOT get included
    // in a ledger.

    return (result == tecINVARIANT_FAILED || result == tefINVARIANT_FAILED)
        ? TER{tefINVARIANT_FAILED}
        : TER{tecINVARIANT_FAILED};
}

template <std::size_t... Is>
TER
ApplyContext::checkInvariantsHelper(
    TER const result,
    XRPAmount const fee,
    std::index_sequence<Is...>)
{
    try
    {
        auto checkers = getInvariantChecks();

        // call each check's per-entry method
        visit([&checkers](
                  uint256 const& index,
                  bool isDelete,
                  std::shared_ptr<SLE const> const& before,
                  std::shared_ptr<SLE const> const& after) {
            (..., std::get<Is>(checkers).visitEntry(isDelete, before, after));
        });

        // Note: do not replace this logic with a `...&&` fold expression.
        // The fold expression will only run until the first check fails (it
        // short-circuits). While the logic is still correct, the log
        // message won't be. Every failed invariant should write to the log,
        // not just the first one.
        std::array<bool, sizeof...(Is)> finalizers{
            {std::get<Is>(checkers).finalize(
                tx, result, fee, *view_, journal)...}};

        // call each check's finalizer to see that it passes
        if (!std::all_of(
                finalizers.cbegin(), finalizers.cend(), [](auto const& b) {
                    return b;
                }))
        {
            JLOG(journal.fatal())
                << "Transaction has failed one or more invariants: "
                << to_string(tx.getJson(JsonOptions::none));

            return failInvariantCheck(result);
        }
    }
    catch (std::exception const& ex)
    {
        JLOG(journal.fatal())
            << "Transaction caused an exception in an invariant"
            << ", ex: " << ex.what()
            << ", tx: " << to_string(tx.getJson(JsonOptions::none));

        return failInvariantCheck(result);
    }

    return result;
}

TER
ApplyContext::checkInvariants(TER const result, XRPAmount const fee)
{
    XRPL_ASSERT(
        isTesSuccess(result) || isTecClaim(result),
        "ripple::ApplyContext::checkInvariants : is tesSUCCESS or tecCLAIM");

    return checkInvariantsHelper(
        result,
        fee,
        std::make_index_sequence<std::tuple_size<InvariantChecks>::value>{});
}

}  // namespace ripple
