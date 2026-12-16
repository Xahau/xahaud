//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 XRPL Labs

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

#include <xrpld/app/consensus/RCLEntropySet.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/digest.h>

#include <algorithm>
#include <exception>

namespace ripple {
namespace entropy_set {

namespace {

// Whether tx is the canonical serialization of a ttENTROPY of acceptable
// size. Sets id to its transaction ID if so.
bool
parse(Slice const& tx, uint256& id)
{
    if (tx.size() > maxTxnBytes || !looksLikeEntropyTx(tx))
        return false;

    try
    {
        SerialIter sit(tx);
        STTx const stx(sit);
        if (stx.getTxnType() != ttENTROPY)
            return false;

        // The ID an STTx reports is that of its canonical serialization. A
        // different ID for these bytes means they are some other encoding of
        // the transaction, which is not what a transaction set would hold.
        id = txID(tx);
        return stx.getTransactionID() == id;
    }
    catch (std::exception const&)
    {
        return false;
    }
}

// Whether a ttENTROPY item is for the ledger with sequence seq.
bool
isFor(SHAMapItem const& item, std::uint32_t seq)
{
    try
    {
        return ledgerSeq(item) == seq;
    }
    catch (std::exception const&)
    {
        return false;
    }
}

}  // namespace

uint256
txID(Slice const& tx)
{
    return sha512Half(HashPrefix::transactionID, tx);
}

bool
looksLikeEntropyTx(Slice const& tx)
{
    // Fields are serialized in canonical order and no transaction field sorts
    // before sfTransactionType (a UINT16 with field code 2). So a serialized
    // transaction always starts with that field's ID, 0x12, followed by the
    // transaction type in big-endian order.
    return tx.size() >= 3 && tx[0] == 0x12 && tx[1] == (ttENTROPY >> 8) &&
        tx[2] == (ttENTROPY & 0xff);
}

boost::intrusive_ptr<SHAMapItem const>
makeItem(Slice const& tx)
{
    uint256 id;
    if (!parse(tx, id))
        return {};
    return make_shamapitem(id, tx);
}

std::uint32_t
ledgerSeq(SHAMapItem const& item)
{
    SerialIter sit(item.slice());
    return STTx(sit).getFieldU32(sfLedgerSequence);
}

bool
isEntropyItem(SHAMapItem const& item)
{
    uint256 id;
    return parse(item.slice(), id) && id == item.key();
}

Txns
entropyTxns(SHAMap const& set)
{
    Txns txns;
    set.visitLeaves(
        [&txns](boost::intrusive_ptr<SHAMapItem const> const& item) {
            if (isEntropyItem(*item))
                txns.push_back(item);
        });
    std::sort(txns.begin(), txns.end(), [](auto const& a, auto const& b) {
        return a->key() < b->key();
    });
    return txns;
}

std::shared_ptr<SHAMap>
withoutEntropy(SHAMap const& set)
{
    auto base = set.snapShot(true);
    for (auto const& tx : entropyTxns(set))
        base->delItem(tx->key());
    return base->snapShot(false);
}

std::shared_ptr<SHAMap>
assemble(SHAMap const& base, Txns const& txns)
{
    auto map = base.snapShot(true);
    for (auto const& tx : txns)
    {
        if (!map->addItem(SHAMapNodeType::tnTRANSACTION_NM, tx))
            return {};
    }
    return map->snapShot(false);
}

std::shared_ptr<SHAMap>
rebuild(SHAMap const& base, Txns const& txns, uint256 const& setHash)
{
    auto set = assemble(base, txns);
    if (!set || set->getHash().as_uint256() != setHash)
        return {};
    return set;
}

uint256
digest(
    uint256 const& prevLedger,
    uint256 const& setHash,
    std::vector<uint256> const& txIDs)
{
    sha512_half_hasher h;
    using beast::hash_append;
    hash_append(h, HashPrefix::entropySet);
    hash_append(h, prevLedger);
    hash_append(h, setHash);
    for (auto const& id : txIDs)
        hash_append(h, id);
    return static_cast<sha512_half_hasher::result_type>(h);
}

uint256
digest(uint256 const& prevLedger, uint256 const& setHash, Txns const& txns)
{
    std::vector<uint256> ids;
    ids.reserve(txns.size());
    for (auto const& tx : txns)
        ids.push_back(tx->key());
    return digest(prevLedger, setHash, ids);
}

uint256
uniqueId(uint256 const& digest, Slice const& publicKey, Slice const& signature)
{
    Serializer s(512);
    s.addBitString(digest);
    s.addVL(publicKey);
    s.addVL(signature);
    return s.getSHA512Half();
}

//------------------------------------------------------------------------------

bool
Assembler::round(uint256 const& prevLedger, std::uint32_t seq)
{
    if (prevLedger == round_ && seq == seq_)
        return false;

    round_ = prevLedger;
    seq_ = seq;
    bases_.clear();
    serial_ = 0;
    sets_.clear();
    txns_.clear();
    candidates_.clear();

    for (auto& pending : pending_)
    {
        pending.tried = 0;
        if (pending.prevLedger == round_)
            learn(pending.txns);
    }
    return true;
}

void
Assembler::push(uint256 const& prevLedger, uint256 const& setHash, Txns txns)
{
    bool const ours = prevLedger == round_;

    // Whatever becomes of the entropy set, its transactions are part of
    // what this round's positions are made of.
    if (ours)
        learn(txns);

    if (ours && sets_.count(setHash) != 0)
        return;

    // Every validator that reaches a position pushes the same content, and
    // each copy gets here. Compare the transactions as well as the hashes: a
    // wrong list signed for a real set hash must not block the right one.
    for (auto const& pending : pending_)
    {
        if (pending.prevLedger == prevLedger && pending.setHash == setHash &&
            std::equal(
                pending.txns.begin(),
                pending.txns.end(),
                txns.begin(),
                txns.end(),
                [](auto const& a, auto const& b) {
                    return a->key() == b->key();
                }))
            return;
    }

    if (pending_.size() >= maxPending)
    {
        auto it = std::find_if(
            pending_.begin(), pending_.end(), [this](auto const& pending) {
                return pending.prevLedger != round_;
            });
        pending_.erase(it != pending_.end() ? it : pending_.begin());
    }

    pending_.push_back(Pending{prevLedger, setHash, std::move(txns)});
}

bool
Assembler::base(SHAMap const& set)
{
    auto const hash = set.getHash().as_uint256();

    // A set is only taken apart again if its base has since made room for
    // newer ones.
    if (auto const it = sets_.find(hash);
        it != sets_.end() && keepBase(it->second))
        return true;

    // A set of another round, such as one acquired for the round before
    // ours that only completed now, is no base for this one: its other
    // transactions are those of another ledger, and its ttENTROPY would
    // spoil every candidate.
    auto const txns = entropyTxns(set);
    if (std::any_of(txns.begin(), txns.end(), [this](auto const& tx) {
            return !isFor(*tx, seq_);
        }))
        return false;

    // We hold the set, so nothing is waiting to build it any more.
    std::erase_if(pending_, [&](auto const& pending) {
        return pending.prevLedger == round_ && pending.setHash == hash;
    });

    learn(txns);

    auto stripped = set.snapShot(true);
    for (auto const& tx : txns)
        stripped->delItem(tx->key());
    stripped = stripped->snapShot(false);

    sets_[hash] = stripped->getHash().as_uint256();
    addBase(std::move(stripped), false);
    return true;
}

void
Assembler::openBase(SHAMap const& set)
{
    // The open ledger holds no pseudo-transactions, but nothing is lost by
    // making sure.
    auto stripped = withoutEntropy(set);
    addBase(std::move(stripped), true);
}

bool
Assembler::addBase(std::shared_ptr<SHAMap> stripped, bool open)
{
    auto const baseHash = stripped->getHash().as_uint256();

    if (open)
    {
        // There is only ever one open-ledger base. The one it replaces is of
        // an open ledger that is gone.
        std::erase_if(bases_, [](auto const& base) { return base.open; });
        if (hasBase(baseHash))
            return false;
    }
    else
    {
        if (keepBase(baseHash))
            return false;
        makeRoom();
    }

    bases_.push_back(Base{++serial_, std::move(stripped), baseHash, 0, open});
    return true;
}

bool
Assembler::keepBase(uint256 const& hash)
{
    auto const it =
        std::find_if(bases_.begin(), bases_.end(), [&](auto const& base) {
            return base.hash == hash;
        });
    if (it == bases_.end())
        return false;

    if (it->open)
    {
        // The open ledger's transactions are those of a set of this round.
        // From here on they are a base like any other, the newest of them,
        // and the next open ledger does not replace them. The serial stays
        // as it is: nothing has to be tried against this base again.
        Base base = std::move(*it);
        base.open = false;
        bases_.erase(it);
        makeRoom();
        bases_.push_back(std::move(base));
    }
    return true;
}

void
Assembler::makeRoom()
{
    auto const counted = [](auto const& base) { return !base.open; };
    if (std::count_if(bases_.begin(), bases_.end(), counted) >=
        static_cast<std::ptrdiff_t>(maxBases))
        bases_.erase(std::find_if(bases_.begin(), bases_.end(), counted));
}

std::vector<std::shared_ptr<SHAMap>>
Assembler::build()
{
    std::vector<std::shared_ptr<SHAMap>> built;

    // The sets validators have named.
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        // Another round's. It waits for that round, or ages out.
        if (it->prevLedger != round_)
        {
            ++it;
            continue;
        }

        std::shared_ptr<SHAMap> set;
        for (auto const& base : bases_)
        {
            if (base.serial <= it->tried)
                continue;
            if ((set = rebuild(*base.set, it->txns, it->setHash)))
            {
                sets_[it->setHash] = base.hash;
                break;
            }
        }

        if (set)
        {
            built.push_back(std::move(set));
            it = pending_.erase(it);
        }
        else
        {
            // The validator's other transactions are in none of our bases.
            it->tried = serial_;
            ++it;
        }
    }

