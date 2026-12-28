//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012-2017 Ripple Labs Inc.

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
#include <xrpld/app/ledger/InboundLedger.h>
#include <xrpld/app/ledger/InboundLedgers.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/Manifest.h>
#include <xrpld/app/misc/NetworkOPs.h>
#include <xrpld/app/misc/ValidatorList.h>
#include <xrpld/app/rdb/Wallet.h>
#include <xrpld/consensus/LedgerTiming.h>
#include <xrpld/core/Config.h>
#include <xrpld/core/JobQueue.h>
#include <xrpld/core/TimeKeeper.h>
#include <xrpld/overlay/Overlay.h>
#include <xrpld/overlay/predicates.h>
#include <xrpld/perflog/PerfLog.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/messages.h>
#include <memory>
#include <mutex>
#include <thread>

namespace ripple {

RCLValidatedLedger::RCLValidatedLedger(MakeGenesis)
    : ledgerID_{0}, ledgerSeq_{0}, j_{beast::Journal::getNullSink()}
{
}

RCLValidatedLedger::RCLValidatedLedger(
    std::shared_ptr<Ledger const> const& ledger,
    beast::Journal j)
    : ledgerID_{ledger->info().hash}, ledgerSeq_{ledger->seq()}, j_{j}
{
    auto const hashIndex = ledger->read(keylet::skip());
    if (hashIndex)
    {
        XRPL_ASSERT(
            hashIndex->getFieldU32(sfLastLedgerSequence) == (seq() - 1),
            "ripple::RCLValidatedLedger::RCLValidatedLedger(Ledger) : valid "
            "last ledger sequence");
        ancestors_ = hashIndex->getFieldV256(sfHashes).value();
    }
    else
        JLOG(j_.warn()) << "Ledger " << ledgerSeq_ << ":" << ledgerID_
                        << " missing recent ancestor hashes";
}

auto
RCLValidatedLedger::minSeq() const -> Seq
{
    return seq() - std::min(seq(), static_cast<Seq>(ancestors_.size()));
}

auto
RCLValidatedLedger::seq() const -> Seq
{
    return ledgerSeq_;
}
auto
RCLValidatedLedger::id() const -> ID
{
    return ledgerID_;
}

auto
RCLValidatedLedger::operator[](Seq const& s) const -> ID
{
    if (s >= minSeq() && s <= seq())
    {
        if (s == seq())
            return ledgerID_;
        Seq const diff = seq() - s;
        return ancestors_[ancestors_.size() - diff];
    }

    JLOG(j_.warn()) << "Unable to determine hash of ancestor seq=" << s
                    << " from ledger hash=" << ledgerID_
                    << " seq=" << ledgerSeq_ << " (available: " << minSeq()
                    << "-" << seq() << ")";
    // Default ID that is less than all others
    return ID{0};
}

// Return the sequence number of the earliest possible mismatching ancestor
RCLValidatedLedger::Seq
mismatch(RCLValidatedLedger const& a, RCLValidatedLedger const& b)
{
    using Seq = RCLValidatedLedger::Seq;

    // Find overlapping interval for known sequence for the ledgers
    Seq const lower = std::max(a.minSeq(), b.minSeq());
    Seq const upper = std::min(a.seq(), b.seq());

    Seq curr = upper;
    while (curr != Seq{0} && a[curr] != b[curr] && curr >= lower)
        --curr;

    // If the searchable interval mismatches entirely, then we have to
    // assume the ledgers mismatch starting post genesis ledger
    return (curr < lower) ? Seq{1} : (curr + Seq{1});
}

RCLValidationsAdaptor::RCLValidationsAdaptor(Application& app, beast::Journal j)
    : app_(app), j_(j)
{
}

NetClock::time_point
RCLValidationsAdaptor::now() const
{
    return app_.timeKeeper().closeTime();
}

std::optional<RCLValidatedLedger>
RCLValidationsAdaptor::acquire(LedgerHash const& hash)
{
    using namespace std::chrono_literals;
    auto ledger = perf::measureDurationAndLog(
        [&]() { return app_.getLedgerMaster().getLedgerByHash(hash); },
        "getLedgerByHash",
        10ms,
        j_);

    if (!ledger)
    {
        JLOG(j_.debug())
            << "Need validated ledger for preferred ledger analysis " << hash;

        Application* pApp = &app_;

        app_.getJobQueue().addJob(
            jtADVANCE, "getConsensusLedger2", [pApp, hash, this]() {
                JLOG(j_.debug())
                    << "JOB advanceLedger getConsensusLedger2 started";
                pApp->getInboundLedgers().acquireAsync(
                    hash, 0, InboundLedger::Reason::CONSENSUS);
            });
        return std::nullopt;
    }

    XRPL_ASSERT(
        !ledger->open() && ledger->isImmutable(),
        "ripple::RCLValidationsAdaptor::acquire : valid ledger state");
    XRPL_ASSERT(
        ledger->info().hash == hash,
        "ripple::RCLValidationsAdaptor::acquire : ledger hash match");

    return RCLValidatedLedger(std::move(ledger), j_);
}

namespace {

/** Announce a manifest the cache accepted other than from peer gossip.

    Not to the peers it was held back from: OverlayImpl::onManifests records
    each of them against the manifest's hash.
*/
void
relayManifest(Application& app, Manifest const& manifest)
{
    app.getOPs().pubManifest(manifest);

    // As OverlayImpl::onManifests does for gossip it accepts directly.
    if (app.validators().listed(manifest.masterKey))
    {
        auto db = app.getWalletDB().checkoutDb();
        addValidatorManifest(*db, manifest.serialized);
    }

    auto const toSkip = app.getHashRouter().shouldRelay(manifest.hash());
    if (!toSkip)
        return;

    protocol::TMManifests tm;
    tm.add_list()->set_stobject(
        manifest.serialized.data(), manifest.serialized.size());

    app.overlay().foreach(send_if_not(
        std::make_shared<Message>(tm, protocol::mtMANIFESTS),
        peer_in_set(*toSkip)));
}

}  // namespace

std::optional<ValStatus>
handleNewValidation(
    Application& app,
    std::shared_ptr<STValidation> const& val,
    std::string const& source,
    BypassAccept const bypassAccept,
    beast::Journal journal)
{
    auto const& signingKey = val->getSignerPublic();
    auto const& hash = val->getLedgerHash();
    auto const seq = val->getFieldU32(sfLedgerSequence);

    // A validator that rotated its ephemeral key while this node was not
    // listening signs with a key no held manifest mentions, which is
    // indistinguishable from a validator this node has never heard of. Every
    // manifest published on-chain is written at its ephemeral keylet as well
    // as its master one, so that binding is recoverable in a single read.
    //
    // Done here rather than left to the next consensus round, because
    // ManifestCache::applyLedger() runs there against the master keys already
    // trusted and so cannot resolve a key whose master is what is missing.
    // Resolving now also means this validation is classified in the round it
    // arrived in rather than written off along with every other one until the
    // trusted set is next recomputed.
    //
    // Not on a [lite_mode] node: it does not hold the paths to the manifests,
    // and the read would throw and cost it the validation.
    auto& manifests = app.validatorManifests();

    std::shared_ptr<ReadView const> view;
    if (!app.config().liteMode() &&
        manifests.getMasterKey(signingKey) == signingKey)
    {
        view = app.openLedger().current();
        if (view && !view->rules().enabled(featureOnChainManifests))
            view.reset();
    }

    // Every caller has verified this validation's signature and found it
    // current, so its ephemeral key is live. That is what admits a manifest
    // gossiped for the key, and what keeps the manifest it belongs to from
    // being evicted. A manifest that arrived before the key was ever seen is
    // released here, and relayed: the peers that held it back are waiting on
    // the same validation.
    if (auto const released = manifests.noteValidation(signingKey, view.get()))
        relayManifest(app, *released);

    // The ledger tier's miss path.
    if (view && manifests.getMasterKey(signingKey) == signingKey)
        manifests.applyLedgerSigningKey(*view, signingKey);

    // Ensure validation is marked as trusted if signer currently trusted
    auto masterKey = app.validators().getTrustedKey(signingKey);

    if (!val->isTrusted() && masterKey)
        val->setTrusted();

    // If not currently trusted, see if signer is currently listed
    if (!masterKey)
        masterKey = app.validators().getListedKey(signingKey);

    // masterKey is set only if the validator is trusted or listed.
    if (!masterKey)
        return std::nullopt;

    auto& validations = app.getValidations();

    auto const outcome = validations.add(calcNodeID(*masterKey), val);

    if (outcome == ValStatus::current)
    {
        if (val->isTrusted())
        {
            // Was: app.getLedgerMaster().checkAccept(hash, seq);
            // https://github.com/XRPLF/rippled/commit/fbbea9e6e25795a8a6bd1bf64b780771933a9579
            if (bypassAccept == BypassAccept::yes)
            {
                JLOG(journal.trace()) << "Bypassing checkAccept for validation "
                                      << val->getLedgerHash();
            }
            else
            {
                app.getLedgerMaster().checkAccept(hash, seq);
            }
        }
        return outcome;
    }

    // Log conflicting and multiple validations, at error level when the
    // validator is trusted and at info level otherwise.
    //
    // NetworkOPsImp::recvValidation asks for them to be relayed, so that
    // peers observe them too and can alert the validators' operators: always
    // when the validator is trusted, and otherwise when [relay_validations]
    // is "all" and the signer is listed.
    if (auto const ls = val->isTrusted()
            ? validations.adaptor().journal().error()
            : validations.adaptor().journal().info();
        ls.active())
    {
        auto const id = [&masterKey, &signingKey]() {
            auto ret = toBase58(TokenType::NodePublic, signingKey);

            if (masterKey && masterKey != signingKey)
                ret += ":" + toBase58(TokenType::NodePublic, *masterKey);

            return ret;
        }();

        if (outcome == ValStatus::conflicting)
            ls << "Byzantine Behavior Detector: "
               << (val->isTrusted() ? "trusted " : "untrusted ") << id
               << ": Conflicting validation for " << seq << "!\n["
               << val->getSerializer().slice() << "]";

        if (outcome == ValStatus::multiple)
            ls << "Byzantine Behavior Detector: "
               << (val->isTrusted() ? "trusted " : "untrusted ") << id
               << ": Multiple validations for " << seq << "/" << hash << "!\n["
               << val->getSerializer().slice() << "]";
    }

    return outcome;
}

}  // namespace ripple
