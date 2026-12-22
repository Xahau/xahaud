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

#ifndef RIPPLE_PROTOCOL_PROTOCOL_H_INCLUDED
#define RIPPLE_PROTOCOL_PROTOCOL_H_INCLUDED

#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/partitioned_unordered_map.h>
#include <cstdint>
#include <string_view>

namespace ripple {

/** Protocol specific constants.

    This information is, implicitly, part of the protocol.

    @note Changing these values without adding code to the
          server to detect "pre-change" and "post-change"
          will result in a hard fork.

    @ingroup protocol
*/
/** Smallest legal byte size of a transaction. */
std::size_t constexpr txMinSizeBytes = 10;

/** Largest legal byte size of a transaction. */
std::size_t constexpr txMaxSizeBytes = megabytes(1);

/** The maximum number of unfunded offers to delete at once */
std::size_t constexpr unfundedOfferRemoveLimit = 1000;

/** The maximum number of expired offers to delete at once */
std::size_t constexpr expiredOfferRemoveLimit = 256;

/** The maximum number of metadata entries allowed in one transaction */
std::size_t constexpr oversizeMetaDataCap = 5200;

/** The maximum number of entries per directory page */
std::size_t constexpr dirNodeMaxEntries = 32;

/** The maximum number of pages allowed in a directory */
std::uint64_t constexpr dirNodeMaxPages = 262144;

/** The maximum number of items in an NFT page */
std::size_t constexpr dirMaxTokensPerPage = 32;

/** The maximum number of owner directory entries for account to be deletable */
std::size_t constexpr maxDeletableDirEntries = 1000;

/** The maximum number of token offers that can be canceled at once */
std::size_t constexpr maxTokenOfferCancelCount = 500;

/** The maximum number of offers in an offer directory for NFT to be burnable */
std::size_t constexpr maxDeletableTokenOfferEntries = 500;

/** The maximum token transfer fee allowed.

    Token transfer fees can range from 0% to 50% and are specified in tenths of
    a basis point; that is a value of 1000 represents a transfer fee of 1% and
    a value of 10000 represents a transfer fee of 10%.

    Note that for extremely low transfer fees values, it is possible that the
    calculated fee will be 0.
 */
std::uint16_t constexpr maxTransferFee = 50000;

/** The maximum length of a URI inside an NFT */
std::size_t constexpr maxTokenURILength = 256;

/** The maximum length of a URI inside an URIToken */
std::size_t constexpr maxURITokenURILength = 256;

/** The maximum length of a HookParameterName */
std::size_t constexpr maxHookParameterKeySize = 32;

/** The maximum length of a HookParameterValue */
std::size_t constexpr maxHookParameterValueSize = 256;

/** The maximum length of a Data element inside a DID */
std::size_t constexpr maxDIDDocumentLength = 256;

/** The maximum length of a URI inside a DID */
std::size_t constexpr maxDIDURILength = 256;

/** The maximum length of an Attestation inside a DID */
std::size_t constexpr maxDIDAttestationLength = 256;

/** The maximum length of a domain */
std::size_t constexpr maxDomainLength = 256;

/** The maximum length of an AppLoader document.

    The AppLoader holds the bootstrap document of a Progressive Web App
    served from an account. It is deliberately capped: the blob lives in a
    ledger object that carries no owner reserve at all, so the only things
    standing between it and unbounded ledger growth are this limit and the
    per-byte transaction fee below.
*/
std::size_t constexpr maxAppLoaderLength = 4096;

/** Drops of transaction fee charged per byte of AppLoader document.

    Storage is paid for through the fee rather than through an owner
    reserve, so that a loader can be published by an account sitting at its
    reserve floor. The fee is charged on every AccountSet that carries the
    field, including overwrites.
*/
std::uint64_t constexpr appLoaderFeeDropsPerByte = 1;

/** Hook state namespace of PWA allow/block list providers.

    This is deliberately not a SHA-256 digest, which is what a hook
    namespace usually is: it is the ASCII text "PWA_ALLOW_BLOCK_LIST"
    padded on the right with zeros, so that it is the same for every
    provider and can be recognised on sight.

    Key: the listed AccountID, zero padded on the left as state_set does.
    Data: the first byte decides. 0x00 blocks and any other value allows
    (providers should write 0x01). Bytes after the first are the provider's
    own, say for a reason code, and are not interpreted.

    A convention between provider hooks and the nodes reading them, not
    consensus.
*/
uint256 constexpr pwaListNamespace(std::string_view(
    "5057415F414C4C4F575F424C4F434B5F4C495354000000000000000000000000"));

/** The maximum length of a URI inside a Credential */
std::size_t constexpr maxCredentialURILength = 256;

/** The maximum length of a CredentialType inside a Credential */
std::size_t constexpr maxCredentialTypeLength = 64;

/** The maximum number of credentials can be passed in array */
std::size_t constexpr maxCredentialsArraySize = 8;

/** The maximum number of credentials can be passed in array for permissioned
 * domain */
std::size_t constexpr maxPermissionedDomainCredentialsArraySize = 10;

/** The maximum length of MPTokenMetadata */
std::size_t constexpr maxMPTokenMetadataLength = 1024;

/** The maximum amount of MPTokenIssuance */
std::uint64_t constexpr maxMPTokenAmount = 0x7FFF'FFFF'FFFF'FFFFull;

/** A ledger index. */
using LedgerIndex = std::uint32_t;

/** A transaction identifier.
    The value is computed as the hash of the
    canonicalized, serialized transaction object.
*/
using TxID = uint256;

/** The maximum number of trustlines to delete as part of AMM account
 * deletion cleanup.
 */
std::uint16_t constexpr maxDeletableAMMTrustLines = 512;

/** The maximum length of a URI inside an Oracle */
std::size_t constexpr maxOracleURI = 256;

/** The maximum length of a Provider inside an Oracle */
std::size_t constexpr maxOracleProvider = 256;

/** The maximum size of a data series array inside an Oracle */
std::size_t constexpr maxOracleDataSeries = 10;

/** The maximum length of a SymbolClass inside an Oracle */
std::size_t constexpr maxOracleSymbolClass = 16;

/** The maximum allowed time difference between lastUpdateTime and the time
    of the last closed ledger
*/
std::size_t constexpr maxLastUpdateTimeDelta = 300;

/** The maximum price scaling factor
 */
std::size_t constexpr maxPriceScale = 20;

/** The maximum percentage of outliers to trim
 */
std::size_t constexpr maxTrim = 25;

/** sfTime validity window (featureJsonTx).

    A transaction carrying sfTime (milliseconds since the ripple epoch) is
    accepted only while the parent ledger's close time lies within
    [Time - txTimeMaxFuture, Time + txTimeMaxAge]. The upper bound is the
    stand-in for LastLedgerSequence: once a validated ledger closes later
    than Time + txTimeMaxAge the transaction can never apply. The lower bound
    keeps the validity period of a signed transaction short and limits how
    far ahead of the network a fast client clock can push sfLastTxnTime.

    Both are consensus rules once featureJsonTx activates.
*/
std::uint64_t constexpr txTimeMaxAgeMs = 300'000;
std::uint64_t constexpr txTimeMaxFutureMs = 120'000;

/** Credit notes (featureCreditNote).

    A note is a JsonTx document the issuer signs blind, possibly offline,
    that entitles whoever bears it to Amount from the issuer's account
    between its IssueTime and its Expiration. The cap on its text keeps a
    NoteClaim small and the parser's work bounded; the cap on its life
    bounds both how long a lost note stays live and how far an issuer's
    sfLastNoteTime can be pushed ahead by one of their own notes.

    Both are consensus rules once featureCreditNote activates.
*/
std::size_t constexpr maxCreditNoteBytes = 512;
std::uint64_t constexpr creditNoteMaxLifeMs = 3'600'000;

}  // namespace ripple

#endif
