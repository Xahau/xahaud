//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2020 Ripple Labs Inc.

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

#include <xrpld/app/consensus/RCLValidations.h>
#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/NegativeUNLVote.h>
#include <xrpld/shamap/SHAMapItem.h>
#include <xrpl/json/to_string.h>

namespace ripple {

NegativeUNLVote::NegativeUNLVote(
    NodeID const& myId,
    beast::Journal j,
    Application& app)
    : myId_(myId), j_(j), app_(app)
{
}

void
NegativeUNLVote::doVoting(
    std::shared_ptr<Ledger const> const& prevLedger,
    hash_set<PublicKey> const& unlKeys,
    RCLValidations& validations,
    std::shared_ptr<SHAMap> const& initialSet)
{
    // Voting steps:
    // -- build a reliability score table of validators
    // -- process the table and find all candidates to disable or to re-enable
    // -- pick one to disable and one to re-enable if any
    // -- if found candidates, add ttUNL_MODIFY Tx

    // Build NodeID set for internal use.
    // Build NodeID to PublicKey map for lookup before creating ttUNL_MODIFY Tx.
    hash_set<NodeID> unlNodeIDs;
    hash_map<NodeID, PublicKey> nidToKeyMap;
    for (auto const& k : unlKeys)
    {
        auto nid = calcNodeID(k);
        nidToKeyMap.emplace(nid, k);
        unlNodeIDs.emplace(nid);
    }

    // Build a reliability score table of validators. This only fails if
    // there isn't enough ledger history; it does NOT apply the local
    // reliability gate (that is N-UNL specific, see below).
    ExportKeyMap exportKeys;
    auto const scoreTable = buildRawScoreTable(
        prevLedger,
        unlNodeIDs,
        validations,
        prevLedger->rules().enabled(featureExport) ? &exportKeys : nullptr);
    if (!scoreTable)
        return;

    auto const seq = prevLedger->info().seq + 1;

    // N-UNL voting: only vote to disable/re-enable others if we ourselves
    // have been reliable over the last flag ledger interval.
    if (localNodeReliableForNUNL(*scoreTable, seq))
    {
        // build next negUnl
        auto negUnlKeys = prevLedger->negativeUNL();
        auto negUnlToDisable = prevLedger->validatorToDisable();
        auto negUnlToReEnable = prevLedger->validatorToReEnable();
        if (negUnlToDisable)
            negUnlKeys.insert(*negUnlToDisable);
        if (negUnlToReEnable)
            negUnlKeys.erase(*negUnlToReEnable);

        hash_set<NodeID> negUnlNodeIDs;
        for (auto const& k : negUnlKeys)
        {
            auto nid = calcNodeID(k);
            negUnlNodeIDs.emplace(nid);
            if (!nidToKeyMap.count(nid))
            {
                nidToKeyMap.emplace(nid, k);
            }
        }

        purgeNewValidators(seq);

        // Process the table and find all candidates to disable or to re-enable
        auto const candidates =
            findAllCandidates(unlNodeIDs, negUnlNodeIDs, *scoreTable);

        // Pick one to disable and one to re-enable if any, add ttUNL_MODIFY Tx
        if (!candidates.toDisableCandidates.empty())
        {
            auto n =
                choose(prevLedger->info().hash, candidates.toDisableCandidates);
            XRPL_ASSERT(
                nidToKeyMap.contains(n),
                "ripple::NegativeUNLVote::doVoting : found node to disable");
            addTx(seq, nidToKeyMap.at(n), ToDisable, initialSet);
        }

        if (!candidates.toReEnableCandidates.empty())
        {
            auto n = choose(
                prevLedger->info().hash, candidates.toReEnableCandidates);
            XRPL_ASSERT(
                nidToKeyMap.contains(n),
                "ripple::NegativeUNLVote::doVoting : found node to enable");
            addTx(seq, nidToKeyMap.at(n), ToReEnable, initialSet);
        }
    }

    // UNLReport. Previously this sat behind the N-UNL local reliability gate
    // (>= 90% of our own validations on-chain in the last 256 ledgers). Every
    // ttUNL_REPORT is its own deterministic txn and is voted on individually
    // in consensus, so one proposer's skewed view can't change the outcome;
    // but gating the whole batch per-proposer made the reports all-or-nothing:
    // whenever fewer than ~half the UNL cleared the 90% bar the entire report
    // lost the dispute and the flag ledger carried no UNLReport at all.
    // Use the same bar the report itself uses for "active".
    if (prevLedger->rules().enabled(featureXahauGenesis) &&
        !scoreTable->empty())
    {
        auto const it = scoreTable->find(myId_);
        auto const myScore = it == scoreTable->end() ? 0u : it->second;
        if (myScore > (FLAG_LEDGER_INTERVAL >> 1))
        {
            addReportingTx(seq, *scoreTable, nidToKeyMap, initialSet);
            // featureExport: each key is voted for the network it governs
            addImportVLTx(
                seq, initialSet, prevLedger->rules().enabled(featureExport));
            if (!exportKeys.empty())
                addExportKeyTx(
                    seq, *scoreTable, nidToKeyMap, exportKeys, initialSet);
        }
        else
        {
            JLOG(j_.debug())
                << "R-UNL: ledger " << seq << ". Local node only issued "
                << myScore << " validations in last " << FLAG_LEDGER_INTERVAL
                << " ledgers, not proposing UNLReport.";
        }
    }
}

void
NegativeUNLVote::addReportingTx(
    LedgerIndex seq,
    hash_map<NodeID, std::uint32_t> const& scoreTable,
    hash_map<NodeID, PublicKey> const& nidToKeyMap,
    std::shared_ptr<SHAMap> const& initalSet)
{
    // RH NOTE: now that we use one key per txn with lots of txns
    // this ordering step is probably not needed
    std::set<PublicKey> ordered;
    for (auto const& [n, score] : scoreTable)
    {
        if (score > (FLAG_LEDGER_INTERVAL >> 1))
            ordered.emplace(nidToKeyMap.at(n));
    }

    for (auto const& pk : ordered)
    {
        STTx repUnlTx(ttUNL_REPORT, [&](auto& obj) {
            obj.set(([&]() {
                auto inner = std::make_unique<STObject>(sfActiveValidator);
                inner->setFieldVL(sfPublicKey, pk);
                return inner;
            })());
            obj.setFieldU32(sfLedgerSequence, seq);
        });

        uint256 txID = repUnlTx.getTransactionID();
        Serializer s;
        repUnlTx.add(s);
        if (!initalSet->addGiveItem(
                SHAMapNodeType::tnTRANSACTION_NM,
                make_shamapitem(txID, s.slice())))
        {
            JLOG(j_.warn()) << "R-UNL: ledger seq=" << seq
                            << ", add ttUNL_REPORT tx failed";
        }
        else
        {
            JLOG(j_.debug())
                << "R-UNL: ledger seq=" << seq
                << ", add a ttUNL_REPORT (active_val) Tx with txID: " << txID
                << ", size=" << s.size() << ", "
                << repUnlTx.getJson(JsonOptions::none);
        }
    }
}

void
NegativeUNLVote::addExportKeyTx(
    LedgerIndex seq,
    hash_map<NodeID, std::uint32_t> const& scoreTable,
    hash_map<NodeID, PublicKey> const& nidToKeyMap,
    ExportKeyMap const& exportKeys,
    std::shared_ptr<SHAMap> const& initalSet)
{
    // One report per active validator, kept apart from its ActiveValidator
    // report so that disagreement over its export key (some proposers missing
    // its validation) can never cost it that entry.
    for (auto const& [nid, score] : scoreTable)
    {
        auto const ek = exportKeys.find(nid);
        if (score <= (FLAG_LEDGER_INTERVAL >> 1) || ek == exportKeys.end())
            continue;

        STObject report(sfExportKeyReport);
        report.setFieldVL(sfPublicKey, nidToKeyMap.at(nid));
        report.setFieldVL(sfExportKey, ek->second.first);
        report.setFieldVL(sfExportKeyProof, ek->second.second);
        STTx const tx(ttUNL_REPORT, [&](auto& obj) {
            obj.peekFieldObject(sfExportKeyReport) = std::move(report);
            obj.setFieldU32(sfLedgerSequence, seq);
        });

        Serializer s;
        tx.add(s);
        bool const added = initalSet->addGiveItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(tx.getTransactionID(), s.slice()));
        JLOG((added ? j_.debug() : j_.warn()))
            << "R-UNL: ledger seq=" << seq << ", add ttUNL_REPORT (export_key) "
            << (added ? "tx " : "tx failed ") << tx.getTransactionID();
    }
}

