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

#include <test/jtx.h>
#include <xrpld/app/consensus/RCLCxPeerPos.h>
#include <xrpld/app/consensus/RCLEntropySet.h>
#include <xrpld/app/ledger/InboundTransactions.h>
#include <xrpld/app/misc/NetworkOPs.h>
#include <xrpld/shamap/SHAMap.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFormats.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/jss.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace ripple {
namespace test {

/** featureRNG: what consensus does with the entropy sets validators push
    (TMEntropySet), from NetworkOPs::processEntropySet down.

    A standalone server never stays in the establish phase, where it has a
    position to build other sets from. These tests put it there the way a
    networked server gets there: a round is started on the last closed
    ledger, and the consensus timer closes the open ledger.
*/
class RCLConsensusEntropySet_test : public beast::unit_test::suite
{
    using Txns = entropy_set::Txns;

    // The entropy sets RCLConsensus remembers.
    static constexpr std::size_t maxPending =
        entropy_set::Assembler::maxPending;

    // What RCLConsensus::Adaptor::makeEntropyTx builds, for validator n.
    static boost::intrusive_ptr<SHAMapItem const>
    entropyTx(std::uint32_t seq, std::uint32_t n)
    {
        auto const pk =
            generateKeyPair(
                KeyType::ed25519, generateSeed("validator" + std::to_string(n)))
                .first;
        Serializer s;
        STTx(ttENTROPY, [&](auto& obj) {
            obj.setFieldU32(sfLedgerSequence, seq);
            obj.setFieldVL(sfPublicKey, pk.slice());
            obj.setFieldH256(sfNextRandomDigest, sha512Half(n, seq));
            obj.setFieldH256(sfRandomData, sha512Half(seq, n));
        }).add(s);
        return entropy_set::makeItem(s.slice());
    }

