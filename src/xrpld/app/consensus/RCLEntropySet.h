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
#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace ripple {

/** featureRNG: pushing the close-time transactions of a position.

    With featureRNG every validator's position carries its own ttENTROPY
    pseudo-transaction, so no two initial positions are the same set and a
    server can no longer build the sets its peers propose from the
    transactions it already holds. It has to request each of them.

    What a validator's position holds that a server cannot have is what the
    validator added when it closed: its ttENTROPY, and on the ledgers where
    validators vote, its vote pseudo-transactions (ttFEE, ttAMENDMENT,
    ttUNL_MODIFY, ttUNL_REPORT). These are a position's close-time
    transactions. Everything else in it came from the validator's open
    ledger, pseudo-transactions included: ttCRON and ttEMIT_FAILURE are put
    into the open ledger by every server alike.

    An entropy set is everything a server is missing in the common case: the
    close-time transactions of one position, sent by the validator that took
    the position (TMEntropySet). A receiver adds them to the other
    transactions of its own position and, if the result hashes to the set the
    validator named, has that set without asking anybody for it. If it does
    not, nothing is lost: the set is acquired from peers as before. A server
    that is not proposing adds nothing when it closes, so its own position is
    what every validator's is built on, on a ledger with votes as on any
    other.

    An entropy set also says what the rest of the position is, its base: the
    hash those transactions have as a transaction set of their own, and, the
    first time a base is pushed in a round, a short ID for each of them. With
    the hash a receiver knows at once whether it holds the base, instead of
    trying every base it has. With the short IDs it can put a base it does
    not hold together from the transactions it does hold, so a validator
    whose open ledger differed from ours by a few transactions does not cost
    a request either.

    These helpers are shared by the sender (RCLConsensus), the receiver
    (PeerImp, RCLConsensus) and the tests.
*/
namespace entropy_set {

using Txns = std::vector<boost::intrusive_ptr<SHAMapItem const>>;

/** The most transactions an entropy set may carry. A position holds one
    ttENTROPY per contributing validator, and where validators vote, a
    handful of votes and one ttUNL_REPORT per validator reported on. That is
    a little over twice the UNL at most, so this is far above any real one.
*/
constexpr std::size_t maxTxns = 256;

/** The largest transaction an entropy set may carry. The transaction
    featureRNG builds is under 150 bytes, and a vote is smaller.
*/
constexpr std::size_t maxTxnBytes = 1024;

/** The bytes of a short ID (see shortID). */
constexpr std::size_t shortIDBytes = 6;

/** The most transactions of a base an entropy set gives short IDs for. A
    larger base is named by its hash alone.
*/
constexpr std::size_t maxBaseTxns = 4096;

/** What an entropy set says about the base of the position it is for: the
    transactions of that position it does not carry.
*/
struct BaseInfo
{
    /** The hash of the base as a transaction set. */
    uint256 hash;

    /** The short IDs of the base's transactions, shortIDBytes each, most
        significant byte first, in ascending order. Empty if the sender did
        not list them: it had already done so in this round, or the base
        holds more than maxBaseTxns transactions.
    */
    Blob txns;
};

/** The key the short IDs of one entropy set are made with. */
struct ShortIDKey
{
    std::uint64_t k0;
    std::uint64_t k1;
};

/** The short ID key for the entropy set of a position.

    It depends on the position's transaction set, which nobody can know
    before the validator closes: a position holds the validator's own fresh
    commitment. So transactions cannot be made in advance to share a short
    ID, which would keep receivers from telling them apart.
*/
ShortIDKey
shortIDKey(uint256 const& prevLedger, uint256 const& setHash);

/** The short ID of a transaction: the low 48 bits of the SipHash-2-4 of its
    ID.
*/
std::uint64_t
shortID(ShortIDKey const& key, uint256 const& txID);

/** SipHash-2-4. Exposed for the tests. */
std::uint64_t
sipHash24(std::uint64_t k0, std::uint64_t k1, Slice const& data);

/** Whether `txns` is a well-formed BaseInfo::txns: whole short IDs, no more
    than maxBaseTxns of them, in strictly ascending order.
*/
bool
validBaseTxns(Slice const& txns);

/** The ID of a serialized transaction. */
uint256
txID(Slice const& tx);

/** Whether a transaction type is one a validator adds to its position when
    it closes (see above), and so one an entropy set carries.
*/
bool
isCloseType(std::uint16_t type);

/** Whether a serialized transaction starts like a close-time transaction.

    Cheap enough to run over every transaction of a large set. Only
    transactions that pass are deserialized.
*/
bool
looksLikeCloseTx(Slice const& tx);

/** The transaction set item for a serialized close-time transaction.

    @return The item, keyed by the transaction ID, or nullptr unless `tx` is
            the canonical serialization of a close-time transaction of at
            most maxTxnBytes that says which ledger it is for.
*/
boost::intrusive_ptr<SHAMapItem const>
makeItem(Slice const& tx);

/** The ledger a close-time transaction is for: its sfLedgerSequence.

    @param item An item makeItem made.
*/
std::uint32_t
ledgerSeq(SHAMapItem const& item);

/** Whether a transaction set item is one makeItem would have made.

    The sender uses this to choose what goes into an entropy set and the
    receiver uses it to choose what to drop from its own position before
    adding them, so both sides always agree on what "the close-time
    transactions of a set" are.
*/
bool
isCloseItem(SHAMapItem const& item);

/** The close-time transactions of a transaction set, ordered by ID. */
Txns
closeTxns(SHAMap const& set);

/** An immutable copy of a transaction set without its close-time
    transactions.
*/
std::shared_ptr<SHAMap>
withoutCloseTxns(SHAMap const& set);

/** A transaction set taken apart the way an entropy set carries it. */
struct Split
{
    /** Its close-time transactions, ordered by ID. */
    Txns txns;

