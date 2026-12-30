//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2023 XRPL Labs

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

#include <test/jtx/hook.h>
#include <xrpld/app/hook/applyHook.h>
#include <xrpl/basics/contract.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/jss.h>
#include <stdexcept>

namespace ripple {
namespace test {
namespace jtx {

Json::Value
sethook(Account const& account, std::optional<std::vector<Json::Value>> hooks)
{
    Json::Value jv;
    jv[jss::Account] = account.human();
    jv[jss::TransactionType] = jss::SetHook;

    if (hooks)
    {
        jv[jss::Hooks] = Json::Value{Json::arrayValue};
        for (uint64_t i = 0; i < hooks->size(); ++i)
            jv[jss::Hooks][i][jss::Hook] = (*hooks)[i];
    }
    return jv;
}

Json::Value
hso_create(std::string const& wasmHex)
{
    if (wasmHex.size() == 0)
        throw std::runtime_error(
            "empty hook wasm passed to hso(): run "
            "src/test/app/build_test_hooks.sh to generate the hook wasm");

    Json::Value jv;
    jv[jss::CreateCode] = wasmHex;
    {
        jv[jss::HookOn] = to_string(uint256{beast::zero});
        jv[jss::HookNamespace] = to_string(uint256{beast::zero});
        jv[jss::HookApiVersion] = Json::Value{0};
    }
    return jv;
}

Json::Value
hso_install(uint256 const& hash)
{
    Json::Value jv;
    jv[jss::HookHash] = to_string(hash);
    return jv;
}

Json::Value
hso_update()
{
    Json::Value jv;
    return jv;
}

Json::Value
hso_delete()
{
    Json::Value jv;
    jv[jss::CreateCode] = "";
    jv[jss::Flags] = hsfOVERRIDE;
    return jv;
}

Json::Value
hso_delete_ns(uint256 const& ns)
{
    Json::Value jv;
    jv[jss::Flags] = hsfNSDELETE;
    jv[jss::HookNamespace] = to_string(ns);
    return jv;
}

void
hookflags::operator()(Json::Value& jv) const
{
    jv[jss::Flags] = flags_;
}

void
hookon::operator()(Json::Value& jv) const
{
    if (on_)
    {
        jv.removeMember(jss::HookOnIncoming);
        jv.removeMember(jss::HookOnOutgoing);
        jv[jss::HookOn] = to_string(*on_);
    }
    else
    {
        jv.removeMember(jss::HookOn);
        jv[jss::HookOnIncoming] = to_string(*on_incoming_);
        jv[jss::HookOnOutgoing] = to_string(*on_outgoing_);
    }
}

void
hookcanemit::operator()(Json::Value& jv) const
{
    jv[jss::HookCanEmit] = to_string(can_emit_);
}

void
hookns::operator()(Json::Value& jv) const
{
    jv[jss::HookNamespace] = to_string(ns_);
}

void
hookname::operator()(Env&, JTx& jt) const
{
    (*this)(jt.jv);
}

void
hookname::operator()(Json::Value& jv) const
{
    jv[jss::HookName] = name_;
}

void
hookparams::operator()(Env&, JTx& jt) const
{
    (*this)(jt.jv);
}

void
hookparams::operator()(Json::Value& jv) const
{
    Json::Value params{Json::arrayValue};
    for (auto const& p : params_)
    {
        auto& pv = params.append(Json::objectValue)[jss::HookParameter];
        pv[jss::HookParameterName] = p.name;
        if (p.value)
            pv[jss::HookParameterValue] = *p.value;
    }
    jv[jss::HookParameters] = params;
}

void
hookgrants::operator()(Json::Value& jv) const
{
    Json::Value grants{Json::arrayValue};
    for (auto const& g : grants_)
    {
        auto& gv = grants.append(Json::objectValue)[jss::HookGrant];
        gv[jss::HookHash] = to_string(g.hash);
        if (g.authorize)
            gv[jss::Authorize] = g.authorize->human();
    }
    jv[jss::HookGrants] = grants;
}

// Helper function to create HookContext with external stateMap
hook::HookContext
makeStubHookContext(
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& hookAccount,
    ripple::AccountID const& otxnAccount,
    StubHookContext const& stubHookContext,
    hook::HookStateMap& stateMap)
{
    auto& result = stubHookContext.result;
    // HookResult::hookParams is a const& that must outlive the returned
    // context, so a function-local copy would dangle. Same thread_local
    // workaround as stateMap below: each call resets it.
    thread_local std::map<std::vector<uint8_t>, std::vector<uint8_t>>
        hookParams;
    hookParams = result.hookParams.value_or(
        std::map<std::vector<uint8_t>, std::vector<uint8_t>>{});
    return hook::HookContext{
        .applyCtx = applyCtx,
        .slot =
            hook::SlotTable{
                applyCtx.view().rules(),
                stubHookContext.slot,
                stubHookContext.slot_free,
                stubHookContext.slot_counter},
        .emit_nonce_counter = stubHookContext.emit_nonce_counter,
        .ledger_nonce_counter = stubHookContext.ledger_nonce_counter,
        .expected_etxn_count = stubHookContext.expected_etxn_count,
        .nonce_used = stubHookContext.nonce_used,
        .generation = stubHookContext.generation,
        .burden = stubHookContext.burden,
        .guard_map = stubHookContext.guard_map,
        .result =
            {
                .hookSetTxnID = result.hookSetTxnID,
                .hookHash = result.hookHash,
                .hookCanEmit = result.hookCanEmit,
                .accountKeylet = keylet::account(hookAccount),
                .hookKeylet = keylet::hook(hookAccount),
                .account = hookAccount,
                .otxnAccount = otxnAccount,
                .hookNamespace = result.hookNamespace,
                .emittedTxn = result.emittedTxn,
                .stateMap = stateMap,
                .changedStateCount = result.changedStateCount,
                .hookParamOverrides = result.hookParamOverrides,
                .hookParams = hookParams,
                .hookSkips = result.hookSkips,
                .exitType = result.exitType,
                .exitReason = result.exitReason,
                .exitCode = result.exitCode,
                .instructionCount = result.instructionCount,
                .hasCallback = result.hasCallback,
                .isCallback = result.isCallback,
                .isStrong = result.isStrong,
                .wasmParam = result.wasmParam,
                .overrideCount = result.overrideCount,
                .hookChainPosition = result.hookChainPosition,
                .foreignStateSetDisabled = result.foreignStateSetDisabled,
                .executeAgainAsWeak = result.executeAgainAsWeak,
                .provisionalMeta = result.provisionalMeta,
                .foreignStateGrantCache = {},
            },
        .emitFailure = stubHookContext.emitFailure,
        .module = nullptr,
        .api_ = nullptr};
}

// Original function - WARNING: stateMap reference may become dangling
// Only use when stateMap access is not needed after HookContext creation
hook::HookContext
makeStubHookContext(
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& hookAccount,
    ripple::AccountID const& otxnAccount,
    StubHookContext const& stubHookContext)
{
    // Use thread_local to keep stateMap alive
    // Note: This is a workaround; each call resets the stateMap
    thread_local hook::HookStateMap stateMap;
    stateMap = stubHookContext.result.stateMap.value_or(hook::HookStateMap{});
    return makeStubHookContext(
        applyCtx, hookAccount, otxnAccount, stubHookContext, stateMap);
}

}  // namespace jtx
}  // namespace test
}  // namespace ripple
