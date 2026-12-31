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

#include <test/shamap/common.h>
#include <test/unit_test/SuiteJournal.h>
#include <xrpld/app/consensus/RCLEntropySet.h>
#include <xrpld/shamap/SHAMap.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Seed.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/digest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace ripple {
namespace test {

/** The helpers behind TMEntropySet (featureRNG): choosing the ttENTROPY
    transactions of a transaction set, and building a validator's transaction
    set from them and the rest of our own.
*/
class RCLEntropySet_test : public beast::unit_test::suite
{
    static Blob
    serialize(STTx const& tx)
    {
        Serializer s;
        tx.add(s);
        return s.getData();
    }

    // What RCLConsensus::Adaptor::makeEntropyTx builds for validator n.
    static Blob
    entropyTx(std::uint32_t seq, std::uint32_t n, bool reveal = true)
    {
        auto const pk =
            generateKeyPair(
                KeyType::ed25519, generateSeed("validator" + std::to_string(n)))
                .first;
        return serialize(STTx(ttENTROPY, [&](auto& obj) {
            obj.setFieldU32(sfLedgerSequence, seq);
            obj.setFieldVL(sfPublicKey, pk.slice());
            obj.setFieldH256(sfNextRandomDigest, sha512Half(n, seq));
            if (reveal)
                obj.setFieldH256(sfRandomData, sha512Half(seq, n));
        }));
    }

