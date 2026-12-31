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
#include <chrono>
#include <iomanip>
#include <sstream>
#include <vector>

namespace ripple {
namespace test {

// Manual microbenchmark: time TxQ::processClosedLedger and TxQ::accept
// (including the ready-list rebuild at the end of accept) with a deep queue.
class TxQCloseBench_test : public beast::unit_test::suite
{
    static std::unique_ptr<Config>
    makeBenchConfig()
    {
        auto p = jtx::envconfig();
        auto& section = p->section("transaction_queue");
        section.set("ledgers_in_queue", "20");
        section.set("minimum_queue_size", "400000");
        section.set("minimum_txn_in_ledger_standalone", "1000");
        section.set("target_txn_in_ledger", "1000");
        section.set("maximum_txn_per_account", "10");
        section.set("normal_consensus_increase_percent", "0");
        return p;
    }

    void
    runScenario(
        std::size_t totalTxs,
        std::size_t txsPerAccount,
        bool withLastLedger)
    {
        using namespace jtx;
        using Clock = std::chrono::steady_clock;
        std::size_t const numAccounts =
            (totalTxs + txsPerAccount - 1) / txsPerAccount;

        Env env{*this, makeBenchConfig()};
        Account const filler{"filler"};
        env.fund(XRP(100000), filler);

        std::vector<Account> accounts;
        accounts.reserve(numAccounts);
        for (std::size_t i = 0; i < numAccounts; ++i)
            accounts.emplace_back("cb_" + std::to_string(i));
        constexpr std::size_t kFundChunk = 200;
        for (std::size_t start = 0; start < numAccounts; start += kFundChunk)
        {
            std::size_t const end = std::min(start + kFundChunk, numAccounts);
            for (std::size_t i = start; i < end; ++i)
                env.fund(XRP(10000), accounts[i]);
            env.close();
        }

        std::uint32_t fillerSeq = env.seq(filler);
        OpenView fillView(open_ledger, env.closed()->rules(), env.closed());
        for (std::size_t i = 0; i <= 1000; ++i)
        {
            auto jtxObj = env.jt(noop(filler), seq(fillerSeq++), fee(XRP(1)));
            auto const res = env.app().getTxQ().apply(
                env.app(), fillView, jtxObj.stx, tapNONE, env.journal);
            BEAST_EXPECT(res.applied);
        }

        std::vector<std::shared_ptr<STTx const>> signedTxs;
        signedTxs.reserve(totalTxs);
        auto const closedSeq = env.closed()->info().seq;
        for (std::size_t a = 0; a < numAccounts && signedTxs.size() < totalTxs;
             ++a)
        {
            std::uint32_t baseSeq = env.seq(accounts[a]);
            for (std::size_t s = 0;
                 s < txsPerAccount && signedTxs.size() < totalTxs;
                 ++s)
            {
                // Same fee for everyone, like the replica benchmark traffic.
                if (withLastLedger)
                {
                    auto jtxObj = env.jt(
                        noop(accounts[a]),
                        seq(baseSeq + static_cast<std::uint32_t>(s)),
                        fee(drops(12)),
                        json(
                            "{\"LastLedgerSequence\":" +
                            std::to_string(closedSeq + 50) + "}"));
                    signedTxs.push_back(jtxObj.stx);
                }
                else
                {
                    auto jtxObj = env.jt(
                        noop(accounts[a]),
                        seq(baseSeq + static_cast<std::uint32_t>(s)),
                        fee(drops(12)));
                    signedTxs.push_back(jtxObj.stx);
                }
            }
        }

        std::size_t queued = 0;
        for (auto const& stx : signedTxs)
        {
            auto const res = env.app().getTxQ().apply(
                env.app(), fillView, stx, tapNONE, env.journal);
            if (res.ter == terQUEUED)
                ++queued;
        }
        BEAST_EXPECT(queued == signedTxs.size());

        double pcSum = 0, acSum = 0, pcMin = 1e9, acMin = 1e9;
        constexpr int kReps = 5;
        std::size_t accepted = 0;
        for (int rep = 0; rep < kReps; ++rep)
        {
            auto const t0 = Clock::now();
            env.app().getTxQ().processClosedLedger(
                env.app(), *env.closed(), false);
            auto const t1 = Clock::now();
            bool const changed = env.app().getTxQ().accept(env.app(), fillView);
            auto const t2 = Clock::now();
            (void)changed;
            double const pc =
                std::chrono::duration<double, std::milli>(t1 - t0).count();
            double const ac =
                std::chrono::duration<double, std::milli>(t2 - t1).count();
            pcSum += pc;
            acSum += ac;
            pcMin = std::min(pcMin, pc);
            acMin = std::min(acMin, ac);
        }
        accepted = fillView.txCount();
        auto const remaining = env.app().getTxQ().getMetrics(fillView).txCount;

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2)
            << "[TxQCloseBench] queued=" << queued
            << " perAcct=" << txsPerAccount
            << " lastLedger=" << (withLastLedger ? 1 : 0)
            << " accounts=" << numAccounts << " openTxs=" << accepted
            << " remaining=" << remaining
            << " | processClosedLedger avg_ms=" << pcSum / kReps
            << " min_ms=" << pcMin << " | accept avg_ms=" << acSum / kReps
            << " min_ms=" << acMin;
        log << oss.str() << std::endl;
    }

public:
    void
    run() override
    {
        for (bool ll : {false, true})
        {
            runScenario(10000, 10, ll);
            runScenario(50000, 10, ll);
            runScenario(200000, 10, ll);
        }
    }
};

BEAST_DEFINE_TESTSUITE_MANUAL(TxQCloseBench, app, ripple);

}  // namespace test
}  // namespace ripple
