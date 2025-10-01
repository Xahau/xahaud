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

#ifndef RIPPLE_APP_TX_TRANSACTOR_H_INCLUDED
#define RIPPLE_APP_TX_TRANSACTOR_H_INCLUDED

#include <xrpld/app/hook/applyHook.h>
#include <xrpld/app/tx/applySteps.h>
#include <xrpld/app/tx/detail/ApplyContext.h>

#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/WrappedSink.h>
#include <xrpl/ledger/PaymentSandbox.h>
#include <xrpl/ledger/detail/ApplyViewBase.h>
#include <xrpl/protocol/Permissions.h>
#include <xrpl/protocol/XRPAmount.h>

#include <variant>

namespace ripple {

/** State information when preflighting a tx. */
struct PreflightContext
{
public:
    Application& app;
    STTx const& tx;
    Rules const rules;
    ApplyFlags flags;
    std::optional<uint256 const> parentBatchId;
    beast::Journal const j;

    PreflightContext(
        Application& app_,
        STTx const& tx_,
        uint256 parentBatchId_,
        Rules const& rules_,
        ApplyFlags flags_,
        beast::Journal j_ = beast::Journal{beast::Journal::getNullSink()})
        : app(app_)
        , tx(tx_)
        , rules(rules_)
        , flags(flags_)
        , parentBatchId(parentBatchId_)
        , j(j_)
    {
        XRPL_ASSERT(
            (flags_ & tapBATCH) == tapBATCH, "Batch apply flag should be set");
    }

    PreflightContext(
        Application& app_,
        STTx const& tx_,
        Rules const& rules_,
        ApplyFlags flags_,
        beast::Journal j_ = beast::Journal{beast::Journal::getNullSink()})
        : app(app_), tx(tx_), rules(rules_), flags(flags_), j(j_)
    {
        XRPL_ASSERT(
            (flags_ & tapBATCH) == 0, "Batch apply flag should not be set");
    }

    PreflightContext&
    operator=(PreflightContext const&) = delete;
};

/** State information when determining if a tx is likely to claim a fee. */
struct PreclaimContext
{
public:
    Application& app;
    ReadView const& view;
    TER preflightResult;
    ApplyFlags flags;
    STTx const& tx;
    std::optional<uint256 const> const parentBatchId;
    beast::Journal const j;

    PreclaimContext(
        Application& app_,
        ReadView const& view_,
        TER preflightResult_,
        STTx const& tx_,
        ApplyFlags flags_,
        std::optional<uint256> parentBatchId_,
        beast::Journal j_ = beast::Journal{beast::Journal::getNullSink()})
        : app(app_)
        , view(view_)
        , preflightResult(preflightResult_)
        , flags(flags_)
        , tx(tx_)
        , parentBatchId(parentBatchId_)
        , j(j_)
    {
        XRPL_ASSERT(
            parentBatchId.has_value() == ((flags_ & tapBATCH) == tapBATCH),
            "Parent Batch ID should be set if batch apply flag is set");
    }

    PreclaimContext(
        Application& app_,
        ReadView const& view_,
        TER preflightResult_,
        STTx const& tx_,
        ApplyFlags flags_,
        beast::Journal j_ = beast::Journal{beast::Journal::getNullSink()})
        : PreclaimContext(
              app_,
              view_,
              preflightResult_,
              tx_,
              flags_,
              std::nullopt,
              j_)
    {
        XRPL_ASSERT(
            (flags_ & tapBATCH) == 0, "Batch apply flag should not be set");
    }

    PreclaimContext&
    operator=(PreclaimContext const&) = delete;
};

class TxConsequences;
struct PreflightResult;
// Needed for preflight specialization
class Change;
class Cron;

/** The hooks of one account that asked, through hook_again, to be executed
    again as weak: hook hash -> chain positions (0 based) it asked from. */
using AgainAsWeakRequests = std::map<uint256, std::set<uint8_t>>;

class Transactor
{
protected:
    ApplyContext& ctx_;
    beast::WrappedSink sink_;
    beast::Journal const j_;

    AccountID const account_;
    XRPAmount mPriorBalance{0};   // Balance before fees.
    XRPAmount mSourceBalance{0};  // Balance after fees.

    virtual ~Transactor() = default;
    Transactor(Transactor const&) = delete;
    Transactor&
    operator=(Transactor const&) = delete;

public:
    enum ConsequencesFactoryType { Normal, Blocker, Custom };

    /** Process the transaction. */
    ApplyResult
    operator()();