    // Any other transaction a position may hold: one that comes from the
    // open ledger, not one a validator adds when it closes.
    static boost::intrusive_ptr<SHAMapItem const>
    otherTx(std::uint32_t seq, std::uint32_t n)
    {
        Serializer s;
        STTx(ttEMIT_FAILURE, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfTransactionHash, sha512Half(n));
            obj.setFieldU32(sfLedgerSequence, seq);
        }).add(s);
        return make_shamapitem(entropy_set::txID(s.slice()), s.slice());
    }

    // The transactions of the open ledger, as RCLConsensus::Adaptor::onClose
    // puts them into our position.
    static Txns
    openTxns(jtx::Env& env)
    {
        Txns txns;
        for (auto const& tx : env.current()->txs)
        {
            Serializer s;
            tx.first->add(s);
            txns.push_back(
                make_shamapitem(tx.first->getTransactionID(), s.slice()));
        }
        return txns;
    }

    static Txns
    sorted(Txns txns)
    {
        std::sort(txns.begin(), txns.end(), [](auto const& a, auto const& b) {
            return a->key() < b->key();
        });
        return txns;
    }

    static Txns
    with(Txns txns, Txns const& more)
    {
        txns.insert(txns.end(), more.begin(), more.end());
        return txns;
    }

    // A transaction set, built the way RCLConsensus::Adaptor::onClose does.
    static std::shared_ptr<SHAMap>
    makeSet(jtx::Env& env, Txns const& txns)
    {
        auto set = std::make_shared<SHAMap>(
            SHAMapType::TRANSACTION, env.app().getNodeFamily());
        set->setUnbacked();
        for (auto const& tx : txns)
            set->addItem(SHAMapNodeType::tnTRANSACTION_NM, tx);
        return set->snapShot(false);
    }

    static uint256
    hashOf(std::shared_ptr<SHAMap> const& set)
    {
        return set->getHash().as_uint256();
    }

    // Whether consensus has the set, without asking a peer for it.
    static bool
    have(jtx::Env& env, uint256 const& setHash)
    {
        auto const set =
            env.app().getInboundTransactions().getSet(setHash, false);
        return set && hashOf(set) == setHash;
    }

    // Whether consensus has taken the set into the round.
    static bool
    acquired(jtx::Env& env, uint256 const& setHash)
    {
        auto const info = env.app().getOPs().getConsensusInfo();
        if (!info.isMember("acquired"))
            return false;
        for (auto const& id : info["acquired"])
        {
            if (id.asString() == to_string(setHash))
                return true;
        }
        return false;
    }

    static ConsensusPhase
    phase(jtx::Env& env)
    {
        return env.app().getOPs().getConsensus().phase();
    }

    // Start the round that builds on the last closed ledger, as NetworkOPs
    // does once the previous round is over.
    void
    startRound(jtx::Env& env)
    {
        BEAST_EXPECT(
            env.app().getOPs().beginConsensus(env.closed()->info().hash, {}));
        BEAST_EXPECT(phase(env) == ConsensusPhase::open);
    }

    // The consensus timer, long enough after the previous close that the
    // open ledger is closed whatever else is going on. That is when we take
    // our position.
    void
    closeOpenLedger(jtx::Env& env)
    {
        using namespace std::chrono_literals;
        env.app().getOPs().getConsensus().timerEntry(
            env.app().timeKeeper().closeTime() + 20min);
        BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
    }

    // The transaction set of our position.
    std::shared_ptr<SHAMap>
    ourSet(jtx::Env& env)
    {
        auto const info = env.app().getOPs().getConsensusInfo();
        uint256 hash;
        if (!BEAST_EXPECT(
                info.isMember("our_position") &&
                hash.parseHex(
                    info["our_position"][jss::transaction_hash].asString())))
            return {};
        auto set = env.app().getInboundTransactions().getSet(hash, false);
        BEAST_EXPECT(set);
        return set;
    }

    // The position validator n takes on a transaction set, reaching
    // consensus as a trusted proposal does.
    //
    // With an ed25519 key the proposal comes from the node entropyTx(seq, n)
    // names, which makes it the owner of that contribution
    // (RCLConsensus::Adaptor::forcedTxOwner): the one whose position gets it
    // merged into ours.
    static void
    propose(
        jtx::Env& env,
        std::uint32_t n,
        uint256 const& prev,
        uint256 const& setHash,
        KeyType keyType = KeyType::secp256k1)
    {
        auto const [pk, sk] = generateKeyPair(
            keyType, generateSeed("validator" + std::to_string(n)));
        auto const now = env.app().timeKeeper().closeTime();
        RCLCxPeerPos::Proposal proposal{
            prev,
            RCLCxPeerPos::Proposal::seqJoin,
            setHash,
            now,
            now,
            calcNodeID(pk)};
        // Nothing on this path checks the signature, and signDigest only
        // takes secp256k1 keys.
        auto const& hash = proposal.signingHash();
        auto const sig = keyType == KeyType::secp256k1
            ? signDigest(pk, sk, hash)
            : sign(pk, sk, Slice{hash.data(), hash.size()});
        env.app().getOPs().processTrustedProposal(RCLCxPeerPos{
            pk, sig, sha512Half(n, prev, setHash), std::move(proposal)});
    }

    // How often we have changed our position this round.
    std::uint32_t
    proposeSeq(jtx::Env& env)
    {
        auto const info = env.app().getOPs().getConsensusInfo();
        if (!BEAST_EXPECT(
                info.isMember("our_position") &&
                info["our_position"].isMember(jss::propose_seq)))
            return 0;
        return info["our_position"][jss::propose_seq].asUInt();
    }

    // Close the open ledger with this many validators proposing, so that
    // consensus goes into the next round expecting as many. A standalone
    // server closes its ledgers with Consensus::simulate, which takes the
    // number from the positions it holds at that moment. The positions have
    // to reach the round before it is simulated: Env::close starts the round
    // over, and one that starts with positions to play back closes there and
    // then, which simulate does not expect.
    void
    closeWithProposers(jtx::Env& env, std::uint32_t proposers)
    {
        using namespace std::chrono_literals;
        auto const prev = env.closed()->info().hash;
        auto const set = makeSet(env, openTxns(env));

        startRound(env);
        env.app().getInboundTransactions().giveSet(hashOf(set), set, false);
        for (std::uint32_t n = 1; n <= proposers; ++n)
            propose(env, n, prev, hashOf(set), KeyType::ed25519);
        BEAST_EXPECT(phase(env) == ConsensusPhase::open);

        env.app().getOPs().getConsensus().simulate(
            env.app().timeKeeper().closeTime(), 1ms);
        BEAST_EXPECT(env.closed()->info().parentHash == prev);
        BEAST_EXPECT(
            env.app()
                .getOPs()
                .getConsensusInfo()["previous_proposers"]
                .asUInt() == proposers);
    }

    // A validating server with a closed ledger behind it and one transaction
    // in its open ledger.
    void
    prepare(jtx::Env& env)
    {
        using namespace jtx;
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();
        env(pay(alice, bob, XRP(1)));
        BEAST_EXPECT(openTxns(env).size() == 1);
    }

    void
    testBeforeOurPosition()
    {
        testcase("Before we have a position");
        using namespace jtx;

        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        // The initial positions of two other validators: what we hold, and
        // an entropy contribution each.
        auto const e1 = entropyTx(seq, 1);
        auto const e2 = entropyTx(seq, 2);
        if (!BEAST_EXPECT(e1 && e2))
            return;
        auto const h1 = hashOf(makeSet(env, with(base, {e1})));
        auto const h2 = hashOf(makeSet(env, with(base, {e2})));

        // One validator is ahead of us: we have not started the round its
        // position is for. Its entropy set is not relayed, but it is kept.
        BEAST_EXPECT(phase(env) == ConsensusPhase::accepted);
        BEAST_EXPECT(ops.getConsensus().prevLedgerID() != prev);
        BEAST_EXPECT(!ops.processEntropySet(prev, h1, {e1}));
        BEAST_EXPECT(!have(env, h1));

        // We start the round. We have not closed, but that validator has,
        // and its set is built from what our position would be if we closed
        // now: the open ledger.
        startRound(env);
        BEAST_EXPECT(ops.getConsensus().prevLedgerID() == prev);
        BEAST_EXPECT(have(env, h1));

        // So is the set of a validator whose entropy set arrives while our
        // ledger is still open.
        BEAST_EXPECT(!have(env, h2));
        BEAST_EXPECT(ops.processEntropySet(prev, h2, {e2}));
        BEAST_EXPECT(have(env, h2));

        // Both are in place when we close and take our own position.
        closeOpenLedger(env);
        BEAST_EXPECT(have(env, h1));
        BEAST_EXPECT(have(env, h2));

        // The round carries on as usual from here.
        env.close();
        BEAST_EXPECT(env.closed()->info().seq == seq);
        BEAST_EXPECT(env.closed()->info().parentHash == prev);
    }

    void
    testFirstInRound()
    {
        testcase("First entropy set of a round");
        using namespace jtx;

        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        auto const e1 = entropyTx(seq, 1);
        auto const e2 = entropyTx(seq, 2);
        auto const e3 = entropyTx(seq, 3);
        if (!BEAST_EXPECT(e1 && e2 && e3))
            return;
        auto const h1 = hashOf(makeSet(env, with(base, {e1})));

        // No validator was ahead of us when the round began, so nothing
        // has asked for the open ledger so far.
        startRound(env);
        BEAST_EXPECT(!have(env, h1));

        // The first validator to close does. Its set is built from the
        // open ledger there and then: by the next timer tick it would have
        // been requested from a peer.
        BEAST_EXPECT(ops.processEntropySet(prev, h1, {e1}));
        BEAST_EXPECT(have(env, h1));

        // The open ledger moves on. It is only gone through again on a
        // timer tick, so a set that holds the new transaction has to wait,
        env(pay(Account{"alice"}, Account{"bob"}, XRP(2)));
        auto const moved = openTxns(env);
        BEAST_EXPECT(moved.size() == 2);
        auto const h2 = hashOf(makeSet(env, with(moved, {e2})));
        BEAST_EXPECT(ops.processEntropySet(prev, h2, {e2}));
        BEAST_EXPECT(!have(env, h2));

        // while one without it is built as before.
        auto const h3 = hashOf(makeSet(env, with(base, {e3})));
        BEAST_EXPECT(ops.processEntropySet(prev, h3, {e3}));
        BEAST_EXPECT(have(env, h3));

        // On the tick we close, and the set that waited is built from our
        // position.
        closeOpenLedger(env);
        BEAST_EXPECT(have(env, h1));
        BEAST_EXPECT(have(env, h2));
        BEAST_EXPECT(have(env, h3));
    }

    void
    testWithOurPosition()
    {
        testcase("With a position");
        using namespace jtx;

        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        startRound(env);
        closeOpenLedger(env);

        // Our position is the open ledger and our own entropy contribution.
        auto const ours = ourSet(env);
        if (!ours)
            return;
        auto const ourEntropy = entropy_set::closeTxns(*ours);
        if (!BEAST_EXPECT(ourEntropy.size() == 1))
            return;
        BEAST_EXPECT(
            hashOf(ours) == hashOf(makeSet(env, with(base, ourEntropy))));

        auto const e1 = entropyTx(seq, 1);
        auto const e2 = entropyTx(seq, 2);
        auto const e3 = entropyTx(seq, 3);
        auto const e4 = entropyTx(seq, 4);
        if (!BEAST_EXPECT(e1 && e2 && e3 && e4))
            return;

        // another validator's initial position
        {
            auto const h = hashOf(makeSet(env, with(base, {e1})));
            BEAST_EXPECT(!have(env, h));
            BEAST_EXPECT(ops.processEntropySet(prev, h, {e1}));
            BEAST_EXPECT(have(env, h));

            // and the same content again, from a validator that got there
            // later
            BEAST_EXPECT(ops.processEntropySet(prev, h, {e1}));
            BEAST_EXPECT(have(env, h));
        }

        // a merged position that includes our contribution
        {
            auto const txns = sorted(with(ourEntropy, {e1, e2}));
            auto const h = hashOf(makeSet(env, with(base, txns)));
            BEAST_EXPECT(!have(env, h));
            BEAST_EXPECT(ops.processEntropySet(prev, h, txns));
            BEAST_EXPECT(have(env, h));
        }

        // and one that does not
        {
            auto const txns = sorted({e1, e2});
            auto const h = hashOf(makeSet(env, with(base, txns)));
            BEAST_EXPECT(!have(env, h));
            BEAST_EXPECT(ops.processEntropySet(prev, h, txns));
            BEAST_EXPECT(have(env, h));
        }

        // our own position, which we have had all along
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(ours), ourEntropy));
        BEAST_EXPECT(have(env, hashOf(ours)));

        // A validator whose other transactions are not ours. Its set cannot
        // be built, however often we try, and is left to be acquired.
        auto const theirs = makeSet(env, with(base, {otherTx(seq, 1), e3}));
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(theirs), {e3}));
        BEAST_EXPECT(!have(env, hashOf(theirs)));

        // A set that is not the one named is not handed over under either
        // hash.
        {
            auto const built = hashOf(makeSet(env, with(base, {e4})));
            uint256 const named{sha512Half(built)};
            BEAST_EXPECT(ops.processEntropySet(prev, named, {e4}));
            BEAST_EXPECT(!have(env, named));
            BEAST_EXPECT(!have(env, built));
            BEAST_EXPECT(!have(env, hashOf(theirs)));
        }

        // An entropy set for some other round is not relayed, and is not
        // used in this one even though it would fit.
        {
            auto const h = hashOf(makeSet(env, with(base, {e2})));
            BEAST_EXPECT(!ops.processEntropySet(sha512Half(prev), h, {e2}));
            BEAST_EXPECT(!have(env, h));

            // the validator's set for this round is
            BEAST_EXPECT(ops.processEntropySet(prev, h, {e2}));
            BEAST_EXPECT(have(env, h));
        }

        // The set we could not build arrives from a peer in the end.
        env.app().getInboundTransactions().giveSet(
            hashOf(theirs), theirs, true);
        BEAST_EXPECT(have(env, hashOf(theirs)));
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(theirs), {e3}));

        // None of this got in the way of the round.
        BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
        auto const still = ourSet(env);
        BEAST_EXPECT(still && hashOf(still) == hashOf(ours));
        env.close();
        BEAST_EXPECT(env.closed()->info().seq == seq);
        BEAST_EXPECT(env.closed()->info().parentHash == prev);
    }

    void
    testBounded()
    {
        testcase("Bounded");
        using namespace jtx;

        // Entropy sets we cannot use yet are remembered oldest first, up to
        // a limit: with `others` of them in between, is the first still
        // there when we take our position?
        auto const survives = [this](std::size_t others) {
            Env env{*this, envconfig(validator, ""), supported_amendments()};
            prepare(env);

            auto& ops = env.app().getOPs();
            auto const prev = env.closed()->info().hash;
            auto const seq = env.closed()->info().seq + 1;
            auto const base = openTxns(env);

            auto const e1 = entropyTx(seq, 1);
            auto const e2 = entropyTx(seq, 2);
            auto const h1 = hashOf(makeSet(env, with(base, {e1})));
            auto const h2 = hashOf(makeSet(env, with(base, {e2})));

            BEAST_EXPECT(!ops.processEntropySet(prev, h1, {e1}));

            // entropy sets of rounds we will never see
            for (std::size_t i = 0; i < others; ++i)
            {
                BEAST_EXPECT(!ops.processEntropySet(
                    sha512Half(i, prev), sha512Half(prev, i), {e1}));
            }

            BEAST_EXPECT(!ops.processEntropySet(prev, h2, {e2}));

            startRound(env);
            closeOpenLedger(env);

            // the newest one is always there
            BEAST_EXPECT(have(env, h2));
            return have(env, h1);
        };

        BEAST_EXPECT(survives(maxPending - 2));
        BEAST_EXPECT(!survives(maxPending - 1));
    }

    void
    testSameContent()
    {
        testcase("Same content");
        using namespace jtx;

        // Every validator that reaches a position pushes the same content,
        // and each copy reaches consensus. Remembering it again would push
        // out entropy sets that are still needed.
        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        auto const e1 = entropyTx(seq, 1);
        auto const h1 = hashOf(makeSet(env, with(base, {e1})));

        BEAST_EXPECT(!ops.processEntropySet(prev, h1, {e1}));

        // some other round's, many times over
        for (std::size_t i = 0; i < maxPending + 1; ++i)
        {
            BEAST_EXPECT(!ops.processEntropySet(
                sha512Half(prev), sha512Half(prev, 1), {e1}));
        }

        startRound(env);
        closeOpenLedger(env);
        BEAST_EXPECT(have(env, h1));
    }

    void
    testNotValidating()
    {
        testcase("Not validating");
        using namespace jtx;

        // A server that does not validate has no entropy contribution of its
        // own, and builds the validators' sets all the same.
        Env env{*this, supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        startRound(env);
        closeOpenLedger(env);

        auto const ours = ourSet(env);
        if (!ours)
            return;
        BEAST_EXPECT(entropy_set::closeTxns(*ours).empty());
        BEAST_EXPECT(hashOf(ours) == hashOf(makeSet(env, base)));

        auto const txns = sorted({entropyTx(seq, 1), entropyTx(seq, 2)});
        auto const h = hashOf(makeSet(env, with(base, txns)));
        BEAST_EXPECT(ops.processEntropySet(prev, h, txns));
        BEAST_EXPECT(have(env, h));
    }

    void
    testOtherBase()
    {
        testcase("Other transactions than ours");
        using namespace jtx;

        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        startRound(env);
        closeOpenLedger(env);

        auto const ours = ourSet(env);
        if (!ours)
            return;
        auto const ourEntropy = entropy_set::closeTxns(*ours);

        // Two validators hold a transaction we do not. Neither of their
        // sets can be built from our position.
        auto const theirs = with(base, {otherTx(seq, 1)});
        auto const e3 = entropyTx(seq, 3);
        auto const e4 = entropyTx(seq, 4);
        auto const p3 = makeSet(env, with(theirs, {e3}));
        auto const p4 = makeSet(env, with(theirs, {e4}));
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p3), {e3}));
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p4), {e4}));
        BEAST_EXPECT(!have(env, hashOf(p3)));
        BEAST_EXPECT(!have(env, hashOf(p4)));

        // A set that no position of this round names, such as a late
        // acquisition for the round before, is no base for this one, even
        // if it would do.
        {
            auto const stray = makeSet(env, with(theirs, {entropyTx(seq, 5)}));
            env.app().getInboundTransactions().giveSet(
                hashOf(stray), stray, true);
            BEAST_EXPECT(!have(env, hashOf(p4)));
        }

        // Both propose their sets, which consensus cannot get hold of.
        propose(env, 3, prev, hashOf(p3));
        propose(env, 4, prev, hashOf(p4));
        BEAST_EXPECT(!acquired(env, hashOf(p3)));
        BEAST_EXPECT(!acquired(env, hashOf(p4)));

        // One of them arrives from a peer. What it holds besides ttENTROPY
        // is what the other is built from. That one is handed to consensus
        // from within the call that handed over the first, which comes back
        // to us; it is built all the same, and reaches the round.
        env.app().getInboundTransactions().giveSet(hashOf(p3), p3, true);
        BEAST_EXPECT(have(env, hashOf(p3)));
        BEAST_EXPECT(have(env, hashOf(p4)));
        BEAST_EXPECT(acquired(env, hashOf(p3)));
        BEAST_EXPECT(acquired(env, hashOf(p4)));

        // And the position the round converges on is ready on their
        // transactions as well as on ours, before anybody has proposed it
        // or pushed an entropy set for it.
        auto const merged =
            makeSet(env, with(theirs, sorted(with(ourEntropy, {e3, e4}))));
        BEAST_EXPECT(!have(env, hashOf(merged)));
        propose(env, 6, prev, hashOf(merged));
        BEAST_EXPECT(have(env, hashOf(merged)));

        BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
    }

    void
    testNamedBase()
    {
        testcase("A base named and listed");
        using namespace jtx;

        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        // A second transaction in our open ledger.
        {
            Account const alice{"alice"};
            Account const bob{"bob"};
            env(pay(alice, bob, XRP(2)));
        }

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);
        if (!BEAST_EXPECT(base.size() == 2))
            return;

        startRound(env);
        closeOpenLedger(env);

        uint256 const ourBase = hashOf(makeSet(env, base));

        // An entropy set that names another base than ours is not built
        // from ours, though the transactions would make the set it names.
        auto const e3 = entropyTx(seq, 3);
        auto const p3 = makeSet(env, with(base, {e3}));
        BEAST_EXPECT(
            ops.processEntropySet(prev, hashOf(p3), {e3}, sha512Half(ourBase)));
        BEAST_EXPECT(!have(env, hashOf(p3)));

        // One that names ours is.
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p3), {e3}, ourBase));
        BEAST_EXPECT(have(env, hashOf(p3)));

        // A validator that closed before either of our transactions reached
        // it: the empty base needs no list.
        auto const e4 = entropyTx(seq, 4);
        auto const p4 = makeSet(env, {e4});
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p4), {e4}, uint256{}));
        BEAST_EXPECT(have(env, hashOf(p4)));

        // One that closed with the first of them only. Named alone, its
        // base is not one we hold. Listed, it is put together from the
        // transactions of ours.
        auto const e5 = entropyTx(seq, 5);
        auto const theirBase = makeSet(env, {base[0]});
        auto const p5 = makeSet(env, {base[0], e5});
        auto const info = entropy_set::describe(
            *theirBase, entropy_set::shortIDKey(prev, hashOf(p5)));
        BEAST_EXPECT(info.txns.size() == entropy_set::shortIDBytes);
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p5), {e5}, info.hash));
        BEAST_EXPECT(!have(env, hashOf(p5)));
        BEAST_EXPECT(ops.processEntropySet(
            prev, hashOf(p5), {e5}, info.hash, info.txns));
        BEAST_EXPECT(have(env, hashOf(p5)));

        // The next validator on that base names it and nothing more.
        auto const e6 = entropyTx(seq, 6);
        auto const p6 = makeSet(env, {base[0], e6});
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p6), {e6}, info.hash));
        BEAST_EXPECT(have(env, hashOf(p6)));

        BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
    }

    void
    testLateTransaction()
    {
        testcase("A listed transaction that arrives after we closed");
        using namespace jtx;
        using namespace std::chrono_literals;

        Env env{*this, envconfig(validator, ""), supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;

        startRound(env);
        closeOpenLedger(env);

        // A transaction reaches us after we closed. It is in our open
        // ledger and not in our position.
        env(pay(Account{"alice"}, Account{"bob"}, XRP(2)));
        auto const later = openTxns(env);
        if (!BEAST_EXPECT(later.size() == 2))
            return;

        // A validator that closed after us holds it, and lists it with the
        // rest of its base. Nothing we have had in a base of this round
        // goes by one of the short IDs, so the entropy set waits.
        auto const e5 = entropyTx(seq, 5);
        auto const theirBase = makeSet(env, later);
        auto const p5 = makeSet(env, with(later, {e5}));
        auto const info = entropy_set::describe(
            *theirBase, entropy_set::shortIDKey(prev, hashOf(p5)));
        BEAST_EXPECT(info.txns.size() == 2 * entropy_set::shortIDBytes);
        BEAST_EXPECT(ops.processEntropySet(
            prev, hashOf(p5), {e5}, info.hash, info.txns));
        BEAST_EXPECT(!have(env, hashOf(p5)));

        // Another message does not send us back to the open ledger.
        BEAST_EXPECT(ops.processEntropySet(
            prev, hashOf(p5), {e5}, info.hash, info.txns));
        BEAST_EXPECT(!have(env, hashOf(p5)));

        // The next timer tick does. The round is too young for the tick to
        // do anything else: the base is put together with the transaction
        // the open ledger has by now, and the set is built from it.
        ops.getConsensus().timerEntry(
            env.app().timeKeeper().closeTime() + 20min);
        BEAST_EXPECT(have(env, hashOf(p5)));

        // The next validator on that base only names it.
        auto const e6 = entropyTx(seq, 6);
        auto const p6 = makeSet(env, with(later, {e6}));
        BEAST_EXPECT(ops.processEntropySet(prev, hashOf(p6), {e6}, info.hash));
        BEAST_EXPECT(have(env, hashOf(p6)));

        BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
    }

    void
    testTracking()
    {
        testcase("Tracking server");
        using namespace jtx;

        // A server that does not validate takes a position with no ttENTROPY
        // in it, which is waiting on the validators' entropy: no validator
        // will agree to it as it is. What it is waiting for is built as the
        // entropy sets come in.
        Env env{*this, supported_amendments()};
        prepare(env);

        auto& ops = env.app().getOPs();
        auto const prev = env.closed()->info().hash;
        auto const seq = env.closed()->info().seq + 1;
        auto const base = openTxns(env);

        startRound(env);
        closeOpenLedger(env);

        auto const ours = ourSet(env);
        if (!ours)
            return;
        BEAST_EXPECT(entropy_set::closeTxns(*ours).empty());

        // the validators' initial positions
        auto const e1 = entropyTx(seq, 1);
        auto const e2 = entropyTx(seq, 2);
        auto const h1 = hashOf(makeSet(env, with(base, {e1})));
        auto const h2 = hashOf(makeSet(env, with(base, {e2})));
        BEAST_EXPECT(ops.processEntropySet(prev, h1, {e1}));
        BEAST_EXPECT(ops.processEntropySet(prev, h2, {e2}));
        BEAST_EXPECT(have(env, h1));
        BEAST_EXPECT(have(env, h2));

        // The position they converge on. Its entropy set has not arrived,
        // and consensus has the set the moment a validator proposes it.
        auto const merged = hashOf(makeSet(env, with(base, sorted({e1, e2}))));
        BEAST_EXPECT(!have(env, merged));
        propose(env, 1, prev, merged);
        BEAST_EXPECT(have(env, merged));

        // A late copy of its entropy set changes nothing.
        BEAST_EXPECT(ops.processEntropySet(prev, merged, sorted({e1, e2})));
        BEAST_EXPECT(have(env, merged));

        BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
    }

    void
    testEagerMerge()
    {
        testcase("Contributions merged as they arrive");
        using namespace jtx;

        // Consensus does not wait for the timer to merge the validators'
        // contributions into our position once it has a position, and the
        // transaction set it names, from as many validators as proposed in
        // the round before (Consensus::tryEagerForcedMerge). What completes
        // the picture is either a proposal or a transaction set, and the
        // set may be one we have just built from an entropy set, handed to
        // consensus while we are still going through the others.
        auto const run = [&](bool lastSetLate) {
            Env env{*this, envconfig(validator, ""), supported_amendments()};
            prepare(env);
            closeWithProposers(env, 2);
            env(pay(Account{"alice"}, Account{"bob"}, XRP(1)));

            auto& ops = env.app().getOPs();
            auto const prev = env.closed()->info().hash;
            auto const seq = env.closed()->info().seq + 1;
            auto const base = openTxns(env);
            BEAST_EXPECT(base.size() == 1);

            startRound(env);
            closeOpenLedger(env);

            auto const ours = ourSet(env);
            if (!ours)
                return;
            auto const ourEntropy = entropy_set::closeTxns(*ours);
            if (!BEAST_EXPECT(ourEntropy.size() == 1))
                return;

            auto const unchanged = [&] {
                auto const set = ourSet(env);
                return set && hashOf(set) == hashOf(ours) &&
                    proposeSeq(env) == 0;
            };
            BEAST_EXPECT(unchanged());

            auto const e1 = entropyTx(seq, 1);
            auto const e2 = entropyTx(seq, 2);
            if (!BEAST_EXPECT(e1 && e2))
                return;
            auto const h1 = hashOf(makeSet(env, with(base, {e1})));
            auto const h2 = hashOf(makeSet(env, with(base, {e2})));

            // The first validator: its entropy set, then the position that
            // names the set built from it. That is one validator short of
            // the round before, and our position stays as it is.
            BEAST_EXPECT(ops.processEntropySet(prev, h1, {e1}));
            propose(env, 1, prev, h1, KeyType::ed25519);
            BEAST_EXPECT(acquired(env, h1));
            BEAST_EXPECT(unchanged());

            if (lastSetLate)
            {
                // The position of the second is here before its entropy
                // set. Everybody has been heard from, but consensus cannot
                // see into this position.
                propose(env, 2, prev, h2, KeyType::ed25519);
                BEAST_EXPECT(!acquired(env, h2));
                BEAST_EXPECT(unchanged());

                // The entropy set is what was missing. The set built from it
                // goes to consensus, which merges from within that call.
                BEAST_EXPECT(ops.processEntropySet(prev, h2, {e2}));
            }
            else
            {
                // The entropy set of the second, which no position names
                // yet, and then its position, which completes the picture.
                BEAST_EXPECT(ops.processEntropySet(prev, h2, {e2}));
                BEAST_EXPECT(have(env, h2));
                BEAST_EXPECT(unchanged());
                propose(env, 2, prev, h2, KeyType::ed25519);
            }
            BEAST_EXPECT(acquired(env, h2));

            // Our position holds both contributions besides our own, and
            // has been shared and proposed, without the timer having run.
            auto const txns = sorted(with(ourEntropy, {e1, e2}));
            auto const merged = hashOf(makeSet(env, with(base, txns)));
            auto const now = ourSet(env);
            BEAST_EXPECT(now && hashOf(now) == merged);
            BEAST_EXPECT(proposeSeq(env) == 1);
            BEAST_EXPECT(acquired(env, merged));

            // The validators get there too. Their entropy set for it tells
            // us nothing new, and nothing more is merged.
            BEAST_EXPECT(ops.processEntropySet(prev, merged, txns));
            BEAST_EXPECT(have(env, merged));
            auto const still = ourSet(env);
            BEAST_EXPECT(still && hashOf(still) == merged);
            BEAST_EXPECT(proposeSeq(env) == 1);
            BEAST_EXPECT(phase(env) == ConsensusPhase::establish);
        };

        run(false);
        run(true);
    }

public:
    void
    run() override
    {
        testBeforeOurPosition();
        testFirstInRound();
        testWithOurPosition();
        testBounded();
        testSameContent();
        testNotValidating();
        testOtherBase();
        testNamedBase();
        testLateTransaction();
        testTracking();
        testEagerMerge();
    }
};

BEAST_DEFINE_TESTSUITE(RCLConsensusEntropySet, app, ripple);

}  // namespace test
}  // namespace ripple
