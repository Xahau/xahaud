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

#ifndef RIPPLE_APP_CONSENSUS_RCLENTROPYSET_H_INCLUDED
#define RIPPLE_APP_CONSENSUS_RCLENTROPYSET_H_INCLUDED

#include <xrpld/shamap/SHAMap.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace ripple {

/** featureRNG: pushing the ttENTROPY transactions of a position.

    With featureRNG every validator's position carries its own ttENTROPY
    pseudo-transaction, so no two initial positions are the same set and a
    server can no longer build the sets its peers propose from the
    transactions it already holds. It has to request each of them.

    An entropy set is everything a server is missing in the common case: the
    ttENTROPY transactions of one position, sent by the validator that took
    the position (TMEntropySet). A receiver adds them to the other
    transactions of its own position and, if the result hashes to the set the
    validator named, has that set without asking anybody for it. If it does
    not, nothing is lost: the set is acquired from peers as before.

    These helpers are shared by the sender (RCLConsensus), the receiver
    (PeerImp, RCLConsensus) and the tests.
*/
namespace entropy_set {

using Txns = std::vector<boost::intrusive_ptr<SHAMapItem const>>;

/** The most transactions an entropy set may carry. There is one per
    contributing validator, so this is far above any real UNL.
*/
constexpr std::size_t maxTxns = 256;

/** The largest transaction an entropy set may carry. The transaction
    featureRNG builds is under 150 bytes.
*/
constexpr std::size_t maxTxnBytes = 1024;

/** The ID of a serialized transaction. */
uint256
txID(Slice const& tx);

/** Whether a serialized transaction starts like a ttENTROPY.

    Cheap enough to run over every transaction of a large set. Only
    transactions that pass are deserialized.
*/
bool
looksLikeEntropyTx(Slice const& tx);

/** The transaction set item for a serialized ttENTROPY.

    @return The item, keyed by the transaction ID, or nullptr unless `tx` is
            the canonical serialization of a ttENTROPY of at most maxTxnBytes.
*/
boost::intrusive_ptr<SHAMapItem const>
makeItem(Slice const& tx);

/** The ledger a ttENTROPY is for: its sfLedgerSequence.

    @param item An item makeItem made.
*/
std::uint32_t
ledgerSeq(SHAMapItem const& item);

/** Whether a transaction set item is one makeItem would have made.

    The sender uses this to choose what goes into an entropy set and the
    receiver uses it to choose what to drop from its own position before
    adding them, so both sides always agree on what "the ttENTROPY
    transactions of a set" are.
*/
bool
isEntropyItem(SHAMapItem const& item);

/** The ttENTROPY transactions of a transaction set, ordered by ID. */
Txns
entropyTxns(SHAMap const& set);

/** An immutable copy of a transaction set without its ttENTROPY
    transactions.
*/
std::shared_ptr<SHAMap>
withoutEntropy(SHAMap const& set);

/** A copy of a transaction set with transactions added to it.

    @param base The set to add to.
    @param txns The transactions to add.
    @return The immutable set, or nullptr if `base` already holds one of
            `txns`.
*/
std::shared_ptr<SHAMap>
assemble(SHAMap const& base, Txns const& txns);

/** Build the transaction set a validator named from an entropy set.

    @param base    Our transactions other than ttENTROPY (see withoutEntropy).
    @param txns    The transactions of the entropy set.
    @param setHash The transaction set the entropy set is for.
    @return The immutable set, or nullptr if `base` plus `txns` is not the
            set with that hash.
*/
std::shared_ptr<SHAMap>
rebuild(SHAMap const& base, Txns const& txns, uint256 const& setHash);

/** What the validator signs: the previous ledger, the transaction set, and
    the IDs of its ttENTROPY transactions in ascending order.

    The digest does not depend on the signer, so it also identifies an entropy
    set's content: every validator that reaches the same position produces
    the same digest.
*/
uint256
digest(
    uint256 const& prevLedger,
    uint256 const& setHash,
    std::vector<uint256> const& txIDs);

/** digest() for a list of transaction set items. */
uint256
digest(uint256 const& prevLedger, uint256 const& setHash, Txns const& txns);

/** Identifies one signed entropy set message, for duplicate suppression.

    It covers the signature, so a copy with a bad signature cannot suppress
    the real message.
*/
uint256
uniqueId(uint256 const& digest, Slice const& publicKey, Slice const& signature);

/** Builds the transaction sets of a round's positions before they are
    needed.

    With featureRNG a server knows two things about every round ahead of
    time: no position a validator takes can be built from what the server
    holds, and what is missing, the validators' ttENTROPY transactions, is on
    its way in entropy sets. So it does not wait to be asked for a set. From
    every entropy set and every transaction set of the round it gets hold of,
    it builds what it can:

    - the set each entropy set names, from every base it has. A base is the
      transactions other than ttENTROPY of a set of this round: our own
      position, the open ledger before we have a position (in a slot of its
      own, see openBase), and every set acquired from a peer. A validator
      whose other transactions are not ours usually shares them with the
      validators whose sets we did acquire.
    - for every base, that base with every ttENTROPY of the round we have
      seen. This is the position the round converges on once each validator
      has merged the others' contributions, so it is there when the first
      validator proposes it, whether or not the entropy set for it arrives.

    Everything is built to a hash, so a base or a transaction that does not
    belong costs a comparison and nothing else. A ttENTROPY is only ever
    learned for the ledger the round builds: one for any other ledger would
    end up in every set built for the "nobody has named it yet" case, and
    none of them could match.

    Not thread safe.
*/
class Assembler
{
public:
    /** The most entropy sets remembered. A round produces about one per
        validator plus one per merged position, so this is several rounds.
    */
    static constexpr std::size_t maxPending = 256;

