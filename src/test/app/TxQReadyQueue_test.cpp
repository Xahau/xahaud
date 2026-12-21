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
#include <test/jtx/envconfig.h>
#include <test/jtx/ticket.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/ledger/ParallelTxExecutor.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/LoadFeeTrack.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/app/tx/apply.h>
#include <xrpl/protocol/jss.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ripple {
namespace test {

// Non-manual unit tests for the TxQ ready-head index (byReady_), the
// boost::unordered_node_map account table, the mutex release in
// TxQ::accept(), the incremental open-ledger fee cache, and the parallel
// wave path inside TxQ::accept().
class TxQReadyQueue_test : public beast::unit_test::suite
{
    static std::unique_ptr<Config>
    makeConfig(std::map<std::string, std::string> extraTxQ = {})
    {
        auto p = test::jtx::envconfig();
        auto& section = p->section("transaction_queue");
        section.set("ledgers_in_queue", "2");
        section.set("minimum_queue_size", "2");
        section.set("min_ledgers_to_compute_size_limit", "3");
        section.set("max_ledger_counts_to_store", "100");
        section.set("retry_sequence_percent", "25");
        section.set("normal_consensus_increase_percent", "0");
        for (auto const& [k, v] : extraTxQ)
            section.set(k, v);
        return p;
    }

    static void
    fillLedger(jtx::Env& env, jtx::Account const& account)
    {
        auto const metrics = env.app().getTxQ().getMetrics(*env.current());
        for (int i = metrics.txInLedger; i <= metrics.txPerLedger; ++i)
            env(noop(account));
    }

    static std::size_t
    queued(jtx::Env& env)
    {
        return env.app().getTxQ().getMetrics(*env.current()).txCount;
    }

    static std::size_t
    queuedFor(jtx::Env& env, jtx::Account const& account)
    {
        return env.app().getTxQ().getAccountTxs(account.id()).size();
    }

    // Position of each account in the closed ledger's transaction order
    // (first occurrence), for transactions sent by that account.
    static std::map<AccountID, std::size_t>
    ledgerOrder(jtx::Env& env)
    {
        std::map<AccountID, std::size_t> order;
        std::size_t pos = 0;
        for (auto const& [stx, meta] : env.closed()->txs)
        {
            std::size_t const idx =
                meta ? meta->getFieldU32(sfTransactionIndex) : pos;
            order.emplace(stx->getAccountID(sfAccount), idx);
            ++pos;
        }
        return order;
    }

