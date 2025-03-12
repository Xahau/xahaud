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

#include <test/jtx.h>
#include <test/jtx/hook.h>

#include <xrpld/app/tx/apply.h>

#include <xrpl/hook/Enum.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/jss.h>

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace ripple {
namespace test {

// The weak hooks of a transaction share one state map, which is written when
// the pass ends. A hook in that pass must never emit without the state it
// wrote, whatever the other accounts in the pass do.
struct WeakHookState_test : public beast::unit_test::suite
{
private:
    // Writes one byte to an entry of another account, in namespace 0, and
    // returns the result of state_foreign_set. The account, the key and the
    // number of bytes (0 deletes the entry) are placeholders, see writer().
    //
    // (module
    //   (import "env" "_g" (func $_g (param i32 i32) (result i32)))
    //   (import "env" "accept" (func $accept (param i32 i32 i64) (result i64)))
    //   (import "env" "state_foreign_set"
    //     (func $sfs (param i32 i32 i32 i32 i32 i32 i32 i32) (result i64)))
    //   (memory 1)
    //   (data (i32.const 0) "<20 x aa><32 x cc><dd>")
    //   (func $hook (param i32) (result i64)
    //     (drop (call $_g (i32.const 1) (i32.const 1)))
    //     (call $accept (i32.const 0) (i32.const 0)
    //       (call $sfs
    //         (i32.const 0) (i32.load8_u (i32.const 52))
    //         (i32.const 20) (i32.const 32)
    //         (i32.const 128) (i32.const 32)
    //         (i32.const 0) (i32.const 20))))
    //   (export "hook" (func $hook)))
    static inline std::vector<std::uint8_t> const writerWasm = {
        0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U, 0x01U, 0x1FU,
        0x04U, 0x60U, 0x02U, 0x7FU, 0x7FU, 0x01U, 0x7FU, 0x60U, 0x03U, 0x7FU,
        0x7FU, 0x7EU, 0x01U, 0x7EU, 0x60U, 0x08U, 0x7FU, 0x7FU, 0x7FU, 0x7FU,
        0x7FU, 0x7FU, 0x7FU, 0x7FU, 0x01U, 0x7EU, 0x60U, 0x01U, 0x7FU, 0x01U,
        0x7EU, 0x02U, 0x2FU, 0x03U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x02U, 0x5FU,
        0x67U, 0x00U, 0x00U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x06U, 0x61U, 0x63U,
        0x63U, 0x65U, 0x70U, 0x74U, 0x00U, 0x01U, 0x03U, 0x65U, 0x6EU, 0x76U,
        0x11U, 0x73U, 0x74U, 0x61U, 0x74U, 0x65U, 0x5FU, 0x66U, 0x6FU, 0x72U,
        0x65U, 0x69U, 0x67U, 0x6EU, 0x5FU, 0x73U, 0x65U, 0x74U, 0x00U, 0x02U,
        0x03U, 0x02U, 0x01U, 0x03U, 0x05U, 0x03U, 0x01U, 0x00U, 0x01U, 0x07U,
        0x08U, 0x01U, 0x04U, 0x68U, 0x6FU, 0x6FU, 0x6BU, 0x00U, 0x03U, 0x0AU,
        0x27U, 0x01U, 0x25U, 0x00U, 0x41U, 0x01U, 0x41U, 0x01U, 0x10U, 0x00U,
        0x1AU, 0x41U, 0x00U, 0x41U, 0x00U, 0x41U, 0x00U, 0x41U, 0x34U, 0x2DU,
        0x00U, 0x00U, 0x41U, 0x14U, 0x41U, 0x20U, 0x41U, 0x80U, 0x01U, 0x41U,
        0x20U, 0x41U, 0x00U, 0x41U, 0x14U, 0x10U, 0x02U, 0x10U, 0x01U, 0x0BU,
        0x0BU, 0x3BU, 0x01U, 0x00U, 0x41U, 0x00U, 0x0BU, 0x35U, 0xAAU, 0xAAU,
        0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU,
        0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xAAU, 0xCCU, 0xCCU,
        0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU,
        0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU,
        0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU, 0xCCU,
        0xDDU};

    // Writes entry 0 of its own namespace 0 and emits a payment to the genesis
    // account. Returns the result of emit.
    //
    // (module
    //   (import "env" "_g" (func $_g (param i32 i32) (result i32)))
    //   (import "env" "accept" (func $accept (param i32 i32 i64) (result i64)))
    //   (import "env" "state_set" (func $state_set (param i32 i32 i32 i32)
    //   (result i64))) (import "env" "etxn_reserve" (func $etxn_reserve (param
    //   i32) (result i64))) (import "env" "prepare" (func $prepare (param i32
    //   i32 i32 i32) (result i64))) (import "env" "emit" (func $emit (param i32
    //   i32 i32 i32) (result i64))) (memory 1) (data (i32.const 0)
    //   "\12\00\00\61\40\00\00\00\00\0f\42\40\83\14\b5\f7\62\79\8a\53\d5\43\a0\14\ca\f8\b2\97\cf\f8\f2\f9\37\e8")
    //   (func $hook (param i32) (result i64)
    //     (drop (call $_g (i32.const 1) (i32.const 1)))
    //     (drop (call $state_set (i32.const 0) (i32.const 1) (i32.const 128)
    //     (i32.const 32))) (drop (call $etxn_reserve (i32.const 1))) (call
    //     $accept (i32.const 0) (i32.const 0)
    //       (call $emit (i32.const 512) (i32.const 32) (i32.const 1024)
    //         (i32.wrap_i64
    //           (call $prepare (i32.const 1024) (i32.const 1024) (i32.const 0)
    //           (i32.const 34))))))
    //   (export "hook" (func $hook)))
    static inline std::vector<std::uint8_t> const payerWasm = {
        0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U, 0x01U, 0x1BU,
        0x04U, 0x60U, 0x02U, 0x7FU, 0x7FU, 0x01U, 0x7FU, 0x60U, 0x03U, 0x7FU,
        0x7FU, 0x7EU, 0x01U, 0x7EU, 0x60U, 0x04U, 0x7FU, 0x7FU, 0x7FU, 0x7FU,
        0x01U, 0x7EU, 0x60U, 0x01U, 0x7FU, 0x01U, 0x7EU, 0x02U, 0x53U, 0x06U,
        0x03U, 0x65U, 0x6EU, 0x76U, 0x02U, 0x5FU, 0x67U, 0x00U, 0x00U, 0x03U,
        0x65U, 0x6EU, 0x76U, 0x06U, 0x61U, 0x63U, 0x63U, 0x65U, 0x70U, 0x74U,
        0x00U, 0x01U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x09U, 0x73U, 0x74U, 0x61U,
        0x74U, 0x65U, 0x5FU, 0x73U, 0x65U, 0x74U, 0x00U, 0x02U, 0x03U, 0x65U,
        0x6EU, 0x76U, 0x0CU, 0x65U, 0x74U, 0x78U, 0x6EU, 0x5FU, 0x72U, 0x65U,
        0x73U, 0x65U, 0x72U, 0x76U, 0x65U, 0x00U, 0x03U, 0x03U, 0x65U, 0x6EU,
        0x76U, 0x07U, 0x70U, 0x72U, 0x65U, 0x70U, 0x61U, 0x72U, 0x65U, 0x00U,
        0x02U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x04U, 0x65U, 0x6DU, 0x69U, 0x74U,
        0x00U, 0x02U, 0x03U, 0x02U, 0x01U, 0x03U, 0x05U, 0x03U, 0x01U, 0x00U,
        0x01U, 0x07U, 0x08U, 0x01U, 0x04U, 0x68U, 0x6FU, 0x6FU, 0x6BU, 0x00U,
        0x06U, 0x0AU, 0x39U, 0x01U, 0x37U, 0x00U, 0x41U, 0x01U, 0x41U, 0x01U,
        0x10U, 0x00U, 0x1AU, 0x41U, 0x00U, 0x41U, 0x01U, 0x41U, 0x80U, 0x01U,
        0x41U, 0x20U, 0x10U, 0x02U, 0x1AU, 0x41U, 0x01U, 0x10U, 0x03U, 0x1AU,
        0x41U, 0x00U, 0x41U, 0x00U, 0x41U, 0x80U, 0x04U, 0x41U, 0x20U, 0x41U,
        0x80U, 0x08U, 0x41U, 0x80U, 0x08U, 0x41U, 0x80U, 0x08U, 0x41U, 0x00U,
        0x41U, 0x22U, 0x10U, 0x04U, 0xA7U, 0x10U, 0x05U, 0x10U, 0x01U, 0x0BU,
        0x0BU, 0x28U, 0x01U, 0x00U, 0x41U, 0x00U, 0x0BU, 0x22U, 0x12U, 0x00U,
        0x00U, 0x61U, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0FU, 0x42U, 0x40U,
        0x83U, 0x14U, 0xB5U, 0xF7U, 0x62U, 0x79U, 0x8AU, 0x53U, 0xD5U, 0x43U,
        0xA0U, 0x14U, 0xCAU, 0xF8U, 0xB2U, 0x97U, 0xCFU, 0xF8U, 0xF2U, 0xF9U,
        0x37U, 0xE8U};

    // Accepts, and does nothing else.
    static inline std::vector<std::uint8_t> const acceptWasm = {
        0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U, 0x01U, 0x13U,
        0x03U, 0x60U, 0x02U, 0x7FU, 0x7FU, 0x01U, 0x7FU, 0x60U, 0x03U, 0x7FU,
        0x7FU, 0x7EU, 0x01U, 0x7EU, 0x60U, 0x01U, 0x7FU, 0x01U, 0x7EU, 0x02U,
        0x17U, 0x02U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x02U, 0x5FU, 0x67U, 0x00U,
        0x00U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x06U, 0x61U, 0x63U, 0x63U, 0x65U,
        0x70U, 0x74U, 0x00U, 0x01U, 0x03U, 0x02U, 0x01U, 0x02U, 0x05U, 0x03U,
        0x01U, 0x00U, 0x01U, 0x07U, 0x08U, 0x01U, 0x04U, 0x68U, 0x6FU, 0x6FU,
        0x6BU, 0x00U, 0x02U, 0x0AU, 0x13U, 0x01U, 0x11U, 0x00U, 0x41U, 0x01U,
        0x41U, 0x01U, 0x10U, 0x00U, 0x1AU, 0x41U, 0x00U, 0x41U, 0x00U, 0x42U,
        0x00U, 0x10U, 0x01U, 0x0BU};

    static std::vector<std::uint8_t>
    writer(
        jtx::Account const& target,
        std::uint8_t keyByte,
        std::uint8_t size = 1)
    {
        auto wasm = writerWasm;
        std::vector<std::uint8_t> placeholder(20, 0xAA);
        placeholder.insert(placeholder.end(), 32, 0xCC);
        placeholder.push_back(0xDD);
        auto it = std::search(
            wasm.begin(), wasm.end(), placeholder.begin(), placeholder.end());
        AccountID const id = target.id();
        it = std::copy(id.begin(), id.end(), it);
        it = std::fill_n(it, 32, keyByte);
        *it = size;
        return wasm;
    }

    static uint256
    key(std::uint8_t keyByte)
    {
        uint256 k;
        std::fill(k.begin(), k.end(), keyByte);
        return k;
    }

    static uint256
    hash(std::vector<std::uint8_t> const& wasm)
    {
        return sha512Half_s(makeSlice(wasm));
    }

    // alice remits a token of each issuer to bob. The hooks of the issuers run
    // weakly, in the order of the tokens.
    struct Scene
    {
        jtx::Account const alice{"alice"};
        jtx::Account const bob{"bob"};
        // The state map is written in the order of the account IDs, and the
        // helper has to come before the victim.
        jtx::Account helper{"helper"};
        jtx::Account victim{"victim"};
        jtx::Account const attacker{"attacker"};
        jtx::Account const attacker2{"attacker2"};

        Scene()
        {
            if (helper.id() > victim.id())
                std::swap(helper, victim);
        }

        void
        setup(jtx::Env& env, std::vector<jtx::Account> const& issuers) const
        {
            using namespace jtx;
            env.fund(XRP(10000), alice, bob);
            for (auto const& issuer : issuers)
                env.fund(XRP(10000), issuer);
            env.close();
            for (auto const& issuer : issuers)
            {
                env(remit::remit(issuer, alice), remit::uri(uri), fee(XRP(1)));
                env(fset(issuer, asfTshCollect));
            }
            env.close();
        }

        Json::Value
        tx() const
        {
            return jtx::remit::remit(alice, bob);
        }

        static jtx::remit::token_ids
        tokens(std::vector<jtx::Account> const& issuers)
        {
            std::vector<std::string> ids;
            for (auto const& issuer : issuers)
                ids.push_back(to_string(jtx::uritoken::tokenid(issuer, uri)));
            return jtx::remit::token_ids(ids);
        }

        static inline std::string const uri = "ipfs://weak";
    };

    void
    install(
        jtx::Env& env,
        jtx::Account const& account,
        std::vector<std::uint8_t> const& wasm,
        std::vector<jtx::hookgrant> const& grants = {})
    {
        using namespace jtx;
        auto hook = hso(wasm, hookflags(hsfOVERRIDE | hsfCOLLECT));
        if (!grants.empty())
            hookgrants{grants}(hook);
        env(sethook(account, {{hook}}), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(env.le(keylet::hook(account.id())));
    }

    // Burns what `account` holds above the reserve for its owner count and
    // `slots` more objects.
    void
    leaveSlots(jtx::Env& env, jtx::Account const& account, std::uint32_t slots)
    {
        using namespace jtx;
        auto const target = env.current()->fees().accountReserve(
            env.le(account)->getFieldU32(sfOwnerCount) + slots);
        env(noop(account), fee(env.balance(account).value().xrp() - target));
        env.close();
        BEAST_EXPECT(env.balance(account).value().xrp() == target);
    }

    // Return code of the hook of `account` in the last transaction
    static std::optional<std::uint64_t>
    returnCode(STObject const& meta, jtx::Account const& account)
    {
        for (auto const& execution : meta.getFieldArray(sfHookExecutions))
            if (execution.getAccountID(sfHookAccount) == account.id())
                return execution.getFieldU64(sfHookReturnCode);
        return std::nullopt;
    }

    static std::size_t
    emissions(STObject const& meta)
    {
        return meta.isFieldPresent(sfHookEmissions)
            ? meta.getFieldArray(sfHookEmissions).size()
            : 0;
    }

    static bool
    hasState(
        ReadView const& view,
        jtx::Account const& account,
        std::uint8_t keyByte)
    {
        return view.exists(
            keylet::hookState(account.id(), key(keyByte), uint256{}));
    }

    // The attacker writes an entry for the helper, whose collect fee would then
    // take the reserve that entry needs. The entry would be refused when the
    // state map is written, along with the victim's, which comes after it.
    void
    testCollectFee(FeatureBitset features, bool shortOfReserve)
    {
        testcase(
            std::string("collect fee, helper ") +
            (shortOfReserve ? "short of reserve" : "with ample balance"));
        using namespace jtx;

        Env env{*this, features};
        Scene const s;
        std::vector<Account> const issuers{s.attacker, s.helper, s.victim};
        s.setup(env, issuers);

        auto const write = writer(s.helper, 1);
        install(env, s.attacker, write);
        install(env, s.helper, acceptWasm, {{hash(write)}});
        install(env, s.victim, payerWasm);
        if (shortOfReserve)
            leaveSlots(env, s.helper, 1);

        auto const before = env.balance(s.helper);
        env(s.tx(), s.tokens(issuers), fee(XRP(1)));
        env.close();
        auto const meta = env.meta();
        if (!BEAST_EXPECT(meta))
            return;

        BEAST_EXPECT(returnCode(*meta, s.attacker) == 1u);
        BEAST_EXPECT(returnCode(*meta, s.victim) == 32u);

        // the helper's hook does not run if its fee would take the reserve
        BEAST_EXPECT(
            returnCode(*meta, s.helper).has_value() == !shortOfReserve);
        BEAST_EXPECT((env.balance(s.helper) == before) == shortOfReserve);

        // so everything is written, and the victim's payment goes with its
        // state
        BEAST_EXPECT(hasState(*env.closed(), s.helper, 1));
        BEAST_EXPECT(hasState(*env.closed(), s.victim, 0));
        BEAST_EXPECT(emissions(*meta) == 1);
    }

    // A collect fee that leaves the reserve of the pending entry, but takes the
    // slot after it: a later hook is told so, instead of being promised it.
    void
    testSlotAccounting(FeatureBitset features)
    {
        testcase("slot accounting");
        using namespace jtx;

        Env env{*this, features};
        Scene const s;
        std::vector<Account> const issuers{
            s.attacker, s.helper, s.attacker2, s.victim};
        s.setup(env, issuers);

        auto const write = writer(s.helper, 1);
        auto const write2 = writer(s.helper, 2);
        install(env, s.attacker, write);
        install(env, s.attacker2, write2);
        install(env, s.helper, acceptWasm, {{hash(write)}, {hash(write2)}});
        install(env, s.victim, payerWasm);
        leaveSlots(env, s.helper, 2);

        auto const before = env.balance(s.helper);
        env(s.tx(), s.tokens(issuers), fee(XRP(1)));
        env.close();
        auto const meta = env.meta();
        if (!BEAST_EXPECT(meta))
            return;

        BEAST_EXPECT(returnCode(*meta, s.attacker) == 1u);
        BEAST_EXPECT(returnCode(*meta, s.helper) == 0u);
        BEAST_EXPECT(env.balance(s.helper) < before);
        // a negative code is reported as its magnitude with the top bit set
        BEAST_EXPECT(
            returnCode(*meta, s.attacker2) ==
            (0x8000'0000'0000'0000ULL |
             static_cast<std::uint64_t>(-static_cast<std::int64_t>(
                 hook_api::hook_return_code::RESERVE_INSUFFICIENT))));

        BEAST_EXPECT(hasState(*env.closed(), s.helper, 1));
        BEAST_EXPECT(!hasState(*env.closed(), s.helper, 2));
        BEAST_EXPECT(hasState(*env.closed(), s.victim, 0));
        BEAST_EXPECT(emissions(*meta) == 1);
    }

    // If the ledger refuses an entry for any other reason, none of the map is
    // written and none of the hooks emits.
    void
    testRefusedEntry(FeatureBitset features, bool refuse)
    {
        testcase(std::string("state map ") + (refuse ? "refused" : "accepted"));
        using namespace jtx;

        Env env{*this, features};
        Scene const s;
        // The helper deletes an entry of its own. It is refused if the
        // directory of its namespace is missing, which takes a damaged ledger.
        std::vector<Account> const issuers{s.helper, s.victim};
        s.setup(env, issuers);
        install(env, s.helper, writer(s.helper, 1));
        env(noop(s.helper), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(hasState(*env.closed(), s.helper, 1));
        install(env, s.helper, writer(s.helper, 1, 0));
        // installing it does not execute it
        BEAST_EXPECT(hasState(*env.closed(), s.helper, 1));
        install(env, s.victim, payerWasm);

        auto const jt = env.jt(s.tx(), s.tokens(issuers), fee(XRP(1)));
        auto const next = std::make_shared<Ledger>(
            *env.app().getLedgerMaster().getClosedLedger(),
            env.app().timeKeeper().closeTime());
        OpenView accum(&*next);
        if (refuse)
            accum.rawErase(std::make_shared<SLE>(
                *accum.read(keylet::hookStateDir(s.helper.id(), uint256{}))));

        auto const victimBefore = accum.read(keylet::account(s.victim.id()))
                                      ->getFieldAmount(sfBalance);
        auto const result =
            ripple::apply(env.app(), accum, *jt.stx, tapNONE, env.journal);
        BEAST_EXPECT(result.ter == tesSUCCESS);
        BEAST_EXPECT(result.applied);

        BEAST_EXPECT(hasState(accum, s.helper, 1) == refuse);
        BEAST_EXPECT(hasState(accum, s.victim, 0) == !refuse);
        BEAST_EXPECT(accum.exists(keylet::emittedDir()) == !refuse);

        // the transaction itself stays applied, and the hooks stay paid for
        for (auto const& issuer : issuers)
            BEAST_EXPECT(
                accum
                    .read(keylet::uritoken(
                        issuer, Blob(s.uri.begin(), s.uri.end())))
                    ->getAccountID(sfOwner) == s.bob.id());
        BEAST_EXPECT(
            accum.read(keylet::account(s.victim.id()))
                ->getFieldAmount(sfBalance) < victimBefore);
    }

public:
    void
    run() override
    {
        using namespace test::jtx;
        auto const sa = supported_amendments();
        testCollectFee(sa, false);
        testCollectFee(sa, true);
        testSlotAccounting(sa);
        testRefusedEntry(sa, false);
        testRefusedEntry(sa, true);
    }
};

BEAST_DEFINE_TESTSUITE(WeakHookState, app, ripple);

}  // namespace test
}  // namespace ripple