std::vector<STTx>
NegativeUNLVote::generateImportVLVoteTx(
    std::map<std::string, PublicKey> const& importVLKeys,
    LedgerIndex seq,
    std::map<std::string, std::uint32_t> const* networks)
{
    std::vector<STTx> out;
    for (auto const& [hex, pk] : importVLKeys)
    {
        // featureExport: the network whose lists the key signs, as
        // [import_vl_keys] gives it. The XRPL (0) is left out, so votes for
        // XRPL keys are the transactions they always were.
        std::uint32_t nid = 0;
        if (networks)
            if (auto const n = networks->find(hex); n != networks->end())
                nid = n->second;
        STTx repUnlTx(ttUNL_REPORT, [pk = pk, seq, nid](auto& obj) {
            obj.set(([&]() {
                auto inner = std::make_unique<STObject>(sfImportVLKey);
                inner->setFieldVL(sfPublicKey, pk);
                if (nid != 0)
                    inner->setFieldU32(sfRemoteNetworkID, nid);
                return inner;
            })());
            obj.setFieldU32(sfLedgerSequence, seq);
        });

        out.push_back(std::move(repUnlTx));
    }

    return out;
}

void
NegativeUNLVote::addImportVLTx(
    LedgerIndex seq,
    std::shared_ptr<SHAMap> const& initalSet,
    bool withNetworks)
{
    // do import VL key voting
    auto keys = app_.config().IMPORT_VL_KEYS;
    // without networks a vote is for an XRPL key: not one the config gives
    // another network
    if (!withNetworks)
        std::erase_if(keys, [&](auto const& kv) {
            return app_.config().importVLNetwork(kv.first) != 0;
        });
    std::vector<STTx> toInject = generateImportVLVoteTx(
        keys, seq, withNetworks ? &app_.config().IMPORT_VL_NETWORKS : nullptr);

    for (auto const& repUnlTx : toInject)
    {
        uint256 txID = repUnlTx.getTransactionID();
        Serializer s;
        repUnlTx.add(s);
        if (!initalSet->addGiveItem(
                SHAMapNodeType::tnTRANSACTION_NM,
                make_shamapitem(txID, s.slice())))
        {
            JLOG(j_.warn()) << "R-UNL: ledger seq=" << seq
                            << ", add ttUNL_REPORT tx failed (import_vl_key)";
        }
        else
        {
            JLOG(j_.debug())
                << "R-UNL: ledger seq=" << seq
                << ", add a ttUNL_REPORT (import_vl) Tx with txID: " << txID
                << ", size=" << s.size() << ", "
                << repUnlTx.getJson(JsonOptions::none);
        }
    }
}

