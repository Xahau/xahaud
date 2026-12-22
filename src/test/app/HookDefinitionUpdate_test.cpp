//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2023 XRPL-Labs

    Permission to use, copy, modify, and/or distribute this software for any
    purpose  with  or without fee is hereby granted, provided that the above
    copyright notice and this permission notice appear in all copies.

    THE  SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
    WITH  REGARD  TO  THIS  S
    OFTWARE  INCLUDING  ALL  IMPLIED  WARRANTIES  OF
    MERCHANTABILITY  AND  FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
    ANY  SPECIAL ,  DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
    WHATSOEVER  RESULTING  FROM  LOSS  OF USE, DATA OR PROFITS, WHETHER IN AN
    ACTION  OF  CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
    OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
*/
//==============================================================================

#include <test/jtx.h>
#include <test/jtx/genesis.h>
#include <test/jtx/hook.h>
#include <xrpld/app/hook/applyHook.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/tx/applySteps.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/hook/Guard.h>
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {

class HookDefinitionUpdate_test : public beast::unit_test::suite
{
    // Minimal hook with both entry points, compiled from:
    //   (module
    //     (type (func (param i32 i32) (result i32)))
    //     (type (func (param i32 i32 i64) (result i64)))
    //     (type (func (param i32) (result i64)))
    //     (import "env" "_g" (func $_g (type 0)))
    //     (import "env" "accept" (func $accept (type 1)))
    //     (memory 1)
    //     (export "memory" (memory 0))
    //     (func $hook (type 2) (param i32) (result i64)
    //       i32.const 0 i32.const 0 i64.const 0 call $accept)
    //     (func $cbak (type 2) (param i32) (result i64)
    //       i32.const 0 i32.const 0 i64.const 0 call $accept)
    //     (export "hook" (func $hook))
    //     (export "cbak" (func $cbak)))
    // Under featureHookFeeV2 both cost 4 instructions + 1 api call = 104 (plus
    // one for the final end, 105).
    static inline std::vector<uint8_t> const hookWithCbak = {
        0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U, 0x01U, 0x13U,
        0x03U, 0x60U, 0x02U, 0x7FU, 0x7FU, 0x01U, 0x7FU, 0x60U, 0x03U, 0x7FU,
        0x7FU, 0x7EU, 0x01U, 0x7EU, 0x60U, 0x01U, 0x7FU, 0x01U, 0x7EU, 0x02U,
        0x17U, 0x02U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x02U, 0x5FU, 0x67U, 0x00U,
        0x00U, 0x03U, 0x65U, 0x6EU, 0x76U, 0x06U, 0x61U, 0x63U, 0x63U, 0x65U,
        0x70U, 0x74U, 0x00U, 0x01U, 0x03U, 0x03U, 0x02U, 0x02U, 0x02U, 0x05U,
        0x03U, 0x01U, 0x00U, 0x01U, 0x07U, 0x18U, 0x03U, 0x06U, 0x6DU, 0x65U,
        0x6DU, 0x6FU, 0x72U, 0x79U, 0x02U, 0x00U, 0x04U, 0x68U, 0x6FU, 0x6FU,
        0x6BU, 0x00U, 0x02U, 0x04U, 0x63U, 0x62U, 0x61U, 0x6BU, 0x00U, 0x03U,
        0x0AU, 0x17U, 0x02U, 0x0AU, 0x00U, 0x41U, 0x00U, 0x41U, 0x00U, 0x42U,
        0x00U, 0x10U, 0x01U, 0x0BU, 0x0AU, 0x00U, 0x41U, 0x00U, 0x41U, 0x00U,
        0x42U, 0x00U, 0x10U, 0x01U, 0x0BU};

    static Json::Value
    hookDefUpdateTx(
        jtx::Account const& account,
        std::string const& hookHash,
        uint32_t flags = tfValidateGuards)
    {
        using namespace jtx;
        Json::Value jv;
        jv[jss::TransactionType] = jss::HookDefinitionUpdate;
        jv[jss::Account] = account.human();
        jv[jss::HookHash] = hookHash;
        jv[jss::Flags] = flags;
        return jv;
    }

    // The result of a HookDefinitionUpdate whose stored wasm no longer passes
    // the guard checker, or makes it throw.
    static constexpr TECcodes revalidationFailed = tecFAILED_PROCESSING;

    // An accept hook like hookWithCbak, with `nops` extra nop instructions in
    // each of its functions, so that the cost of a hook can be told apart from
    // the cost of the next one. Costs 105 + nops under featureHookFeeV2 per
    // function. Without a cbak there is no callback cost.
    static std::vector<uint8_t>
    acceptHook(std::size_t nops, bool withCbak)
    {
        // header, type and import sections are the same as in hookWithCbak
        std::vector<uint8_t> out(
            hookWithCbak.begin(), hookWithCbak.begin() + 54);

        std::vector<uint8_t> body = {0x00U};  // no locals
        body.insert(body.end(), nops, 0x01U);
        body.insert(
            body.end(),
            {0x41U, 0x00U, 0x41U, 0x00U, 0x42U, 0x00U, 0x10U, 0x01U, 0x0BU});
        auto const bodySize = static_cast<uint8_t>(body.size());
        auto const funcs = static_cast<uint8_t>(withCbak ? 2 : 1);

        // function section: all of type 2
        out.insert(out.end(), {0x03U, static_cast<uint8_t>(funcs + 1), funcs});
        out.insert(out.end(), funcs, 0x02U);
        // memory section
        out.insert(out.end(), {0x05U, 0x03U, 0x01U, 0x00U, 0x01U});
        // export section
        std::vector<uint8_t> exports = {
            0x06U,
            'm',
            'e',
            'm',
            'o',
            'r',
            'y',
            0x02U,
            0x00U,
            0x04U,
            'h',
            'o',
            'o',
            'k',
            0x00U,
            0x02U};
        if (withCbak)
            exports.insert(
                exports.end(), {0x04U, 'c', 'b', 'a', 'k', 0x00U, 0x03U});
        out.insert(
            out.end(),
            {0x07U,
             static_cast<uint8_t>(exports.size() + 1),
             static_cast<uint8_t>(withCbak ? 3 : 2)});
        out.insert(out.end(), exports.begin(), exports.end());
        // code section
        out.insert(
            out.end(),
            {0x0AU, static_cast<uint8_t>(1 + funcs * (1 + bodySize)), funcs});
        for (int i = 0; i < funcs; ++i)
        {
            out.push_back(bodySize);
            out.insert(out.end(), body.begin(), body.end());
        }
        return out;
    }

    static uint256
    wasmHash(std::vector<uint8_t> const& wasm)
    {
        return ripple::sha512Half_s(ripple::Slice(wasm.data(), wasm.size()));
    }

    // What a transaction has to pay for the hooks with these definitions:
    // the drops of the V1 ones plus the converted sum of the costs of the V2
    // ones (the conversion rounds up once, not for every hook).
    XRPAmount
    hooksFee(jtx::Env& env, std::vector<uint256> const& hashes)
    {
        XRPAmount drops{0};
        uint64_t cost = 0;
        for (auto const& hash : hashes)
        {
            auto const def = env.le(keylet::hookDefinition(hash));
            if (!BEAST_EXPECT(def))
                continue;
            if (def->isFieldPresent(sfFee))
                drops += def->getFieldAmount(sfFee).xrp();
            else
                cost += def->getFieldU64(sfHookCost);
        }
        return drops + hook::hookCostToFee(cost);
    }

    // The fee required for `jv` is exactly `expected`: one drop less is
    // refused, `expected` is accepted. Returns the metadata of the accepted
    // transaction.
    std::shared_ptr<STObject const>
    expectExactFee(jtx::Env& env, Json::Value const& jv, XRPAmount expected)
    {
        using namespace jtx;
        BEAST_EXPECT(
            calculateBaseFee(*env.current(), *env.jt(jv).stx) == expected);
        env(jv,
            fee(static_cast<std::uint64_t>(expected.drops() - 1)),
            ter(telINSUF_FEE_P));
        env(jv, fee(static_cast<std::uint64_t>(expected.drops())));
        return env.meta();
    }

    void
    testMixedFeeVersions(FeatureBitset features)
    {
        testcase("hook definition update mixed v1 and v2 fees");

        using namespace test::jtx;
        auto const alice = Account("alice");
        auto const bob = Account("bob");
        auto const carol = Account("carol");
        auto const dan = Account("dan");

        Env env{*this, features - featureHookFeeV2};
        env.fund(XRP(10000), alice, bob, carol, dan);
        env.close();

        // V1 definition, created while the amendment is disabled
        auto const v1 = hookWithCbak;
        auto const v1Hash = wasmHash(v1);
        env(hook(alice, {{hso(v1)}}, 0), fee(XRP(1)));
        env(hook(carol, {{hso(v1)}}, 0), fee(XRP(1)));
        env.close();

        env.enableFeature(featureHookFeeV2);
        env.close();

        // V2 definitions, created natively. Their costs add up to 223, which
        // is 23 drops, while converting them one by one would give 24.
        auto const v2a = acceptHook(6, false);
        auto const v2b = acceptHook(7, false);
        auto const v2aHash = wasmHash(v2a);
        auto const v2bHash = wasmHash(v2b);
        env(hook(alice, {{{}, {hso(v2a)}, {hso(v2b)}}}, 0), fee(XRP(1)));
        env(hook(bob, {{{hso(v2a)}, {hso(v2b)}}}, 0), fee(XRP(1)));
        env(hook(dan, {{{hso(v2a)}, {hso(v2b)}}}, 0), fee(XRP(1)));
        env.close();

        {
            auto const d1 = env.le(keylet::hookDefinition(v1Hash));
            auto const da = env.le(keylet::hookDefinition(v2aHash));
            auto const db = env.le(keylet::hookDefinition(v2bHash));
            if (!BEAST_EXPECT(d1 && da && db))
                return;
            BEAST_EXPECT(d1->isFieldPresent(sfFee));
            BEAST_EXPECT(!d1->isFieldPresent(sfHookCost));
            BEAST_EXPECT(!da->isFieldPresent(sfFee));
            BEAST_EXPECT(!db->isFieldPresent(sfFee));
            BEAST_EXPECT(da->getFieldU64(sfHookCost) == 111);
            BEAST_EXPECT(db->getFieldU64(sfHookCost) == 112);
            BEAST_EXPECT(
                hook::hookCostToFee(223) == XRPAmount{23} &&
                hook::hookCostToFee(111) + hook::hookCostToFee(112) ==
                    XRPAmount{24});
        }

        auto const base = env.current()->fees().base;
        auto const all = base + hooksFee(env, {v1Hash, v2aHash, v2bHash});

        // (a) V1 and V2 in the hook chain of the sender
        {
            auto const meta = expectExactFee(env, invoke::invoke(alice), all);
            if (BEAST_EXPECT(meta && meta->isFieldPresent(sfHookExecutions)))
                BEAST_EXPECT(meta->getFieldArray(sfHookExecutions).size() == 3);
        }

        // (b) V1 on the sender, V2 on the strong stakeholder (destination)
        {
            auto const meta = expectExactFee(env, pay(carol, bob, XRP(1)), all);
            if (BEAST_EXPECT(meta && meta->isFieldPresent(sfHookExecutions)))
                BEAST_EXPECT(meta->getFieldArray(sfHookExecutions).size() == 3);
        }

        // (c) V2 on the sender, V1 on the strong stakeholder
        {
            auto const meta = expectExactFee(env, pay(dan, carol, XRP(1)), all);
            if (BEAST_EXPECT(meta && meta->isFieldPresent(sfHookExecutions)))
                BEAST_EXPECT(meta->getFieldArray(sfHookExecutions).size() == 3);
        }
    }

    void
    testUpdateFee(FeatureBitset features)
    {
        testcase("hook definition update fee");

        using namespace test::jtx;
        auto const alice = Account("alice");
        auto const bob = Account("bob");

        Env env{*this, features - featureHookFeeV2};
        env.fund(XRP(10000), alice, bob);
        env.close();

        // two V1 definitions of different sizes
        auto const first = hookWithCbak;
        auto const second = acceptHook(0, false);
        BEAST_EXPECT(first.size() != second.size());
        env(hook(alice, {{{hso(first)}, {hso(second)}}}, 0), fee(XRP(1)));
        env.close();

        env.enableFeature(featureHookFeeV2);
        env.close();

        auto const base = env.current()->fees().base;

        // the sender has no hook: base plus 500 drops for each byte of the
        // stored wasm
        {
            auto const required =
                base + XRPAmount{static_cast<std::int64_t>(500 * first.size())};
            auto const meta = expectExactFee(
                env,
                hookDefUpdateTx(bob, to_string(wasmHash(first))),
                required);
            BEAST_EXPECT(meta);
        }

        // the sender has a hook that fires on this transaction type: its
        // fee is due on top
        auto const own = acceptHook(3, false);
        env(hook(bob, {{hso(own)}}, 0), fee(XRP(1)));
        env.close();
        {
            auto const ownDef = env.le(keylet::hookDefinition(wasmHash(own)));
            if (!BEAST_EXPECT(ownDef))
                return;
            auto const ownFee =
                hook::hookCostToFee(ownDef->getFieldU64(sfHookCost));
            BEAST_EXPECT(ownFee > beast::zero);
            auto const required = base +
                XRPAmount{static_cast<std::int64_t>(500 * second.size())} +
                ownFee;
            auto const meta = expectExactFee(
                env,
                hookDefUpdateTx(bob, to_string(wasmHash(second))),
                required);
            if (BEAST_EXPECT(meta && meta->isFieldPresent(sfHookExecutions)))
                BEAST_EXPECT(meta->getFieldArray(sfHookExecutions).size() == 1);
        }
    }

    void
    testNativeV2NoOp(FeatureBitset features)
    {
        testcase("hook definition update of a native v2 definition");

        using namespace test::jtx;
        auto const alice = Account("alice");
        auto const bob = Account("bob");

        Env env{*this, features};
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const withCbak = hookWithCbak;
        auto const withoutCbak = acceptHook(0, false);
        env(hook(alice, {{{hso(withCbak)}, {hso(withoutCbak)}}}, 0),
            fee(XRP(1)));
        env.close();

        for (auto const& wasm : {withCbak, withoutCbak})
        {
            auto const hash = wasmHash(wasm);
            auto const hasCbak = wasm == withCbak;
            auto const before = env.le(keylet::hookDefinition(hash));
            if (!BEAST_EXPECT(before))
                return;
            BEAST_EXPECT(before->getFieldU64(sfHookCost) == 105);
            BEAST_EXPECT(!before->isFieldPresent(sfFee));
            BEAST_EXPECT(!before->isFieldPresent(sfHookCallbackFee));
            BEAST_EXPECT(before->isFieldPresent(sfHookCallbackCost) == hasCbak);

            env(hookDefUpdateTx(bob, to_string(hash)),
                fee(XRP(1)),
                ter(tesSUCCESS));
            auto const meta = env.meta();
            if (!BEAST_EXPECT(meta))
                return;
            for (auto const& node : meta->getFieldArray(sfAffectedNodes))
                BEAST_EXPECT(
                    node.getFieldU16(sfLedgerEntryType) != ltHOOK_DEFINITION);

            auto const after = env.le(keylet::hookDefinition(hash));
            if (!BEAST_EXPECT(after))
                return;
            BEAST_EXPECT(
                after->getFieldU64(sfHookCost) ==
                before->getFieldU64(sfHookCost));
            BEAST_EXPECT(after->isFieldPresent(sfHookCallbackCost) == hasCbak);
            if (hasCbak)
                BEAST_EXPECT(
                    after->getFieldU64(sfHookCallbackCost) ==
                    before->getFieldU64(sfHookCallbackCost));
            BEAST_EXPECT(!after->isFieldPresent(sfFee));
            BEAST_EXPECT(!after->isFieldPresent(sfHookCallbackFee));
            BEAST_EXPECT(
                after->getFieldU32(sfPreviousTxnLgrSeq) ==
                before->getFieldU32(sfPreviousTxnLgrSeq));
            BEAST_EXPECT(
                after->getFieldH256(sfPreviousTxnID) ==
                before->getFieldH256(sfPreviousTxnID));
        }
    }

    void
    testRevalidationFailure(FeatureBitset features)
    {
        testcase("hook definition update revalidation failure");

        using namespace test::jtx;
        auto const alice = Account("alice");
        auto const bob = Account("bob");

        // The guard checker got stricter: with fix20250131 memory.copy is
        // not allowed any more, but a hook that has it was accepted before.
        {
            std::string const hookCopyHex =
                "0061736d0100000001130360027f7f017f60037f7f7e017e60017f017e02"
                "170203656e76025f67000003656e76066163636570740001030201020503"
                "0100020621057f01418088040b7f004180080b7f004180080b7f00418088"
                "040b7f004180080b07080104686f6f6b00020aa5800001a1800001017e23"
                "00230141e400fc0a00004101410110001a41004100420010011a20010b";
            auto const wasm = strUnHex(hookCopyHex);
            if (!BEAST_EXPECT(wasm))
                return;
            auto const hash = wasmHash(*wasm);

            Env env{*this, features - featureHookFeeV2 - fix20250131};
            env.fund(XRP(10000), alice, bob);
            env.close();

            env(hook(alice, {{hso(hookCopyHex)}}, 0), fee(XRP(1)));
            env.close();

            auto const before = env.le(keylet::hookDefinition(hash));
            if (!BEAST_EXPECT(before))
                return;
            BEAST_EXPECT(before->isFieldPresent(sfFee));
            BEAST_EXPECT(!before->isFieldPresent(sfHookCost));

            env.enableFeature(featureHookFeeV2);
            env.enableFeature(fix20250131);
            env.close();

            auto const balance = env.balance(bob);
            env(hookDefUpdateTx(bob, to_string(hash)),
                fee(XRP(1)),
                ter(revalidationFailed));
            // the fee is claimed
            BEAST_EXPECT(env.balance(bob) == balance - XRP(1));
            env.close();

            // the definition is as it was
            auto const after = env.le(keylet::hookDefinition(hash));
            if (!BEAST_EXPECT(after))
                return;
            BEAST_EXPECT(after->isFieldPresent(sfFee));
            BEAST_EXPECT(
                after->getFieldAmount(sfFee) == before->getFieldAmount(sfFee));
            BEAST_EXPECT(!after->isFieldPresent(sfHookCost));
            BEAST_EXPECT(!after->isFieldPresent(sfHookCallbackCost));
            BEAST_EXPECT(after->getFieldVL(sfCreateCode) == *wasm);
            BEAST_EXPECT(
                after->getFieldU64(sfReferenceCount) ==
                before->getFieldU64(sfReferenceCount));
        }

        // wasm the guard checker cannot parse makes it throw: the length of
        // the first section never ends
        {
            std::vector<uint8_t> wasm = {
                0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U, 0x01U};
            wasm.insert(wasm.end(), 60, 0x80U);
            auto const hash = wasmHash(wasm);

            Env env{*this, features};
            env.fund(XRP(10000), bob);
            env.close();

            // really the path that throws, not the one that returns empty
            {
                bool threw = false;
                std::stringstream log;
                try
                {
                    validateGuards(
                        wasm,
                        log,
                        "",
                        true,
                        hook_api::getImportWhitelist(env.current()->rules()),
                        hook_api::getGuardRulesVersion(env.current()->rules()));
                }
                catch (std::exception const&)
                {
                    threw = true;
                }
                BEAST_EXPECT(threw);
            }

            // a definition that could never have been created by SetHook
            auto const sle =
                std::make_shared<SLE>(keylet::hookDefinition(hash));
            sle->setFieldH256(sfHookHash, hash);
            sle->setFieldVL(sfCreateCode, wasm);
            sle->setFieldU64(sfReferenceCount, 1);
            sle->setFieldAmount(sfFee, STAmount{XRPAmount{10}});
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                view.rawInsert(sle);
                return true;
            });
            if (!BEAST_EXPECT(env.le(keylet::hookDefinition(hash))))
                return;

            auto const balance = env.balance(bob);
            env(hookDefUpdateTx(bob, to_string(hash)),
                fee(XRP(1)),
                ter(revalidationFailed));
            BEAST_EXPECT(env.balance(bob) == balance - XRP(1));

            // unchanged in the open ledger. Not closing: the transaction
            // would be applied again on top of a ledger without the entry.
            auto const after = env.le(keylet::hookDefinition(hash));
            if (!BEAST_EXPECT(after))
                return;
            BEAST_EXPECT(after->isFieldPresent(sfFee));
            BEAST_EXPECT(!after->isFieldPresent(sfHookCost));
            BEAST_EXPECT(after->getFieldVL(sfCreateCode) == wasm);
        }
    }

    void
    testInvalidPreflight(FeatureBitset features)
    {
        testcase("hook definition update invalid preflight");

        using namespace test::jtx;

        auto const alice = Account("alice");

        // temDISABLED
        {
            Env env{*this, features - featureHookFeeV2};
            env.fund(XRP(1000), alice);
            env.close();

            env(hookDefUpdateTx(alice, ""), ter(temDISABLED));
        }

        // temINVALID_FLAG
        {
            Env env{*this, features};
            env.fund(XRP(1000), alice);
            env.close();

            env(hookDefUpdateTx(alice, "", 0x00000002), ter(temINVALID_FLAG));
        }

        // temINVALID_FLAG: without tfValidateGuards the transaction would do
        // nothing but burn its fee
        {
            Env env{*this, features};
            env.fund(XRP(1000), alice);
            env.close();

            env(hookDefUpdateTx(alice, "", 0), ter(temINVALID_FLAG));
        }
    }

    void
    testInvalidPreclaim(FeatureBitset features)
    {
        testcase("hook definition update invalid preclaim");

        using namespace test::jtx;
        auto const alice = Account("alice");

        // tecNO_ENTRY
        {
            Env env{*this, features};
            env.fund(XRP(1000), alice);
            env.close();

            env(hookDefUpdateTx(alice, ""), ter(tecNO_ENTRY));
        }
    }

    void
    testCallbackCostMigration(FeatureBitset features)
    {
        testcase("hook definition update callback cost migration");

        using namespace test::jtx;
        auto const alice = Account("alice");
        auto const bob = Account("bob");

        Env env{*this, features - featureHookFeeV2};
        env.fund(XRP(1000), alice, bob);
        env.close();

        uint256 const hash = ripple::sha512Half_s(
            ripple::Slice(hookWithCbak.data(), hookWithCbak.size()));
        auto const defKeylet = keylet::hookDefinition(hash);

        env(hook(alice, {{hso(hookWithCbak)}}, 0), fee(XRP(1)));
        env.close();

        // base fee plus the execution fee of alice's hook chain
        auto const invokeFee = [&]() {
            auto const jv = invoke::invoke(alice);
            return calculateBaseFee(*env.current(), *env.jt(jv).stx);
        };
        auto const base = env.current()->fees().base;

        // before: V1 fields, fee charged from sfFee
        {
            auto const def = env.le(defKeylet);
            if (!BEAST_EXPECT(def))
                return;
            BEAST_EXPECT(def->isFieldPresent(sfFee));
            BEAST_EXPECT(def->isFieldPresent(sfHookCallbackFee));
            BEAST_EXPECT(!def->isFieldPresent(sfHookCost));
            BEAST_EXPECT(!def->isFieldPresent(sfHookCallbackCost));
            BEAST_EXPECT(
                invokeFee() == base + def->getFieldAmount(sfFee).xrp());
        }

        env.enableFeature(featureHookFeeV2);
        env.close();

        // anyone, not only the hook owner, can migrate the definition
        env(hookDefUpdateTx(bob, to_string(hash)), fee(XRP(1)));
        env.close();

        {
            auto const def = env.le(defKeylet);
            if (!BEAST_EXPECT(def))
                return;
            BEAST_EXPECT(!def->isFieldPresent(sfFee));
            BEAST_EXPECT(!def->isFieldPresent(sfHookCallbackFee));
            BEAST_EXPECT(def->isFieldPresent(sfHookCost));
            BEAST_EXPECT(def->isFieldPresent(sfHookCallbackCost));
            BEAST_EXPECTS(
                def->getFieldU64(sfHookCost) ==
                    (env.current()->rules().enabled(featureHookFeeV3) ? 85
                                                                      : 105),
                std::to_string(def->getFieldU64(sfHookCost)));
            BEAST_EXPECTS(
                def->getFieldU64(sfHookCallbackCost) ==
                    (env.current()->rules().enabled(featureHookFeeV3) ? 85
                                                                      : 105),
                std::to_string(def->getFieldU64(sfHookCallbackCost)));
            BEAST_EXPECT(
                invokeFee() ==
                base +
                    hook::hookCostToFee(
                        *env.current(), def->getFieldU64(sfHookCost)));
        }

        // second update is a no-op for the hook definition
        env(hookDefUpdateTx(bob, to_string(hash)), fee(XRP(1)));
        env.close();
        {
            auto const meta = env.meta();
            if (!BEAST_EXPECT(meta))
                return;
            for (auto const& node : meta->getFieldArray(sfAffectedNodes))
                BEAST_EXPECT(
                    node.getFieldU16(sfLedgerEntryType) != ltHOOK_DEFINITION);
        }
    }

public:
    void
    run() override
    {
        using namespace test::jtx;
        FeatureBitset const all{supported_amendments()};
        testInvalidPreflight(all);
        testInvalidPreclaim(all);
        testCallbackCostMigration(all);
        testMixedFeeVersions(all);
        testUpdateFee(all);
        testNativeV2NoOp(all);
        testRevalidationFailure(all);
    }
};

BEAST_DEFINE_TESTSUITE(HookDefinitionUpdate, app, ripple);

}  // namespace test
}  // namespace ripple