    /** The rest, as an immutable transaction set. */
    std::shared_ptr<SHAMap> base;
};

/** closeTxns and withoutCloseTxns of a set, going through it once. */
Split
split(SHAMap const& set);

/** What an entropy set says about a base.

    @param base The base (see split)
    @param key  The short ID key of the entropy set
    @param list Whether to list the base's transactions. They are left out
                regardless if there are more than maxBaseTxns.
*/
BaseInfo
describe(SHAMap const& base, ShortIDKey const& key, bool list = true);

/** A copy of a transaction set with transactions added to it.

    @param base The set to add to.
    @param txns The transactions to add.
    @return The immutable set, or nullptr if `base` already holds one of
            `txns`.
*/
std::shared_ptr<SHAMap>
assemble(SHAMap const& base, Txns const& txns);

/** Build the transaction set a validator named from an entropy set.

    @param base    Our transactions other than the close-time ones (see
                   withoutCloseTxns).
    @param txns    The transactions of the entropy set.
    @param setHash The transaction set the entropy set is for.
    @return The immutable set, or nullptr if `base` plus `txns` is not the
            set with that hash.
*/
std::shared_ptr<SHAMap>
rebuild(SHAMap const& base, Txns const& txns, uint256 const& setHash);

/** What the validator signs: the previous ledger, the transaction set, what
    it says about the base, if anything, and the IDs of its close-time
    transactions in ascending order.

    The digest does not depend on the signer, so it also identifies an entropy
    set's content: every validator that reaches the same position and says
    the same about its base produces the same digest.

    @param base What the entropy set says about the base, or nullptr
*/
uint256
digest(
    uint256 const& prevLedger,
    uint256 const& setHash,
    std::vector<uint256> const& txIDs,
    BaseInfo const* base = nullptr);

/** digest() for a list of transaction set items. */
uint256
digest(
    uint256 const& prevLedger,
    uint256 const& setHash,
    Txns const& txns,
    BaseInfo const* base = nullptr);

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
    holds, and what is missing, the validators' close-time transactions, is on
    its way in entropy sets. So it does not wait to be asked for a set. From
    every entropy set and every transaction set of the round it gets hold of,
    it builds what it can:

    - the set each entropy set names, from the base it names. A base is the
      transactions other than the close-time ones of a set of this round: our
      own position, the open ledger (in a slot of its own, see openBase), and
      every set acquired from a peer. A validator whose other transactions are
      not ours usually shares them with the validators whose sets we did
      acquire. Where it does not, and its entropy set lists the short IDs of
      its base, the base is put together from the transactions of the bases we
      have had in this round. An entropy set that says nothing about its base
      is tried on every base we have.
    - for every base, that base with every close-time transaction of the
      round we have seen. This is the position the round converges on once
      each validator has merged the others' contributions, so it is there when
      the first validator proposes it, whether or not the entropy set for it
      arrives.

    Everything is built to a hash, so a base or a transaction that does not
    belong costs a comparison and nothing else. A close-time transaction is only
    ever learned for the ledger the round builds: one for any other ledger would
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
                   one a close-time transaction of the round can be for
        @return Whether we were working on another round.
    */
    bool
    round(uint256 const& prevLedger, std::uint32_t seq);

    /** Remember an entropy set a trusted validator pushed, for any round.

        Content already remembered is not remembered again. When full, the
        oldest entropy set of a round other than ours makes room, so that
        nothing a peer replays can cost us one we are waiting to use.

        The same set pushed again with more about its base (see BaseInfo)
        than we had is the exception: what it adds is kept.

        @param prevLedger The ledger the validator's position builds on
        @param setHash The transaction set of that position
        @param txns The close-time transactions of that set
        @param base What the entropy set says about the rest of that set
    */
    void
    push(
        uint256 const& prevLedger,
        uint256 const& setHash,
        Txns txns,
        std::optional<BaseInfo> base = std::nullopt);