    // The set nobody has named yet: every contribution we know of, on each
    // base. Earlier ones are kept, for validators that had seen less.
    if (!txns_.empty())
    {
        Txns all;
        all.reserve(txns_.size());
        for (auto const& tx : txns_)
            all.push_back(tx.second);

        for (auto& base : bases_)
        {
            if (base.candidateOf == all.size())
                continue;
            base.candidateOf = all.size();

            auto set = assemble(*base.set, all);
            if (!set)
                continue;

            auto const hash = set->getHash().as_uint256();
            if (sets_.count(hash) != 0 || candidate(hash))
                continue;

            if (candidates_.size() >= maxCandidates)
                candidates_.erase(candidates_.begin());
            candidates_.emplace_back(hash, std::move(set));
        }
    }

    return built;
}

std::shared_ptr<SHAMap>
Assembler::candidate(uint256 const& setHash) const
{
    for (auto const& candidate : candidates_)
    {
        if (candidate.first == setHash)
            return candidate.second;
    }
    return {};
}

std::size_t
Assembler::waiting() const
{
    return std::count_if(
        pending_.begin(), pending_.end(), [this](auto const& pending) {
            return pending.prevLedger == round_;
        });
}

void
Assembler::learn(Txns const& txns)
{
    for (auto const& tx : txns)
    {
        if (txns_.size() >= maxTxns)
            return;
        // Only this round's: one for another ledger would never be in a set
        // of this round, and would keep every candidate from matching.
        if (txns_.count(tx->key()) == 0 && isFor(*tx, seq_))
            txns_.emplace(tx->key(), tx);
    }
}

bool
Assembler::hasBase(uint256 const& hash) const
{
    return std::any_of(bases_.begin(), bases_.end(), [&](auto const& base) {
        return base.hash == hash;
    });
}

}  // namespace entropy_set
}  // namespace ripple
