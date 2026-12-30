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

#include <xrpl/basics/Log.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/contract.h>
#include <xrpl/basics/safe_cast.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/STAccount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/jss.h>
#include <boost/format.hpp>

#include <array>
#include <memory>
#include <type_traits>
#include <utility>

namespace ripple {

static auto
getTxFormat(TxType type)
{
    auto format = TxFormats::getInstance().findByType(type);

    if (format == nullptr)
    {
        Throw<std::runtime_error>(
            "Invalid transaction type " +
            std::to_string(safe_cast<std::underlying_type_t<TxType>>(type)));
    }

    return format;
}

STTx::STTx(STObject&& object) : STObject(std::move(object))
{
    tx_type_ = safe_cast<TxType>(getFieldU16(sfTransactionType));
    applyTemplate(getTxFormat(tx_type_)->getSOTemplate());  //  may throw
    tid_ = getHash(HashPrefix::transactionID);
}

STTx::STTx(SerialIter& sit) : STObject(sfTransaction)
{
    int length = sit.getBytesLeft();

    if ((length < txMinSizeBytes) || (length > txMaxSizeBytes))
        Throw<std::runtime_error>("Transaction length invalid");

    if (set(sit))
        Throw<std::runtime_error>("Transaction contains an object terminator");

    tx_type_ = safe_cast<TxType>(getFieldU16(sfTransactionType));

    applyTemplate(getTxFormat(tx_type_)->getSOTemplate());  // May throw
    tid_ = getHash(HashPrefix::transactionID);
}

STTx::STTx(TxType type, std::function<void(STObject&)> assembler)
    : STObject(sfTransaction)
{
    auto format = getTxFormat(type);

    set(format->getSOTemplate());
    setFieldU16(sfTransactionType, format->getType());

    assembler(*this);

    tx_type_ = safe_cast<TxType>(getFieldU16(sfTransactionType));

    if (tx_type_ != type)
        LogicError("Transaction type was mutated during assembly");

    tid_ = getHash(HashPrefix::transactionID);
}

STBase*
STTx::copy(std::size_t n, void* buf) const
{
    return emplace(n, buf, *this);
}

STBase*
STTx::move(std::size_t n, void* buf)
{
    return emplace(n, buf, std::move(*this));
}

// STObject functions.
SerializedTypeID
STTx::getSType() const
{
    return STI_TRANSACTION;
}

std::string
STTx::getFullText() const
{
    std::string ret = "\"";
    ret += to_string(getTransactionID());
    ret += "\" = {";
    ret += STObject::getFullText();
    ret += "}";
    return ret;
}

boost::container::flat_set<AccountID>
STTx::getMentionedAccounts() const
{
    boost::container::flat_set<AccountID> list;

    for (auto const& it : *this)
    {
        if (auto sacc = dynamic_cast<STAccount const*>(&it))
        {
            XRPL_ASSERT(
                !sacc->isDefault(),
                "ripple::STTx::getMentionedAccounts : account is set");
            if (!sacc->isDefault())
                list.insert(sacc->value());
        }
        else if (auto samt = dynamic_cast<STAmount const*>(&it))
        {
            auto const& issuer = samt->getIssuer();
            if (!isXRP(issuer))
                list.insert(issuer);
        }
    }

    return list;
}

static Blob
getSigningData(STTx const& that)
{
    Serializer s;
    s.add32(HashPrefix::txSign);
    that.addWithoutSigningFields(s);
    return s.getData();
}

uint256
STTx::getSigningHash() const
{
    return STObject::getSigningHash(HashPrefix::txSign);
}

Blob
STTx::getSignature() const
{
    try
    {
        return getFieldVL(sfTxnSignature);
    }
    catch (std::exception const&)
    {
        return Blob();
    }
}

SeqProxy
STTx::getSeqProxy() const
{
    std::uint32_t const seq{getFieldU32(sfSequence)};
    if (seq != 0)
        return SeqProxy::sequence(seq);

    std::optional<std::uint32_t> const ticketSeq{operator[](~sfTicketSequence)};
    if (!ticketSeq)
        // No TicketSequence specified.  Return the Sequence, whatever it is.
        return SeqProxy::sequence(seq);

    return SeqProxy{SeqProxy::ticket, *ticketSeq};
}

bool
STTx::isTimeSequenced() const
{
    return isFieldPresent(sfTime) && getFieldU32(sfSequence) == 0 &&
        !isFieldPresent(sfTicketSequence);
}

void
STTx::sign(PublicKey const& publicKey, SecretKey const& secretKey)
{
    auto const data = getSigningData(*this);

    auto const sig = ripple::sign(publicKey, secretKey, makeSlice(data));

    setFieldVL(sfTxnSignature, sig);
    tid_ = getHash(HashPrefix::transactionID);
}

bool
STTx::signPQ(pq::KeyType type, pq::SecretSeed const& secret)
{
    auto const data = getSigningData(*this);
    auto const classical = getFieldVL(sfTxnSignature);
    auto const message = pq::signingData(makeSlice(data), makeSlice(classical));

    auto const sig = pq::sign(type, secret, makeSlice(message));
    if (!sig)
        return false;

    // L | R
    setFieldVL(sfTxnSignature, pq::join(makeSlice(classical), makeSlice(*sig)));
    tid_ = getHash(HashPrefix::transactionID);
    return true;
}

Expected<void, std::string>
STTx::checkSign(
    RequireFullyCanonicalSig requireCanonicalSig,
    Rules const& rules) const
{
    // sfJsonTxDelta is a non-signing field, so the binary signing hash does
    // not cover it: a binary signature stays valid with any delta appended.
    // Were that accepted, anyone relaying a binary-signed transaction could
    // mint as many new transaction ids for it as there are deltas. A delta
    // means the signature is over the JSON preimage, which jsontx_verify
    // checks; a binary signature never authorises one.
    if (isFieldPresent(sfJsonTxDelta))
        return Unexpected("Binary signature cannot authorise a JsonTx.");

    try
    {
        // Determine whether we're single- or multi-signing by looking
        // at the SigningPubKey.  If it's empty we must be
        // multi-signing.  Otherwise we're single-signing.
        Blob const& signingPubKey = getFieldVL(sfSigningPubKey);
        auto const classical = signingPubKey.empty()
            ? checkMultiSign(requireCanonicalSig, rules)
            : checkSingleSign(requireCanonicalSig, rules);
        if (!classical)
            return classical;

        // featurePQSignatures: whatever the transaction proves by itself
        // about its post-quantum signatures. Anything that needs a ledger
        // is checked by the callers that have one.
        return checkPQSign(rules);
    }
    catch (std::exception const&)
    {
    }
    return Unexpected("Internal signature check failure.");
}

/** featurePQSignatures. One signing slot (the transaction itself, or one
    entry of sfSigners) taken apart: the classical key and signature, and
    whatever post-quantum key and signature are appended to them. The slices
    point into the two blobs, which the caller keeps alive. */
struct PQSlot
{
    Slice classicalKey;
    Slice pqKey;  // empty unless the slot carries (and so binds) its key
    Slice classicalSig;
    Slice pqSig;  // empty unless the slot is signed LR
};

/** std::nullopt if the slot's sfSigningPubKey is not a classical key, alone
    or with a post-quantum key appended. Such a slot has no post-quantum part
    to speak of, and the classical check refuses it. */
static std::optional<PQSlot>
parsePQSlot(Blob const& signingPubKey, Blob const& signature)
{
    auto const key = pq::splitSigningKey(makeSlice(signingPubKey));
    if (!key)
        return std::nullopt;
    auto const type = publicKeyType(key->classical);
    if (!type)
        return std::nullopt;  // LCOV_EXCL_LINE: splitSigningKey checked
    auto const sig = pq::splitSignature(*type, makeSlice(signature));
    return PQSlot{key->classical, key->pq, sig.classical, sig.pq};
}

/** featurePQSignatures. sfSigners is not a signing field, so nothing a
    signer puts in its own entry is covered by anybody's signature. Today
    that is harmless: an entry holds a key and a signature that verifies
    under it. A post-quantum key appended to the entry's sfSigningPubKey is
    different. It is a request to bind that key to the signer's classical
    key, so it must be authorised by that classical key: a signer that
    carries its post-quantum key signs over it. The key is appended to the
    data the signer's classical key signs (and therefore to what its
    post-quantum key signs too).

    Without this, anyone relaying the transaction could append a key of
    their own to another signer's entry and have it bound.

    (A single-signed transaction needs no such rule: its sfSigningPubKey is
    a signing field.) */
static void
addCarriedPQKey(Slice const& pqKey, Serializer& s)
{
    if (!pqKey.empty())
        s.addRaw(pqKey);
}

bool
STTx::usesPQSignatures() const
{
    auto uses = [](STObject const& slot) {
        if (!slot.isFieldPresent(sfSigningPubKey) ||
            !slot.isFieldPresent(sfTxnSignature))
            return false;
        Blob const spk = slot.getFieldVL(sfSigningPubKey);
        Blob const sig = slot.getFieldVL(sfTxnSignature);
        auto const parts = parsePQSlot(spk, sig);
        return parts && (!parts->pqKey.empty() || !parts->pqSig.empty());
    };
    if (uses(*this))
        return true;
    if (isFieldPresent(sfSigners))
        for (auto const& signer : getFieldArray(sfSigners))
            if (uses(signer))
                return true;
    return false;
}

std::vector<std::pair<AccountID, Blob>>
STTx::inlinePQKeys() const
{
    std::vector<std::pair<AccountID, Blob>> keys;
    auto consider = [&keys](STObject const& slot) {
        if (!slot.isFieldPresent(sfSigningPubKey))
            return;
        Blob const spk = slot.getFieldVL(sfSigningPubKey);
        auto const parts = pq::splitSigningKey(makeSlice(spk));
        if (!parts || parts->pq.empty())
            return;
        auto const id = calcAccountID(PublicKey(parts->classical));
        for (auto const& seen : keys)
            if (seen.first == id)
                return;
        keys.emplace_back(
            id, Blob(parts->pq.data(), parts->pq.data() + parts->pq.size()));
    };
    consider(*this);
    if (isFieldPresent(sfSigners))
        for (auto const& signer : getFieldArray(sfSigners))
            consider(signer);
    return keys;
}

Expected<void, std::string>
STTx::checkPQSign(Rules const& rules, PQKeySource const* source, PQCheck mode)
    const
{
    try
    {
        // Without the amendment nothing is split: a field of the two-part
        // form is simply a bad key or a bad signature, and the classical
        // check has said so.
        if (!rules.enabled(featurePQSignatures))
            return {};

        // wildcard network gets a free pass on all signatures
        if (isFieldPresent(sfNetworkID) && getFieldU32(sfNetworkID) == 65535)
            return {};

        // One classical key can sign in several slots (as the regular key
        // of several signers). It has one post-quantum key all the same.
        std::vector<std::pair<AccountID, Blob>> carried;

        // `classicalData` is called only if a signature must be verified.
        // It is given the slot's post-quantum key (empty if none carried).
        auto checkSlot =
            [&](STObject const& slot,
                bool canBeLR,
                std::function<Blob(Slice const&)> const& classicalData)
            -> std::optional<std::string> {
            Blob const spk = slot.getFieldVL(sfSigningPubKey);
            Blob const signature = slot.getFieldVL(sfTxnSignature);

            auto const parts = parsePQSlot(spk, signature);
            if (!parts)
                // Not a classical key. The classical check refuses it.
                return std::nullopt;

            bool const hasKey = !parts->pqKey.empty();
            bool const hasSig = !parts->pqSig.empty();

            if (!canBeLR && (hasKey || hasSig))
                return std::string(
                    "A post-quantum signature is not allowed here.");

            if (hasKey && !hasSig)
                return std::string(
                    "A post-quantum key without a post-quantum signature.");

            auto const id = calcAccountID(PublicKey(parts->classicalKey));

            if (hasKey)
            {
                bool seenBefore = false;
                for (auto const& seen : carried)
                {
                    if (seen.first != id)
                        continue;
                    if (makeSlice(seen.second) != parts->pqKey)
                        return std::string(
                            "Conflicting post-quantum keys for one signing "
                            "key.");
                    seenBefore = true;
                }
                if (!seenBefore)
                    carried.emplace_back(
                        id,
                        Blob(
                            parts->pqKey.data(),
                            parts->pqKey.data() + parts->pqKey.size()));
            }

            std::optional<uint256> const bound =
                (source && source->bound) ? source->bound(id) : std::nullopt;

            if (bound)
            {
                if (!hasSig)
                    return std::string(
                        "This signing key requires a post-quantum "
                        "signature.");
                if (hasKey && pq::keyHash(parts->pqKey) != *bound)
                    return std::string(
                        "The post-quantum key differs from the key bound to "
                        "this signing key.");
            }
            else if (!hasKey)
            {
                if (hasSig && source)
                    return std::string(
                        "No post-quantum key is bound to this signing key.");

                // Classical only, or a signature whose key only a ledger
                // can supply and no ledger was given.
                return std::nullopt;
            }

            bool const cheap = mode == PQCheck::cheap;

            // A key that is not bound has to be expanded before it can
            // verify anything. That is not cheap.
            if (cheap && !bound)
                return std::nullopt;

            Blob const classical = classicalData(parts->pqKey);
            Blob const message =
                pq::signingData(makeSlice(classical), parts->classicalSig);

            if (!bound)
            {
                // Not bound: the slot carries its key, and proves itself.
                if (!pq::verify(parts->pqKey, makeSlice(message), parts->pqSig))
                    return std::string("Invalid post-quantum signature.");
                return std::nullopt;
            }

            // Bound: verify against the key the ledger names. It is asked
            // for only if it is not in memory, and a slot that carries the
            // key (shown above to be that key) saves the asking. A cheap
            // check does not ask.
            pq::KeyLoader load;
            if (!cheap)
                load = [&]() -> pq::ExpandedKey {
                    if (hasKey)
                        return pq::expand(parts->pqKey);
                    if (source->load)
                        return source->load(id, *bound);
                    return nullptr;
                };
            // Asked about the key that was used, wherever it came from. A
            // slot that carries its key is checked against the copy in
            // memory all the same, when there is one, and that copy may be
            // the source's (a page of its file): the carried key is only
            // what a retry is loaded from.
            pq::KeyRecheck intact;
            if (!cheap && source->intact)
                intact = [&](pq::ExpandedKey const& used) {
                    return source->intact(id, *bound, used);
                };

            auto const verdict = pq::verifyByHash(
                *bound, makeSlice(message), parts->pqSig, load, intact);
            if (verdict == pq::Verdict::unavailable)
            {
                if (cheap)
                    return std::nullopt;
                return std::string(
                    "The bound post-quantum key could not be loaded.");
            }
            if (verdict != pq::Verdict::good)
                return std::string("Invalid post-quantum signature.");
            return std::nullopt;
        };

        Blob const& signingPubKey = getFieldVL(sfSigningPubKey);
        if (!signingPubKey.empty())
        {
            // Single-signed. A JsonTx is signed over a plaintext preimage
            // by a different rule and stays classical, so a bound key
            // cannot sign one.
            bool const canBeLR = !isFieldPresent(sfJsonTxDelta);
            if (auto const err =
                    checkSlot(*this, canBeLR, [this](Slice const&) {
                        // sfSigningPubKey is a signing field: a carried key is
                        // already part of this.
                        return getSigningData(*this);
                    }))
                return Unexpected(*err);
            return {};
        }

        // Multi-signed (or unsigned by design: emitted, manifest-authorised).
        if (!isFieldPresent(sfSigners))
            return {};

        Serializer const dataStart{startMultiSigningData(*this)};
        for (auto const& signer : getFieldArray(sfSigners))
        {
            auto const accountID = signer.getAccountID(sfAccount);
            if (auto const err =
                    checkSlot(signer, true, [&](Slice const& pqKey) {
                        Serializer s = dataStart;
                        finishMultiSigningData(accountID, s);
                        addCarriedPQKey(pqKey, s);
                        return s.getData();
                    }))
                return Unexpected(
                    *err + std::string(" Account ") + toBase58(accountID) +
                    ".");
        }
        return {};
    }
    catch (std::exception const&)
    {
    }
    return Unexpected("Internal post-quantum signature check failure.");
}

Json::Value
STTx::getJson(JsonOptions options) const
{
    Json::Value ret = STObject::getJson(JsonOptions::none);
    if (!(options & JsonOptions::disable_API_prior_V2))
        ret[jss::hash] = to_string(getTransactionID());
    return ret;
}

Json::Value
STTx::getJson(JsonOptions options, bool binary) const
{
    bool const V1 = !(options & JsonOptions::disable_API_prior_V2);

    if (binary)
    {
        Serializer s = STObject::getSerializer();
        std::string const dataBin = strHex(s.peekData());

        if (V1)
        {
            Json::Value ret(Json::objectValue);
            ret[jss::tx] = dataBin;
            ret[jss::hash] = to_string(getTransactionID());
            return ret;
        }
        else
            return Json::Value{dataBin};
    }

    Json::Value ret = STObject::getJson(JsonOptions::none);
    if (V1)
        ret[jss::hash] = to_string(getTransactionID());

    return ret;
}

std::string const&
STTx::getMetaSQLInsertReplaceHeader()
{
    static std::string const sql =
        "INSERT OR REPLACE INTO Transactions "
        "(TransID, TransType, FromAcct, FromSeq, LedgerSeq, Status, RawTxn, "
        "TxnMeta)"
        " VALUES ";

    return sql;
}

std::string
STTx::getMetaSQL(std::uint32_t inLedger, std::string const& escapedMetaData)
    const
{
    Serializer s;
    add(s);
    return getMetaSQL(s, inLedger, txnSqlValidated, escapedMetaData);
}

// VFALCO This could be a free function elsewhere
std::string
STTx::getMetaSQL(
    Serializer rawTxn,
    std::uint32_t inLedger,
    char status,
    std::string const& escapedMetaData) const
{
    static boost::format bfTrans(
        "('%s', '%s', '%s', '%d', '%d', '%c', %s, %s)");
    std::string rTxn = sqlBlobLiteral(rawTxn.peekData());

    auto format = TxFormats::getInstance().findByType(tx_type_);
    XRPL_ASSERT(format, "ripple::STTx::getMetaSQL : non-null type format");

    return str(
        boost::format(bfTrans) % to_string(getTransactionID()) %
        format->getName() % toBase58(getAccountID(sfAccount)) %
        getFieldU32(sfSequence) % inLedger % status % rTxn % escapedMetaData);
}

Expected<void, std::string>
STTx::checkSingleSign(
    RequireFullyCanonicalSig requireCanonicalSig,
    Rules const& rules) const
{
    // We don't allow both a non-empty sfSigningPubKey and an sfSigners.
    // That would allow the transaction to be signed two ways.  So if both
    // fields are present the signature is invalid.
    if (isFieldPresent(sfSigners))
        return Unexpected("Cannot both single- and multi-sign.");

    // wildcard network gets a free pass on all signatures
    bool const isWildcardNetwork =
        isFieldPresent(sfNetworkID) && getFieldU32(sfNetworkID) == 65535;

    bool validSig = false;
    try
    {
        bool const fullyCanonical = (getFlags() & tfFullyCanonicalSig) ||
            (requireCanonicalSig == RequireFullyCanonicalSig::yes);

        auto const spk = getFieldVL(sfSigningPubKey);
        Blob const signature = getFieldVL(sfTxnSignature);

        // featurePQSignatures: the classical key is the left part of the
        // field, and the classical signature the left part of its field.
        // Without the amendment both are the whole field, as before.
        bool const pqEnabled = rules.enabled(featurePQSignatures);
        Slice const key = pq::classicalSigningKey(pqEnabled, makeSlice(spk));

        if (auto const type = publicKeyType(key))
        {
            Slice const sig = pqEnabled
                ? pq::splitSignature(*type, makeSlice(signature)).classical
                : makeSlice(signature);
            Blob const data = getSigningData(*this);

            validSig = isWildcardNetwork ||
                verify(PublicKey(key), makeSlice(data), sig, fullyCanonical);
        }
    }
    catch (std::exception const&)
    {
        // Assume it was a signature failure.
        validSig = false;
    }
    if (validSig == false)
        return Unexpected("Invalid signature.");
    // Signature was verified.
    return {};
}

Expected<void, std::string>
STTx::checkMultiSign(
    RequireFullyCanonicalSig requireCanonicalSig,
    Rules const& rules) const
{
    // Make sure the MultiSigners are present.  Otherwise they are not
    // attempting multi-signing and we just have a bad SigningPubKey.
    if (!isFieldPresent(sfSigners))
        return Unexpected("Empty SigningPubKey.");

    bool const pqEnabled = rules.enabled(featurePQSignatures);

    // We don't allow both an sfSigners and an sfTxnSignature.  Both fields
    // being present would indicate that the transaction is signed both ways.
    if (isFieldPresent(sfTxnSignature))
        return Unexpected("Cannot both single- and multi-sign.");

    STArray const& signers{getFieldArray(sfSigners)};

    // There are well known bounds that the number of signers must be within.
    if (signers.size() < minMultiSigners ||
        signers.size() > maxMultiSigners(&rules))
        return Unexpected("Invalid Signers array size.");

    // We can ease the computational load inside the loop a bit by
    // pre-constructing part of the data that we hash.  Fill a Serializer
    // with the stuff that stays constant from signature to signature.
    Serializer const dataStart{startMultiSigningData(*this)};

    // We also use the sfAccount field inside the loop.  Get it once.
    auto const txnAccountID = getAccountID(sfAccount);

    // Determine whether signatures must be full canonical.
    bool const fullyCanonical = (getFlags() & tfFullyCanonicalSig) ||
        (requireCanonicalSig == RequireFullyCanonicalSig::yes);

    // Signers must be in sorted order by AccountID.
    AccountID lastAccountID(beast::zero);

    bool const isWildcardNetwork =
        isFieldPresent(sfNetworkID) && getFieldU32(sfNetworkID) == 65535;

    for (auto const& signer : signers)
    {
        auto const accountID = signer.getAccountID(sfAccount);

        // The account owner may not multisign for themselves.
        if (accountID == txnAccountID)
            return Unexpected("Invalid multisigner.");

        // No duplicate signers allowed.
        if (lastAccountID == accountID)
            return Unexpected("Duplicate Signers not allowed.");

        // Accounts must be in order by account ID.  No duplicates allowed.
        if (lastAccountID > accountID)
            return Unexpected("Unsorted Signers array.");

        // The next signature must be greater than this one.
        lastAccountID = accountID;

        // Verify the signature.
        bool validSig = false;
        try
        {
            Serializer s = dataStart;
            finishMultiSigningData(accountID, s);

            auto spk = signer.getFieldVL(sfSigningPubKey);
            Blob const signature = signer.getFieldVL(sfTxnSignature);

            // featurePQSignatures: left parts, as in checkSingleSign; and a
            // signer that carries its post-quantum key signs over it.
            Slice key = makeSlice(spk);
            if (pqEnabled)
            {
                if (auto const parts = pq::splitSigningKey(key))
                {
                    key = parts->classical;
                    addCarriedPQKey(parts->pq, s);
                }
            }

            if (auto const type = publicKeyType(key))
            {
                Slice const sig = pqEnabled
                    ? pq::splitSignature(*type, makeSlice(signature)).classical
                    : makeSlice(signature);

                // wildcard network gets a free pass
                validSig = isWildcardNetwork ||
                    verify(PublicKey(key), s.slice(), sig, fullyCanonical);
            }
        }
        catch (std::exception const&)
        {
            // We assume any problem lies with the signature.
            validSig = false;
        }
        if (!validSig)
            return Unexpected(
                std::string("Invalid signature on account ") +
                toBase58(accountID) + ".");
    }
    // All signatures verified.
    return {};
}

//------------------------------------------------------------------------------

static bool
isMemoOkay(STObject const& st, std::string& reason)
{
    auto const maxKey = maxHookParameterKeySize;
    auto const maxVal = maxHookParameterValueSize;

    // piggyback otxn hookparameter checking here
    if (st.isFieldPresent(sfHookParameters))
    {
        auto const& params = st.getFieldArray(sfHookParameters);
        if (params.size() > 16)
        {
            reason = "hookParameter count must be less than 17.";
            return false;
        }

        for (auto const& param : params)
        {
            auto paramObj = dynamic_cast<STObject const*>(&param);

            if (!paramObj || (paramObj->getFName() != sfHookParameter))
            {
                reason =
                    "A HookParameters array may contain only HookParameter "
                    "objects.";
                return false;
            }

            if (!paramObj->isFieldPresent(sfHookParameterName) ||
                paramObj->getFieldVL(sfHookParameterName).size() > maxKey)
            {
                reason = "HookParameterName cannot exceed 32 bytes.";
                return false;
            }

            if (!paramObj->isFieldPresent(sfHookParameterValue) ||
                paramObj->getFieldVL(sfHookParameterValue).size() > maxVal)
            {
                reason = "HookParameterValue cannot exceed 256 bytes.";
                return false;
            }
        }
    }

    if (!st.isFieldPresent(sfMemos))
        return true;

    auto const& memos = st.getFieldArray(sfMemos);

    // The number 2048 is a preallocation hint, not a hard limit
    // to avoid allocate/copy/free's
    Serializer s(2048);
    memos.add(s);

    // FIXME move the memo limit into a config tunable
    if (s.getDataLength() > 1024)
    {
        reason = "The memo exceeds the maximum allowed size.";
        return false;
    }

    for (auto const& memo : memos)
    {
        auto memoObj = dynamic_cast<STObject const*>(&memo);

        if (!memoObj || (memoObj->getFName() != sfMemo))
        {
            reason = "A memo array may contain only Memo objects.";
            return false;
        }

        for (auto const& memoElement : *memoObj)
        {
            auto const& name = memoElement.getFName();

            if (name != sfMemoType && name != sfMemoData &&
                name != sfMemoFormat)
            {
                reason =
                    "A memo may contain only MemoType, MemoData or "
                    "MemoFormat fields.";
                return false;
            }

            // The raw data is stored as hex-octets, which we want to decode.
            auto optData = strUnHex(memoElement.getText());

            if (!optData)
            {
                reason =
                    "The MemoType, MemoData and MemoFormat fields may "
                    "only contain hex-encoded data.";
                return false;
            }

            if (name == sfMemoData)
                continue;

            // The only allowed characters for MemoType and MemoFormat are the
            // characters allowed in URLs per RFC 3986: alphanumerics and the
            // following symbols: -._~:/?#[]@!$&'()*+,;=%
            static constexpr std::array<char, 256> const allowedSymbols = []() {
                std::array<char, 256> a{};

                std::string_view symbols(
                    "0123456789"
                    "-._~:/?#[]@!$&'()*+,;=%"
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                    "abcdefghijklmnopqrstuvwxyz");

                for (char c : symbols)
                    a[c] = 1;
                return a;
            }();

            for (auto c : *optData)
            {
                if (!allowedSymbols[c])
                {
                    reason =
                        "The MemoType and MemoFormat fields may only "
                        "contain characters that are allowed in URLs "
                        "under RFC 3986.";
                    return false;
                }
            }
        }
    }

    return true;
}

// Ensure all account fields are 160-bits
static bool
isAccountFieldOkay(STObject const& st)
{
    for (int i = 0; i < st.getCount(); ++i)
    {
        auto t = dynamic_cast<STAccount const*>(st.peekAtPIndex(i));
        if (t && t->isDefault())
            return false;
    }

    return true;
}

static bool
invalidMPTAmountInTx(STObject const& tx)
{
    auto const txType = tx[~sfTransactionType];
    if (!txType)
        return false;
    if (auto const* item =
            TxFormats::getInstance().findByType(safe_cast<TxType>(*txType)))
    {
        for (auto const& e : item->getSOTemplate())
        {
            if (tx.isFieldPresent(e.sField()) && e.supportMPT() != soeMPTNone)
            {
                auto const& field = tx.peekAtField(e.sField());
                if ((field.getSType() == STI_AMOUNT &&
                     static_cast<STAmount const&>(field).holds<MPTIssue>()) ||
                    (field.getSType() == STI_ISSUE &&
                     static_cast<STIssue const&>(field).holds<MPTIssue>()))
                {
                    if (e.supportMPT() != soeMPTSupported)
                        return true;
                }
                if (field.getSType() == STI_ARRAY)
                {
                    auto const& array = static_cast<STArray const&>(field);
                    for (auto const& item : array)
                    {
                        // For ttRemit
                        if (item.getFName() != sfAmountEntry)
                            continue;
                        auto const& amount = item.getFieldAmount(sfAmount);
                        if (amount.holds<MPTIssue>())
                        {
                            if (e.supportMPT() != soeMPTSupported)
                                return true;
                        }
                    }
                }
            }
        }
    }
    return false;
}

bool
roundTripsSerialization(STObject const& st)
{
    try
    {
        Serializer s1;
        st.add(s1);
        SerialIter sit1(s1.slice());
        STTx const rt{sit1};
        Serializer s2;
        rt.add(s2);
        return s1.peekData() == s2.peekData();
    }
    catch (std::exception const&)
    {
        return false;
    }
}

bool
passesLocalChecks(STObject const& st, std::string& reason)
{
    if (!isMemoOkay(st, reason))
        return false;

    if (!isAccountFieldOkay(st))
    {
        reason = "An account field is invalid.";
        return false;
    }

    if (isPseudoTx(st))
    {
        reason = "Cannot submit pseudo transactions.";
        return false;
    }

    if (invalidMPTAmountInTx(st))
    {
        reason = "Amount can not be MPT.";
        return false;
    }

    // Local policy only (checkValidity maps this to SigGoodOnly, which
    // preflight2 accepts): refuse a transaction whose serialization does
    // not read back to the same bytes. Open ledgers store the canonical
    // re-serialization and re-parse it on every iteration, so one that
    // throws (e.g. an all-zero account step in Paths) breaks them.
    bool const ok = roundTripsSerialization(st);
    if (!ok)
    {
        reason = "Transaction does not round-trip its serialization.";
        return false;
    }

    return true;
}

std::shared_ptr<STTx const>
sterilize(STTx const& stx)
{
    Serializer s;
    stx.add(s);
    SerialIter sit(s.slice());
    return std::make_shared<STTx const>(std::ref(sit));
}

bool
isPseudoTx(STObject const& tx)
{
    auto t = tx[~sfTransactionType];
    if (!t)
        return false;

    auto tt = safe_cast<TxType>(*t);
    return tt == ttAMENDMENT || tt == ttFEE || tt == ttUNL_MODIFY ||
        tt == ttEMIT_FAILURE || tt == ttUNL_REPORT || tt == ttCRON ||
        tt == ttENTROPY;
}

}  // namespace ripple
