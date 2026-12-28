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

#include <xrpld/app/misc/CanonicalTXSet.h>

namespace ripple {

bool
operator<(CanonicalTXSet::Key const& lhs, CanonicalTXSet::Key const& rhs)
{
    if (lhs.account_ < rhs.account_)
        return true;

    if (lhs.account_ > rhs.account_)
        return false;

    // Empty for everything but a time-sequenced transaction and a proof of
    // fees (see makeKey), so this sorts those after the rest of the
    // account's and leaves the rest alone.
    if (lhs.time_ != rhs.time_)
        return lhs.time_ < rhs.time_;

    if (lhs.seqProxy_ < rhs.seqProxy_)
        return true;

    if (lhs.seqProxy_ > rhs.seqProxy_)
        return false;

    return lhs.txId_ < rhs.txId_;
}

uint256
CanonicalTXSet::accountKey(AccountID const& account)
{
    uint256 ret = beast::zero;
    memcpy(ret.begin(), account.begin(), account.size());
    ret ^= salt_;
    return ret;
}

CanonicalTXSet::Key
CanonicalTXSet::makeKey(
    uint256 const& account,
    STTx const& tx,
    uint256 const& id)
{
    // featureExport: a proof of fees (ttINGEST) has no account, Sequence
    // or Time to be ordered by, only a rival for the one record per spacing
    // (see Ingest.h). It takes the same place by the complement of the
    // leaves it counts, so that a set applies the fullest first and that
    // is the one that lands. The count is the envelope's own field: nothing
    // is parsed to compare two.
    std::optional<std::uint64_t> order;
    if (tx.isTimeSequenced())
        order = tx.getFieldU64(sfTime);
    else if (tx.getTxnType() == ttINGEST)
        order = ~std::uint64_t{tx.getFieldU32(sfTransactionCount)};
    return Key(account, tx.getSeqProxy(), order, id);
}

void
CanonicalTXSet::insert(std::shared_ptr<STTx const> const& txn)
{
    map_.insert(std::make_pair(
        makeKey(
            accountKey(txn->getAccountID(sfAccount)),
            *txn,
            txn->getTransactionID()),
        txn));
}

std::shared_ptr<STTx const>
CanonicalTXSet::popAcctTransaction(std::shared_ptr<STTx const> const& tx)
{
    // Determining the next viable transaction for an account with Tickets:
    //
    //  1. Prioritize transactions with Sequences over transactions with
    //     Tickets.
    //
    //  2. Don't worry about consecutive Sequence numbers.  Creating Tickets
    //     can introduce a discontinuity in Sequence numbers.
    //
    //  3. After handling all transactions with Sequences, return Tickets
    //     with the lowest Ticket ID first.
    //
    //  4. After those, return time-sequenced transactions with the oldest
    //     Time first.
    std::shared_ptr<STTx const> result;
    uint256 const effectiveAccount{accountKey(tx->getAccountID(sfAccount))};

    Key const after = makeKey(effectiveAccount, *tx, beast::zero);
    auto const itrNext{map_.lower_bound(after)};
    if (itrNext != map_.end() &&
        itrNext->first.getAccount() == effectiveAccount)
    {
        result = std::move(itrNext->second);
        map_.erase(itrNext);
    }

    return result;
}

}  // namespace ripple
