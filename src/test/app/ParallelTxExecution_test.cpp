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

#include <test/app/SetHook_wasm.h>
#include <test/app/StateHook.h>
#include <test/jtx.h>
#include <test/jtx/check.h>
#include <test/jtx/delivermin.h>
#include <test/jtx/envconfig.h>
#include <test/jtx/hook.h>
#include <test/jtx/paths.h>
#include <test/jtx/paychan.h>
#include <test/jtx/sendmax.h>
#include <test/jtx/token.h>
#include <test/jtx/uritoken.h>
#include <xrpld/app/ledger/BuildLedger.h>
#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/ledger/ParallelTxExecutor.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/CanonicalTXSet.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/applySteps.h>
#include <xrpld/core/Config.h>
#include <xrpld/ledger/OpenView.h>
#include <xrpld/ledger/TrackingReadView.h>
#include <xrpld/nodestore/Database.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/STParsedJSON.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/jss.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ripple {
namespace test {

namespace {

std::vector<std::uint8_t>
serializeObject(STObject const& obj)
{
    Serializer s;
    obj.add(s);
    auto const slice = s.slice();
    return {slice.data(), slice.data() + slice.size()};
}

std::vector<std::uint8_t>
serializeTx(STTx const& tx)
{
    Serializer s;
    tx.add(s);
    auto const slice = s.slice();
    return {slice.data(), slice.data() + slice.size()};
}

struct BuildOutcome
{
    std::shared_ptr<Ledger> ledger;
    std::set<TxID> failed;
    std::set<TxID> retried;
    ParallelExecStats stats;
    double elapsedMs = 0.0;
};

BuildOutcome
runBuild(
    jtx::Env& env,
    std::shared_ptr<Ledger const> const& parent,
    std::vector<std::shared_ptr<STTx const>> const& txs,
    std::size_t numThreads,
    bool forceParallel = true,
    bool shadowVerify = false)
{
    CanonicalTXSet set(parent->info().hash);
    for (auto const& tx : txs)
        set.insert(tx);

    ParallelExecConfig cfg;
    cfg.numThreads = numThreads;
    cfg.forceParallel = forceParallel;
    cfg.shadowVerify = shadowVerify;

    BuildOutcome out;
    auto const t0 = std::chrono::steady_clock::now();
    out.ledger = buildLedger(
        parent,
        parent->info().closeTime + parent->info().closeTimeResolution,
        true,
        parent->info().closeTimeResolution,
        env.app(),
        set,
        out.failed,
        beast::Journal{beast::Journal::getNullSink()},
        cfg,
        &out.stats);
    auto const t1 = std::chrono::steady_clock::now();
    out.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    for (auto const& item : set)
        out.retried.insert(item.first.getTXID());

    return out;
}

// Measure pure applyTransactionsParallel() time on an OpenView (excludes
// SHAMap flushDirty/unshare overhead so benchmark reflects transaction
// execution throughput directly, while still producing a verifiable Ledger).
BuildOutcome
runApplyOnly(
    jtx::Env& env,
    std::shared_ptr<Ledger const> const& parent,
    std::vector<std::shared_ptr<STTx const>> const& txs,
    std::size_t numThreads)
{
    CanonicalTXSet set(parent->info().hash);
    for (auto const& tx : txs)
        set.insert(tx);

    auto const closeTime =
        parent->info().closeTime + parent->info().closeTimeResolution;
    auto built = std::make_shared<Ledger>(*parent, closeTime);
    OpenView accum(&*built);

    BuildOutcome out;
    auto const t0 = std::chrono::steady_clock::now();
    applyTransactionsParallel(
        env.app(),
        built,
        set,
        out.failed,
        accum,
        beast::Journal{beast::Journal::getNullSink()},
        numThreads,
        &out.stats);
    auto const t1 = std::chrono::steady_clock::now();
    out.elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    accum.apply(*built);
    built->updateSkipList();
    built->setAccepted(closeTime, parent->info().closeTimeResolution, true);
    out.ledger = std::move(built);

    for (auto const& item : set)
        out.retried.insert(item.first.getTXID());

    return out;
}

}  // namespace

class ParallelTxExecution_test : public beast::unit_test::suite
{
    using TestHook = std::vector<uint8_t> const&;
    // This hook is used in HookEmitTxn_test.cpp
    TestHook emit_tx_wasm = wasm[
        R"[test.hook](
          #include <stdint.h>
          extern int32_t _g(uint32_t id, uint32_t maxiter);
          extern int64_t accept(uint32_t read_ptr, uint32_t read_len, int64_t error_code);
          extern int64_t rollback(uint32_t read_ptr, uint32_t read_len,
                                  int64_t error_code);
          extern int64_t emit(uint32_t write_ptr, uint32_t write_len, uint32_t read_ptr,
                              uint32_t read_len);
          extern int64_t hook_account(uint32_t write_ptr, uint32_t write_len);
          extern int64_t etxn_reserve(uint32_t);
          extern int64_t etxn_fee_base(uint32_t read_ptr, uint32_t read_len);
          extern int64_t etxn_details(uint32_t write_ptr, uint32_t write_len);
          extern int64_t ledger_seq(void);
          extern int64_t otxn_field(uint32_t write_ptr, uint32_t write_len,
                                    uint32_t field_id);
          extern int64_t trace(uint32_t write_ptr, uint32_t write_len, uint32_t read_ptr,
                               uint32_t read_len, int32_t as_hex);
          #define sfBlob ((7U << 16U) + 26U)
          
          #define SBUF(x) (uint32_t) x, sizeof(x)
          
          uint8_t blob[1000];
          
          #define FLIP_ENDIAN_32(value)                                                  \
            (uint32_t)(((value & 0xFFU) << 24) | ((value & 0xFF00U) << 8) |              \
                       ((value & 0xFF0000U) >> 8) | ((value & 0xFF000000U) >> 24))
          
          #define SET_UINT32(ptr, value) *((uint32_t *)(ptr)) = FLIP_ENDIAN_32(value);
          
          #define SET_NATIVE_AMOUNT(ptr, amount)                                         \
            do {                                                                         \
              uint8_t *b = (ptr);                                                        \
              *b++ = 0b01000000 + ((amount >> 56) & 0b00111111);                         \
              *b++ = (amount >> 48) & 0xFFU;                                             \
              *b++ = (amount >> 40) & 0xFFU;                                             \
              *b++ = (amount >> 32) & 0xFFU;                                             \
              *b++ = (amount >> 24) & 0xFFU;                                             \
              *b++ = (amount >> 16) & 0xFFU;                                             \
              *b++ = (amount >> 8) & 0xFFU;                                              \
              *b++ = (amount >> 0) & 0xFFU;                                              \
            } while (0)
          
          #define PREPARE_TXN(ptr, len)                                                  \
            do {                                                                         \
              uint8_t *nextPtr = (uint8_t *)(ptr);                                       \
              nextPtr += len;                                                            \
              etxn_reserve(1);                                                           \
              uint32_t fls = (uint32_t)ledger_seq() + 1;                                 \
              /** firstledgersequence = ledger_seq + 1 */                                \
              *nextPtr++ = 0x20U;                                                        \
              *nextPtr++ = 0x1AU;                                                        \
              txn_len += 2;                                                              \
              SET_UINT32((uint32_t)nextPtr, fls);                                        \
              nextPtr += 4;                                                              \
              txn_len += 4;                                                              \
              /** lastledgersequence = ledger_seq + 5 */                                 \
              *nextPtr++ = 0x20U;                                                        \
              *nextPtr++ = 0x1BU;                                                        \
              txn_len += 2;                                                              \
              SET_UINT32((uint32_t)nextPtr, fls + 4);                                    \
              nextPtr += 4;                                                              \
              txn_len += 4;                                                              \
              /** account = hook_account */                                              \
              *nextPtr++ = 0x81U;                                                        \
              *nextPtr++ = 0x14U;                                                        \
              txn_len += 2;                                                              \
              hook_account((uint32_t)nextPtr, 20);                                       \
              nextPtr += 20;                                                             \
              txn_len += 20;                                                             \
              /** emit details */                                                        \
              etxn_details((uint32_t)nextPtr, 116U);                                     \
              nextPtr += 116;                                                            \
              txn_len += 116;                                                            \
              /** fee */                                                                 \
              *nextPtr++ = 0x68U;                                                        \
              *nextPtr++ = 0x40U;                                                        \
              txn_len += 1;                                                              \
              SET_NATIVE_AMOUNT((uint32_t)--nextPtr, 0);                                 \
              txn_len += 8;                                                              \
              int64_t fee = etxn_fee_base((uint32_t)ptr, txn_len);                       \
              SET_NATIVE_AMOUNT((uint32_t)nextPtr, fee);                                 \
            } while (0)
          
          int64_t hook(uint32_t reserved) {
            _g(1, 1);
          
            int64_t blob_len = otxn_field(SBUF(blob), sfBlob);
            uint64_t prefix_len = (blob[0] < 193) ? 1 : (blob[0] < 241) ? 2 : 3;
          
          #define txn_ptr (blob + prefix_len)
            uint32_t txn_len = blob_len - prefix_len;
          
            PREPARE_TXN(txn_ptr, txn_len);
            uint8_t emithash[32];
            int64_t emit_result = emit(SBUF(emithash), txn_ptr, txn_len);
            if (emit_result < 0)
              return rollback(SBUF("Emit failed."), __LINE__);
            return accept(SBUF("Emit succeeded."), __LINE__);
          }
        )[test.hook]"];

public:
    void
    verifyBitForBit(
        jtx::Env& env,
        std::shared_ptr<Ledger const> const& parent,
        std::vector<std::shared_ptr<STTx const>> const& txs,
        std::vector<std::size_t> const& threadCounts = {1, 4, 8, 16},
        bool expectSpeculativeCommits = false)
    {
        auto const seq = runBuild(env, parent, txs, 0);
        BEAST_EXPECT(seq.ledger != nullptr);

        // Collect canonical (txid -> serialized tx, serialized meta) map.
        std::map<
            uint256,
            std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>>
            seqTxs;
        for (auto const& [stx, meta] : seq.ledger->txs)
        {
            BEAST_EXPECT(stx && meta);
            seqTxs.emplace(
                stx->getTransactionID(),
                std::make_pair(serializeTx(*stx), serializeObject(*meta)));
        }

        for (std::size_t const threads : threadCounts)
        {
            bool const doShadow = (threads == 4);
            auto const par =
                runBuild(env, parent, txs, threads, true, doShadow);
            if (doShadow)
            {
                BEAST_EXPECT(par.stats.shadowChecks == 1);
                BEAST_EXPECT(par.stats.shadowMismatches == 0);
            }
            BEAST_EXPECT(par.ledger != nullptr);
            if (expectSpeculativeCommits)
                BEAST_EXPECT(par.stats.speculativeCommits > 0);

            // Bit-for-bit ledger header & state hash equivalence.
            BEAST_EXPECT(par.ledger->info().hash == seq.ledger->info().hash);
            BEAST_EXPECT(
                par.ledger->info().accountHash ==
                seq.ledger->info().accountHash);
            BEAST_EXPECT(
                par.ledger->info().txHash == seq.ledger->info().txHash);
            BEAST_EXPECT(par.ledger->info().drops == seq.ledger->info().drops);

            // Identical failed & retry sets.
            BEAST_EXPECT(par.failed == seq.failed);
            BEAST_EXPECT(par.retried == seq.retried);

            // Bit-for-bit identical serialized STTx & TxMeta for every tx.
            std::size_t count = 0;
            for (auto const& [stx, meta] : par.ledger->txs)
            {
                ++count;
                auto const id = stx->getTransactionID();
                auto const it = seqTxs.find(id);
                BEAST_EXPECT(it != seqTxs.end());
                if (it != seqTxs.end())
                {
                    BEAST_EXPECT(serializeTx(*stx) == it->second.first);
                    BEAST_EXPECT(serializeObject(*meta) == it->second.second);
                }
            }
            BEAST_EXPECT(count == seqTxs.size());
        }
    }

    void
    testIndependentPayments()
    {
        testcase("Independent disjoint XAH payments");
        using namespace jtx;
        Env env{*this};

        constexpr int N = 64;
        std::vector<Account> senders;
        std::vector<Account> receivers;
        senders.reserve(N);
        receivers.reserve(N);

        for (int i = 0; i < N; ++i)
        {
            senders.emplace_back("s_" + std::to_string(i));
            receivers.emplace_back("r_" + std::to_string(i));
            env.fund(XRP(1000), senders.back(), receivers.back());
        }
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;
        txs.reserve(N);
        for (int i = 0; i < N; ++i)
        {
            auto jt = env.jt(pay(senders[i], receivers[i], XRP(10)));
            txs.push_back(jt.stx);
        }

        verifyBitForBit(env, parent, txs, {1, 4, 8, 16}, true);
    }

    void
    testHotAccountAndSequenceChains()
    {
        testcase("Conflicting hot-account payments and sender sequence chains");
        using namespace jtx;
        Env env{*this};

        Account const hot{"hot_dest"};
        Account const chainSender{"chain_sender"};
        env.fund(XRP(100000), hot, chainSender);

        constexpr int kSenders = 24;
        std::vector<Account> senders;
        senders.reserve(kSenders);
        for (int i = 0; i < kSenders; ++i)
        {
            senders.emplace_back("h_" + std::to_string(i));
            env.fund(XRP(1000), senders.back());
        }
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;

        // 24 different senders paying the same hot destination account.
        for (int i = 0; i < kSenders; ++i)
            txs.push_back(env.jt(pay(senders[i], hot, XRP(5))).stx);

        // 8 sequential transactions from the same sender.
        auto const baseSeq = env.seq(chainSender);
        for (std::uint32_t s = 0; s < 8; ++s)
        {
            txs.push_back(
                env.jt(pay(chainSender, hot, XRP(1)), seq(baseSeq + s)).stx);
        }

        verifyBitForBit(env, parent, txs);
    }

