//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012, 2013 Ripple Labs Inc.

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

#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/ledger/TransactionMaster.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/TxQ.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/ledger/CachedView.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/predicates.h>
#include <xrpl/protocol/Feature.h>
#include <boost/range/adaptor/transformed.hpp>

namespace ripple {

OpenLedger::OpenLedger(
    std::shared_ptr<Ledger const> const& ledger,
    CachedSLEs& cache,
    beast::Journal journal)
    : j_(journal), cache_(cache), current_(create(ledger->rules(), ledger))
{
}

bool
OpenLedger::empty() const
{
    std::lock_guard lock(modify_mutex_);
    return current_->txCount() == 0;
}

std::shared_ptr<OpenView const>
OpenLedger::current() const
{
    std::lock_guard lock(current_mutex_);
    return current_;
}

Rules
OpenLedger::currentRules() const
{
    std::lock_guard lock(current_mutex_);
    return current_->rules();
}

std::shared_ptr<OpenView const>
OpenLedger::current_unsafe() const
{
    return current_;
}

bool
OpenLedger::modify(modify_type const& f)
{
    std::lock_guard lock1(modify_mutex_);
    // Execute against a lightweight 4 KB overlay over *current_ so unchanged
    // calls (e.g. terQUEUED, preclaim failures, fee misses) avoid any copy.
    OpenView overlay(same_ledger_overlay, *current_);
    auto const changed = f(overlay, j_);
    if (changed)
    {
        std::unique_lock lock2(current_mutex_);
        if (current_.use_count() == 1)
        {
            // No external reader holds a snapshot of *current_: apply the
            // overlay delta in-place in O(B log N) instead of O(N) deep-copying
            // the entire open ledger's txs_ and items_ maps on every batch.
            overlay.apply(*current_);
            return true;
        }
        lock2.unlock();
        auto next = std::make_shared<OpenView>(*current_);
        overlay.apply(*next);
        lock2.lock();
        current_ = std::move(next);
    }
    return changed;
}

void
OpenLedger::accept(
    Application& app,
    Rules const& rules,
    std::shared_ptr<Ledger const> const& ledger,
    OrderedTxs const& locals,
    bool retriesFirst,
    OrderedTxs& retries,
    ApplyFlags flags,
    std::string const& suffix,
    modify_type const& f)
{
    JLOG(j_.trace()) << "accept ledger " << ledger->seq() << " " << suffix;
    auto next = create(rules, ledger);
    if (retriesFirst)
    {
        // Handle disputed tx, outside lock
        using empty = std::vector<std::shared_ptr<STTx const>>;
        apply(app, *next, *ledger, empty{}, retries, flags, j_);
    }
    // Block calls to modify, otherwise
    // new tx going into the open ledger
    // would get lost.
    std::lock_guard lock1(modify_mutex_);
    // Apply tx from the current open view, skipping transactions already
    // validated into the closed ledger before paying STTx deserialization cost.
    if (current_->txCount() > 0)
    {
        std::vector<std::shared_ptr<STTx const>> carryOver;
        auto& txMaster = app.getMasterTransaction();
        current_->forEachRawTx(
            [&](uint256 const& txID,
                std::shared_ptr<Serializer const> const& txn) {
                if (!txn || ledger->txExists(txID))
                    return;
                if (auto cached = txMaster.fetch_from_cache(txID))
                {
                    if (auto const& stx = cached->getSTransaction())
                    {
                        carryOver.push_back(stx);
                        return;
                    }
                }
                try
                {
                    SerialIter sit(txn->slice());
                    carryOver.push_back(std::make_shared<STTx const>(sit));
                }
                catch (std::exception const& ex)
                {
                    JLOG(j_.warn())
                        << "Unreadable open ledger tx: " << ex.what();
                }
            });
        if (!carryOver.empty() || !retries.empty())
            apply(app, *next, *ledger, carryOver, retries, flags, j_);
    }
    // Call the modifier
    if (f)
        f(*next, j_);
    // Apply local tx
    for (auto const& item : locals)
        app.getTxQ().apply(app, *next, item.second, flags, j_);

    // Check HashRouter before deserializing: almost all open-ledger
    // transactions have already been relayed, and raw bytes are already
    // available when a recovered tx does need relaying.
    next->forEachRawTx(
        [&](uint256 const& txId, std::shared_ptr<Serializer const> const& txn) {
            if (!txn)
                return;
            if (app.getHashRouter().getFlags(txId) & SF_EMITTED)
                return;
            if (auto const toSkip = app.getHashRouter().shouldRelay(txId))
            {
                try
                {
                    SerialIter sit(txn->slice());
                    STTx const tx(sit);
                    if (tx.isFieldPresent(sfEmitDetails))
                        return;

                    JLOG(j_.debug()) << "Relaying recovered tx " << txId;
                    protocol::TMTransaction msg;
                    msg.set_rawtransaction(txn->data(), txn->size());
                    msg.set_status(protocol::tsNEW);
                    msg.set_receivetimestamp(
                        app.timeKeeper().now().time_since_epoch().count());
                    app.overlay().relay(txId, msg, *toSkip);
                }
                catch (std::exception const& ex)
                {
                    JLOG(j_.debug()) << "Cannot relay unreadable recovered tx: "
                                     << ex.what();
                }
            }
        });

    // Switch to the new open view
    std::lock_guard lock2(current_mutex_);
    current_ = std::move(next);
}

//------------------------------------------------------------------------------

std::shared_ptr<OpenView>
OpenLedger::create(
    Rules const& rules,
    std::shared_ptr<Ledger const> const& ledger)
{
    return std::make_shared<OpenView>(
        open_ledger,
        rules,
        std::make_shared<CachedLedger const>(ledger, cache_));
}

auto
OpenLedger::apply_one(
    Application& app,
    OpenView& view,
    std::shared_ptr<STTx const> const& tx,
    bool retry,
    ApplyFlags flags,
    beast::Journal j) -> Result
{
    if (retry)
        flags = flags | tapRETRY;
    // Drop a transaction that fails the local checks (e.g. one whose
    // serialization does not round-trip): it would otherwise be stored in
    // the open ledger and break every later iteration of it.
    if (checkValidity(app.getHashRouter(), *tx, view.rules(), app.config())
            .first == Validity::SigGoodOnly)
        return Result::failure;
    // If it's in anybody's proposed set, try to keep it in the ledger
    auto const result = ripple::apply(app, view, *tx, flags, j);
    if (result.applied || result.ter == terQUEUED)
        return Result::success;
    if (isTefFailure(result.ter) || isTemMalformed(result.ter) ||
        isTelLocal(result.ter))
        return Result::failure;
    return Result::retry;
}

//------------------------------------------------------------------------------

std::string
debugTxstr(std::shared_ptr<STTx const> const& tx)
{
    std::stringstream ss;
    ss << tx->getTransactionID();
    return ss.str().substr(0, 4);
}

std::string
debugTostr(OrderedTxs const& set)
{
    std::stringstream ss;
    for (auto const& item : set)
        ss << debugTxstr(item.second) << ", ";
    return ss.str();
}

std::string
debugTostr(SHAMap const& set)
{
    std::stringstream ss;
    for (auto const& item : set)
    {
        try
        {
            SerialIter sit(item.slice());
            auto const tx = std::make_shared<STTx const>(sit);
            ss << debugTxstr(tx) << ", ";
        }
        catch (std::exception const& ex)
        {
            ss << "THROW:" << ex.what() << ", ";
        }
    }
    return ss.str();
}

std::string
debugTostr(std::shared_ptr<ReadView const> const& view)
{
    std::stringstream ss;
    for (auto const& item : view->txs)
        ss << debugTxstr(item.first) << ", ";
    return ss.str();
}

}  // namespace ripple