    /** The most bases sets are built from, not counting the open ledger's
        (see openBase).
    */
    static constexpr std::size_t maxBases = 8;

    /** The most sets kept that no entropy set has named. */
    static constexpr std::size_t maxCandidates = 64;

    /** Work on the round that builds on a ledger.

        Entropy sets pushed for that round before we got to it are put to
        use. What was built for the round we were in is dropped.

        @param prevLedger The ledger the round builds on
        @param seq The sequence of the ledger the round builds: the only
                   one a ttENTROPY of the round can be for
        @return Whether we were working on another round.
    */
    bool
    round(uint256 const& prevLedger, std::uint32_t seq);

    /** Remember an entropy set a trusted validator pushed, for any round.

        Content already remembered is not remembered again. When full, the
        oldest entropy set of a round other than ours makes room, so that
        nothing a peer replays can cost us one we are waiting to use.

        @param prevLedger The ledger the validator's position builds on
        @param setHash The transaction set of that position
        @param txns The ttENTROPY transactions of that set
    */
    void
    push(uint256 const& prevLedger, uint256 const& setHash, Txns txns);

    /** A transaction set of this round that we hold: our own position, the
        open ledger while we have no position, or a set acquired from a peer.

        Its transactions other than ttENTROPY become a base, its ttENTROPY
        transactions are added to the ones we know, and an entropy set
        waiting to build it is dropped.

        A set holding a ttENTROPY for another ledger is not of this round (a
        late acquisition for the round before, say) and is ignored.

        When there are maxBases bases already, the oldest one makes room.

        If its base is the one taken from the open ledger, that base is kept
        from here on like any other: the open ledger moving on no longer
        replaces it.

        @return Whether the set is of this round.
    */
    bool
    base(SHAMap const& set);

    /** The open ledger, while we have no position of our own.

        Like base(), but there is only ever one open-ledger base, and it is
        not counted against maxBases: the open ledger changes with every
        transaction applied to it, and it must not push out the bases taken
        from sets peers acquired. A new one replaces the last, unless a set
        given to base() has shown the last to be a base of this round.
    */
    void
    openBase(SHAMap const& set);

    /** Build everything that can be built and has not been.

        @return The sets entropy sets named that could now be built. Each is
                returned once.
    */
    std::vector<std::shared_ptr<SHAMap>>
    build();

    /** A set build() made that no entropy set has named so far.

        @return The set with this hash, or nullptr.
    */
    std::shared_ptr<SHAMap>
    candidate(uint256 const& setHash) const;

    /** The entropy sets for this round whose sets we could not build yet. */
    std::size_t
    waiting() const;

    /** The ttENTROPY transactions of this round we have seen. */
    std::size_t
    known() const
    {
        return txns_.size();
    }

private:
    struct Pending
    {
        uint256 prevLedger;
        uint256 setHash;
        Txns txns;
        // The newest base we failed to build it from, so that each base is
        // only tried once.
        std::uint64_t tried = 0;
    };

    struct Base
    {
        std::uint64_t serial;
        std::shared_ptr<SHAMap> set;
        uint256 hash;
        // How many of txns_ the candidate we last built from it held.
        std::size_t candidateOf = 0;
        // Taken from the open ledger (see openBase).
        bool open = false;
    };

    // Add a base, unless we have it. Returns false if we have it.
    bool
    addBase(std::shared_ptr<SHAMap> stripped, bool open);

    // Whether we have the base with this hash. If it is the open ledger's,
    // it stops being that and is counted against maxBases from here on.
    bool
    keepBase(uint256 const& hash);

    // Drop the oldest counted base if there are maxBases of them.
    void
    makeRoom();

    // Remember the ttENTROPY transactions of this round among txns.
    void
    learn(Txns const& txns);

    bool
    hasBase(uint256 const& hash) const;

    // The ledger the round we are working on builds on.
    uint256 round_;

    // The ledger the round we are working on builds.
    std::uint32_t seq_ = 0;

    // Oldest first, for every round.
    std::vector<Pending> pending_;

    // Everything below is for round_.

    // Oldest first.
    std::vector<Base> bases_;
    std::uint64_t serial_ = 0;

    // The sets we hold or have built, and the base of each.
    std::map<uint256, uint256> sets_;

    // Every ttENTROPY transaction seen for seq_, by ID. Only ever added
    // to.
    std::map<uint256, boost::intrusive_ptr<SHAMapItem const>> txns_;

    // Oldest first.
    std::vector<std::pair<uint256, std::shared_ptr<SHAMap>>> candidates_;
};

}  // namespace entropy_set
}  // namespace ripple

#endif
