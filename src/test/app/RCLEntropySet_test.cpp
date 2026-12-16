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

    // Any other transaction a position may hold.
    static Blob
    otherTx(std::uint32_t seq, std::uint32_t n)
    {
        return serialize(STTx(ttAMENDMENT, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfAmendment, sha512Half(n));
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

        // looksLikeEntropyTx hard-codes how a serialized ttENTROPY starts.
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
            BEAST_EXPECT(looksLikeEntropyTx(makeSlice(e)));

            auto const made = makeItem(makeSlice(e));
            if (BEAST_EXPECT(made))
            {
                SerialIter sit(makeSlice(e));
                BEAST_EXPECT(made->key() == STTx(sit).getTransactionID());
                BEAST_EXPECT(made->key() == txID(makeSlice(e)));
                BEAST_EXPECT(made->slice() == makeSlice(e));
                BEAST_EXPECT(isEntropyItem(*made));
                BEAST_EXPECT(ledgerSeq(*made) == 7);
            }
        }

        // another transaction type
        {
            Blob const other = otherTx(7, 1);
            BEAST_EXPECT(!looksLikeEntropyTx(makeSlice(other)));
            BEAST_EXPECT(!makeItem(makeSlice(other)));
            BEAST_EXPECT(!isEntropyItem(*item(other)));
        }

        // too short to tell
        BEAST_EXPECT(!looksLikeEntropyTx(Slice(tx.data(), 2)));
        BEAST_EXPECT(!makeItem(Slice{}));

        // starts like one, but does not deserialize
        {
            Blob truncated(tx.begin(), tx.end() - 1);
            BEAST_EXPECT(looksLikeEntropyTx(makeSlice(truncated)));
            BEAST_EXPECT(!makeItem(makeSlice(truncated)));
            BEAST_EXPECT(!isEntropyItem(*item(truncated)));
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
        BEAST_EXPECT(
            !isEntropyItem(*make_shamapitem(uint256{1}, makeSlice(tx))));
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

        // entropyTxns: only the ttENTROPY transactions, ordered by ID
        {
            BEAST_EXPECT(entropyTxns(*observer).empty());

            auto const txns = entropyTxns(*merged);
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

        // withoutEntropy: the same base whichever position we start from
        auto const base = withoutEntropy(*ours);
        BEAST_EXPECT(hashOf(base) == hashOf(observer));
        BEAST_EXPECT(hashOf(withoutEntropy(*observer)) == hashOf(observer));
        BEAST_EXPECT(hashOf(withoutEntropy(*merged)) == hashOf(observer));
        // and the position it came from is left alone
        BEAST_EXPECT(hashOf(ours) == hashOf(with(others, {e1})));

        // rebuild: another validator's initial position, and a merged one
        for (auto const& target : {theirs, merged, ours})
        {
            auto const set =
                rebuild(*base, entropyTxns(*target), hashOf(target));
            if (BEAST_EXPECT(set))
            {
                BEAST_EXPECT(hashOf(set) == hashOf(target));
                BEAST_EXPECT(
                    entropyTxns(*set).size() == entropyTxns(*target).size());
            }
            // the base can be used again
            BEAST_EXPECT(hashOf(base) == hashOf(observer));
        }

        // not the set that was named
        BEAST_EXPECT(!rebuild(*base, entropyTxns(*theirs), hashOf(merged)));
        BEAST_EXPECT(!rebuild(*base, entropyTxns(*merged), hashOf(theirs)));
        BEAST_EXPECT(!rebuild(*base, {}, hashOf(theirs)));

        // our other transactions differ from the validator's
        {
            auto const fewer = makeSet(f, {others[0], others[1]});
            BEAST_EXPECT(
                !rebuild(*fewer, entropyTxns(*theirs), hashOf(theirs)));

            std::vector<Blob> more = others;
            more.push_back(otherTx(seq, 4));
            BEAST_EXPECT(!rebuild(
                *makeSet(f, more), entropyTxns(*theirs), hashOf(theirs)));
        }

        // a base that still holds one of the transactions
        BEAST_EXPECT(!rebuild(*ours, entropyTxns(*merged), hashOf(merged)));

        // a quiet ledger: nothing but entropy
        {
            auto const empty = makeSet(f, {});
            auto const quiet = makeSet(f, {e1, e2});
            BEAST_EXPECT(hashOf(empty).isZero());
            BEAST_EXPECT(hashOf(withoutEntropy(*quiet)).isZero());

            auto const set =
                rebuild(*empty, entropyTxns(*quiet), hashOf(quiet));
            BEAST_EXPECT(set && hashOf(set) == hashOf(quiet));
        }

        // Something that only starts like a ttENTROPY is not one: both
        // sides leave it with the other transactions.
        {
            Blob junk(e1.begin(), e1.end() - 1);
            std::vector<Blob> othersAndJunk = others;
            othersAndJunk.push_back(junk);

            auto const target = with(othersAndJunk, {e2});
            auto const txns = entropyTxns(*target);
            BEAST_EXPECT(txns.size() == 1);

            auto const junkBase = withoutEntropy(*with(othersAndJunk, {e1}));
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
            BEAST_EXPECT(b.waiting() == 2);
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
    }
};

BEAST_DEFINE_TESTSUITE(RCLEntropySet, app, ripple);

}  // namespace test
}  // namespace ripple
