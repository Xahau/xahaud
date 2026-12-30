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

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/main/Application.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/Manifest.h>
#include <xrpld/app/misc/NetworkOPs.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/applySteps.h>
#include <xrpld/app/tx/detail/PQKeyLedger.h>
#include <xrpld/app/tx/detail/SetManifest.h>
#include <xrpl/basics/Log.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/JSONTxSignatures.h>

namespace ripple {

// These are the same flags defined as SF_PRIVATE1-4 in HashRouter.h
#define SF_SIGBAD SF_PRIVATE1     // Signature is bad
#define SF_SIGGOOD SF_PRIVATE2    // Signature is good
#define SF_LOCALBAD SF_PRIVATE3   // Local checks failed
#define SF_LOCALGOOD SF_PRIVATE4  // Local checks passed

//------------------------------------------------------------------------------

std::pair<Validity, std::string>
checkValidity(
    HashRouter& router,
    STTx const& tx,
    Rules const& rules,
    Config const& config,
    ApplyFlags applyFlags,
    std::shared_ptr<ReadView const> const& pqKeyLedger)
{
    auto const id = tx.getTransactionID();
    auto const flags = router.getFlags(id);

    // featurePQSignatures: answered without touching the router, for the
    // reason given for a JsonTx below. Every cached flag must be a function
    // of the transaction alone. A transaction whose key or signature field
    // has the two-part form is a bad signature while the amendment is
    // disabled and may be a good one once it is enabled; were the first
    // answer cached as SIGBAD, a transaction relayed across the activation
    // boundary would be bad on the nodes that saw it early and good on the
    // rest. Such a transaction can never be valid without the amendment, so
    // refusing it here changes nothing else.
    //
    // One exception, so that nothing changes without the amendment. On the
    // wildcard network no signature is verified (STTx::checkSingleSign,
    // STTx::checkMultiSign), so there a signature field of any length was
    // acceptable before this amendment existed, the length of a classical
    // signature followed by a post-quantum one included, and still is.
    // Refusing it here would have this build refuse what a build without
    // this code applies. Its verdict does not change at activation either
    // (the free pass covers both halves), so it may be cached as before. A
    // key field of the two-part form is different: it is not a public key
    // until the amendment says so, wildcard or not, and stays refused.
    bool const usesPQ = tx.usesPQSignatures();
    if (usesPQ && !rules.enabled(featurePQSignatures))
    {
        bool const wildcardNetwork = tx.isFieldPresent(sfNetworkID) &&
            tx.getFieldU32(sfNetworkID) == 65535;
        if (!wildcardNetwork || !tx.inlinePQKeys().empty())
            return {Validity::Refused, "PQSignatures is not enabled."};
    }

    // A delta decides which signature check applies, so it is examined before
    // anything else - including the emitted and manifest branches below, which
    // would otherwise accept a delta as inert ballast and give anyone who
    // relays such a transaction a free way to mint new transaction ids for it.
    if (tx.isFieldPresent(sfJsonTxDelta))
    {
        // Answered without touching the router. Every cached flag must be a
        // function of the transaction alone, because nodes that disagree on
        // one disagree on whether a transaction in the agreed set applies.
        // Were this cached, a JsonTx relayed across the activation boundary -
        // PeerImp checks against the validated ledger's rules, consensus
        // against the open ledger's - would be SIGBAD on some nodes and
        // SIGGOOD on others.
        if (!rules.enabled(featureJsonTx))
            return {Validity::Refused, "JsonTx is not enabled."};

        // A JsonTx signs a plaintext preimage, so STTx::checkSign -- a
        // check against the binary signing hash -- can never succeed for it,
        // and STTx::checkSign refuses any transaction carrying a delta. The
        // delta cannot be stripped to downgrade to a binary check either:
        // that leaves a TxnSignature over text the binary hash does not match.
        //
        // This proves only that the key signed the preimage. Tying that key to
        // sfAccount is still Transactor::checkSingleSign's job, exactly as for
        // a binary-signed transaction.
        //
        // jsontx_verify canonicalizes twice and then verifies ed25519, and
        // checkValidity runs on every relay, so honour the cache. That is safe
        // only because nothing but this branch (and forceValidity, from
        // trusted sources) ever sets SIGGOOD or SIGBAD on an id carrying a
        // delta: the binary path below is unreachable for one.
        if (flags & SF_SIGBAD)
            return {Validity::SigBad, "Transaction has bad signature."};

        if (!(flags & SF_SIGGOOD))
        {
            try
            {
                (void)jsontx_verify(tx);
            }
            catch (std::exception const& e)
            {
                router.setFlags(id, SF_SIGBAD);
                return {Validity::SigBad, e.what()};
            }

            router.setFlags(id, SF_SIGGOOD);
        }

        // The same local-check cache as the binary path below, so a
        // forceValidity(Valid) from a trusted source is honoured here too and
        // passesLocalChecks does not run again on every relay of a
        // known-good transaction. Like the signature flags, these are a
        // function of the transaction alone.
        if (flags & SF_LOCALBAD)
            return {Validity::SigGoodOnly, "Local checks failed."};

        if (flags & SF_LOCALGOOD)
            return {Validity::Valid, ""};

        std::string reason;
        if (!passesLocalChecks(tx, reason))
        {
            router.setFlags(id, SF_LOCALBAD);
            return {Validity::SigGoodOnly, reason};
        }
        router.setFlags(id, SF_LOCALGOOD);
        return {Validity::Valid, ""};
    }

    if (rules.enabled(featureHooks) && tx.isFieldPresent(sfEmitDetails))
    {
        // emitted transactions do not contain signatures
        if (tx.isFieldPresent(sfTxnSignature))
            return {Validity::SigBad, "Emitted txn contains signature."};

        // and they must be either emitted here on this node
        // or in process of being preflighted during emission
        if (applyFlags & tapPREFLIGHT_EMIT)
        {
            // pass, this is a txn being preflighted emit api
        }
        else if (flags & SF_EMITTED)
        {
            // pass, this txn came out of the emission directory
        }
        else
            return {
                Validity::SigBad,
                "Emitted txn was not marked for preflight nor out of the "
                "emission directory"};

        std::string reason;
        if (!passesLocalChecks(tx, reason))
            return {Validity::SigGoodOnly, reason};

        return {Validity::Valid, ""};
    }

    if (rules.enabled(featureOnChainManifests) &&
        hasManifestAuthorityMarkers(tx) && tx.isFieldPresent(sfManifest))
    {
        // Structural nonsense must not buy manifest signature checks. The Fee
        // depends on ledger fee state, which this function does not have;
        // ingress callers pin it first with checkManifestIngressFee(), and the
        // transactor pins it against the applying view in checkFee().
        if (!hasCanonicalSetManifestShape(tx, config.NETWORK_ID))
            return {
                Validity::SigBad,
                "Manifest-authorized envelope is not canonical"};

        // perform alternative signature check over manifest
        STObject const& manObj = const_cast<ripple::STTx&>(tx)
                                     .getField(sfManifest)
                                     .downcast<STObject>();

        // A manifest that binds post-quantum keys (LR) is one only once
        // featurePQSignatures is enabled.
        auto man = deserializeManifest(manObj);
        if (!man.has_value() ||
            (man->isLR() && !rules.enabled(featurePQSignatures)) ||
            !man->verify())
            return {Validity::SigBad, "Manifest signature is bad"};

        std::string reason;
        if (!passesLocalChecks(tx, reason))
            return {Validity::SigGoodOnly, reason};

        return {Validity::Valid, ""};
    }

    if (flags & SF_SIGBAD)
        // Signature is known bad
        return {Validity::SigBad, "Transaction has bad signature."};

    // featurePQSignatures, at ingress: before paying for the classical
    // signature, ask the ledger what can be asked cheaply. The binding
    // record of each signing key says whether this transaction has the form
    // that key must sign in (a bound key signing alone, a post-quantum
    // signature with no key to check it against, a carried key that is not
    // the bound one: all refused here for the price of a small ledger
    // read). And where the bound key is already expanded in memory, its
    // signature is verified now, because that costs a fifth of what the
    // classical one does and a transaction needs both. Anything that would
    // need a key loaded is left for after the classical check, below.
    //
    // Like every answer that depends on a ledger, this one is not cached,
    // and it is reported as PQRefused, not SigBad: the same bytes may be
    // acceptable to the next ledger, so no caller may mark them bad.
    bool const pqAtIngress = pqKeyLedger && rules.enabled(featurePQSignatures);
    std::optional<STTx::PQKeySource> pqSource;
    if (pqAtIngress)
    {
        pqSource = pqkey::makeSource(*pqKeyLedger);
        auto const early =
            tx.checkPQSign(rules, &*pqSource, STTx::PQCheck::cheap);
        if (!early)
            return {Validity::PQRefused, early.error()};
    }

    if (!(flags & SF_SIGGOOD))
    {
        // Don't know signature state. Check it.
        auto const requireCanonicalSig =
            rules.enabled(featureRequireFullyCanonicalSig)
            ? STTx::RequireFullyCanonicalSig::yes
            : STTx::RequireFullyCanonicalSig::no;

        // This covers the classical signatures and everything the transaction
        // proves by itself about its post-quantum ones (a slot that carries
        // its key is verified against it). Both are functions of
        // the transaction alone, so the result is cached.
        auto const sigVerify = tx.checkSign(requireCanonicalSig, rules);
        if (!sigVerify)
        {
            router.setFlags(id, SF_SIGBAD);
            return {Validity::SigBad, sigVerify.error()};
        }
        router.setFlags(id, SF_SIGGOOD);
    }

    // featurePQSignatures: a post-quantum signature that does not carry its
    // key can only be verified against the key a ledger binds to the
    // classical signing key. With a ledger (ingress), finish that now so
    // that an unverifiable transaction is not relayed: whatever the cheap
    // check above settled is remembered and costs nothing here, and the
    // rest loads its key. The result is for this ledger only and is never
    // cached. Without a ledger, and in any case again, preclaim
    // (Transactor::checkSign) settles it against the view the transaction
    // is applied to.
    if (usesPQ && pqAtIngress)
    {
        auto const pqVerify = tx.checkPQSign(rules, &*pqSource);
        if (!pqVerify)
            return {Validity::PQRefused, pqVerify.error()};
    }

    // Signature is now known good
    if (flags & SF_LOCALBAD)
        // ...but the local checks
        // are known bad.
        return {Validity::SigGoodOnly, "Local checks failed."};

    if (flags & SF_LOCALGOOD)
        // ...and the local checks
        // are known good.
        return {Validity::Valid, ""};

    // Do the local checks
    std::string reason;
    if (!passesLocalChecks(tx, reason))
    {
        router.setFlags(id, SF_LOCALBAD);
        return {Validity::SigGoodOnly, reason};
    }
    router.setFlags(id, SF_LOCALGOOD);
    return {Validity::Valid, ""};
}

void
forceValidity(HashRouter& router, uint256 const& txid, Validity validity)
{
    int flags = 0;
    switch (validity)
    {
        case Validity::Valid:
            flags |= SF_LOCALGOOD;
            [[fallthrough]];
        case Validity::SigGoodOnly:
            flags |= SF_SIGGOOD;
            [[fallthrough]];
        case Validity::SigBad:
        case Validity::Refused:
        case Validity::PQRefused:
            // would be silly to call directly
            break;
    }
    if (flags)
        router.setFlags(txid, flags);
}

ApplyResult
apply(
    Application& app,
    OpenView& view,
    STTx const& tx,
    ApplyFlags flags,
    beast::Journal j)
{
    STAmountSO stAmountSO{view.rules().enabled(fixSTAmountCanonicalize)};
    NumberSO stNumberSO{view.rules().enabled(fixUniversalNumber)};

    auto pfresult = preflight(app, view.rules(), tx, flags, j);
    auto pcresult = preclaim(pfresult, app, view);
    return doApply(pcresult, app, view);
}

ApplyTransactionResult
applyTransaction(
    Application& app,
    OpenView& view,
    STTx const& txn,
    bool retryAssured,
    ApplyFlags flags,
    beast::Journal j)
{
    // Returns false if the transaction has need not be retried.
    if (retryAssured)
        flags = flags | tapRETRY;

    JLOG(j.debug()) << "TXN " << txn.getTransactionID()
                    << (retryAssured ? "/retry" : "/final");

    try
    {
        auto const result = apply(app, view, txn, flags, j);
        if (result.applied)
        {
            JLOG(j.debug())
                << "Transaction applied: " << transHuman(result.ter);
            return ApplyTransactionResult::Success;
        }

        if (isTefFailure(result.ter) || isTemMalformed(result.ter) ||
            isTelLocal(result.ter))
        {
            // failure
            JLOG(j.debug())
                << "Transaction failure: " << transHuman(result.ter);
            return ApplyTransactionResult::Fail;
        }

        JLOG(j.debug()) << "Transaction retry: " << transHuman(result.ter);
        return ApplyTransactionResult::Retry;
    }
    catch (std::exception const& ex)
    {
        JLOG(j.warn()) << "Throws: " << ex.what();
        return ApplyTransactionResult::Fail;
    }
}

std::pair<ManifestIngressFee, std::string>
checkManifestIngressFee(Application& app, STTx const& tx)
{
    auto const open = app.openLedger().current();
    if (!open->rules().enabled(featureOnChainManifests) ||
        !hasManifestAuthorityMarkers(tx))
        return {ManifestIngressFee::NotApplicable, {}};

    // A non-canonical shape can never become valid, so it is not a fee miss:
    // leave it to checkValidity(), which rejects it as a bad envelope.
    if (!hasCanonicalSetManifestShape(tx, app.config().NETWORK_ID))
        return {ManifestIngressFee::NotApplicable, {}};

    // An amendment-blocked node's open ledger may sit on history the network
    // is not validating, and with no validated ledger there is no agreed base
    // at all. Neither is a reason to spend manifest crypto finding out.
    if (app.getOPs().isAmendmentBlocked())
        return {ManifestIngressFee::Refused, "server is amendment blocked"};
    auto const validated = app.getLedgerMaster().getValidatedLedger();
    if (!validated)
        return {ManifestIngressFee::Refused, "no validated ledger"};

    try
    {
        auto const fee = tx[sfFee].xrp();
        auto const& manifest =
            const_cast<STTx&>(tx).getField(sfManifest).downcast<STObject>();

        // A transaction is priced from the parent of the ledger it is applied
        // to. Here that is the open ledger, whose fees() are its parent's:
        // exactly what preclaim enforces. A wrapper priced for any other fee
        // setting cannot apply on this server, so it is not worth verifying,
        // and no remembered setting widens the set of txids that reach
        // manifest signature checks.
        if (auto const canonical =
                canonicalSetManifestFee(open->fees().base, manifest);
            canonical && *canonical == fee)
            return {ManifestIngressFee::Canonical, {}};
    }
    catch (std::exception const&)
    {
        // Malformed Fee or manifest: leave it to checkValidity()'s shape
        // check, which rejects it as a bad envelope.
        return {ManifestIngressFee::NotApplicable, {}};
    }

    return {
        ManifestIngressFee::Refused,
        "Fee is not the canonical SetManifest fee for this server's open "
        "ledger"};
}

}  // namespace ripple