    /** A transaction set of this round that we hold: our own position or a
        set acquired from a peer. The open ledger goes to openBase instead.

        Its transactions other than the close-time ones become a base, its
        close-time transactions are added to the ones we know, and an entropy
        set waiting to build it is dropped.

        A set holding a close-time transaction for another ledger is not of
        this round (a late acquisition for the round before, say) and is
        ignored.

        When there are maxBases bases already, the oldest one makes room.

        If its base is the one taken from the open ledger, that base is kept
        from here on like any other: the open ledger moving on no longer
        replaces it.

        @return Whether the set is of this round.
    */
    bool
    base(SHAMap const& set);

    /** The open ledger: while we have no position of our own, and after
        that when an entropy set lists transactions we have not had in any
        base (see starved), which the open ledger may have received since.

        Like base(), but there is only ever one open-ledger base, and it is
        not counted against maxBases: the open ledger changes with every
        transaction applied to it, and it must not push out the bases taken
        from sets acquired from peers. A new one replaces the last, unless a set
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

    /** The close-time transactions of this round we have seen. */
    std::size_t
    known() const
    {
        return txns_.size();
    }

    /** The entropy sets for this round that name a base we do not hold,
        whose transactions have been listed, at least one of which we have
        not had in any base. As of the last build().
    */
    std::size_t
    starved() const;

    /** Whether the transactions of a base have been listed in this round,
        in an entropy set pushed to us or one we said we sent.

        @param prevLedger The ledger the base's position builds on. Always
                          false unless it is the round we are working on.
    */
    bool
    described(uint256 const& prevLedger, uint256 const& baseHash) const;

    /** Whether an entropy set for this position has been pushed to us in
        this round, or we said we sent one.

        @param prevLedger The ledger the position builds on. Always false
                          unless it is the round we are working on.
        @param content digest() of the entropy set, with the hash of its
                       base and without the list of the base's transactions
                       (see contentOf). For an entropy set that says nothing
                       about its base, its digest().
    */
    bool
    pushed(uint256 const& prevLedger, uint256 const& content) const;

    /** We sent an entropy set. Does nothing unless it is for the round we
        are working on.

        @param content As for pushed()
        @param listed The base whose transactions it listed, if it did
    */
    void
    sent(
        uint256 const& prevLedger,
        uint256 const& content,
        std::optional<uint256> const& listed);

    /** What pushed() goes by: the digest of an entropy set that names the
        hash of its base and does not list the base's transactions. The same
        for every validator that reaches the position, whether or not it
        lists them.
    */
    static uint256
    contentOf(
        uint256 const& prevLedger,
        uint256 const& setHash,
        Txns const& txns,
        uint256 const& baseHash);

    /** The most transactions remembered for putting bases together from. */
    static constexpr std::size_t maxPool = 4 * maxBaseTxns;

private:
    struct Pending
    {
        uint256 prevLedger;
        uint256 setHash;
        Txns txns;
        // What it says about its base, if anything.
        std::optional<BaseInfo> base;
        // The newest base we failed to build it from, so that each base is
        // only tried once. Only for one that does not name its base.
        std::uint64_t tried = 0;
    };

    // The transactions of a base, as an entropy set of this round listed
    // them.
    struct Listed
    {
        // The set that entropy set was for: its short IDs are that set's.
        uint256 setHash;
        Blob txns;
        // What pool_ held, plus one, when we last failed to put the base
        // together.
        std::size_t triedPool = 0;
        // Whether that was for want of a transaction.
        bool starved = false;
        // The list turned out not to be of the base.
        bool wrong = false;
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

    // Remember the close-time transactions of this round among txns.
    void
    learn(Txns const& txns);

    // What an entropy set of this round tells us beyond the set it is for.
    void
    note(Pending const& pending);

    // The base with this hash, or nullptr. If we do not hold it but an
    // entropy set of this round listed its transactions, it is put together
    // from pool_ and made one of ours, if that can be done yet. The pointer
    // is good until the next base is added.
    Base const*
    findBase(uint256 const& hash);

    Base const*
    heldBase(uint256 const& hash) const;

    // Put a base together from the transactions listed for it.
    bool
    reconstruct(uint256 const& hash, Listed& listed);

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

    // Every close-time transaction seen for seq_, by ID. Only ever added
    // to.
    std::map<uint256, boost::intrusive_ptr<SHAMapItem const>> txns_;

    // Oldest first.
    std::vector<std::pair<uint256, std::shared_ptr<SHAMap>>> candidates_;

    // Every transaction a base of this round has held, by ID: what the bases
    // entropy sets list are put together from. Only ever added to, up to
    // maxPool.
    std::map<uint256, boost::intrusive_ptr<SHAMapItem const>> pool_;

    // The bases whose transactions have been listed (see described), by
    // hash. A base that has made room for newer ones is put together again
    // from here when an entropy set names it.
    std::map<uint256, Listed> described_;

    // The entropy sets pushed (see pushed).
    std::set<uint256> pushed_;
};

}  // namespace entropy_set
}  // namespace ripple

#endif
