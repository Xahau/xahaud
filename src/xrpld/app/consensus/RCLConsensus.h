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

#ifndef RIPPLE_APP_CONSENSUS_RCLCONSENSUS_H_INCLUDED
#define RIPPLE_APP_CONSENSUS_RCLCONSENSUS_H_INCLUDED

#include <xrpld/app/consensus/RCLCensorshipDetector.h>
#include <xrpld/app/consensus/RCLCxLedger.h>
#include <xrpld/app/consensus/RCLCxPeerPos.h>
#include <xrpld/app/consensus/RCLCxTx.h>
#include <xrpld/app/consensus/RCLEntropySet.h>
#include <xrpld/app/misc/FeeVote.h>
#include <xrpld/app/misc/NegativeUNLVote.h>
#include <xrpld/consensus/Consensus.h>
#include <xrpld/core/JobQueue.h>
#include <xrpld/overlay/Message.h>
#include <xrpld/shamap/SHAMap.h>
#include <xrpl/basics/CountedObject.h>
#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/RippleLedgerHash.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/STValidation.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>

namespace ripple {

class InboundTransactions;
class LocalTxs;
class LedgerMaster;
class OpenView;
class ValidatorKeys;

/** Manages the generic consensus algorithm for use by the RCL.
 */
class RCLConsensus
{
    /** Warn for transactions that haven't been included every so many ledgers.
     */
    constexpr static unsigned int censorshipWarnInternal = 15;

    // Implements the Adaptor template interface required by Consensus.
    class Adaptor
    {
        Application& app_;
        std::unique_ptr<FeeVote> feeVote_;
        LedgerMaster& ledgerMaster_;
        LocalTxs& localTxs_;
        InboundTransactions& inboundTransactions_;
        beast::Journal const j_;

        // If the server is validating, the necessary keying information:
        ValidatorKeys const& validatorKeys_;

        // A randomly selected non-zero value used to tag our validations
        std::uint64_t const valCookie_;

        // Ledger we most recently needed to acquire
        LedgerHash acquiringLedger_;
        ConsensusParms parms_;

        // The timestamp of the last validation we used
        NetClock::time_point lastValidationTime_;

        // These members are queried via public accesors and are atomic for
        // thread safety.
        std::atomic<bool> validating_{false};
        std::atomic<std::size_t> prevProposers_{0};
        std::atomic<std::chrono::milliseconds> prevRoundTime_{
            std::chrono::milliseconds{0}};
        std::atomic<ConsensusMode> mode_{ConsensusMode::observing};

        RCLCensorshipDetector<TxID, LedgerIndex> censorshipDetector_;
        NegativeUNLVote nUnlVote_;

        // featureRNG: the secret behind the commitment in our most recent
        // entropy contribution, as {commitment, secret}. Only touched by
        // onClose, which runs under the consensus lock.
        std::optional<std::pair<uint256, uint256>> rngSecret_;

        // featureRNG: builds the transaction sets of this round's positions
        // from the entropy sets validators push, ahead of the proposals
        // that name them (see RCLEntropySet.h). Only touched under the
        // consensus lock.
        entropy_set::Assembler entropySets_;

        // The open ledger entropySets_ last took a base from in this round,
        // if any, so that each one is only gone through once. Only touched
        // under the consensus lock.
        std::shared_ptr<OpenView const> entropyOpen_;

        // Whether featureRNG is enabled in the ledger the round we were last
        // started on builds on.
        bool rngRound_ = false;

        // Whether rebuildEntropySets is running, and whether it was called
        // again from within, through the sets it handed over. Only touched
        // under the consensus lock.
        bool rebuilding_ = false;
        bool rebuildAgain_ = false;

    public:
        using Ledger_t = RCLCxLedger;
        using NodeID_t = NodeID;
        using NodeKey_t = PublicKey;
        using TxSet_t = RCLTxSet;
        using PeerPosition_t = RCLCxPeerPos;

        using Result = ConsensusResult<Adaptor>;

        Adaptor(
            Application& app,
            std::unique_ptr<FeeVote>&& feeVote,
            LedgerMaster& ledgerMaster,
            LocalTxs& localTxs,
            InboundTransactions& inboundTransactions,
            ValidatorKeys const& validatorKeys,
            beast::Journal journal);

        bool
        validating() const
        {
            return validating_;
        }

        std::size_t
        prevProposers() const
        {
            return prevProposers_;
        }