void
NegativeUNLVote::addTx(
    LedgerIndex seq,
    PublicKey const& vp,
    NegativeUNLModify modify,
    std::shared_ptr<SHAMap> const& initialSet)
{
    STTx negUnlTx(ttUNL_MODIFY, [&](auto& obj) {
        obj.setFieldU8(sfUNLModifyDisabling, modify == ToDisable ? 1 : 0);
        obj.setFieldU32(sfLedgerSequence, seq);
        obj.setFieldVL(sfUNLModifyValidator, vp.slice());
    });

    Serializer s;
    negUnlTx.add(s);
    if (!initialSet->addGiveItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(negUnlTx.getTransactionID(), s.slice())))
    {
        JLOG(j_.warn()) << "N-UNL: ledger seq=" << seq
                        << ", add ttUNL_MODIFY tx failed";
    }
    else
    {
        JLOG(j_.debug()) << "N-UNL: ledger seq=" << seq
                         << ", add a ttUNL_MODIFY Tx with txID: "
                         << negUnlTx.getTransactionID() << ", the validator to "
                         << (modify == ToDisable ? "disable: " : "re-enable: ")
                         << vp;
    }
}

NodeID
NegativeUNLVote::choose(
    uint256 const& randomPadData,
    std::vector<NodeID> const& candidates)
{
    XRPL_ASSERT(
        !candidates.empty(),
        "ripple::NegativeUNLVote::choose : non-empty input");
    static_assert(NodeID::bytes <= uint256::bytes);
    NodeID randomPad = NodeID::fromVoid(randomPadData.data());
    NodeID txNodeID = candidates[0];
    for (int j = 1; j < candidates.size(); ++j)
    {
        if ((candidates[j] ^ randomPad) < (txNodeID ^ randomPad))
        {
            txNodeID = candidates[j];
        }
    }
    return txNodeID;
}