    ApplyView&
    view()
    {
        return ctx_.view();
    }

    ApplyView const&
    view() const
    {
        return ctx_.view();
    }

    /////////////////////////////////////////////////////
    /*
    These static functions are called from invoke_preclaim<Tx>
    using name hiding to accomplish compile-time polymorphism,
    so derived classes can override for different or extra
    functionality. Use with care, as these are not really
    virtual and so don't have the compiler-time protection that
    comes with it.
    */

    static NotTEC
    checkSeqProxy(ReadView const& view, STTx const& tx, beast::Journal j);

    static NotTEC
    checkPriorTxAndLastLedger(PreclaimContext const& ctx);

    static TER
    checkFee(PreclaimContext const& ctx, XRPAmount baseFee);

    static NotTEC
    checkSign(PreclaimContext const& ctx);

    static NotTEC
    checkBatchSign(PreclaimContext const& ctx);

    // Returns the fee in fee units, not scaled for load.
    static XRPAmount
    calculateBaseFee(ReadView const& view, STTx const& tx);

    // Returns a list of zero or more accounts which are
    // not the originator of the transaction but which are
    // stakeholders in the transaction. The bool parameter
    // determines whether or not the specified account has
    // permission for their hook/s to cause a rollback on
    // the transaction.
    static std::vector<std::pair<AccountID, bool>>
    getTransactionalStakeHolders(STTx const& tx);

    /* Do NOT define an invokePreflight function in a derived class.
       Instead, define:

        // Optional if the transaction is gated on an amendment that
        // isn't specified in transactions.macro
        static bool
        checkExtraFeatures(PreflightContext const& ctx);

        // Optional if the transaction uses any flags other than tfUniversal
        static std::uint32_t
        getFlagsMask(PreflightContext const& ctx);

        // Required, even if it just returns tesSUCCESS.
        static NotTEC
        preflight(PreflightContext const& ctx);

        // Optional, rarely needed, if the transaction does any expensive
        // checks after the signature is verified.
        static NotTEC preflightSigValidated(PreflightContext const& ctx);

       * Do not try to call preflight1 or preflight2 directly.
       * Do not check whether relevant amendments are enabled in preflight.
         Instead, define checkExtraFeatures.
       * Do not check flags in preflight. Instead, define getFlagsMask.
    */
    template <class T>
    static NotTEC
    invokePreflight(PreflightContext const& ctx);

    static TER
    preclaim(PreclaimContext const& ctx)
    {
        // Most transactors do nothing
        // after checkSeq/Fee/Sign.
        return tesSUCCESS;
    }

    static TER
    checkPermission(ReadView const& view, STTx const& tx);
    /////////////////////////////////////////////////////

    // Interface used by DeleteAccount
    static TER
    ticketDelete(
        ApplyView& view,
        AccountID const& account,
        uint256 const& ticketIndex,
        beast::Journal j);

    // Hooks

    static XRPAmount
    calculateHookChainFee(
        ReadView const& view,
        STTx const& tx,
        Keylet const& hookKeylet,
        bool isOutgoing,
        bool collectCallsOnly = false);

protected:
    void
    doHookCallback(std::shared_ptr<STObject const> const& provisionalMeta);

    TER
    doTSH(
        bool strong,  // only do strong TSH iff true, otheriwse only weak
        std::vector<std::pair<AccountID, bool>> tsh,
        hook::HookStateMap& stateMap,
        std::vector<hook::HookResult>& result,
        std::shared_ptr<STObject const> const& provisionalMeta);

    // Execute a hook "Again As Weak" is a feature that allows
    // a hook that which is being executed pre-application of the otxn
    // to request an additional post-application execution.
    void
    doAgainAsWeak(
        AccountID const& hookAccountID,
        AgainAsWeakRequests const& requests,
        hook::HookStateMap& stateMap,
        std::vector<hook::HookResult>& results,
        std::shared_ptr<STObject const> const& provisionalMeta);

    TER
    executeHookChain(
        std::shared_ptr<ripple::STLedgerEntry const> const& hookSLE,
        hook::HookStateMap& stateMap,
        std::vector<hook::HookResult>& results,
        ripple::AccountID const& account,
        bool strong,
        bool isOutgoing,
        std::shared_ptr<STObject const> const& provisionalMeta);

    void
    addWeakTSHFromBalanceChanges(detail::ApplyViewBase const& pv);

    // Touch an account (featureTouch). Under fix20261005 each account is
    // touched at most once per transaction.
    void
    touchOnce(AccountID const& id);