        std::chrono::milliseconds
        prevRoundTime() const
        {
            return prevRoundTime_;
        }

        ConsensusMode
        mode() const
        {
            return mode_;
        }

        /** Called before kicking off a new consensus round.

            @param prevLedger Ledger that will be prior ledger for next round
            @param nowTrusted the new validators
            @return Whether we enter the round proposing
        */
        bool
        preStartRound(
            RCLCxLedger const& prevLedger,
            hash_set<NodeID> const& nowTrusted);

        bool
        haveValidated() const;

        LedgerIndex
        getValidLedgerIndex() const;

        std::pair<std::size_t, hash_set<NodeKey_t>>
        getQuorumKeys() const;

        std::size_t
        laggards(Ledger_t::Seq const seq, hash_set<NodeKey_t>& trustedKeys)
            const;

        /** Whether I am a validator.
         *
         * @return whether I am a validator.
         */
        bool
        validator() const;

        /** Update operating mode based on current peer positions.
         *
         * If our current ledger has no agreement from the network,
         * then we cannot be in the omFULL mode.
         *
         * @param positions Number of current peer positions.
         */
        void
        updateOperatingMode(std::size_t const positions) const;

        /** Consensus simulation parameters
         */
        ConsensusParms const&
        parms() const
        {
            return parms_;
        }

        /** featureRNG: if tx is a validator's entropy contribution for the
            ledger after prevLedger, the NodeID of that validator.

            Consensus votes for such a transaction while it is in its owner's
            own position during the opening window of the establish phase.
        */
        std::optional<NodeID>
        forcedTxOwner(RCLCxTx const& tx, RCLCxLedger const& prevLedger) const;

        /** featureRNG: remember an entropy set a trusted validator pushed,
            for rebuildEntropySets to build its transaction set from. Content
            already remembered is not remembered again.

            Must be called under the consensus lock.

            @param prevLedger The ledger the validator's position builds on
            @param setHash The transaction set of that position
            @param txns The close-time transactions of that set
            @param base What the validator said about the rest of that set
        */
        void
        addEntropySet(
            RCLCxLedger::ID const& prevLedger,
            RCLTxSet::ID const& setHash,
            entropy_set::Txns txns,
            std::optional<entropy_set::BaseInfo> base = std::nullopt);

        /** featureRNG: a transaction set of this round that we did not make
            ourselves: one that arrived from a peer, or that a position names
            and we held. Validators' positions differ by their close-time
            transactions and usually by nothing else, so the rest of this set
            is what other sets of the round are built from, as well as the
            rest of our own.

            Must be called under the consensus lock.
        */
        void
        addEntropyBase(RCLTxSet const& set);

        /** featureRNG: build every transaction set of this round that we can
            from the entropy sets we remember, ahead of the proposals that
            name them.

            They are built from our own position, from the open ledger while
            we do not have a position (when a round first needs it, and
            after that only on a timer tick, see `tick`), and from the sets
            given to addEntropyBase. Once we have a position the open ledger
            is looked at again, on a timer tick, when a validator lists
            transactions for its base that we have not had in ours: they may
            have reached us since. A set a validator's entropy set named is
            put where the position that names it finds it
            (InboundTransactions), and is handed to consensus as if it had
            been acquired from a peer if one already does. A set built on
            the expectation that validators merge each other's contributions
            is kept until a position names it (see acquireTxSet). What
            cannot be built yet stays until a later call can build it or
            newer entropy sets push it out, and is acquired from peers in
            the meantime as before.

            Sets are handed over only once the building is done. Handing one
            over calls back into consensus and from there into this function
            again (NetworkOPs::mapComplete, RCLConsensus::gotTxSet): such a
            nested call does nothing but ask the caller for another pass.

            Must be called under the consensus lock, and not from within a
            call into Consensus.

            @param prevLedger The ledger this round builds on
            @param seq The sequence of the ledger this round builds
            @param ours The transaction set of our position, if we have one
            @param open Whether our ledger is still open
            @param tick Whether the open ledger may be looked at again
                        once a base has been taken from it in this round.
                        It is a new view after every transaction applied to
                        it, so this is only done on a timer tick.
            @param missing The sets peers' positions name that consensus does
                           not hold (see Consensus::missingTxSets)
            @return Whether a nested call asked for another pass, with
                    consensus' current state.
        */
        bool
        rebuildEntropySets(
            RCLCxLedger::ID const& prevLedger,
            LedgerIndex seq,
            RCLTxSet const* ours,
            bool open,
            bool tick,
            std::vector<RCLTxSet::ID> const& missing);