std::optional<hash_map<NodeID, std::uint32_t>>
NegativeUNLVote::buildRawScoreTable(
    std::shared_ptr<Ledger const> const& prevLedger,
    hash_set<NodeID> const& unl,
    RCLValidations& validations,
    ExportKeyMap* exportKeys)
{
    // Find agreed validation messages received for
    // the last FLAG_LEDGER_INTERVAL (i.e. 256) ledgers,
    // for every validator, and fill the score table.

    // Ask the validation container to keep enough validation message history
    // for next time.
    auto const seq = prevLedger->info().seq + 1;
    validations.setSeqToKeep(seq - 1, seq + FLAG_LEDGER_INTERVAL);

    // Find FLAG_LEDGER_INTERVAL (i.e. 256) previous ledger hashes
    auto const hashIndex = prevLedger->read(keylet::skip());
    if (!hashIndex || !hashIndex->isFieldPresent(sfHashes))
    {
        JLOG(j_.debug()) << "N-UNL: ledger " << seq << " no history.";
        return {};
    }
    auto const ledgerAncestors = hashIndex->getFieldV256(sfHashes).value();
    auto const numAncestors = ledgerAncestors.size();
    if (numAncestors < FLAG_LEDGER_INTERVAL)
    {
        JLOG(j_.debug()) << "N-UNL: ledger " << seq
                         << " not enough history. Can trace back only "
                         << numAncestors << " ledgers.";
        return {};
    }

    // have enough ledger ancestors, build the score table
    hash_map<NodeID, std::uint32_t> scoreTable;
    for (auto const& k : unl)
    {
        scoreTable[k] = 0;
    }

    // Query the validation container for every ledger hash and fill
    // the score table.
    for (int i = 0; i < FLAG_LEDGER_INTERVAL; ++i)
    {
        for (auto const& v : validations.getTrustedForLedger(
                 ledgerAncestors[numAncestors - 1 - i], seq - 2 - i))
        {
            if (scoreTable.count(v->getNodeID()))
            {
                ++scoreTable[v->getNodeID()];

                // newest first, so the first nomination seen is the latest
                if (exportKeys && v->isFieldPresent(sfExportKey) &&
                    v->isFieldPresent(sfExportKeyProof))
                    exportKeys->try_emplace(
                        v->getNodeID(),
                        v->getFieldVL(sfExportKey),
                        v->getFieldVL(sfExportKeyProof));
            }
        }
    }

    return scoreTable;
}

bool
NegativeUNLVote::localNodeReliableForNUNL(
    hash_map<NodeID, std::uint32_t> const& scoreTable,
    LedgerIndex seq) const
{
    // Return false if the validation message history or local node's
    // participation in the history is not good.
    auto const myValidationCount = [&]() -> std::uint32_t {
        if (auto const it = scoreTable.find(myId_); it != scoreTable.end())
            return it->second;
        return 0;
    }();
    if (myValidationCount < negativeUNLMinLocalValsToVote)
    {
        JLOG(j_.debug()) << "N-UNL: ledger " << seq
                         << ". Local node only issued " << myValidationCount
                         << " validations in last " << FLAG_LEDGER_INTERVAL
                         << " ledgers."
                         << " The reliability measurement could be wrong.";
        return false;
    }
    if (myValidationCount > FLAG_LEDGER_INTERVAL)
    {
        // cannot happen because validations.getTrustedForLedger does not
        // return multiple validations of the same ledger from a validator.
        JLOG(j_.error()) << "N-UNL: ledger " << seq << ". Local node issued "
                         << myValidationCount << " validations in last "
                         << FLAG_LEDGER_INTERVAL << " ledgers. Too many!";
        return false;
    }
    // NB: the old code used `>` here, so exactly 230 fell through to the
    // "Too many!" branch.
    return true;
}