    // fix20261005: touch every account whose hook state finalizeHookState
    // wrote, so the transaction threads to the AccountRoot of each
    void
    touchHookStateOwners(std::set<AccountID> const& written);

    // Write the state map of a pass whose hooks cannot fail the transaction
    // (weak, again-as-weak, callback): all of it, or none of it if the ledger
    // refuses any entry. Returns whether it was written.
    bool
    commitHookState(hook::HookStateMap const& stateMap);

    // Discard every change made to the view, together with the record of
    // which accounts were touched in it.
    void
    discardView();

    // hooks amendment fields, these are unpopulated and unused unless
    // featureHooks is enabled
    int executedHookCount_ =
        0;  // record how many hooks have executed across the whole transactor
    std::set<AccountID>
        additionalWeakTSH_;  // any TSH that needs weak hook execution at the
                             // end of the transactor, who isn't able to be
                             // deduced until after apply i.e. pathing
                             // participants, crossed offers
    std::set<AccountID>
        touched_;  // fix20261005: accounts touched (featureTouch) in the
                   // current view. Never populated before the fix, emptied
                   // whenever the view is discarded.
    std::optional<STObject>
        emitFailureTxn_;  // fix20261005: for ttEMIT_FAILURE, the original
                          // emitted transaction, captured before doApply
                          // erases its ltEMITTED_TXN entry. Consumed by the
                          // callback in doHookCallback.

    // The post-apply pipeline of operator(): tec handling (reset),
    // invariants, balance rewards, weak hooks and commit.
    ApplyResult
    finishApply(
        TER result,
        bool hooksEnabled,
        std::map<AccountID, AgainAsWeakRequests>& aawMap,
        std::vector<std::pair<AccountID, bool>>& tsh);

    ///////////////////////////////////////////////////

    TER
    apply();

    explicit Transactor(ApplyContext& ctx);

    virtual void
    preCompute();

    virtual TER
    doApply() = 0;

    /** Compute the minimum fee required to process a transaction
        with a given baseFee based on the current server load.

        @param app The application hosting the server
        @param baseFee The base fee of a candidate transaction
            @see ripple::calculateBaseFee
        @param fees Fee settings from the current ledger
        @param flags Transaction processing fees
     */
    static XRPAmount
    minimumFee(
        Application& app,
        XRPAmount baseFee,
        Fees const& fees,
        ApplyFlags flags);

    // Returns the fee in fee units, not scaled for load.
    static XRPAmount
    calculateOwnerReserveFee(ReadView const& view, STTx const& tx);

    static NotTEC
    checkSign(
        ReadView const& view,
        ApplyFlags flags,
        AccountID const& idAccount,
        STObject const& sigObject,
        beast::Journal const j);

    // Base class always returns true
    static bool
    checkExtraFeatures(PreflightContext const& ctx);

    // Base class always returns tfUniversalMask
    static std::uint32_t
    getFlagsMask(PreflightContext const& ctx);

    // Base class always returns tesSUCCESS
    static NotTEC
    preflightSigValidated(PreflightContext const& ctx);

    static bool
    validDataLength(std::optional<Slice> const& slice, std::size_t maxLength);

    template <class T>
    static bool
    validNumericRange(std::optional<T> value, T max, T min = {});

    template <class T, class Unit>
    static bool
    validNumericRange(
        std::optional<T> value,
        unit::ValueUnit<Unit, T> max,
        unit::ValueUnit<Unit, T> min = {});

    // Check the signer(s) against the keys the account has in the ledger
    static NotTEC
    checkSingleSign(
        ReadView const& view,
        AccountID const& idSigner,
        AccountID const& idAccount,
        std::shared_ptr<SLE const> sleAccount,
        beast::Journal const j);

    static NotTEC
    checkMultiSign(
        ReadView const& view,
        ApplyFlags flags,
        AccountID const& id,
        STObject const& sigObject,
        beast::Journal const j);

private:
    std::pair<TER, XRPAmount>
    reset(XRPAmount fee);

    /**
     * Roll the transaction's effects back to a fee claim for `result` and
     * re-check the invariants against it.
     *
     * The transaction's effects are gone, so the invariants are re-run
     * against the fee claim alone, and a failure excludes the claim from the
     * ledger.
     *
     * @param result the tec result to record for the fee claim.
     * @param fee    the fee the transaction specified.
     *
     * @return `result` and the fee actually charged when the claim stands;
     *         tefINTERNAL when the fee could not be charged;
     *         tefINVARIANT_FAILED when the claim breaks an invariant.
     */
    std::pair<TER, XRPAmount>
    resetToFeeClaim(TER result, XRPAmount fee);

