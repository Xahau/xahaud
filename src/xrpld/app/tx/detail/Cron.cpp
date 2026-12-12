//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2024 XRPL-Labs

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

#include <xrpld/app/tx/detail/Cron.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Log.h>
#include <xrpl/ledger/View.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/Quality.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/st.h>

namespace ripple {

template <>
NotTEC
Transactor::invokePreflight<Cron>(PreflightContext const& ctx)
{
    if (!ctx.rules.enabled(featureCron))
        return temDISABLED;

    // 0 means "Allow any flags"
    if (auto const ret = preflight0(ctx, 0))
        return ret;
    auto account = ctx.tx.getAccountID(sfAccount);
    if (account != beast::zero)
    {
        JLOG(ctx.j.warn()) << "Cron: Bad source id";
        return temBAD_SRC_ACCOUNT;
    }

    // No point in going any further if the transaction fee is malformed.
    auto const fee = ctx.tx.getFieldAmount(sfFee);
    if (!fee.native() || fee != beast::zero)
    {
        JLOG(ctx.j.warn()) << "Cron: invalid fee";
        return temBAD_FEE;
    }

    if (!ctx.tx.getSigningPubKey().empty() || !ctx.tx.getSignature().empty() ||
        ctx.tx.isFieldPresent(sfSigners))
    {
        JLOG(ctx.j.warn()) << "Cron: Bad signature";
        return temBAD_SIGNATURE;
    }

    // Cron skips preflight1, where every other transaction type has these
    // gated on featureJsonTx; same reasoning as Change::preflight.
    if (ctx.tx.isFieldPresent(sfTime) || ctx.tx.isFieldPresent(sfJsonTxDelta))
    {
        JLOG(ctx.j.warn()) << "Cron: JsonTx fields on a pseudo-transaction";
        return temMALFORMED;
    }

    if (ctx.tx.getFieldU32(sfSequence) != 0 ||
        ctx.tx.isFieldPresent(sfPreviousTxnID))
    {
        JLOG(ctx.j.warn()) << "Cron: Bad sequence";
        return temBAD_SEQUENCE;
    }

    return tesSUCCESS;
}

TER
Cron::preclaim(PreclaimContext const& ctx)
{
    if (!ctx.view.rules().enabled(featureCron))
        return temDISABLED;

    return tesSUCCESS;
}

TER
Cron::doApply()
{
    auto& view = ctx_.view();
    auto const& tx = ctx_.tx;

    if (view.rules().enabled(fixCronStacking))
    {
        if (auto const seq = tx.getFieldU32(sfLedgerSequence);
            seq != view.info().seq)
        {
            // LCOV_EXCL_START
            JLOG(j_.warn()) << "Cron: wrong ledger seq=" << seq;
            return tefFAILURE;
            // LCOV_EXCL_STOP
        }
    }

    AccountID const& id = tx.getAccountID(sfOwner);

    auto sle = view.peek(keylet::account(id));
    if (!sle)
    {
        // should never happen... but might in a race condition with acc delete
        JLOG(j_.warn()) << "Cron: sfOwner account missing. " << id;
        return tesSUCCESS;
    }

    if (!sle->isFieldPresent(sfCron))
    {
        // LCOV_EXCL_START
        JLOG(j_.warn()) << "Cron: sfCron missing from account " << id;
        return tefINTERNAL;
        // LCOV_EXCL_STOP
    }

    uint256 ptr = sle->getFieldH256(sfCron);
    Keylet klOld{ltCRON, ptr};
    auto sleCron = view.peek(klOld);
    if (!sleCron)
    {
        JLOG(j_.warn()) << "Cron: Cron object missing for account " << id;
        return tesSUCCESS;
    }

    uint32_t delay = sleCron->getFieldU32(sfDelaySeconds);
    uint32_t recur = sleCron->getFieldU32(sfRepeatCount);

    uint32_t lastStartTime = sleCron->getFieldU32(sfStartTime);

    // do all this sanity checking before we modify the ledger...
    uint32_t afterTime = lastStartTime + delay;
    if (afterTime < lastStartTime)
        return tefINTERNAL;  // LCOV_EXCL_LINE

    // Never reschedule into the past. Crons run oldest first and only so many
    // fit in a ledger, so a cron whose next start time stays behind the
    // clock, as it does when the delay is shorter than a ledger, would
    // otherwise be at the front of that queue every ledger for as long as it
    // repeats, ahead of every cron that falls due on time.
    {
        uint32_t const now = view.parentCloseTime().time_since_epoch().count();
        if (afterTime < now)
            afterTime = now;
    }

    // in all circumstances the Cron object is deleted...
    // if there are further crons to do then a new one is created at the next
    // time point

    if (!view.dirRemove(
            keylet::ownerDir(id), (*sleCron)[sfOwnerNode], klOld, false))
        return tefBAD_LEDGER;  // LCOV_EXCL_LINE

    view.erase(sleCron);

    if (recur == 0)
    {
        // already at last execution, stop here
        adjustOwnerCount(view, sle, -1, j_);
        sle->makeFieldAbsent(sfCron);
        view.update(sle);
        return tesSUCCESS;
    }

    // more executions remain, so create a new object

    Keylet klCron = keylet::cron(afterTime, id);

    // insert into owner dir, we don't need to check reserve because we've just
    // deleted an object
    auto const page =
        view.dirInsert(keylet::ownerDir(id), klCron, describeOwnerDir(id));
    if (!page)
        return tecDIR_FULL;  // LCOV_EXCL_LINE

    sleCron = std::make_shared<SLE>(klCron);

    sleCron->setFieldU64(sfOwnerNode, *page);
    sleCron->setFieldU32(sfDelaySeconds, delay);
    sleCron->setFieldU32(sfRepeatCount, recur - 1);
    sleCron->setFieldU32(sfStartTime, afterTime);
    sleCron->setAccountID(sfOwner, id);

    sle->setFieldH256(sfCron, klCron.key);

    view.insert(sleCron);
    view.update(sle);

    return tesSUCCESS;
}

void
Cron::preCompute()
{
    XRPL_ASSERT(account_ == beast::zero, "Cron: account_ is zero");
}

XRPAmount
Cron::calculateBaseFee(ReadView const& view, STTx const& tx)
{
    return XRPAmount{0};
}

}  // namespace ripple
