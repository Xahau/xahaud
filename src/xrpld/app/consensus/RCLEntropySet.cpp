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
#include <cstring>
#include <exception>
#include <unordered_map>

namespace ripple {
namespace entropy_set {

namespace {

// Whether tx is the canonical serialization of a close-time transaction of
// acceptable size that says which ledger it is for. Sets id to its
// transaction ID if so.
bool
parse(Slice const& tx, uint256& id)
{
    if (tx.size() > maxTxnBytes || !looksLikeCloseTx(tx))
        return false;

    try
    {
        SerialIter sit(tx);
        STTx const stx(sit);
        // Every one of them is built with the ledger it is for, though not
        // every format insists on it. Without it we could not tell which
        // round it belongs to.
        if (!isCloseType(stx.getTxnType()) ||
            !stx.isFieldPresent(sfLedgerSequence))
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

// Whether a close-time item is for the ledger with sequence seq.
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

// A short ID as it is carried: most significant byte first, so that the
// bytes of a list sort the way the numbers do.
void
addShortID(Blob& to, std::uint64_t id)
{
    for (std::size_t i = shortIDBytes; i-- > 0;)
        to.push_back(static_cast<unsigned char>(id >> (8 * i)));
}

std::uint64_t
readShortID(unsigned char const* p)
{
    std::uint64_t id = 0;
    for (std::size_t i = 0; i < shortIDBytes; ++i)
        id = (id << 8) | p[i];
    return id;
}

bool
sameTxns(Txns const& a, Txns const& b)
{
    return std::equal(
        a.begin(),
        a.end(),
        b.begin(),
        b.end(),
        [](auto const& x, auto const& y) { return x->key() == y->key(); });
}

}  // namespace

std::uint64_t
sipHash24(std::uint64_t k0, std::uint64_t k1, Slice const& data)
{
    auto const rotl = [](std::uint64_t x, int b) {
        return (x << b) | (x >> (64 - b));
    };

    std::uint64_t v0 = 0x736f6d6570736575ULL ^ k0;
    std::uint64_t v1 = 0x646f72616e646f6dULL ^ k1;
    std::uint64_t v2 = 0x6c7967656e657261ULL ^ k0;
    std::uint64_t v3 = 0x7465646279746573ULL ^ k1;

    auto const sipRound = [&] {
        v0 += v1;
        v1 = rotl(v1, 13);
        v1 ^= v0;
        v0 = rotl(v0, 32);
        v2 += v3;
        v3 = rotl(v3, 16);
        v3 ^= v2;
        v0 += v3;
        v3 = rotl(v3, 21);
        v3 ^= v0;
        v2 += v1;
        v1 = rotl(v1, 17);
        v1 ^= v2;
        v2 = rotl(v2, 32);
    };

    std::size_t const size = data.size();
    std::size_t const tail = size % 8;
    unsigned char const* p = data.data();

    // Whole words, least significant byte first.
    for (unsigned char const* const end = p + (size - tail); p != end; p += 8)
    {
        std::uint64_t m = 0;
        for (int i = 0; i < 8; ++i)
            m |= static_cast<std::uint64_t>(p[i]) << (8 * i);
        v3 ^= m;
        sipRound();
        sipRound();
        v0 ^= m;
    }

    // What is left, with the length in the top byte.
    std::uint64_t b = static_cast<std::uint64_t>(size) << 56;
    for (std::size_t i = 0; i < tail; ++i)
        b |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    v3 ^= b;
    sipRound();
    sipRound();
    v0 ^= b;

    v2 ^= 0xff;
    sipRound();
    sipRound();
    sipRound();
    sipRound();
    return v0 ^ v1 ^ v2 ^ v3;
}

ShortIDKey
shortIDKey(uint256 const& prevLedger, uint256 const& setHash)
{
    // Not a digest anybody signs: the tag takes the place of the byte that
    // follows the set hash in digest(), which is 0 or 1.
    auto const h = sha512Half(
        HashPrefix::entropySet, prevLedger, setHash, std::uint8_t{0xff});

    ShortIDKey key{0, 0};
    for (int i = 0; i < 8; ++i)
    {
        key.k0 |= static_cast<std::uint64_t>(h.data()[i]) << (8 * i);
        key.k1 |= static_cast<std::uint64_t>(h.data()[8 + i]) << (8 * i);
    }
    return key;
}

std::uint64_t
shortID(ShortIDKey const& key, uint256 const& txID)
{
    return sipHash24(key.k0, key.k1, Slice(txID.data(), txID.size())) &
        ((std::uint64_t{1} << (8 * shortIDBytes)) - 1);
}

bool
validBaseTxns(Slice const& txns)
{
    if (txns.size() % shortIDBytes != 0 ||
        txns.size() / shortIDBytes > maxBaseTxns)
        return false;

    for (std::size_t at = shortIDBytes; at < txns.size(); at += shortIDBytes)
    {
        if (std::memcmp(
                txns.data() + at - shortIDBytes,
                txns.data() + at,
                shortIDBytes) >= 0)
            return false;
    }
    return true;
}

uint256
txID(Slice const& tx)
{
    return sha512Half(HashPrefix::transactionID, tx);
}

bool
isCloseType(std::uint16_t type)
{
    switch (type)
    {
        case ttENTROPY:
        case ttFEE:
        case ttAMENDMENT:
        case ttUNL_MODIFY:
        case ttUNL_REPORT:
            return true;
        default:
            // Everything else reaches a position through the open ledger,
            // ttCRON and ttEMIT_FAILURE included.
            return false;
    }
}

bool
looksLikeCloseTx(Slice const& tx)
{
    // Fields are serialized in canonical order and no transaction field sorts
    // before sfTransactionType (a UINT16 with field code 2). So a serialized
    // transaction always starts with that field's ID, 0x12, followed by the
    // transaction type in big-endian order.
    return tx.size() >= 3 && tx[0] == 0x12 &&
        isCloseType(static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(tx[1]) << 8) | tx[2]));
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
isCloseItem(SHAMapItem const& item)
{
    uint256 id;
    return parse(item.slice(), id) && id == item.key();
}

Txns
closeTxns(SHAMap const& set)
{
    Txns txns;
    set.visitLeaves(
        [&txns](boost::intrusive_ptr<SHAMapItem const> const& item) {
            if (isCloseItem(*item))
                txns.push_back(item);
        });
    std::sort(txns.begin(), txns.end(), [](auto const& a, auto const& b) {
        return a->key() < b->key();
    });
    return txns;
}

std::shared_ptr<SHAMap>
withoutCloseTxns(SHAMap const& set)
{
    auto base = set.snapShot(true);
    for (auto const& tx : closeTxns(set))
        base->delItem(tx->key());
    return base->snapShot(false);
}

Split
split(SHAMap const& set)
{
    Split result;
    result.txns = closeTxns(set);

    auto base = set.snapShot(true);
    for (auto const& tx : result.txns)
        base->delItem(tx->key());
    result.base = base->snapShot(false);
    return result;
}

BaseInfo
describe(SHAMap const& base, ShortIDKey const& key, bool list)
{
    BaseInfo info;
    info.hash = base.getHash().as_uint256();
    if (!list)
        return info;

    std::vector<std::uint64_t> ids;
    base.visitLeaves([&](boost::intrusive_ptr<SHAMapItem const> const& item) {
        if (ids.size() <= maxBaseTxns)
            ids.push_back(shortID(key, item->key()));
    });
    if (ids.size() > maxBaseTxns)
        return info;

    // Two transactions with the same short ID could not be told apart by a
    // receiver. With a key nobody could aim for that takes chance, about one
    // base of this size in ten million: it is named by its hash alone.
    std::sort(ids.begin(), ids.end());
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end())
        return info;