    /**
     * Replace the transaction's effects with those of a tecOVERSIZE result.
     *
     * That is a fee claim or, under fixOversizeFeeClaim, for a
     * pseudo-transaction its own effect without that of any Hook.
     *
     * @param fee the fee the transaction specified.
     *
     * @return tecOVERSIZE and the fee actually charged, or a tef code when
     *         the transaction cannot be applied (see resetToFeeClaim).
     */
    std::pair<TER, XRPAmount>
    resetOversize(XRPAmount fee);

    // Discard every change made to the view, but keep the record of the Hook
    // executions for the metadata. The record of the (discarded) emissions is
    // kept as well unless fixOversizeFeeClaim or fixResetHookEmissions is
    // enabled; the latter also sets each execution's sfHookEmitCount to 0.
    void
    discardViewKeepHookMetaData();

    TER
    consumeSeqProxy(SLE::pointer const& sleAccount);
    TER
    payFee();

    void trapTransaction(uint256) const;

    /** Performs early sanity checks on the account and fee fields.

        (And passes flagMask to preflight0)

        Do not try to call preflight1 from preflight() in derived classes. See
        the description of invokePreflight for details.
    */
    static NotTEC
    preflight1(PreflightContext const& ctx, std::uint32_t flagMask);

    /** Checks whether the signature appears valid

        Do not try to call preflight2 from preflight() in derived classes. See
        the description of invokePreflight for details.
    */
    static NotTEC
    preflight2(PreflightContext const& ctx);
};

inline bool
Transactor::checkExtraFeatures(PreflightContext const& ctx)
{
    return true;
}

/** Performs early sanity checks on the txid and flags */
NotTEC
preflight0(PreflightContext const& ctx, std::uint32_t flagMask);

namespace detail {

/** Checks the validity of the transactor signing key.
 *
 * Normally called from preflight1 with ctx.tx.
 */
NotTEC
preflightCheckSigningKey(STObject const& sigObject, beast::Journal j);

/** Checks the special signing key state needed for simulation
 *
 * Normally called from preflight2 with ctx.tx.
 */
std::optional<NotTEC>
preflightCheckSimulateKeys(
    ApplyFlags flags,
    STObject const& sigObject,
    beast::Journal j);
}  // namespace detail

// Defined in Change.cpp
template <>
NotTEC
Transactor::invokePreflight<Change>(PreflightContext const& ctx);

template <>
NotTEC
Transactor::invokePreflight<Cron>(PreflightContext const& ctx);

template <class T>
NotTEC
Transactor::invokePreflight(PreflightContext const& ctx)
{
    // Using this lookup does NOT require checking the fixDelegateV1_1. The data
    // exists regardless of whether it is enabled.
    auto const feature =
        Permission::getInstance().getTxFeature(ctx.tx.getTxnType());

    if (feature && !ctx.rules.enabled(*feature))
        return temDISABLED;

    if (!T::checkExtraFeatures(ctx))
        return temDISABLED;

    if (auto const ret = preflight1(ctx, T::getFlagsMask(ctx)))
        return ret;

    if (auto const ret = T::preflight(ctx))
        return ret;

    if (auto const ret = preflight2(ctx))
        return ret;

    return T::preflightSigValidated(ctx);
}

template <class T>
bool
Transactor::validNumericRange(std::optional<T> value, T max, T min)
{
    if (!value)
        return true;
    return value >= min && value <= max;
}

template <class T, class Unit>
bool
Transactor::validNumericRange(
    std::optional<T> value,
    unit::ValueUnit<Unit, T> max,
    unit::ValueUnit<Unit, T> min)
{
    return validNumericRange(value, max.value(), min.value());
}

inline static std::variant<uint32_t, uint256>
seqID(ReadView const& view, STTx const& tx)
{
    if (view.rules().enabled(featureHooks) && tx.isFieldPresent(sfEmitDetails))
        return tx.getTransactionID();

    // Every time-sequenced transaction has Sequence 0, so its SeqProxy
    // cannot tell one object from the next. Its transaction id can: sfTime
    // is strictly increasing per account, so no two ever share an id.
    if (view.rules().enabled(featureJsonTx) && tx.isTimeSequenced())
        return tx.getTransactionID();

    return tx.getSeqValue();
}

inline static std::variant<uint32_t, uint256>
seqID(ApplyContext const& ctx)
{
    return seqID(ctx.view(), ctx.tx);
}
}  // namespace ripple

#endif
