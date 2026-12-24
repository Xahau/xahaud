//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 XRPL-Labs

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

#include <test/app/SetHook_wasm.h>
#include <test/jtx.h>
#include <test/jtx/hook.h>
#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/LedgerReplay.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/CanonicalTXSet.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpl/protocol/STParsedJSON.h>
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {

using TestHook = std::vector<uint8_t> const&;

// Like BEAST_EXPECT, but returns from the function if the condition fails
#define EA_REQUIRE(x)        \
    do                       \
    {                        \
        BEAST_EXPECT(!!(x)); \
        if (!(x))            \
            return;          \
    } while (0)

// featureAtomicEmit, through real Hooks and closed ledgers: a transaction a
// Hook emits atomically (the inner) is recorded as a transaction of its own,
// ahead of the transaction the Hook ran for (the outer).
class EmitAtomic_test : public beast::unit_test::suite
{
    struct Scenario
    {
        // the ledger the outer transaction was closed in, and its parent
        std::shared_ptr<Ledger const> parent;
        std::shared_ptr<Ledger const> ledger;
        uint256 outer;
    };

    // alice invokes bob, whose Hook atomically emits a payment of 1 XRP from
    // bob to carol. With `reject` the Hook rolls back after emitting.
    Scenario
    invokeAndClose(
        jtx::Env& env,
        jtx::Account const& alice,
        jtx::Account const& bob,
        jtx::Account const& carol,
        bool reject = false)
    {
        using namespace jtx;

        auto jv = pay(bob, carol, XRP(1));
        jv.removeMember(jss::Account);
        jv.removeMember(jss::Fee);
        jv[jss::Sequence] = 0;
        jv[jss::SigningPubKey] = "";
        STParsedJSONObject parsed("tx", jv);
        if (!BEAST_EXPECT(parsed.object))
            return {};
        Serializer s;
        parsed.object->add(s);

        Json::Value tx = invoke::invoke(alice, bob, strHex(s.slice()));
        if (reject)
            tx[sfInvoiceID.jsonName] = to_string(uint256{1});
        env(tx,
            fee(XRP(1)),
            ter(reject ? TER{tecHOOK_REJECTED} : TER{tesSUCCESS}));

        Scenario result;
        result.outer = env.tx()->getTransactionID();
        result.parent = env.app().getLedgerMaster().getClosedLedger();
        env.close();
        result.ledger = env.app().getLedgerMaster().getClosedLedger();
        return result;
    }

    void
    setup(
        jtx::Env& env,
        jtx::Account const& alice,
        jtx::Account const& bob,
        jtx::Account const& carol)
    {
        using namespace jtx;
        env.fund(XRP(10000), alice, bob, carol);
        env.close();
        env(hook(bob, {{hso(emit_atomic_wasm)}}, 0), fee(XRP(100)));
        env.close();
    }

    // the transactions of `ledger` that a Hook emitted
    static std::vector<uint256>
    emitted(Ledger const& ledger)
    {
        std::vector<uint256> ids;
        for (auto const& [tx, meta] : ledger.txs)
            if (tx->isFieldPresent(sfEmitDetails))
                ids.push_back(tx->getTransactionID());
        return ids;
    }

    // the AffectedNodes entry of `meta` for `key`, if any
    static STObject const*
    node(STObject const& meta, uint256 const& key)
    {
        for (auto const& n : meta.getFieldArray(sfAffectedNodes))
            if (n.getFieldH256(sfLedgerIndex) == key)
                return &n;
        return nullptr;
    }

    // whether that entry reports a change of sfBalance
    static bool
    changesBalance(STObject const& n)
    {
        if (n.getFName() != sfModifiedNode)
            return true;
        return n.isFieldPresent(sfPreviousFields) &&
            n.peekAtField(sfPreviousFields)
                .downcast<STObject>()
                .isFieldPresent(sfBalance);
    }

    static XRPAmount
    balance(ReadView const& view, jtx::Account const& acc)
    {
        return view.read(keylet::account(acc.id()))
            ->getFieldAmount(sfBalance)
            .xrp();
    }

    void
    testRecording(FeatureBitset features)
    {
        testcase("inner is a transaction of its own");
        using namespace jtx;
        Env env{*this, features};
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        setup(env, alice, bob, carol);

        auto const sc = invokeAndClose(env, alice, bob, carol);
        EA_REQUIRE(sc.ledger);
        auto const& ledger = *sc.ledger;

        // both are in the ledger's transaction list, each with metadata
        auto const inners = emitted(ledger);
        EA_REQUIRE(inners.size() == 1);
        auto const inner = inners[0];
        auto const [outerTx, outerMeta] = ledger.txRead(sc.outer);
        auto const [innerTx, innerMeta] = ledger.txRead(inner);
        EA_REQUIRE(outerTx && outerMeta && innerTx && innerMeta);
        BEAST_EXPECT(innerTx->getTxnType() == ttPAYMENT);
        BEAST_EXPECT(
            innerTx->peekAtField(sfEmitDetails)
                .downcast<STObject>()
                .getFieldH256(sfEmitParentTxnID) == sc.outer);
        BEAST_EXPECT(
            outerMeta->getFieldU8(sfTransactionResult) == TERtoInt(tesSUCCESS));
        BEAST_EXPECT(
            innerMeta->getFieldU8(sfTransactionResult) == TERtoInt(tesSUCCESS));

        // the inner comes first, and the two are consecutive
        BEAST_EXPECT(
            innerMeta->getFieldU32(sfTransactionIndex) + 1 ==
            outerMeta->getFieldU32(sfTransactionIndex));

        // the outer's Subledger only refers to the inner
        if (BEAST_EXPECT(outerMeta->isFieldPresent(sfSubledger)))
        {
            auto const& sub = outerMeta->getFieldArray(sfSubledger);
            BEAST_EXPECT(sub.size() == 1);
            if (sub.size() == 1)
            {
                BEAST_EXPECT(sub[0].getFieldH256(sfEmittedTxnID) == inner);
                BEAST_EXPECT(!sub[0].isFieldPresent(sfEmittedTxn));
                BEAST_EXPECT(!sub[0].isFieldPresent(sfTransactionMetaData));
            }
        }
        BEAST_EXPECT(!innerMeta->isFieldPresent(sfSubledger));

        auto const kAlice = keylet::account(alice.id()).key;
        auto const kBob = keylet::account(bob.id()).key;
        auto const kCarol = keylet::account(carol.id()).key;

        // Each change is reported by the transaction that made it, once:
        // carol was only touched by the inner, alice only by the outer, and
        // bob's balance only changed in the inner (the outer touched him).
        BEAST_EXPECT(node(*innerMeta, kCarol));
        BEAST_EXPECT(!node(*outerMeta, kCarol));
        BEAST_EXPECT(node(*outerMeta, kAlice));
        BEAST_EXPECT(!node(*innerMeta, kAlice));
        auto const innerBob = node(*innerMeta, kBob);
        auto const outerBob = node(*outerMeta, kBob);
        EA_REQUIRE(innerBob && outerBob);
        BEAST_EXPECT(changesBalance(*innerBob));
        BEAST_EXPECT(!changesBalance(*outerBob));
        BEAST_EXPECT(
            balance(ledger, carol) == balance(*sc.parent, carol) + XRP(1));
        BEAST_EXPECT(
            balance(ledger, bob) ==
            balance(*sc.parent, bob) - XRP(1) -
                innerTx->getFieldAmount(sfFee).xrp());

        // the entries are threaded in the order the transactions ran
        auto const prevTxn = [](ReadView const& view, uint256 const& key) {
            return view.read(keylet::unchecked(key))
                ->getFieldH256(sfPreviousTxnID);
        };
        BEAST_EXPECT(prevTxn(ledger, kCarol) == inner);
        BEAST_EXPECT(prevTxn(ledger, kBob) == sc.outer);
        BEAST_EXPECT(outerBob->getFieldH256(sfPreviousTxnID) == inner);
        BEAST_EXPECT(
            innerBob->getFieldH256(sfPreviousTxnID) ==
            prevTxn(*sc.parent, kBob));
        BEAST_EXPECT(prevTxn(ledger, kAlice) == sc.outer);

        // RPC: the inner can be looked up, and it is what carol sees
        {
            auto const jr = env.rpc("tx", to_string(inner))[jss::result];
            BEAST_EXPECT(jr[jss::hash] == to_string(inner));
            BEAST_EXPECT(jr[jss::validated].asBool());
            BEAST_EXPECT(jr[jss::TransactionType] == jss::Payment);
            BEAST_EXPECT(jr[jss::meta][jss::delivered_amount] == "1000000");
        }
        {
            Json::Value params;
            params[jss::account] = carol.human();
            params[jss::ledger_index_min] = ledger.seq();
            params[jss::ledger_index_max] = ledger.seq();
            auto const jr =
                env.rpc("json", "account_tx", to_string(params))[jss::result];
            auto const& txs = jr[jss::transactions];
            BEAST_EXPECT(txs.isArray() && txs.size() == 1);
            if (txs.isArray() && txs.size() == 1)
            {
                BEAST_EXPECT(txs[0u][jss::tx][jss::hash] == to_string(inner));
                BEAST_EXPECT(
                    txs[0u][jss::meta][jss::delivered_amount] == "1000000");
            }
        }
        {
            Json::Value params;
            params[jss::account] = alice.human();
            params[jss::ledger_index_min] = ledger.seq();
            params[jss::ledger_index_max] = ledger.seq();
            auto const jr =
                env.rpc("json", "account_tx", to_string(params))[jss::result];
            auto const& txs = jr[jss::transactions];
            BEAST_EXPECT(txs.isArray() && txs.size() == 1);
            if (txs.isArray() && txs.size() == 1)
                BEAST_EXPECT(
                    txs[0u][jss::tx][jss::hash] == to_string(sc.outer));
        }
    }

    void
    testOuterFails(FeatureBitset features)
    {
        testcase("nothing of the inner remains when the outer fails");
        using namespace jtx;
        Env env{*this, features};
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        setup(env, alice, bob, carol);

        auto const sc = invokeAndClose(env, alice, bob, carol, true);
        EA_REQUIRE(sc.ledger);
        auto const& ledger = *sc.ledger;

        auto const [outerTx, outerMeta] = ledger.txRead(sc.outer);
        EA_REQUIRE(outerTx && outerMeta);
        BEAST_EXPECT(
            outerMeta->getFieldU8(sfTransactionResult) ==
            TERtoInt(tecHOOK_REJECTED));
        BEAST_EXPECT(!outerMeta->isFieldPresent(sfSubledger));

        BEAST_EXPECT(emitted(ledger).empty());
        BEAST_EXPECT(balance(ledger, carol) == balance(*sc.parent, carol));
        BEAST_EXPECT(balance(ledger, bob) == balance(*sc.parent, bob));
        auto const kCarol = keylet::account(carol.id());
        BEAST_EXPECT(
            ledger.read(kCarol)->getFieldH256(sfPreviousTxnID) ==
            sc.parent->read(kCarol)->getFieldH256(sfPreviousTxnID));
    }

    void
    testRebuild(FeatureBitset features)
    {
        testcase("rebuilding the ledger from its transactions");
        using namespace jtx;
        Env envA{*this, features};
        Env envB{*this, features};
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        setup(envA, alice, bob, carol);

        auto const sc = invokeAndClose(envA, alice, bob, carol);
        EA_REQUIRE(sc.ledger);
        auto const& ledger = *sc.ledger;
        auto const inners = emitted(ledger);
        EA_REQUIRE(inners.size() == 1);
        auto const inner = inners[0];
        auto const outerTx = ledger.txRead(sc.outer).first;
        auto const innerTx = ledger.txRead(inner).first;
        EA_REQUIRE(outerTx && innerTx);

        // buildLedger on the parent with the app of `env` and `txs`, closed
        // as the original was
        auto const build = [&](Env& env,
                               std::vector<std::shared_ptr<STTx const>> txs,
                               std::set<TxID>& failed) {
            CanonicalTXSet set(sc.parent->info().hash);
            for (auto const& tx : txs)
                set.insert(tx);
            return buildLedger(
                sc.parent,
                ledger.info().closeTime,
                (ledger.info().closeFlags & sLCF_NoConsensusTime) == 0,
                ledger.info().closeTimeResolution,
                env.app(),
                set,
                failed,
                env.journal);
        };

        // Replay hands over the transactions in ledger order: the inner on
        // its own first, then the outer, whose Hook emits it again. On the
        // node that built the ledger and on one that never saw it.
        for (Env* env : {&envA, &envB})
        {
            auto const replayed = buildLedger(
                LedgerReplay(sc.parent, sc.ledger),
                tapNONE,
                env->app(),
                env->journal);
            EA_REQUIRE(replayed);
            BEAST_EXPECT(replayed->info().hash == ledger.info().hash);
            BEAST_EXPECT(replayed->txExists(inner));
        }

        // The inner on its own is not a transaction: it is refused, charges
        // no fee and leaves no trace in the ledger.
        {
            std::set<TxID> failed;
            auto const built = build(envB, {innerTx}, failed);
            EA_REQUIRE(built);
            BEAST_EXPECT(failed.count(inner) == 1);
            BEAST_EXPECT(!built->txExists(inner));
            BEAST_EXPECT(balance(*built, bob) == balance(*sc.parent, bob));
            BEAST_EXPECT(balance(*built, carol) == balance(*sc.parent, carol));
        }

        // Having refused it does not get in the way of the outer emitting
        // it: a transaction set that holds both gives the original ledger.
        {
            std::set<TxID> failed;
            auto const built = build(envB, {innerTx, outerTx}, failed);
            EA_REQUIRE(built);
            BEAST_EXPECT(built->info().hash == ledger.info().hash);
            BEAST_EXPECT(failed.count(inner) == 1);
            BEAST_EXPECT(failed.count(sc.outer) == 0);
        }
        {
            std::set<TxID> failed;
            auto const built = build(envB, {outerTx}, failed);
            EA_REQUIRE(built);
            BEAST_EXPECT(built->info().hash == ledger.info().hash);
            BEAST_EXPECT(failed.empty());
        }
    }

    // TouchCount of `acc` as its own strong Hook reads it while a payment to
    // it is applied, and as the ledger holds it afterwards.
    std::pair<std::uint64_t, std::uint64_t>
    touchSeen(FeatureBitset features)
    {
        using namespace jtx;
        Env env{*this, features};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();
        env(hook(bob, {{hso(touch_count_wasm)}}, 0), fee(XRP(1)));
        env.close();

        env(pay(alice, bob, XRP(1)), fee(XRP(1)));
        env.close();
        auto const meta = env.meta();
        if (!BEAST_EXPECT(meta && meta->isFieldPresent(sfHookExecutions)))
            return {};
        auto const& execs = meta->getFieldArray(sfHookExecutions);
        if (!BEAST_EXPECT(execs.size() == 1))
            return {};
        return {
            execs[0].getFieldU64(sfHookReturnCode),
            env.le(keylet::account(bob.id()))->getFieldU64(sfTouchCount)};
    }

    void
    testTouch(FeatureBitset features)
    {
        testcase("strong stakeholders are touched after the strong phase");

        // Without the amendment an account is touched before its strong
        // Hooks run. With it the touch is made after them, so that it is
        // made on top of whatever they emit atomically. The count the
        // ledger ends up with is the same.
        auto const [seenOff, afterOff] =
            touchSeen(features - featureAtomicEmit);
        auto const [seenOn, afterOn] = touchSeen(features);
        BEAST_EXPECT(afterOff > 0 && afterOn == afterOff);
        BEAST_EXPECT(seenOff == afterOff);
        BEAST_EXPECT(seenOn + 1 == afterOn);
    }

private:
    // On an Invoke carrying a transaction in sfBlob: emit that transaction
    // atomically. If the Invoke has an InvoiceID, roll back afterwards.
    TestHook emit_atomic_wasm = wasm[
        R"[test.hook](
          #include <stdint.h>
          extern int32_t _g(uint32_t id, uint32_t maxiter);
          extern int64_t accept(uint32_t read_ptr, uint32_t read_len, int64_t error_code);
          extern int64_t rollback(uint32_t read_ptr, uint32_t read_len,
                                  int64_t error_code);
          extern int64_t etxn_reserve(uint32_t);
          extern int64_t otxn_field(uint32_t write_ptr, uint32_t write_len,
                                    uint32_t field_id);
          extern int64_t prepare_atomic(uint32_t write_ptr, uint32_t write_len,
                                        uint32_t read_ptr, uint32_t read_len);
          extern int64_t emit_atomic(uint32_t write_ptr, uint32_t write_len,
                                     uint32_t read_ptr, uint32_t read_len);
          #define sfBlob ((7U << 16U) + 26U)
          #define sfInvoiceID ((5U << 16U) + 17U)
          #define SBUF(x) (uint32_t) x, sizeof(x)

          uint8_t blob[1000];
          uint8_t txn[1200];

          int64_t hook(uint32_t reserved) {
            _g(1, 1);

            int64_t blob_len = otxn_field(SBUF(blob), sfBlob);
            if (blob_len < 0)
              return accept(SBUF("No blob."), __LINE__);
            uint32_t prefix_len = (blob[0] < 193) ? 1 : (blob[0] < 241) ? 2 : 3;

            etxn_reserve(1);
            int64_t txn_len = prepare_atomic(SBUF(txn), (uint32_t)blob + prefix_len,
                                             (uint32_t)blob_len - prefix_len);
            if (txn_len < 0)
              return rollback(SBUF("Prepare failed."), txn_len);

            uint8_t hash[32];
            int64_t result = emit_atomic(SBUF(hash), (uint32_t)txn, (uint32_t)txn_len);
            if (result < 0)
              return rollback(SBUF("Emit failed."), result);

            uint8_t invoice[32];
            if (otxn_field(SBUF(invoice), sfInvoiceID) == 32)
              return rollback(SBUF("Rejected after emitting."), __LINE__);

            return accept(SBUF("Emitted."), __LINE__);
          }
        )[test.hook]"];

    // Accept with the TouchCount of the Hook's own account as it reads now
    // (0 if the account has never been touched).
    TestHook touch_count_wasm = wasm[
        R"[test.hook](
          #include <stdint.h>
          extern int32_t _g(uint32_t id, uint32_t maxiter);
          extern int64_t accept(uint32_t read_ptr, uint32_t read_len, int64_t error_code);
          extern int64_t hook_account(uint32_t write_ptr, uint32_t write_len);
          extern int64_t util_keylet(uint32_t write_ptr, uint32_t write_len,
                                     uint32_t keylet_type, uint32_t a, uint32_t b,
                                     uint32_t c, uint32_t d, uint32_t e, uint32_t f);
          extern int64_t slot_set(uint32_t read_ptr, uint32_t read_len, uint32_t slot);
          extern int64_t slot_subfield(uint32_t parent_slot, uint32_t field_id,
                                       uint32_t new_slot);
          extern int64_t slot(uint32_t write_ptr, uint32_t write_len, uint32_t slot);
          #define KEYLET_ACCOUNT 3
          #define sfTouchCount ((3U << 16U) + 97U)
          #define SBUF(x) (uint32_t) x, sizeof(x)

          int64_t hook(uint32_t reserved) {
            _g(1, 1);

            uint8_t acc[20];
            uint8_t keylet[34];
            uint8_t b[8];
            hook_account(SBUF(acc));
            if (util_keylet(SBUF(keylet), KEYLET_ACCOUNT, SBUF(acc), 0, 0, 0, 0) != 34)
              return accept(SBUF("No keylet."), -1);
            if (slot_set(SBUF(keylet), 1) != 1)
              return accept(SBUF("No account."), -2);
            if (slot_subfield(1, sfTouchCount, 2) != 2)
              return accept(SBUF("Never touched."), 0);
            if (slot(SBUF(b), 2) != 8)
              return accept(SBUF("No count."), -3);

            return accept(SBUF("Touched."),
                          ((int64_t)b[0] << 56) | ((int64_t)b[1] << 48) |
                          ((int64_t)b[2] << 40) | ((int64_t)b[3] << 32) |
                          ((int64_t)b[4] << 24) | ((int64_t)b[5] << 16) |
                          ((int64_t)b[6] << 8) | (int64_t)b[7]);
          }
        )[test.hook]"];

public:
    void
    run() override
    {
        using namespace test::jtx;
        auto const features = supported_amendments();
        EA_REQUIRE(!emit_atomic_wasm.empty() && !touch_count_wasm.empty());
        testRecording(features);
        testOuterFails(features);
        testRebuild(features);
        testTouch(features);
    }
};

BEAST_DEFINE_TESTSUITE(EmitAtomic, app, ripple);
}  // namespace test
}  // namespace ripple
