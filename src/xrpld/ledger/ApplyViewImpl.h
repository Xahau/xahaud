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

#ifndef RIPPLE_LEDGER_APPLYVIEWIMPL_H_INCLUDED
#define RIPPLE_LEDGER_APPLYVIEWIMPL_H_INCLUDED

#include <xrpld/ledger/OpenView.h>
#include <xrpld/ledger/detail/ApplyViewBase.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/TER.h>
#include <algorithm>
#include <iterator>
#include <optional>
#include <vector>

namespace ripple {

/** Editable, discardable view that can build metadata for one tx.

    Iteration of the tx map is delegated to the base.

    @note Presented as ApplyView to clients.
*/
class ApplyViewImpl final : public detail::ApplyViewBase
{
public:
    ApplyViewImpl() = delete;
    ApplyViewImpl(ApplyViewImpl const&) = delete;
    ApplyViewImpl&
    operator=(ApplyViewImpl&&) = delete;
    ApplyViewImpl&
    operator=(ApplyViewImpl const&) = delete;

    ApplyViewImpl(ApplyViewImpl&&) = default;
    ApplyViewImpl(ReadView const* base, ApplyFlags flags);

    /** Apply the transaction.

        After a call to `apply`, the only valid
        operation on this object is to call the
        destructor.

        If the outcome says the metadata is too large to record, nothing was
        written and this view is no longer usable either: discard it and apply
        a fee claim instead.
    */
    [[nodiscard]] ApplyOutcome
    apply(
        OpenView& to,
        STTx const& tx,
        TER ter,
        bool isDryRun,
        beast::Journal j);

    /** Set the amount of currency delivered.

        This value is used when generating metadata
        for payments, to set the DeliveredAmount field.
        If the amount is not specified, the field is
        excluded from the resulting metadata.
    */
    void
    deliver(STAmount const& amount)
    {
        deliver_ = amount;
    }

    TxMeta
    generateProvisionalMeta(
        OpenView const& to,
        STTx const& tx,
        beast::Journal j);

    /* Set hook metadata for a hook execution
     * Takes ownership / use std::move
     */
    void
    addHookExecutionMetaData(STObject&& hookExecution)
    {
        hookExecution_.push_back(std::move(hookExecution));
    }

    void
    addHookEmissionMetaData(STObject&& hookEmission)
    {
        hookEmission_.push_back(std::move(hookEmission));
    }

    void
    setHookMetaData(
        std::vector<STObject>&& executions,
        std::vector<STObject>&& emissions)
    {
        hookExecution_ = std::move(executions);
        hookEmission_ = std::move(emissions);
    }

    /** Set the Subledger metadata: one SubledgerTransaction for each
        atomically emitted transaction applied as part of this one.
    */
    void
    setSubledgerMetaData(std::vector<STObject>&& subledger)
    {
        subledger_ = std::move(subledger);
    }

    void
    copyHookMetaData(
        std::vector<STObject>& execution /* in */,
        std::vector<STObject>& emission /* in */)
    {
        std::copy(
            hookExecution_.begin(),
            hookExecution_.end(),
            std::back_inserter(execution));
        std::copy(
            hookEmission_.begin(),
            hookEmission_.end(),
            std::back_inserter(emission));
    }

    uint16_t
    nextHookExecutionIndex()
    {
        return hookExecution_.size();
    }

    /** featureRNG: record the RNG state seen by this transaction's first Hook
        draw. Later calls are ignored. Written only to the final metadata. */
    void
    setRandomData(uint256 const& randomData)
    {
        if (!randomData_)
            randomData_ = randomData;
    }

    std::optional<uint256> const&
    getRandomData() const
    {
        return randomData_;
    }

    /** Get the number of modified entries
     */
    std::size_t
    size();

    /** Visit modified entries
     */
    void
    visit(
        OpenView& target,
        std::function<void(
            uint256 const& key,
            bool isDelete,
            std::shared_ptr<SLE const> const& before,
            std::shared_ptr<SLE const> const& after)> const& func);

private:
    std::optional<STAmount> deliver_;
    std::vector<STObject> hookExecution_;
    std::vector<STObject> hookEmission_;
    std::optional<uint256> randomData_;
    std::vector<STObject> subledger_;
};

}  // namespace ripple

#endif
