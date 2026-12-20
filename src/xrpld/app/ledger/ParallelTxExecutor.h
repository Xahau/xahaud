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

#ifndef XAHAUD_APP_LEDGER_PARALLELTXEXECUTOR_H_INCLUDED
#define XAHAUD_APP_LEDGER_PARALLELTXEXECUTOR_H_INCLUDED

#include <xrpld/app/tx/applySteps.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/TxFormats.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace ripple {

class Application;
class CanonicalTXSet;
class Ledger;
class OpenView;

/** Configuration for optimistic parallel transaction execution. */
struct ParallelExecConfig
{
    // 0 = sequential baseline; 1 = 1T parallel path; N > 1 = N threads.
    std::size_t numThreads = 0;

    // Bypass parallel dispatch when remaining transactions in a pass are fewer
    // than this threshold (unless forceParallel is true).
    std::size_t minBatchSize = 32;

    // Bypass parallel dispatch for a wave when pre-grouping yields fewer than
    // this many non-colliding transactions (unless forceParallel is true).
    std::size_t minWaveParallelism = 4;

    // Test/benchmark override to exercise parallel execution even on small
    // batches below minBatchSize / minWaveParallelism.
    bool forceParallel = false;

    // Shadow-verify mode: run sequential and parallel side-by-side and assert
    // bit-for-bit identical SHAMap state roots, tx hashes, and TxMeta bytes.
    bool shadowVerify = false;
};

/** Execution statistics collected during optimistic parallel transaction
    execution. Useful for diagnostics, tests, and benchmarks.
*/
struct ParallelExecStats
{
    std::size_t totalAttempts = 0;
    std::size_t speculativeCommits = 0;
    std::size_t conflicts = 0;
    std::size_t reexecutions = 0;
    std::size_t preGroupDeferrals = 0;
    std::size_t serialBarriers = 0;
    std::size_t serialFallbackTxs = 0;
    std::size_t circuitBreakerTrips = 0;
    std::size_t waves = 0;
    std::size_t shadowChecks = 0;
    std::size_t shadowMismatches = 0;
    double phase1Ms = 0.0;
    double phase2Ms = 0.0;
};

/** Returns true if a transaction type is on the explicit allowlist of audited
    parallel-safe transaction types. Unaudited or ledger-global/pseudo
    transaction types act as serial barriers.
*/
bool
isParallelSafeTxType(TxType type) noexcept;

/** Get/set the process-wide default thread count used by applyTransactions().
    0 = sequential baseline (exact original loop).
    1 = parallel path with 1 thread (no background workers).
    N > 1 = optimistic parallel execution across N threads.
*/
std::size_t
getDefaultParallelTxThreads() noexcept;

void
setDefaultParallelTxThreads(std::size_t numThreads) noexcept;

/** Get/set the process-wide shadow-verify flag (default false). */
bool
getDefaultParallelShadowVerify() noexcept;

void
setDefaultParallelShadowVerify(bool enable) noexcept;

/** Apply a set of consensus transactions to a ledger using Block-STM style
    optimistic parallel execution, producing bit-for-bit identical ledger state
    hashes and TxMeta bytes vs sequential execution.
*/
std::size_t
applyTransactionsParallel(
    Application& app,
    std::shared_ptr<Ledger const> const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j,
    ParallelExecConfig const& config,
    ParallelExecStats* stats = nullptr);

/** Convenience overload specifying only numThreads (uses default thresholds).
 */
std::size_t
applyTransactionsParallel(
    Application& app,
    std::shared_ptr<Ledger const> const& built,
    CanonicalTXSet& txns,
    std::set<TxID>& failed,
    OpenView& view,
    beast::Journal j,
    std::size_t numThreads,
    ParallelExecStats* stats = nullptr);

/** Run count indexed tasks [0, count) on the persistent shared thread pool.
    If numThreads <= 1 or count <= 1, executes inline on the calling thread.
*/
void
runOnParallelTxPool(
    std::size_t numThreads,
    std::size_t count,
    std::function<void(std::size_t)> const& fn);

/** Extract static pre-grouping conflict keys for a transaction (always
    includes the sender's account keylet).
*/
void
extractTxPreGroupKeys(STTx const& tx, std::vector<uint256>& out);

enum class OpenLedgerApplyResult { success, failure, retry };

/** Apply a batch of transactions to an open ledger view using Block-STM
    optimistic parallel execution, matching OpenLedger::apply_one semantics
    bit-for-bit in exact input order.
*/
std::vector<OpenLedgerApplyResult>
applyOpenLedgerTxsParallel(
    Application& app,
    OpenView& view,
    std::vector<std::shared_ptr<STTx const>> const& txs,
    bool retry,
    ApplyFlags flags,
    beast::Journal j,
    ParallelExecConfig const& config,
    ParallelExecStats* stats = nullptr);

struct TxQWaveItem
{
    STTx const* tx = nullptr;
    PreflightResult const* pfresult = nullptr;
    ApplyFlags flags = tapNONE;
};

struct TxQWaveOutcome
{
    ApplyResult result{telFAILED_PROCESSING, false};
    std::optional<PreflightResult> updatedPreflight;
};

/** Execute a pre-grouped wave of TxQ::MaybeTx candidates speculatively in
    parallel (Phase 1) and commit them in exact order (Phase 2), stopping
    immediately if shouldApply(index) returns false (e.g. when open-ledger
    fee escalation exceeds the candidate's fee level).
    Returns the number of items processed before stopping.
*/
std::size_t
applyTxQWaveParallel(
    Application& app,
    OpenView& view,
    std::vector<TxQWaveItem> const& wave,
    std::vector<TxQWaveOutcome>& outcomes,
    std::function<bool(std::size_t)> const& shouldApply,
    beast::Journal j,
    std::size_t numThreads);

}  // namespace ripple

#endif
