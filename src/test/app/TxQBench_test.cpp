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
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/TxQ.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <thread>
#include <vector>

namespace ripple {
namespace test {

class TxQBench_test : public beast::unit_test::suite
{
    static std::unique_ptr<Config>
    makeBenchConfig(std::size_t targetTxns, std::size_t maxPerAcct)
    {
        auto p = jtx::envconfig();
        auto& section = p->section("transaction_queue");
        section.set("ledgers_in_queue", "20");
        section.set("queue_size_min", "20000");
        section.set(
            "minimum_txn_in_ledger_standalone", std::to_string(targetTxns));
        section.set("target_txn_in_ledger", std::to_string(targetTxns));
        section.set("maximum_txn_per_account", std::to_string(maxPerAcct));
        section.set("normal_consensus_increase_percent", "0");
        return p;
    }

    void
    runScenario(
        std::string const& name,
        std::size_t numAccounts,
        std::size_t txsPerAccount,
        bool ascendingFeePerAccount,
        std::size_t targetTxns,
        bool measureReaderLatency)
    {
        using namespace jtx;
        using Clock = std::chrono::steady_clock;

        Env env{*this, makeBenchConfig(targetTxns, txsPerAccount + 2)};

        // Create and fund accounts + a filler account to push the current
        // open ledger past targetTxns so all benchmark txs queue into TxQ.
        std::vector<Account> accounts;
        accounts.reserve(numAccounts);
        Account const filler{"filler"};
        env.fund(XRP(100000), filler);

        constexpr std::size_t kFundChunk = 100;
        for (std::size_t i = 0; i < numAccounts; ++i)
            accounts.emplace_back("bench_" + std::to_string(i));

        for (std::size_t start = 0; start < numAccounts; start += kFundChunk)
        {
            std::size_t const end = std::min(start + kFundChunk, numAccounts);
            for (std::size_t i = start; i < end; ++i)
                env.fund(XRP(10000), accounts[i]);
            env.close();
        }

        // Pre-sign filler txs to push open ledger txCount > targetTxns
        std::uint32_t fillerSeq = env.seq(filler);
        {
            OpenView fillView(open_ledger, env.closed()->rules(), env.closed());
            for (std::size_t i = 0; i <= targetTxns; ++i)
            {
                auto jtxObj =
                    env.jt(noop(filler), seq(fillerSeq++), fee(XRP(1)));
                auto const res = env.app().getTxQ().apply(
                    env.app(), fillView, jtxObj.stx, tapNONE, env.journal);
                BEAST_EXPECT(res.applied);
            }

            // Pre-sign all benchmark txs before timing queue insertion
            std::size_t const totalTxs = numAccounts * txsPerAccount;
            std::vector<std::shared_ptr<STTx const>> signedTxs;
            signedTxs.reserve(totalTxs);

            for (std::size_t a = 0; a < numAccounts; ++a)
            {
                std::uint32_t baseSeq = env.seq(accounts[a]);
                for (std::size_t s = 0; s < txsPerAccount; ++s)
                {
                    // Ascending fee: seq 0 has lowest fee, seq (k-1) has
                    // highest, so each account's next-sequence tx is promoted
                    // into the ready-head index (byReady_) ahead of other
                    // accounts. Descending fee: seq 0 has highest fee.
                    std::uint64_t feeDrops = ascendingFeePerAccount
                        ? (10 + (s + 1) * 10 + (a % 7))
                        : (10 + (txsPerAccount - s) * 10 + (a % 7));
                    auto jtxObj = env.jt(
                        noop(accounts[a]),
                        seq(baseSeq + static_cast<std::uint32_t>(s)),
                        fee(drops(feeDrops)));
                    signedTxs.push_back(jtxObj.stx);
                }
            }

            auto const tApplyStart = Clock::now();
            std::size_t queued = 0;
            for (auto const& stx : signedTxs)
            {
                auto const res = env.app().getTxQ().apply(
                    env.app(), fillView, stx, tapNONE, env.journal);
                if (res.ter == terQUEUED)
                    ++queued;
            }
            auto const tApplyEnd = Clock::now();
            BEAST_EXPECT(queued == totalTxs);

            double const applyMs = std::chrono::duration<double, std::milli>(
                                       tApplyEnd - tApplyStart)
                                       .count();

            // Measure TxQ::accept() into a fresh OpenView on the closed ledger
            OpenView acceptView(
                open_ledger, env.closed()->rules(), env.closed());

            std::atomic<bool> done{false};
            std::vector<double> readerLatMs;
            std::thread readerThread;
            if (measureReaderLatency)
            {
                readerLatMs.reserve(50000);
                readerThread = std::thread([&]() {
                    auto cur = env.closed();
                    OpenView const readView(open_ledger, cur->rules(), cur);
                    while (!done.load(std::memory_order_relaxed))
                    {
                        auto const r0 = Clock::now();
                        (void)env.app().getTxQ().getMetrics(readView);
                        auto const r1 = Clock::now();
                        readerLatMs.push_back(
                            std::chrono::duration<double, std::milli>(r1 - r0)
                                .count());
                        std::this_thread::sleep_for(
                            std::chrono::microseconds(100));
                    }
                });
            }

            auto const tAcceptStart = Clock::now();
            bool const changed =
                env.app().getTxQ().accept(env.app(), acceptView);
            auto const tAcceptEnd = Clock::now();

            if (measureReaderLatency)
            {
                done.store(true, std::memory_order_relaxed);
                readerThread.join();
            }

            BEAST_EXPECT(changed);
            std::size_t const accepted = acceptView.txCount();
            auto const remaining =
                env.app().getTxQ().getMetrics(acceptView).txCount;

            double const acceptMs = std::chrono::duration<double, std::milli>(
                                        tAcceptEnd - tAcceptStart)
                                        .count();

            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << "[TxQBench] " << name
                << " | queued=" << queued << " accepted=" << accepted
                << " remaining=" << remaining << " | apply_ms=" << applyMs
                << " | accept_ms=" << acceptMs;

            if (measureReaderLatency && !readerLatMs.empty())
            {
                std::sort(readerLatMs.begin(), readerLatMs.end());
                auto pct = [&](double p) {
                    std::size_t idx = std::min<std::size_t>(
                        readerLatMs.size() - 1,
                        static_cast<std::size_t>(p * readerLatMs.size()));
                    return readerLatMs[idx];
                };
                oss << " | reader_calls=" << readerLatMs.size()
                    << " p50_ms=" << pct(0.50) << " p99_ms=" << pct(0.99)
                    << " max_ms=" << readerLatMs.back();
            }
            log << oss.str() << std::endl;
        }
    }

public:
    void
    run() override
    {
        runScenario("multi_acct_asc_5k", 500, 10, true, 1000, false);
        runScenario("multi_acct_desc_5k", 500, 10, false, 1000, false);
        runScenario("multi_acct_asc_10k", 1000, 10, true, 1000, true);
        runScenario("single_acct_5k", 5000, 1, true, 1000, false);
    }
};

BEAST_DEFINE_TESTSUITE_MANUAL(TxQBench, app, ripple);

}  // namespace test
}  // namespace ripple