        /** featureRNG: how long a server that is not proposing puts off
            accepting a round the network has moved on from, while most
            peers hold a position whose transaction set it does not hold.

            Such a server has no entropy contribution of its own, and the
            position it takes when it closes holds none at all: it is waiting
            on the validators' entropy. As long as their sets have not
            reached it, its position is not what they agreed on.

            @see Consensus::awaitTxSets
        */
        std::chrono::milliseconds
        txSetGrace(RCLCxLedger const& prevLedger) const;

    private:
        /** The transactions of an open ledger as a transaction set, which is
            our initial position before any pseudo-transactions are added.
        */
        std::shared_ptr<SHAMap>
        openTxSet(OpenView const& view) const;

        /** featureRNG: push the close-time transactions of a position we
            are proposing (its ttENTROPY and vote pseudo-transactions),
            unless another validator has already pushed the same ones for
            the same position. With them goes the hash of the rest
            of the position and, unless this round has had it already, the
            short IDs of those transactions (see entropy_set::BaseInfo).
        */
        void
        shareEntropySet(RCLCxPeerPos::Proposal const& proposal);

        /** featureRNG: build our entropy contribution for the ledger after
            prevLedger, revealing our previous secret if the ledger holds its
            commitment, and committing to a fresh one.
        */
        std::optional<STTx>
        makeEntropyTx(std::shared_ptr<Ledger const> const& prevLedger);

        //---------------------------------------------------------------------
        // The following members implement the generic Consensus requirements
        // and are marked private to indicate ONLY Consensus<Adaptor> will call
        // them (via friendship). Since they are called only from
        // Consensus<Adaptor> methods and since RCLConsensus::consensus_ should
        // only be accessed under lock, these will only be called under lock.
        //
        // In general, the idea is that there is only ONE thread that is running
        // consensus code at anytime. The only special case is the dispatched
        // onAccept call, which does not take a lock and relies on Consensus not
        // changing state until a future call to startRound.
        friend class Consensus<Adaptor>;

        /** Attempt to acquire a specific ledger.

            If not available, asynchronously acquires from the network.

            @param hash The ID/hash of the ledger acquire
            @return Optional ledger, will be seated if we locally had the ledger
        */
        std::optional<RCLCxLedger>
        acquireLedger(LedgerHash const& hash);

        /** Share the given proposal with all peers

            @param peerPos The peer position to share.
         */
        void
        share(RCLCxPeerPos const& peerPos);

        /** Share disputed transaction to peers.

            Only share if the provided transaction hasn't been shared recently.

            @param tx The disputed transaction to share.
        */
        void
        share(RCLCxTx const& tx);

        /** Acquire the transaction set associated with a proposal.

            If the transaction set is not available locally, will attempt
            acquire it from the network.

            @param setId The transaction set ID associated with the proposal
            @return Optional set of transactions, seated if available.
       */
        std::optional<RCLTxSet>
        acquireTxSet(RCLTxSet::ID const& setId);

        /** Whether the open ledger has any transactions
         */
        bool
        hasOpenTransactions() const;

        /** Number of proposers that have validated the given ledger

            @param h The hash of the ledger of interest
            @return the number of proposers that validated a ledger
        */
        std::size_t
        proposersValidated(LedgerHash const& h) const;

        /** Number of proposers that have validated a ledger descended from
           requested ledger.

            @param ledger The current working ledger
            @param h The hash of the preferred working ledger
            @return The number of validating peers that have validated a ledger
                    descended from the preferred working ledger.
        */
        std::size_t
        proposersFinished(RCLCxLedger const& ledger, LedgerHash const& h) const;

        /** Propose the given position to my peers.

            @param proposal Our proposed position
        */
        void
        propose(RCLCxPeerPos::Proposal const& proposal);

        /** Share the given tx set to peers.

            @param txns The TxSet to share.
        */
        void
        share(RCLTxSet const& txns);

        /** Get the ID of the previous ledger/last closed ledger(LCL) on the
           network

            @param ledgerID ID of previous ledger used by consensus
            @param ledger Previous ledger consensus has available
            @param mode Current consensus mode
            @return The id of the last closed network

            @note ledgerID may not match ledger.id() if we haven't acquired
                  the ledger matching ledgerID from the network
         */
        uint256
        getPrevLedger(
            uint256 ledgerID,
            RCLCxLedger const& ledger,
            ConsensusMode mode);

