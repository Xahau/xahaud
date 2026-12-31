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

#ifndef RIPPLE_TEST_JTX_HOOK_H_INCLUDED
#define RIPPLE_TEST_JTX_HOOK_H_INCLUDED

#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <xrpld/app/hook/applyHook.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/json/json_value.h>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace ripple {
namespace test {
namespace jtx {

Json::Value
sethook(Account const& account, std::optional<std::vector<Json::Value>> hooks);

/** Build a HookSetObject that creates a hook from the wasm. */

Json::Value
hso_create(std::string const& wasmHex);

Json::Value
hso_install(uint256 const& hash);

Json::Value
hso_update();

Json::Value
hso_delete();

Json::Value
hso_delete_ns(uint256 const& ns);

/** Build a HookSetObject and apply each modifier to it, in order.

    A modifier is anything callable with the HookSetObject json, e.g.
    hso(wasm, hookname("41424344"), hookflags(hsfCOLLECT)).
*/
/** @{ */
Json::Value
hso(std::string const& wasmHex, auto const&... fN)
{
    auto jv = hso_create(wasmHex);
    (fN(jv), ...);
    return jv;
}

Json::Value
hso(std::vector<uint8_t> const& wasmBytes, auto const&... fN)
{
    return hso(strHex(wasmBytes), fN...);
}

Json::Value
hso_create(std::string const& wasmHex, auto const&... fN)
{
    auto jv = hso_create(wasmHex);
    (fN(jv), ...);
    return jv;
}

Json::Value
hso_create(std::vector<uint8_t> const& wasmBytes, auto const&... fN)
{
    return hso_create(strHex(wasmBytes), fN...);
}

Json::Value
hso_install(uint256 const& hash, auto const&... fN)
{
    auto jv = hso_install(hash);
    (fN(jv), ...);
    return jv;
}

Json::Value
hso_update(auto const&... fN)
{
    auto jv = hso_update();
    (fN(jv), ...);
    return jv;
}
/** @} */

/** Set the Flags of a HookSetObject. */
class hookflags
{
    std::uint32_t flags_;

public:
    explicit hookflags(std::uint32_t flags) : flags_(flags)
    {
    }
    void
    operator()(Json::Value& jv) const;
};

/** Set the HookOn of a HookSetObject. */
class hookon
{
    std::optional<uint256> on_;
    std::optional<uint256> on_incoming_;
    std::optional<uint256> on_outgoing_;

public:
    hookon(uint256 const& on)
        : on_(on), on_incoming_(std::nullopt), on_outgoing_(std::nullopt)
    {
    }
    hookon(uint256 const& on_incoming, uint256 const& on_outgoing)
        : on_(std::nullopt)
        , on_incoming_(on_incoming)
        , on_outgoing_(on_outgoing)
    {
    }
    void
    operator()(Json::Value& jv) const;
};

/** Set the HookCanEmit of a HookSetObject. */
class hookcanemit
{
    uint256 can_emit_;

public:
    explicit hookcanemit(uint256 const& can_emit) : can_emit_(can_emit)
    {
    }
    void
    operator()(Json::Value& jv) const;
};

/** Set the HookNamespace of a HookSetObject. */
class hookns
{
    uint256 ns_;

public:
    explicit hookns(uint256 const& ns) : ns_(ns)
    {
    }
    void
    operator()(Json::Value& jv) const;
};

/** Set HookName, on a transaction or on a HookSetObject. */
class hookname
{
    std::string name_;

public:
    hookname(std::string const& name) : name_(name)
    {
    }
    /** Set the HookName on a transaction. */
    void
    operator()(Env&, JTx& jt) const;
    /** Set the HookName on a HookSetObject. */
    void
    operator()(Json::Value& jv) const;
};

/** One entry of a HookParameters array. Name and value are hex strings.
    Without a value the entry carries only HookParameterName. */
struct hookparam
{
    std::string name;
    std::optional<std::string> value = std::nullopt;
};

/** Set HookParameters, on a transaction or on a HookSetObject.

    hookparams({{"CAFE", "FACADE"}, {"AA"}}) sets two parameters, the second
    without a value. hookparams() sets an empty array.

    To apply it to json directly from a named vector write
    hookparams{v}(jv); the statement hookparams(v)(jv); declares v.
*/
class hookparams
{
    std::vector<hookparam> params_;

public:
    hookparams(std::vector<hookparam> params = {}) : params_(std::move(params))
    {
    }
    hookparams(std::initializer_list<hookparam> params) : params_(params)
    {
    }
    /** Set the HookParameters on a transaction. */
    void
    operator()(Env&, JTx& jt) const;
    /** Set the HookParameters on a HookSetObject. */
    void
    operator()(Json::Value& jv) const;
};

/** One entry of a HookGrants array. */
struct hookgrant
{
    uint256 hash;
    std::optional<Account> authorize = std::nullopt;
};

/** Set the HookGrants of a HookSetObject. hookgrants() sets an empty array.
 */
class hookgrants
{
    std::vector<hookgrant> grants_;

public:
    hookgrants(std::vector<hookgrant> grants = {}) : grants_(std::move(grants))
    {
    }
    void
    operator()(Json::Value& jv) const;
};

struct StubHookResult
{
    ripple::uint256 const hookSetTxnID = ripple::uint256();
    ripple::uint256 const hookHash = ripple::uint256();
    ripple::uint256 const hookCanEmit = ripple::uint256();
    ripple::uint256 const hookNamespace = ripple::uint256();