    // Any other transaction a position may hold. This one is a
    // pseudo-transaction too, but one that every server puts into its open
    // ledger, so it is not one a validator adds when it closes.
    static Blob
    otherTx(std::uint32_t seq, std::uint32_t n)
    {
        return serialize(STTx(ttEMIT_FAILURE, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfTransactionHash, sha512Half(n));
            obj.setFieldU32(sfLedgerSequence, seq);
        }));
    }

    // The votes validators add to their positions on a flag ledger.
    static Blob
    amendmentTx(std::uint32_t seq, std::uint32_t n)
    {
        return serialize(STTx(ttAMENDMENT, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfAmendment, sha512Half(n));
            obj.setFieldU32(sfLedgerSequence, seq);
        }));
    }

    static Blob
    feeTx(std::uint32_t seq, std::uint32_t n, bool withSeq = true)
    {
        return serialize(STTx(ttFEE, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            if (withSeq)
                obj.setFieldU32(sfLedgerSequence, seq);
            obj.setFieldU32(sfReserveBase, 1000000 + n);
            obj.setFieldU32(sfReserveIncrement, 200000);
        }));
    }

    static Blob
    unlModifyTx(std::uint32_t seq, std::uint32_t n)
    {
        auto const pk =
            generateKeyPair(
                KeyType::ed25519, generateSeed("validator" + std::to_string(n)))
                .first;
        return serialize(STTx(ttUNL_MODIFY, [&](auto& obj) {
            obj.setFieldU8(sfUNLModifyDisabling, 1);
            obj.setFieldU32(sfLedgerSequence, seq);
            obj.setFieldVL(sfUNLModifyValidator, pk.slice());
        }));
    }

    static Blob
    unlReportTx(std::uint32_t seq, std::uint32_t n)
    {
        auto const pk =
            generateKeyPair(
                KeyType::ed25519, generateSeed("validator" + std::to_string(n)))
                .first;
        return serialize(STTx(ttUNL_REPORT, [&](auto& obj) {
            obj.set(([&]() {
                auto inner = std::make_unique<STObject>(sfActiveValidator);
                inner->setFieldVL(sfPublicKey, pk.slice());
                return inner;
            })());
            obj.setFieldU32(sfLedgerSequence, seq);
        }));
    }

    static Blob
    cronTx(std::uint32_t seq, std::uint32_t n)
    {
        return serialize(STTx(ttCRON, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setAccountID(sfOwner, AccountID(n));
            obj.setFieldU32(sfLedgerSequence, seq);
        }));
    }

    static boost::intrusive_ptr<SHAMapItem const>
    item(Blob const& tx)
    {
        return make_shamapitem(entropy_set::txID(makeSlice(tx)), makeSlice(tx));
    }

    // A transaction set, built the way RCLConsensus::Adaptor::onClose does.
    static std::shared_ptr<SHAMap>
    makeSet(Family& f, std::vector<Blob> const& txs)
    {
        auto set = std::make_shared<SHAMap>(SHAMapType::TRANSACTION, f);
        set->setUnbacked();
        for (auto const& tx : txs)
            set->addItem(SHAMapNodeType::tnTRANSACTION_NM, item(tx));
        return set->snapShot(false);
    }

    static uint256
    hashOf(std::shared_ptr<SHAMap> const& set)
    {
        return set->getHash().as_uint256();
    }

    void
    testTransactions()
    {
        testcase("Transactions");
        using namespace entropy_set;

        Blob const tx = entropyTx(7, 1);

        // looksLikeCloseTx hard-codes how a serialized ttENTROPY starts.
        {
            Serializer s;
            s.addFieldID(
                sfTransactionType.fieldType, sfTransactionType.fieldValue);
            s.add16(ttENTROPY);
            BEAST_EXPECT(s.size() == 3);
            BEAST_EXPECT(
                tx.size() > 3 && std::memcmp(tx.data(), s.data(), 3) == 0);
        }

        for (bool const reveal : {true, false})
        {
            Blob const e = entropyTx(7, 2, reveal);
            BEAST_EXPECT(e.size() <= maxTxnBytes);
            BEAST_EXPECT(looksLikeCloseTx(makeSlice(e)));

            auto const made = makeItem(makeSlice(e));
            if (BEAST_EXPECT(made))
            {
                SerialIter sit(makeSlice(e));
                BEAST_EXPECT(made->key() == STTx(sit).getTransactionID());
                BEAST_EXPECT(made->key() == txID(makeSlice(e)));
                BEAST_EXPECT(made->slice() == makeSlice(e));
                BEAST_EXPECT(isCloseItem(*made));
                BEAST_EXPECT(ledgerSeq(*made) == 7);
            }
        }

        // another transaction type
        {
            Blob const other = otherTx(7, 1);
            BEAST_EXPECT(!looksLikeCloseTx(makeSlice(other)));
            BEAST_EXPECT(!makeItem(makeSlice(other)));
            BEAST_EXPECT(!isCloseItem(*item(other)));
        }

        // too short to tell
        BEAST_EXPECT(!looksLikeCloseTx(Slice(tx.data(), 2)));
        BEAST_EXPECT(!makeItem(Slice{}));

        // starts like one, but does not deserialize
        {
            Blob truncated(tx.begin(), tx.end() - 1);
            BEAST_EXPECT(looksLikeCloseTx(makeSlice(truncated)));
            BEAST_EXPECT(!makeItem(makeSlice(truncated)));
            BEAST_EXPECT(!isCloseItem(*item(truncated)));
        }

        // bytes after the transaction
        {
            Blob padded = tx;
            padded.push_back(0);
            BEAST_EXPECT(!makeItem(makeSlice(padded)));
        }

        // larger than an entropy set may carry
        {
            Blob large = tx;
            large.resize(maxTxnBytes + 1);
            BEAST_EXPECT(!makeItem(makeSlice(large)));
        }

        // an item filed under some other key is not one makeItem made
        BEAST_EXPECT(!isCloseItem(*make_shamapitem(uint256{1}, makeSlice(tx))));
    }

    void
    testSets()
    {
        testcase("Transaction sets");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        std::vector<Blob> const others{
            otherTx(seq, 1), otherTx(seq, 2), otherTx(seq, 3)};
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        Blob const e3 = entropyTx(seq, 3, false);

        auto const with = [&](std::vector<Blob> txs,
                              std::vector<Blob> const& entropy) {
            txs.insert(txs.end(), entropy.begin(), entropy.end());
            return makeSet(f, txs);
        };

        // A validator's initial position holds its own contribution, a
        // merged position everybody's, an observer's none.
        auto const observer = makeSet(f, others);
        auto const ours = with(others, {e1});
        auto const theirs = with(others, {e2});
        auto const merged = with(others, {e1, e2, e3});

        // closeTxns: only the ttENTROPY transactions, ordered by ID
        {
            BEAST_EXPECT(closeTxns(*observer).empty());

            auto const txns = closeTxns(*merged);
            if (BEAST_EXPECT(txns.size() == 3))
            {
                BEAST_EXPECT(txns[0]->key() < txns[1]->key());
                BEAST_EXPECT(txns[1]->key() < txns[2]->key());
                for (Blob const& e : {e1, e2, e3})
                {
                    BEAST_EXPECT(
                        std::count_if(
                            txns.begin(), txns.end(), [&e](auto const& tx) {
                                return tx->slice() == makeSlice(e);
                            }) == 1);
                }
            }
        }

        // withoutCloseTxns: the same base whichever position we start from
        auto const base = withoutCloseTxns(*ours);
        BEAST_EXPECT(hashOf(base) == hashOf(observer));
        BEAST_EXPECT(hashOf(withoutCloseTxns(*observer)) == hashOf(observer));
        BEAST_EXPECT(hashOf(withoutCloseTxns(*merged)) == hashOf(observer));
        // and the position it came from is left alone
        BEAST_EXPECT(hashOf(ours) == hashOf(with(others, {e1})));

        // rebuild: another validator's initial position, and a merged one
        for (auto const& target : {theirs, merged, ours})
        {
            auto const set = rebuild(*base, closeTxns(*target), hashOf(target));
            if (BEAST_EXPECT(set))
            {
                BEAST_EXPECT(hashOf(set) == hashOf(target));
                BEAST_EXPECT(
                    closeTxns(*set).size() == closeTxns(*target).size());
            }
            // the base can be used again
            BEAST_EXPECT(hashOf(base) == hashOf(observer));
        }

        // not the set that was named
        BEAST_EXPECT(!rebuild(*base, closeTxns(*theirs), hashOf(merged)));
        BEAST_EXPECT(!rebuild(*base, closeTxns(*merged), hashOf(theirs)));
        BEAST_EXPECT(!rebuild(*base, {}, hashOf(theirs)));

        // our other transactions differ from the validator's
        {
            auto const fewer = makeSet(f, {others[0], others[1]});
            BEAST_EXPECT(!rebuild(*fewer, closeTxns(*theirs), hashOf(theirs)));

            std::vector<Blob> more = others;
            more.push_back(otherTx(seq, 4));
            BEAST_EXPECT(!rebuild(
                *makeSet(f, more), closeTxns(*theirs), hashOf(theirs)));
        }

        // a base that still holds one of the transactions
        BEAST_EXPECT(!rebuild(*ours, closeTxns(*merged), hashOf(merged)));

        // a quiet ledger: nothing but entropy
        {
            auto const empty = makeSet(f, {});
            auto const quiet = makeSet(f, {e1, e2});
            BEAST_EXPECT(hashOf(empty).isZero());
            BEAST_EXPECT(hashOf(withoutCloseTxns(*quiet)).isZero());

            auto const set = rebuild(*empty, closeTxns(*quiet), hashOf(quiet));
            BEAST_EXPECT(set && hashOf(set) == hashOf(quiet));
        }

        // Something that only starts like a ttENTROPY is not one: both
        // sides leave it with the other transactions.
        {
            Blob junk(e1.begin(), e1.end() - 1);
            std::vector<Blob> othersAndJunk = others;
            othersAndJunk.push_back(junk);

            auto const target = with(othersAndJunk, {e2});
            auto const txns = closeTxns(*target);
            BEAST_EXPECT(txns.size() == 1);

            auto const junkBase = withoutCloseTxns(*with(othersAndJunk, {e1}));
            BEAST_EXPECT(hashOf(junkBase) == hashOf(makeSet(f, othersAndJunk)));
            BEAST_EXPECT(rebuild(*junkBase, txns, hashOf(target)));
            BEAST_EXPECT(!rebuild(*base, txns, hashOf(target)));
        }
    }

    void
    testDigest()
    {
        testcase("Digest");
        using namespace entropy_set;

        uint256 const prev = sha512Half(1);
        uint256 const set = sha512Half(2);

        Txns const txns{
            makeItem(makeSlice(entropyTx(7, 1))),
            makeItem(makeSlice(entropyTx(7, 2)))};
        if (!BEAST_EXPECT(txns[0] && txns[1]))
            return;
        std::vector<uint256> const ids{txns[0]->key(), txns[1]->key()};

        uint256 const d = digest(prev, set, ids);
        BEAST_EXPECT(d == digest(prev, set, txns));

        // every field counts, and so does the order
        BEAST_EXPECT(d != digest(set, prev, ids));
        BEAST_EXPECT(d != digest(sha512Half(3), set, ids));
        BEAST_EXPECT(d != digest(prev, sha512Half(3), ids));
        BEAST_EXPECT(d != digest(prev, set, std::vector<uint256>{ids[0]}));
        BEAST_EXPECT(
            d != digest(prev, set, std::vector<uint256>{ids[1], ids[0]}));

        // signed and checked like a proposal
        auto const [pk, sk] = randomKeyPair(KeyType::secp256k1);
        auto const sig = signDigest(pk, sk, d);
        BEAST_EXPECT(verifyDigest(pk, d, sig, false));
        BEAST_EXPECT(!verifyDigest(pk, digest(set, prev, ids), sig, false));

        // one message, one ID: the content alone does not identify it
        auto const [pk2, sk2] = randomKeyPair(KeyType::secp256k1);
        auto const sig2 = signDigest(pk2, sk2, d);
        uint256 const id = uniqueId(d, pk.slice(), sig);
        BEAST_EXPECT(id == uniqueId(d, pk.slice(), sig));
        BEAST_EXPECT(id != uniqueId(d, pk2.slice(), sig2));
        BEAST_EXPECT(id != uniqueId(d, pk.slice(), sig2));
        BEAST_EXPECT(id != uniqueId(digest(set, prev, ids), pk.slice(), sig));
    }

    // The transaction set items of serialized transactions, ordered by ID
    // as an entropy set carries them.
    static entropy_set::Txns
    items(std::vector<Blob> const& txs)
    {
        entropy_set::Txns txns;
        for (auto const& tx : txs)
            txns.push_back(item(tx));
        std::sort(txns.begin(), txns.end(), [](auto const& a, auto const& b) {
            return a->key() < b->key();
        });
        return txns;
    }

    static std::vector<Blob>
    with(std::vector<Blob> txs, std::vector<Blob> const& more)
    {
        txs.insert(txs.end(), more.begin(), more.end());
        return txs;
    }

    void
    testAssemblerBases()
    {
        testcase("Assembler: bases");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);

        // Validators 1 and 2 hold the transactions we hold. Validators 3
        // and 4 hold one more.
        std::vector<Blob> const ours{otherTx(seq, 1), otherTx(seq, 2)};
        std::vector<Blob> const theirs = with(ours, {otherTx(seq, 3)});
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        Blob const e3 = entropyTx(seq, 3);
        Blob const e4 = entropyTx(seq, 4);
        auto const p1 = makeSet(f, with(ours, {e1}));
        auto const p2 = makeSet(f, with(ours, {e2}));
        auto const p3 = makeSet(f, with(theirs, {e3}));
        auto const p4 = makeSet(f, with(theirs, {e4}));

        Assembler a;
        BEAST_EXPECT(a.round(prev, seq));
        BEAST_EXPECT(!a.round(prev, seq));

        // Entropy sets with nothing to build them from yet.
        a.push(prev, hashOf(p1), items({e1}));
        a.push(prev, hashOf(p3), items({e3}));
        BEAST_EXPECT(a.waiting() == 2);
        BEAST_EXPECT(a.known() == 2);
        BEAST_EXPECT(a.build().empty());

        // Our own position, without a contribution of ours.
        a.base(*makeSet(f, ours));
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p1));
        }
        BEAST_EXPECT(a.waiting() == 1);

        // each set is returned once
        BEAST_EXPECT(a.build().empty());

        // One that arrives later is built from the base we have.
        a.push(prev, hashOf(p2), items({e2}));
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p2));
        }

        // and is not waited for again when another validator pushes it
        a.push(prev, hashOf(p2), items({e2}));
        BEAST_EXPECT(a.waiting() == 1);

        // Validator 4's cannot be built from our transactions either.
        a.push(prev, hashOf(p4), items({e4}));
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.waiting() == 2);

        // Validator 3's set is acquired from a peer. Nothing waits to build
        // it any more, and what it holds besides ttENTROPY is what
        // validator 4's set is built from.
        a.base(*p3);
        BEAST_EXPECT(a.waiting() == 1);
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p4));
        }
        BEAST_EXPECT(a.waiting() == 0);
        BEAST_EXPECT(a.known() == 4);

        // Sets we have seen before change nothing.
        a.base(*p3);
        a.base(*p4);
        a.base(*makeSet(f, ours));
        BEAST_EXPECT(a.build().empty());

        // A set that is not the one named is never built, and does not get
        // in the way of the entropy set that is right.
        {
            Assembler b;
            b.round(prev, seq);
            b.base(*makeSet(f, ours));
            uint256 const named = sha512Half(hashOf(p1));
            b.push(prev, named, items({e1}));
            b.push(prev, hashOf(p1), items({e2}));
            BEAST_EXPECT(b.build().empty());
            BEAST_EXPECT(b.waiting() == 2);
            BEAST_EXPECT(!b.candidate(named));

            b.push(prev, hashOf(p1), items({e1}));
            auto const built = b.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p1));
            // The wrong one for that set goes with it: we hold the set.
            // The one for a set nobody can build is still waiting.
            BEAST_EXPECT(b.waiting() == 1);
            BEAST_EXPECT(b.build().empty());
            BEAST_EXPECT(b.waiting() == 1);
        }

        // The oldest base makes room for a newer one, and comes back when
        // its set is seen again.
        {
            Assembler b;
            b.round(prev, seq);
            auto const first = makeSet(f, ours);
            b.base(*first);
            for (std::uint32_t i = 0; i < Assembler::maxBases; ++i)
                b.base(*makeSet(f, with(ours, {otherTx(seq, 100 + i)})));

            b.push(prev, hashOf(p1), items({e1}));
            BEAST_EXPECT(b.build().empty());

            b.base(*first);
            auto const built = b.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p1));
        }
    }

    void
    testAssemblerCandidates()
    {
        testcase("Assembler: candidates");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);

        std::vector<Blob> const ours{otherTx(seq, 1), otherTx(seq, 2)};
        std::vector<Blob> const theirs = with(ours, {otherTx(seq, 3)});
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        Blob const e3 = entropyTx(seq, 3);
        Blob const e4 = entropyTx(seq, 4);

        auto const hashWith = [&](std::vector<Blob> const& txs,
                                  std::vector<Blob> const& entropy) {
            return hashOf(makeSet(f, with(txs, entropy)));
        };

        Assembler a;
        a.round(prev, seq);

        // A server that does not validate: its position holds no ttENTROPY,
        // and nothing can be said about what the round will agree on.
        a.base(*makeSet(f, ours));
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.known() == 0);
        BEAST_EXPECT(!a.candidate(hashWith(ours, {})));

        // The first validator's initial position. The set with every
        // contribution we know of is that position, which we hold.
        a.push(prev, hashWith(ours, {e1}), items({e1}));
        BEAST_EXPECT(a.build().size() == 1);
        BEAST_EXPECT(!a.candidate(hashWith(ours, {e1})));

        // The second. Nobody has proposed the two merged, or pushed an
        // entropy set for that, but the set is ready for whoever does.
        a.push(prev, hashWith(ours, {e2}), items({e2}));
        BEAST_EXPECT(a.build().size() == 1);
        {
            auto const merged = hashWith(ours, {e1, e2});
            auto const set = a.candidate(merged);
            BEAST_EXPECT(set && hashOf(set) == merged);
        }

        // The third. The set for validators that have seen all three is
        // ready, and the one for those that had only seen two still is.
        a.push(prev, hashWith(ours, {e3}), items({e3}));
        BEAST_EXPECT(a.build().size() == 1);
        BEAST_EXPECT(a.candidate(hashWith(ours, {e1, e2, e3})));
        BEAST_EXPECT(a.candidate(hashWith(ours, {e1, e2})));

        // Combinations we never held are left to their entropy sets,
        BEAST_EXPECT(!a.candidate(hashWith(ours, {e2, e3})));

        // which build them like any other position.
        a.push(prev, hashWith(ours, {e2, e3}), items({e2, e3}));
        {
            auto const built = a.build();
            BEAST_EXPECT(
                built.size() == 1 &&
                hashOf(built[0]) == hashWith(ours, {e2, e3}));
        }

        // A set acquired from a peer tells us of a fourth contribution and
        // of other transactions. There is a candidate for each base.
        a.base(*makeSet(f, with(theirs, {e4})));
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.known() == 4);
        BEAST_EXPECT(a.candidate(hashWith(ours, {e1, e2, e3, e4})));
        BEAST_EXPECT(a.candidate(hashWith(theirs, {e1, e2, e3, e4})));
        BEAST_EXPECT(a.candidate(hashWith(ours, {e1, e2, e3})));

        // nothing new, nothing built
        BEAST_EXPECT(a.build().empty());

        // A validator's own position holds its own contribution, which is
        // part of the candidate like any other.
        {
            Assembler b;
            b.round(prev, seq);
            b.base(*makeSet(f, with(ours, {e1})));
            BEAST_EXPECT(b.build().empty());
            BEAST_EXPECT(b.known() == 1);
            BEAST_EXPECT(!b.candidate(hashWith(ours, {e1})));

            b.push(prev, hashWith(ours, {e2}), items({e2}));
            BEAST_EXPECT(b.build().size() == 1);
            BEAST_EXPECT(b.candidate(hashWith(ours, {e1, e2})));
        }

        // Only so many candidates are kept, oldest out first.
        {
            Assembler b;
            b.round(prev, seq);
            b.base(*makeSet(f, ours));

            std::vector<Blob> entropy;
            std::vector<uint256> hashes;
            for (std::uint32_t i = 0; i < Assembler::maxCandidates + 2; ++i)
            {
                entropy.push_back(entropyTx(seq, 100 + i));
                hashes.push_back(hashWith(ours, entropy));
                // a merged position, pushed for some other base
                b.push(prev, sha512Half(i, prev), items(entropy));
                BEAST_EXPECT(b.build().empty());
                BEAST_EXPECT(b.candidate(hashes.back()));
            }
            BEAST_EXPECT(!b.candidate(hashes[0]));
            BEAST_EXPECT(!b.candidate(hashes[1]));
            BEAST_EXPECT(b.candidate(hashes[2]));
        }
    }

    void
    testAssemblerRounds()
    {
        testcase("Assembler: rounds");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);
        uint256 const next = sha512Half(seq + 1);

        std::vector<Blob> const ours{otherTx(seq, 1)};
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        Blob const e3 = entropyTx(seq, 3);
        auto const base = makeSet(f, ours);
        auto const p1 = makeSet(f, with(ours, {e1}));
        auto const p2 = makeSet(f, with(ours, {e2}));
        auto const p3 = makeSet(f, with(ours, {e3}));
        auto const merged = hashOf(makeSet(f, with(ours, {e1, e2})));

        // The next round's: a ttENTROPY is for the ledger the round builds.
        std::vector<Blob> const oursNext{otherTx(seq + 1, 1)};
        Blob const n1 = entropyTx(seq + 1, 1);
        Blob const n2 = entropyTx(seq + 1, 2);
        auto const baseNext = makeSet(f, oursNext);
        auto const q1 = makeSet(f, with(oursNext, {n1}));
        auto const q2 = makeSet(f, with(oursNext, {n2}));

        {
            Assembler a;
            a.round(prev, seq);
            a.base(*base);

            // A validator that is ahead of us. Its entropy set is kept for
            // its round, and is no part of ours even though it would fit.
            a.push(next, hashOf(q1), items({n1}));
            BEAST_EXPECT(a.waiting() == 0);
            BEAST_EXPECT(a.known() == 0);
            BEAST_EXPECT(a.build().empty());

            a.push(prev, hashOf(p2), items({e2}));
            a.push(prev, hashOf(p3), items({e3}));
            BEAST_EXPECT(a.build().size() == 2);
            BEAST_EXPECT(a.known() == 2);
            BEAST_EXPECT(a.candidate(hashOf(makeSet(f, with(ours, {e2, e3})))));

            // The next round. What we knew and built is gone, and what was
            // pushed ahead of the round is there from the start.
            BEAST_EXPECT(a.round(next, seq + 1));
            BEAST_EXPECT(a.waiting() == 1);
            BEAST_EXPECT(a.known() == 1);
            BEAST_EXPECT(
                !a.candidate(hashOf(makeSet(f, with(ours, {e2, e3})))));
            BEAST_EXPECT(a.build().empty());

            a.base(*baseNext);
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(q1));

            // An entropy set for the round we left is not used.
            a.push(prev, hashOf(p2), items({e2}));
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.known() == 1);
            BEAST_EXPECT(!a.candidate(merged));

            // until we are back in it
            BEAST_EXPECT(a.round(prev, seq));
            a.base(*base);
            BEAST_EXPECT(a.build().size() == 1);
        }

        // Entropy sets of other rounds never cost us one of ours.
        {
            Assembler a;
            a.round(prev, seq);
            a.push(prev, hashOf(p1), items({e1}));
            for (std::size_t i = 0; i < Assembler::maxPending + 10; ++i)
                a.push(sha512Half(i, prev), sha512Half(prev, i), items({e1}));
            a.push(prev, hashOf(p2), items({e2}));
            BEAST_EXPECT(a.waiting() == 2);

            a.base(*base);
            BEAST_EXPECT(a.build().size() == 2);
        }

        // Among those of other rounds, the oldest goes first: with `others`
        // in between, is the first still there when its round starts?
        auto const survives = [&](std::size_t others) {
            Assembler a;
            a.round(prev, seq);
            a.push(next, hashOf(q1), items({n1}));
            for (std::size_t i = 0; i < others; ++i)
                a.push(sha512Half(i, prev), sha512Half(prev, i), items({e1}));
            a.push(next, hashOf(q2), items({n2}));

            a.round(next, seq + 1);
            a.base(*baseNext);
            auto const built = a.build();
            // the newest one is always there
            BEAST_EXPECT(!built.empty() && built.size() <= 2);
            return built.size() == 2;
        };
        BEAST_EXPECT(survives(Assembler::maxPending - 2));
        BEAST_EXPECT(!survives(Assembler::maxPending - 1));

        // The same content is remembered once, whoever signed it.
        {
            Assembler a;
            a.round(prev, seq);
            a.push(next, hashOf(q1), items({n1}));
            for (std::size_t i = 0; i < Assembler::maxPending + 1; ++i)
                a.push(sha512Half(prev), sha512Half(prev, 1), items({e1}));

            a.round(next, seq + 1);
            a.base(*baseNext);
            BEAST_EXPECT(a.build().size() == 1);
        }
    }

    void
    testAssemblerStale()
    {
        testcase("Assembler: entropy of another ledger");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);

        std::vector<Blob> const ours{otherTx(seq, 1), otherTx(seq, 2)};
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        // A ttENTROPY of the round before, and the set that held it.
        Blob const old = entropyTx(seq - 1, 3);
        auto const oldSet = makeSet(f, with({otherTx(seq - 1, 9)}, {old}));
        auto const hashWith = [&](std::vector<Blob> const& entropy) {
            return hashOf(makeSet(f, with(ours, entropy)));
        };

        Assembler a;
        a.round(prev, seq);
        BEAST_EXPECT(a.base(*makeSet(f, ours)));

        // A late acquisition for the round before is not a base, and what
        // it holds is not learned.
        BEAST_EXPECT(!a.base(*oldSet));
        BEAST_EXPECT(a.known() == 0);

        // Nor is a stale ttENTROPY pushed for this round.
        a.push(prev, sha512Half(prev, 1), items({old}));
        BEAST_EXPECT(a.known() == 0);

        // So the candidate for the merged position is still the right one.
        a.push(prev, hashWith({e1}), items({e1}));
        a.push(prev, hashWith({e2}), items({e2}));
        BEAST_EXPECT(a.build().size() == 2);
        BEAST_EXPECT(a.known() == 2);
        BEAST_EXPECT(a.candidate(hashWith({e1, e2})));
    }

    void
    testAssemblerOpenBase()
    {
        testcase("Assembler: the open ledger");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);

        std::vector<Blob> const ours{otherTx(seq, 1)};
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        auto const p1 = makeSet(f, with(ours, {e1}));

        // The open ledger changes with every transaction. However often it
        // does, it never pushes out a base taken from a peer's set.
        {
            Assembler a;
            a.round(prev, seq);
            auto const first = makeSet(f, with(ours, {e2}));
            a.base(*first);
            for (std::uint32_t i = 1; i < Assembler::maxBases; ++i)
                a.base(*makeSet(f, with(ours, {otherTx(seq, 100 + i)})));
            for (std::uint32_t i = 0; i < 4 * Assembler::maxBases; ++i)
                a.openBase(*makeSet(f, {otherTx(seq, 1000 + i)}));

            a.push(prev, hashOf(p1), items({e1}));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p1));
        }

        // There is only one open-ledger base: a new one replaces the last.
        {
            Assembler a;
            a.round(prev, seq);
            a.openBase(*makeSet(f, ours));
            a.push(prev, hashOf(p1), items({e1}));
            BEAST_EXPECT(a.build().size() == 1);

            a.openBase(*makeSet(f, with(ours, {otherTx(seq, 2)})));
            auto const p2 = makeSet(f, with(ours, {e2}));
            a.push(prev, hashOf(p2), items({e2}));
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 1);

            // and the same open ledger again changes nothing
            a.openBase(*makeSet(f, with(ours, {otherTx(seq, 2)})));
            BEAST_EXPECT(a.build().empty());

            a.openBase(*makeSet(f, ours));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p2));
        }

        // Once a set of the round is known to hold the open ledger's
        // transactions, they are a base like any other, and the open ledger
        // moving on does not take them away: whether the set was built from
        // them and a position then named it,
        {
            Assembler a;
            a.round(prev, seq);
            a.openBase(*makeSet(f, ours));
            a.push(prev, hashOf(p1), items({e1}));
            BEAST_EXPECT(a.build().size() == 1);
            BEAST_EXPECT(a.base(*p1));

            a.openBase(*makeSet(f, with(ours, {otherTx(seq, 2)})));
            auto const p2 = makeSet(f, with(ours, {e2}));
            a.push(prev, hashOf(p2), items({e2}));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p2));
        }

        // or was acquired from a peer.
        {
            Assembler a;
            a.round(prev, seq);
            a.openBase(*makeSet(f, ours));
            BEAST_EXPECT(a.base(*p1));

            a.openBase(*makeSet(f, with(ours, {otherTx(seq, 2)})));
            auto const p2 = makeSet(f, with(ours, {e2}));
            a.push(prev, hashOf(p2), items({e2}));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p2));
        }

        // From then on they count against maxBases, as the newest base.
        {
            Assembler a;
            a.round(prev, seq);
            a.openBase(*makeSet(f, ours));
            for (std::uint32_t i = 0; i < Assembler::maxBases; ++i)
                a.base(*makeSet(f, with(ours, {otherTx(seq, 100 + i)})));
            BEAST_EXPECT(a.base(*p1));

            // The oldest of the others made room for them,
            a.openBase(*makeSet(f, {otherTx(seq, 1000)}));
            auto const first = makeSet(f, with(ours, {otherTx(seq, 100), e2}));
            a.push(prev, hashOf(first), items({e2}));
            BEAST_EXPECT(a.build().empty());

            // and they go the same way once enough newer ones have come.
            for (std::uint32_t i = 0; i < Assembler::maxBases; ++i)
                a.base(*makeSet(f, with(ours, {otherTx(seq, 200 + i)})));
            auto const p2 = makeSet(f, with(ours, {e2}));
            a.push(prev, hashOf(p2), items({e2}));
            BEAST_EXPECT(a.build().empty());
        }
    }

    void
    testShortIDs()
    {
        testcase("Short IDs");
        using namespace entropy_set;

        // SipHash-2-4 against the reference implementation's test vectors:
        // the key 00..0f and messages 00, 01, 02... of several lengths.
        {
            std::uint64_t const k0 = 0x0706050403020100ULL;
            std::uint64_t const k1 = 0x0f0e0d0c0b0a0908ULL;
            auto const hash = [&](std::size_t size) {
                Blob msg;
                for (std::size_t i = 0; i < size; ++i)
                    msg.push_back(static_cast<unsigned char>(i));
                return sipHash24(k0, k1, makeSlice(msg));
            };
            BEAST_EXPECT(hash(0) == 0x726fdb47dd0e0e31ULL);
            BEAST_EXPECT(hash(1) == 0x74f839c593dc67fdULL);
            BEAST_EXPECT(hash(8) == 0x93f5f5799a932462ULL);
            BEAST_EXPECT(hash(15) == 0xa129ca6149be45e5ULL);
            // the size of a transaction ID
            BEAST_EXPECT(hash(32) == 0x7127512f72f27cceULL);
        }

        uint256 const prev = sha512Half(1);
        uint256 const set = sha512Half(2);
        uint256 const tx = sha512Half(3);

        auto const key = shortIDKey(prev, set);
        BEAST_EXPECT(shortID(key, tx) == shortID(shortIDKey(prev, set), tx));
        BEAST_EXPECT(shortID(key, tx) < (std::uint64_t{1} << 48));
        BEAST_EXPECT(shortID(key, tx) != shortID(key, sha512Half(4)));

        // every position has short IDs of its own
        BEAST_EXPECT(
            shortID(key, tx) != shortID(shortIDKey(prev, sha512Half(5)), tx));
        BEAST_EXPECT(
            shortID(key, tx) != shortID(shortIDKey(sha512Half(5), set), tx));
        BEAST_EXPECT(shortID(key, tx) != shortID(shortIDKey(set, prev), tx));

        // validBaseTxns: whole short IDs in strictly ascending order
        auto const list = [](std::vector<std::uint64_t> const& ids) {
            Blob b;
            for (auto const id : ids)
            {
                for (std::size_t i = shortIDBytes; i-- > 0;)
                    b.push_back(static_cast<unsigned char>(id >> (8 * i)));
            }
            return b;
        };
        BEAST_EXPECT(validBaseTxns(Slice{}));
        BEAST_EXPECT(validBaseTxns(makeSlice(list({7}))));
        BEAST_EXPECT(validBaseTxns(makeSlice(list({1, 2, 0x010000000000}))));
        BEAST_EXPECT(!validBaseTxns(makeSlice(list({2, 1}))));
        BEAST_EXPECT(!validBaseTxns(makeSlice(list({1, 1}))));
        {
            Blob cut = list({1, 2});
            cut.pop_back();
            BEAST_EXPECT(!validBaseTxns(makeSlice(cut)));
        }
        {
            std::vector<std::uint64_t> many;
            for (std::uint64_t i = 0; i < maxBaseTxns; ++i)
                many.push_back(i);
            BEAST_EXPECT(validBaseTxns(makeSlice(list(many))));
            many.push_back(maxBaseTxns);
            BEAST_EXPECT(!validBaseTxns(makeSlice(list(many))));
        }
    }

    void
    testBaseInfo()
    {
        testcase("Base");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);
        std::vector<Blob> const others{
            otherTx(seq, 1), otherTx(seq, 2), otherTx(seq, 3)};
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);

        auto const observer = makeSet(f, others);
        auto const merged = makeSet(f, with(others, {e1, e2}));

        // split: closeTxns and withoutCloseTxns in one
        {
            auto const parts = split(*merged);
            auto const txns = closeTxns(*merged);
            BEAST_EXPECT(parts.txns.size() == 2 && txns.size() == 2);
            BEAST_EXPECT(
                parts.txns.size() == txns.size() &&
                std::equal(
                    parts.txns.begin(),
                    parts.txns.end(),
                    txns.begin(),
                    [](auto const& a, auto const& b) {
                        return a->key() == b->key();
                    }));
            BEAST_EXPECT(parts.base && hashOf(parts.base) == hashOf(observer));
            // and the set it came from is left alone
            BEAST_EXPECT(
                hashOf(merged) == hashOf(makeSet(f, with(others, {e1, e2}))));

            auto const none = split(*observer);
            BEAST_EXPECT(none.txns.empty());
            BEAST_EXPECT(hashOf(none.base) == hashOf(observer));
        }

        // describe: the hash, and a short ID for each transaction
        auto const key = shortIDKey(prev, hashOf(merged));
        auto const info = describe(*observer, key);
        BEAST_EXPECT(info.hash == hashOf(observer));
        BEAST_EXPECT(info.txns.size() == others.size() * shortIDBytes);
        BEAST_EXPECT(validBaseTxns(makeSlice(info.txns)));
        for (auto const& tx : others)
        {
            auto const id = shortID(key, txID(makeSlice(tx)));
            bool found = false;
            for (std::size_t at = 0; at < info.txns.size(); at += shortIDBytes)
            {
                std::uint64_t listed = 0;
                for (std::size_t i = 0; i < shortIDBytes; ++i)
                    listed = (listed << 8) | info.txns[at + i];
                found = found || listed == id;
            }
            BEAST_EXPECT(found);
        }

        // the hash alone
        {
            auto const bare = describe(*observer, key, false);
            BEAST_EXPECT(bare.hash == info.hash && bare.txns.empty());
        }

        // another position's entropy set lists the same base differently
        BEAST_EXPECT(
            describe(*observer, shortIDKey(prev, sha512Half(1))).txns !=
            info.txns);

        // an empty base
        {
            auto const empty = describe(*makeSet(f, {}), key);
            BEAST_EXPECT(empty.hash.isZero() && empty.txns.empty());
        }

        // too large a base to list
        {
            std::vector<Blob> large;
            for (std::uint32_t n = 0; n <= maxBaseTxns; ++n)
                large.push_back(otherTx(seq, 1000 + n));
            auto const set = makeSet(f, large);
            auto const big = describe(*set, key);
            BEAST_EXPECT(big.hash == hashOf(set) && big.txns.empty());

            large.pop_back();
            BEAST_EXPECT(
                describe(*makeSet(f, large), key).txns.size() ==
                maxBaseTxns * shortIDBytes);
        }

        // digest: what is said about the base is signed
        {
            Txns const txns = closeTxns(*merged);
            uint256 const set = hashOf(merged);
            BaseInfo const bare{info.hash, {}};

            uint256 const d = digest(prev, set, txns, &info);
            BEAST_EXPECT(d == digest(prev, set, txns, &info));
            BEAST_EXPECT(d != digest(prev, set, txns));
            BEAST_EXPECT(d != digest(prev, set, txns, &bare));
            BEAST_EXPECT(
                digest(prev, set, txns) != digest(prev, set, txns, &bare));

            BaseInfo other = info;
            other.hash = sha512Half(info.hash);
            BEAST_EXPECT(d != digest(prev, set, txns, &other));

            other = info;
            other.txns.back() ^= 1;
            BEAST_EXPECT(d != digest(prev, set, txns, &other));

            other = info;
            other.txns.resize(other.txns.size() - shortIDBytes);
            BEAST_EXPECT(d != digest(prev, set, txns, &other));

            // What is said about the base cannot pass for transaction IDs,
            // nor the other way round.
            std::vector<uint256> ids;
            for (auto const& tx : txns)
                ids.push_back(tx->key());
            std::vector<uint256> shifted{info.hash};
            shifted.insert(shifted.end(), ids.begin(), ids.end());
            BEAST_EXPECT(
                digest(prev, set, ids, &bare) != digest(prev, set, shifted));

            // contentOf: the same whether or not the base is listed
            BEAST_EXPECT(
                Assembler::contentOf(prev, set, txns, info.hash) ==
                digest(prev, set, txns, &bare));
        }
    }

    void
    testAssemblerNamedBase()
    {
        testcase("Assembler: a named base");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);

        std::vector<Blob> const ours{otherTx(seq, 1), otherTx(seq, 2)};
        std::vector<Blob> const theirs = with(ours, {otherTx(seq, 3)});
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        Blob const e3 = entropyTx(seq, 3);
        auto const p1 = makeSet(f, with(ours, {e1}));
        auto const p2 = makeSet(f, with(ours, {e2}));
        auto const p3 = makeSet(f, with(theirs, {e3}));
        uint256 const ourBase = hashOf(makeSet(f, ours));
        uint256 const theirBase = hashOf(makeSet(f, theirs));

        Assembler a;
        a.round(prev, seq);

        // Named before we hold it, and built once we do.
        a.push(prev, hashOf(p1), items({e1}), BaseInfo{ourBase, {}});
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.waiting() == 1 && a.starved() == 0);
        a.base(*makeSet(f, ours));
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p1));
        }
        BEAST_EXPECT(a.waiting() == 0);

        // A base we do not hold is not looked for among the ones we do.
        a.push(prev, hashOf(p3), items({e3}), BaseInfo{theirBase, {}});
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.waiting() == 1);
        a.base(*makeSet(f, theirs));
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p3));
        }

        // One that names the wrong base is not built from the right one,
        // and does not keep a copy that names the right one from being
        // built.
        a.push(prev, hashOf(p2), items({e2}), BaseInfo{theirBase, {}});
        {
            // on the base it names, the transactions are not the set
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 0);
        }
        a.push(prev, hashOf(p2), items({e2}), BaseInfo{sha512Half(1), {}});
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.waiting() == 1);
        a.push(prev, hashOf(p2), items({e2}), BaseInfo{ourBase, {}});
        BEAST_EXPECT(a.waiting() == 2);
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p2));
        }
        // The copy that named a base nobody has came first, and is never
        // built. It does not go on waiting either: we hold its set.
        BEAST_EXPECT(a.waiting() == 0);
        BEAST_EXPECT(a.build().empty());
        BEAST_EXPECT(a.waiting() == 0);

        // Copies that say different things about the base are each built
        // once at most.
        {
            Assembler b;
            b.round(prev, seq);
            b.base(*makeSet(f, ours));
            b.push(prev, hashOf(p1), items({e1}));
            b.push(prev, hashOf(p1), items({e1}), BaseInfo{ourBase, {}});
            b.push(prev, hashOf(p1), items({e1}), BaseInfo{ourBase, {}});
            BEAST_EXPECT(b.waiting() == 2);
            BEAST_EXPECT(b.build().size() == 1);
            BEAST_EXPECT(b.waiting() == 0);
            BEAST_EXPECT(b.build().empty());
        }
    }

    void
    testAssemblerListedBase()
    {
        testcase("Assembler: a listed base");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);

        // We hold transactions 1, 2 and 3. The validators hold 1, 2 and 4:
        // 3 had not reached them when they closed, and 4 reached us after
        // we did.
        Blob const o1 = otherTx(seq, 1);
        Blob const o2 = otherTx(seq, 2);
        Blob const o3 = otherTx(seq, 3);
        Blob const o4 = otherTx(seq, 4);
        std::vector<Blob> const ours{o1, o2, o3};
        std::vector<Blob> const theirs{o1, o2, o4};
        Blob const e3 = entropyTx(seq, 3);
        Blob const e4 = entropyTx(seq, 4);
        Blob const e5 = entropyTx(seq, 5);
        auto const theirBase = makeSet(f, theirs);
        auto const p3 = makeSet(f, with(theirs, {e3}));
        auto const p4 = makeSet(f, with(theirs, {e4}));
        auto const listed = [&](std::shared_ptr<SHAMap> const& position) {
            return describe(*theirBase, shortIDKey(prev, hashOf(position)));
        };

        {
            Assembler a;
            a.round(prev, seq);

            // Nothing to make a set from yet.
            a.push(prev, hashOf(p3), items({e3}), listed(p3));
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 1 && a.starved() == 0);

            // Our position: one of the transactions listed is not ours.
            a.base(*makeSet(f, ours));
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 1 && a.starved() == 1);
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.starved() == 1);

            // The open ledger has it by now. The validator's base is put
            // together from what we hold, and its set from that.
            a.openBase(*makeSet(f, with(ours, {o4})));
            {
                auto const built = a.build();
                BEAST_EXPECT(
                    built.size() == 1 && hashOf(built[0]) == hashOf(p3));
            }
            BEAST_EXPECT(a.waiting() == 0 && a.starved() == 0);

            // Another validator on the same base names it and need not
            // list it.
            a.push(
                prev, hashOf(p4), items({e4}), BaseInfo{hashOf(theirBase), {}});
            {
                auto const built = a.build();
                BEAST_EXPECT(
                    built.size() == 1 && hashOf(built[0]) == hashOf(p4));
            }
        }

        // The transaction came with a set acquired from a peer instead.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, ours));
            a.push(prev, hashOf(p3), items({e3}), listed(p3));
            BEAST_EXPECT(a.build().empty() && a.starved() == 1);

            a.base(*makeSet(f, {o4, otherTx(seq, 9), e5}));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p3));
        }

        // The hash alone first, then a copy that lists the base.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, with(ours, {o4})));
            a.push(
                prev, hashOf(p3), items({e3}), BaseInfo{hashOf(theirBase), {}});
            BEAST_EXPECT(a.build().empty());
            a.push(prev, hashOf(p3), items({e3}), listed(p3));
            BEAST_EXPECT(a.waiting() == 1);
            BEAST_EXPECT(a.build().size() == 1);
        }

        // Short IDs are those of the position the entropy set is for.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, with(ours, {o4})));
            a.push(prev, hashOf(p3), items({e3}), listed(p4));
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 1 && a.starved() == 1);
        }

        // A list that is not of the base named is dropped, and the set is
        // still built when the base turns up.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, with(ours, {o4})));

            auto wrong =
                describe(*makeSet(f, ours), shortIDKey(prev, hashOf(p3)));
            wrong.hash = hashOf(theirBase);
            a.push(prev, hashOf(p3), items({e3}), wrong);
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 1 && a.starved() == 0);

            a.base(*p4);
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(p3));
        }

        // A list that turned out wrong makes way for the next one pushed
        // for the same base. The entropy set that came with the wrong list
        // is built from the right one, short IDs and all: they are those of
        // the position the right list came with.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, with(ours, {o4})));

            auto wrong =
                describe(*makeSet(f, ours), shortIDKey(prev, hashOf(p3)));
            wrong.hash = hashOf(theirBase);
            a.push(prev, hashOf(p3), items({e3}), wrong);
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == 1 && a.starved() == 0);

            a.push(prev, hashOf(p4), items({e4}), listed(p4));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 2);
            for (auto const& position : {p3, p4})
            {
                BEAST_EXPECT(
                    std::count_if(
                        built.begin(), built.end(), [&](auto const& set) {
                            return hashOf(set) == hashOf(position);
                        }) == 1);
            }
            BEAST_EXPECT(a.waiting() == 0 && a.starved() == 0);
        }

        // A validator with nothing but its contribution: the empty base
        // needs no list.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, ours));
            auto const quiet = makeSet(f, {e5});
            a.push(prev, hashOf(quiet), items({e5}), BaseInfo{uint256{}, {}});
            auto const built = a.build();
            BEAST_EXPECT(
                built.size() == 1 && hashOf(built[0]) == hashOf(quiet));
        }

        // Bases put together count against maxBases like any other, and the
        // transactions of one that made room can still be used.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, with(ours, {o4})));

            for (std::uint32_t n = 0; n < Assembler::maxBases + 2; ++n)
            {
                Blob const extra = otherTx(seq, 100 + n);
                Blob const e = entropyTx(seq, 100 + n);
                a.base(*makeSet(f, {extra}));
                auto const base = makeSet(f, {o1, o4, extra});
                auto const position = makeSet(f, {o1, o4, extra, e});
                a.push(
                    prev,
                    hashOf(position),
                    items({e}),
                    describe(*base, shortIDKey(prev, hashOf(position))));
                auto const built = a.build();
                BEAST_EXPECT(
                    built.size() == 1 && hashOf(built[0]) == hashOf(position));
            }
            BEAST_EXPECT(a.waiting() == 0);

            // The first of those bases has made room by now. The validator
            // on it moves on and only names it: it is put together again
            // from the list it sent the first time.
            {
                Blob const extra = otherTx(seq, 100);
                Blob const e = entropyTx(seq, 100);
                auto const base = makeSet(f, {o1, o4, extra});
                auto const merged = makeSet(f, {o1, o4, extra, e, e3});
                a.push(
                    prev,
                    hashOf(merged),
                    items({e, e3}),
                    BaseInfo{hashOf(base), {}});
                auto const built = a.build();
                BEAST_EXPECT(
                    built.size() == 1 && hashOf(built[0]) == hashOf(merged));
            }
        }

        // More validators than we keep bases, each on a base of its own,
        // all waiting when the transactions they list reach us: every set
        // is built in the one go.
        {
            Assembler a;
            a.round(prev, seq);
            a.base(*makeSet(f, ours));

            std::size_t const n = Assembler::maxBases + 4;
            std::vector<Blob> extras;
            std::vector<uint256> positions;
            for (std::uint32_t i = 0; i < n; ++i)
            {
                extras.push_back(otherTx(seq, 200 + i));
                Blob const e = entropyTx(seq, 200 + i);
                auto const base = makeSet(f, {o1, extras.back()});
                auto const position = makeSet(f, {o1, extras.back(), e});
                positions.push_back(hashOf(position));
                a.push(
                    prev,
                    hashOf(position),
                    items({e}),
                    describe(*base, shortIDKey(prev, hashOf(position))));
            }
            BEAST_EXPECT(a.build().empty());
            BEAST_EXPECT(a.waiting() == n && a.starved() == n);

            a.openBase(*makeSet(f, with(ours, extras)));
            auto const built = a.build();
            BEAST_EXPECT(built.size() == n);
            for (auto const& set : built)
            {
                BEAST_EXPECT(
                    std::count(
                        positions.begin(), positions.end(), hashOf(set)) == 1);
            }
            BEAST_EXPECT(a.waiting() == 0 && a.starved() == 0);
        }
    }

    void
    testAssemblerSent()
    {
        testcase("Assembler: what has been pushed");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 7;
        uint256 const prev = sha512Half(seq);
        uint256 const next = sha512Half(prev);

        std::vector<Blob> const ours{otherTx(seq, 1), otherTx(seq, 2)};
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        auto const base = makeSet(f, ours);
        auto const p1 = makeSet(f, with(ours, {e1}));
        auto const p2 = makeSet(f, with(ours, {e2}));
        auto const content = [&](std::shared_ptr<SHAMap> const& position,
                                 Blob const& e,
                                 uint256 const& round) {
            return Assembler::contentOf(
                round, hashOf(position), items({e}), hashOf(base));
        };

        Assembler a;
        a.round(prev, seq);
        BEAST_EXPECT(!a.described(prev, hashOf(base)));
        BEAST_EXPECT(!a.pushed(prev, content(p1, e1, prev)));

        // An entropy set that says nothing about its base goes by its
        // digest.
        a.push(prev, hashOf(p1), items({e1}));
        BEAST_EXPECT(!a.described(prev, hashOf(base)));
        BEAST_EXPECT(!a.pushed(prev, content(p1, e1, prev)));
        BEAST_EXPECT(a.pushed(prev, digest(prev, hashOf(p1), items({e1}))));
        BEAST_EXPECT(!a.pushed(prev, digest(prev, hashOf(p2), items({e2}))));

        // One that names its base has been pushed, whether we could build
        // from it or not.
        a.push(prev, hashOf(p1), items({e1}), BaseInfo{hashOf(base), {}});
        BEAST_EXPECT(a.pushed(prev, content(p1, e1, prev)));
        BEAST_EXPECT(!a.pushed(prev, content(p2, e2, prev)));
        BEAST_EXPECT(!a.pushed(next, content(p1, e1, prev)));
        BEAST_EXPECT(!a.described(prev, hashOf(base)));

        // One that lists its base has described it.
        a.push(
            prev,
            hashOf(p2),
            items({e2}),
            describe(*base, shortIDKey(prev, hashOf(p2))));
        BEAST_EXPECT(a.pushed(prev, content(p2, e2, prev)));
        BEAST_EXPECT(a.described(prev, hashOf(base)));
        BEAST_EXPECT(!a.described(next, hashOf(base)));
        BEAST_EXPECT(!a.described(prev, sha512Half(hashOf(base))));

        // What we send ourselves counts, in the round we are in.
        {
            Assembler b;
            b.round(prev, seq);
            b.sent(next, content(p1, e1, next), hashOf(base));
            BEAST_EXPECT(!b.pushed(next, content(p1, e1, next)));
            b.sent(prev, content(p1, e1, prev), std::nullopt);
            BEAST_EXPECT(b.pushed(prev, content(p1, e1, prev)));
            BEAST_EXPECT(!b.described(prev, hashOf(base)));
            b.sent(prev, content(p2, e2, prev), hashOf(base));
            BEAST_EXPECT(b.described(prev, hashOf(base)));

            // and is forgotten with the round
            b.round(next, seq + 1);
            BEAST_EXPECT(!b.pushed(prev, content(p1, e1, prev)));
            BEAST_EXPECT(!b.pushed(next, content(p1, e1, prev)));
            BEAST_EXPECT(!b.described(next, hashOf(base)));
        }

        // Pushed for the round after ours: known once we get to it.
        {
            Blob const n1 = entropyTx(seq + 1, 1);
            auto const np = makeSet(f, with(ours, {n1}));
            Assembler b;
            b.round(prev, seq);
            b.push(
                next,
                hashOf(np),
                items({n1}),
                describe(*base, shortIDKey(next, hashOf(np))));
            BEAST_EXPECT(!b.described(next, hashOf(base)));
            b.round(next, seq + 1);
            BEAST_EXPECT(b.described(next, hashOf(base)));
            BEAST_EXPECT(b.pushed(
                next,
                Assembler::contentOf(
                    next, hashOf(np), items({n1}), hashOf(base))));
        }

        // Named first and listed by a later copy, both ahead of the round:
        // the list waits with the entropy set, and is put to use once we
        // get there.
        {
            Blob const n1 = entropyTx(seq + 1, 1);
            auto const np = makeSet(f, with(ours, {n1}));
            Assembler b;
            b.round(prev, seq);
            b.push(next, hashOf(np), items({n1}), BaseInfo{hashOf(base), {}});
            b.push(
                next,
                hashOf(np),
                items({n1}),
                describe(*base, shortIDKey(next, hashOf(np))));
            BEAST_EXPECT(!b.described(next, hashOf(base)));

            b.round(next, seq + 1);
            BEAST_EXPECT(b.waiting() == 1);
            BEAST_EXPECT(b.described(next, hashOf(base)));

            // We hold the transactions of that base, and one more.
            b.base(*makeSet(f, with(ours, {otherTx(seq + 1, 9)})));
            auto const built = b.build();
            BEAST_EXPECT(built.size() == 1 && hashOf(built[0]) == hashOf(np));
        }
    }

    void
    testCloseTimeTransactions()
    {
        testcase("Close-time transactions");
        using namespace entropy_set;

        std::uint32_t const seq = 7;

        // What a validator adds to its position when it closes.
        BEAST_EXPECT(isCloseType(ttENTROPY));
        BEAST_EXPECT(isCloseType(ttFEE));
        BEAST_EXPECT(isCloseType(ttAMENDMENT));
        BEAST_EXPECT(isCloseType(ttUNL_MODIFY));
        BEAST_EXPECT(isCloseType(ttUNL_REPORT));
        for (Blob const& tx :
             {entropyTx(seq, 1),
              feeTx(seq, 1),
              amendmentTx(seq, 1),
              unlModifyTx(seq, 1),
              unlReportTx(seq, 1)})
        {
            BEAST_EXPECT(tx.size() <= maxTxnBytes);
            BEAST_EXPECT(looksLikeCloseTx(makeSlice(tx)));
            auto const made = makeItem(makeSlice(tx));
            if (BEAST_EXPECT(made))
            {
                BEAST_EXPECT(made->key() == txID(makeSlice(tx)));
                BEAST_EXPECT(made->slice() == makeSlice(tx));
                BEAST_EXPECT(isCloseItem(*made));
                BEAST_EXPECT(ledgerSeq(*made) == seq);
            }
        }

        // What reaches a position through the open ledger, pseudo or not.
        BEAST_EXPECT(!isCloseType(ttCRON));
        BEAST_EXPECT(!isCloseType(ttEMIT_FAILURE));
        BEAST_EXPECT(!isCloseType(ttPAYMENT));
        for (Blob const& tx : {cronTx(seq, 1), otherTx(seq, 1)})
        {
            BEAST_EXPECT(!looksLikeCloseTx(makeSlice(tx)));
            BEAST_EXPECT(!makeItem(makeSlice(tx)));
            BEAST_EXPECT(!isCloseItem(*item(tx)));
        }

        // A fee vote need not say which ledger it is for, as far as its
        // format goes. One that does not cannot be placed in a round, and
        // stays with the other transactions on both sides.
        {
            Blob const tx = feeTx(seq, 1, false);
            BEAST_EXPECT(looksLikeCloseTx(makeSlice(tx)));
            BEAST_EXPECT(!makeItem(makeSlice(tx)));
            BEAST_EXPECT(!isCloseItem(*item(tx)));
        }
    }

    void
    testFlagLedger()
    {
        testcase("A flag ledger");
        using namespace entropy_set;

        test::SuiteJournal journal("RCLEntropySet_test", *this);
        tests::TestNodeFamily f(journal);

        std::uint32_t const seq = 256;
        uint256 const prev = sha512Half(seq);

        // What every server holds when it closes, with the
        // pseudo-transactions the open ledger carries.
        std::vector<Blob> const open{
            otherTx(seq, 1), otherTx(seq, 2), cronTx(seq, 1)};

        // The validators add their votes. They agree on the amendment and
        // the fee, validator 1 has not seen validator 3's validations and
        // leaves it out of its report, and validator 2 votes to disable it.
        Blob const amend = amendmentTx(seq, 1);
        Blob const fee = feeTx(seq, 1);
        Blob const r1 = unlReportTx(seq, 1);
        Blob const r2 = unlReportTx(seq, 2);
        Blob const r3 = unlReportTx(seq, 3);
        Blob const nunl = unlModifyTx(seq, 3);
        Blob const e1 = entropyTx(seq, 1);
        Blob const e2 = entropyTx(seq, 2);
        Blob const e3 = entropyTx(seq, 3);
        std::vector<Blob> const v1{amend, fee, r1, r2, e1};
        std::vector<Blob> const v2{amend, fee, r1, r2, r3, nunl, e2};
        std::vector<Blob> const v3{amend, fee, r1, r2, r3, e3};
        std::vector<Blob> const agreed{amend, fee, r1, r2, r3, e1, e2, e3};

        auto const base = makeSet(f, open);
        auto const p1 = makeSet(f, with(open, v1));
        auto const p2 = makeSet(f, with(open, v2));
        auto const p3 = makeSet(f, with(open, v3));
        auto const final = makeSet(f, with(open, agreed));

        // Whatever a validator added, what is left is what a server that
        // added nothing holds.
        for (auto const& p : {p1, p2, p3, final})
            BEAST_EXPECT(hashOf(withoutCloseTxns(*p)) == hashOf(base));
        BEAST_EXPECT(closeTxns(*base).empty());
        BEAST_EXPECT(closeTxns(*p1).size() == v1.size());
        BEAST_EXPECT(closeTxns(*p2).size() == v2.size());
        BEAST_EXPECT(closeTxns(*final).size() == agreed.size());
        {
            auto const parts = split(*p2);
            BEAST_EXPECT(parts.txns.size() == v2.size());
            BEAST_EXPECT(hashOf(parts.base) == hashOf(base));
        }

        // A server that is not proposing builds every validator's position
        // from its own.
        Assembler a;
        a.round(prev, seq);
        a.base(*base);

        auto const push = [&](std::shared_ptr<SHAMap> const& position,
                              std::vector<Blob> const& txns) {
            a.push(
                prev,
                hashOf(position),
                items(txns),
                describe(*base, shortIDKey(prev, hashOf(position))));
        };
        push(p1, v1);
        push(p2, v2);
        {
            auto const built = a.build();
            BEAST_EXPECT(built.size() == 2);
            BEAST_EXPECT(a.waiting() == 0);
        }
        push(p3, v3);
        BEAST_EXPECT(a.build().size() == 1);

        // every vote and contribution seen: 2 votes, 3 reports, the
        // negative UNL vote and 3 ttENTROPY
        BEAST_EXPECT(a.known() == 9);

        // The position the round settles on drops the vote only one
        // validator cast, so it is not "everything we have seen". It is
        // built when a validator pushes it.
        BEAST_EXPECT(!a.candidate(hashOf(final)));
        push(final, agreed);
        {
            auto const built = a.build();
            BEAST_EXPECT(
                built.size() == 1 && hashOf(built[0]) == hashOf(final));
        }

        // Votes for another ledger are not this round's.
        {
            Assembler b;
            b.round(prev, seq);
            b.base(*base);
            Blob const stale = amendmentTx(seq - 1, 1);
            auto const position = makeSet(f, with(open, {stale, e1}));
            b.push(prev, hashOf(position), items({stale, e1}));
            BEAST_EXPECT(b.known() == 1);
            BEAST_EXPECT(!b.base(*position));
        }
    }

public:
    void
    run() override
    {
        testTransactions();
        testSets();
        testDigest();
        testAssemblerBases();
        testAssemblerCandidates();
        testAssemblerRounds();
        testAssemblerStale();
        testAssemblerOpenBase();
        testShortIDs();
        testBaseInfo();
        testAssemblerNamedBase();
        testAssemblerListedBase();
        testAssemblerSent();
        testCloseTimeTransactions();
        testFlagLedger();
    }
};

BEAST_DEFINE_TESTSUITE(RCLEntropySet, app, ripple);

}  // namespace test
}  // namespace ripple