        /** Notified of change in consensus mode

            @param before The prior consensus mode
            @param after The new consensus mode
        */
        void
        onModeChange(ConsensusMode before, ConsensusMode after);

        /** Close the open ledger and return initial consensus position.

           @param ledger the ledger we are changing to
           @param closeTime When consensus closed the ledger
           @param mode Current consensus mode
           @return Tentative consensus result
        */
        Result
        onClose(
            RCLCxLedger const& ledger,
            NetClock::time_point const& closeTime,
            ConsensusMode mode);

        /** Process the accepted ledger.

            @param result The result of consensus
            @param prevLedger The closed ledger consensus worked from
            @param closeResolution The resolution used in agreeing on an
                                   effective closeTime
            @param rawCloseTimes The unrounded closetimes of ourself and our
                                 peers
            @param mode Our participating mode at the time consensus was
                        declared
            @param consensusJson Json representation of consensus state
            @param validating whether this is a validator
        */
        void
        onAccept(
            Result const& result,
            RCLCxLedger const& prevLedger,
            NetClock::duration const& closeResolution,
            ConsensusCloseTimes const& rawCloseTimes,
            ConsensusMode const& mode,
            Json::Value&& consensusJson,
            const bool validating);

        /** Process the accepted ledger that was a result of simulation/force
            accept.

            @ref onAccept
        */
        void
        onForceAccept(
            Result const& result,
            RCLCxLedger const& prevLedger,
            NetClock::duration const& closeResolution,
            ConsensusCloseTimes const& rawCloseTimes,
            ConsensusMode const& mode,
            Json::Value&& consensusJson);

        /** Notify peers of a consensus state change

            @param ne Event type for notification
            @param ledger The ledger at the time of the state change
            @param haveCorrectLCL Whether we believe we have the correct LCL.
        */
        void
        notify(
            protocol::NodeEvent ne,
            RCLCxLedger const& ledger,
            bool haveCorrectLCL);

        /** Accept a new ledger based on the given transactions.

            @ref onAccept
         */
        void
        doAccept(
            Result const& result,
            RCLCxLedger const& prevLedger,
            NetClock::duration closeResolution,
            ConsensusCloseTimes const& rawCloseTimes,
            ConsensusMode const& mode,
            Json::Value&& consensusJson);

        /** Build the new last closed ledger.

            Accept the given the provided set of consensus transactions and
            build the last closed ledger. Since consensus just agrees on which
            transactions to apply, but not whether they make it into the closed
            ledger, this function also populates retriableTxs with those that
            can be retried in the next round.

            @param previousLedger Prior ledger building upon
            @param retriableTxs On entry, the set of transactions to apply to
                                the ledger; on return, the set of transactions
                                to retry in the next round.
            @param closeTime The time the ledger closed
            @param closeTimeCorrect Whether consensus agreed on close time
            @param closeResolution Resolution used to determine consensus close
                                   time
            @param roundTime Duration of this consensus round
            @param failedTxs Populate with transactions that we could not
                             successfully apply.
            @return The newly built ledger
        */
        RCLCxLedger
        buildLCL(
            RCLCxLedger const& previousLedger,
            CanonicalTXSet& retriableTxs,
            NetClock::time_point closeTime,
            bool closeTimeCorrect,
            NetClock::duration closeResolution,
            std::chrono::milliseconds roundTime,
            std::set<TxID>& failedTxs);

        /** Validate the given ledger and share with peers as necessary

            @param ledger The ledger to validate
            @param txns The consensus transaction set
            @param proposing Whether we were proposing transactions while
                             generating this ledger.  If we are not proposing,
                             a validation can still be sent to inform peers that
                             we know we aren't fully participating in consensus
                             but are still around and trying to catch up.
        */
        void
        validate(
            RCLCxLedger const& ledger,
            RCLTxSet const& txns,
            bool proposing);
    };

public:
    //! Constructor
    RCLConsensus(
        Application& app,
        std::unique_ptr<FeeVote>&& feeVote,
        LedgerMaster& ledgerMaster,
        LocalTxs& localTxs,
        InboundTransactions& inboundTransactions,
        Consensus<Adaptor>::clock_type const& clock,
        ValidatorKeys const& validatorKeys,
        beast::Journal journal);

