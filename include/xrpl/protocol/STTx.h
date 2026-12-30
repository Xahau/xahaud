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

#ifndef RIPPLE_PROTOCOL_STTX_H_INCLUDED
#define RIPPLE_PROTOCOL_STTX_H_INCLUDED

#include <xrpl/basics/Expected.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/TxFormats.h>
#include <boost/container/flat_set.hpp>

#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace ripple {

enum TxnSql : char {
    txnSqlNew = 'N',
    txnSqlConflict = 'C',
    txnSqlHeld = 'H',
    txnSqlValidated = 'V',
    txnSqlIncluded = 'I',
    txnSqlUnknown = 'U'
};

class STTx final : public STObject, public CountedObject<STTx>
{
    uint256 tid_;
    TxType tx_type_;

public:
    static std::size_t const minMultiSigners = 1;

    // if rules are not supplied then the largest possible value is returned
    static std::size_t
    maxMultiSigners(Rules const* rules = 0)
    {
        if (rules && !rules->enabled(featureExpandedSignerList))
            return 8;

        return 32;
    }

    STTx() = delete;
    STTx(STTx const& other) = default;
    STTx&
    operator=(STTx const& other) = delete;

    explicit STTx(SerialIter& sit);
    explicit STTx(SerialIter&& sit);
    explicit STTx(STObject&& object);

    /** Constructs a transaction.

        The returned transaction will have the specified type and
        any fields that the callback function adds to the object
        that's passed in.
    */
    STTx(TxType type, std::function<void(STObject&)> assembler);

    // STObject functions.
    SerializedTypeID
    getSType() const override;

    std::string
    getFullText() const override;

    // Outer transaction functions / signature functions.
    Blob
    getSignature() const;

    uint256
    getSigningHash() const;

    TxType
    getTxnType() const;

    Blob
    getSigningPubKey() const;

    SeqProxy
    getSeqProxy() const;

    /** True if replay protection comes from sfTime rather than a sequence.

        That is: sfTime is present, Sequence is 0 and there is no
        TicketSequence. Such a transaction neither checks nor consumes the
        account's Sequence; it must instead carry a Time strictly greater
        than the account's sfLastTxnTime, and records its Time there. Its
        SeqProxy is sequence(0), so anything that derives an object id from
        the SeqProxy must use seqID() instead.
    */
    bool
    isTimeSequenced() const;

    boost::container::flat_set<AccountID>
    getMentionedAccounts() const;

    uint256
    getTransactionID() const;

    Json::Value
    getJson(JsonOptions options) const override;

    Json::Value
    getJson(JsonOptions options, bool binary) const;

    void
    sign(PublicKey const& publicKey, SecretKey const& secretKey);

    /** Append the post-quantum signature (featurePQSignatures) to the
        classical signature that sign() has just made, turning sfTxnSignature
        from L into L | R.

        If the transaction is to bind its post-quantum key, append that key
        to sfSigningPubKey before calling sign(): it is a signing field, so
        the classical signature covers it.

        @return false if the signature could not be made. */
    [[nodiscard]] bool
    signPQ(pq::KeyType type, pq::SecretSeed const& secret);

    /** Check the signature.

        The verdict depends on `rules` as well as on the transaction: a
        field of the two-part form (featurePQSignatures) is a bad key or a
        bad signature until that amendment is enabled, and may be a good
        one afterwards. A caller that caches the verdict by transaction ID
        must not let it cross that boundary; checkValidity() refuses such a
        transaction, uncached, while the amendment is disabled.

        @return `true` if valid signature. If invalid, the error message string.
    */
    enum class RequireFullyCanonicalSig : bool { no, yes };
    Expected<void, std::string>
    checkSign(RequireFullyCanonicalSig requireCanonicalSig, Rules const& rules)
        const;

    /** Where bound post-quantum keys come from (featurePQSignatures).

        A check needs to know, for a classical signing key, whether some
        ledger binds a post-quantum key to it, and then needs that key. The
        two are separate because the first is asked for every signature and
        answered from a record of under 100 bytes, while the key is 46 KB
        and, for a key in current use, is already expanded in memory. */
    struct PQKeySource
    {
        /** The fingerprint (pq::keyHash, as stored in sfPQKeyHash) of the
            key bound to the classical key with this AccountID, or
            std::nullopt if none is bound. */
        std::function<std::optional<uint256>(AccountID const&)> bound;

        /** The key bound to that classical key, expanded, whose fingerprint
            is the second argument. Called only when the key is not in
            memory; see pq::KeyLoader for what the answer must guarantee. */
        std::function<pq::ExpandedKey(AccountID const&, uint256 const&)> load;

