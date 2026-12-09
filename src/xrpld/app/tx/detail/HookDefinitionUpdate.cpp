//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2025 XRPL-Labs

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

#include <xrpld/app/tx/detail/HookDefinitionUpdate.h>
#include <xrpl/protocol/TxFlags.h>

namespace ripple {

std::uint32_t
HookDefinitionUpdate::getFlagsMask(PreflightContext const& ctx)
{
    return tfHookDefinitionUpdateMask;
}

NotTEC
HookDefinitionUpdate::preflight(PreflightContext const& ctx)
{
    auto const& tx = ctx.tx;

    // the only operation so far is the guard re-validation, so a transaction
    // without that flag would do nothing but burn its fee
    if (!tx.isFlag(tfValidateGuards))
        return temINVALID_FLAG;

    return tesSUCCESS;
}

TER
HookDefinitionUpdate::preclaim(PreclaimContext const& ctx)
{
    auto const& view = ctx.view;
    auto const& tx = ctx.tx;

    if (!view.exists(keylet::hookDefinition(tx.getFieldH256(sfHookHash))))
        return tecNO_ENTRY;

    return tesSUCCESS;
}

TER
HookDefinitionUpdate::doApply()
{
    auto& view = ctx_.view();
    auto const& tx = ctx_.tx;

    auto hookDefSle =
        view.peek(keylet::hookDefinition(tx.getFieldH256(sfHookHash)));
    if (!hookDefSle)
        return tefINTERNAL;  // LCOV_EXCL_LINE

    Blob hook = hookDefSle->getFieldVL(sfCreateCode);

    // the guard checker throws on wasm it cannot parse. As in SetHook, that
    // is handled the same way as wasm it rejects.
    std::optional<std::pair<uint64_t, uint64_t>> result;
    try
    {
        result = hook::doValidateGuards(tx, hook, view.rules(), ctx_.journal);
    }
    catch (std::exception const& e)
    {
        JLOG(j_.warn()) << "HookDefinitionUpdate: guard validation of "
                        << tx.getFieldH256(sfHookHash)
                        << " threw: " << e.what();
    }

    if (!result)
        // A definition that was accepted when it was set, but does not pass
        // the guard checker as it is now, stays as it is: it is neither
        // updated nor deleted.
        return tecFAILED_PROCESSING;

    auto const [hookCost, callbackCost] = *result;

    // if result is same as old, don't update sle
    if (hookCost == hookDefSle->getFieldU64(sfHookCost) &&
        callbackCost == hookDefSle->getFieldU64(sfHookCallbackCost))
        return tesSUCCESS;

    hookDefSle->setFieldU64(sfHookCost, hookCost);
    if (callbackCost > 0)
        hookDefSle->setFieldU64(sfHookCallbackCost, callbackCost);
    else
        hookDefSle->makeFieldAbsent(sfHookCallbackCost);

    // remove old fee fields
    hookDefSle->makeFieldAbsent(sfFee);
    hookDefSle->makeFieldAbsent(sfHookCallbackFee);

    view.update(hookDefSle);

    return tesSUCCESS;
}

XRPAmount
HookDefinitionUpdate::calculateBaseFee(ReadView const& view, STTx const& tx)
{
    auto const baseFee = Transactor::calculateBaseFee(view, tx);

    auto const& hookDefSle =
        view.read(keylet::hookDefinition(tx.getFieldH256(sfHookHash)));

    if (!hookDefSle)
        // no hook definition, no guard validation, no additional fee
        return baseFee;

    auto const hookCodeSize = hookDefSle->getFieldVL(sfCreateCode).size();

    return baseFee + XRPAmount{hook::computeCreationFee(hookCodeSize)};
}

}  // namespace ripple