    RCLConsensus(RCLConsensus const&) = delete;

    RCLConsensus&
    operator=(RCLConsensus const&) = delete;

    //! Whether we are validating consensus ledgers.
    bool
    validating() const
    {
        return adaptor_.validating();
    }

    //! Get the number of proposing peers that participated in the previous
    //! round.
    std::size_t
    prevProposers() const
    {
        return adaptor_.prevProposers();
    }

    /** Get duration of the previous round.

        The duration of the round is the establish phase, measured from closing
        the open ledger to accepting the consensus result.

        @return Last round duration in milliseconds
    */
    std::chrono::milliseconds
    prevRoundTime() const
    {
        return adaptor_.prevRoundTime();
    }

    //! @see Consensus::mode
    ConsensusMode
    mode() const
    {
        return adaptor_.mode();
    }

    ConsensusPhase
    phase() const
    {
        return consensus_.phase();
    }

    //! @see Consensus::getJson
    Json::Value
    getJson(bool full) const;

    /** Adjust the set of trusted validators and kick-off the next round of
       consensus. For more details, @see Consensus::startRound
     */
    void
    startRound(
        NetClock::time_point const& now,
        RCLCxLedger::ID const& prevLgrId,
        RCLCxLedger const& prevLgr,
        hash_set<NodeID> const& nowUntrusted,
        hash_set<NodeID> const& nowTrusted,
        std::unique_ptr<std::stringstream> const& clog);

    //! @see Consensus::timerEntry
    void
    timerEntry(
        NetClock::time_point const& now,
        std::unique_ptr<std::stringstream> const& clog = {});

    //! @see Consensus::gotTxSet
    void
    gotTxSet(NetClock::time_point const& now, RCLTxSet const& txSet);

    /** featureRNG: a trusted validator pushed the close-time transactions
        of one of its positions (see RCLEntropySet.h).

        If they complete a transaction set we can otherwise build from our own
        position, consensus gets that set without requesting it from a peer.

        @param prevLedger The ledger the validator's position builds on
        @param setHash The transaction set of that position
        @param txns The close-time transactions of that set
        @param base What the validator said about the rest of that set
        @return Whether the position builds on the ledger our round builds
                on. As with a proposal, only then should it be relayed, so
                that an old entropy set cannot be flooded again.
    */
    bool
    gotEntropySet(
        RCLCxLedger::ID const& prevLedger,
        RCLTxSet::ID const& setHash,
        entropy_set::Txns txns,
        std::optional<entropy_set::BaseInfo> base = std::nullopt);

    // @see Consensus::prevLedgerID
    RCLCxLedger::ID
    prevLedgerID() const
    {
        std::lock_guard _{mutex_};
        return consensus_.prevLedgerID();
    }

    //! @see Consensus::simulate
    void
    simulate(
        NetClock::time_point const& now,
        std::optional<std::chrono::milliseconds> consensusDelay);

    //! @see Consensus::proposal
    bool
    peerProposal(
        NetClock::time_point const& now,
        RCLCxPeerPos const& newProposal);

    ConsensusParms const&
    parms() const
    {
        return adaptor_.parms();
    }

private:
    // Since Consensus does not provide intrinsic thread-safety, this mutex
    // guards all calls to consensus_. adaptor_ uses atomics internally
    // to allow concurrent access of its data members that have getters.
    mutable std::recursive_mutex mutex_;

    // featureRNG: try the entropy sets we remember against our current
    // position. `tick` on a timer tick only (see
    // Adaptor::rebuildEntropySets). Requires mutex_.
    void
    rebuildEntropySets(bool tick = false);

    Adaptor adaptor_;
    Consensus<Adaptor> consensus_;
    beast::Journal const j_;
};

/** Collects logging information.
 *
 * Eases correlating multiple data points together to
 * help follow flow of a complex activity, such as
 * consensus heartbeat timer. If we
 * are a validator, then always write output to
 * debug log on destruction. Otherwise, INFO
 * level.
 */
class RclConsensusLogger
{
    std::string header_;
    beast::Journal j_;
    std::unique_ptr<std::stringstream> ss_;
    std::chrono::steady_clock::time_point start_;

public:
    explicit RclConsensusLogger(
        const char* label,
        bool validating,
        beast::Journal j);
    ~RclConsensusLogger();

    std::unique_ptr<std::stringstream> const&
    ss()
    {
        return ss_;
    }
};
}  // namespace ripple

#endif