    void
    testSharedTrustlinesAndDEX()
    {
        testcase("Shared trustlines and DEX order book (succ range conflicts)");
        using namespace jtx;
        Env env{*this};

        Account const gw{"gw"};
        auto const USD = gw["USD"];
        env.fund(XRP(100000), gw);

        constexpr int kTraders = 20;
        std::vector<Account> traders;
        traders.reserve(kTraders);
        for (int i = 0; i < kTraders; ++i)
        {
            traders.emplace_back("tr_" + std::to_string(i));
            env.fund(XRP(10000), traders.back());
            env.trust(USD(100000), traders.back());
            env(pay(gw, traders.back(), USD(1000)));
        }
        // Seed initial book offers so crossing exercises succ() directory
        // scans.
        for (int i = 0; i < 6; ++i)
        {
            env(offer(traders[i], XRP(100 + i * 5), USD(50)));
        }
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;

        // Mix of crossing offers, new offers on the same book, and IOU payments
        // sharing the gateway trustlines.
        for (int i = 6; i < kTraders; ++i)
        {
            if (i % 3 == 0)
                txs.push_back(env.jt(offer(traders[i], USD(40), XRP(120))).stx);
            else if (i % 3 == 1)
                txs.push_back(
                    env.jt(offer(traders[i], XRP(90 + i), USD(30))).stx);
            else
                txs.push_back(
                    env.jt(pay(traders[i], traders[i - 1], USD(10))).stx);
        }

        verifyBitForBit(env, parent, txs);
    }

    void
    testTecAndRetryPasses()
    {
        testcase("tec fee-only commits and terRETRY retry passes");
        using namespace jtx;
        Env env{*this};

        Account const gw{"gw_tec"};
        auto const USD = gw["USD"];
        Account const poor{"poor"};
        Account const rich{"rich"};
        Account const dest{"dest"};
        Account const seqAcc{"seq_acc"};
        Account const noTrust{"no_trust"};

        env.fund(XRP(10000), gw, rich, dest, seqAcc, noTrust);
        env.fund(XRP(250), poor);  // barely above reserve
        env.trust(USD(1000), rich);
        env(pay(gw, rich, USD(100)));
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;

        // 1. tecUNFUNDED_PAYMENT (claims fee on final pass)
        txs.push_back(env.jt(pay(poor, dest, XRP(5000))).stx);

        // 2. tecPATH_DRY (recipient has no USD trustline, claims fee)
        txs.push_back(env.jt(pay(rich, noTrust, USD(10))).stx);

        // 3. Out-of-order sequence chain (seq+2, seq+1, seq) forcing retry pass
        auto const baseSeq = env.seq(seqAcc);
        txs.push_back(env.jt(pay(seqAcc, dest, XRP(1)), seq(baseSeq + 2)).stx);
        txs.push_back(env.jt(pay(seqAcc, dest, XRP(2)), seq(baseSeq + 1)).stx);
        txs.push_back(env.jt(pay(seqAcc, dest, XRP(3)), seq(baseSeq)).stx);

        // 4. Independent valid payment in the same batch
        txs.push_back(
            env.jt(pay(rich, dest, XRP(5)), seq(env.seq(rich) + 1)).stx);

        verifyBitForBit(env, parent, txs);
    }

    void
    testHooksIndependentAndConflicting()
    {
        testcase("Hooks: independent state, conflicting state, and emit");
        using namespace jtx;
        Env env{*this};

        // 1. 12 disjoint Hook accounts running stateWasm concurrently.
        constexpr int kIndepHooks = 12;
        std::vector<Account> hookAccs;
        std::vector<Account> callers;
        hookAccs.reserve(kIndepHooks);
        callers.reserve(kIndepHooks);

        auto const stWasm = stateWasm(false, 0, 2);
        for (int i = 0; i < kIndepHooks; ++i)
        {
            hookAccs.emplace_back("hk_" + std::to_string(i));
            callers.emplace_back("cl_" + std::to_string(i));
            env.fund(XRP(10000), hookAccs.back(), callers.back());
            env(hook(hookAccs.back(), {{hso(stWasm)}}, 0),
                fee(XRP(1)),
                ter(tesSUCCESS));
        }

        // 2. Shared Hook account invoked concurrently by 6 callers (conflicting
        // hook state writes).
        Account const sharedHook{"shared_hk"};
        env.fund(XRP(10000), sharedHook);
        env(hook(sharedHook, {{hso(stWasm)}}, 0), fee(XRP(1)), ter(tesSUCCESS));

        std::vector<Account> sharedCallers;
        for (int i = 0; i < 6; ++i)
        {
            sharedCallers.emplace_back("sc_" + std::to_string(i));
            env.fund(XRP(1000), sharedCallers.back());
        }

        // 3. Two emit_tx_wasm Hook accounts emitting txns in the same ledger
        // (contending on global keylet::emittedDir()).
        Account const emitA{"emit_a"}, emitB{"emit_b"}, emitDest{"emit_dest"};
        env.fund(XRP(10000), emitA, emitB, emitDest);
        env(hook(emitA, {{hso(emit_tx_wasm)}}, 0),
            fee(XRP(1)),
            ter(tesSUCCESS));
        env(hook(emitB, {{hso(emit_tx_wasm)}}, 0),
            fee(XRP(1)),
            ter(tesSUCCESS));
        env.close();

        auto makeEmitBlob = [&](Account const& src, Account const& dst) {
            auto jv = pay(src, dst, XRP(1));
            jv.removeMember(jss::Account);
            jv.removeMember(jss::Fee);
            jv[jss::Sequence] = 0;
            jv[jss::SigningPubKey] = "";
            STParsedJSONObject parsed("tx", jv);
            Serializer s;
            parsed.object->add(s);
            return strHex(s.slice());
        };

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;

        // Independent hook invocations
        for (int i = 0; i < kIndepHooks; ++i)
        {
            txs.push_back(
                env.jt(invoke::invoke(callers[i], hookAccs[i], std::nullopt),
                       fee(XRP(1)))
                    .stx);
        }

        // Conflicting shared hook invocations
        for (int i = 0; i < 6; ++i)
        {
            txs.push_back(
                env.jt(invoke::invoke(
                           sharedCallers[i], sharedHook, std::nullopt),
                       fee(XRP(1)))
                    .stx);
        }

        // Concurrent hook emissions contending on emittedDir
        txs.push_back(env.jt(invoke::invoke(emitA),
                             invoke::blob(makeEmitBlob(emitA, emitDest)),
                             fee(XRP(1)))
                          .stx);
        txs.push_back(env.jt(invoke::invoke(emitB),
                             invoke::blob(makeEmitBlob(emitB, emitDest)),
                             fee(XRP(1)))
                          .stx);

        verifyBitForBit(env, parent, txs);
    }

public:
    void
    testPreGroupKeyExtraction()
    {
        testcase(
            "Coverage: pre-group keys for issuer, owner, check, channel, "
            "URIToken, DeliverMin");
        using namespace jtx;
        Env env{*this};

        Account const gw{"pg_gw"};
        Account const alice{"pg_alice"};
        Account const bob{"pg_bob"};
        auto const USD = gw["USD"];
        env.fund(XRP(100000), gw, alice, bob);
        env.close();

        auto const aliceKey = keylet::account(alice.id()).key;
        auto const bobKey = keylet::account(bob.id()).key;
        auto const gwKey = keylet::account(gw.id()).key;

        auto keysOf = [&](std::shared_ptr<STTx const> const& tx) {
            std::vector<uint256> keys;
            if (!tx)
            {
                fail("null stx");
                return keys;
            }
            extractTxPreGroupKeys(*tx, keys);
            return keys;
        };
        auto has = [](std::vector<uint256> const& keys, uint256 const& k) {
            return std::find(keys.begin(), keys.end(), k) != keys.end();
        };

        // Plain XAH payment: sender + destination.
        {
            auto const keys = keysOf(env.jt(pay(alice, bob, XRP(1))).stx);
            BEAST_EXPECT(has(keys, aliceKey));
            BEAST_EXPECT(has(keys, bobKey));
        }

        // IOU payment: adds trust line keys for issuer.
        {
            auto const keys = keysOf(env.jt(pay(alice, bob, USD(1))).stx);
            BEAST_EXPECT(has(keys, aliceKey));
            BEAST_EXPECT(has(keys, bobKey));
            BEAST_EXPECT(
                has(keys, keylet::line(alice.id(), gw.id(), USD.currency).key));
            BEAST_EXPECT(
                has(keys, keylet::line(bob.id(), gw.id(), USD.currency).key));
        }

        // Payment with DeliverMin (sfDeliverMin branch).
        {
            auto const keys =
                keysOf(env.jt(pay(alice, bob, USD(1)), delivermin(USD(1))).stx);
            BEAST_EXPECT(has(keys, aliceKey));
            BEAST_EXPECT(has(keys, bobKey));
            BEAST_EXPECT(
                has(keys, keylet::line(alice.id(), gw.id(), USD.currency).key));
        }

        uint256 const id1{0x1234};
        uint256 const id2{0x5678};
        uint256 const id3{0x9abc};

        // sfOwner (NFTokenBurn may carry an optional Owner).
        {
            auto jv = token::burn(alice, uint256{0x1234});
            jv[jss::Owner] = toBase58(gw.id());
            auto const tx = env.jt(jv).stx;
            BEAST_EXPECT(tx != nullptr);
            if (tx)
            {
                BEAST_EXPECT(tx->isFieldPresent(sfOwner));
                BEAST_EXPECT(has(keysOf(tx), gwKey));
            }
        }

        // CheckCash / CheckCancel carry sfCheckID.
        {
            auto const tx = env.jt(check::cash(bob, id1, XRP(1))).stx;
            BEAST_EXPECT(tx->isFieldPresent(sfCheckID));
            BEAST_EXPECT(has(keysOf(tx), id1));
            auto const tx2 =
                env.jt(check::cash(bob, id2, check::DeliverMin(XRP(1)))).stx;
            BEAST_EXPECT(has(keysOf(tx2), id2));
        }

        // PaymentChannelFund carries sfChannel.
        {
            auto const tx = env.jt(paychan::fund(alice, id3, XRP(1))).stx;
            BEAST_EXPECT(tx->isFieldPresent(sfChannel));
            BEAST_EXPECT(has(keysOf(tx), id3));
        }

        // URIToken burn carries sfURITokenID.
        {
            auto const tx = env.jt(uritoken::burn(alice, to_string(id1))).stx;
            BEAST_EXPECT(tx->isFieldPresent(sfURITokenID));
            BEAST_EXPECT(has(keysOf(tx), id1));
        }

        // Offer with IOU legs adds book base keys.
        {
            auto const keys =
                keysOf(env.jt(offer(alice, USD(10), XRP(10))).stx);
            BEAST_EXPECT(has(keys, aliceKey));
            BEAST_EXPECT(keys.size() >= 2);
        }
    }

    void
    testPoolDispatchEdgeCases()
    {
        testcase(
            "Coverage: parallel pool dispatch with 0, 1 and many items; thread "
            "defaults");
        std::atomic<int> calls{0};
        auto fn = [&](std::size_t) { calls.fetch_add(1); };

        runOnParallelTxPool(4, 0, fn);
        BEAST_EXPECT(calls.load() == 0);
        runOnParallelTxPool(1, 3, fn);
        BEAST_EXPECT(calls.load() == 3);
        runOnParallelTxPool(4, 1, fn);
        BEAST_EXPECT(calls.load() == 4);
        runOnParallelTxPool(4, 64, fn);
        BEAST_EXPECT(calls.load() == 68);
        runOnParallelTxPool(0, 2, fn);
        BEAST_EXPECT(calls.load() == 70);

        auto const savedThreads = getDefaultParallelTxThreads();
        setDefaultParallelTxThreads(3);
        BEAST_EXPECT(getDefaultParallelTxThreads() == 3);
        setDefaultParallelTxThreads(savedThreads);
        BEAST_EXPECT(getDefaultParallelTxThreads() == savedThreads);

        bool const savedShadow = getDefaultParallelShadowVerify();
        setDefaultParallelShadowVerify(!savedShadow);
        BEAST_EXPECT(getDefaultParallelShadowVerify() == !savedShadow);
        setDefaultParallelShadowVerify(savedShadow);
        BEAST_EXPECT(getDefaultParallelShadowVerify() == savedShadow);
    }