        /** See pq::KeyRecheck: whether the expanded key a failed
            verification used (the third argument) is still what was stored
            under that fingerprint. Optional. */
        std::function<
            bool(AccountID const&, uint256 const&, pq::ExpandedKey const&)>
            intact;
    };

    /** How far checkPQSign goes.

        `cheap` is for ingress, before the classical signature has been
        verified: everything that can be decided from the binding records
        alone, and a verification only where the expanded key is already in
        memory. That costs a few microseconds, or about a fifth of an
        Ed25519 verification, and it is enough to refuse a transaction
        whose classical signature would then not need checking at all.
        Whatever it cannot settle cheaply it leaves, and says nothing
        about; `full` settles everything. */
    enum class PQCheck { full, cheap };

    /** Check the post-quantum half of every signature on this transaction.

        A "slot" is the transaction itself when it is single-signed, or one
        entry of sfSigners. Each slot has an sfSigningPubKey, which is a
        classical key that may have a post-quantum key appended, and an
        sfTxnSignature, which is a classical signature that may have a
        post-quantum signature appended (see pq::splitSigningKey,
        pq::splitSignature).

        Without a source only what the transaction proves by itself is
        checked: a slot that carries its post-quantum key verifies against
        that key. A slot with a post-quantum signature but no key is left
        for a caller that has a ledger. checkSign() does this much on its
        own, so its result is a function of the transaction alone and may be
        cached.

        With a source every slot is settled against its ledger:
          - the classical key has a bound key: the slot must carry a
            post-quantum signature that verifies against the bound key, and
            a carried key, if any, must be that same key;
          - it has none: the slot is classical only, or carries the key and
            a signature that verifies against it (which binds the key when
            the transaction is applied).
        The answer depends on the ledger and must not be cached.

        The classical signatures are not checked here; see checkSign().

        @return `true` if acceptable. Otherwise the error message string.
    */
    Expected<void, std::string>
    checkPQSign(
        Rules const& rules,
        PQKeySource const* source = nullptr,
        PQCheck mode = PQCheck::full) const;

    /** True if any slot of this transaction has the two-part form: a
        post-quantum key appended to its sfSigningPubKey, or a post-quantum
        signature appended to its sfTxnSignature.

        This looks only at the shape of the fields and does not depend on
        whether featurePQSignatures is enabled. A transaction of this shape
        cannot be valid without the amendment. */
    bool
    usesPQSignatures() const;

    /** The post-quantum keys this transaction carries: for the transaction
        and each entry of sfSigners whose sfSigningPubKey has one appended,
        the AccountID of the slot's classical key and the key. Each
        AccountID appears once. */
    std::vector<std::pair<AccountID, Blob>>
    inlinePQKeys() const;

    // SQL Functions with metadata.
    static std::string const&
    getMetaSQLInsertReplaceHeader();

    std::string
    getMetaSQL(std::uint32_t inLedger, std::string const& escapedMetaData)
        const;

    std::string
    getMetaSQL(
        Serializer rawTxn,
        std::uint32_t inLedger,
        char status,
        std::string const& escapedMetaData) const;

private:
    Expected<void, std::string>
    checkSingleSign(
        RequireFullyCanonicalSig requireCanonicalSig,
        Rules const& rules) const;

    Expected<void, std::string>
    checkMultiSign(
        RequireFullyCanonicalSig requireCanonicalSig,
        Rules const& rules) const;

    STBase*
    copy(std::size_t n, void* buf) const override;
    STBase*
    move(std::size_t n, void* buf) override;

    friend class detail::STVar;
};

/** Whether the serialization of `st` parses back (as an STTx) to identical
    bytes. False on a mismatch or any exception. */
bool
roundTripsSerialization(STObject const& st);

bool
passesLocalChecks(STObject const& st, std::string&);

/** Sterilize a transaction.

    The transaction is serialized and then deserialized,
    ensuring that all equivalent transactions are in canonical
    form. This also ensures that program metadata such as
    the transaction's digest, are all computed.
*/
std::shared_ptr<STTx const>
sterilize(STTx const& stx);

/** Check whether a transaction is a pseudo-transaction */
bool
isPseudoTx(STObject const& tx);

inline STTx::STTx(SerialIter&& sit) : STTx(sit)
{
}

inline TxType
STTx::getTxnType() const
{
    return tx_type_;
}

inline Blob
STTx::getSigningPubKey() const
{
    return getFieldVL(sfSigningPubKey);
}

inline uint256
STTx::getTransactionID() const
{
    return tid_;
}

}  // namespace ripple

#endif