    std::queue<
        std::shared_ptr<ripple::Transaction>,
        std::list<std::shared_ptr<ripple::Transaction>>>
        emittedTxn{};
    std::optional<hook::HookStateMap> stateMap = std::nullopt;
    uint16_t changedStateCount = 0;
    std::map<
        ripple::uint256,  // hook hash
        std::map<
            std::vector<uint8_t>,  // hook param name
            std::vector<uint8_t>   // hook param value
            >>
        hookParamOverrides = {};

    std::optional<std::map<std::vector<uint8_t>, std::vector<uint8_t>>>
        hookParams = std::nullopt;
    std::set<ripple::uint256> hookSkips = {};
    hook_api::ExitType exitType = hook_api::ExitType::ROLLBACK;
    std::string exitReason{""};
    int64_t exitCode{-1};
    uint64_t instructionCount{0};
    bool hasCallback = false;
    bool isCallback = false;
    bool isStrong = false;
    uint32_t wasmParam = 0;
    uint32_t overrideCount = 0;
    uint8_t hookChainPosition = 0;
    bool foreignStateSetDisabled = false;
    bool executeAgainAsWeak = false;
    std::shared_ptr<STObject const> provisionalMeta = nullptr;
};

struct StubHookContext
{
    std::map<uint32_t, hook::SlotEntry> slot{};
    std::queue<uint32_t, std::list<uint32_t>> slot_free{};
    uint32_t slot_counter{0};
    uint16_t emit_nonce_counter{0};
    uint16_t ledger_nonce_counter{0};
    int64_t expected_etxn_count{-1};
    std::map<ripple::uint256, bool> nonce_used{};
    uint32_t generation = 0;
    uint64_t burden = 0;
    hook::FlatGuardMap guard_map{};
    StubHookResult result = {};
    std::optional<ripple::STObject> emitFailure = std::nullopt;
    const hook::HookExecutor* module = 0;
};

// Overload that takes external stateMap to avoid dangling reference
hook::HookContext
makeStubHookContext(
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& hookAccount,
    ripple::AccountID const& otxnAccount,
    StubHookContext const& stubHookContext,
    hook::HookStateMap& stateMap);

hook::HookContext
makeStubHookContext(
    ripple::ApplyContext& applyCtx,
    ripple::AccountID const& hookAccount,
    ripple::AccountID const& otxnAccount,
    StubHookContext const& stubHookContext);

}  // namespace jtx
}  // namespace test
}  // namespace ripple

#endif