    void
    testPoolDispatchExceptionPropagation()
    {
        testcase(
            "Coverage: parallel pool propagates callback exceptions from "
            "worker and caller threads and stays usable");

        auto const expectPoolUsable = [this]() {
            std::atomic<int> calls{0};
            runOnParallelTxPool(
                4, 64, [&](std::size_t) { calls.fetch_add(1); });
            BEAST_EXPECT(calls.load() == 64);
        };

        auto const runAndCatch = [](auto const& fn) -> std::string {
            try
            {
                fn();
            }
            catch (std::runtime_error const& e)
            {
                return e.what();
            }
            return {};
        };

        // Exception thrown by a callback running on a background worker.
        {
            auto const caller = std::this_thread::get_id();
            std::atomic<bool> workerThrew{false};
            auto const what = runAndCatch([&]() {
                runOnParallelTxPool(4, 16, [&](std::size_t) {
                    if (std::this_thread::get_id() != caller)
                    {
                        workerThrew.store(true, std::memory_order_release);
                        throw std::runtime_error("worker thread failure");
                    }
                    // The caller holds only one task while waiting, so a
                    // background worker can always claim another task.
                    while (!workerThrew.load(std::memory_order_acquire))
                        std::this_thread::yield();
                });
            });
            BEAST_EXPECT(workerThrew.load());
            BEAST_EXPECT(what == "worker thread failure");
            expectPoolUsable();
        }

        // Exception thrown by a callback running on the calling thread.
        {
            auto const caller = std::this_thread::get_id();
            std::atomic<bool> callerThrew{false};
            auto const what = runAndCatch([&]() {
                // One background worker; it blocks inside its first task
                // before claiming the next, leaving a task for the caller.
                runOnParallelTxPool(2, 2, [&](std::size_t) {
                    if (std::this_thread::get_id() == caller)
                    {
                        callerThrew.store(true, std::memory_order_release);
                        throw std::runtime_error("caller thread failure");
                    }
                    while (!callerThrew.load(std::memory_order_acquire))
                        std::this_thread::yield();
                });
            });
            BEAST_EXPECT(callerThrew.load());
            BEAST_EXPECT(what == "caller thread failure");
            expectPoolUsable();
        }

        // Inline paths (single thread or single task) also propagate.
        {
            auto const what = runAndCatch([&]() {
                runOnParallelTxPool(1, 3, [&](std::size_t idx) {
                    if (idx == 1)
                        throw std::runtime_error("inline failure");
                });
            });
            BEAST_EXPECT(what == "inline failure");
            expectPoolUsable();
        }
    }

    void
    testSequentialAndParallelFailurePaths()
    {
        testcase(
            "Coverage: duplicate tx in built ledger, tef failures, retry "
            "exhaustion (sequential + parallel)");
        using namespace jtx;
        Env env{*this};

        Account const alice{"fp_alice"};
        Account const bob{"fp_bob"};
        Account const carol{"fp_carol"};
        env.fund(XRP(10000), alice, bob, carol);
        auto const alreadyApplied = env.jt(pay(alice, bob, XRP(1))).stx;
        env(pay(alice, bob, XRP(1)));
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        BEAST_EXPECT(parent->txExists(alreadyApplied->getTransactionID()));

        std::vector<std::shared_ptr<STTx const>> txs;
        // Duplicate of a transaction already in the parent ledger.
        txs.push_back(alreadyApplied);
        // Past sequence -> tefPAST_SEQ (Fail).
        txs.push_back(
            env.jt(pay(bob, carol, XRP(1)), seq(env.seq(bob) - 1)).stx);
        // Future sequence that never arrives -> stays terPRE_SEQ until the
        // final pass drops it.
        txs.push_back(
            env.jt(pay(carol, bob, XRP(1)), seq(env.seq(carol) + 5)).stx);
        // Valid payments.
        txs.push_back(env.jt(pay(bob, carol, XRP(2))).stx);
        txs.push_back(env.jt(pay(carol, alice, XRP(2))).stx);

        auto const seq = runBuild(env, parent, txs, 0);
        BEAST_EXPECT(seq.ledger != nullptr);
        BEAST_EXPECT(seq.failed.size() >= 1);
        BEAST_EXPECT(!seq.ledger->txExists(txs[1]->getTransactionID()));

        for (auto const threads : {1u, 4u})
        {
            auto const par = runBuild(env, parent, txs, threads, true, true);
            BEAST_EXPECT(par.ledger != nullptr);
            BEAST_EXPECT(par.failed == seq.failed);
            BEAST_EXPECT(par.retried == seq.retried);
            BEAST_EXPECT(par.ledger->info().hash == seq.ledger->info().hash);
            BEAST_EXPECT(par.stats.shadowMismatches == 0);
        }

        // Empty transaction set.
        {
            std::vector<std::shared_ptr<STTx const>> none;
            auto const empty0 = runBuild(env, parent, none, 0);
            auto const empty4 = runBuild(env, parent, none, 4);
            BEAST_EXPECT(empty0.ledger && empty4.ledger);
            BEAST_EXPECT(
                empty0.ledger->info().hash == empty4.ledger->info().hash);
        }

        // Overload that takes a thread count and uses default shadow setting.
        {
            CanonicalTXSet set(parent->info().hash);
            for (auto const& tx : txs)
                set.insert(tx);
            auto built = std::make_shared<Ledger>(
                *parent,
                parent->info().closeTime + parent->info().closeTimeResolution);
            OpenView view(&*built);
            std::set<TxID> failed;
            auto const n = applyTransactionsParallel(
                env.app(),
                parent,
                set,
                failed,
                view,
                beast::Journal{beast::Journal::getNullSink()},
                std::size_t{4});
            BEAST_EXPECT(n >= 2);
            BEAST_EXPECT(failed.size() <= txs.size());
        }
    }

    void
    testOpenLedgerParallelRetries()
    {
        testcase(
            "Coverage: OpenLedger::apply parallel retry passes and local batch "
            "preflight");
        using namespace jtx;
        Env env{*this};

        constexpr int N = 40;
        std::vector<Account> accts;
        Account const dest{"olr_dest"};
        env.fund(XRP(100000), dest);
        for (int i = 0; i < N; ++i)
        {
            accts.emplace_back("olr_" + std::to_string(i));
            env.fund(XRP(1000), accts.back());
        }
        env.close();

        // Do not depend on hardware_concurrency(): force a thread count > 1
        // for this test and restore the previous default afterwards.
        auto const savedThreads = getDefaultParallelTxThreads();
        struct RestoreThreads
        {
            std::size_t saved;
            ~RestoreThreads()
            {
                setDefaultParallelTxThreads(saved);
            }
        } const restoreThreads{savedThreads};
        setDefaultParallelTxThreads(4);
        BEAST_EXPECT(getDefaultParallelTxThreads() > 1);

        // Submit future-sequence transactions first (terPRE_SEQ -> retry),
        // then the missing earlier ones, through the open ledger.
        // Future-sequence transactions first (terPRE_SEQ), then the missing
        // earlier ones, submitted through the open ledger.
        for (int i = 0; i < N; ++i)
        {
            auto const s = env.seq(accts[i]);
            env(pay(accts[i], dest, XRP(1)), seq(s + 1), ter(terPRE_SEQ));
        }
        for (int i = 0; i < N; ++i)
            env(pay(accts[i], dest, XRP(1)));
        for (int i = 0; i < N; ++i)
            env(pay(accts[i], dest, XRP(1)), seq(env.seq(accts[i])));

        // Local transaction batch (NetworkOPs::apply) with >= 4 transactions
        // exercises the parallel stateless preflight.
        for (int i = 0; i < 6; ++i)
            env(pay(dest, accts[i], XRP(1)));
        env.close();
    }

    void
    testTrackingReadViewCoverage()
    {
        testcase(
            "Coverage: TrackingReadView exists, succ variants, sles and txs "
            "iterators");
        using namespace jtx;
        Env env{*this};
        Account const a{"trv_a"}, b{"trv_b"};
        env.fund(XRP(1000), a, b);
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        OpenView base(&*parent);
        TrackingReadView tracker(&base);

        BEAST_EXPECT(tracker.exists(keylet::account(a.id())));
        BEAST_EXPECT(
            !tracker.exists(keylet::account(Account{"trv_none"}.id())));
        BEAST_EXPECT(tracker.read(keylet::account(b.id())) != nullptr);
        BEAST_EXPECT(tracker.readKeys().size() >= 3);

        // succ with a result.
        auto const s1 = tracker.succ(uint256{});
        BEAST_EXPECT(s1.has_value());
        // succ with an upper bound and no result.
        uint256 const maxKey{~uint256{}};
        auto const s2 = tracker.succ(maxKey, maxKey);
        BEAST_EXPECT(!s2.has_value());
        // succ without upper bound and no result.
        auto const s3 = tracker.succ(maxKey);
        BEAST_EXPECT(!s3.has_value());
        BEAST_EXPECT(tracker.succRanges().size() == 3);

        BEAST_EXPECT(!tracker.unboundedScan());
        (void)tracker.slesBegin();
        BEAST_EXPECT(tracker.unboundedScan());
        (void)tracker.slesEnd();
        (void)tracker.slesUpperBound(uint256{});
        (void)tracker.txsEnd();
        BEAST_EXPECT(tracker.rules() == base.rules());
    }

    void
    run() override
    {
        testIndependentPayments();
        testHotAccountAndSequenceChains();
        testSharedTrustlinesAndDEX();
        testTecAndRetryPasses();
        testHooksIndependentAndConflicting();
        testAbortedSpeculativeHookEmitNoHashRouterLeak();
        testTrackingReadViewTxTracking();
        testAllowlistAndAdaptiveThreshold();
        testOpenLedgerAndTxQParallelParity();
        testOpenLedgerOverlayAndPrecomputedPreflight();
        testSHAMapParallelFlushParity();
        testPrecomputedPreflightEmittedNotReused();
        testSameWaveEmittedTxBarrier();
        testMalformedSameIssueOffer();
        testParallelTxThreadsConfig();
        testOpenViewCopyPreservesSameLedgerBase();
        testSuccRangeConflicts();
        testCircuitBreakerTrips();
        testSHAMapBackedParallelFlushStoreParity();
        testPreGroupKeyExtraction();
        testPoolDispatchEdgeCases();
        testPoolDispatchExceptionPropagation();
        testSequentialAndParallelFailurePaths();
        testOpenLedgerParallelRetries();
        testTrackingReadViewCoverage();
    }

    void
    testAbortedSpeculativeHookEmitNoHashRouterLeak()
    {
        testcase(
            "Aborted speculative Hook emit does not leak SF_EMITTED to "
            "HashRouter");
        using namespace jtx;
        Env env{*this};

        Account const gw{"gw_emit_abort"};
        Account const trader{"trader_emit_abort"};
        Account const emitA{"emit_abort_a"};
        Account const emitDest{"emit_abort_dest"};
        auto const USD = gw["USD"];

        env.fund(XRP(10000), gw, trader, emitDest);
        env(fset(gw, asfDefaultRipple));
        env.fund(XRP(1000), emitA);
        env(trust(emitA, USD(100)));
        env(trust(trader, USD(100)));
        env(pay(gw, trader, USD(100)));
        // emitA offers 900 XAH for 10 USD; crossing drains emitA's spendable
        // balance down to reserve (~350 XAH, well below invokeTx's 400 XAH
        // fee).
        env(offer(emitA, USD(10), XRP(800)));
        env(hook(emitA, {{hso(emit_tx_wasm)}}, 0),
            fee(XRP(1)),
            ter(tesSUCCESS));
        env.close();

        auto makeEmitBlob = [&](Account const& src, Account const& dst) {
            auto jv = pay(src, dst, XRP(1));
            jv.removeMember(jss::Account);
            jv.removeMember(jss::Fee);
            jv[jss::Sequence] = 0;
            jv[jss::SigningPubKey] = "";
            STParsedJSONObject parsed("tx", jv);
            Serializer ser;
            parsed.object->add(ser);
            return strHex(ser.slice());
        };

        auto const parent = env.app().getLedgerMaster().getClosedLedger();

        // Invoke(emitA) with 400 XAH fee: succeeds speculatively against base
        // snapshot (~997 XAH balance) and emits a tx, but fails with
        // terINSUF_FEE_B on serial re-execution after trader crosses emitA's
        // offer (leaving emitA with ~350 XAH < 400 XAH).
        auto const invokeTx =
            env.jt(invoke::invoke(emitA),
                   invoke::blob(makeEmitBlob(emitA, emitDest)),
                   fee(XRP(400)))
                .stx;

        // Pick a crossing OfferCreate by trader whose CanonicalTXSet key sorts
        // before invokeTx. Pre-grouping sees disjoint keys ({trader, book} vs
        // {emitA}), so both run speculatively in Phase 1.
        std::shared_ptr<STTx const> crossTx;
        for (int nonce = 0; nonce < 1000; ++nonce)
        {
            auto cand =
                env.jt(offer(trader, XRP(800), USD(11)), fee(drops(10 + nonce)))
                    .stx;
            CanonicalTXSet checkSet(parent->info().hash);
            checkSet.insert(cand);
            checkSet.insert(invokeTx);
            if (checkSet.begin()->first.getTXID() == cand->getTransactionID())
            {
                crossTx = std::move(cand);
                break;
            }
        }
        BEAST_EXPECT(crossTx != nullptr);

        // Probe the exact txid that speculative Phase 1 will emit on the next
        // ledger (seq = parent->seq + 1), using an emittedTxSink so HashRouter
        // stays completely clean.
        auto const nextCloseTime =
            parent->info().closeTime + parent->info().closeTimeResolution;
        auto probeLedger = std::make_shared<Ledger>(*parent, nextCloseTime);
        OpenView probeView(&*probeLedger);
        std::vector<uint256> probeEmitted;
        probeView.setEmittedTxSink(&probeEmitted);
        auto const probeRes = apply(
            env.app(),
            probeView,
            *invokeTx,
            tapNONE,
            beast::Journal{beast::Journal::getNullSink()});
        probeView.setEmittedTxSink(nullptr);
        BEAST_EXPECT(probeRes.applied);
        BEAST_EXPECT(probeEmitted.size() == 1);
        auto const abortedEmittedId = probeEmitted[0];
        BEAST_EXPECT(
            (env.app().getHashRouter().getFlags(abortedEmittedId) &
             SF_EMITTED) == 0);

        // Execute both txs in parallel with shadowVerify enabled.
        std::vector<std::shared_ptr<STTx const>> txs = {crossTx, invokeTx};
        auto const out = runBuild(
            env,
            parent,
            txs,
            /*numThreads=*/4,
            /*forceParallel=*/true,
            /*shadowVerify=*/true);

        BEAST_EXPECT(out.stats.waves >= 1);
        BEAST_EXPECT(out.stats.conflicts >= 1);
        BEAST_EXPECT(out.stats.shadowChecks == 1);
        BEAST_EXPECT(out.stats.shadowMismatches == 0);
        BEAST_EXPECT(!out.ledger->exists(keylet::emittedTxn(abortedEmittedId)));
        BEAST_EXPECT(
            (env.app().getHashRouter().getFlags(abortedEmittedId) &
             SF_EMITTED) == 0);
    }