    void
    testReadyHeadOrderingAndFeePriority()
    {
        testcase("ready-head ordering: fee priority across interleaved chains");
        using namespace jtx;
        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "20"},
                 {"ledgers_in_queue", "20"}}));

        Account const filler{"rq_filler"};
        Account const alice{"rq_alice"};
        Account const bob{"rq_bob"};
        Account const carol{"rq_carol"};
        Account const dave{"rq_dave"};
        Account const erin{"rq_erin"};
        auto const queuedTer = ter(terQUEUED);

        env.fund(XRP(100000), noripple(filler, alice, bob, carol, dave, erin));
        env.close();
        fillLedger(env, filler);
        BEAST_EXPECT(queued(env) == 0);

        // alice: ascending fee chain (later sequence pays more).
        auto const aliceSeq = env.seq(alice);
        env(noop(alice), seq(aliceSeq), fee(20), queuedTer);
        env(noop(alice), seq(aliceSeq + 1), fee(60), queuedTer);
        env(noop(alice), seq(aliceSeq + 2), fee(90), queuedTer);

        // bob: descending fee chain (later sequence pays less).
        auto const bobSeq = env.seq(bob);
        env(noop(bob), seq(bobSeq), fee(80), queuedTer);
        env(noop(bob), seq(bobSeq + 1), fee(30), queuedTer);

        // carol: single transaction.
        env(noop(carol), fee(50), queuedTer);

        // dave: newly arriving higher-fee transaction jumps ahead of the
        // lower-fee transactions already queued.
        env(noop(dave), fee(120), queuedTer);

        // erin: queue at a low fee, then replace by fee (RBF) with a much
        // higher fee; the replacement must be re-sorted to the front.
        auto const erinSeq = env.seq(erin);
        env(noop(erin), seq(erinSeq), fee(15), queuedTer);
        env(noop(erin), seq(erinSeq), fee(100), queuedTer);

        BEAST_EXPECT(queued(env) == 8);
        auto const all = env.app().getTxQ().getTxs();
        BEAST_EXPECT(all.size() == 8);
        if (all.size() == 8)
        {
            // Highest fee first across ready heads: dave, erin (replaced).
            BEAST_EXPECT(all[0].account == dave.id());
            BEAST_EXPECT(all[1].account == erin.id());
        }

        env.close();

        // Everything fit into the ledger at the base fee level.
        BEAST_EXPECT(queued(env) == 0);
        BEAST_EXPECT(env.seq(alice) == aliceSeq + 3);
        BEAST_EXPECT(env.seq(bob) == bobSeq + 2);
        BEAST_EXPECT(env.seq(erin) == erinSeq + 1);
    }

    void
    testFeePriorityWhenEscalationCutsOff()
    {
        testcase(
            "ready-head: higher-fee and RBF-replaced txs are accepted before "
            "lower-fee queued txs when escalation cuts accept() off");
        using namespace jtx;
        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "200"},
                 {"ledgers_in_queue", "40"},
                 {"queue_size_min", "5000"},
                 {"maximum_txn_per_account", "10"}}));

        Account const filler{"fp_filler"};
        env.fund(XRP(100000), noripple(filler));
        env.close();

        constexpr int kLow = 60;
        std::vector<Account> low;
        for (int i = 0; i < kLow; ++i)
        {
            low.emplace_back("fp_l" + std::to_string(i));
            env.fund(XRP(1000), low.back());
        }
        Account const hi{"fp_hi"};
        Account const rbf{"fp_rbf"};
        Account const chain{"fp_chain"};
        env.fund(XRP(10000), noripple(hi, rbf, chain));
        env.close();
        BEAST_EXPECT(queued(env) == 0);
        fillLedger(env, filler);

        // Build a backlog bigger than one ledger can take at the base fee.
        constexpr int kPer = 6;
        for (int k = 0; k < kPer; ++k)
            for (int i = 0; i < kLow; ++i)
                env(noop(low[i]),
                    seq(env.seq(low[i]) + k),
                    fee(11),
                    ter(terQUEUED));

        // Late-arriving high-fee txs, and an RBF replacement raising a
        // previously low-fee tx, must be accepted ahead of the backlog.
        auto const hiSeq = env.seq(hi);
        env(noop(hi), seq(hiSeq), fee(150), ter(terQUEUED));
        auto const rbfSeq = env.seq(rbf);
        env(noop(rbf), seq(rbfSeq), fee(11), ter(terQUEUED));
        env(noop(rbf), seq(rbfSeq), fee(140), ter(terQUEUED));
        // A chain whose front is low fee but whose next tx is high fee: the
        // next tx must not jump ahead of its own front.
        auto const chainSeq = env.seq(chain);
        env(noop(chain), seq(chainSeq), fee(11), ter(terQUEUED));
        env(noop(chain), seq(chainSeq + 1), fee(160), ter(terQUEUED));

        std::size_t const total = queued(env);
        BEAST_EXPECT(total == kLow * kPer + 4);

        env.close();
        std::size_t const remaining = queued(env);
        BEAST_EXPECT(remaining > 0);
        BEAST_EXPECT(remaining < total);

        // High-fee newcomers were taken first.
        BEAST_EXPECT(env.seq(hi) == hiSeq + 1);
        BEAST_EXPECT(env.seq(rbf) == rbfSeq + 1);
        BEAST_EXPECT(queuedFor(env, hi) == 0);
        BEAST_EXPECT(queuedFor(env, rbf) == 0);
        // Some low-fee backlog is still waiting.
        std::size_t lowWaiting = 0;
        for (auto const& a : low)
            lowWaiting += queuedFor(env, a);
        BEAST_EXPECT(lowWaiting > 0);
        // The chain kept sequence order: its high-fee second tx could only
        // apply after its low-fee front.
        BEAST_EXPECT(env.seq(chain) >= chainSeq);
        BEAST_EXPECT(env.seq(chain) <= chainSeq + 2);
        if (env.seq(chain) == chainSeq)
            BEAST_EXPECT(queuedFor(env, chain) == 2);
    }

    void
    testDescendingChainDoesNotPromoteEarly()
    {
        testcase("ready-head: non-front sequence tx is never promoted early");
        using namespace jtx;
        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "20"},
                 {"ledgers_in_queue", "20"}}));

        Account const filler{"nf_filler"};
        Account const alice{"nf_alice"};
        Account const bob{"nf_bob"};
        auto const queuedTer = ter(terQUEUED);

        env.fund(XRP(100000), noripple(filler, alice, bob));
        env.close();
        fillLedger(env, filler);

        // alice front pays 20, her later tx pays 1000. The later tx must not
        // be considered ready before the front tx is applied.
        auto const aliceSeq = env.seq(alice);
        env(noop(alice), seq(aliceSeq), fee(20), queuedTer);
        env(noop(alice), seq(aliceSeq + 1), fee(150), queuedTer);
        // bob pays 500: after alice's front is applied, alice's 1000 must be
        // promoted ahead of bob.
        env(noop(bob), fee(100), queuedTer);
        BEAST_EXPECT(queued(env) == 3);

        auto const txs = env.app().getTxQ().getTxs();
        BEAST_EXPECT(txs.size() == 3);

        env.close();
        BEAST_EXPECT(queued(env) == 0);
        BEAST_EXPECT(env.seq(alice) == aliceSeq + 2);

        env.close();
    }

    void
    testEscalatedFeeStopsAccept()
    {
        testcase(
            "OpenLedgerFeeCache: accept stops when fee is below escalated");
        using namespace jtx;
        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "200"},
                 {"ledgers_in_queue", "20"}}));

        Account const filler{"fc_filler"};
        constexpr int kAccounts = 80;
        std::vector<Account> accts;
        for (int i = 0; i < kAccounts; ++i)
            accts.emplace_back("fc_a" + std::to_string(i));
        env.fund(XRP(100000), noripple(filler));
        for (int i = 0; i < kAccounts; ++i)
            env.fund(XRP(10000), accts[i]);
        env.close();
        BEAST_EXPECT(queued(env) == 0);
        fillLedger(env, filler);
        std::size_t const before = queued(env);

        // All queued with the same low fee. As accept() fills the open
        // ledger past the target, the escalated required fee rises above
        // the fee these transactions paid, and accept() must stop.
        // Several transactions per account so the backlog exceeds the
        // per-ledger target and the escalated fee cuts accept() off.
        constexpr int kPerAccount = 6;
        for (int k = 0; k < kPerAccount; ++k)
            for (int i = 0; i < kAccounts; ++i)
                env(noop(accts[i]),
                    seq(env.seq(accts[i]) + k),
                    fee(11),
                    ter(terQUEUED));
        BEAST_EXPECT(queued(env) == before + kAccounts * kPerAccount);

        env.close();
        auto const remaining = queued(env);
        BEAST_EXPECT(remaining > before);
        BEAST_EXPECT(remaining < before + kAccounts * kPerAccount);

        // The next ledger starts below target again, so the remaining
        // transactions drain over subsequent ledgers.
        for (int i = 0; i < 40 && queued(env) > before; ++i)
            env.close();
        BEAST_EXPECT(queued(env) == before);
    }

    void
    testDeferredTicketAndDropLast()
    {
        testcase("ready-head: deferred ticket and dropLast tail erase");
        using namespace jtx;

        Account const alice("dl_alice");
        Account const bob("dl_bob");
        Account const carol("dl_carol");
        Account const daria("dl_daria");
        Account const ellie("dl_ellie");
        Account const fiona("dl_fiona");

        int const medFee = 100;
        auto cfg = makeConfig(
            {{"minimum_txn_in_ledger_standalone", "5"},
             {"ledgers_in_queue", "5"},
             {"maximum_txn_per_account", "30"},
             {"minimum_queue_size", "50"}});

        Env env(*this, std::move(cfg));
        env.fund(XRP(10000), noripple(alice, bob, carol, daria, ellie, fiona));
        env.close();

        std::uint32_t const bobTicketSeq = env.seq(bob) + 1;
        env(ticket::create(bob, 10));
        env.close();

        fillLedger(env, alice);

        auto seqAlice = env.seq(alice);
        auto const seqSaveAlice = seqAlice;
        int feeDrops = 40;
        env(noop(alice),
            seq(seqAlice++),
            fee(--feeDrops),
            json(R"({"LastLedgerSequence": 7})"),
            ter(terQUEUED));
        env(noop(alice), seq(seqAlice++), fee(--feeDrops), ter(terQUEUED));
        env(noop(alice), seq(seqAlice++), fee(--feeDrops), ter(terQUEUED));

        env(noop(bob),
            ticket::use(bobTicketSeq + 0),
            json(R"({"LastLedgerSequence": 7})"),
            ter(terQUEUED));
        env(noop(bob),
            ticket::use(bobTicketSeq + 1),
            fee(--feeDrops),
            ter(terQUEUED));
        env(noop(bob),
            ticket::use(bobTicketSeq + 2),
            fee(--feeDrops),
            ter(terQUEUED));

        auto seqCarol = env.seq(carol);
        auto seqDaria = env.seq(daria);
        auto seqEllie = env.seq(ellie);
        auto seqFiona = env.seq(fiona);
        auto fillOthers = [&](int n) {
            feeDrops = medFee;
            for (int i = 0; i < n; ++i)
            {
                env(noop(carol),
                    seq(seqCarol++),
                    fee(--feeDrops),
                    ter(terQUEUED));
                env(noop(daria),
                    seq(seqDaria++),
                    fee(--feeDrops),
                    ter(terQUEUED));
                env(noop(ellie),
                    seq(seqEllie++),
                    fee(--feeDrops),
                    ter(terQUEUED));
                env(noop(fiona),
                    seq(seqFiona++),
                    fee(--feeDrops),
                    ter(terQUEUED));
            }
        };

        fillOthers(7);
        env.close();
        fillOthers(3);
        env.close();
        fillOthers(3);
        env.close();

        // alice and bob now carry the drop penalty because their expiring
        // transactions left the queue.
        env(noop(alice), seq(seqAlice), fee(1000), ter(telCAN_NOT_QUEUE));

        fillOthers(4);
        env(noop(carol), seq(seqCarol++), fee(--feeDrops), ter(terQUEUED));
        env(noop(daria), seq(seqDaria++), fee(--feeDrops), ter(terQUEUED));
        env(noop(ellie), seq(seqEllie++), fee(--feeDrops), ter(terQUEUED));
        BEAST_EXPECT(queued(env) == 48);

        for (int i = 0; i < 30; ++i)
            env.app().getFeeTrack().raiseLocalFee();

        // alice: the failing front stays queued and is unlinked from
        // byReady_; the tail transaction is dropped (dropLast) without
        // re-promoting the deferred front.
        // bob: the failing ticket is removed and the deferred next ticket
        // stays excluded until the next accept() pass.
        env.close();
        BEAST_EXPECT(queued(env) == 46);

        while (env.app().getFeeTrack().lowerLocalFee())
            ;

        fillLedger(env, bob);
        BEAST_EXPECT(env.seq(alice) == seqSaveAlice);
        BEAST_EXPECT(queuedFor(env, alice) == 1);
        BEAST_EXPECT(queuedFor(env, bob) == 1);

        // alice's gap can still be filled, and her retained front tx still
        // blocks a same-fee replacement.
        env(noop(alice), seq(seqSaveAlice), fee(11), ter(terQUEUED));
        env(noop(alice), seq(seqSaveAlice + 1), ter(telCAN_NOT_QUEUE_FEE));

        // bob's first two tickets were removed; the last ticket remains.
        env(noop(bob), ticket::use(bobTicketSeq + 0), fee(12), ter(terQUEUED));
        env(noop(bob), ticket::use(bobTicketSeq + 1), fee(11), ter(terQUEUED));
        env(noop(bob),
            ticket::use(bobTicketSeq + 2),
            ter(telCAN_NOT_QUEUE_FEE));
    }

    void
    testAccountMapRehashStability()
    {
        testcase("byAccount_ hash map: hook stability across heavy rehash");
        using namespace jtx;
        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "2000"},
                 {"ledgers_in_queue", "200"},
                 {"queue_size_min", "5000"},
                 {"maximum_txn_per_account", "10"}}));

        Account const filler{"rh_filler"};
        env.fund(XRP(100000), noripple(filler));
        env.close();

        constexpr int kAccounts = 300;
        std::vector<Account> accts;
        accts.reserve(kAccounts);
        for (int i = 0; i < kAccounts; ++i)
            accts.emplace_back("rh_" + std::to_string(i));
        for (int i = 0; i < kAccounts; i += 50)
        {
            std::vector<Account> chunk;
            for (int k = i; k < std::min(i + 50, kAccounts); ++k)
                chunk.push_back(accts[k]);
            env.fund(XRP(1000), noripple(chunk[0], chunk[1]));
            for (std::size_t k = 2; k < chunk.size(); ++k)
                env.fund(XRP(1000), chunk[k]);
        }
        env.close();
        fillLedger(env, filler);

        // Insert hundreds of accounts, each with a short chain, forcing the
        // node map to rehash repeatedly while byFee_/byReady_ hold intrusive
        // hooks into the stored candidates.
        for (int i = 0; i < kAccounts; ++i)
        {
            auto const s = env.seq(accts[i]);
            std::uint32_t const f =
                20 + static_cast<std::uint32_t>((i * 7) % 50);
            env(noop(accts[i]), seq(s), fee(drops(f)), ter(terQUEUED));
            if (i % 3 == 0)
                env(noop(accts[i]),
                    seq(s + 1),
                    fee(drops(f + 1)),
                    ter(terQUEUED));
        }
        std::size_t const total = queued(env);
        BEAST_EXPECT(total == kAccounts + (kAccounts + 2) / 3);

        // Replace some front transactions by fee: this erases and reinserts
        // candidates and must find them through stable account pointers.
        for (int i = 0; i < kAccounts; i += 10)
        {
            auto const s = env.seq(accts[i]);
            env(noop(accts[i]), seq(s), fee(drops(500)), ter(terQUEUED));
        }
        BEAST_EXPECT(queued(env) == total);

        for (int i = 0; i < kAccounts; ++i)
        {
            auto const n = queuedFor(env, accts[i]);
            BEAST_EXPECT(n == (i % 3 == 0 ? 2u : 1u));
        }

        // Drain across several ledgers; every queued transaction must
        // eventually apply in sequence order without losing candidates.
        for (int i = 0; i < 400 && queued(env) > 0; ++i)
            env.close();
        BEAST_EXPECT(queued(env) == 0);
        for (int i = 0; i < kAccounts; ++i)
            BEAST_EXPECT(queuedFor(env, accts[i]) == 0);
    }

    void
    testParallelWavesInAccept()
    {
        testcase(
            "TxQ::accept parallel waves: single-tx accounts, multi-tx stop, "
            "unsafe types, key collisions");
        using namespace jtx;
        if (getDefaultParallelTxThreads() <= 1)
        {
            pass();
            return;
        }

        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "2000"},
                 {"ledgers_in_queue", "100"},
                 {"queue_size_min", "5000"},
                 {"maximum_txn_per_account", "10"}}));

        Account const filler{"wv_filler"};
        Account const hot{"wv_hot"};
        env.fund(XRP(100000), noripple(filler, hot));
        env.close();

        constexpr int kSingles = 48;
        std::vector<Account> singles;
        for (int i = 0; i < kSingles; ++i)
        {
            singles.emplace_back("wv_s" + std::to_string(i));
            env.fund(XRP(1000), singles.back());
        }
        Account const chain{"wv_chain"};
        Account const collide{"wv_collide"};
        Account const unsafe{"wv_unsafe"};
        env.fund(XRP(10000), noripple(chain, collide, unsafe));
        env.close();
        fillLedger(env, filler);

        // 48 single-transaction accounts paying the same hot destination
        // (destination collisions are detected by TrackingReadView, not by
        // pre-grouping on the sender), so waves of >= 4 form.
        for (int i = 0; i < kSingles; ++i)
            env(pay(singles[i], hot, XRP(1)),
                fee(drops(40 + (i % 5))),
                ter(terQUEUED));

        // A multi-tx account in the middle of the fee order stops the wave.
        auto const chainSeq = env.seq(chain);
        env(noop(chain), seq(chainSeq), fee(drops(60)), ter(terQUEUED));
        env(noop(chain), seq(chainSeq + 1), fee(drops(900)), ter(terQUEUED));

        // Two transactions from the same sender collide on the account key.
        auto const collideSeq = env.seq(collide);
        env(noop(collide), seq(collideSeq), fee(drops(55)), ter(terQUEUED));

        // A non-parallel-safe transaction type ends a wave.
        env(noop(unsafe), fee(drops(50)), ter(terQUEUED));

        std::size_t const total = queued(env);
        BEAST_EXPECT(total == kSingles + 4);

        for (int i = 0; i < 200 && queued(env) > 0; ++i)
            env.close();
        BEAST_EXPECT(queued(env) == 0);
        BEAST_EXPECT(env.seq(chain) == chainSeq + 2);
        BEAST_EXPECT(env.seq(collide) == collideSeq + 1);
        for (int i = 0; i < kSingles; ++i)
            BEAST_EXPECT(queuedFor(env, singles[i]) == 0);
    }

    void
    testConcurrentReadersDuringAccept()
    {
        testcase("TxQ::mutex_ released during accept(): concurrent readers");
        using namespace jtx;
        Env env(
            *this,
            makeConfig(
                {{"minimum_txn_in_ledger_standalone", "2000"},
                 {"ledgers_in_queue", "100"},
                 {"queue_size_min", "5000"},
                 {"maximum_txn_per_account", "10"}}));

        Account const filler{"cr_filler"};
        env.fund(XRP(100000), noripple(filler));
        env.close();

        constexpr int kAccounts = 120;
        std::vector<Account> accts;
        for (int i = 0; i < kAccounts; ++i)
        {
            accts.emplace_back("cr_" + std::to_string(i));
            env.fund(XRP(1000), accts.back());
        }
        env.close();
        fillLedger(env, filler);

        for (int i = 0; i < kAccounts; ++i)
        {
            auto const s = env.seq(accts[i]);
            env(noop(accts[i]), seq(s), fee(drops(30 + i % 9)), ter(terQUEUED));
            if (i % 2 == 0)
                env(noop(accts[i]),
                    seq(s + 1),
                    fee(drops(31 + i % 9)),
                    ter(terQUEUED));
        }
        BEAST_EXPECT(queued(env) == kAccounts + kAccounts / 2);

        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> reads{0};
        std::atomic<bool> bad{false};
        std::vector<std::thread> readers;
        for (int t = 0; t < 3; ++t)
        {
            readers.emplace_back([&, t]() {
                while (!stop.load(std::memory_order_relaxed))
                {
                    auto const view = env.app().openLedger().current();
                    auto const m = env.app().getTxQ().getMetrics(*view);
                    if (m.txCount > kAccounts * 2)
                        bad.store(true);
                    auto const txs =
                        env.app().getTxQ().getAccountTxs(accts[t].id());
                    if (txs.size() > 2)
                        bad.store(true);
                    (void)env.app().getTxQ().getTxs();
                    reads.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        for (int i = 0; i < 200 && queued(env) > 0; ++i)
        {
            env.close();
            // Concurrent submission path (TxQ::apply) while readers run.
            if (i == 0)
                env(noop(filler));
        }
        stop.store(true);
        for (auto& th : readers)
            th.join();

        BEAST_EXPECT(!bad.load());
        BEAST_EXPECT(reads.load() > 0);
        BEAST_EXPECT(queued(env) == 0);
    }

public:
    void
    run() override
    {
        testReadyHeadOrderingAndFeePriority();
        testFeePriorityWhenEscalationCutsOff();
        testDescendingChainDoesNotPromoteEarly();
        testEscalatedFeeStopsAccept();
        testDeferredTicketAndDropLast();
        testAccountMapRehashStability();
        testParallelWavesInAccept();
        testConcurrentReadersDuringAccept();
    }
};

BEAST_DEFINE_TESTSUITE(TxQReadyQueue, app, ripple);

}  // namespace test
}  // namespace ripple
