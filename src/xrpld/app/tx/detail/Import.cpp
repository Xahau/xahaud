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

#include <xrpld/app/misc/ImportHelpers.h>
#include <xrpld/app/misc/Manifest.h>
#include <xrpld/app/tx/detail/Export.h>
#include <xrpld/app/tx/detail/Import.h>
#include <xrpld/app/tx/detail/SetSignerList.h>
#include <xrpld/ledger/View.h>
#include <xrpl/basics/Log.h>
#include <xrpl/basics/base64.h>
#include <xrpl/json/json_reader.h>
#include <xrpl/json/json_value.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/STValidation.h>
#include <xrpl/protocol/st.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

namespace ripple {

// featureExport: `account`'s AccountRoot on the other network after the
// transaction `meta` describes. Every transaction's metadata carries it (the
// fee is paid from it) with every field, changed or not. Null if it does not.
static STObject const*
accountThere(STObject const& meta, AccountID const& account)
{
    if (!meta.isFieldPresent(sfAffectedNodes))
        return nullptr;
    for (auto const& n : meta.getFieldArray(sfAffectedNodes))
    {
        auto const& f =
            n.getFName() == sfCreatedNode ? sfNewFields : sfFinalFields;
        if (n[~sfLedgerEntryType] !=
                static_cast<std::uint16_t>(ltACCOUNT_ROOT) ||
            !n.isFieldPresent(f))
            continue;
        auto const& fields = n.peekAtField(f).downcast<STObject>();
        if (fields[~sfAccount] == account)
            return &fields;
    }
    return nullptr;
}

// its Sequence there (0 if unknown)
static std::uint32_t
sequenceThere(STObject const& meta, AccountID const& account)
{
    auto const root = accountThere(meta, account);
    return root ? (*root)[~sfSequence].value_or(0) : 0;
}

// Where on the other network the transaction of `xpop` is: its ledger, then
// its index in it. What orders two proofs about one account.
static std::pair<std::uint32_t, std::uint32_t>
positionThere(Json::Value const& xpop, STObject const& meta)
{
    return {
        xpop[jss::ledger][jss::index].asUInt(),
        meta[~sfTransactionIndex].value_or(0)};
}

// featureExport: what an Import is, told once from who sent it and what it
// proves, for preclaim and doApply alike.
enum class ImportKind {
    // Signed by the account and proven by a list of the XRPL's (a first
    // Import, which creates the account, included): what an Import always
    // was. The only kind that mints, installs keys or moves the account's
    // sfImportSequence.
    SignedXrplTx,
    // The one Import an account signs from another network than the XRPL
    // that sets it up: that of its SignerListSet there, which is how it
    // becomes an exporter on that network (export_setup). It records the
    // list and nothing else. The list's position there is what keeps an
    // older one from being imported again.
    SignedSignerSetup,
    // Any other transaction of its own there that an account signs the
    // Import of is a proof and nothing more (an Issuer's hook reads it with
    // xpop_slot()). What keeps it from being imported twice is its Sequence
    // there, kept per network in the account's ltEXPORTER
    // (sfImportSequence), which only an Import the account signs moves:
    // sfExportSequence also moves with every sync import a relay brings, and
    // would shut out the account's own earlier transactions.
    SignedTxProof,
    // An exporter update (isExporterUpdate: anyone may relay it) whose
    // transaction was ticketed there: an export coming back, or a pooled
    // ticket spent by something else.
    RelayedTicket,
    // An exporter update that was not ticketed: a sync import of a
    // transaction of an exporter there that used its Sequence (its
    // TicketCreate or SignerListSet, or anything else that moved it on).
    RelayedSync,
};

// Nullopt where the list is another network's and the Import is none of the
// kinds that network may bring (telIMPORT_VL_KEY_NOT_RECOGNISED in preclaim).
// An exporter update says it is one (tfExporterUpdate); whether its account
// exists is for preclaim to refuse, like anything else its kind requires.
static std::optional<ImportKind>
kindOf(
    Rules const& rules,
    STTx const& tx,
    STTx const& inner,
    bool exists,
    std::uint32_t net)
{
    bool const ticketed = inner.isFieldPresent(sfTicketSequence);
    if (isExporterUpdate(rules, tx))
        return ticketed ? ImportKind::RelayedTicket : ImportKind::RelayedSync;
    // (preflight refused a ticketed one that is not an exporter update)
    if (ticketed)
        return std::nullopt;
    if (net == 0)
        return ImportKind::SignedXrplTx;
    if (!exists || !rules.enabled(featureExport))
        return std::nullopt;
    return inner.getTxnType() == ttSIGNER_LIST_SET
        ? ImportKind::SignedSignerSetup
        : ImportKind::SignedTxProof;
}

TxConsequences
Import::makeTxConsequences(PreflightContext const& ctx)
{
    auto calculate = [](PreflightContext const& ctx) -> XRPAmount {
        auto const [inner, meta] = getInnerTxn(ctx.tx, ctx.j);
        if (!inner || !inner->isFieldPresent(sfFee))
            return beast::zero;

        if (!meta || !meta->isFieldPresent(sfTransactionResult))
            return beast::zero;

        auto const result = meta->getFieldU8(sfTransactionResult);
        if (!isTesSuccess(result) &&
            !(result >= tecCLAIM && result <= tecLAST_POSSIBLE_ENTRY))
            return beast::zero;

        STAmount const innerFee = inner->getFieldAmount(sfFee);
        if (!isXRP(innerFee))
            return beast::zero;

        return innerFee.xrp();
    };

    return TxConsequences{ctx.tx, calculate(ctx)};
}

std::shared_ptr<Json::Value const>
Import::getXPOP(STTx const& tx, beast::Journal const& j)
{
    if (!tx.isFieldPresent(sfBlob))
        return {};

    // One apply reads the xpop in preflight, makeTxConsequences, preclaim,
    // doApply and the invariant check, and only the transaction is handed
    // from one to the next. The last few documents are kept here so that
    // they share one parse. The transaction id covers sfBlob, so an entry is
    // what parsing the blob again would give. Blobs that fail the check are
    // not kept.
    static std::mutex mutex;
    static std::array<std::pair<uint256, std::shared_ptr<Json::Value const>>, 8>
        recent;
    static std::size_t next = 0;

    auto const id = tx.getTransactionID();
    {
        std::lock_guard lock(mutex);
        for (auto const& [key, xpop] : recent)
            if (xpop && key == id)
                return xpop;
    }

    auto parsed = syntaxCheckXPOP(tx.getFieldVL(sfBlob), j);
    if (!parsed)
        return {};

    auto xpop = std::make_shared<Json::Value const>(std::move(*parsed));

    // The entry this one replaces is released after the lock: destroying a
    // large document takes long.
    std::pair displaced{id, xpop};
    {
        std::lock_guard lock(mutex);
        std::swap(recent[next], displaced);
        next = (next + 1) % recent.size();
    }
    return xpop;
}

std::pair<
    std::unique_ptr<STTx const>,      // txn
    std::unique_ptr<STObject const>>  // meta
Import::getInnerTxn(
    STTx const& outer,
    beast::Journal const& j,
    Json::Value const* xpop)
{
    // parse blob as json

    std::shared_ptr<Json::Value const> xpop_storage;

    if (!xpop)
    {
        xpop_storage = getXPOP(outer, j);
        xpop = xpop_storage.get();
    }

    if (!xpop)
        return {};

    // extract the transaction for which this xpop is a proof
    auto rawTx = strUnHex((*xpop)[jss::transaction][jss::blob].asString());
    auto meta = strUnHex((*xpop)[jss::transaction][jss::meta].asString());

    if (!rawTx)
    {
        JLOG(j.warn()) << "Import: failed to deserialize tx blob inside xpop "
                          "(invalid hex) "
                       << outer.getTransactionID();
        return {};
    }

    if (!meta)
    {
        JLOG(j.warn()) << "Import: failed to deserialize tx meta inside xpop "
                          "(invalid hex) "
                       << outer.getTransactionID();
        return {};
    }

    try
    {
        return {
            std::make_unique<STTx const>(
                SerialIter{rawTx->data(), rawTx->size()}),
            std::make_unique<STObject const>(
                SerialIter(meta->data(), meta->size()), sfMetadata)};
    }
    catch (std::exception& e)
    {
        JLOG(j.warn())
            << "Import: failed to deserialize tx blob/meta inside xpop ("
            << e.what() << ") outer txid: " << outer.getTransactionID();
        return {};
    }
}

// Is the inner transaction signed with the keys that signed the outer one?
// Only the account itself (or its signers) may bring its own history here.
static NotTEC
sameKeying(STTx const& tx, STTx const& inner_, beast::Journal j)
{
    auto outer = tx.getSigningPubKey();
    auto inner = inner_.getSigningPubKey();

    if (outer.empty() && inner.empty())
    {
        // check signer list
        bool const outerHasSigners = tx.isFieldPresent(sfSigners);
        bool const innerHasSigners = inner_.isFieldPresent(sfSigners);

        if (outerHasSigners && innerHasSigners)
        {
            auto const& outerSigners = tx.getFieldArray(sfSigners);
            auto const& innerSigners = inner_.getFieldArray(sfSigners);

            bool ok = outerSigners.size() == innerSigners.size() &&
                innerSigners.size() > 1;
            for (uint64_t i = 0; ok && i < outerSigners.size(); ++i)
            {
                if (outerSigners[i].getAccountID(sfAccount) !=
                        innerSigners[i].getAccountID(sfAccount) ||
                    outerSigners[i].getFieldVL(sfSigningPubKey) !=
                        innerSigners[i].getFieldVL(sfSigningPubKey))
                    ok = false;
            }

            if (!ok)
            {
                JLOG(j.warn()) << "Import: outer and inner txns were "
                                  "(multi) signed with different keys. "
                               << tx.getTransactionID();
                return temMALFORMED;
            }
        }
        else
        {
            JLOG(j.warn()) << "Import: outer or inner txn was missing signers. "
                           << tx.getTransactionID();
            return temMALFORMED;
        }
    }
    else if (outer != inner)
    {
        JLOG(j.warn()) << "Import: outer and inner txns were signed "
                          "with different keys. "
                       << tx.getTransactionID();
        return temMALFORMED;
    }
    return tesSUCCESS;
}

uint32_t
Import::getFlagsMask(PreflightContext const& ctx)
{
    return ctx.rules.enabled(featureExport) ? tfImportMask : 0;
}

bool
Import::checkExtraFeatures(PreflightContext const& ctx)
{
    return ctx.rules.enabled(featureHooksUpdate1) ||
        !ctx.tx.isFieldPresent(sfIssuer);
}

NotTEC
Import::preflight(PreflightContext const& ctx)
{
    if (ctx.tx.isFieldPresent(sfTime))
    {
        // Import already pins Sequence to 0 for reasons of their own - a first
        // Import creates its account, so an sfTime would silently reinterpret
        // them as time-sequenced.
        return temMALFORMED;
    }

    if (ctx.tx.isFieldPresent(sfIssuer) &&
        ctx.tx.getAccountID(sfIssuer) == ctx.tx.getAccountID(sfAccount))
    {
        JLOG(ctx.j.warn()) << "Import: Issuer cannot be the source account.";
        return temMALFORMED;
    }

    // An exporter update (featureExport, see isExporterUpdate in Export.h)
    // uses no sequence, so it has Sequence 0 and no ticket: the sequence
    // checks are skipped for it on the flag alone. And it is free and may be
    // relayed by anyone, while sfIssuer makes its account a weak TSH: that
    // would let a stranger have any account's hooks run at its expense.
    bool const update = isExporterUpdate(ctx.rules, ctx.tx);
    if (update &&
        (ctx.tx[sfSequence] != 0 || ctx.tx.isFieldPresent(sfTicketSequence) ||
         ctx.tx.isFieldPresent(sfIssuer)))
    {
        JLOG(ctx.j.warn()) << "Import: an exporter update needs Sequence 0 "
                              "and no ticket or Issuer.";
        return temMALFORMED;
    }

    auto& tx = ctx.tx;

    if (!tx.isFieldPresent(sfBlob))
    {
        JLOG(ctx.j.warn())
            << "Import: sfBlob was missing (should be impossible) "
            << tx.getTransactionID();
        return temMALFORMED;
    }

    if (tx.getFieldVL(sfBlob).size() > (512 * 1024))
    {
        JLOG(ctx.j.warn()) << "Import: blob was more than 512kib "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // parse blob as json
    auto const xpop = getXPOP(tx, ctx.j);

    if (!xpop)
        return temMALFORMED;

    // we will check if we recognise the vl key in preclaim because it may be
    // from on-ledger object
    std::optional<PublicKey> masterVLKey;
    {
        std::string strPk =
            (*xpop)[jss::validation][jss::unl][jss::public_key].asString();
        auto pkHex = strUnHex(strPk);
        if (!pkHex)
        {
            JLOG(ctx.j.warn())
                << "Import: validation.unl.public_key was not valid hex.";
            return temMALFORMED;
        }

        auto const pkType = publicKeyType(makeSlice(*pkHex));
        if (!pkType)
        {
            JLOG(ctx.j.warn()) << "Import: validation.unl.public_key was not a "
                                  "recognised public key type.";
            return temMALFORMED;
        }

        masterVLKey = PublicKey(makeSlice(*pkHex));
    }

    auto const [stpTrans, meta] = getInnerTxn(tx, ctx.j, &(*xpop));

    if (!stpTrans || !meta)
        return temMALFORMED;

    // An exporter update brings an exporter's activity on the other network
    // back: an export coming back (always ticketed), or a TicketCreate or
    // SignerListSet of its own. The ledger authorises it (preclaim), not the
    // outer signature, so anyone may relay it; the fee the inner txn burned
    // there paid for it. Nothing else may be ticketed.
    if (stpTrans->isFieldPresent(sfTicketSequence) &&
        (!update || tx[sfFee] != beast::zero))
    {
        JLOG(ctx.j.warn()) << "Import: a ticketed XPOP needs "
                              "tfExporterUpdate and Fee 0.";
        return temMALFORMED;
    }

    // check if txn is emitted or a psuedo
    if (isPseudoTx(*stpTrans) || stpTrans->isFieldPresent(sfEmitDetails))
    {
        JLOG(ctx.j.warn()) << "Import: attempted to import xpop containing an "
                              "emitted or pseudo txn. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // ensure that the txn was tesSUCCESS / tec
    if (!meta->isFieldPresent(sfTransactionResult))
    {
        JLOG(ctx.j.warn()) << "Import: inner txn lacked transaction result... "
                           << tx.getTransactionID();
        return temMALFORMED;
    }
    else
    {
        uint8_t innerResult = meta->getFieldU8(sfTransactionResult);

        if (isTesSuccess(innerResult))
        {
            // pass
        }
        else if (
            innerResult >= tecCLAIM && innerResult <= tecLAST_POSSIBLE_ENTRY)
        {
            // pass : proof of burn on account set can be done with a tec code
        }
        else
        {
            JLOG(ctx.j.warn())
                << "Import: inner txn did not have a tesSUCCESS or tec result "
                << tx.getTransactionID();
            return temMALFORMED;
        }
    }

    // check if the account matches the account in the xpop, if not bail early
    if (stpTrans->getAccountID(sfAccount) != tx.getAccountID(sfAccount))
    {
        JLOG(ctx.j.warn()) << "Import: import and txn inside xpop must be "
                              "signed by the same account "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // ensure inner txn is for networkid = 0 (network id must therefore be
    // missing). featureExport: or for a network above 1024, where every
    // transaction carries its NetworkID (an export there does, and so does
    // the SignerListSet export_setup builds for it): never this network's
    // own, and preclaim holds it to the network the proving list is for.
    if (stpTrans->isFieldPresent(sfNetworkID) &&
        (!ctx.rules.enabled(featureExport) ||
         stpTrans->getFieldU32(sfNetworkID) <= 1024 ||
         stpTrans->getFieldU32(sfNetworkID) == ctx.app.config().NETWORK_ID))
    {
        JLOG(ctx.j.warn()) << "Import: attempted to import xpop containing a "
                              "txn with a sfNetworkID field. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // ensure inner txn is destined for the network we're on, this is according
    // to OperationLimit field (an exporter's activity there is bound here by
    // the ledger's own records, so an exporter update does not need it)
    if (!stpTrans->isFieldPresent(sfOperationLimit) && !update)
    {
        JLOG(ctx.j.warn()) << "Import: OperationLimit missing from inner xpop "
                              "txn. outer txid: "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    if (stpTrans->isFieldPresent(sfOperationLimit) &&
        stpTrans->getFieldU32(sfOperationLimit) != ctx.app.config().NETWORK_ID)
    {
        JLOG(ctx.j.warn()) << "Import: Wrong network ID for OperationLimit in "
                              "inner txn. outer txid: "
                           << tx.getTransactionID();
        return telWRONG_NETWORK;
    }

    // check if the inner transaction is signed using the same keying as the
    // outer txn (an exporter update is authorised by the ledger's records
    // instead: preclaim)
    if (!update)
    {
        if (auto const r = sameKeying(tx, *stpTrans, ctx.j); !isTesSuccess(r))
            return r;
    }

    // check inner txns signature
    // we do this with a custom ruleset which should be kept up to date with
    // network 0's signing rules
    const std::unordered_set<uint256, beast::uhash<>> rulesFeatures{
        featureExpandedSignerList};
    if (!stpTrans->checkSign(
            STTx::RequireFullyCanonicalSig::yes, Rules(rulesFeatures)))
    {
        JLOG(ctx.j.warn()) << "Import: inner txn signature verify failed "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // execution to here means that:
    // 1. the proof is for the same account that submitted the proof
    // 2. the inner txn has been checked for validity
    // 3. if the xpop itself is proven then the txn can go to preclaim

    //
    // XPOP verify
    //

    // check it was used to sign over the manifest
    auto const m = deserializeManifest(base64_decode(
        (*xpop)[jss::validation][jss::unl][jss::manifest].asString()));

    if (!m)
    {
        JLOG(ctx.j.warn()) << "Import: failed to deserialize manifest on txid "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // we will check the master key matches a known one in preclaim, because the
    // import vl key might be from the on-ledger object
    if (m->masterKey != masterVLKey)
    {
        JLOG(ctx.j.warn()) << "Import: manifest master key did not match top "
                              "level master key in unl section of xpop "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    if (!m->verify())
    {
        JLOG(ctx.j.warn()) << "Import: manifest signature invalid "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // manifest signing (ephemeral) key
    auto const signingKey = m->signingKey;

    // decode blob
    auto const data =
        base64_decode((*xpop)[jss::validation][jss::unl][jss::blob].asString());

    Json::Reader r;
    Json::Value list;
    if (!r.parse(data, list))
    {
        JLOG(ctx.j.warn())
            << "Import: unl blob was not valid json (after base64 decoding) "
            << tx.getTransactionID();
        return temMALFORMED;
    }

    if (!list.isMember(jss::sequence) || !list[jss::sequence].isInt() ||
        list[jss::sequence].asInt() < 0)
    {
        JLOG(ctx.j.warn()) << "Import: unl blob json (after base64 decoding) "
                              "lacked required field (sequence) and/or types "
                           << tx.getTransactionID();
        return temMALFORMED;
    }
    if (!list.isMember(jss::expiration) || !list[jss::expiration].isInt() ||
        list[jss::expiration].asInt() < 0)
    {
        JLOG(ctx.j.warn()) << "Import: unl blob json (after base64 decoding) "
                              "lacked required field (expiration) and/or types "
                           << tx.getTransactionID();
        return temMALFORMED;
    }
    if (list.isMember(jss::effective) &&
        (!list[jss::effective].isInt() || list[jss::effective].asInt() < 0))
    {
        JLOG(ctx.j.warn()) << "Import: unl blob json (after base64 decoding) "
                              "lacked required field (effective) and/or types "
                           << tx.getTransactionID();
        return temMALFORMED;
    }
    if (!list.isMember(jss::validators) || !list[jss::validators].isArray())
    {
        JLOG(ctx.j.warn()) << "Import: unl blob json (after base64 decoding) "
                              "lacked required field (validators) and/or types "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    auto const validFrom = TimeKeeper::time_point{TimeKeeper::duration{
        list.isMember(jss::effective) ? list[jss::effective].asUInt() : 0}};
    auto const validUntil = TimeKeeper::time_point{
        TimeKeeper::duration{list[jss::expiration].asUInt()}};
    if (validUntil <= validFrom)
    {
        JLOG(ctx.j.warn()) << "Import: unl blob validUntil <= validFrom "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // expiry and effective are checked against the parent ledger in preclaim

    auto const sig =
        strUnHex((*xpop)[jss::validation][jss::unl][jss::signature].asString());
    if (!sig || !signingKey ||
        !ripple::verify(*signingKey, makeSlice(data), makeSlice(*sig)))
    {
        JLOG(ctx.j.warn()) << "Import: unl blob not signed correctly "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    auto const tx_hash =
        stpTrans->getTransactionID();  // sha512Half(HashPrefix::transactionID,
                                       // *rawTx);

    JLOG(ctx.j.trace()) << "tx_hash (computed): " << tx_hash;

    auto rawTx = strUnHex((*xpop)[jss::transaction][jss::blob].asString());
    auto const tx_meta =
        strUnHex((*xpop)[jss::transaction][jss::meta].asString());
    Serializer s(rawTx->size() + tx_meta->size() + 40);
    s.addVL(*rawTx);
    s.addVL(*tx_meta);
    s.addBitString(tx_hash);

    uint256 const computed_tx_hash_and_meta =
        sha512Half(HashPrefix::txNode, s.slice());

    // check if the proof is inside the proof tree/list
    //
    // Only a declared hash that hashProof() below actually consumes counts as
    // containment: a list form string, or the hash of a tree form node with no
    // children. hashProof() ignores an inner node's declared hash and
    // recomputes it from that node's children, so matching one here would let
    // a fabricated blob/meta pair verify against a genuine ledger. Hashes are
    // compared as parsed values, as hashProof() reads them, not as hex text.
    if (!([](Json::Value const& proof, uint256 const& hash) -> bool {
            auto const proofContains = [](Json::Value const* proof,
                                          uint256 const& hash,
                                          int depth = 0,
                                          auto proofContains =
                                              nullptr) -> bool {
                if (depth > 64)
                    return false;

                if (!proof->isObject() && !proof->isArray())
                    return false;

                if (proof->isMember(jss::children))
                    proof = &((*proof)[jss::children]);

                for (int x = 0; x < 16; ++x)
                {
                    Json::Value const* entry = proof->isObject()
                        ? &((*proof)[std::string(1, "0123456789ABCDEF"[x])])
                        : &((*proof)[x]);

                    if (entry->isNull())
                        continue;

                    uint256 declared;
                    bool matched = false;

                    if (entry->isString())
                        matched = declared.parseHex(entry->asString()) &&
                            declared == hash;
                    else if (
                        entry->isObject() && (*entry)[jss::hash].isString() &&
                        (*entry)[jss::children].size() == 0)
                        matched =
                            declared.parseHex((*entry)[jss::hash].asString()) &&
                            declared == hash;

                    if (matched ||
                        proofContains(entry, hash, depth + 1, proofContains))
                        return true;
                }

                return false;
            };

            return proofContains(&proof, hash, 0, proofContains);
        })((*xpop)[jss::transaction][jss::proof], computed_tx_hash_and_meta))
    {
        JLOG(ctx.j.warn())
            << "Import: xpop proof did not contain the specified txn hash "
            << strHex(computed_tx_hash_and_meta) << " submitted in Import TXN "
            << tx.getTransactionID();
        return temMALFORMED;
    }

    // compute the merkel root over the proof
    //
    // An unparseable hash or an over-deep / malformed node fails the whole
    // computation, rather than being skipped or hashed as zero, which would
    // silently produce a root over a different preimage.
    auto const computedTxRoot = [](Json::Value const& proof) {
        auto hashProof = [](Json::Value const& proof,
                            int depth = 0,
                            auto const& hashProof =
                                nullptr) -> std::optional<uint256> {
            const uint256 nullhash;

            if (depth > 64)
                return std::nullopt;

            if (!proof.isObject() && !proof.isArray())
                return std::nullopt;

            sha512_half_hasher h;
            using beast::hash_append;
            hash_append(h, ripple::HashPrefix::innerNode);

            if (proof.isArray())
            {
                for (const auto& entry : proof)
                {
                    if (entry.isString())
                    {
                        uint256 hash;
                        if (!hash.parseHex(entry.asString()))
                            return std::nullopt;
                        hash_append(h, hash);
                    }
                    else
                    {
                        auto const child =
                            hashProof(entry, depth + 1, hashProof);
                        if (!child)
                            return std::nullopt;
                        hash_append(h, *child);
                    }
                }
            }
            else if (proof.isObject())
            {
                for (int x = 0; x < 16; ++x)
                {
                    // Duplicate / Sanity
                    std::string const nibble(1, "0123456789ABCDEF"[x]);
                    if (!proof[jss::children].isMember(nibble))
                        hash_append(h, nullhash);
                    else if (
                        proof[jss::children][nibble][jss::children].size() ==
                        0u)
                    {
                        auto const& declared =
                            proof[jss::children][nibble][jss::hash];
                        uint256 hash;
                        if (!declared.isString() ||
                            !hash.parseHex(declared.asString()))
                            return std::nullopt;
                        hash_append(h, hash);
                    }
                    else
                    {
                        auto const child = hashProof(
                            proof[jss::children][nibble], depth + 1, hashProof);
                        if (!child)
                            return std::nullopt;
                        hash_append(h, *child);
                    }
                }
            }
            return static_cast<uint256>(h);
        };
        return hashProof(proof, 0, hashProof);
    }((*xpop)[jss::transaction][jss::proof]);

    if (!computedTxRoot)
    {
        JLOG(ctx.j.warn()) << "Import: could not compute txroot over the xpop "
                              "proof, invalid xpop. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    auto const& lgr = (*xpop)[jss::ledger];
    uint256 declaredTxRoot;
    if (!declaredTxRoot.parseHex(lgr[jss::txroot].asString()) ||
        declaredTxRoot != *computedTxRoot)
    {
        JLOG(ctx.j.warn()) << "Import: computed txroot does not match xpop "
                              "txroot, invalid xpop. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    auto coins = parse_uint64(lgr[jss::coins].asString());
    uint256 phash, acroot;

    // Duplicate / Sanity - syntaxCheckXPOP
    if (!coins || !phash.parseHex(lgr[jss::phash].asString()) ||
        !acroot.parseHex(lgr[jss::acroot].asString()))
    {
        JLOG(ctx.j.warn()) << "Import: error parsing coins | phash | acroot in "
                              "the ledger section of XPOP. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // compute ledger
    uint256 computedLedgerHash = sha512Half(
        HashPrefix::ledgerMaster,
        std::uint32_t(lgr[jss::index].asUInt()),
        *coins,
        phash,
        *computedTxRoot,
        acroot,
        std::uint32_t(lgr[jss::pclose].asUInt()),
        std::uint32_t(lgr[jss::close].asUInt()),
        std::uint8_t(lgr[jss::cres].asUInt()),
        std::uint8_t(lgr[jss::flags].asUInt()));

    // featureExport: the proof may end in a later ledger than the
    // transaction's. Validators validate a ledger once, as it closes, and
    // those validations are kept nowhere: a ledger that closed while its
    // network was short of a quorum is only ever validated through its
    // descendants, and whoever was not listening when a ledger closed has no
    // validations of it at all. Either way no proof of its transactions
    // could be built again, and an export that did land there would expire
    // here as if it had not. So the XPOP may carry the headers that follow
    // the transaction's ledger (ledger.descendants: each as it is
    // serialized to be hashed, in order). Each must be the next ledger and
    // name the one before as its parent; the validations are then of the
    // last, which commits to all before it.
    if (ctx.rules.enabled(featureExport) && lgr.isMember(jss::descendants))
    {
        auto const& chain = lgr[jss::descendants];
        if (!chain.isArray() || chain.size() == 0 ||
            chain.size() > maxDescendants)
        {
            JLOG(ctx.j.warn())
                << "Import: XPOP.ledger.descendants is not an array of 1 to "
                << maxDescendants << " headers. " << tx.getTransactionID();
            return temMALFORMED;
        }
        std::uint32_t seq = lgr[jss::index].asUInt();
        for (auto const& entry : chain)
        {
            // seq, drops, parent hash, tx root, state root, parent close
            // time, close time, close time resolution, close flags
            static constexpr std::size_t headerSize =
                4 + 8 + 32 + 32 + 32 + 4 + 4 + 1 + 1;
            auto const raw = entry.isString() ? strUnHex(entry.asString())
                                              : std::optional<Blob>{};
            if (!raw || raw->size() != headerSize)
            {
                JLOG(ctx.j.warn())
                    << "Import: XPOP.ledger.descendants holds something "
                       "that is not a ledger header. "
                    << tx.getTransactionID();
                return temMALFORMED;
            }
            SerialIter sit(makeSlice(*raw));
            auto const next = sit.get32();
            sit.skip(8);
            if (seq == std::numeric_limits<std::uint32_t>::max() ||
                next != seq + 1 || sit.get256() != computedLedgerHash)
            {
                JLOG(ctx.j.warn())
                    << "Import: XPOP.ledger.descendants does not follow "
                       "from the transaction's ledger at "
                    << next << ". " << tx.getTransactionID();
                return temMALFORMED;
            }
            seq = next;
            computedLedgerHash =
                sha512Half(HashPrefix::ledgerMaster, makeSlice(*raw));
        }
    }

    //
    // validation section
    //

    std::map<std::string /* nodepub */, std::string /* public key */>
        validators;
    std::map<std::string /* master pubkey */, std::string /* nodepub */>
        validatorsMaster;

    uint64_t totalValidatorCount{0};

    // parse the validator list
    for (auto const& val : list[jss::validators])
    {
        totalValidatorCount++;

        if (!val.isObject() || !val.isMember(jss::validation_public_key) ||
            !val[jss::validation_public_key].isString() ||
            !val.isMember(jss::manifest) || !val[jss::manifest].isString())
        {
            JLOG(ctx.j.warn()) << "Import: unl blob contained invalid "
                                  "validator entry, skipping "
                               << tx.getTransactionID();
            continue;
        }

        std::optional<Blob> const ret =
            strUnHex(val[jss::validation_public_key].asString());

        if (!ret || !publicKeyType(makeSlice(*ret)))
        {
            JLOG(ctx.j.warn()) << "Import: unl blob contained an invalid "
                                  "validator key, skipping "
                               << val[jss::validation_public_key].asString()
                               << " " << tx.getTransactionID();
            continue;
        }

        auto const m =
            deserializeManifest(base64_decode(val[jss::manifest].asString()));

        if (!m || !m->signingKey)
        {
            JLOG(ctx.j.warn())
                << "Import: unl blob contained an invalid manifest, skipping "
                << tx.getTransactionID();
            continue;
        }

        if (strHex(m->masterKey) != val[jss::validation_public_key])
        {
            JLOG(ctx.j.warn()) << "Import: unl blob list entry manifest master "
                                  "key did not match master key, skipping "
                               << tx.getTransactionID();
            continue;
        }

        if (!m->verify())
        {
            JLOG(ctx.j.warn()) << "Import: unl blob list entry manifest "
                                  "signature invalid, skipping "
                               << tx.getTransactionID();
            continue;
        }

        std::string const nodepub =
            toBase58(TokenType::NodePublic, *m->signingKey);
        std::string const nodemaster =
            toBase58(TokenType::NodePublic, m->masterKey);
        validators[nodepub] = strHex(*m->signingKey);
        validatorsMaster[nodemaster] = nodepub;
    }

    JLOG(ctx.j.trace()) << "totalValidatorCount: " << totalValidatorCount;

    // 80% rounded up, as the validator quorum itself is. Rounding down
    // accepts fewer than 80% whenever the list size is not a multiple of
    // five, e.g. 4 of 6.
    uint64_t quorum = (static_cast<uint64_t>(totalValidatorCount) * 4 + 4) / 5;

    if (quorum == 0)
    {
        JLOG(ctx.j.warn()) << "Import: resetting quorum to 1. "
                           << tx.getTransactionID();
        quorum = 1;
    }

    // count how many validations this ledger hash has

    uint64_t validationCount{0};
    {
        auto const& data = (*xpop)[jss::validation][jss::data];
        std::set<std::string> used_key;
        for (const auto& key : data.getMemberNames())
        {
            auto nodepub = key;
            auto const datakey = nodepub;

            // if the specified node address (nodepub) is in the master address
            // => regular address list then make a note and replace it with the
            // regular address
            auto regular = validatorsMaster.find(nodepub);
            if (regular != validatorsMaster.end() &&
                validators.find(regular->second) != validators.end())
            {
                used_key.emplace(nodepub);
                nodepub = regular->second;
            }

            auto const signingKey = validators.find(nodepub);
            if (signingKey == validators.end())
            {
                JLOG(ctx.j.trace()) << "Import: validator nodepub " << nodepub
                                    << " did not appear in validator list but "
                                       "did appear in data section "
                                    << tx.getTransactionID();
                continue;
            }

            if (used_key.find(nodepub) != used_key.end())
            {
                JLOG(ctx.j.trace())
                    << "Import: validator nodepub " << nodepub
                    << " key appears more than once in data section "
                    << tx.getTransactionID();
                continue;
            }

            used_key.emplace(nodepub);

            // process the validation message
            try
            {
                std::unique_ptr<STValidation> val;
                auto const valBlob = strUnHex(data[datakey].asString());

                if (!valBlob)
                {
                    JLOG(ctx.j.warn())
                        << "Import: validation inside xpop was not valid hex "
                        << "nodepub: " << nodepub
                        << " txid: " << tx.getTransactionID();
                    continue;
                }

                SerialIter sit(makeSlice(*valBlob));
                val = std::make_unique<STValidation>(
                    std::ref(sit),
                    [](PublicKey const& pk) { return calcNodeID(pk); },
                    false);

                if (val->getLedgerHash() != computedLedgerHash)
                {
                    JLOG(ctx.j.warn()) << "Import: validation message was not "
                                          "for computed ledger hash "
                                       << computedLedgerHash << " it was for "
                                       << val->getLedgerHash();
                    continue;
                }

                if (!(strHex(val->getSignerPublic()) == signingKey->second))
                {
                    JLOG(ctx.j.warn())
                        << "Import: validation inside xpop was not signed with "
                           "a signing key we recognise "
                        << "despite being listed against a nodepub we "
                           "recognise. "
                        << "nodepub: " << nodepub
                        << ". txid: " << tx.getTransactionID();
                    continue;
                }

                // signature check is expensive hence done after checking
                // everything else
                if (!val->isValid())
                {
                    JLOG(ctx.j.warn()) << "Import: validation inside xpop was "
                                          "not correctly signed "
                                       << "nodepub: " << nodepub
                                       << " txid: " << tx.getTransactionID();
                    continue;
                }

                validationCount++;
            }
            catch (...)
            {
                JLOG(ctx.j.warn()) << "Import: validation inside xpop was not "
                                      "able to be parsed "
                                   << "nodepub: " << nodepub
                                   << " txid: " << tx.getTransactionID();
                continue;
            }
        }
    }

    JLOG(ctx.j.trace()) << "quorum: " << quorum
                        << " validation count: " << validationCount;

    // check if the validation count is adequate
    auto hasInsufficientQuorum = [](uint64_t quorum, uint64_t validationCount) {
        return quorum > validationCount;
    };
    if (hasInsufficientQuorum(quorum, validationCount))
    {
        JLOG(ctx.j.warn()) << "Import: xpop did not contain an 80% quorum for "
                              "the txn it purports to prove. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    // Duplicate / Sanity
    if (!stpTrans->isFieldPresent(sfSequence) ||
        !stpTrans->isFieldPresent(sfFee) ||
        !isXRP(stpTrans->getFieldAmount(sfFee)))
    {
        JLOG(ctx.j.warn()) << "Import: xpop inner txn did not contain a "
                              "sequence number or fee. "
                           << tx.getTransactionID();
        return temMALFORMED;
    }

    if (stpTrans->getFieldAmount(sfFee) < beast::zero)
    {
        JLOG(ctx.j.warn()) << "Import: xpop contained negative fee. "
                           << tx.getTransactionID();
        return temBAD_FEE;
    }

    return tesSUCCESS;
}

TER
Import::preclaim(PreclaimContext const& ctx)
{
    if (!ctx.tx.isFieldPresent(sfBlob))
        return tefINTERNAL;

    // parse blob as json
    auto const xpop = getXPOP(ctx.tx, ctx.j);

    if (!xpop)
    {
        JLOG(ctx.j.warn())
            << "Import: during preclaim could not parse xpop, bailing.";
        return tefINTERNAL;
    }

    // the unl blob's validity window is checked against the parent ledger's
    // close time, never the node's clock, and ahead of any fee-claiming result
    {
        auto const window = getVLWindow(*xpop, ctx.j);
        if (!window)
            return tefINTERNAL;

        auto const [validFrom, validUntil] = *window;
        auto const now = ctx.view.parentCloseTime();
        if (validUntil <= now)
        {
            JLOG(ctx.j.warn())
                << "Import: unl blob expired " << ctx.tx.getTransactionID();
            return temMALFORMED;
        }

        if (validFrom > now)
        {
            JLOG(ctx.j.warn()) << "Import: unl blob not yet valid "
                               << ctx.tx.getTransactionID();
            return temMALFORMED;
        }
    }

    if (ctx.tx.isFieldPresent(sfIssuer) &&
        ctx.view.rules().enabled(fixImportIssuer))
    {
        auto const sleIssuer = ctx.view.read(keylet::account(ctx.tx[sfIssuer]));
        if (!sleIssuer)
            return tecNO_ISSUER;

        if (sleIssuer->isFieldPresent(sfAMMID))
            return tecNO_PERMISSION;
    }

    auto const [stpTrans, meta] = getInnerTxn(ctx.tx, ctx.j, &(*xpop));

    if (!stpTrans || !meta || !stpTrans->isFieldPresent(sfSequence))
    {
        JLOG(ctx.j.warn()) << "Import: during preclaim could not find "
                              "importSequence, bailing.";
        return tefINTERNAL;
    }

    auto const& sle = ctx.view.read(keylet::account(ctx.tx[sfAccount]));

    // featureExport: the network this comes from, by the list that proves it
    // (an unknown list is refused below, as before); the account's standing
    // there; and whether the ledger acts for it there. First imports and
    // imports that bring keys over are the XRPL's; from another network an
    // account may bring its SignerListSet (setup) or a proof (ImportKind).
    auto const net =
        vlNetwork(
            ctx.app.config(),
            ctx.view,
            (*xpop)[jss::validation][jss::unl][jss::public_key].asString())
            .value_or(0);
    // The transaction names its network exactly as that network has it:
    // its id above 1024, nothing at or below (preflight0 there). So a proof
    // under one network's list is never of a transaction built for another.
    if ((*stpTrans)[~sfNetworkID] !=
        (net > 1024 ? std::optional<std::uint32_t>{net} : std::nullopt))
        return telWRONG_NETWORK;
    auto const tt = stpTrans->getTxnType();
    auto const kind =
        kindOf(ctx.view.rules(), ctx.tx, *stpTrans, sle != nullptr, net);
    if (!kind)
        return telIMPORT_VL_KEY_NOT_RECOGNISED;
    // An exporter update is of an account that exists. One that does not
    // has no ticket here and is no exporter: said outright, since nothing
    // but this stands between it and the account being created (doApply).
    if (!sle && *kind == ImportKind::RelayedTicket)
        return tefNO_TICKET;
    if (!sle && *kind == ImportKind::RelayedSync)
        return tefPAST_SEQ;
    auto const ex = ctx.view.rules().enabled(featureExport)
        ? ctx.view.read(keylet::exporter(ctx.tx[sfAccount], net))
        : nullptr;
    bool const exporter = ex && isExporter(*ex);
    if (*kind == ImportKind::SignedSignerSetup)
    {
        if (!isTesSuccess(meta->getFieldU8(sfTransactionResult)))
            return tefALREADY;
        if (ex && ex->isFieldPresent(sfExportSignerList))
        {
            auto const& old =
                ex->peekAtField(sfExportSignerList).downcast<STObject>();
            if (std::pair{old[sfLedgerSequence], old[sfTransactionIndex]} >=
                positionThere(*xpop, *meta))
                return tefALREADY;
        }
    }

    if ((tt == ttSIGNER_LIST_SET || tt == ttREGULAR_KEY_SET) &&
        ctx.view.rules().enabled(fixReduceImport) && sle)
    {
        // blackhole check
        do
        {
            // if master key is not set then it is not blackholed
            if (!(sle->getFlags() & lsfDisableMaster))
                break;

            // if a regular key is set then it must be acc 0, 1, or 2 otherwise
            // not blackholed
            if (sle->isFieldPresent(sfRegularKey))
            {
                AccountID rk = sle->getAccountID(sfRegularKey);
                static const AccountID ACCOUNT_ZERO(0);
                static const AccountID ACCOUNT_ONE(1);
                static const AccountID ACCOUNT_TWO(2);

                if (rk != ACCOUNT_ZERO && rk != ACCOUNT_ONE &&
                    rk != ACCOUNT_TWO)
                    break;
            }

            // if a signer list is set then it's not blackholed
            auto const signerListKeylet = keylet::signers(ctx.tx[sfAccount]);
            if (ctx.view.exists(signerListKeylet))
                break;

            // execution to here means it's blackholed
            JLOG(ctx.j.warn())
                << "Import: during preclaim target account is blackholed "
                << ctx.tx[sfAccount] << ", bailing.";
            return tefIMPORT_BLACKHOLED;
        } while (0);
    }

    if (auto const t = (*stpTrans)[~sfTicketSequence])
    {
        // an export coming back, or (exporters) any transaction there that
        // used a ticket the ledger still holds as unused
        if (!ctx.view.exists(
                keylet::shadowTicket(ctx.tx[sfAccount], net, *t)) &&
            !(exporter && ExportTickets::load(*ex).contains(*t)))
            return tefNO_TICKET;
    }
    else if (*kind == ImportKind::RelayedSync)
    {
        // A sync import: a transaction of an exporter there that used its
        // Sequence, and only one that records something new: the tickets a
        // TicketCreate made, the list a SignerListSet set, or (whatever the
        // transaction, failed or not) the Sequence it left the account at.
        // The backstop is sent with that Sequence: were only the two kinds
        // taken, anything else the key holder sent there with an empty pool
        // here (disabling the master key right after the list, say) would
        // leave the ledger a Sequence behind for good, and with the keys
        // disabled nobody could ever sign for the account again. It is
        // free and uses no sequence, so one recording nothing could be
        // re-imported without end; each of the three records only moves
        // forward, so none is imported twice.
        if (!exporter)
            return tefPAST_SEQ;
        if (ctx.tx.getFieldAmount(sfFee) != beast::zero)
            return temBAD_FEE;
        bool const makes = tt == ttTICKET_CREATE || tt == ttSIGNER_LIST_SET;
        bool records = sequenceThere(*meta, ctx.tx[sfAccount]) >
            (*ex)[~sfExportSequence].value_or(0);
        if (makes && isTesSuccess(meta->getFieldU8(sfTransactionResult)))
        {
            if (tt == ttTICKET_CREATE)
                records |= stpTrans->getFieldU32(sfSequence) + 1 >=
                    (*ex)[~sfExportTicketNext].value_or(0);
            else
            {
                auto const at = positionThere(*xpop, *meta);
                if (!ex->isFieldPresent(sfExportSignerList))
                    records = true;
                else
                {
                    auto const& old = ex->peekAtField(sfExportSignerList)
                                          .downcast<STObject>();
                    records |= std::pair{
                                   old[sfLedgerSequence],
                                   old[sfTransactionIndex]} < at;
                }
            }
        }
        if (!records)
            return makes ? tefALREADY : tefPAST_SEQ;
    }
    else if (*kind == ImportKind::SignedTxProof)
    {
        // replay attempt (see ImportKind::SignedTxProof)
        if (ex &&
            (*ex)[~sfImportSequence].value_or(0) >=
                stpTrans->getFieldU32(sfSequence))
            return tefPAST_IMPORT_SEQ;
        // one that burned nothing there is refused here: in doApply it ends
        // in a tec, which claims a fee and runs an Issuer's hook as a weak
        // TSH while recording nothing, so it could be imported without end
        if (stpTrans->getFieldAmount(sfFee) <= beast::zero)
            return temBAD_FEE;
    }
    else if (
        *kind == ImportKind::SignedXrplTx && sle &&
        sle->isFieldPresent(sfImportSequence))
    {
        uint32_t sleImportSequence = sle->getFieldU32(sfImportSequence);

        // replay attempt
        if (sleImportSequence >= stpTrans->getFieldU32(sfSequence))
            return tefPAST_IMPORT_SEQ;
    }

    // when importing for the first time the fee must be zero
    if (!sle && ctx.tx.getFieldAmount(sfFee) != beast::zero)
        return temBAD_FEE;

    auto const vlInfo = getVLInfo(*xpop, ctx.j);

    if (!vlInfo)
    {
        JLOG(ctx.j.warn())
            << "Import: during preclaim could not parse vlInfo, bailing.";
        return tefINTERNAL;
    }

    auto const& sleVL = ctx.view.read(keylet::import_vlseq(vlInfo->second));
    if (sleVL && sleVL->getFieldU32(sfImportSequence) > vlInfo->first)
    {
        JLOG(ctx.j.warn())
            << "Import: import vl sequence already used, bailing.";
        return tefPAST_IMPORT_VL_SEQ;
    }

    // check master VL key
    if (!vlNetwork(
            ctx.app.config(),
            ctx.view,
            (*xpop)[jss::validation][jss::unl][jss::public_key].asString()))
    {
        JLOG(ctx.j.warn()) << "Import: import vl key not recognized, bailing.";
        return telIMPORT_VL_KEY_NOT_RECOGNISED;
    }
    return tesSUCCESS;
}

std::uint32_t
Import::soleNetwork(ReadView const& view)
{
    std::set<std::uint32_t> networks;
    if (auto const unl = view.read(keylet::UNLReport());
        unl && unl->isFieldPresent(sfImportVLKeys))
        for (auto const& k : unl->getFieldArray(sfImportVLKeys))
            if (publicKeyType(k[sfPublicKey]))
                networks.insert(k[~sfRemoteNetworkID].value_or(0));
    return networks.size() == 1 ? *networks.begin() : 0;
}

std::optional<std::uint32_t>
Import::vlNetwork(ReadView const& view, PublicKey const& pk)
{
    if (auto const unl = view.read(keylet::UNLReport());
        unl && unl->isFieldPresent(sfImportVLKeys))
        for (auto const& k : unl->getFieldArray(sfImportVLKeys))
            if (publicKeyType(k[sfPublicKey]) &&
                PublicKey(k[sfPublicKey]) == pk)
                return k[~sfRemoteNetworkID].value_or(0);
    return std::nullopt;
}

std::optional<std::uint32_t>
Import::vlNetwork(
    Config const& config,
    ReadView const& view,
    std::string const& pkHex)
{
    bool const exportOn = view.rules().enabled(featureExport);
    // Before the amendment the config decides, as it always did: an exact
    // match is the XRPL. A key the config gives another network is not
    // vouched for by it.
    if (!exportOn && config.IMPORT_VL_KEYS.count(pkHex) &&
        config.importVLNetwork(pkHex) == 0)
        return 0;
    auto const raw = strUnHex(pkHex);
    if (!raw || !publicKeyType(makeSlice(*raw)))
        return std::nullopt;
    PublicKey const pk(makeSlice(*raw));
    if (auto const n = vlNetwork(view, pk))
        return n;
    // The ledger decides the network of a key it knows; the config alone
    // vouches only for the XRPL, by key value whatever the spelling.
    if (exportOn)
        for (auto const& [hex, k] : config.IMPORT_VL_KEYS)
            if (k == pk && config.importVLNetwork(hex) == 0)
                return 0;
    return std::nullopt;
}

void
Import::doSignerList(std::shared_ptr<SLE>& sle, STTx const& stpTrans)
{
    AccountID id = stpTrans.getAccountID(sfAccount);

    JLOG(ctx_.journal.trace()) << "Import: doSignerList acc: " << id;

    if (!stpTrans.isFieldPresent(sfSignerQuorum))
    {
        JLOG(ctx_.journal.warn())
            << "Import: acc " << id
            << " tried to import signerlist without sfSignerQuorum, skipping";
        return;
    }

    Sandbox sb(&view());

    uint32_t quorum = stpTrans.getFieldU32(sfSignerQuorum);

    if (quorum == 0)
    {
        // delete operation

        TER result =
            SetSignerList::removeFromLedger(ctx_.app, sb, id, ctx_.journal);
        if (isTesSuccess(result))
        {
            JLOG(ctx_.journal.warn())
                << "Import: successful destroy SignerListSet";
            sb.apply(ctx_.rawView());
        }
        else
        {
            JLOG(ctx_.journal.warn())
                << "Import: SetSignerList destroy failed with code " << result
                << " acc: " << id;
        }
        return;
    }

    if (!stpTrans.isFieldPresent(sfSignerEntries) ||
        stpTrans.getFieldArray(sfSignerEntries).empty())
    {
        JLOG(ctx_.journal.warn())
            << "Import: SetSignerList lacked populated array and quorum was "
               "non-zero. Ignoring. acc: "
            << id;
        return;
    }

    //
    // extract signer entires and sort them
    //

    std::vector<ripple::SignerEntries::SignerEntry> signers;
    auto const entries = stpTrans.getFieldArray(sfSignerEntries);
    signers.reserve(entries.size());
    for (auto const& e : entries)
    {
        if (!e.isFieldPresent(sfAccount) || !e.isFieldPresent(sfSignerWeight))
        {
            JLOG(ctx_.journal.warn())
                << "Import: SignerListSet entry lacked a required field "
                   "(Account/SignerWeight). "
                << "Skipping SignerListSet.";
            return;
        }

        std::optional<uint256> tag;
        if (e.isFieldPresent(sfWalletLocator) &&
            ctx_.view().rules().enabled(featureExpandedSignerList))
            tag = e.getFieldH256(sfWalletLocator);

        signers.emplace_back(
            e.getAccountID(sfAccount), e.getFieldU16(sfSignerWeight), tag);
    }
    std::sort(signers.begin(), signers.end());

    //
    // validate signer list
    //

    JLOG(ctx_.journal.warn())
        << "Import: actioning SignerListSet " << "quorum: " << quorum << " "
        << "size: " << signers.size();

    if (SetSignerList::validateQuorumAndSignerEntries(
            quorum, signers, id, ctx_.journal, ctx_.view().rules()) !=
        tesSUCCESS)
    {
        JLOG(ctx_.journal.warn())
            << "Import: validation of signer entries failed acc: " << id
            << ". Skipping.";
        return;
    }

    //
    // install signerlist
    //

    // RH NOTE: this handles the ownercount
    TER result = SetSignerList::replaceSignersFromLedger(
        ctx_.app,
        sb,
        ctx_.journal,
        id,
        quorum,
        signers,
        sle->getFieldAmount(sfBalance).xrp());

    if (isTesSuccess(result))
    {
        JLOG(ctx_.journal.warn()) << "Import: successful set SignerListSet";
        sb.apply(ctx_.rawView());
    }
    else
    {
        JLOG(ctx_.journal.warn())
            << "Import: SetSignerList set failed with code " << result
            << " acc: " << id;
    }
    return;
}

void
Import::doRegularKey(std::shared_ptr<SLE>& sle, STTx const& stpTrans)
{
    AccountID id = stpTrans.getAccountID(sfAccount);

    JLOG(ctx_.journal.trace()) << "Import: doRegularKey acc: " << id;

    if (stpTrans.getTxnType() != ttREGULAR_KEY_SET)
    {
        JLOG(ctx_.journal.warn())
            << "Import: doRegularKey called on non-regular key transaction.";
        return;
    }

    if (!stpTrans.isFieldPresent(sfRegularKey))
    {
        // delete op
        JLOG(ctx_.journal.trace())
            << "Import: clearing SetRegularKey " << " acc: " << id;
        if (sle->isFieldPresent(sfRegularKey))
            sle->makeFieldAbsent(sfRegularKey);
        return;
    }

    AccountID rk = stpTrans.getAccountID(sfRegularKey);
    JLOG(ctx_.journal.trace())
        << "Import: actioning SetRegularKey " << rk << " acc: " << id;
    sle->setAccountID(sfRegularKey, rk);

    // always set this flag if they have done any regular keying
    sle->setFlag(lsfPasswordSpent);

    ctx_.view().update(sle);

    return;
}

TER
Import::doApply()
{
    if (!ctx_.tx.isFieldPresent(sfBlob))
        return tefINTERNAL;

    //
    // Before starting decode and validate XPOP, update ImportVL seq
    //
    auto const xpop = getXPOP(ctx_.tx, ctx_.journal);

    if (!xpop)
        return tefINTERNAL;

    auto const infoVL = getVLInfo(*xpop, ctx_.journal);

    if (!infoVL)
        return tefINTERNAL;

    auto const keyletVL = keylet::import_vlseq(infoVL->second);
    auto sleVL = view().peek(keyletVL);

    if (!sleVL)
    {
        // create VL import seq counter
        JLOG(ctx_.journal.trace())
            << "Import: create vl seq - insert import sequence + public key";
        sleVL = std::make_shared<SLE>(keyletVL);
        sleVL->setFieldU32(sfImportSequence, infoVL->first);
        sleVL->setFieldVL(sfPublicKey, infoVL->second.slice());
        view().insert(sleVL);
    }
    else
    {
        uint32_t current = sleVL->getFieldU32(sfImportSequence);

        if (current > infoVL->first)
        {
            // should never happen
            return tefINTERNAL;
        }
        else if (infoVL->first > current)
        {
            // perform an update because the sequence number is newer
            sleVL->setFieldU32(sfImportSequence, infoVL->first);
            view().update(sleVL);
        }
        else
        {
            // it's the same sequence number so leave it be
        }
    }

    auto const [stpTrans, meta] = getInnerTxn(ctx_.tx, ctx_.journal, &(*xpop));

    if (!stpTrans || !stpTrans->isFieldPresent(sfSequence) ||
        !stpTrans->isFieldPresent(sfFee) || !meta ||
        !meta->isFieldPresent(sfTransactionResult))
    {
        JLOG(ctx_.journal.warn())
            << "Import: during apply could not find one of: importSequence, "
               "meta, tx result or fee, bailing.";
        return tefINTERNAL;
    }

    //
    // Now deal with the account creation and crediting
    //

    STAmount burn = stpTrans->getFieldAmount(sfFee);

    if (!isXRP(burn) || burn < beast::zero)
    {
        JLOG(ctx_.journal.warn()) << "Import: inner fee was not XRP value.";
        return tefINTERNAL;
    }

    uint32_t importSequence = stpTrans->getFieldU32(sfSequence);
    auto const id = ctx_.tx[sfAccount];
    auto sle = view().peek(keylet::account(id));
    auto const ticket = (*stpTrans)[~sfTicketSequence];
    // the network it comes from (preclaim refused an unknown list)
    auto const net =
        vlNetwork(
            ctx_.app.config(),
            view(),
            (*xpop)[jss::validation][jss::unl][jss::public_key].asString())
            .value_or(0);
    auto const kind =
        kindOf(view().rules(), ctx_.tx, *stpTrans, sle != nullptr, net);
    if (!kind)
        return tefINTERNAL;
    // featureExport: an export coming back or a sync import (see Export.h):
    // the XRPL fee it burned paid for it, so it mints nothing, uses no
    // sequence, installs no keys and runs hooks only as a collect call
    bool const update =
        *kind == ImportKind::RelayedTicket || *kind == ImportKind::RelayedSync;
    // (preclaim: never of an account that would be created below)
    if (update && !sle)
        return tefINTERNAL;

    // ensure header is not going to overflow. An exporter update is taken even
    // if its inner transaction burned nothing there (a free key reset on one of
    // the exporter's tickets, say): it mints nothing whatever was burned,
    // and a tec here would claim no fee, use no sequence and leave its
    // ticket or record standing, so anyone could import it again without
    // end.
    if ((burn <= beast::zero && !update) ||
        burn.xrp() + view().info().drops < view().info().drops)
    {
        JLOG(ctx_.journal.warn()) << "Import: ledger header overflowed\n";
        return tecINTERNAL;
    }

    // the account's standing on that network, made below if a signer list
    // is recorded
    auto ex = view().rules().enabled(featureExport)
        ? view().peek(keylet::exporter(id, net))
        : nullptr;

    // An exporter update never touches sfImportSequence: preclaim
    // replay-protects it by the ledger's own records (shadow ticket,
    // sfExportTicketNext, sfExportSequence, the signer list's position), so a
    // sync import of an older TicketCreate or SignerListSet must not be refused
    // by a later Import the account signed.
    if (*kind == ImportKind::SignedXrplTx && sle &&
        sle->getFieldU32(sfImportSequence) >= importSequence)
    {
        // make double sure import seq hasn't passed
        JLOG(ctx_.journal.warn()) << "Import: ImportSequence passed";
        return tefINTERNAL;
    }

    // get xahau genesis start ledger, or just assume the current ledger is the
    // start seq if it's not set.
    uint32_t curLgrSeq = view().info().seq;
    uint32_t startLgrSeq = curLgrSeq;
    auto sleFees = view().peek(keylet::fees());
    if (sleFees && sleFees->isFieldPresent(sfXahauActivationLgrSeq))
        startLgrSeq = sleFees->getFieldU32(sfXahauActivationLgrSeq);

    uint32_t elapsed = curLgrSeq - startLgrSeq;

    bool const create = !sle;

    XRPAmount const bonusAmount = Import::computeStartingBonus(ctx_.view());
    STAmount startBal =
        create ? STAmount(bonusAmount) : STAmount(mSourceBalance);

    uint64_t creditDrops = burn.xrp().drops();

    if (*kind != ImportKind::SignedXrplTx)
    {
        // the burned fee paid for this Import; and nothing burned on a
        // network other than the XRPL is ever minted here
        creditDrops = 0;
    }
    else if (view().rules().enabled(featureZeroB2M))
    {
        // B2M xrp is disabled by amendment
        creditDrops = 0;
    }
    else if (elapsed < 2'000'000)
    {
        // first 2MM ledgers
        // the ratio is 1:1
    }
    else if (elapsed < 30'000'000)
    {
        // there is a linear decline over 28MM ledgers
        double x = elapsed - 2000000.0;
        double y = 1.0 - x / 28000000.0;
        y = std::clamp(y, 0.0, 1.0);
        creditDrops *= y;
    }
    else
    {
        // thereafter
        // B2M xrp is disabled
        creditDrops = 0;
    }

    STAmount finalBal = startBal + STAmount(XRPAmount(creditDrops));

    if (finalBal < startBal)
    {
        JLOG(ctx_.journal.warn()) << "Import: overflow finalBal < startBal.";
        return tefINTERNAL;
    }

    if (create)
    {
        // Create the account.
        std::uint32_t const seqno = newAccountSeqNo(view());

        sle = std::make_shared<SLE>(keylet::account(id));
        sle->setAccountID(sfAccount, id);

        sle->setFieldU32(sfSequence, seqno);
        sle->setFieldU32(sfOwnerCount, 0);
        if (sleFees && view().rules().enabled(featureXahauGenesis))
        {
            uint64_t accIdx = sleFees->isFieldPresent(sfAccountCount)
                ? sleFees->getFieldU64(sfAccountCount)
                : 0;
            sle->setFieldU64(sfAccountIndex, accIdx);
            sleFees->setFieldU64(sfAccountCount, accIdx + 1);
        }

        if (ctx_.tx.getSigningPubKey().empty() ||
            calcAccountID(PublicKey(makeSlice(ctx_.tx.getSigningPubKey()))) !=
                id)
        {
            // disable master unless the first Import is signed with master
            sle->setFieldU32(sfFlags, lsfDisableMaster);
            JLOG(ctx_.journal.warn())
                << "Import: acc " << id << " created with disabled master key.";
        }
    }

    if (*kind == ImportKind::SignedXrplTx)
        sle->setFieldU32(sfImportSequence, importSequence);
    sle->setFieldAmount(sfBalance, finalBal);

    // a proof from another network than the XRPL: all it records is that it
    // was imported, as the account's import sequence on that network
    if (*kind == ImportKind::SignedTxProof)
    {
        bool const had = ex != nullptr;
        if (!ex)
            ex = exporterOf(view(), sle, net, ctx_.journal);
        // (never a tec: an Issuer's hook runs as a weak TSH on any result
        // that claims a fee, and nothing would have recorded this proof)
        if (!ex || (*ex)[~sfImportSequence].value_or(0) >= importSequence)
            return tefINTERNAL;
        ex->setFieldU32(sfImportSequence, importSequence);
        if (had)
            view().update(ex);
        else
            view().insert(ex);
    }

    // featureExport: remember the signer list the account now holds there,
    // unless a later SignerListSet (by ledger, then index) was already seen
    bool notOurs = false;
    if (view().rules().enabled(featureExport) &&
        stpTrans->getTxnType() == ttSIGNER_LIST_SET &&
        isTesSuccess(meta->getFieldU8(sfTransactionResult)))
    {
        auto const at = positionThere(*xpop, *meta);
        auto const old = ex && ex->isFieldPresent(sfExportSignerList)
            ? &ex->peekAtField(sfExportSignerList).downcast<STObject>()
            : nullptr;
        if (!old ||
            std::pair{(*old)[sfLedgerSequence], (*old)[sfTransactionIndex]} <
                at)
        {
            bool const had = ex != nullptr;
            if (!ex)
                ex = exporterOf(view(), sle, net, ctx_.journal);
            if (!ex)
                return tecDIR_FULL;
            // A SignerListSet without entries deletes the list there. It is
            // recorded as an empty list rather than removed, so the position
            // (ledger, index) stays and an older SignerListSet imported later
            // cannot bring a stale list back (signerList() in Export.cpp
            // treats the empty list as none).
            auto l = STObject::makeInnerObject(sfExportSignerList);
            l[sfSignerQuorum] = (*stpTrans)[~sfSignerQuorum].value_or(0);
            l.setFieldArray(
                sfSignerEntries,
                stpTrans->isFieldPresent(sfSignerEntries)
                    ? stpTrans->getFieldArray(sfSignerEntries)
                    : STArray(sfSignerEntries));
            l[sfLedgerSequence] = at.first;
            l[sfTransactionIndex] = at.second;
            ex->peekFieldObject(sfExportSignerList) = std::move(l);
            // One of ours (listsExportKey) and signed by the account: it is now
            // an exporter, and the ledger keeps its tickets and list in step. A
            // list that is not ours, the owner's own keys or none, is still
            // recorded (an export needs one on record) but nobody here can sign
            // for it: a listed record is unlisted below, once this Import's own
            // ticket and Sequence are recorded, however the list got there.
            bool const ours = stpTrans->isFieldPresent(sfSignerEntries) &&
                listsExportKey(view(),
                               stpTrans->getFieldArray(sfSignerEntries));
            // (nothing is concluded from a key not being found while the
            // UNLReport is being rebuilt: see exportKeysSettled)
            notOurs = !ours && exportKeysSettled(view());
            if (ours && !update)
            {
                if (auto const ter = setExporter(view(), ex, true);
                    !isTesSuccess(ter))
                    return ter;
                // The watermark starts at the account's Sequence there: tickets
                // made before now are numbered below it, and whether they are
                // still unused the ledger cannot know, so an old TicketCreate
                // must not be sync-imported into the pool. The backstop makes
                // the first batch from this Sequence.
                if (!ex->isFieldPresent(sfExportTicketNext))
                    ex->setFieldU32(
                        sfExportTicketNext,
                        std::max(
                            sequenceThere(*meta, id),
                            stpTrans->getFieldU32(sfSequence) + 1));
            }
            if (had)
                view().update(ex);
            else
                view().insert(ex);
        }
    }

    // featureExport, exporters: the tickets this account holds unused
    // there, its Sequence there, and whether its refill is still out
    if (ex && isExporter(*ex))
    {
        auto tickets = ExportTickets::load(*ex);
        std::uint32_t const before = (*ex)[~sfExportSequence].value_or(0);
        std::uint32_t sequence = std::max(before, sequenceThere(*meta, id));
        if (ticket)
            tickets.remove(*ticket);
        // the automatic TicketCreate that was out came back, whether it
        // made its tickets or not: by its ticket, or (the backstop of an
        // empty pool) by the Sequence it was sent with
        if ((*ex)[~sfExportTicketPending] ==
            ticket.value_or(stpTrans->getFieldU32(sfSequence)))
            ex->makeFieldAbsent(sfExportTicketPending);
        // A backstop that is out with a Sequence the account has since
        // moved past there (whoever holds its keys transacted for it) can
        // never apply, so it never comes back: it is not out any more
        // either. Left standing it would hold every ticketed refill back
        // until the pool had run dry again. (Only the backstop is out by
        // the Sequence last recorded: every ticket is below it.)
        else if (
            before != 0 && sequence > before &&
            (*ex)[~sfExportTicketPending] == before)
            ex->makeFieldAbsent(sfExportTicketPending);
        if (stpTrans->getTxnType() == ttTICKET_CREATE &&
            isTesSuccess(meta->getFieldU8(sfTransactionResult)))
        {
            // the tickets it made, from the Ticket entries it created
            std::uint32_t lo = 0, hi = 0;
            if (meta->isFieldPresent(sfAffectedNodes))
                for (auto const& n : meta->getFieldArray(sfAffectedNodes))
                {
                    if (n.getFName() != sfCreatedNode ||
                        n[~sfLedgerEntryType] !=
                            static_cast<std::uint16_t>(ltTICKET) ||
                        !n.isFieldPresent(sfNewFields))
                        continue;
                    auto const& f =
                        n.peekAtField(sfNewFields).downcast<STObject>();
                    if (auto const t = f[~sfTicketSequence])
                    {
                        lo = lo == 0 ? *t : std::min(lo, *t);
                        hi = std::max(hi, *t);
                    }
                }
            auto const next = (*ex)[~sfExportTicketNext].value_or(0);
            if (lo != 0 && hi >= next)
            {
                // never below the high-water mark: a replay of an older
                // TicketCreate must not revive consumed tickets
                lo = std::max(lo, next);
                // One TicketCreate makes at most 250 tickets, all in a row.
                // A wider span is not what that transaction did, so nothing
                // of it is pooled: the pool is stored a range of 255 at a
                // time, and a span of the whole number space would make
                // this entry millions of ranges long. The watermark below
                // still moves, so it is not imported again.
                if (hi - lo < 256)
                {
                    tickets.add(lo, hi - lo + 1);
                    // not one an export is already in flight on: a ticket
                    // is never both pooled and shadowed (ValidExportTickets)
                    for (std::uint32_t t = lo;; ++t)
                    {
                        if (view().exists(keylet::shadowTicket(id, net, t)))
                            tickets.remove(t);
                        if (t == hi)
                            break;
                    }
                }
                ex->setFieldU32(sfExportTicketNext, hi + 1);
                // tickets are taken from the sequence there, so it is past
                // the last one made (a lower bound, should the metadata
                // not carry the account root)
                sequence = std::max(sequence, hi + 1);
            }
        }
        tickets.store(*ex);
        if (sequence != 0)
            ex->setFieldU32(sfExportSequence, sequence);
        // its balance there, as of the latest transaction of its own seen
        // (by ledger, then index): what relays hold an unfunded export on
        if (auto const root = accountThere(*meta, id); root &&
            root->isFieldPresent(sfBalance) &&
            root->getFieldAmount(sfBalance).native())
        {
            auto const at = positionThere(*xpop, *meta);
            if (std::pair{
                    (*ex)[~sfLedgerSequence].value_or(0),
                    (*ex)[~sfTransactionIndex].value_or(0)} <= at)
            {
                ex->setFieldAmount(sfBalance, root->getFieldAmount(sfBalance));
                ex->setFieldU32(sfLedgerSequence, at.first);
                ex->setFieldU32(sfTransactionIndex, at.second);
            }
        }
        if (notOurs)
        {
            if (auto const ter = setExporter(view(), ex, false);
                !isTesSuccess(ter))
                return ter;
        }
        view().update(ex);
    }

    if (create)
    {
        view().insert(sle);
        if (sleFees)
            view().update(sleFees);
    }
    else
        view().update(sle);

    // each export comes back at most once: its shadow ticket goes, and its
    // hook is called back. A pooled ticket spent there by something else
    // (preclaim) has no shadow ticket and calls nothing back.
    bool cameBack = false;
    if (ticket)
    {
        auto const k = keylet::shadowTicket(id, net, *ticket);
        if (auto const st = view().peek(k))
        {
            if (!view().dirRemove(
                    keylet::ownerDir(id), (*st)[sfOwnerNode], k, false))
                return tefBAD_LEDGER;
            // The exporting hook's callback, deferred until now. Only the
            // export itself coming back applied is the export having run;
            // it is told from anything else that used the ticket by its id
            // without signatures (every quorum of signatures has a
            // different signed id). Included there but ended in a tec, it
            // did nothing but burn its fee, and whoever can bring that
            // about there (drain the account, close the destination to it)
            // must not get the hook a success. Anything else means it
            // never will run: what == 1. otxn_id is the ttEXPORT;
            // xpop_slot() what used the ticket.
            if (st->isFieldPresent(sfEmitHookHash))
                callback_ = HookCallback{
                    id,
                    (*st)[sfEmitHookHash],
                    exportUnsignedID(*stpTrans) ==
                                st->getFieldH256(sfTransactionHash) &&
                            isTesSuccess(meta->getFieldU8(sfTransactionResult))
                        ? 2u
                        : 1u,
                    (*st)[~sfExportTxnID].value_or(uint256{})};
            view().erase(st);
            adjustOwnerCount(view(), sle, -1, ctx_.journal);
            // it came back, so it is no longer one to expire
            if (ex && untrackExpiry(*ex, k.key))
                view().update(ex);
            cameBack = true;
        }
    }

    // a sync import runs the account's hooks only as a collect call, after
    // apply, paid by the account (lsfTshCollect + hsfCOLLECT)
    if (update && !cameBack)
        originatorAsWeakTSH_ = true;

    //
    // Handle any key imports, but only if a tes code
    // these functions update the sle on their own
    // (never for an exporter update: only an Import the account signed may
    // change its keys here, or the UNL's keys could take the account)
    //
    if (*kind == ImportKind::SignedXrplTx &&
        isTesSuccess(meta->getFieldU8(sfTransactionResult)))
    {
        auto const tt = stpTrans->getTxnType();
        if (tt == ttSIGNER_LIST_SET &&
            !(view().rules().enabled(featureExport) &&
              stpTrans->isFieldPresent(sfSignerEntries) &&
              listsExportKey(view(), stpTrans->getFieldArray(sfSignerEntries))))
            doSignerList(sle, *stpTrans);
        else if (tt == ttREGULAR_KEY_SET)
            doRegularKey(sle, *stpTrans);
    }

    // update the ledger header
    STAmount added = create ? finalBal : finalBal - startBal;
    ctx_.rawView().rawDestroyXRP(-added.xrp());

    return tesSUCCESS;
}

XRPAmount
Import::calculateBaseFee(ReadView const& view, STTx const& tx)
{
    if (!view.exists(keylet::account(tx.getAccountID(sfAccount))) &&
        !tx.isFieldPresent(sfIssuer))
        return XRPAmount{0};

    // an export coming back was paid for by the export
    if (isExporterUpdate(view.rules(), tx))
        return XRPAmount{0};

    return Transactor::calculateBaseFee(view, tx);
}

}  // namespace ripple
