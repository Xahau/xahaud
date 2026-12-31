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

#include <xrpld/app/hook/applyHook.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/CredentialHelpers.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/LoadFeeTrack.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/detail/NFTokenUtils.h>
#include <xrpld/app/tx/detail/SetHook.h>
#include <xrpld/app/tx/detail/SignerEntries.h>
#include <xrpld/app/tx/detail/Transactor.h>
#include <xrpld/core/Config.h>
#include <xrpld/ledger/PaymentSandbox.h>
#include <xrpld/ledger/Sandbox.h>
#include <xrpld/ledger/View.h>
#include <xrpld/ledger/detail/ApplyViewBase.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/JSONTxSignatures.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/STAccount.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/UintTypes.h>
#include <limits>
#include <set>
#include <tuple>

namespace ripple {

/** Performs early sanity checks on the txid */
NotTEC
preflight0(PreflightContext const& ctx, std::uint32_t flagMask)
{
    if (ctx.tx.isFieldPresent(sfEmitDetails) || isPseudoTx(ctx.tx))
    {
        // all emitted and pseudo transactions are free to pass, do not need
        // network id
    }
    else
    {
        uint32_t nodeNID = ctx.app.config().NETWORK_ID;
        std::optional<uint32_t> txNID = ctx.tx[~sfNetworkID];

        if (nodeNID <= 1024)
        {
            // legacy networks have ids less than 1024, these networks cannot
            // specify NetworkID in txn
            if (txNID)
                return telNETWORK_ID_MAKES_TX_NON_CANONICAL;
        }
        else
        {
            // new networks both require the field to be present and require it
            // to match
            if (!txNID)
                return telREQUIRES_NETWORK_ID;

            if (*txNID != nodeNID)
                return telWRONG_NETWORK;
        }
    }

    auto const txID = ctx.tx.getTransactionID();

    if (txID == beast::zero)
    {
        JLOG(ctx.j.warn())
            << "applyTransaction: transaction id may not be zero";
        return temINVALID;
    }

    if (ctx.tx.getFlags() & flagMask)
    {
        JLOG(ctx.j.debug())
            << ctx.tx.peekAtField(sfTransactionType).getFullText()
            << ": invalid flags.";
        return temINVALID_FLAG;
    }

    return tesSUCCESS;
}

namespace detail {

/** Checks the validity of the transactor signing key.
 *
 * Normally called from preflight1.
 */
NotTEC
preflightCheckSigningKey(STObject const& sigObject, beast::Journal j)
{
    if (auto const spk = sigObject.getFieldVL(sfSigningPubKey);
        !spk.empty() && !publicKeyType(makeSlice(spk)))
    {
        JLOG(j.debug()) << "preflightCheckSigningKey: invalid signing key";
        return temBAD_SIGNATURE;
    }
    return tesSUCCESS;
}

std::optional<NotTEC>
preflightCheckSimulateKeys(
    ApplyFlags flags,
    STObject const& sigObject,
    beast::Journal j)
{
    if (flags & tapDRY_RUN)  // simulation
    {
        std::optional<Slice> const signature = sigObject[~sfTxnSignature];
        if (signature && !signature->empty())
        {
            // NOTE: This code should never be hit because it's checked in the
            // `simulate` RPC
            return temINVALID;  // LCOV_EXCL_LINE
        }

        if (!sigObject.isFieldPresent(sfSigners))
        {
            // no signers, no signature - a valid simulation
            return tesSUCCESS;
        }

        for (auto const& signer : sigObject.getFieldArray(sfSigners))
        {
            if (signer.isFieldPresent(sfTxnSignature) &&
                !signer[sfTxnSignature].empty())
            {
                // NOTE: This code should never be hit because it's
                // checked in the `simulate` RPC
                return temINVALID;  // LCOV_EXCL_LINE
            }
        }

        Slice const signingPubKey = sigObject[sfSigningPubKey];
        if (!signingPubKey.empty())
        {
            // trying to single-sign _and_ multi-sign a transaction
            return temINVALID;
        }
        return tesSUCCESS;
    }
    return {};
}

}  // namespace detail

/** Performs early sanity checks on the account and fee fields */
NotTEC
Transactor::preflight1(PreflightContext const& ctx, std::uint32_t flagMask)
{
    // This is inappropriate in preflight0, because only Change transactions
    // skip this function, and those do not allow an sfTicketSequence field.
    if (ctx.tx.isFieldPresent(sfTicketSequence) &&
        !ctx.rules.enabled(featureTicketBatch))
    {
        return temMALFORMED;
    }

    // sfTime and sfJsonTxDelta are common fields, so every transaction type
    // can carry them the moment this binary ships. A node on an older build
    // cannot parse them, so accepting one into a ledger before the amendment
    // activates would split consensus.
    if (ctx.tx.isFieldPresent(sfTime) || ctx.tx.isFieldPresent(sfJsonTxDelta))
    {
        if (!ctx.rules.enabled(featureJsonTx))
            return temDISABLED;

        // unsanitize_jsontx refuses anything larger, so a bigger delta is
        // only ever ledger weight that can never verify
        if (ctx.tx.isFieldPresent(sfJsonTxDelta) &&
            ctx.tx.getFieldVL(sfJsonTxDelta).size() > jsontx_max_diff)
            return temMALFORMED;

        // Emitted transactions carry their own replay protection
        // (sfEmitDetails) and never a signature, so neither field has a
        // meaning on one.
        if (ctx.tx.isFieldPresent(sfEmitDetails))
            return temMALFORMED;
    }

    if (auto const time = ctx.tx[~sfTime])
    {
        // Past this sfTime has no preimage spelling, and nothing in the
        // validity window is anywhere near it; refusing it here keeps an
        // absurd Time from being held and retried as terPRE_SEQ.
        if (*time > jsontx_max_time)
            return temMALFORMED;
    }

    // This must come before the early return for emitted transactions below,
    // which would otherwise skip it.
    if (ctx.tx.isFieldPresent(sfHookName) &&
        ctx.rules.enabled(fixNamedHooksValidation))
    {
        if (!ctx.rules.enabled(featureHooks) ||
            !ctx.rules.enabled(featureNamedHooks))
            return temMALFORMED;

        auto const& name = ctx.tx.getFieldVL(sfHookName);

        if (name.size() == 0)
            return temMALFORMED;
        if (!SetHook::validateHookName(name, ctx.j))
            return temMALFORMED;
    }

    if (auto const ret = preflight0(ctx, flagMask))
        return ret;

    auto const id = ctx.tx.getAccountID(sfAccount);
    if (id == beast::zero)
    {
        JLOG(ctx.j.warn()) << "preflight1: bad account id";
        return temBAD_SRC_ACCOUNT;
    }

    // No point in going any further if the transaction fee is malformed.
    auto const fee = ctx.tx.getFieldAmount(sfFee);
    if (!fee.native() || fee.negative() || !isLegalAmount(fee.xrp()))
    {
        JLOG(ctx.j.debug()) << "preflight1: invalid fee";
        return temBAD_FEE;
    }

    // if a hook emitted this transaction we bypass signature checks
    // there is a bar to circularing emitted transactions on the network
    // in their prevalidated form so this is safe
    if (ctx.rules.enabled(featureHooks) && hook::isEmittedTxn(ctx.tx))
    {
        if ((ctx.app.getHashRouter().getFlags(ctx.tx.getTransactionID()) &
             SF_EMITTED) ||
            (ctx.flags & tapPREFLIGHT_EMIT))
        {
            if (ctx.tx.getSeqProxy().isTicket() &&
                ctx.tx.isFieldPresent(sfAccountTxnID))
                return temINVALID;

            return tesSUCCESS;
        }
        else
        {
            // If somehow we end up attempting to apply a transaction that
            // wasn't placed via the emission directory then we will do a local
            // failure. We don't want to broadcast this failure, rather we want
            // to catch up to the network. We also don't want to fail this
            // transaction because somehow it might end up being locally
            // produced. It's assumed this can only happen due to some strange
            // state in the local instance.
            return telNON_LOCAL_EMITTED_TXN;
        }
    }

    if (ctx.tx.isFieldPresent(sfHookName) &&
        !ctx.rules.enabled(fixNamedHooksValidation))
    {
        if (!ctx.rules.enabled(featureHooks) ||
            !ctx.rules.enabled(featureNamedHooks))
            return temMALFORMED;

        auto const& name = ctx.tx.getFieldVL(sfHookName);

        if (name.size() == 0 && ctx.rules.enabled(fix20260929))
            return temMALFORMED;
        if (!SetHook::validateHookName(name, ctx.j))
            return temMALFORMED;
    }

    if (auto const ret = detail::preflightCheckSigningKey(ctx.tx, ctx.j))
        return ret;

    // An AccountTxnID field constrains transaction ordering more than the
    // Sequence field.  Tickets, on the other hand, reduce ordering
    // constraints.  Because Tickets and AccountTxnID work against one
    // another the combination is unsupported and treated as malformed.
    //
    // We return temINVALID for such transactions.
    if (ctx.tx.getSeqProxy().isTicket() &&
        ctx.tx.isFieldPresent(sfAccountTxnID))
        return temINVALID;

    return tesSUCCESS;
}

/** Checks whether the signature appears valid */
NotTEC
Transactor::preflight2(PreflightContext const& ctx)
{
    if (auto const ret =
            detail::preflightCheckSimulateKeys(ctx.flags, ctx.tx, ctx.j))
        // Skips following checks if the transaction is being simulated,
        // regardless of success or failure
        return *ret;

    auto const sigValid = checkValidity(
        ctx.app.getHashRouter(),
        ctx.tx,
        ctx.rules,
        ctx.app.config(),
        ctx.flags);
    if (sigValid.first == Validity::Refused)
        return temDISABLED;
    if (sigValid.first == Validity::SigBad)
    {
        JLOG(ctx.j.debug()) << "preflight2: bad signature. " << sigValid.second;
        return temINVALID;
    }
    return tesSUCCESS;
}

//------------------------------------------------------------------------------

PreflightContext::PreflightContext(
    Application& app_,
    STTx const& tx_,
    Rules const& rules_,
    ApplyFlags flags_,
    beast::Journal j_)
    : app(app_), tx(tx_), rules(rules_), flags(flags_), j(j_)
{
}

//------------------------------------------------------------------------------

Transactor::Transactor(ApplyContext& ctx)
    : ctx_(ctx), j_(ctx.journal), account_(ctx.tx.getAccountID(sfAccount))
{
}

// RH NOTE: this only computes one chain at a time, so if there is a receiving
// side to a txn then it must seperately be computed by a second call here
XRPAmount
Transactor::calculateHookChainFee(
    ReadView const& view,
    STTx const& tx,
    Keylet const& hookKeylet,
    bool isOutgoing,
    bool collectCallsOnly)
{
    std::shared_ptr<SLE const> hookSLE = view.read(hookKeylet);
    if (!hookSLE)
        return XRPAmount{0};

    XRPAmount fee{0};

    auto const& hooks = hookSLE->getFieldArray(sfHooks);

    for (auto const& hookObj : hooks)
    {
        if (!hookObj.isFieldPresent(sfHookHash))  // skip blanks
            continue;

        uint256 const& hash = hookObj.getFieldH256(sfHookHash);

        std::shared_ptr<SLE const> const& hookDef =
            view.read(keylet::hookDefinition(hash));

        // this is an edge case that happens when a hook is deleted and executed
        // at the same ledger the fee calculation for it can no longer occur
        if (!hookDef)
        {
            // LCOV_EXCL_START
            printf("calculateHookChainFee edge case\n");
            continue;
            // LCOV_EXCL_STOP
        }

        std::optional<Blob> const hookName = hookObj.isFieldPresent(sfHookName)
            ? std::optional<Blob>(hookObj.getFieldVL(sfHookName))
            : std::nullopt;

        uint32_t flags = 0;
        if (hookObj.isFieldPresent(sfFlags))
            flags = hookObj.getFieldU32(sfFlags);
        else
            flags = hookDef->getFieldU32(sfFlags);

        // check if the hook can fire
        uint256 hookOn = hook::getHookOn(
            hookObj, hookDef, isOutgoing ? sfHookOnOutgoing : sfHookOnIncoming);

        if (hook::canHook(tx, hookOn, hookName) &&
            (!collectCallsOnly || (flags & hook::hsfCOLLECT)))
        {
            XRPAmount const toAdd{hookDef->getFieldAmount(sfFee).xrp().drops()};

            // this overflow should never happen, if somehow it does
            // fee is set to the largest possible valid xrp value to force
            // fail the transaction
            if (fee + toAdd < fee)
                fee = XRPAmount{INITIAL_XRP.drops()};
            else
                fee += toAdd;
        }
    }

    return fee;
}

bool
Transactor::validDataLength(
    std::optional<Slice> const& slice,
    std::size_t maxLength)
{
    if (!slice)
        return true;
    return !slice->empty() && slice->length() <= maxLength;
}

std::uint32_t
Transactor::getFlagsMask(PreflightContext const& ctx)
{
    return tfUniversalMask;
}

NotTEC
Transactor::preflightSigValidated(PreflightContext const& ctx)
{
    return tesSUCCESS;
}

// Whether the sending account's hook chain executes on, and is charged to, a
// transaction that was not emitted.
//
// A SetManifest is authorized by the manifest's own keys, not by the account.
// Its envelope is unsigned and consumes no account sequence, so what keeps it
// from applying twice is the manifest sequence it stores (see
// SetManifest::preclaim). A hook that rejected it would claim the fee without
// storing anything, leaving the same transaction valid in later ledgers. Nor
// can its canonical Fee be raised to cover a hook chain. So the account's hooks
// do not execute on it.
static bool
executesOriginatorHooks(STTx const& tx)
{
    return tx.getTxnType() != ttMANIFEST_SET;
}

XRPAmount
Transactor::calculateBaseFee(ReadView const& view, STTx const& tx)
{
    // Returns the fee in fee units.

    // The computation has two parts:
    //  * The base fee, which is the same for most transactions.
    //  * The additional cost of each multisignature on the transaction.
    XRPAmount baseFee = view.fees().base;

    if (tx.getTxnType() == ttIMPORT)
    {
        XRPAmount const importFee = baseFee * 10;
        if (importFee > baseFee)
            baseFee = importFee;
    }

    // Each signer adds one more baseFee to the minimum required fee
    // for the transaction.
    std::size_t const signerCount =
        tx.isFieldPresent(sfSigners) ? tx.getFieldArray(sfSigners).size() : 0;

    XRPAmount hookExecutionFee{0};
    uint64_t burden{1};
    if (view.rules().enabled(featureHooks))
    {
        // if this is a "cleanup" txn we regard it as already paid up
        if (tx.getTxnType() == ttEMIT_FAILURE)
            return XRPAmount{0};

        // if the txn is an emitted txn then we add the callback fee
        // if the txn is NOT an emitted txn then we process the sending
        // account's hook chain
        if (tx.isFieldPresent(sfEmitDetails))
        {
            STObject const& emitDetails = const_cast<ripple::STTx&>(tx)
                                              .getField(sfEmitDetails)
                                              .downcast<STObject>();

            uint256 const& callbackHookHash =
                emitDetails.getFieldH256(sfEmitHookHash);

            std::shared_ptr<SLE const> hookDef =
                view.read(keylet::hookDefinition(callbackHookHash));

            if (hookDef && hookDef->isFieldPresent(sfHookCallbackFee))
            {
                XRPAmount const toAdd{
                    hookDef->getFieldAmount(sfHookCallbackFee).xrp().drops()};

                // this overflow should never happen, if somehow it does
                // fee is set to the largest possible valid xrp value to force
                // fail the transaction
                if (hookExecutionFee + toAdd < hookExecutionFee)
                    hookExecutionFee = XRPAmount{INITIAL_XRP.drops()};
                else
                    hookExecutionFee += toAdd;
            }

            XRPL_ASSERT(
                emitDetails.isFieldPresent(sfEmitBurden),
                "Transactor::calculateBaseFee : emit burden not present");

            burden = emitDetails.getFieldU64(sfEmitBurden);
        }
        else if (executesOriginatorHooks(tx))
            hookExecutionFee += calculateHookChainFee(
                view, tx, keylet::hook(tx.getAccountID(sfAccount)), true);

        // find any additional stakeholders whose hooks will be executed and
        // charged to this transaction
        std::vector<std::pair<AccountID, bool>> tsh =
            hook::getTransactionalStakeHolders(tx, view);

        for (auto& [tshAcc, canRollback] : tsh)
            if (canRollback)
                hookExecutionFee += calculateHookChainFee(
                    view, tx, keylet::hook(tshAcc), false);
    }

    XRPAmount accumulator = baseFee;

    if (view.rules().enabled(featureHooks) &&
        tx.isFieldPresent(sfHookParameters))
    {
        uint64_t paramBytes = 0;
        auto const& params = tx.getFieldArray(sfHookParameters);
        for (auto const& param : params)
        {
            // sizes only: read the fields in place instead of copying them
            auto const name = param[~sfHookParameterName];
            auto const value = param[~sfHookParameterValue];
            paramBytes +=
                (name ? name->size() : 0) + (value ? value->size() : 0);
        }
        accumulator += XRPAmount{static_cast<XRPAmount>(paramBytes)};
    }

    // fee based on memos, 1 drop per byte
    if (tx.isFieldPresent(sfMemos))
    {
        auto const& memos = tx.getFieldArray(sfMemos);
        for (auto const& memo : memos)
        {
            auto memoObj = dynamic_cast<STObject const*>(&memo);
            for (auto const& memoElement : *memoObj)
            {
                auto const charCount = const_cast<ripple::STBase&>(memoElement)
                                           .downcast<ripple::STBlob>()
                                           .size();

                // handle overflow (should be impossible)
                if (accumulator + charCount < accumulator)

                    return XRPAmount{INITIAL_XRP.drops()};

                accumulator += charCount;
            }
        }
    }

    // RH NOTE: hookExecutionFee = 0, burden = 1 if hooks is not enabled

    // The calculation is (baseFee * burden) + (signerCount * baseFee) +
    // hookExecutionFee + memoBytes To ensure there are no overflows or illegal
    // negatives we will do each operation with an overflow check between and if
    // there is a problem then return the highest possible fee to fail to the
    // transaction.
    //
    // The arithmetic is done unsigned and checked by division: comparing a
    // product with one of its factors does not detect every overflow, and a
    // signed overflow is undefined behaviour besides. No fee above the total
    // supply can be paid, so that is the ceiling at every step.
    std::uint64_t const ceiling =
        static_cast<std::uint64_t>(INITIAL_XRP.drops());
    XRPAmount const unpayable{INITIAL_XRP.drops()};

    if (accumulator.drops() < 0 || baseFee.drops() < 0 ||
        hookExecutionFee.drops() < 0 || burden == 0)
        return unpayable;

    std::uint64_t total = static_cast<std::uint64_t>(accumulator.drops());
    if (total > ceiling / burden)
        return unpayable;
    total *= burden;

    std::uint64_t const base = static_cast<std::uint64_t>(baseFee.drops());
    if (signerCount != 0 && base > ceiling / signerCount)
        return unpayable;
    total += signerCount * base;
    if (total > ceiling)
        return unpayable;

    std::uint64_t const hookFee =
        static_cast<std::uint64_t>(hookExecutionFee.drops());
    if (hookFee > ceiling)
        return unpayable;
    total += hookFee;
    if (total > ceiling)
        return unpayable;

    return XRPAmount{static_cast<XRPAmount::value_type>(total)};
}

// Returns the fee in fee units, not scaled for load.
XRPAmount
Transactor::calculateOwnerReserveFee(ReadView const& view, STTx const& tx)
{
    // Assumption: One reserve increment is typically much greater than one base
    // fee.
    // This check is in an assert so that it will come to the attention of
    // developers if that assumption is not correct. If the owner reserve is not
    // significantly larger than the base fee (or even worse, smaller), we will
    // need to rethink charging an owner reserve as a transaction fee.
    // TODO: This function is static, and I don't want to add more parameters.
    // When it is finally refactored to be in a context that has access to the
    // Application, include "app().overlay().networkID() > 2 ||" in the
    // condition.
    XRPL_ASSERT(
        view.fees().increment > view.fees().base * 100,
        "ripple::Transactor::calculateOwnerReserveFee : Owner reserve is "
        "reasonable");
    return view.fees().increment;
}

XRPAmount
Transactor::minimumFee(
    Application& app,
    XRPAmount baseFee,
    Fees const& fees,
    ApplyFlags flags)
{
    return scaleFeeLoad(baseFee, app.getFeeTrack(), fees, flags & tapUNLIMITED);
}

TER
Transactor::checkFee(PreclaimContext const& ctx, XRPAmount baseFee)
{
    if (!ctx.tx[sfFee].native())
        return temBAD_FEE;

    auto const feePaid = ctx.tx[sfFee].xrp();
    if (!isLegalAmount(feePaid) || feePaid < beast::zero)
        return temBAD_FEE;

    // Only check fee is sufficient when the ledger is open.
    if (ctx.view.open())
    {
        auto const feeDue =
            minimumFee(ctx.app, baseFee, ctx.view.fees(), ctx.flags);

        if (feePaid < feeDue)
        {
            JLOG(ctx.j.trace())
                << "Insufficient fee paid: " << to_string(feePaid) << "/"
                << to_string(feeDue);
            return telINSUF_FEE_P;
        }
    }

    if (feePaid == beast::zero)
        return tesSUCCESS;

    auto const id = ctx.tx.getAccountID(sfAccount);
    auto const sle = ctx.view.read(keylet::account(id));
    if (!sle)
    {
        if (ctx.tx.getTxnType() == ttIMPORT)
        {
            if (!ctx.tx.isFieldPresent(sfIssuer))
                return tesSUCCESS;
            else
            {
                JLOG(ctx.j.warn())
                    << "checkFee: "
                    << "Import transaction that specifies an Issuer must have "
                       "a fee and an existing account.";
            }
        }
        return terNO_ACCOUNT;
    }

    auto const balance = (*sle)[sfBalance].xrp();

    if (balance < feePaid)
    {
        JLOG(ctx.j.trace())
            << "Insufficient balance:" << " balance=" << to_string(balance)
            << " paid=" << to_string(feePaid);

        if ((balance > beast::zero) && !ctx.view.open())
        {
            // Closed ledger, non-zero balance, less than fee
            return tecINSUFF_FEE;
        }

        return terINSUF_FEE_B;
    }

    return tesSUCCESS;
}

TER
Transactor::payFee()
{
    auto const feePaid = ctx_.tx[sfFee].xrp();

    auto const sle = view().peek(keylet::account(account_));
    // RH NOTE: we don't need to check for ttIMPORT here because this function
    // is skipped if the sle doesn't exist
    if (!sle)
        return tefINTERNAL;

    // Deduct the fee, so it's not available during the transaction.
    // Will only write the account back if the transaction succeeds.

    mSourceBalance -= feePaid;
    sle->setFieldAmount(sfBalance, mSourceBalance);

    // VFALCO Should we call view().rawDestroyXRP() here as well?

    return tesSUCCESS;
}

NotTEC
Transactor::checkSeqProxy(
    ReadView const& view,
    STTx const& tx,
    beast::Journal j)
{
    auto const id = tx.getAccountID(sfAccount);

    auto const sle = view.read(keylet::account(id));

    SeqProxy const t_seqProx = tx.getSeqProxy();
    if (!sle)
    {
        if (view.rules().enabled(featureImport) &&
            tx.getTxnType() == ttIMPORT && t_seqProx.isSeq() &&
            tx[sfSequence] == 0)
        {
            JLOG(j.trace())
                << "applyTransaction: allowing first Import txn with seq=0 "
                << toBase58(id);
            return tesSUCCESS;
        }

        JLOG(j.trace())
            << "applyTransaction: delay: source account does not exist "
            << toBase58(id);
        return terNO_ACCOUNT;
    }

    // A manifest txn is derived deterministically from the manifest alone, so
    // it cannot depend on account state: preflight pins sfSequence to 0 and the
    // account sequence is neither checked here nor consumed below.
    if (view.rules().enabled(featureOnChainManifests) &&
        tx.getTxnType() == ttMANIFEST_SET)
        return tesSUCCESS;

    SeqProxy const a_seq = SeqProxy::sequence((*sle)[sfSequence]);

    // pass all emitted tx provided their seq is 0
    if (view.rules().enabled(featureHooks) && hook::isEmittedTxn(tx))
    {
        // this is more strictly enforced in the emit() hook api
        // here this is only acting as a sanity check in case of bugs
        if (!tx.isFieldPresent(sfFirstLedgerSequence))
            return tefINTERNAL;
        return tesSUCCESS;
    }

    // reserved for emitted tx only at this time
    if (tx.isFieldPresent(sfFirstLedgerSequence))
        return tefINTERNAL;

    // Replay protection comes from sfTime against sfLastTxnTime, which
    // checkPriorTxAndLastLedger enforces; the account Sequence is neither
    // checked here nor consumed.
    if (view.rules().enabled(featureJsonTx) && tx.isTimeSequenced())
        return tesSUCCESS;

    if (t_seqProx.isSeq())
    {
        if (tx.isFieldPresent(sfTicketSequence) &&
            view.rules().enabled(featureTicketBatch))
        {
            JLOG(j.trace()) << "applyTransaction: has both a TicketSequence "
                               "and a non-zero Sequence number";
            return temSEQ_AND_TICKET;
        }
        if (t_seqProx != a_seq)
        {
            if (a_seq < t_seqProx)
            {
                JLOG(j.trace())
                    << "applyTransaction: has future sequence number "
                    << "a_seq=" << a_seq << " t_seq=" << t_seqProx;
                return terPRE_SEQ;
            }
            // It's an already-used sequence number.
            JLOG(j.trace()) << "applyTransaction: has past sequence number "
                            << "a_seq=" << a_seq << " t_seq=" << t_seqProx;
            return tefPAST_SEQ;
        }
    }
    else if (t_seqProx.isTicket())
    {
        // Bypass the type comparison. Apples and oranges.
        if (a_seq.value() <= t_seqProx.value())
        {
            // If the Ticket number is greater than or equal to the
            // account sequence there's the possibility that the
            // transaction to create the Ticket has not hit the ledger
            // yet.  Allow a retry.
            JLOG(j.trace()) << "applyTransaction: has future ticket id "
                            << "a_seq=" << a_seq << " t_seq=" << t_seqProx;
            return terPRE_TICKET;
        }

        // Transaction can never succeed if the Ticket is not in the ledger.
        if (!view.exists(keylet::ticket(id, t_seqProx)))
        {
            JLOG(j.trace())
                << "applyTransaction: ticket already used or never created "
                << "a_seq=" << a_seq << " t_seq=" << t_seqProx;
            return tefNO_TICKET;
        }
    }

    return tesSUCCESS;
}

NotTEC
Transactor::checkPriorTxAndLastLedger(PreclaimContext const& ctx)
{
    auto const id = ctx.tx.getAccountID(sfAccount);

    auto const sle = ctx.view.read(keylet::account(id));

    bool const isFirstImport = !sle &&
        ctx.view.rules().enabled(featureImport) &&
        ctx.tx.getTxnType() == ttIMPORT && !ctx.tx.isFieldPresent(sfIssuer);

    if (!sle && !isFirstImport)
    {
        JLOG(ctx.j.trace())
            << "applyTransaction: delay: source account does not exist "
            << toBase58(id);
        return terNO_ACCOUNT;
    }

    if (ctx.tx.isFieldPresent(sfAccountTxnID))
    {
        if (isFirstImport ||
            sle->getFieldH256(sfAccountTxnID) !=
                ctx.tx.getFieldH256(sfAccountTxnID))
            return tefWRONG_PRIOR;
    }

    if (ctx.tx.isFieldPresent(sfLastLedgerSequence) &&
        (ctx.view.seq() > ctx.tx.getFieldU32(sfLastLedgerSequence)))
        return tefMAX_LEDGER;

    // sfTime stands in for LastLedgerSequence on every transaction carrying
    // it and, on a time-sequenced one, for the account Sequence too.
    if (auto const time = ctx.tx[~sfTime])
    {
        // milliseconds since the ripple epoch, like sfTime
        std::uint64_t const close =
            static_cast<std::uint64_t>(
                ctx.view.parentCloseTime().time_since_epoch().count()) *
            1000;

        // Expired: from here on this transaction can never apply, exactly as
        // for a LastLedgerSequence in the past. Written without adding to
        // *time, which arrives off the wire and could overflow.
        if (close > *time && close - *time > txTimeMaxAgeMs)
            return tefMAX_LEDGER;

        // Not valid yet. Retriable, as for a future sequence: a client clock
        // a little ahead of the network's is the common case.
        if (*time > close && *time - close > txTimeMaxFutureMs)
            return terPRE_SEQ;

        // Replay, for a time-sequenced transaction only. Strictly greater, so
        // no two of them share a Time, and the Time of every one ever applied
        // is at most sfLastTxnTime. With the window above, each is applied at
        // most once.
        //
        // A Sequence or a Ticket is replay protection already, so a
        // transaction sequenced by one is neither checked here nor recorded
        // in consumeSeqProxy: its Time is only a validity window. Were it
        // checked, it would have to apply in Time order among the account's
        // time-sequenced transactions as well as in Sequence order, and no
        // CanonicalTXSet order satisfies both for every set the open ledger
        // can accept, so consensus would drop transactions the open ledger
        // took.
        if (ctx.tx.isTimeSequenced() && sle &&
            sle->isFieldPresent(sfLastTxnTime) &&
            *time <= sle->getFieldU64(sfLastTxnTime))
            return tefPAST_SEQ;
    }

    if (ctx.view.txExists(ctx.tx.getTransactionID()))
        return tefALREADY;

    if (hook::isEmittedTxn(ctx.tx) && ctx.view.rules().enabled(featureHooks))
    {
        // check if the emitted txn exists on ledger and is in the emission
        // directory if not that's a re-apply so discard
        auto const kl = keylet::emittedTxn(ctx.tx.getTransactionID());
        auto const sleE = ctx.view.read(kl);
        if (!sleE)
            return tefNONDIR_EMIT;

        // lookup the page
        uint64_t const page = sleE->getFieldU64(sfOwnerNode);
        auto node = ctx.view.read(keylet::page(keylet::emittedDir(), page));

        if (!node)
        {
            JLOG(ctx.j.warn())
                << "applyTransaction: orphaned emitted txn detected. keylet="
                << to_string(kl.key);

            // RH TODO: work out how to safely delete the object
            return tefNONDIR_EMIT;
        }

        auto entries = node->getFieldV256(sfIndexes);
        auto it = std::find(entries.begin(), entries.end(), kl.key);
        if (entries.end() == it)
        {
            JLOG(ctx.j.warn()) << "applyTransaction: orphaned emitted txn "
                                  "detected (2). keylet="
                               << to_string(kl.key);

            // RH TODO: work out how to safely delete the object
            return tefNONDIR_EMIT;
        }
    }

    return tesSUCCESS;
}

TER
Transactor::consumeSeqProxy(SLE::pointer const& sleAccount)
{
    XRPL_ASSERT(
        sleAccount, "ripple::Transactor::consumeSeqProxy : non-null account");

    // do not update sequence of sfAccountTxnID for emitted tx
    if (ctx_.isEmittedTxn())
        return tesSUCCESS;

    // Manifest txns get the same treatment: pinned to sfSequence 0 and not
    // signed by the account, so they neither consume nor reset its sequence.
    // Doing so would be actively harmful -- the write below is
    // seqProx.value() + 1, which for a seq-0 txn sets the account sequence to
    // 1 and makes every previously used sequence replayable. Handling it here
    // rather than in apply() also covers reset(), which re-consumes on the
    // tec / failed-invariant path.
    if (view().rules().enabled(featureOnChainManifests) &&
        ctx_.tx.getTxnType() == ttMANIFEST_SET)
        return tesSUCCESS;

    // A time-sequenced transaction records its Time, which is what
    // checkPriorTxAndLastLedger's replay check reads; nothing else does (see
    // there). This runs in apply() and again in reset(), so a tec result is
    // covered too. It has Sequence 0 and no Ticket, so falling through would
    // write Sequence = 0 + 1 and make every sequence this account ever used
    // replayable.
    if (ctx_.tx.isTimeSequenced())
    {
        sleAccount->setFieldU64(sfLastTxnTime, ctx_.tx.getFieldU64(sfTime));
        return tesSUCCESS;
    }

    SeqProxy const seqProx = ctx_.tx.getSeqProxy();
    if (seqProx.isSeq())
    {
        // Note that if this transaction is a TicketCreate, then
        // the transaction will modify the account root sfSequence
        // yet again.
        sleAccount->setFieldU32(sfSequence, seqProx.value() + 1);
        return tesSUCCESS;
    }
    return ticketDelete(
        view(), account_, getTicketIndex(account_, seqProx), j_);
}

// Remove a single Ticket from the ledger.
TER
Transactor::ticketDelete(
    ApplyView& view,
    AccountID const& account,
    uint256 const& ticketIndex,
    beast::Journal j)
{
    // Delete the Ticket, adjust the account root ticket count, and
    // reduce the owner count.
    SLE::pointer const sleTicket = view.peek(keylet::ticket(ticketIndex));
    if (!sleTicket)
    {
        JLOG(j.fatal()) << "Ticket disappeared from ledger.";
        return tefBAD_LEDGER;
    }

    std::uint64_t const page{(*sleTicket)[sfOwnerNode]};
    if (!view.dirRemove(keylet::ownerDir(account), page, ticketIndex, true))
    {
        JLOG(j.fatal()) << "Unable to delete Ticket from owner.";
        return tefBAD_LEDGER;
    }

    // Update the account root's TicketCount.  If the ticket count drops to
    // zero remove the (optional) field.
    auto sleAccount = view.peek(keylet::account(account));
    if (!sleAccount)
    {
        JLOG(j.fatal()) << "Could not find Ticket owner account root.";
        return tefBAD_LEDGER;
    }

    if (auto ticketCount = (*sleAccount)[~sfTicketCount])
    {
        if (*ticketCount == 1)
            sleAccount->makeFieldAbsent(sfTicketCount);
        else
            ticketCount = *ticketCount - 1;
    }
    else
    {
        JLOG(j.fatal()) << "TicketCount field missing from account root.";
        return tefBAD_LEDGER;
    }

    // Update the Ticket owner's reserve.
    adjustOwnerCount(view, sleAccount, -1, j);

    // Remove Ticket from ledger.
    view.erase(sleTicket);
    return tesSUCCESS;
}

// check stuff before you bother to lock the ledger
void
Transactor::preCompute()
{
    XRPL_ASSERT(
        account_ != beast::zero,
        "ripple::Transactor::preCompute : nonzero account");
}

TER
Transactor::apply()
{
    preCompute();

    // If the transactor requires a valid account and the transaction doesn't
    // list one, preflight will have already a flagged a failure.
    auto const sle = view().peek(keylet::account(account_));

    // sle must exist except for transactions
    // that allow zero account. (and ttIMPORT)
    XRPL_ASSERT(
        sle != nullptr || account_ == beast::zero ||
            (view().rules().enabled(featureImport) &&
             ctx_.tx.getTxnType() == ttIMPORT &&
             !ctx_.tx.isFieldPresent(sfIssuer)),
        "ripple::Transactor::apply : non-null SLE or zero account");

    if (sle)
    {
        mPriorBalance = STAmount{(*sle)[sfBalance]}.xrp();
        mSourceBalance = mPriorBalance;

        TER result = consumeSeqProxy(sle);
        if (!isTesSuccess(result))
            return result;

        result = payFee();
        if (!isTesSuccess(result))
            return result;

        if (sle->isFieldPresent(sfAccountTxnID))
            sle->setFieldH256(sfAccountTxnID, ctx_.tx.getTransactionID());

        view().update(sle);
    }

    return doApply();
}

NotTEC
Transactor::checkSign(PreclaimContext const& ctx)
{
    // hook emitted transactions do not have signatures
    if (ctx.view.rules().enabled(featureHooks) && hook::isEmittedTxn(ctx.tx))
    {
        // ensure the txn was either emitted here or it's in preflight testing
        // during emission
        if ((ctx.app.getHashRouter().getFlags(ctx.tx.getTransactionID()) &
             SF_EMITTED) ||
            (ctx.flags & tapPREFLIGHT_EMIT))
            return tesSUCCESS;

        return telNON_LOCAL_EMITTED_TXN;
    }

    // wildcard network gets a free pass on all signatures
    if (ctx.tx.isFieldPresent(sfNetworkID) &&
        ctx.tx.getFieldU32(sfNetworkID) == 65535)
        return tesSUCCESS;

    // pass ttIMPORTs, their signatures are checked at the preflight against the
    // internal xpop txn
    if (ctx.view.rules().enabled(featureImport) &&
        ctx.tx.getTxnType() == ttIMPORT)
        return tesSUCCESS;

    // pass ttMANIFEST_SETs, their signatures are checked in preflight against
    // the manifest's internal key logic
    if (ctx.view.rules().enabled(featureOnChainManifests) &&
        ctx.tx.getTxnType() == ttMANIFEST_SET)
        return tesSUCCESS;

    if (ctx.flags & tapDRY_RUN)
    {
        // This code must be different for `simulate`
        // Since the public key may be empty even for single signing
        if (ctx.tx.isFieldPresent(sfSigners))
            return checkMultiSign(ctx);
        return checkSingleSign(ctx);
    }

    // If the pk is empty, then we must be multi-signing.
    if (ctx.tx.getSigningPubKey().empty())
        return checkMultiSign(ctx);

    return checkSingleSign(ctx);
}

NotTEC
Transactor::checkSingleSign(PreclaimContext const& ctx)
{
    // Check that the value in the signing key slot is a public key.
    auto const pkSigner = ctx.tx.getSigningPubKey();
    if (!(ctx.flags & tapDRY_RUN) && !publicKeyType(makeSlice(pkSigner)))
    {
        JLOG(ctx.j.trace())
            << "checkSingleSign: signing public key type is unknown";
        return tefBAD_AUTH;  // FIXME: should be better error!
    }

    // Look up the account.
    auto const idAccount = ctx.tx.getAccountID(sfAccount);
    auto const sleAccount = ctx.view.read(keylet::account(idAccount));

    if (!sleAccount)
        return terNO_ACCOUNT;

    // This ternary is only needed to handle `simulate`
    XRPL_ASSERT(
        (ctx.flags & tapDRY_RUN) || !pkSigner.empty(),
        "ripple::Transactor::checkSingleSign : non-empty signer or simulation");
    AccountID idSigner;
    if (pkSigner.empty())
    {
        idSigner = idAccount;
    }
    else if (pkSigner.size() == 33)
    {
        struct PkCacheEntry
        {
            bool valid = false;
            std::array<unsigned char, 33> key{};
            AccountID id{};
        };
        static thread_local std::array<PkCacheEntry, 4096> pkCache{};
        std::size_t const slot = ((static_cast<std::size_t>(pkSigner[1]) << 4) ^
                                  (static_cast<std::size_t>(pkSigner[2]) << 8) ^
                                  static_cast<std::size_t>(pkSigner[32])) &
            4095u;
        auto& entry = pkCache[slot];
        if (entry.valid &&
            std::memcmp(entry.key.data(), pkSigner.data(), 33) == 0)
        {
            idSigner = entry.id;
        }
        else
        {
            idSigner = calcAccountID(PublicKey(makeSlice(pkSigner)));
            std::memcpy(entry.key.data(), pkSigner.data(), 33);
            entry.id = idSigner;
            entry.valid = true;
        }
    }
    else
    {
        idSigner = calcAccountID(PublicKey(makeSlice(pkSigner)));
    }
    bool const isMasterDisabled = sleAccount->isFlag(lsfDisableMaster);

    if (ctx.view.rules().enabled(fixMasterKeyAsRegularKey))
    {
        // Signed with regular key.
        if ((*sleAccount)[~sfRegularKey] == idSigner)
        {
            return tesSUCCESS;
        }

        // Signed with enabled mater key.
        if (!isMasterDisabled && idAccount == idSigner)
        {
            return tesSUCCESS;
        }

        // Signed with disabled master key.
        if (isMasterDisabled && idAccount == idSigner)
        {
            return tefMASTER_DISABLED;
        }

        // Signed with any other key.
        return tefBAD_AUTH;
    }

    if (idSigner == idAccount)
    {
        // Signing with the master key. Continue if it is not disabled.
        if (isMasterDisabled)
            return tefMASTER_DISABLED;
    }
    else if ((*sleAccount)[~sfRegularKey] == idSigner)
    {
        // Signing with the regular key. Continue.
    }
    else if (sleAccount->isFieldPresent(sfRegularKey))
    {
        // Signing key does not match master or regular key.
        JLOG(ctx.j.trace())
            << "checkSingleSign: Not authorized to use account.";
        return tefBAD_AUTH;
    }
    else
    {
        // No regular key on account and signing key does not match master key.
        // FIXME: Why differentiate this case from tefBAD_AUTH?
        JLOG(ctx.j.trace())
            << "checkSingleSign: Not authorized to use account.";
        return tefBAD_AUTH_MASTER;
    }

    return tesSUCCESS;
}

NotTEC
Transactor::checkMultiSign(PreclaimContext const& ctx)
{
    auto const id = ctx.tx.getAccountID(sfAccount);
    // Get mTxnAccountID's SignerList and Quorum.
    std::shared_ptr<STLedgerEntry const> sleAccountSigners =
        ctx.view.read(keylet::signers(id));
    // If the signer list doesn't exist the account is not multi-signing.
    if (!sleAccountSigners)
    {
        JLOG(ctx.j.trace())
            << "applyTransaction: Invalid: Not a multi-signing account.";
        return tefNOT_MULTI_SIGNING;
    }

    // We have plans to support multiple SignerLists in the future.  The
    // presence and defaulted value of the SignerListID field will enable that.
    XRPL_ASSERT(
        sleAccountSigners->isFieldPresent(sfSignerListID),
        "ripple::Transactor::checkMultiSign : has signer list ID");
    XRPL_ASSERT(
        sleAccountSigners->getFieldU32(sfSignerListID) == 0,
        "ripple::Transactor::checkMultiSign : signer list ID is 0");

    auto accountSigners =
        SignerEntries::deserialize(*sleAccountSigners, ctx.j, "ledger");
    if (!accountSigners)
        return accountSigners.error();

    // Get the array of transaction signers.
    STArray const& txSigners(ctx.tx.getFieldArray(sfSigners));

    // Walk the accountSigners performing a variety of checks and see if
    // the quorum is met.

    // Both the multiSigners and accountSigners are sorted by account.  So
    // matching multi-signers to account signers should be a simple
    // linear walk.  *All* signers must be valid or the transaction fails.
    std::uint32_t weightSum = 0;
    auto iter = accountSigners->begin();
    for (auto const& txSigner : txSigners)
    {
        AccountID const txSignerAcctID = txSigner.getAccountID(sfAccount);

        // Attempt to match the SignerEntry with a Signer;
        while (iter->account < txSignerAcctID)
        {
            if (++iter == accountSigners->end())
            {
                JLOG(ctx.j.trace())
                    << "applyTransaction: Invalid SigningAccount.Account.";
                return tefBAD_SIGNATURE;
            }
        }
        if (iter->account != txSignerAcctID)
        {
            // The SigningAccount is not in the SignerEntries.
            JLOG(ctx.j.trace())
                << "applyTransaction: Invalid SigningAccount.Account.";
            return tefBAD_SIGNATURE;
        }

        // We found the SigningAccount in the list of valid signers.  Now we
        // need to compute the accountID that is associated with the signer's
        // public key.
        auto const spk = txSigner.getFieldVL(sfSigningPubKey);

        if (!(ctx.flags & tapDRY_RUN) && !publicKeyType(makeSlice(spk)))
        {
            JLOG(ctx.j.trace())
                << "checkMultiSign: signing public key type is unknown";
            return tefBAD_SIGNATURE;
        }

        // This ternary is only needed to handle `simulate`
        XRPL_ASSERT(
            (ctx.flags & tapDRY_RUN) || !spk.empty(),
            "ripple::Transactor::checkMultiSign : non-empty signer or "
            "simulation");
        AccountID const signingAcctIDFromPubKey = spk.empty()
            ? txSignerAcctID
            : calcAccountID(PublicKey(makeSlice(spk)));

        // Verify that the signingAcctID and the signingAcctIDFromPubKey
        // belong together.  Here are the rules:
        //
        //   1. "Phantom account": an account that is not in the ledger
        //      A. If signingAcctID == signingAcctIDFromPubKey and the
        //         signingAcctID is not in the ledger then we have a phantom
        //         account.
        //      B. Phantom accounts are always allowed as multi-signers.
        //
        //   2. "Master Key"
        //      A. signingAcctID == signingAcctIDFromPubKey, and signingAcctID
        //         is in the ledger.
        //      B. If the signingAcctID in the ledger does not have the
        //         asfDisableMaster flag set, then the signature is allowed.
        //
        //   3. "Regular Key"
        //      A. signingAcctID != signingAcctIDFromPubKey, and signingAcctID
        //         is in the ledger.
        //      B. If signingAcctIDFromPubKey == signingAcctID.RegularKey (from
        //         ledger) then the signature is allowed.
        //
        // No other signatures are allowed.  (January 2015)

        // In any of these cases we need to know whether the account is in
        // the ledger.  Determine that now.
        auto sleTxSignerRoot = ctx.view.read(keylet::account(txSignerAcctID));

        if (signingAcctIDFromPubKey == txSignerAcctID)
        {
            // Either Phantom or Master.  Phantoms automatically pass.
            if (sleTxSignerRoot)
            {
                // Master Key.  Account may not have asfDisableMaster set.
                std::uint32_t const signerAccountFlags =
                    sleTxSignerRoot->getFieldU32(sfFlags);

                if (signerAccountFlags & lsfDisableMaster)
                {
                    JLOG(ctx.j.trace())
                        << "applyTransaction: Signer:Account lsfDisableMaster.";
                    return tefMASTER_DISABLED;
                }
            }
        }
        else
        {
            // May be a Regular Key.  Let's find out.
            // Public key must hash to the account's regular key.
            if (!sleTxSignerRoot)
            {
                JLOG(ctx.j.trace()) << "applyTransaction: Non-phantom signer "
                                       "lacks account root.";
                return tefBAD_SIGNATURE;
            }

            if (!sleTxSignerRoot->isFieldPresent(sfRegularKey))
            {
                JLOG(ctx.j.trace())
                    << "applyTransaction: Account lacks RegularKey.";
                return tefBAD_SIGNATURE;
            }
            if (signingAcctIDFromPubKey !=
                sleTxSignerRoot->getAccountID(sfRegularKey))
            {
                JLOG(ctx.j.trace())
                    << "applyTransaction: Account doesn't match RegularKey.";
                return tefBAD_SIGNATURE;
            }
        }
        // The signer is legitimate.  Add their weight toward the quorum.
        weightSum += iter->weight;
    }

    // Cannot perform transaction if quorum is not met.
    if (weightSum < sleAccountSigners->getFieldU32(sfSignerQuorum))
    {
        JLOG(ctx.j.trace())
            << "applyTransaction: Signers failed to meet quorum.";
        return tefBAD_QUORUM;
    }

    // Met the quorum.  Continue.
    return tesSUCCESS;
}

//------------------------------------------------------------------------------

// increment the touch counter on an account
static void
touchAccount(ApplyView& view, AccountID const& id)
{
    if (!view.rules().enabled(featureTouch))
        return;

    std::shared_ptr<SLE> sle = view.peek(keylet::account(id));
    if (!sle)
        return;

    uint64_t tc =
        sle->isFieldPresent(sfTouchCount) ? sle->getFieldU64(sfTouchCount) : 0;

    sle->setFieldU64(sfTouchCount, tc + 1);
    view.update(sle);
}

void
Transactor::touchOnce(AccountID const& id)
{
    auto& view = ctx_.view();

    // before fix20261005 every request touches, and touched_ stays empty
    if (!view.rules().enabled(fix20261005))
    {
        touchAccount(view, id);
        return;
    }

    if (touched_.insert(id).second)
        touchAccount(view, id);
}

void
Transactor::touchHookStateOwners(std::set<AccountID> const& written)
{
    if (!view().rules().enabled(fix20261005))
        return;

    // A hook may write into another account's namespace (state_foreign_set
    // under a HookGrant) without that account being a transactional
    // stakeholder. Touch it so the transaction threads to its AccountRoot.
    for (auto const& acc : written)
        touchOnce(acc);
}

bool
Transactor::commitHookState(hook::HookStateMap const& stateMap)
{
    // finalizeHookState stops at the first entry the ledger refuses. The
    // strong pass answers that by failing the transaction, which discards
    // what was written before it. Here the transaction has already been
    // applied and stays applied, so write to a sandbox and keep the result
    // only if every entry went in.
    Sandbox sb(&ctx_.view());
    std::set<AccountID> written;
    TER const result = hook::finalizeHookState(
        stateMap, ctx_, sb, ctx_.tx.getTransactionID(), &written);

    if (!isTesSuccess(result))
        return false;

    sb.apply(ctx_.rawView());
    touchHookStateOwners(written);
    return true;
}

void
Transactor::discardView()
{
    ctx_.discard();

    // The touches touched_ records were discarded with the view. touched_ is
    // only populated under fix20261005, so before the fix this is a no-op and
    // needs no amendment guard.
    touched_.clear();
}

static void
removeUnfundedOffers(
    ApplyView& view,
    std::vector<uint256> const& offers,
    beast::Journal viewJ)
{
    int removed = 0;

    for (auto const& index : offers)
    {
        if (auto const sleOffer = view.peek(keylet::offer(index)))
        {
            // offer is unfunded
            offerDelete(view, sleOffer, viewJ);
            if (++removed == unfundedOfferRemoveLimit)
                return;
        }
    }
}

static void
removeExpiredNFTokenOffers(
    ApplyView& view,
    std::vector<uint256> const& offers,
    beast::Journal viewJ)
{
    std::size_t removed = 0;

    for (auto const& index : offers)
    {
        if (auto const offer = view.peek(keylet::nftoffer(index)))
        {
            nft::deleteTokenOffer(view, offer);
            if (++removed == expiredOfferRemoveLimit)
                return;
        }
    }
}

static void
removeExpiredCredentials(
    ApplyView& view,
    std::vector<uint256> const& creds,
    beast::Journal viewJ)
{
    for (auto const& index : creds)
    {
        if (auto const sle = view.peek(keylet::credential(index)))
            credentials::deleteSLE(view, sle, viewJ);
    }
}

static void
removeDeletedTrustLines(
    ApplyView& view,
    std::vector<uint256> const& trustLines,
    beast::Journal viewJ)
{
    if (trustLines.size() > maxDeletableAMMTrustLines)
    {
        JLOG(viewJ.error())
            << "removeDeletedTrustLines: deleted trustlines exceed max "
            << trustLines.size();
        return;
    }

    for (auto const& index : trustLines)
    {
        if (auto const sleState = view.peek({ltRIPPLE_STATE, index});
            deleteAMMTrustLine(view, sleState, std::nullopt, viewJ) !=
            tesSUCCESS)
        {
            JLOG(viewJ.error())
                << "removeDeletedTrustLines: failed to delete AMM trustline";
        }
    }
}

void
Transactor::discardViewKeepHookMetaData()
{
    ApplyViewImpl& avi = dynamic_cast<ApplyViewImpl&>(ctx_.view());
    std::vector<STObject> executions;
    std::vector<STObject> emissions;
    avi.copyHookMetaData(executions, emissions);

    // The emitted directory entries are discarded along with the view, so the
    // transactions emitted so far will never be applied. Keep the record of
    // the hook executions, but do not report those emissions.
    if (view().rules().enabled(fixResetHookEmissions))
    {
        emissions.clear();
        for (auto& execution : executions)
            execution.setFieldU16(sfHookEmitCount, 0);
    }

    discardView();

    // fixOversizeFeeClaim: the emitted transactions were discarded with the
    // view, so the metadata must not list them. The Hooks did execute, so
    // their executions stay.
    if (view().rules().enabled(fixOversizeFeeClaim))
        emissions.clear();

    ApplyViewImpl& avi2 = dynamic_cast<ApplyViewImpl&>(ctx_.view());
    avi2.setHookMetaData(std::move(executions), std::move(emissions));
}

/** Reset the context, discarding any changes made and adjust the fee */
std::pair<TER, XRPAmount>
Transactor::reset(XRPAmount fee)
{
    discardViewKeepHookMetaData();

    auto const txnAcct =
        view().peek(keylet::account(ctx_.tx.getAccountID(sfAccount)));
    if (!txnAcct)
        // The account should never be missing from the ledger.  But if it
        // is missing then we can't very well charge it a fee, can we?
        return {tefINTERNAL, beast::zero};

    auto const balance = txnAcct->getFieldAmount(sfBalance).xrp();

    // balance should have already been checked in checkFee / preFlight.
    XRPL_ASSERT(
        balance != beast::zero && (!view().open() || balance >= fee),
        "ripple::Transactor::reset : valid balance");

    // We retry/reject the transaction if the account balance is zero or we're
    // applying against an open ledger and the balance is less than the fee
    if (fee > balance)
        fee = balance;

    // Since we reset the context, we need to charge the fee and update
    // the account's sequence number (or consume the Ticket) again.
    //
    // If for some reason we are unable to consume the ticket or sequence
    // then the ledger is corrupted.  Rather than make things worse we
    // reject the transaction.
    txnAcct->setFieldAmount(sfBalance, balance - fee);
    TER const ter{consumeSeqProxy(txnAcct)};
    XRPL_ASSERT(
        isTesSuccess(ter), "ripple::Transactor::reset : result is tesSUCCESS");

    if (isTesSuccess(ter))
        view().update(txnAcct);

    return {ter, fee};
}

std::pair<TER, XRPAmount>
Transactor::resetToFeeClaim(TER result, XRPAmount fee)
{
    auto const [resetResult, resetFee] = reset(fee);
    if (!isTesSuccess(resetResult))
        return {resetResult, resetFee};

    // Re-check invariants against the post-reset (fee-claim only) state.
    // The transaction's effects are gone, so the invariants are re-run
    // against the fee claim alone. A failure here excludes the tx from the
    // ledger, whatever the result being claimed was.
    if (ctx_.checkInvariants(result, resetFee) != result)
        return {tefINVARIANT_FAILED, resetFee};

    return {result, resetFee};
}

std::pair<TER, XRPAmount>
Transactor::resetOversize(XRPAmount fee)
{
    if (!view().rules().enabled(fixOversizeFeeClaim) || !isPseudoTx(ctx_.tx))
        return resetToFeeClaim(tecOVERSIZE, fee);

    // A pseudo-transaction has no account to claim a fee from, and one that is
    // not applied is generated again for the next ledger. All of its Hooks run
    // after its own effect (the owner's weak Hooks for ttCRON, the callback for
    // ttEMIT_FAILURE), so redo that effect alone.
    discardViewKeepHookMetaData();

    if (TER const result = apply(); !isTesSuccess(result))
        return {tefINTERNAL, beast::zero};

    if (ctx_.checkInvariants(tecOVERSIZE, beast::zero) != tecOVERSIZE)
        return {tefINVARIANT_FAILED, beast::zero};

    return {tecOVERSIZE, beast::zero};
}

TER
Transactor::executeHookChain(
    std::shared_ptr<ripple::STLedgerEntry const> const& hookSLE,
    hook::HookStateMap& stateMap,
    std::vector<hook::HookResult>& results,
    ripple::AccountID const& account,
    bool strong,
    bool isOutgoing,
    std::shared_ptr<STObject const> const& provisionalMeta)
{
    std::set<uint256> hookSkips;
    std::map<uint256, std::map<std::vector<uint8_t>, std::vector<uint8_t>>>
        hookParamOverrides{};

    auto const& hooks = hookSLE->getFieldArray(sfHooks);
    uint8_t hook_no = 0;

    for (auto const& hookObj : hooks)
    {
        hook_no++;

        if (!hookObj.isFieldPresent(sfHookHash))  // skip blanks
            continue;

        // lookup hook definition
        uint256 const& hookHash = hookObj.getFieldH256(sfHookHash);

        if (hookSkips.find(hookHash) != hookSkips.end())
        {
            // LCOV_EXCL_START
            JLOG(j_.trace()) << "HookInfo: Skipping " << hookHash;
            continue;
            // LCOV_EXCL_STOP
        }

        auto const& hookDef =
            ctx_.view().read(keylet::hookDefinition(hookHash));
        if (!hookDef)
        {
            // LCOV_EXCL_START
            JLOG(j_.warn()) << "HookError[]: Failure: hook def missing (send)";
            continue;
            // LCOV_EXCL_STOP
        }

        auto const& cachedDef = hook::hookDefCache().get(hookHash, hookDef);

        std::optional<Blob> const hookName = hookObj.isFieldPresent(sfHookName)
            ? std::optional<Blob>(hookObj.getFieldVL(sfHookName))
            : std::nullopt;

        // check if the hook can fire
        uint256 hookOn =
            hook::HookDefCache::resolveHookOn(hookObj, cachedDef, isOutgoing);

        if (!hook::canHook(ctx_.tx, hookOn, hookName))
            continue;  // skip if it can't

        uint256 hookCanEmit = hookObj.isFieldPresent(sfHookCanEmit)
            ? hookObj.getFieldH256(sfHookCanEmit)
            : cachedDef.hookCanEmit;

        uint32_t flags =
            (hookObj.isFieldPresent(sfFlags) ? hookObj.getFieldU32(sfFlags)
                                             : cachedDef.flags);

        JLOG(j_.trace()) << "HookChainExecution: " << hookHash
                         << " strong:" << strong
                         << " flags&hsfCOLLECT: " << (flags & hsfCOLLECT);

        // skip weakly executed hooks that lack a collect flag
        if (!strong && !(flags & hsfCOLLECT))
            continue;

        // fetch the namespace either from the hook object or, if absent,
        // the cached hook def
        uint256 const& ns =
            (hookObj.isFieldPresent(sfHookNamespace)
                 ? hookObj.getFieldH256(sfHookNamespace)
                 : cachedDef.hookNamespace);

        // gather parameters (zero-copy fast path when hookObj has no overrides)
        if (!cachedDef.hasParametersField)
        {
            JLOG(j_.fatal())
                << "HookError[]: Failure: hook def missing parameters (send)";
            JLOG(j_.warn())
                << "HookError[]: Failure: gatherHookParameters failed)";
            return tecINTERNAL;
        }
        std::map<std::vector<uint8_t>, std::vector<uint8_t>> customParameters;
        std::map<std::vector<uint8_t>, std::vector<uint8_t>> const* paramsPtr =
            &cachedDef.defaultParams;
        if (hookObj.isFieldPresent(sfHookParameters))
        {
            customParameters = cachedDef.defaultParams;
            for (auto const& p : hookObj.getFieldArray(sfHookParameters))
            {
                customParameters[p.getFieldVL(sfHookParameterName)] =
                    p.getFieldVL(sfHookParameterValue);
            }
            paramsPtr = &customParameters;
        }

        bool hasCallback = cachedDef.hasCallback;

        // A weakly executed hook cannot reject the transaction,
        // so nothing downstream looks at how it exited, and whatever it wrote
        // to the shared state map before calling rollback (or trapping) was
        // committed with everything else. Keep a copy of the map to put back
        // if this execution does not end in accept. A strong execution that
        // fails needs none: it fails the transaction and the map is dropped.
        std::optional<hook::HookStateMap> weakSnapshot;
        if (!strong)
            weakSnapshot.emplace(stateMap);

        try
        {
            results.push_back(hook::apply(
                cachedDef.hookSetTxnID,
                hookHash,
                hookCanEmit,
                ns,
                cachedDef.wasm,
                *paramsPtr,
                hookParamOverrides,
                stateMap,
                ctx_,
                account,
                hasCallback,
                false,
                strong,
                (strong ? 0 : 1UL),  // 0 = strong, 1 = weak
                hook_no - 1,
                provisionalMeta));

            executedHookCount_++;

            hook::HookResult& hookResult = results.back();

            if (hookResult.exitType != hook_api::ExitType::ACCEPT)
            {
                if (results.back().exitType == hook_api::ExitType::WASM_ERROR)
                {
                    JLOG(j_.warn()) << "HookError[" << account << "-"
                                    << ctx_.tx.getAccountID(sfAccount)
                                    << "]: Execution failure (graceful) "
                                    << "HookHash: " << hookHash;
                }
                if (results.back().exitType == hook_api::ExitType::UNSET)
                {
                    JLOG(j_.warn())
                        << "HookError[" << account << "-"
                        << ctx_.tx.getAccountID(sfAccount)
                        << "]: Execution failure (no exit type specified) "
                        << "HookHash: " << hookHash;
                }
                if (weakSnapshot)
                    stateMap = std::move(*weakSnapshot);
                return tecHOOK_REJECTED;
            }

            // gather skips
            for (uint256 const& hash : hookResult.hookSkips)
                if (hookSkips.find(hash) == hookSkips.end())
                    hookSkips.emplace(hash);

            // gather overrides
            auto const& resultOverrides = hookResult.hookParamOverrides;
            for (auto const& [hash, params] : resultOverrides)
            {
                if (hookParamOverrides.find(hash) == hookParamOverrides.end())
                    hookParamOverrides[hash] = {};

                auto& overrides = hookParamOverrides[hash];
                for (auto const& [k, v] : params)
                    overrides[k] = v;
            }
        }
        catch (std::exception& e)
        {
            JLOG(j_.warn())
                << "HookError[" << account << "-"
                << ctx_.tx.getAccountID(sfAccount)
                << "]: Execution failure (exceptional) "
                << "Exception: " << e.what() << " HookHash: " << hookHash;

            if (weakSnapshot)
                stateMap = std::move(*weakSnapshot);
            return tecHOOK_REJECTED;
        }
    }
    return tesSUCCESS;
}

void
Transactor::doHookCallback(
    std::shared_ptr<STObject const> const& provisionalMeta)
{
    // Finally check if there is a callback
    if (!ctx_.tx.isFieldPresent(sfEmitDetails))
        return;

    auto const& emitDetails = const_cast<ripple::STTx&>(ctx_.tx)
                                  .getField(sfEmitDetails)
                                  .downcast<STObject>();

    // callbacks are optional so if there isn't a callback then skip
    if (!emitDetails.isFieldPresent(sfEmitCallback))
        return;

    bool const isEmitFailure = ctx_.tx.getTxnType() == ttEMIT_FAILURE;

    // fix20261005: an emit failure callback is only meaningful with the
    // original emitted transaction. If it wasn't in the ledger when this
    // pseudo was applied there is nothing to report on, so skip rather than
    // read the (already removed) entry.
    if (isEmitFailure && view().rules().enabled(fix20261005) &&
        !emitFailureTxn_)
    {
        JLOG(j_.warn()) << "HookError["
                        << ctx_.tx.getFieldH256(sfTransactionHash)
                        << "]: emitted txn missing on emit failure callback";
        return;
    }

    AccountID const& callbackAccountID =
        emitDetails.getAccountID(sfEmitCallback);
    uint256 const& callbackHookHash = emitDetails.getFieldH256(sfEmitHookHash);

    auto const& hooksCallback = view().read(keylet::hook(callbackAccountID));
    auto const& hookDef = view().read(keylet::hookDefinition(callbackHookHash));
    if (!hookDef)
    {
        JLOG(j_.warn()) << "HookError[]: Hook def missing on callback";
        return;
    }

    if (!hookDef->isFieldPresent(sfHookCallbackFee))
    {
        JLOG(j_.trace()) << "HookInfo[" << callbackAccountID
                         << "]: Callback specified by emitted txn "
                         << "but hook lacks a cbak function, skipping.";
        return;
    }

    if (!hooksCallback)
    {
        JLOG(j_.warn()) << "HookError[]: Hook missing on callback";
        return;
    }

    if (!hooksCallback->isFieldPresent(sfHooks))
    {
        JLOG(j_.warn()) << "HookError[]: Hooks Array missing on callback";
        return;
    }

    bool found = false;
    auto const& hooks = hooksCallback->getFieldArray(sfHooks);
    uint8_t hook_no = 0;
    for (auto const& hookObj : hooks)
    {
        hook_no++;

        if (!hookObj.isFieldPresent(sfHookHash))  // skip blanks
            continue;

        if (hookObj.getFieldH256(sfHookHash) != callbackHookHash)
            continue;

        uint256 hookCanEmit = hook::getHookCanEmit(hookObj, hookDef);

        // fetch the namespace either from the hook object of, if absent, the
        // hook def
        uint256 const& ns =
            (hookObj.isFieldPresent(sfHookNamespace)
                 ? hookObj.getFieldH256(sfHookNamespace)
                 : hookDef->getFieldH256(sfHookNamespace));

        std::map<std::vector<uint8_t>, std::vector<uint8_t>> parameters;
        if (hook::gatherHookParameters(hookDef, hookObj, parameters, j_))
        {
            JLOG(j_.warn())
                << "HookError[]: Failure: gatherHookParameters failed)";
            return;
        }

        found = true;

        // this call will clean up ltEMITTED_NODE as well
        try
        {
            hook::HookStateMap stateMap;

            hook::HookResult callbackResult = hook::apply(
                hookDef->getFieldH256(sfHookSetTxnID),
                callbackHookHash,
                hookCanEmit,
                ns,
                hookDef->getFieldVL(sfCreateCode),
                parameters,
                {},
                stateMap,
                ctx_,
                callbackAccountID,
                true,
                true,
                false,
                isEmitFailure ? 1UL : 0UL,
                hook_no - 1,
                provisionalMeta,
                emitFailureTxn_);

            executedHookCount_++;

            bool success =
                callbackResult.exitType == hook_api::ExitType::ACCEPT;

            // write any state changes if cbak resulted in accept(). If the
            // ledger refuses them the callback was told its writes succeeded
            // when they did not, so it does not get to emit either.
            if (success && !commitHookState(stateMap))
            {
                JLOG(j_.warn())
                    << "HookError[" << callbackAccountID << "-"
                    << ctx_.tx.getAccountID(sfAccount)
                    << "]: Callback state could not be written, discarding "
                       "it and the callback's emitted transactions";
                callbackResult.changedStateCount = 0;
                success = false;
            }

            // write the final result
            ripple::TER result =
                finalizeHookResult(callbackResult, ctx_, success);

            JLOG(j_.trace()) << "HookInfo[" << callbackAccountID << "-"
                             << ctx_.tx.getAccountID(sfAccount)
                             << "]: Callback finalizeHookResult = " << result;
        }
        catch (std::exception& e)
        {
            JLOG(j_.fatal()) << "HookError[" << callbackAccountID << "-"
                             << ctx_.tx.getAccountID(sfAccount)
                             << "]: Callback failure " << e.what();
        }
    }

    if (!found)
    {
        JLOG(j_.warn()) << "HookError[" << callbackAccountID << "]: Hookhash "
                        << callbackHookHash << " not found on callback account";
    }
}

void
Transactor::addWeakTSHFromBalanceChanges(detail::ApplyViewBase const& pv)
{
    // If Hooks are enabled then non-issuers who have their TL balance
    // modified by the execution of the transaction have the opportunity to have
    // their weak hooks executed.
    if (ctx_.view().rules().enabled(featureHooks))
    {
        // anyone whose balance changed as a result of transaction processing is
        // a weak TSH
        auto bc = pv.balanceChanges(view());

        for (auto const& entry : bc)
        {
            std::tuple<AccountID, AccountID, Currency> const& tpl = entry.first;
            Currency const& cur = std::get<2>(tpl);
            if (isXRP(cur))
                continue;

            AccountID const& lowAcc = std::get<0>(tpl);
            AccountID const& highAcc = std::get<1>(tpl);
            STAmount const& amt = entry.second;
            additionalWeakTSH_.emplace(amt >= beast::zero ? lowAcc : highAcc);
        }
    }
}

TER
Transactor::doTSH(
    bool strong,  // only strong iff true, only weak iff false
    std::vector<std::pair<AccountID, bool>> tsh,
    hook::HookStateMap& stateMap,
    std::vector<hook::HookResult>& results,
    std::shared_ptr<STObject const> const& provisionalMeta)
{
    auto& view = ctx_.view();

    // add the extra TSH marked out by the specific transactor (if applicable)
    if (!strong)
    {
        for (auto& weakTsh : additionalWeakTSH_)
            tsh.emplace_back(weakTsh, false);

        if (view.rules().enabled(fixHookAPI20251128))
        {
            // if account_ is not included in tsh , add it only once
            bool found = false;
            for (auto& tshPair : tsh)
            {
                if (tshPair.first == account_)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
                tsh.emplace_back(account_, false);
        }
    }

    // we use a vector above for order preservation
    // but we also don't want to execute any hooks
    // twice, so keep track as we go with a map
    std::set<AccountID> alreadyProcessed;

    for (auto& [tshAccountID, canRollback] : tsh)
    {
        // this isn't an error because transactors may
        // blindly nominate any TSHes they find but
        // obviously we will never execute OTXN account
        // as a TSH because they already had first execution
        if (!view.rules().enabled(fixHookAPI20251128))
        {
            if (tshAccountID == account_)
                continue;
        }

        if (alreadyProcessed.find(tshAccountID) != alreadyProcessed.end())
            continue;

        alreadyProcessed.emplace(tshAccountID);

        // only process the relevant ones
        if ((!canRollback && strong) || (canRollback && !strong))
            continue;

        // under fix20261005 an account is touched at most once per
        // transaction (a foreign state write in the strong pass or a callback
        // may already have touched an account that is a weak TSH)
        touchOnce(tshAccountID);

        if (view.rules().enabled(fixHookAPI20251128))
        {
            // After fixHookAPI20251128, the otxn account is prosessed as
            // touched account
            if (tshAccountID == account_)
                continue;
        }

        auto klTshHook = keylet::hook(tshAccountID);

        auto tshHook = view.read(klTshHook);
        if (!(tshHook && tshHook->isFieldPresent(sfHooks)))
            continue;

        // scoping here allows tshAcc to leave scope before
        // hook execution, which is probably safer
        {
            // check if the TSH exists and/or has any hooks
            auto tshAcc = view.peek(keylet::account(tshAccountID));
            if (!tshAcc)
                continue;

            // compute and deduct fees for the TSH if applicable
            XRPAmount tshFeeDrops = calculateHookChainFee(
                view, ctx_.tx, klTshHook, false, !canRollback);

            // no hooks to execute, skip tsh
            if (tshFeeDrops == 0)
                continue;

            XRPL_ASSERT(
                tshFeeDrops >= beast::zero,
                "Transactor::doTSH : tsh fee drops is negative");

            STAmount priorBalance = tshAcc->getFieldAmount(sfBalance);

            if (canRollback)
            {
                // this is not a collect call so we will force the tsh's fee to
                // 0 the otxn paid the fee for this tsh chain execution already.
                tshFeeDrops = 0;
            }
            else
            {
                // this is a collect call so first check if the tsh can accept
                uint32_t tshFlags = tshAcc->getFieldU32(sfFlags);
                if (!(tshFlags & lsfTshCollect))
                {
                    // this TSH doesn't allow collect calls, skip
                    JLOG(j_.trace()) << "HookInfo[" << account_ << "]: TSH acc "
                                     << tshAccountID << " "
                                     << "hook chain execution skipped due to "
                                        "lack of lsfTshCollect flag.";
                    continue;
                }

                // now check if they can afford this collect call
                auto const uOwnerCount = tshAcc->getFieldU32(sfOwnerCount);

                // A hook that ran earlier in this pass may already have
                // written new state entries for this account (under a
                // HookGrant). They are created when the pass ends, and each
                // needs reserve that was checked against the balance as it
                // is now, so this fee must leave that reserve in place.
                uint32_t pendingOwnerCount = 0;
                auto const pendingState = stateMap.find(tshAccountID);
                if (pendingState != stateMap.end())
                {
                    for (auto const& [ns, entries] :
                         std::get<3>(pendingState->second))
                        for (auto const& [key, entry] : entries)
                            if (entry.first && !entry.second.empty() &&
                                !view.exists(
                                    keylet::hookState(tshAccountID, key, ns)))
                                pendingOwnerCount +=
                                    std::get<2>(pendingState->second);
                }

                auto const reserve =
                    view.fees().accountReserve(uOwnerCount + pendingOwnerCount);

                if (tshFeeDrops + reserve > priorBalance)
                {
                    JLOG(j_.trace()) << "HookInfo[" << account_ << "]: TSH acc "
                                     << tshAccountID << " "
                                     << "hook chain execution skipped due to "
                                        "lack of TSH acc funds.";
                    continue;
                }

                // The state map counted this account's free reserve slots
                // from its balance before this fee. Take off the slots the
                // fee uses up, so that hooks later in this pass are not
                // promised reserve that is no longer there.
                if (pendingState != stateMap.end())
                {
                    int64_t increment = view.fees().increment.drops();
                    if (increment <= 0)
                        increment = 1;

                    int64_t const spare = priorBalance.xrp().drops() -
                        view.fees().accountReserve(uOwnerCount).drops();

                    std::get<0>(pendingState->second) -= spare / increment -
                        (spare - tshFeeDrops.drops()) / increment;
                }
            }

            if (tshFeeDrops > beast::zero)
            {
                STAmount finalBalance = priorBalance - tshFeeDrops;
                XRPL_ASSERT(
                    finalBalance >= beast::zero,
                    "Transactor::doTSH : final balance is negative");
                XRPL_ASSERT(
                    finalBalance < priorBalance,
                    "Transactor::doTSH : final balance is greater than prior "
                    "balance");

                tshAcc->setFieldAmount(sfBalance, finalBalance);
                view.update(tshAcc);
                ctx_.destroyXRP(tshFeeDrops);
            }
        }

        // execution to here means we can run the TSH's hook chain
        TER tshResult = executeHookChain(
            tshHook,
            stateMap,
            results,
            tshAccountID,
            strong,
            false,
            provisionalMeta);

        if (canRollback && (!isTesSuccess(tshResult)))
            return tshResult;
    }

    return tesSUCCESS;
}

void
Transactor::doAgainAsWeak(
    AccountID const& hookAccountID,
    AgainAsWeakRequests const& requests,
    hook::HookStateMap& stateMap,
    std::vector<hook::HookResult>& results,
    std::shared_ptr<STObject const> const& provisionalMeta)
{
    auto const& hooksArray = view().read(keylet::hook(hookAccountID));
    if (!hooksArray)
    {
        JLOG(j_.warn()) << "HookError[]: Hook missing on aaw account: "
                        << hookAccountID;
        return;
    }

    if (!hooksArray->isFieldPresent(sfHooks))
    {
        JLOG(j_.warn()) << "HookError[]: Hooks Array missing on aaw";
        return;
    }

    auto const& hooks = hooksArray->getFieldArray(sfHooks);
    uint8_t hook_no = 0;
    for (auto const& hookObj : hooks)
    {
        hook_no++;

        if (!hookObj.isFieldPresent(sfHookHash))  // skip blanks
            continue;

        uint256 const& hookHash = hookObj.getFieldH256(sfHookHash);

        auto const request = requests.find(hookHash);
        if (request == requests.end())
            continue;

        // fixNamedHooksAgainAsWeak: the request is made by a hook at a
        // position in the chain, not by every position that holds the same
        // hash. Another position with the same hash may carry a HookName or
        // HookOn that kept it from executing for this transaction at all, and
        // it must not be run here. This also keeps the set of hooks run
        // here a subset of what calculateHookChainFee charged for.
        if (view().rules().enabled(fixNamedHooksAgainAsWeak) &&
            request->second.find(static_cast<uint8_t>(hook_no - 1)) ==
                request->second.end())
            continue;

        auto const& hookDef = view().read(keylet::hookDefinition(hookHash));
        if (!hookDef)
        {
            JLOG(j_.warn())
                << "HookError[]: Hook def missing on aaw, hash: " << hookHash;
            continue;
        }

        uint256 hookCanEmit = hook::getHookCanEmit(hookObj, hookDef);

        // fetch the namespace either from the hook object of, if absent, the
        // hook def
        uint256 const& ns =
            (hookObj.isFieldPresent(sfHookNamespace)
                 ? hookObj.getFieldH256(sfHookNamespace)
                 : hookDef->getFieldH256(sfHookNamespace));

        std::map<std::vector<uint8_t>, std::vector<uint8_t>> parameters;
        if (hook::gatherHookParameters(hookDef, hookObj, parameters, j_))
        {
            JLOG(j_.warn())
                << "HookError[]: Failure: gatherHookParameters failed)";
            return;
        }

        // as for a weak execution in executeHookChain: put the state map
        // back if this execution does not end in accept
        hook::HookStateMap weakSnapshot = stateMap;

        try
        {
            hook::HookResult aawResult = hook::apply(
                hookDef->getFieldH256(sfHookSetTxnID),
                hookHash,
                hookCanEmit,
                ns,
                hookDef->getFieldVL(sfCreateCode),
                parameters,
                {},
                stateMap,
                ctx_,
                hookAccountID,
                hookDef->isFieldPresent(sfHookCallbackFee),
                false,
                false,
                2UL,  // param 2 = aaw
                hook_no - 1,
                provisionalMeta);

            executedHookCount_++;

            results.push_back(aawResult);

            JLOG(j_.trace()) << "HookInfo[" << hookAccountID << "-"
                             << ctx_.tx.getAccountID(sfAccount)
                             << "]: aaw Hook ExitCode = " << aawResult.exitCode;

            if (aawResult.exitType != hook_api::ExitType::ACCEPT)
                stateMap = std::move(weakSnapshot);
        }
        catch (std::exception& e)
        {
            JLOG(j_.fatal()) << "HookError[" << hookAccountID << "-"
                             << ctx_.tx.getAccountID(sfAccount)
                             << "]: aaw failure " << e.what();
            stateMap = std::move(weakSnapshot);
        }
    }
}

// The sole purpose of this function is to provide a convenient, named
// location to set a breakpoint, to be used when replaying transactions.
void
Transactor::trapTransaction(uint256 txHash) const
{
    JLOG(j_.debug()) << "Transaction trapped: " << txHash;
}

//------------------------------------------------------------------------------
ApplyResult
Transactor::operator()()
{
    JLOG(j_.trace()) << "apply: " << ctx_.tx.getTransactionID();

    // raii classes for the current ledger rules. fixSTAmountCanonicalize and
    // fixSTAmountCanonicalize predate the rulesGuard and should be replaced.
    STAmountSO stAmountSO{view().rules().enabled(fixSTAmountCanonicalize)};
    NumberSO stNumberSO{view().rules().enabled(fixUniversalNumber)};
    CurrentTransactionRulesGuard currentTransctionRulesGuard(view().rules());

#ifdef DEBUG
    {
        Serializer ser;
        ctx_.tx.add(ser);
        SerialIter sit(ser.slice());
        STTx s2(sit);

        if (!s2.isEquivalent(ctx_.tx))
        {
            JLOG(j_.fatal()) << "Transaction serdes mismatch";
            JLOG(j_.info()) << to_string(ctx_.tx.getJson(JsonOptions::none));
            JLOG(j_.fatal()) << s2.getJson(JsonOptions::none);
            UNREACHABLE(
                "ripple::Transactor::operator() : transaction serdes mismatch");
        }
    }
#endif

    // Enforce an absolute bar to applying emitted transactions which are either
    // explicitly in preflight test mode, or somehow managed to make their way
    // here despite not being emitted here by a hook here.
    if ((ctx_.flags() & tapPREFLIGHT_EMIT) ||
        (view().flags() & tapPREFLIGHT_EMIT) ||
        (ctx_.isEmittedTxn() &&
         !(ctx_.app.getHashRouter().getFlags(ctx_.tx.getTransactionID()) &
           SF_EMITTED)))
        return {tecINTERNAL, false};

    if (auto const& trap = ctx_.app.trapTxID();
        trap && *trap == ctx_.tx.getTransactionID())
    {
        trapTransaction(*trap);
    }

    auto result = ctx_.preclaimResult;

    bool const hooksEnabled = view().rules().enabled(featureHooks);

    // AgainAsWeak map stores information about accounts whose strongly executed
    // hooks request an additional weak execution after the otxn has finished
    // application to the ledger
    std::map<AccountID, AgainAsWeakRequests> aawMap;

    std::vector<std::pair<AccountID, bool>> tsh =
        hook::getTransactionalStakeHolders(ctx_.tx, ctx_.view());

    // Pre-application (Strong TSH) Hooks are executed here
    // These TSH have the right to rollback.
    // Weak TSH and callback are executed post-application.
    if (hooksEnabled && isTesSuccess(result))
    {
        // this state map will be shared across all hooks in this execution
        // chain and any associated chains which are executed during this
        // transaction also this map can get large so
        hook::HookStateMap stateMap;

        auto const& accountID = ctx_.tx.getAccountID(sfAccount);
        std::vector<hook::HookResult> hookResults;

        auto const& hooksOriginator = view().read(keylet::hook(accountID));

        // First check if the Sending account has any hooks that can be fired
        if (hooksOriginator && hooksOriginator->isFieldPresent(sfHooks) &&
            !ctx_.isEmittedTxn() && executesOriginatorHooks(ctx_.tx))
            result = executeHookChain(
                hooksOriginator,
                stateMap,
                hookResults,
                accountID,
                true,
                true,
                {});

        if (isTesSuccess(result))
        {
            // Next check if there are any transactional stake holders whose
            // hooks need to be executed here. Note these are only strong TSH
            // (who have the right to rollback the txn), any weak TSH will be
            // executed after doApply has been successful (callback as well)

            result = doTSH(true, tsh, stateMap, hookResults, {});
        }

        // write state if all chains executed successfully
        if (isTesSuccess(result) && !stateMap.empty())
        {
            std::set<AccountID> written;
            TER const finalizeResult = hook::finalizeHookState(
                stateMap, ctx_, ctx_.tx.getTransactionID(), &written);
            touchHookStateOwners(written);

            // finalizeHookState stops at the first entry the
            // ledger refuses, leaving the entries after it unwritten. The
            // hooks were told those writes succeeded, so do not let the
            // transaction go ahead on half of them. Nothing has been applied
            // yet, and a tec result discards what was written above.
            if (!isTesSuccess(finalizeResult))
                result = tecHOOK_REJECTED;
        }

        // write hook results
        // this happens irrespective of whether final result was a tesSUCCESS
        // because it contains error codes that any failed hooks would have
        // returned for meta

        for (auto& hookResult : hookResults)
        {
            hook::finalizeHookResult(hookResult, ctx_, isTesSuccess(result));
            if (hookResult.executeAgainAsWeak)
            {
                aawMap[hookResult.account][hookResult.hookHash].insert(
                    hookResult.hookChainPosition);
            }
        }
    }

    // fix20261005: a ttEMIT_FAILURE erases the expired ltEMITTED_TXN entry in
    // doApply, but the Hook callback that runs afterwards (finishApply ->
    // doHookCallback) needs the original emitted transaction. Capture it
    // before base application mutates the view.
    if (hooksEnabled && isTesSuccess(result) &&
        ctx_.tx.getTxnType() == ttEMIT_FAILURE &&
        view().rules().enabled(fix20261005))
    {
        if (auto const sle = view().read(
                keylet::emittedTxn(ctx_.tx.getFieldH256(sfTransactionHash)));
            sle && sle->isFieldPresent(sfEmittedTxn))
        {
            if (auto const inner = dynamic_cast<STObject const*>(
                    sle->peekAtPField(sfEmittedTxn)))
                emitFailureTxn_.emplace(*inner);
        }
    }

    // fall through allows normal apply
    if (isTesSuccess(result))
        result = apply();

    // No transaction can return temUNKNOWN from apply,
    // and it can't be passed in from a preclaim.
    XRPL_ASSERT(
        result != temUNKNOWN,
        "ripple::Transactor::operator() : result is not temUNKNOWN");

    if (auto stream = j_.trace())
        stream << "preclaim result: " << transToken(result);

    return finishApply(result, hooksEnabled, aawMap, tsh);
}

ApplyResult
Transactor::finishApply(
    TER result,
    bool hooksEnabled,
    std::map<AccountID, AgainAsWeakRequests>& aawMap,
    std::vector<std::pair<AccountID, bool>>& tsh)
{
    bool applied = isTesSuccess(result);

    auto fee = ctx_.tx.getFieldAmount(sfFee).xrp();

    if (ctx_.size() > oversizeMetaDataCap)
        result = tecOVERSIZE;

    // featureRNG: a transaction whose Hooks drew from the RNG is never
    // retried on a tec. Under tapRETRY (the first closed-ledger pass, and
    // open-ledger retries) a tec would otherwise drop the view without going
    // through reset(), so the RNG state would not be rolled forward: a Hook
    // that rolled back (tecHOOK_REJECTED) would leave the state it drew from
    // in place for the next transaction in the pass, and would draw again on
    // the final pass against a different state. Draws only exist when the
    // amendment is enabled, so this needs no separate gate.
    bool const rngDrawn =
        dynamic_cast<ApplyViewImpl&>(ctx_.view()).getRandomData().has_value();

    if (isTecClaim(result) && (view().flags() & tapFAIL_HARD))
    {
        // If the tapFAIL_HARD flag is set, a tec result
        // must not do anything
        discardView();
        applied = false;
    }
    else if (
        (result == tecOVERSIZE) || (result == tecKILLED) ||
        (result == tecINCOMPLETE) || (result == tecEXPIRED) ||
        (isTecClaimHardFail(result, view().flags())) ||
        (rngDrawn && isTecClaim(result)))
    {
        JLOG(j_.trace()) << "reapplying because of " << transToken(result);

        // FIXME: This mechanism for doing work while returning a `tec` is
        //        awkward and very limiting. A more general purpose approach
        //        should be used, making it possible to do more useful work
        //        when transactions fail with a `tec` code.
        std::vector<uint256> removedOffers;
        std::vector<uint256> removedTrustLines;
        std::vector<uint256> expiredNFTokenOffers;
        std::vector<uint256> expiredCredentials;

        bool const doOffers =
            ((result == tecOVERSIZE) || (result == tecKILLED));
        bool const doLines = (result == tecINCOMPLETE);
        bool const doNFTokenOffers = (result == tecEXPIRED);
        bool const doCredentials = (result == tecEXPIRED);
        if (doOffers || doLines || doNFTokenOffers || doCredentials)
        {
            ctx_.visit([doOffers,
                        &removedOffers,
                        doLines,
                        &removedTrustLines,
                        doNFTokenOffers,
                        &expiredNFTokenOffers,
                        doCredentials,
                        &expiredCredentials](
                           uint256 const& index,
                           bool isDelete,
                           std::shared_ptr<SLE const> const& before,
                           std::shared_ptr<SLE const> const& after) {
                if (isDelete)
                {
                    XRPL_ASSERT(
                        before && after,
                        "ripple::Transactor::operator()::visit : non-null SLE "
                        "inputs");
                    if (doOffers && before && after &&
                        (before->getType() == ltOFFER) &&
                        (before->getFieldAmount(sfTakerPays) ==
                         after->getFieldAmount(sfTakerPays)))
                    {
                        // Removal of offer found or made unfunded
                        removedOffers.push_back(index);
                    }

                    if (doLines && before && after &&
                        (before->getType() == ltRIPPLE_STATE))
                    {
                        // Removal of obsolete AMM trust line
                        removedTrustLines.push_back(index);
                    }

                    if (doNFTokenOffers && before && after &&
                        (before->getType() == ltNFTOKEN_OFFER))
                        expiredNFTokenOffers.push_back(index);

                    if (doCredentials && before && after &&
                        (before->getType() == ltCREDENTIAL))
                        expiredCredentials.push_back(index);
                }
            });
        }

        // Reset the context, potentially adjusting the fee.
        {
            auto const resetResult = reset(fee);
            if (!isTesSuccess(resetResult.first))
                result = resetResult.first;

            fee = resetResult.second;
        }

        // If necessary, remove any offers found unfunded during processing
        if ((result == tecOVERSIZE) || (result == tecKILLED))
            removeUnfundedOffers(
                view(), removedOffers, ctx_.app.journal("View"));

        if (result == tecEXPIRED)
            removeExpiredNFTokenOffers(
                view(), expiredNFTokenOffers, ctx_.app.journal("View"));

        if (result == tecINCOMPLETE)
            removeDeletedTrustLines(
                view(), removedTrustLines, ctx_.app.journal("View"));

        if (result == tecEXPIRED)
            removeExpiredCredentials(
                view(), expiredCredentials, ctx_.app.journal("View"));

        applied = isTecClaim(result);
    }

    if (applied)
    {
        // Check invariants: if `tecINVARIANT_FAILED` is not returned, we can
        // proceed to apply the tx
        result = ctx_.checkInvariants(result, fee);

        if (result == tecINVARIANT_FAILED)
        {
            // Fee-claim reset: roll the transaction's effects back so that
            // only the fee deduction remains.
            std::tie(result, fee) = resetToFeeClaim(result, fee);
        }

        // We ran through the invariant checker, which can, in some cases,
        // return a tef error code. Don't apply the transaction in that case.
        if (!isTecClaim(result) && !isTesSuccess(result))
            applied = false;
    }

    if (applied && view().rules().enabled(featureBalanceRewards))
    {
        if (view().rules().enabled(fixProvisionalDoubleThreading))
        {
            uint32_t const lgrCur = view().seq();
            bool const hasIOURewardClaim =
                view().rules().enabled(featureIOURewardClaim);
            bool const has20261005 = view().rules().enabled(fix20261005);

            struct AcctBalMod
            {
                uint256 key;
                std::uint64_t bal;
            };
            struct LineBalMod
            {
                uint256 key;
                STAmount bal;
            };
            std::vector<AcctBalMod> acctMods;
            std::vector<LineBalMod> lineMods;

            ctx_.visit([&](uint256 const& key,
                           bool isDelete,
                           std::shared_ptr<SLE const> const& before,
                           std::shared_ptr<SLE const> const& after) {
                if (isDelete || !before || !after)
                    return;
                auto const nodeType = after->getType();
                if (nodeType == ltACCOUNT_ROOT)
                {
                    if (!after->isFieldPresent(sfRewardLgrFirst) ||
                        !after->isFieldPresent(sfRewardLgrLast) ||
                        !after->isFieldPresent(sfRewardAccumulator))
                        return;
                    if (!before->isFieldPresent(sfBalance))
                        return;
                    auto const prevBal = before->getFieldAmount(sfBalance);
                    if (after->isFieldPresent(sfBalance) &&
                        after->getFieldAmount(sfBalance) == prevBal)
                        return;
                    acctMods.push_back(
                        {key,
                         static_cast<std::uint64_t>(
                             prevBal.xrp().drops() / 1'000'000)});
                }
                else if (nodeType == ltRIPPLE_STATE && hasIOURewardClaim)
                {
                    if (!after->isFieldPresent(sfLowReward) &&
                        !after->isFieldPresent(sfHighReward))
                        return;
                    if (!before->isFieldPresent(sfBalance))
                        return;
                    auto const prevBal = before->getFieldAmount(sfBalance);
                    if (prevBal.native())
                        return;
                    if (after->isFieldPresent(sfBalance) &&
                        after->getFieldAmount(sfBalance) == prevBal)
                        return;
                    lineMods.push_back({key, prevBal});
                }
            });

            for (auto const& m : lineMods)
            {
                auto sle = view().peek(Keylet{ltRIPPLE_STATE, m.key});
                if (!sle)
                    continue;
                SField const* sfRewardFields[] = {&sfLowReward, &sfHighReward};
                for (auto const* sfRewardFieldPtr : sfRewardFields)
                {
                    auto const& sfRewardField = *sfRewardFieldPtr;
                    if (!sle->isFieldPresent(sfRewardField))
                        continue;

                    auto balance_ = m.bal;
                    if (sfRewardField == sfHighReward)
                        balance_.negate();
                    if (balance_.negative())
                        balance_.clear();

                    auto& reward = sle->peekFieldObject(sfRewardField);
                    uint32_t lgrLast = reward.getFieldU32(sfRewardLgrLast);
                    uint32_t lgrElapsed = lgrCur - lgrLast;

                    reward.setFieldU32(sfRewardLgrLast, lgrCur);
                    if (lgrElapsed > lgrCur || lgrElapsed == 0)
                        continue;

                    auto accum =
                        reward.getFieldAmount(sfTrustLineRewardAccumulator);
                    STAmount accumNew;
                    try
                    {
                        accumNew = accum +
                            multiply(balance_,
                                     STAmount(((uint64_t)lgrElapsed)),
                                     balance_.issue());
                    }
                    catch (std::exception const&)
                    {
                        continue;
                    }
                    if (accumNew <= accum)
                        continue;
                    reward.setFieldAmount(
                        sfTrustLineRewardAccumulator, accumNew);
                }
                view().update(sle);
            }

            for (auto const& m : acctMods)
            {
                if (!has20261005 && m.bal == 0)
                    continue;

                auto sle = view().peek(Keylet{ltACCOUNT_ROOT, m.key});
                if (!sle)
                    continue;
                if (!sle->isFieldPresent(sfRewardLgrFirst) ||
                    !sle->isFieldPresent(sfRewardLgrLast) ||
                    !sle->isFieldPresent(sfRewardAccumulator))
                    continue;

                uint32_t lgrLast = sle->getFieldU32(sfRewardLgrLast);
                uint32_t lgrElapsed = lgrCur - lgrLast;
                if (lgrElapsed > lgrCur || lgrElapsed == 0)
                {
                    if (has20261005)
                    {
                        sle->setFieldU32(sfRewardLgrLast, lgrCur);
                        view().update(sle);
                    }
                    continue;
                }

                uint64_t accum = sle->getFieldU64(sfRewardAccumulator);
                uint64_t accumNew = accum + m.bal * ((uint64_t)lgrElapsed);
                if (accumNew < accum)
                {
                    if (has20261005)
                    {
                        sle->setFieldU32(sfRewardLgrLast, lgrCur);
                        view().update(sle);
                    }
                    continue;
                }

                sle->setFieldU64(sfRewardAccumulator, accumNew);
                sle->setFieldU32(sfRewardLgrLast, lgrCur);
                view().update(sle);
            }
        }
        else
        {
            TxMeta metaRaw = ctx_.generateProvisionalMeta();
            metaRaw.setResult(result, 0);
            STObject const meta = metaRaw.getAsObject();

            uint32_t lgrCur = view().seq();

            bool const hasIOURewardClaim =
                view().rules().enabled(featureIOURewardClaim);

            // iterate all affected balances
            for (auto const& node : meta.getFieldArray(sfAffectedNodes))
            {
                SField const& metaType = node.getFName();
                uint16_t nodeType = node.getFieldU16(sfLedgerEntryType);

                // we only care about ltACCOUNT_ROOT and ltRIPPLE_STATE objects
                // being modified or created
                if ((nodeType != ltACCOUNT_ROOT &&
                     nodeType != ltRIPPLE_STATE) ||
                    metaType == sfDeletedNode)
                    continue;

                // ltRippleState
                if (nodeType == ltRIPPLE_STATE)
                {
                    if (!hasIOURewardClaim)
                        continue;

                    if (!node.isFieldPresent(sfPreviousFields) ||
                        !node.isFieldPresent(sfLedgerIndex))
                        continue;
                    auto sle = view().peek(Keylet{
                        ltRIPPLE_STATE, node.getFieldH256(sfLedgerIndex)});
                    if (!sle)
                        continue;
                    STObject& previousFields = (const_cast<STObject&>(node))
                                                   .getField(sfPreviousFields)
                                                   .downcast<STObject>();
                    if (!previousFields.isFieldPresent(sfBalance))
                        continue;

                    auto balance = previousFields.getFieldAmount(sfBalance);

                    if (balance.native())
                        continue;

                    SField const* sfRewardFields[] = {
                        &sfLowReward, &sfHighReward};
                    for (auto const* sfRewardFieldPtr : sfRewardFields)
                    {
                        auto const& sfRewardField = *sfRewardFieldPtr;

                        if (!sle->isFieldPresent(sfRewardField))
                            continue;

                        auto balance_ = balance;
                        if (sfRewardField == sfHighReward)
                            balance_.negate();

                        if (balance_.negative())
                            balance_.clear();

                        auto& reward = sle->peekFieldObject(sfRewardField);
                        uint32_t lgrLast = reward.getFieldU32(sfRewardLgrLast);
                        uint32_t lgrElapsed = lgrCur - lgrLast;

                        // update even in cases such as overflow or underflow.
                        reward.setFieldU32(sfRewardLgrLast, lgrCur);

                        // overflow safety
                        if (lgrElapsed > lgrCur || lgrElapsed == 0)
                            continue;

                        auto accum =
                            reward.getFieldAmount(sfTrustLineRewardAccumulator);

                        STAmount accumNew;
                        try
                        {
                            accumNew = accum +
                                multiply(balance_,
                                         STAmount(((uint64_t)lgrElapsed)),
                                         balance_.issue());
                        }
                        catch (std::exception const&)
                        {
                            // Overflow detected, skip this reward calculation
                            continue;
                        }

                        // check for overflow(<) and underflow(=)
                        if (accumNew <= accum)
                            continue;

                        reward.setFieldAmount(
                            sfTrustLineRewardAccumulator, accumNew);
                    }

                    view().update(sle);
                    continue;
                }

                // ltAccountRoot
                if (!node.isFieldPresent(sfPreviousFields) ||
                    !node.isFieldPresent(sfLedgerIndex))
                    continue;

                auto sle = view().peek(
                    Keylet{ltACCOUNT_ROOT, node.getFieldH256(sfLedgerIndex)});

                if (!sle)
                    continue;

                if (!sle->isFieldPresent(sfRewardLgrFirst) ||
                    !sle->isFieldPresent(sfRewardLgrLast) ||
                    !sle->isFieldPresent(sfRewardAccumulator))
                    continue;

                STObject& finalFields = (const_cast<STObject&>(node))
                                            .getField(sfPreviousFields)
                                            .downcast<STObject>();

                if (!finalFields.isFieldPresent(sfBalance))
                    continue;

                bool const has20261005 = view().rules().enabled(fix20261005);

                uint64_t bal =
                    finalFields.getFieldAmount(sfBalance).xrp().drops() /
                    1'000'000;

                if (!has20261005 && bal == 0)
                    continue;

                uint32_t lgrLast = sle->getFieldU32(sfRewardLgrLast);

                uint32_t lgrElapsed = lgrCur - lgrLast;

                // overflow safety
                if (lgrElapsed > lgrCur || lgrElapsed == 0)
                {
                    if (has20261005)
                    {
                        sle->setFieldU32(sfRewardLgrLast, lgrCur);
                        view().update(sle);
                    }
                    continue;
                }

                uint64_t accum = sle->getFieldU64(sfRewardAccumulator);

                // When bal == 0 there is no accumulator contribution to add,
                // but the marker must still advance (handled below) so the
                // stale span cannot be reused. accumNew == accum in that case.
                uint64_t accumNew = accum + bal * ((uint64_t)lgrElapsed);

                // check for overflow
                if (accumNew < accum)
                {
                    if (has20261005)
                    {
                        sle->setFieldU32(sfRewardLgrLast, lgrCur);
                        view().update(sle);
                    }
                    continue;
                }

                sle->setFieldU64(sfRewardAccumulator, accumNew);
                sle->setFieldU32(sfRewardLgrLast, lgrCur);

                view().update(sle);
            }
        }
    }

    // Post-application (Weak TSH/AAW) Hooks are executed here.
    // These TSH do not have the ability to rollback.
    // The callback, if any, is also executed here.
    if (applied && hooksEnabled)
    {
        bool const hasEmitDetails = ctx_.tx.isFieldPresent(sfEmitDetails);
        bool const hasIOUIssuerWeakTSH =
            view().rules().enabled(featureIOUIssuerWeakTSH);

        if (hasIOUIssuerWeakTSH)
        {
            bool anyRippleState = false;
            bool const hasDeletedLinesFix =
                view().rules().enabled(fixWeakTSHDeletedLines);
            ctx_.visit([this, &anyRippleState, hasDeletedLinesFix](
                           uint256 const&,
                           bool isDelete,
                           std::shared_ptr<SLE const> const& before,
                           std::shared_ptr<SLE const> const& after) {
                if (isDelete)
                {
                    if (hasDeletedLinesFix && before &&
                        before->getType() == ltRIPPLE_STATE &&
                        (*before)[sfBalance] != beast::zero)
                    {
                        additionalWeakTSH_.emplace(
                            (*before)[sfLowLimit].getIssuer());
                        additionalWeakTSH_.emplace(
                            (*before)[sfHighLimit].getIssuer());
                    }
                    if (before && before->getType() == ltRIPPLE_STATE)
                        anyRippleState = true;
                }
                else if (
                    (before && before->getType() == ltRIPPLE_STATE) ||
                    (after && after->getType() == ltRIPPLE_STATE))
                {
                    anyRippleState = true;
                }
            });

            if (anyRippleState)
            {
                ApplyViewImpl& avi = dynamic_cast<ApplyViewImpl&>(ctx_.view());
                addWeakTSHFromBalanceChanges(avi);
            }
        }
        else
        {
            tsh = hook::getTransactionalStakeHolders(ctx_.tx, ctx_.view());
        }

        // Only build provisional TxMeta if a callback, again-as-weak hook,
        // weak TSH account with hooks, or legacy threading behavior requires
        // it.
        bool needProMeta =
            !view().rules().enabled(fixProvisionalDoubleThreading) ||
            hasEmitDetails || !aawMap.empty();

        if (!needProMeta)
        {
            for (auto const& [tshAcc, canRollback] : tsh)
            {
                if (canRollback || tshAcc == account_)
                    continue;
                auto const h = view().read(keylet::hook(tshAcc));
                if (h && h->isFieldPresent(sfHooks))
                {
                    needProMeta = true;
                    break;
                }
            }
        }
        if (!needProMeta)
        {
            for (auto const& weakTsh : additionalWeakTSH_)
            {
                if (weakTsh == account_)
                    continue;
                auto const h = view().read(keylet::hook(weakTsh));
                if (h && h->isFieldPresent(sfHooks))
                {
                    needProMeta = true;
                    break;
                }
            }
        }

        std::shared_ptr<STObject const> proMeta;
        if (needProMeta)
        {
            TxMeta meta = ctx_.generateProvisionalMeta();
            meta.setResult(result, 0);
            proMeta = std::make_shared<STObject const>(meta.getAsObject());
        }

        // perform callback logic and remove emission entry if applicable
        if (hasEmitDetails)
        {
            doHookCallback(proMeta);
            hook::removeEmissionEntry(ctx_);
        }

        // process weak TSH
        hook::HookStateMap stateMap;
        std::vector<hook::HookResult> weakResults;

        doTSH(false, tsh, stateMap, weakResults, proMeta);

        // execute any hooks that nominated for 'again as weak'
        for (auto const& [accID, requests] : aawMap)
            doAgainAsWeak(accID, requests, stateMap, weakResults, proMeta);

        // Write hook results. These hooks share one state map and cannot
        // fail the transaction. If the ledger refuses any entry of the map
        // then none of it is written and none of these hooks emits: each
        // was told its writes succeeded, and a hook's emitted transactions
        // must not go out without the state it wrote alongside them.
        bool const stateWritten = commitHookState(stateMap);
        if (!stateWritten)
        {
            JLOG(j_.warn())
                << "HookError[TX:" << ctx_.tx.getTransactionID()
                << "]: Weak hook state could not be written, discarding it "
                   "and the emitted transactions of the weak hooks";
        }
        // as with its state, a weakly executed hook that did not end in
        // accept does not get to emit
        for (auto& weakResult : weakResults)
        {
            if (!stateWritten)
                weakResult.changedStateCount = 0;

            hook::finalizeHookResult(
                weakResult,
                ctx_,
                stateWritten && isTesSuccess(result) &&
                    weakResult.exitType == hook_api::ExitType::ACCEPT);
        }

        if (ctx_.size() > oversizeMetaDataCap)
        {
            if (!view().rules().enabled(fixOversizeFeeClaim))
            {
                result = tecOVERSIZE;
            }
            else if (view().flags() & tapFAIL_HARD)
            {
                // As above, with tapFAIL_HARD a tec result must not do
                // anything.
                discardView();
                result = tecOVERSIZE;
                applied = false;
            }
            else
            {
                // fixOversizeFeeClaim: a tec result only claims a fee, so
                // roll back the transaction along with what its hooks wrote.
                std::tie(result, fee) = resetOversize(fee);
                applied = isTecClaim(result);

                // The reset also restored the emission entry removed above.
                // An emitted transaction that only claims a fee still has to
                // leave the emission directory.
                if (applied)
                    hook::removeEmissionEntry(ctx_);
            }
        }
    }

    std::optional<TxMeta> metadata;
    if (applied)
    {
        // Transaction succeeded fully or (retries are not allowed and the
        // transaction could claim a fee)

        // The transactor and invariant checkers guarantee that this will
        // *never* trigger but if it, somehow, happens, don't allow a tx
        // that charges a negative fee.
        if (fee < beast::zero)
            Throw<std::logic_error>("fee charged is negative!");

        // Charge whatever fee they specified. The fee has already been
        // deducted from the balance of the account that issued the
        // transaction. We just need to account for it in the ledger
        // header.
        if (!view().open() && fee != beast::zero)
            ctx_.destroyXRP(fee);

        // Once we call apply, we will no longer be able to look at view()
        auto outcome = ctx_.apply(result);

        if (outcome.metaDataTooLarge)
        {
            // The metadata does not fit in a transaction entry, so nothing was
            // written. Replace the result with tecOVERSIZE: a fee claim from a
            // plain reset or, under fixOversizeFeeClaim, a pseudo-transaction
            // without the effects of its Hooks.
            //
            // tapFAIL_HARD is not re-checked here. It is only ever set on the
            // open-ledger submission path, and metadata is only built on a
            // closed ledger or in a dry run, so this branch cannot run with
            // it.
            std::tie(result, fee) = resetOversize(fee);
            if (result != tecOVERSIZE)
            {
                JLOG(j_.trace()) << "not applied " << transToken(result);
                return {result, false};
            }

            // The reset discarded the removal of the emission entry along
            // with the view. An emitted transaction that only claims a fee
            // still has to leave the emission directory.
            if (hooksEnabled)
                hook::removeEmissionEntry(ctx_);

            // The reset discarded the fee destroyed above along with the view.
            if (!view().open() && fee != beast::zero)
                ctx_.destroyXRP(fee);

            outcome = ctx_.apply(result);
            if (outcome.metaDataTooLarge)
            {
                // Fee claims also consume the Ticket. If that metadata cannot
                // fit, reject without charging or applying anything.
                discardView();
                JLOG(j_.trace()) << "not applied " << transToken(tefTOO_BIG);
                return {tefTOO_BIG, false};
            }
        }

        metadata = std::move(outcome.metadata);
    }

    if (ctx_.flags() & tapDRY_RUN)
    {
        applied = false;
    }

    JLOG(j_.trace()) << (applied ? "applied " : "not applied ")
                     << transToken(result);

    return {result, applied, metadata};
}

}  // namespace ripple