    info.txns.reserve(ids.size() * shortIDBytes);
    for (auto const id : ids)
        addShortID(info.txns, id);
    return info;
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
    std::vector<uint256> const& txIDs,
    BaseInfo const* base)
{
    sha512_half_hasher h;
    using beast::hash_append;
    hash_append(h, HashPrefix::entropySet);
    hash_append(h, prevLedger);
    hash_append(h, setHash);

    // What is said about the base comes before the transaction IDs and
    // carries its own length, so that no two entropy sets hash the same
    // bytes: the IDs are whatever follows.
    hash_append(h, std::uint8_t(base ? 1 : 0));
    if (base)
    {
        hash_append(h, base->hash);
        hash_append(h, static_cast<std::uint32_t>(base->txns.size()));
        if (!base->txns.empty())
            h(base->txns.data(), base->txns.size());
    }

    for (auto const& id : txIDs)
        hash_append(h, id);
    return static_cast<sha512_half_hasher::result_type>(h);
}

uint256
digest(
    uint256 const& prevLedger,
    uint256 const& setHash,
    Txns const& txns,
    BaseInfo const* base)
{
    std::vector<uint256> ids;
    ids.reserve(txns.size());
    for (auto const& tx : txns)
        ids.push_back(tx->key());
    return digest(prevLedger, setHash, ids, base);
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
    pool_.clear();
    described_.clear();
    pushed_.clear();

    for (auto& pending : pending_)
    {
        pending.tried = 0;
        if (pending.prevLedger == round_)
        {
            learn(pending.txns);
            note(pending);
        }
    }
    return true;
}

void
Assembler::push(
    uint256 const& prevLedger,
    uint256 const& setHash,
    Txns txns,
    std::optional<BaseInfo> base)
{
    bool const ours = prevLedger == round_;

    Pending incoming{prevLedger, setHash, std::move(txns), std::move(base)};

    // Whatever becomes of the entropy set, its transactions are part of
    // what this round's positions are made of.
    if (ours)
    {
        learn(incoming.txns);
        note(incoming);
    }

    if (ours && sets_.count(setHash) != 0)
        return;

    // Every validator that reaches a position pushes the same content, and
    // each copy gets here. Compare the transactions as well as the hashes: a
    // wrong list signed for a real set hash must not block the right one.
    // The same goes for the base: one that names another base, or none, is
    // kept beside the one we have.
    for (auto& pending : pending_)
    {
        if (pending.prevLedger != prevLedger || pending.setHash != setHash ||
            !sameTxns(pending.txns, incoming.txns) ||
            pending.base.has_value() != incoming.base.has_value() ||
            (pending.base && pending.base->hash != incoming.base->hash))
            continue;

        // The same entropy set. If this copy lists the transactions of the
        // base and the one we have does not, keep the list: for our round
        // it has been noted above, for another it has to wait with the
        // entropy set.
        if (pending.base && pending.base->txns.empty() &&
            !incoming.base->txns.empty())
            pending.base = std::move(incoming.base);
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

    pending_.push_back(std::move(incoming));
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
    // transactions are those of another ledger, and its close-time transactions
    // would spoil every candidate.
    auto const txns = closeTxns(set);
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
    // The open ledger holds no close-time transactions, but nothing is lost
    // by making sure.
    auto stripped = withoutCloseTxns(set);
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

    // What entropy sets that list their base's transactions are built from.
    stripped->visitLeaves(
        [this](boost::intrusive_ptr<SHAMapItem const> const& item) {
            if (pool_.size() < maxPool)
                pool_.emplace(item->key(), item);
        });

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

    // The sets validators have named. Those built in this call, with the
    // transactions they were built from.
    std::map<uint256, Txns> done;
    for (auto it = pending_.begin(); it != pending_.end();)
    {
        // Another round's. It waits for that round, or ages out.
        if (it->prevLedger != round_)
        {
            ++it;
            continue;
        }

        // Another copy of an entropy set we just built from, which said
        // something else about its base.
        if (auto const was = done.find(it->setHash);
            was != done.end() && sameTxns(was->second, it->txns))
        {
            it = pending_.erase(it);
            continue;
        }

        std::shared_ptr<SHAMap> set;
        bool never = false;
        if (it->base)
        {
            // It names its base: we hold it, can put it together from the
            // transactions listed for it, or have to wait.
            if (auto const base = findBase(it->base->hash))
            {
                if ((set = rebuild(*base->set, it->txns, it->setHash)))
                    sets_[it->setHash] = base->hash;
                else
                    never = true;
            }
        }
        else
        {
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
        }

        if (set)
        {
            built.push_back(std::move(set));
            done.emplace(it->setHash, std::move(it->txns));
            it = pending_.erase(it);
        }
        else if (never)
        {
            // Its transactions on the base it names are not the set it
            // names, and nothing we get hold of later changes that.
            it = pending_.erase(it);
        }
        else
        {
            // The validator's other transactions are in none of our bases.
            it->tried = serial_;
            ++it;
        }
    }

    // Copies of an entropy set we built from that came before it in the
    // list: ones that named a base we do not hold, or carried other
    // transactions for the same set. We hold the set now, so nothing is
    // waiting to build it any more (as in base()). Left behind, they would
    // count as waiting, and as starved, for the rest of the round.
    if (!done.empty())
    {
        std::erase_if(pending_, [&](auto const& pending) {
            return pending.prevLedger == round_ &&
                done.count(pending.setHash) != 0;
        });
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

std::size_t
Assembler::starved() const
{
    return std::count_if(
        pending_.begin(), pending_.end(), [this](auto const& pending) {
            if (pending.prevLedger != round_ || !pending.base ||
                heldBase(pending.base->hash))
                return false;
            auto const it = described_.find(pending.base->hash);
            return it != described_.end() && it->second.starved;
        });
}

bool
Assembler::described(uint256 const& prevLedger, uint256 const& baseHash) const
{
    return prevLedger == round_ && described_.count(baseHash) != 0;
}

bool
Assembler::pushed(uint256 const& prevLedger, uint256 const& content) const
{
    return prevLedger == round_ && pushed_.count(content) != 0;
}

void
Assembler::sent(
    uint256 const& prevLedger,
    uint256 const& content,
    std::optional<uint256> const& listed)
{
    if (prevLedger != round_)
        return;

    if (pushed_.size() < maxPending)
        pushed_.insert(content);

    // We hold the base we listed, so the list itself is not needed.
    if (listed && described_.size() < maxPending)
        described_.emplace(*listed, Listed{});
}

uint256
Assembler::contentOf(
    uint256 const& prevLedger,
    uint256 const& setHash,
    Txns const& txns,
    uint256 const& baseHash)
{
    BaseInfo const base{baseHash, {}};
    return digest(prevLedger, setHash, txns, &base);
}

void
Assembler::note(Pending const& pending)
{
    // Bounded like the entropy sets themselves: a validator pushing more
    // than a round can hold costs it the savings these are for.
    if (pushed_.size() < maxPending)
    {
        // One that says nothing about its base goes by its digest.
        pushed_.insert(
            pending.base
                ? contentOf(
                      pending.prevLedger,
                      pending.setHash,
                      pending.txns,
                      pending.base->hash)
                : digest(pending.prevLedger, pending.setHash, pending.txns));
    }

    if (!pending.base || pending.base->txns.empty())
        return;

    // The first list for a base is the one kept, unless it is the note that
    // we listed the base ourselves or it turned out wrong.
    auto const it = described_.find(pending.base->hash);
    if (it == described_.end())
    {
        if (described_.size() < maxPending)
            described_.emplace(
                pending.base->hash,
                Listed{pending.setHash, pending.base->txns});
    }
    else if (it->second.txns.empty() || it->second.wrong)
    {
        it->second = Listed{pending.setHash, pending.base->txns};
    }
}

Assembler::Base const*
Assembler::heldBase(uint256 const& hash) const
{
    for (auto const& base : bases_)
    {
        if (base.hash == hash)
            return &base;
    }
    return nullptr;
}

Assembler::Base const*
Assembler::findBase(uint256 const& hash)
{
    if (auto const base = heldBase(hash))
        return base;

    // An empty base needs no list: its hash is zero.
    if (hash.isZero())
    {
        Listed empty;
        return reconstruct(hash, empty) ? heldBase(hash) : nullptr;
    }

    auto const it = described_.find(hash);
    if (it == described_.end() || it->second.txns.empty() || it->second.wrong)
        return nullptr;

    // Again only once we hold a transaction we did not.
    if (it->second.triedPool == pool_.size() + 1)
        return nullptr;

    return reconstruct(hash, it->second) ? heldBase(hash) : nullptr;
}

bool
Assembler::reconstruct(uint256 const& hash, Listed& listed)
{
    // A set is made from one we have. Without any, try again once there is
    // one.
    if (bases_.empty())
        return false;

    Txns want;
    if (!listed.txns.empty())
    {
        auto const key = shortIDKey(round_, listed.setHash);

        // What we hold, by the short IDs that entropy set used. Two of ours
        // with the same short ID cannot be told apart: neither is used.
        std::
            unordered_map<std::uint64_t, boost::intrusive_ptr<SHAMapItem const>>
                held;
        held.reserve(pool_.size());
        for (auto const& tx : pool_)
        {
            auto const [it, fresh] =
                held.emplace(shortID(key, tx.first), tx.second);
            if (!fresh)
                it->second = nullptr;
        }

        want.reserve(listed.txns.size() / shortIDBytes);
        for (std::size_t at = 0; at < listed.txns.size(); at += shortIDBytes)
        {
            auto const it = held.find(readShortID(listed.txns.data() + at));
            if (it == held.end() || !it->second)
            {
                // A transaction we have not had in any base. Wait for it.
                listed.triedPool = pool_.size() + 1;
                listed.starved = true;
                return false;
            }
            want.push_back(it->second);
        }
    }
    listed.starved = false;

    // Our newest base, less what the validator's does not hold, plus what
    // ours does not.
    auto const& from = *bases_.back().set;
    std::set<uint256> missing;
    for (auto const& tx : want)
        missing.insert(tx->key());

    std::vector<uint256> extra;
    from.visitLeaves([&](boost::intrusive_ptr<SHAMapItem const> const& item) {
        if (missing.erase(item->key()) == 0)
            extra.push_back(item->key());
    });

    auto map = from.snapShot(true);
    for (auto const& id : extra)
        map->delItem(id);
    for (auto const& tx : want)
    {
        if (missing.count(tx->key()) != 0)
            map->addItem(SHAMapNodeType::tnTRANSACTION_NM, tx);
    }
    map = map->snapShot(false);

    if (map->getHash().as_uint256() != hash)
    {
        // Not the base it names: the list is wrong, or one of ours shares a
        // short ID with a transaction we do not hold. Either way the list
        // is of no more use.
        listed.wrong = true;
        return false;
    }

    addBase(std::move(map), false);
    return true;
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
    return heldBase(hash) != nullptr;
}

}  // namespace entropy_set
}  // namespace ripple