    void
    testTrackingReadViewTxTracking()
    {
        testcase("TrackingReadView records txExists, txRead, and txsBegin");
        using namespace jtx;
        Env env{*this};

        Account const a{"trk_a"}, b{"trk_b"};
        env.fund(XRP(1000), a, b);
        env(pay(a, b, XRP(10)));
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        OpenView base(&*parent);
        TrackingReadView tracker(&base);

        // Insert an existing tx into base OpenView (positive reads cannot be
        // invalidated because OpenView txs are append-only).
        uint256 existingId{};
        for (auto const& [stx, meta] : parent->txs)
        {
            existingId = stx->getTransactionID();
            auto txSer = std::make_shared<Serializer>();
            stx->add(*txSer);
            auto metaSer = std::make_shared<Serializer>();
            if (meta)
                meta->add(*metaSer);
            base.rawTxInsert(existingId, txSer, metaSer);
            break;
        }
        BEAST_EXPECT(existingId.isNonZero());
        BEAST_EXPECT(tracker.txExists(existingId));
        BEAST_EXPECT(tracker.txRead(existingId).first != nullptr);
        BEAST_EXPECT(tracker.txReadKeys().empty());

        // Negative txExists and txRead queries must be recorded.
        uint256 absent1{};
        absent1.data()[0] = 0xAA;
        uint256 absent2{};
        absent2.data()[0] = 0xBB;
        BEAST_EXPECT(!tracker.txExists(absent1));
        BEAST_EXPECT(tracker.txRead(absent2).first == nullptr);
        BEAST_EXPECT(tracker.txReadKeys().size() == 2);
        BEAST_EXPECT(tracker.txReadKeys()[0] == absent1);
        BEAST_EXPECT(tracker.txReadKeys()[1] == absent2);

        // txsBegin must mark unboundedScan_.
        BEAST_EXPECT(!tracker.unboundedScan());
        auto it = tracker.txsBegin();
        (void)it;
        BEAST_EXPECT(tracker.unboundedScan());
    }

    void
    testAllowlistAndAdaptiveThreshold()
    {
        testcase("Allowlist, pre-grouping, and small-batch bypass");
        BEAST_EXPECT(isParallelSafeTxType(ttPAYMENT));
        BEAST_EXPECT(isParallelSafeTxType(ttOFFER_CREATE));
        BEAST_EXPECT(isParallelSafeTxType(ttINVOKE));
        BEAST_EXPECT(isParallelSafeTxType(ttURITOKEN_MINT));
        BEAST_EXPECT(!isParallelSafeTxType(ttAMENDMENT));
        BEAST_EXPECT(!isParallelSafeTxType(ttFEE));
        BEAST_EXPECT(!isParallelSafeTxType(ttUNL_MODIFY));
        BEAST_EXPECT(!isParallelSafeTxType(ttENTROPY));
        BEAST_EXPECT(!isParallelSafeTxType(ttEMIT_FAILURE));

        using namespace jtx;
        Env env{*this};
        Account const a{"small_a"}, b{"small_b"};
        env.fund(XRP(1000), a, b);
        env.close();
        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs = {
            env.jt(pay(a, b, XRP(1))).stx,
            env.jt(pay(b, a, XRP(1))).stx,
        };
        // With forceParallel = false, 2 txs < minBatchSize (32) bypasses pool.
        auto const out = runBuild(env, parent, txs, 8, false, true);
        BEAST_EXPECT(out.stats.waves == 0);
        BEAST_EXPECT(out.stats.serialFallbackTxs == 2);
        BEAST_EXPECT(out.stats.shadowChecks == 1);
        BEAST_EXPECT(out.stats.shadowMismatches == 0);
    }

    void
    testOpenLedgerAndTxQParallelParity()
    {
        testcase("Opt 1: OpenLedger::apply & TxQ::accept parallel parity");
        using namespace jtx;

        // 1A: applyOpenLedgerTxsParallel 0T vs 8T exact outcomes & hash parity
        {
            Env env{*this};
            constexpr int N = 48;
            std::vector<Account> senders, receivers;
            senders.reserve(N);
            receivers.reserve(N);
            Account const hot{"ol_hot"};
            env.fund(XRP(10000), hot);
            for (int i = 0; i < N; ++i)
            {
                senders.emplace_back("ol_s_" + std::to_string(i));
                receivers.emplace_back("ol_r_" + std::to_string(i));
                env.fund(XRP(1000), senders.back(), receivers.back());
                if ((i + 1) % 24 == 0)
                    env.close();
            }
            env.close();

            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            std::vector<std::shared_ptr<STTx const>> txs;
            // Disjoint payments + conflicting payments + unfunded tec
            for (int i = 0; i < N; ++i)
            {
                if (i % 6 == 0)
                    txs.push_back(env.jt(pay(senders[i], hot, XRP(5))).stx);
                else if (i % 12 == 1)
                    txs.push_back(
                        env.jt(pay(senders[i], receivers[i], XRP(50000))).stx);
                else
                    txs.push_back(
                        env.jt(pay(senders[i], receivers[i], XRP(5))).stx);
            }

            auto runOpen = [&](std::size_t threads) {
                OpenView ov(open_ledger, parent.get(), parent->rules(), parent);
                ParallelExecConfig cfg;
                cfg.numThreads = threads;
                cfg.forceParallel = (threads > 0);
                auto outcomes = applyOpenLedgerTxsParallel(
                    env.app(), ov, txs, true, tapNONE, env.journal, cfg);
                auto mat = std::make_shared<Ledger>(
                    *parent,
                    parent->info().closeTime + std::chrono::seconds{4});
                ov.applyStateOnly(*mat);
                mat->setAccepted(
                    mat->info().closeTime,
                    parent->info().closeTimeResolution,
                    true);
                return std::make_tuple(
                    std::move(outcomes), ov.txCount(), mat->info().accountHash);
            };

            auto const [seqOut, seqCnt, seqHash] = runOpen(0);
            auto const [parOut, parCnt, parHash] = runOpen(8);
            BEAST_EXPECT(seqOut == parOut);
            BEAST_EXPECT(seqCnt == parCnt);
            BEAST_EXPECT(seqHash == parHash);
        }

        // 1B: TxQ::accept 0T vs 8T parity with 80 queued txs (disjoint +
        // conflicting + multi-tx-per-account + fee escalation cutoff)
        {
            auto runTxQAccept = [&](std::size_t threads) {
                auto const prevThreads = getDefaultParallelTxThreads();
                setDefaultParallelTxThreads(threads);

                Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                            cfg->section("transaction_queue")
                                .set("minimum_txn_in_ledger_standalone", "50");
                            cfg->section("transaction_queue")
                                .set("target_txn_in_ledger", "50");
                            cfg->section("transaction_queue")
                                .set("ledgers_in_queue", "10");
                            return cfg;
                        })};

                constexpr int N = 80;
                Account const hot{"txq_hot"};
                env.fund(XRP(10000), hot);
                std::vector<Account> senders, receivers;
                senders.reserve(N);
                receivers.reserve(N);
                for (int i = 0; i < N; ++i)
                {
                    senders.emplace_back("txq_s_" + std::to_string(i));
                    receivers.emplace_back("txq_r_" + std::to_string(i));
                    env.fund(
                        XRP(1000), noripple(senders.back(), receivers.back()));
                    if ((i + 1) % 20 == 0)
                        env.close();
                }
                env.close();

                // Fill open ledger to 51 (> 50) to escalate open_ledger_cost,
                // then queue the next 80 txs.
                for (int i = 0; i < 51; ++i)
                    env(pay(senders[i], receivers[i], XRP(1)), fee(10));

                // Queue 80 transactions (mix of disjoint, conflicting -> hot,
                // and second-sequence txs for accounts 0..9).
                for (int i = 0; i < N; ++i)
                {
                    if (i % 10 == 0)
                        env(pay(senders[i], hot, XRP(2)),
                            fee(20 + (i % 5)),
                            ter(terQUEUED));
                    else
                        env(pay(senders[i], receivers[i], XRP(2)),
                            fee(15 + (i % 7)),
                            ter(terQUEUED));
                }
                for (int i = 0; i < 10; ++i)
                {
                    env(pay(senders[i], receivers[i], XRP(1)),
                        seq(env.seq(senders[i]) + 1),
                        fee(18),
                        ter(terQUEUED));
                }

                // Close ledger -> invokes OpenLedger::accept -> TxQ::accept
                env.close();

                auto const openView = env.app().openLedger().current();
                auto const appliedInOpen = openView->txCount();
                auto const remainingQueued = env.app().getTxQ().getTxs().size();
                env.close();
                auto const closed =
                    env.app().getLedgerMaster().getClosedLedger();

                setDefaultParallelTxThreads(prevThreads);
                return std::make_tuple(
                    appliedInOpen,
                    remainingQueued,
                    closed->info().accountHash,
                    closed->info().txHash);
            };