std::optional<hash_map<NodeID, std::uint32_t>>
NegativeUNLVote::buildScoreTable(
    std::shared_ptr<Ledger const> const& prevLedger,
    hash_set<NodeID> const& unl,
    RCLValidations& validations)
{
    auto scoreTable = buildRawScoreTable(prevLedger, unl, validations);
    if (scoreTable &&
        !localNodeReliableForNUNL(*scoreTable, prevLedger->info().seq + 1))
        return {};
    return scoreTable;
}

NegativeUNLVote::Candidates const
NegativeUNLVote::findAllCandidates(
    hash_set<NodeID> const& unl,
    hash_set<NodeID> const& negUnl,
    hash_map<NodeID, std::uint32_t> const& scoreTable)
{
    // Compute if need to find more validators to disable
    auto const canAdd = [&]() -> bool {
        auto const maxNegativeListed = static_cast<std::size_t>(
            std::ceil(unl.size() * negativeUNLMaxListed));
        std::size_t negativeListed = 0;
        for (auto const& n : unl)
        {
            if (negUnl.count(n))
                ++negativeListed;
        }
        bool const result = negativeListed < maxNegativeListed;
        JLOG(j_.trace()) << "N-UNL: nodeId " << myId_ << " lowWaterMark "
                         << negativeUNLLowWaterMark << " highWaterMark "
                         << negativeUNLHighWaterMark << " canAdd " << result
                         << " negativeListed " << negativeListed
                         << " maxNegativeListed " << maxNegativeListed;
        return result;
    }();

    Candidates candidates;
    for (auto const& [nodeId, score] : scoreTable)
    {
        JLOG(j_.trace()) << "N-UNL: node " << nodeId << " score " << score;

        // Find toDisable Candidates: check if
        //  (1) canAdd,
        //  (2) has less than negativeUNLLowWaterMark validations,
        //  (3) is not in negUnl, and
        //  (4) is not a new validator.
        if (canAdd && score < negativeUNLLowWaterMark &&
            !negUnl.count(nodeId) && !newValidators_.count(nodeId))
        {
            JLOG(j_.trace()) << "N-UNL: toDisable candidate " << nodeId;
            candidates.toDisableCandidates.push_back(nodeId);
        }

        // Find toReEnable Candidates: check if
        //  (1) has more than negativeUNLHighWaterMark validations,
        //  (2) is in negUnl
        if (score > negativeUNLHighWaterMark && negUnl.count(nodeId))
        {
            JLOG(j_.trace()) << "N-UNL: toReEnable candidate " << nodeId;
            candidates.toReEnableCandidates.push_back(nodeId);
        }
    }

    // If a negative UNL validator is removed from nodes' UNLs, it is no longer
    // a validator. It should be removed from the negative UNL too.
    // Note that even if it is still offline and in minority nodes' UNLs, it
    // will not be re-added to the negative UNL. Because the UNLModify Tx will
    // not be included in the agreed TxSet of a ledger.
    //
    // Find this kind of toReEnable Candidate if did not find any toReEnable
    // candidate yet: check if
    //  (1) is in negUnl
    //  (2) is not in unl.
    if (candidates.toReEnableCandidates.empty())
    {
        for (auto const& n : negUnl)
        {
            if (!unl.count(n))
            {
                candidates.toReEnableCandidates.push_back(n);
            }
        }
    }
    return candidates;
}

void
NegativeUNLVote::newValidators(
    LedgerIndex seq,
    hash_set<NodeID> const& nowTrusted)
{
    std::lock_guard lock(mutex_);
    for (auto const& n : nowTrusted)
    {
        if (newValidators_.find(n) == newValidators_.end())
        {
            JLOG(j_.trace()) << "N-UNL: add a new validator " << n
                             << " at ledger seq=" << seq;
            newValidators_[n] = seq;
        }
    }
}

void
NegativeUNLVote::purgeNewValidators(LedgerIndex seq)
{
    std::lock_guard lock(mutex_);
    auto i = newValidators_.begin();
    while (i != newValidators_.end())
    {
        if (seq - i->second > newValidatorDisableSkip)
        {
            i = newValidators_.erase(i);
        }
        else
        {
            ++i;
        }
    }
}

}  // namespace ripple