            auto const [seqApp, seqRem, seqAcct, seqTx] = runTxQAccept(0);
            auto const [parApp, parRem, parAcct, parTx] = runTxQAccept(8);
            BEAST_EXPECT(seqApp > 32);
            BEAST_EXPECT(seqApp == parApp);
            BEAST_EXPECT(seqRem == parRem);
            BEAST_EXPECT(seqAcct == parAcct);
            BEAST_EXPECT(seqTx == parTx);
        }
    }

    void
    testOpenLedgerOverlayAndPrecomputedPreflight()
    {
        testcase("Opt 2: OpenLedger overlay & precomputed preflight parity");
        using namespace jtx;

        Env env{*this};
        constexpr int N = 40;
        std::vector<Account> senders, receivers;
        senders.reserve(N);
        receivers.reserve(N);
        for (int i = 0; i < N; ++i)
        {
            senders.emplace_back("ov_s_" + std::to_string(i));
            receivers.emplace_back("ov_r_" + std::to_string(i));
            env.fund(XRP(1000), senders.back(), receivers.back());
            if ((i + 1) % 20 == 0)
                env.close();
        }
        env.close();

        // Apply 20 txs into the open ledger
        std::vector<TxID> appliedIds;
        for (int i = 0; i < 20; ++i)
        {
            auto const jt = env.jt(pay(senders[i], receivers[i], XRP(1)));
            appliedIds.push_back(jt.stx->getTransactionID());
            env(pay(senders[i], receivers[i], XRP(1)));
        }

        // 2A: Unchanged modify() sees txCount()/txExists() and does NOT replace
        // current() shared_ptr.
        auto const beforePtr = env.app().openLedger().current();
        BEAST_EXPECT(beforePtr->txCount() == 20);
        bool const unchanged =
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                BEAST_EXPECT(view.txCount() == 20);
                BEAST_EXPECT(view.txExists(appliedIds[0]));
                return false;
            });
        BEAST_EXPECT(!unchanged);
        BEAST_EXPECT(env.app().openLedger().current() == beforePtr);

        // 2B: Precomputed PreflightResult passed to TxQ::apply matches nullptr
        auto const jt1 = env.jt(pay(senders[20], receivers[20], XRP(2)));
        auto const pf1 = preflight(
            env.app(),
            env.app().openLedger().current()->rules(),
            *jt1.stx,
            tapNONE,
            env.journal);
        BEAST_EXPECT(isTesSuccess(pf1.ter));

        ApplyResult resPre{telFAILED_PROCESSING, false};
        bool const changed = env.app().openLedger().modify(
            [&](OpenView& view, beast::Journal j) {
                resPre = env.app().getTxQ().apply(
                    env.app(), view, jt1.stx, tapNONE, j, &pf1);
                return resPre.applied;
            });
        BEAST_EXPECT(changed);
        BEAST_EXPECT(resPre.applied);
        BEAST_EXPECT(resPre.ter == tesSUCCESS);
        BEAST_EXPECT(env.app().openLedger().current()->txCount() == 21);

        // 2C: Concurrent preflight + checkValidity + OpenLedger::modify across
        // 6 threads (also exercised under ThreadSanitizer).
        std::vector<std::shared_ptr<STTx const>> concurrentTxs;
        for (int i = 21; i < N; ++i)
            concurrentTxs.push_back(
                env.jt(pay(senders[i], receivers[i], XRP(1))).stx);

        std::vector<std::thread> workers;
        std::atomic<std::size_t> appliedCount{0};
        constexpr int kThreads = 6;
        for (int t = 0; t < kThreads; ++t)
        {
            workers.emplace_back([&, t]() {
                for (std::size_t i = t; i < concurrentTxs.size(); i += kThreads)
                {
                    auto const snap = env.app().openLedger().current();
                    auto const pf = preflight(
                        env.app(),
                        snap->rules(),
                        *concurrentTxs[i],
                        tapNONE,
                        env.journal);
                    bool ok = env.app().openLedger().modify(
                        [&](OpenView& view, beast::Journal j) {
                            auto const r = env.app().getTxQ().apply(
                                env.app(),
                                view,
                                concurrentTxs[i],
                                tapNONE,
                                j,
                                &pf);
                            return r.applied;
                        });
                    if (ok)
                        appliedCount.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& w : workers)
            w.join();
        BEAST_EXPECT(appliedCount.load() == concurrentTxs.size());
        BEAST_EXPECT(
            env.app().openLedger().current()->txCount() ==
            21 + concurrentTxs.size());
    }

    void
    testSHAMapParallelFlushParity()
    {
        testcase("Opt 3: SHAMap parallel flushDirty & updateHash determinism");
        using namespace jtx;

        Env env{*this};
        constexpr int N = 200;
        std::vector<Account> senders, receivers;
        senders.reserve(N);
        receivers.reserve(N);
        for (int i = 0; i < N; ++i)
        {
            senders.emplace_back("sm_s_" + std::to_string(i));
            receivers.emplace_back("sm_r_" + std::to_string(i));
            env.fund(XRP(1000), senders.back(), receivers.back());
            if ((i + 1) % 50 == 0)
                env.close();
        }
        env.close();

        auto const parent = env.app().getLedgerMaster().getClosedLedger();
        std::vector<std::shared_ptr<STTx const>> txs;
        txs.reserve(N);
        for (int i = 0; i < N; ++i)
            txs.push_back(env.jt(pay(senders[i], receivers[i], XRP(5))).stx);

        // Apply all N txs into an OpenView once.
        auto const closeTime =
            parent->info().closeTime + std::chrono::seconds{4};
        auto builtRef = std::make_shared<Ledger>(*parent, closeTime);
        OpenView accum(&*builtRef);
        for (auto const& tx : txs)
        {
            auto const r = apply(env.app(), accum, *tx, tapNONE, env.journal);
            BEAST_EXPECT(r.applied);
        }

        auto flushWithThreads = [&](std::size_t threads) {
            auto const prev = getDefaultParallelTxThreads();
            setDefaultParallelTxThreads(threads);
            auto l = std::make_shared<Ledger>(*parent, closeTime);
            accum.apply(*l);
            l->updateSkipList();
            int const asf = l->stateMap().flushDirty(hotACCOUNT_NODE);
            int const tmf = l->txMap().flushDirty(hotTRANSACTION_NODE);
            l->unshare();
            l->setAccepted(closeTime, parent->info().closeTimeResolution, true);
            setDefaultParallelTxThreads(prev);
            return std::make_tuple(
                asf,
                tmf,
                l->info().accountHash,
                l->info().txHash,
                l->info().hash);
        };

        auto const [asfSeq, tmfSeq, acctSeq, txSeq, hashSeq] =
            flushWithThreads(0);
        auto const [asfPar, tmfPar, acctPar, txPar, hashPar] =
            flushWithThreads(8);

        BEAST_EXPECT(asfSeq > 0);
        BEAST_EXPECT(tmfSeq > 0);
        BEAST_EXPECT(asfSeq == asfPar);
        BEAST_EXPECT(tmfSeq == tmfPar);
        BEAST_EXPECT(acctSeq == acctPar);
        BEAST_EXPECT(txSeq == txPar);
        BEAST_EXPECT(hashSeq == hashPar);
    }

    void
    testPrecomputedPreflightEmittedNotReused()
    {
        testcase(
            "Opt 2 regression: precomputed preflight is not reused for "
            "sfEmitDetails txns (SF_EMITTED may change before the lock)");
        using namespace jtx;

        // A emits a Payment from alice's emit hook.
        Env envA{*this};
        Env envB{*this};
        Account const alice{"pfe_alice"}, bob{"pfe_bob"};
        envA.fund(XRP(10000), alice, bob);
        envA.close();
        envA(
            hook(alice, {{hso(emit_tx_wasm)}}, 0),
            fee(XRP(1)),
            ter(tesSUCCESS));
        envA.close();
        // Fund alice (and bob) in B as well, so TxQ::apply does not return
        // early on a missing source account before reaching the
        // precomputed-preflight reuse check.
        envB.fund(XRP(10000), alice, bob);
        envB.close();

        auto jv = pay(alice, bob, XRP(1));
        jv.removeMember(jss::Account);
        jv.removeMember(jss::Fee);
        jv[jss::Sequence] = 0;
        jv[jss::SigningPubKey] = "";
        STParsedJSONObject parsed("tx", jv);
        BEAST_EXPECT(parsed.object);
        if (!parsed.object)
            return;
        Serializer s;
        parsed.object->add(s);
        envA(
            invoke::invoke(alice),
            invoke::blob(strHex(s.slice())),
            fee(XRP(1)),
            ter(tesSUCCESS));
        envA.close();

        std::shared_ptr<SLE const> entry;
        for (auto const& sle :
             envA.app().getLedgerMaster().getClosedLedger()->sles)
            if (sle->getType() == ltEMITTED_TXN)
                entry = sle;
        BEAST_EXPECT(entry);
        if (!entry)
            return;
        auto const& et = const_cast<SLE&>(*entry)
                             .getField(sfEmittedTxn)
                             .downcast<STObject>();
        Serializer es;
        et.add(es);
        SerialIter sit(es.slice());
        auto const tx = std::make_shared<STTx const>(sit);
        BEAST_EXPECT(tx->isFieldPresent(sfEmitDetails));
        auto const id = tx->getTransactionID();

        // B has not yet marked the txn emitted: preflight rejects it.
        auto& routerB = envB.app().getHashRouter();
        BEAST_EXPECT(!(routerB.getFlags(id) & SF_EMITTED));
        auto const snap = envB.app().openLedger().current();
        auto const pfBefore =
            preflight(envB.app(), snap->rules(), *tx, tapNONE, envB.journal);
        BEAST_EXPECT(!isTesSuccess(pfBefore.ter));
        BEAST_EXPECT(envB.le(alice));

        // Control: without a precomputed result, once SF_EMITTED is set the
        // same txn preflights successfully.
        routerB.setFlags(id, SF_EMITTED);
        auto const pfAfter =
            preflight(envB.app(), snap->rules(), *tx, tapNONE, envB.journal);
        BEAST_EXPECT(isTesSuccess(pfAfter.ter));

        // Reusing the stale precomputed result must not reject the txn:
        // TxQ::apply has to re-run preflight for sfEmitDetails txns.
        ApplyResult res{telFAILED_PROCESSING, false};
        envB.app().openLedger().modify([&](OpenView& view, beast::Journal j) {
            res = envB.app().getTxQ().apply(
                envB.app(), view, tx, tapNONE, j, &pfBefore);
            return res.applied;
        });
        BEAST_EXPECT(res.ter != pfBefore.ter);
    }

    // Hook (from the PR #1002 review repro) that emits the Payment stored in
    // its hook parameter "b", rewritten to come from the hook account. It is
    // installed to fire on URITokenBuy only, so the triggering buy is sent by
    // the buyer and does not name the hook (token owner) account: pre-grouping
    // therefore cannot see that the buy and the tx it emits are dependent.
    static constexpr char const* kReviewEmitHookHex =
        "0061736D0100000001250660027F7F017F60047F7F7F7F017E60037F7F7E017E60017F"
        "017E6000017E60027F7F017E02A0010A03656E76025F67000003656E760A686F6F6B5F"
        "706172616D000103656E7608726F6C6C6261636B000203656E760C6574786E5F726573"
        "65727665000303656E760A6C65646765725F736571000403656E760C686F6F6B5F6163"
        "636F756E74000503656E760C6574786E5F64657461696C73000503656E760D6574786E"
        "5F6665655F62617365000503656E7604656D6974000103656E76066163636570740002"
        "0302010305030100020627067F01419090040B7F004181100B7F004180080B7F004190"
        "90040B7F004180080B7F004180080B07080104686F6F6B000A0AC9840001C584000301"
        "7F027E047F23808080800041306B2201248080808000410141011080808080001A2001"
        "41E2003A002F0240024041808880800041E8072001412F6A4101108180808000220242"
        "00550D0041E88F808000410942D80010828080800021020C010B41011083808080001A"
        "10848080800021032002A72204418C888080006A4181293B000020044186888080006A"
        "41A0363B000020044180888080006A41A0343B000020044188888080006A2003A72205"
        "41056A22064118742006410874418080FC07717220064108764180FE03712006411876"
        "727236020020044182888080006A200541016A22064118742006410874418080FC0771"
        "7220064108764180FE0371200641187672723602002004418E888080006A4114108580"
        "8080001A200441A2888080006A41F4001086808080001A20044198898080006A220641"
        "0036000020044196898080006A41E880013B00002004419B898080006A220541003600"
        "002004419E898080006A4180888080002004419F016A220710878080800022023C0000"
        "2004419D898080006A20024208883C00002004419C898080006A20024210883C000020"
        "0520024218883C00002004419A898080006A20024220883C000020044199898080006A"
        "20024228883C0000200620024230883C000020044197898080006A2002423888A7413F"
        "7141C000723A00000240200141204180888080002007108880808000427F550D0041F1"
        "8F808000410D42DD0010828080800021020C010B41FE8F808000410342DE0010898080"
        "800021020B200141306A24808080800020020B0B8F0802004180080BE8070000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000000000000000000000000000000000000000000"
        "0000000000000000000000000000000041E80F0B196E6F20706172616D00456D697420"
        "6661696C65642E006F6B00";

    // Build an emitted Payment (owner -> sink) plus the URITokenBuy by buyer
    // whose hook (on the token owner) emits it, without leaving SF_EMITTED
    // set in env's HashRouter.
    struct EmitPair
    {
        std::shared_ptr<STTx const> emitter;
        std::shared_ptr<STTx const> emitted;
    };

    std::optional<EmitPair>
    makeEmitPair(
        jtx::Env& env,
        jtx::Account const& buyer,
        std::string const& tokenId,
        std::shared_ptr<Ledger const> const& parent)
    {
        using namespace jtx;
        auto const emitter = env.jt(uritoken::buy(buyer, tokenId),
                                    uritoken::amt(XRP(10)),
                                    fee(XRP(1)))
                                 .stx;

        auto built = std::make_shared<Ledger>(
            *parent,
            parent->info().closeTime + parent->info().closeTimeResolution);
        OpenView v(&*built);
        std::vector<uint256> ids;
        v.setEmittedTxSink(&ids);  // keeps the router clean
        auto const r = applyTransaction(
            env.app(),
            v,
            *emitter,
            false,
            tapNONE,
            beast::Journal{beast::Journal::getNullSink()});
        v.setEmittedTxSink(nullptr);
        if (r != ApplyTransactionResult::Success || ids.size() != 1)
            return std::nullopt;
        auto const sle = v.read(keylet::emittedTxn(ids[0]));
        if (!sle)
            return std::nullopt;
        Serializer whole;
        sle->add(whole);
        SerialIter wi(whole.slice());
        SLE again(wi, sle->key());
        Serializer es;
        again.getField(sfEmittedTxn).downcast<STObject>().add(es);
        SerialIter sit(es.slice());
        auto const emitted = std::make_shared<STTx const>(sit);
        if (!emitted->isFieldPresent(sfEmitDetails))
            return std::nullopt;
        if (env.app().getHashRouter().getFlags(emitted->getTransactionID()) &
            SF_EMITTED)
            return std::nullopt;
        return EmitPair{emitter, emitted};
    }

    void
    testSameWaveEmittedTxBarrier()
    {
        testcase(
            "Review: emitted tx (sfEmitDetails) is a serial barrier and is "
            "never dropped when its emitter is in the same wave");
        using namespace jtx;

        struct Run
        {
            std::shared_ptr<Ledger const> parent;
            std::shared_ptr<Ledger> ledger;
            std::set<TxID> failed;
            ParallelExecStats stats;
            uint256 emitterId;
            uint256 emittedId;
            bool emitterFirst = false;
            bool routerClean = false;
        };

        constexpr int kPairs = 12;
        constexpr int kFill = 40;

        // Each run gets its own freshly built, identically configured
        // application so no run observes HashRouter flags left by another.
        auto doRun = [&](std::size_t threads,
                         bool openLedger,
                         bool shadowVerify = false) -> Run {
            Run out;
            Env env{*this};
            Account const sink{"swe_sink"};
            env.fund(XRP(10000), sink);
            std::vector<Account> owners, buyers, fa, fb;
            for (int i = 0; i < kPairs; ++i)
            {
                owners.emplace_back("swe_o_" + std::to_string(i));
                buyers.emplace_back("swe_b_" + std::to_string(i));
                env.fund(XRP(10000), owners.back(), buyers.back());
            }
            for (int i = 0; i < kFill; ++i)
            {
                fa.emplace_back("swe_fa_" + std::to_string(i));
                fb.emplace_back("swe_fb_" + std::to_string(i));
                env.fund(XRP(10000), fa.back(), fb.back());
                if (i % 20 == 0)
                    env.close();
            }
            env.close();
            for (int i = 0; i < kPairs; ++i)
            {
                auto jv = pay(owners[i], sink, XRP(1));
                jv.removeMember(jss::Account);
                jv.removeMember(jss::Fee);
                jv[jss::Sequence] = 0;
                jv[jss::SigningPubKey] = "";
                STParsedJSONObject parsed("tx", jv);
                if (!parsed.object)
                    continue;
                Serializer ser;
                parsed.object->add(ser);

                auto h = hso(std::string(kReviewEmitHookHex));
                // Fire on URITokenBuy (47) only; bit 22 is SetHook, which is
                // active high.
                uint256 on = ~uint256{};
                on.data()[31 - 47 / 8] &= ~(1 << (47 % 8));
                on.data()[31 - 22 / 8] &= ~(1 << (22 % 8));
                h[jss::HookOn] = to_string(on);
                Json::Value prm;
                prm["HookParameter"]["HookParameterName"] = "62";
                prm["HookParameter"]["HookParameterValue"] =
                    strHex(ser.slice());
                h["HookParameters"] = Json::arrayValue;
                h["HookParameters"].append(prm);
                env(hook(owners[i], {{h}}, 0), fee(XRP(100)), ter(tesSUCCESS));
                env(uritoken::mint(owners[i], "u"), ter(tesSUCCESS));
                env(uritoken::sell(
                        owners[i], strHex(uritoken::tokenid(owners[i], "u"))),
                    uritoken::amt(XRP(10)),
                    ter(tesSUCCESS));
                env.close();
            }
            out.parent = env.app().getLedgerMaster().getClosedLedger();

            std::vector<std::shared_ptr<STTx const>> filler;
            for (int i = 0; i < kFill; ++i)
                filler.push_back(env.jt(pay(fa[i], fb[i], XRP(1))).stx);

            auto order =
                [&](std::vector<std::shared_ptr<STTx const>> const& txs) {
                    CanonicalTXSet set(out.parent->info().hash);
                    for (auto const& t : txs)
                        set.insert(t);
                    std::vector<uint256> ids;
                    for (auto const& it : set)
                        ids.push_back(it.first.getTXID());
                    return ids;
                };

            std::vector<std::shared_ptr<STTx const>> chosen;
            for (int i = 0; i < kPairs && chosen.empty(); ++i)
            {
                auto const p = makeEmitPair(
                    env,
                    buyers[i],
                    strHex(uritoken::tokenid(owners[i], "u")),
                    out.parent);
                if (!p)
                    continue;
                auto txs = filler;
                txs.push_back(p->emitter);
                txs.push_back(p->emitted);
                auto const ord = order(txs);
                auto const ia = std::find(
                                    ord.begin(),
                                    ord.end(),
                                    p->emitter->getTransactionID()) -
                    ord.begin();
                auto const ie = std::find(
                                    ord.begin(),
                                    ord.end(),
                                    p->emitted->getTransactionID()) -
                    ord.begin();
                if (ia < ie)
                {
                    chosen = std::move(txs);
                    out.emitterId = p->emitter->getTransactionID();
                    out.emittedId = p->emitted->getTransactionID();
                    out.emitterFirst = true;
                }
            }
            if (chosen.empty())
                return out;

            out.routerClean = !(
                env.app().getHashRouter().getFlags(out.emittedId) & SF_EMITTED);

            if (!openLedger)
            {
                CanonicalTXSet set(out.parent->info().hash);
                for (auto const& t : chosen)
                    set.insert(t);
                ParallelExecConfig cfg;
                cfg.numThreads = threads;
                cfg.forceParallel = true;
                cfg.shadowVerify = shadowVerify;
                out.ledger = buildLedger(
                    out.parent,
                    out.parent->info().closeTime +
                        out.parent->info().closeTimeResolution,
                    true,
                    out.parent->info().closeTimeResolution,
                    env.app(),
                    set,
                    out.failed,
                    beast::Journal{beast::Journal::getNullSink()},
                    cfg,
                    &out.stats);
            }
            else
            {
                out.ledger = std::make_shared<Ledger>(
                    *out.parent,
                    out.parent->info().closeTime +
                        out.parent->info().closeTimeResolution);
                OpenView v(&*out.ledger);
                CanonicalTXSet set(out.parent->info().hash);
                for (auto const& t : chosen)
                    set.insert(t);
                std::vector<std::shared_ptr<STTx const>> ordered;
                for (auto const& it : set)
                    ordered.push_back(it.second);
                ParallelExecConfig cfg;
                cfg.numThreads = threads;
                cfg.forceParallel = true;
                applyOpenLedgerTxsParallel(
                    env.app(),
                    v,
                    ordered,
                    false,
                    tapNONE,
                    beast::Journal{beast::Journal::getNullSink()},
                    cfg,
                    &out.stats);
                v.apply(*out.ledger);
            }
            return out;
        };

        for (bool const openLedger : {false, true})
        {
            auto const serial = doRun(0, openLedger);
            BEAST_EXPECT(serial.emitterFirst);
            if (!serial.emitterFirst || !serial.ledger)
                continue;
            BEAST_EXPECT(serial.routerClean);
            BEAST_EXPECT(serial.ledger->txExists(serial.emitterId));
            BEAST_EXPECT(serial.ledger->txExists(serial.emittedId));

            for (std::size_t const threads : {std::size_t{4}, std::size_t{8}})
            {
                auto const par = doRun(threads, openLedger);
                BEAST_EXPECT(par.emitterFirst);
                if (!par.ledger)
                    continue;
                BEAST_EXPECT(par.routerClean);
                BEAST_EXPECT(
                    par.parent->info().hash == serial.parent->info().hash);
                BEAST_EXPECT(par.stats.waves > 0);
                BEAST_EXPECT(par.stats.speculativeCommits > 0);
                BEAST_EXPECT(par.stats.serialBarriers > 0);
                BEAST_EXPECT(par.ledger->txExists(par.emitterId));
                // The emitted tx must be applied exactly as in serial.
                BEAST_EXPECT(par.ledger->txExists(par.emittedId));
                // Compare computed SHAMap roots (header roots are only filled
                // in by setImmutable()).
                BEAST_EXPECT(
                    par.ledger->stateMap().getHash() ==
                    serial.ledger->stateMap().getHash());
                if (!openLedger)
                {
                    // Closed ledgers carry final TransactionIndex values in
                    // metadata, so the tx tree must match too. Open-ledger
                    // speculative commits keep provisional metadata
                    // (TransactionIndex 0) while serial open-ledger apply
                    // records indexes, so only the state root is compared
                    // for the open-ledger runs.
                    BEAST_EXPECT(
                        par.ledger->txMap().getHash() ==
                        serial.ledger->txMap().getHash());
                    BEAST_EXPECT(
                        par.ledger->info().hash == serial.ledger->info().hash);
                    BEAST_EXPECT(par.failed.count(TxID{par.emittedId}) == 0);
                }
            }
        }

        // shadowVerify: the sequential baseline must observe its own
        // SF_EMITTED flags (via the HashRouter overlay) so an emitted tx whose
        // emitter is in the same ledger succeeds in the baseline exactly as in
        // the parallel run, without a false shadow mismatch. The baseline must
        // also leave HashRouter clean.
        {
            auto const serial = doRun(0, false);
            BEAST_EXPECT(serial.emitterFirst);
            for (std::size_t const threads : {std::size_t{4}, std::size_t{8}})
            {
                auto const par = doRun(threads, false, /*shadowVerify=*/true);
                BEAST_EXPECT(par.emitterFirst);
                if (!par.ledger || !serial.ledger)
                    continue;
                BEAST_EXPECT(par.stats.shadowChecks == 1);
                BEAST_EXPECT(par.stats.shadowMismatches == 0);
                BEAST_EXPECT(par.ledger->txExists(par.emittedId));
                BEAST_EXPECT(par.failed.count(TxID{par.emittedId}) == 0);
                BEAST_EXPECT(
                    par.ledger->info().hash == serial.ledger->info().hash);
            }
        }
    }

    void
    testMalformedSameIssueOffer()
    {
        testcase(
            "Review: malformed same-issue (XAH for XAH) offer does not abort "
            "pre-group key extraction and matches serial");
        using namespace jtx;
        Env env{*this};
        constexpr int N = 40;
        std::vector<Account> fa, fb;
        for (int i = 0; i < N; ++i)
        {
            fa.emplace_back("mso_a_" + std::to_string(i));
            fb.emplace_back("mso_b_" + std::to_string(i));
            env.fund(XRP(10000), fa.back(), fb.back());
        }
        env.close();
        auto const parent = env.app().getLedgerMaster().getClosedLedger();

        auto const bad = env.jt(offer(fa[0], XRP(1), XRP(2))).stx;
        BEAST_EXPECT(bad != nullptr);
        if (!bad)
            return;

        // Direct pre-group extraction must not trip getBookBase()'s
        // isConsistent() assertion.
        std::vector<uint256> keys;
        extractTxPreGroupKeys(*bad, keys);
        BEAST_EXPECT(!keys.empty());
        BEAST_EXPECT(
            std::find(
                keys.begin(), keys.end(), keylet::account(fa[0].id()).key) !=
            keys.end());

        std::vector<std::shared_ptr<STTx const>> txs;
        for (int i = 1; i < N; ++i)
            txs.push_back(env.jt(pay(fa[i], fb[i], XRP(1))).stx);
        txs.push_back(bad);

        verifyBitForBit(env, parent, txs, {1, 4, 8, 16}, true);

        // Open-ledger batch path also pre-groups before preflight.
        auto runOpen = [&](std::size_t threads) {
            auto l = std::make_shared<Ledger>(
                *parent,
                parent->info().closeTime + parent->info().closeTimeResolution);
            OpenView v(&*l);
            ParallelExecConfig cfg;
            cfg.numThreads = threads;
            cfg.forceParallel = true;
            auto const outcomes = applyOpenLedgerTxsParallel(
                env.app(), v, txs, false, tapNONE, env.journal, cfg, nullptr);
            v.apply(*l);
            // Compare the actual state SHAMap root; the header accountHash is
            // not computed until the ledger is finalized.
            return std::make_pair(l->stateMap().getHash(), outcomes);
        };
        auto const [ahSeq, outSeq] = runOpen(0);
        for (std::size_t const threads : {std::size_t{4}, std::size_t{8}})
        {
            auto const [ahPar, outPar] = runOpen(threads);
            BEAST_EXPECT(ahPar == ahSeq);
            BEAST_EXPECT(outPar == outSeq);
        }
        BEAST_EXPECT(outSeq.back() == OpenLedgerApplyResult::failure);
    }

    void
    testParallelTxThreadsConfig()
    {
        testcase("Review: [parallel_tx_threads] operator config knob");
        using namespace jtx;

        auto parse = [](std::optional<std::string> const& value) {
            Config c;
            std::string s = "[server]\nport_rpc\nport_peer\n";
            if (value)
                s += "\n[parallel_tx_threads]\n" + *value + "\n";
            c.loadFromString(s);
            return c.PARALLEL_TX_THREADS;
        };

        BEAST_EXPECT(!parse(std::nullopt).has_value());
        BEAST_EXPECT(parse(std::string("0")) == std::optional<int>{0});
        BEAST_EXPECT(parse(std::string("1")) == std::optional<int>{1});
        BEAST_EXPECT(parse(std::string("6")) == std::optional<int>{6});
        for (auto const* bad : {"-1", "1025", "abc"})
        {
            bool threw = false;
            try
            {
                parse(std::string(bad));
            }
            catch (std::exception const&)
            {
                threw = true;
            }
            BEAST_EXPECT(threw);
        }

        auto const saved = getDefaultParallelTxThreads();
        struct Restore
        {
            std::size_t saved;
            ~Restore()
            {
                setDefaultParallelTxThreads(saved);
            }
        } const restore{saved};

        auto const hw = std::thread::hardware_concurrency();
        std::size_t const autoThreads =
            hw > 1 ? std::min<std::size_t>(hw, 8) : std::size_t{0};

        auto appThreads = [&](std::optional<std::string> const& value,
                              std::size_t preset) {
            setDefaultParallelTxThreads(preset);
            auto cfg = envconfig([&](std::unique_ptr<Config> c) {
                if (value)
                    c->PARALLEL_TX_THREADS = std::stoi(*value);
                return c;
            });
            Env env{*this, std::move(cfg)};
            return getDefaultParallelTxThreads();
        };

        // Omitted: auto-detected default is kept (startup does not override).
        BEAST_EXPECT(appThreads(std::nullopt, autoThreads) == autoThreads);
        // 0 or 1 disables parallel execution (serial).
        BEAST_EXPECT(appThreads(std::string("0"), autoThreads) == 0);
        BEAST_EXPECT(appThreads(std::string("1"), autoThreads) == 0);
        // Explicit N > 1 is respected.
        BEAST_EXPECT(appThreads(std::string("3"), 0) == 3);
        BEAST_EXPECT(appThreads(std::string("12"), 0) == 12);
    }

    void
    testOpenViewCopyPreservesSameLedgerBase()
    {
        testcase("Review: OpenView copy constructor preserves sameLedgerBase_");
        using namespace jtx;
        Env env{*this};
        Account const a{"ovc_a"}, b{"ovc_b"}, c{"ovc_c"};
        env.fund(XRP(10000), a, b, c);
        env.close();

        env(pay(a, b, XRP(1)));
        env(pay(b, c, XRP(1)));
        auto const open = env.app().openLedger().current();
        BEAST_EXPECT(open->txCount() == 2);

        OpenView overlay(same_ledger_overlay, *open);
        BEAST_EXPECT(overlay.txCount() == 2);
        OpenView copied(overlay);
        BEAST_EXPECT(copied.txCount() == overlay.txCount());
        BEAST_EXPECT(copied.txCount() == 2);

        OpenView plain(&*open);
        OpenView plainCopy(plain);
        BEAST_EXPECT(plainCopy.txCount() == 0);
    }

    void
    testSuccRangeConflicts()
    {
        testcase(
            "Review: succ() range conflicts are detected without pre-group "
            "help (cross-currency payments vs new offers)");
        using namespace jtx;
        Env env{*this};
        Account const gw{"src_gw"};
        auto const USD = gw["USD"];
        env.fund(XRP(100000), gw);

        // Distinct senders/receivers per payment so the payments do not
        // collide with each other or with the offers on account keys.
        constexpr int kOffers = 6;
        std::vector<Account> makers, buyers, sellers;
        for (int i = 0; i < kOffers; ++i)
        {
            makers.emplace_back("src_m_" + std::to_string(i));
            buyers.emplace_back("src_p_" + std::to_string(i));
            sellers.emplace_back("src_q_" + std::to_string(i));
            env.fund(XRP(100000), makers.back(), buyers.back(), sellers.back());
            env.trust(
                USD(100000), makers.back(), buyers.back(), sellers.back());
            env(pay(gw, makers.back(), USD(1000)));
            env(pay(gw, sellers.back(), USD(10000)));
        }
        env.close();
        auto const parent = env.app().getLedgerMaster().getClosedLedger();

        // Payments that buy USD from bob by spending XAH walk the XAH/USD
        // book with succ(); the makers add offers to that same book. The
        // payments' pre-group keys (accounts, trust lines) do not include the
        // book base, so only succRanges() can catch the dependency.
        std::vector<std::shared_ptr<STTx const>> txs;
        for (int i = 0; i < kOffers; ++i)
        {
            txs.push_back(
                env.jt(offer(makers[i], XRP(20 + i), USD(10)), fee(XRP(1)))
                    .stx);
            txs.push_back(env.jt(pay(buyers[i], sellers[i], USD(5)),
                                 sendmax(XRP(100)),
                                 paths(xrpIssue()),
                                 fee(XRP(1)))
                              .stx);
        }

        auto const seq = runBuild(env, parent, txs, 0);
        std::size_t maxConflicts = 0;
        for (std::size_t const threads : {std::size_t{4}, std::size_t{8}})
        {
            auto const par = runBuild(env, parent, txs, threads, true);
            BEAST_EXPECT(par.ledger->info().hash == seq.ledger->info().hash);
            BEAST_EXPECT(
                par.ledger->info().accountHash ==
                seq.ledger->info().accountHash);
            BEAST_EXPECT(par.failed == seq.failed);
            maxConflicts = std::max(maxConflicts, par.stats.conflicts);
            log << "succ-range threads=" << threads
                << " waves=" << par.stats.waves
                << " specCommits=" << par.stats.speculativeCommits
                << " conflicts=" << par.stats.conflicts
                << " preGroupDeferrals=" << par.stats.preGroupDeferrals
                << std::endl;
        }
        BEAST_EXPECT(maxConflicts > 0);
    }

    void
    testCircuitBreakerTrips()
    {
        testcase(
            "Review: abort-rate circuit breaker trips on hidden emitted-dir "
            "conflicts and remaining txs match serial");
        using namespace jtx;
        Env env{*this};

        // Independent hook accounts, each emitting one tx. Their pre-group
        // keys are disjoint, but every emit writes the global emitted
        // directory, so all but the first speculated emit in a wave conflict
        // at runtime and the abort-rate breaker trips.
        constexpr int kEmitters = 40;
        std::vector<Account> emitters;
        Account const dest{"cbt_dest"};
        env.fund(XRP(10000), dest);
        for (int i = 0; i < kEmitters; ++i)
        {
            emitters.emplace_back("cbt_e_" + std::to_string(i));
            env.fund(XRP(10000), emitters.back());
            env(hook(emitters.back(), {{hso(emit_tx_wasm)}}, 0),
                fee(XRP(1)),
                ter(tesSUCCESS));
        }
        env.close();
        auto const parent = env.app().getLedgerMaster().getClosedLedger();

        auto makeEmitBlob = [&](Account const& src, Account const& dst) {
            auto jv = pay(src, dst, XRP(1));
            jv.removeMember(jss::Account);
            jv.removeMember(jss::Fee);
            jv[jss::Sequence] = 0;
            jv[jss::SigningPubKey] = "";
            STParsedJSONObject parsed("tx", jv);
            Serializer ser;
            parsed.object->add(ser);
            return strHex(ser.slice());
        };

        std::vector<std::shared_ptr<STTx const>> txs;
        for (int i = 0; i < kEmitters; ++i)
            txs.push_back(env.jt(invoke::invoke(emitters[i]),
                                 invoke::blob(makeEmitBlob(emitters[i], dest)),
                                 fee(XRP(1)))
                              .stx);

        auto const seq = runBuild(env, parent, txs, 0);
        std::size_t trips = 0;
        for (std::size_t const threads : {std::size_t{4}, std::size_t{8}})
        {
            auto const par = runBuild(env, parent, txs, threads, true);
            BEAST_EXPECT(par.ledger->info().hash == seq.ledger->info().hash);
            BEAST_EXPECT(
                par.ledger->info().accountHash ==
                seq.ledger->info().accountHash);
            trips += par.stats.circuitBreakerTrips;
            log << "breaker threads=" << threads << " waves=" << par.stats.waves
                << " specCommits=" << par.stats.speculativeCommits
                << " conflicts=" << par.stats.conflicts
                << " preGroupDeferrals=" << par.stats.preGroupDeferrals
                << " breaker=" << par.stats.circuitBreakerTrips
                << " fallback=" << par.stats.serialFallbackTxs << std::endl;
        }
        BEAST_EXPECT(trips > 0);
    }

    void
    testSHAMapBackedParallelFlushStoreParity()
    {
        testcase(
            "Review: backed-NodeStore SHAMap parallel flush stores nodes "
            "(serial vs parallel parity)");
        using namespace jtx;

        constexpr int N = 300;

        struct FlushResult
        {
            int asf = 0;
            int tmf = 0;
            uint256 accountHash;
            uint256 txHash;
            uint256 ledgerHash;
            bool stateRootStored = false;
            bool txRootStored = false;
            uint256 parentHash;
        };

        // Each run gets its own Env with its own memory NodeStore, populated
        // identically, so the parallel flush's root fetches and persistence
        // checks read from a database that the serial flush never wrote to.
        auto runIsolated = [&](std::size_t threads) {
            auto cfg = envconfig([](std::unique_ptr<Config> c) {
                c->section(ConfigSection::nodeDatabase()).set("type", "memory");
                return c;
            });
            Env env{*this, std::move(cfg)};
            BEAST_EXPECT(!env.app().config().nullBackend());

            std::vector<Account> senders, receivers;
            for (int i = 0; i < N; ++i)
            {
                senders.emplace_back("bk_s_" + std::to_string(i));
                receivers.emplace_back("bk_r_" + std::to_string(i));
                env.fund(XRP(1000), senders.back(), receivers.back());
                if ((i + 1) % 50 == 0)
                    env.close();
            }
            env.close();
            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            std::vector<std::shared_ptr<STTx const>> txs;
            for (int i = 0; i < N; ++i)
                txs.push_back(
                    env.jt(pay(senders[i], receivers[i], XRP(5))).stx);

            auto const closeTime =
                parent->info().closeTime + std::chrono::seconds{4};
            auto builtRef = std::make_shared<Ledger>(*parent, closeTime);
            OpenView accum(&*builtRef);
            for (auto const& tx : txs)
            {
                auto const r =
                    apply(env.app(), accum, *tx, tapNONE, env.journal);
                BEAST_EXPECT(r.applied);
            }

            auto const prev = getDefaultParallelTxThreads();
            setDefaultParallelTxThreads(threads);
            auto l = std::make_shared<Ledger>(*parent, closeTime);
            accum.apply(*l);
            l->updateSkipList();
            int const asf = l->stateMap().flushDirty(hotACCOUNT_NODE);
            int const tmf = l->txMap().flushDirty(hotTRANSACTION_NODE);
            l->unshare();
            l->setAccepted(closeTime, parent->info().closeTimeResolution, true);
            setDefaultParallelTxThreads(prev);

            // Root and ledger object must be present in this run's own
            // NodeStore.
            auto& db = env.app().getNodeStore();
            auto const stateRoot = db.fetchNodeObject(
                l->stateMap().getHash().as_uint256(), l->seq());
            auto const txRoot =
                db.fetchNodeObject(l->txMap().getHash().as_uint256(), l->seq());

            FlushResult out;
            out.asf = asf;
            out.tmf = tmf;
            out.accountHash = l->info().accountHash;
            out.txHash = l->info().txHash;
            out.ledgerHash = l->info().hash;
            out.stateRootStored = stateRoot != nullptr;
            out.txRootStored = txRoot != nullptr;
            out.parentHash = parent->info().hash;
            return out;
        };

        auto const s = runIsolated(0);
        auto const p = runIsolated(8);
        BEAST_EXPECT(s.parentHash == p.parentHash);
        BEAST_EXPECT(s.asf > 0);
        BEAST_EXPECT(s.tmf > 0);
        BEAST_EXPECT(p.asf > 0);
        BEAST_EXPECT(p.tmf > 0);
        BEAST_EXPECT(s.asf == p.asf);
        BEAST_EXPECT(s.tmf == p.tmf);
        BEAST_EXPECT(s.accountHash == p.accountHash);
        BEAST_EXPECT(s.txHash == p.txHash);
        BEAST_EXPECT(s.ledgerHash == p.ledgerHash);
        BEAST_EXPECT(s.stateRootStored);
        BEAST_EXPECT(s.txRootStored);
        BEAST_EXPECT(p.stateRootStored);
        BEAST_EXPECT(p.txRootStored);
        log << "backed flush stored stateRoot seq=" << s.stateRootStored
            << " par=" << p.stateRootStored << std::endl;
    }
};

BEAST_DEFINE_TESTSUITE(ParallelTxExecution, app, ripple);

//------------------------------------------------------------------------------
// Manual Release (-O3 -DNDEBUG) Benchmark Suite
// Run with: ./rippled --unittest=ripple.app.ParallelTxBenchmark
//------------------------------------------------------------------------------
class ParallelTxBenchmark_test : public beast::unit_test::suite
{
    void
    benchWorkload(
        std::string const& name,
        jtx::Env& env,
        std::shared_ptr<Ledger const> const& parent,
        std::vector<std::shared_ptr<STTx const>> const& txs,
        int iterations)
    {
        std::vector<std::size_t> const configs = {0, 1, 4, 8, 16};

        // Warmup & capture reference hash from sequential baseline.
        auto const ref = runApplyOnly(env, parent, txs, 0);
        auto const refHash = ref.ledger->info().hash;
        auto const refTxHash = ref.ledger->info().txHash;
        auto const refAcctHash = ref.ledger->info().accountHash;

        // Warm up thread pools before timing.
        for (std::size_t const t : configs)
        {
            if (t > 0)
            {
                auto const w = runApplyOnly(env, parent, txs, t);
                BEAST_EXPECT(w.ledger->info().hash == refHash);
            }
        }

        std::cout << "\n=== Benchmark: " << name << " (" << txs.size()
                  << " txs, avg of " << iterations << " runs) ===\n";
        std::cout << std::left << std::setw(10) << "Mode" << std::right
                  << std::setw(12) << "Latency(ms)" << std::setw(14)
                  << "Throughput" << std::setw(10) << "Speedup" << std::setw(14)
                  << "ConflictRate" << std::setw(10) << "HashMatch" << "\n";

        double seqMs = 0.0;
        for (std::size_t const t : configs)
        {
            double totalMs = 0.0;
            double totalP1Ms = 0.0;
            double totalP2Ms = 0.0;
            std::size_t totalAttempts = 0;
            std::size_t totalConflicts = 0;
            bool allMatch = true;

            for (int it = 0; it < iterations; ++it)
            {
                auto const res = runApplyOnly(env, parent, txs, t);
                totalMs += res.elapsedMs;
                totalP1Ms += res.stats.phase1Ms;
                totalP2Ms += res.stats.phase2Ms;
                totalAttempts += res.stats.totalAttempts;
                totalConflicts += res.stats.conflicts;
                if (res.ledger->info().hash != refHash ||
                    res.ledger->info().txHash != refTxHash ||
                    res.ledger->info().accountHash != refAcctHash)
                    allMatch = false;
            }

            double const avgMs = totalMs / iterations;
            if (t == 0)
                seqMs = avgMs;

            double const tps = (txs.size() * 1000.0) / avgMs;
            double const speedup = seqMs / avgMs;
            double const conflictPct = totalAttempts > 0
                ? (100.0 * static_cast<double>(totalConflicts) /
                   static_cast<double>(totalAttempts))
                : 0.0;

            std::string const label =
                (t == 0) ? "seq(0T)" : (std::to_string(t) + "T");

            std::cout << std::left << std::setw(10) << label << std::right
                      << std::fixed << std::setprecision(2) << std::setw(12)
                      << avgMs << std::setw(11) << std::setprecision(0) << tps
                      << "/s" << std::setw(9) << std::setprecision(2) << speedup
                      << "x" << std::setw(13) << std::setprecision(1)
                      << conflictPct << "%" << std::setw(10)
                      << (allMatch ? "EXACT" : "MISMATCH")
                      << "  (p1=" << std::setprecision(1)
                      << (totalP1Ms / iterations)
                      << "ms p2=" << (totalP2Ms / iterations) << "ms)\n";

            BEAST_EXPECT(allMatch);
        }
    }

    void
    run() override
    {
        using namespace jtx;

        // 1. Independent workload: 800 disjoint XAH payments (1600 accounts)
        {
            testcase("Benchmark: Independent (800 disjoint payments)");
            Env env{*this};
            constexpr int N = 800;
            std::vector<Account> senders, receivers;
            senders.reserve(N);
            receivers.reserve(N);
            for (int i = 0; i < N; ++i)
            {
                senders.emplace_back("bi_s_" + std::to_string(i));
                receivers.emplace_back("bi_r_" + std::to_string(i));
                env.fund(XRP(1000), senders.back(), receivers.back());
                if ((i + 1) % 50 == 0)
                    env.close();
            }
            env.close();
            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            std::vector<std::shared_ptr<STTx const>> txs;
            txs.reserve(N);
            for (int i = 0; i < N; ++i)
                txs.push_back(
                    env.jt(pay(senders[i], receivers[i], XRP(5))).stx);

            benchWorkload(
                "Independent (disjoint XAH payments)", env, parent, txs, 5);
        }

        // 2. Mixed workload: ~70% independent (560) / ~30% conflicting (240)
        {
            testcase("Benchmark: Mixed (70% independent / 30% conflicting)");
            Env env{*this};
            constexpr int kIndep = 560;
            constexpr int kConf = 240;
            Account const hotA{"bm_hot_a"}, hotB{"bm_hot_b"};
            env.fund(XRP(100000), hotA, hotB);

            std::vector<Account> indS, indR, confS;
            indS.reserve(kIndep);
            indR.reserve(kIndep);
            confS.reserve(kConf);
            for (int i = 0; i < kIndep; ++i)
            {
                indS.emplace_back("bm_is_" + std::to_string(i));
                indR.emplace_back("bm_ir_" + std::to_string(i));
                env.fund(XRP(1000), indS.back(), indR.back());
                if ((i + 1) % 50 == 0)
                    env.close();
            }
            for (int i = 0; i < kConf; ++i)
            {
                confS.emplace_back("bm_cs_" + std::to_string(i));
                env.fund(XRP(1000), confS.back());
                if ((i + 1) % 100 == 0)
                    env.close();
            }
            env.close();
            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            std::vector<std::shared_ptr<STTx const>> txs;
            txs.reserve(kIndep + kConf);
            for (int i = 0; i < kIndep; ++i)
                txs.push_back(env.jt(pay(indS[i], indR[i], XRP(5))).stx);
            for (int i = 0; i < kConf; ++i)
                txs.push_back(
                    env.jt(pay(confS[i], (i % 2 == 0) ? hotA : hotB, XRP(5)))
                        .stx);

            benchWorkload(
                "Mixed (70% independent / 30% conflicting)",
                env,
                parent,
                txs,
                5);
        }

        // 3. High-contention workload: 400 txs targeting one hot account
        {
            testcase("Benchmark: High-contention (400 txs -> 1 hot account)");
            Env env{*this};
            constexpr int N = 400;
            Account const hot{"bh_hot"};
            env.fund(XRP(100000), hot);
            std::vector<Account> senders;
            senders.reserve(N);
            for (int i = 0; i < N; ++i)
            {
                senders.emplace_back("bh_s_" + std::to_string(i));
                env.fund(XRP(1000), senders.back());
                if ((i + 1) % 100 == 0)
                    env.close();
            }
            env.close();
            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            std::vector<std::shared_ptr<STTx const>> txs;
            txs.reserve(N);
            for (int i = 0; i < N; ++i)
                txs.push_back(env.jt(pay(senders[i], hot, XRP(5))).stx);

            benchWorkload(
                "High-contention (single hot account)", env, parent, txs, 5);
        }

        // 4. Benchmark Opt 1: TxQ::accept batch re-application (600 queued txs)
        {
            testcase(
                "Benchmark Opt 1: TxQ::accept batch re-application (600 queued "
                "txs)");
            std::vector<std::size_t> const threadCounts = {0, 4, 8, 16};
            std::cout
                << "\n=== Benchmark Opt 1: TxQ::accept (600 queued txs) ===\n";
            std::cout << std::left << std::setw(10) << "Mode" << std::right
                      << std::setw(14) << "AcceptMs" << std::setw(14)
                      << "Throughput" << std::setw(10) << "Speedup"
                      << std::setw(10) << "HashMatch" << "\n";

            uint256 refAcctHash{};
            double seqMs = 0.0;

            for (std::size_t const threads : threadCounts)
            {
                auto const prev = getDefaultParallelTxThreads();
                setDefaultParallelTxThreads(threads);

                Env env{*this, envconfig([](std::unique_ptr<Config> cfg) {
                            cfg->section("transaction_queue")
                                .set("minimum_txn_in_ledger_standalone", "50");
                            cfg->section("transaction_queue")
                                .set("target_txn_in_ledger", "50");
                            cfg->section("transaction_queue")
                                .set("ledgers_in_queue", "20");
                            return cfg;
                        })};

                constexpr int N = 600;
                std::vector<Account> senders, receivers;
                senders.reserve(N);
                receivers.reserve(N);
                for (int i = 0; i < N; ++i)
                {
                    senders.emplace_back("b1_s_" + std::to_string(i));
                    receivers.emplace_back("b1_r_" + std::to_string(i));
                    env.fund(
                        XRP(1000), noripple(senders.back(), receivers.back()));
                    if ((i + 1) % 20 == 0)
                        env.close();
                }
                env.close();

                // Fill open ledger to 51 (> 50) to escalate open_ledger_cost
                for (int i = 0; i < 51; ++i)
                    env(pay(senders[i], receivers[i], XRP(1)), fee(10));

                // Queue 600 disjoint payments
                for (int i = 0; i < N; ++i)
                    env(pay(senders[i], receivers[i], XRP(2)),
                        fee(20),
                        ter(terQUEUED));

                // Build a new closed ledger and time TxQ::accept directly
                auto const parent =
                    env.app().getLedgerMaster().getClosedLedger();
                OpenView nextOpen(
                    open_ledger, parent.get(), parent->rules(), parent);
                auto const t0 = std::chrono::steady_clock::now();
                env.app().getTxQ().accept(env.app(), nextOpen);
                auto const t1 = std::chrono::steady_clock::now();
                double const ms =
                    std::chrono::duration<double, std::milli>(t1 - t0).count();

                auto mat = std::make_shared<Ledger>(
                    *parent,
                    parent->info().closeTime + std::chrono::seconds{4});
                nextOpen.applyStateOnly(*mat);
                mat->setAccepted(
                    mat->info().closeTime,
                    parent->info().closeTimeResolution,
                    true);

                if (threads == 0)
                {
                    refAcctHash = mat->info().accountHash;
                    seqMs = ms;
                }
                bool const match = (mat->info().accountHash == refAcctHash);
                BEAST_EXPECT(match);

                std::string const label = (threads == 0)
                    ? "seq(0T)"
                    : (std::to_string(threads) + "T");
                double const tps =
                    (ms > 0.0) ? (nextOpen.txCount() * 1000.0 / ms) : 0.0;
                double const speedup = (ms > 0.0) ? (seqMs / ms) : 0.0;
                std::cout << std::left << std::setw(10) << label << std::right
                          << std::fixed << std::setprecision(2) << std::setw(14)
                          << ms << std::setprecision(0) << std::setw(12) << tps
                          << "/s" << std::setprecision(2) << std::setw(9)
                          << speedup << "x" << std::setw(10)
                          << (match ? "EXACT" : "MISMATCH")
                          << "  (applied=" << nextOpen.txCount() << ")\n";

                setDefaultParallelTxThreads(prev);
            }
        }

        // 5. Benchmark Opt 2: OpenLedger::modify unchanged overlay vs deep copy
        //    and precomputed PreflightResult vs inside-lock preflight
        {
            testcase("Benchmark Opt 2: OpenLedger::modify overlay & preflight");
            Env env{*this};
            constexpr int N = 600;
            std::vector<Account> senders, receivers;
            senders.reserve(N);
            receivers.reserve(N);
            for (int i = 0; i < N; ++i)
            {
                senders.emplace_back("b2_s_" + std::to_string(i));
                receivers.emplace_back("b2_r_" + std::to_string(i));
                env.fund(XRP(1000), senders.back(), receivers.back());
                if ((i + 1) % 50 == 0)
                    env.close();
            }
            env.close();

            for (int i = 0; i < N; ++i)
                env(pay(senders[i], receivers[i], XRP(1)));

            auto const cur = env.app().openLedger().current();
            constexpr int kIters = 200;

            auto const c0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kIters; ++i)
            {
                auto copy = std::make_shared<OpenView>(*cur);
                (void)copy->txCount();
            }
            auto const c1 = std::chrono::steady_clock::now();
            double const deepCopyMs =
                std::chrono::duration<double, std::milli>(c1 - c0).count();

            auto const o0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kIters; ++i)
            {
                env.app().openLedger().modify(
                    [](OpenView& view, beast::Journal) {
                        (void)view.txCount();
                        return false;
                    });
            }
            auto const o1 = std::chrono::steady_clock::now();
            double const overlayMs =
                std::chrono::duration<double, std::milli>(o1 - o0).count();

            std::cout << "\n=== Benchmark Opt 2: OpenLedger::modify unchanged ("
                      << N << " txs in open view, " << kIters << " calls) ===\n"
                      << "Old OpenView(*current_) deep copy: " << std::fixed
                      << std::setprecision(2) << deepCopyMs << " ms ("
                      << (deepCopyMs / kIters) << " ms/call)\n"
                      << "New same_ledger_overlay:           " << overlayMs
                      << " ms (" << (overlayMs / kIters) << " ms/call, "
                      << (deepCopyMs / std::max(overlayMs, 0.001))
                      << "x speedup)\n";
            BEAST_EXPECT(overlayMs < deepCopyMs);
        }

        // 6. Benchmark Opt 3: SHAMap::flushDirty + setImmutable (800 txs /
        //    1,600 modified state leaves)
        {
            testcase(
                "Benchmark Opt 3: SHAMap::flushDirty (800 txs / 1600 leaves)");
            Env env{*this};
            constexpr int N = 800;
            std::vector<Account> senders, receivers;
            senders.reserve(N);
            receivers.reserve(N);
            for (int i = 0; i < N; ++i)
            {
                senders.emplace_back("b3_s_" + std::to_string(i));
                receivers.emplace_back("b3_r_" + std::to_string(i));
                env.fund(XRP(1000), senders.back(), receivers.back());
                if ((i + 1) % 50 == 0)
                    env.close();
            }
            env.close();

            auto const parent = env.app().getLedgerMaster().getClosedLedger();
            auto const closeTime =
                parent->info().closeTime + std::chrono::seconds{4};
            auto builtRef = std::make_shared<Ledger>(*parent, closeTime);
            OpenView accum(&*builtRef);
            for (int i = 0; i < N; ++i)
            {
                auto const jt = env.jt(pay(senders[i], receivers[i], XRP(5)));
                auto const r =
                    apply(env.app(), accum, *jt.stx, tapNONE, env.journal);
                BEAST_EXPECT(r.applied);
            }

            std::cout
                << "\n=== Benchmark Opt 3: SHAMap::flushDirty + setImmutable ("
                << N << " txs, avg of 5 runs) ===\n";
            std::cout << std::left << std::setw(10) << "Mode" << std::right
                      << std::setw(14) << "FlushMs" << std::setw(10)
                      << "Speedup" << std::setw(10) << "HashMatch" << "\n";

            std::vector<std::size_t> const threadCounts = {0, 4, 8, 16};
            uint256 refHash{};
            double seqMs = 0.0;

            for (std::size_t const threads : threadCounts)
            {
                auto const prev = getDefaultParallelTxThreads();
                setDefaultParallelTxThreads(threads);
                double totalMs = 0.0;
                bool match = true;

                for (int it = 0; it < 5; ++it)
                {
                    auto l = std::make_shared<Ledger>(*parent, closeTime);
                    accum.apply(*l);
                    l->updateSkipList();
                    auto const t0 = std::chrono::steady_clock::now();
                    l->stateMap().flushDirty(hotACCOUNT_NODE);
                    l->txMap().flushDirty(hotTRANSACTION_NODE);
                    l->unshare();
                    l->setAccepted(
                        closeTime, parent->info().closeTimeResolution, true);
                    auto const t1 = std::chrono::steady_clock::now();
                    totalMs +=
                        std::chrono::duration<double, std::milli>(t1 - t0)
                            .count();
                    if (threads == 0 && it == 0)
                        refHash = l->info().hash;
                    if (l->info().hash != refHash)
                        match = false;
                }
                double const avgMs = totalMs / 5.0;
                if (threads == 0)
                    seqMs = avgMs;
                BEAST_EXPECT(match);
                std::string const label = (threads == 0)
                    ? "seq(0T)"
                    : (std::to_string(threads) + "T");
                std::cout << std::left << std::setw(10) << label << std::right
                          << std::fixed << std::setprecision(2) << std::setw(14)
                          << avgMs << std::setw(9) << (seqMs / avgMs) << "x"
                          << std::setw(10) << (match ? "EXACT" : "MISMATCH")
                          << "\n";

                setDefaultParallelTxThreads(prev);
            }
        }
    }
};

BEAST_DEFINE_TESTSUITE_MANUAL(ParallelTxBenchmark, app, ripple);

}  // namespace test
}  // namespace ripple
