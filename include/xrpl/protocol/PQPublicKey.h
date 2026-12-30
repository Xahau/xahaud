//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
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

#ifndef RIPPLE_PROTOCOL_PQPUBLICKEY_H_INCLUDED
#define RIPPLE_PROTOCOL_PQPUBLICKEY_H_INCLUDED

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/KeyType.h>
#include <xrpl/protocol/Seed.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace ripple {
namespace pq {

/** Post-quantum co-signatures (featurePQSignatures).

    A signature on Xahau is either classical alone ("L": secp256k1 or
    ed25519, exactly as before) or classical plus post-quantum ("LR"). There
    is no post-quantum-only signature: the classical key remains the
    identity. Its AccountID is what an AccountRoot, a RegularKey and a
    SignerEntry name, and none of those change.

    L and R are Left and Right. No field is added to a transaction: the
    right-hand part is appended to the existing field.

      SigningPubKey   L key                      (33 bytes), to sign
                      L key | R key              to sign and bind the R key
      TxnSignature    L signature
                      L signature | R signature

    where an R key is one type byte followed by the raw key (the same bytes
    the ledger stores in sfPQPublicKey), and an R signature is the raw
    signature of that key's type. Both splits are unambiguous: a classical
    key is 33 bytes, and a classical signature says how long it is (ed25519
    is 64 bytes; a DER secp256k1 signature carries its length).

    The R key is bound to a classical key, not to an account: it is stored
    in the ledger at keylet::pqPublicKey(AccountID of the classical key).
    Once it is there, that classical key's signature is only accepted with a
    signature by the bound key appended.

    What R signs is HashPrefix::pqSign, then the exact bytes the classical
    key signed, then the classical signature (signingData()). Covering the
    classical signature means that whoever can forge the classical half
    still cannot re-sign it and keep the post-quantum half valid.

    Validators and validator list publishers sign the same way, and their
    keys are bound by their manifests instead of by the ledger. In a
    manifest all four fields are two-part, or none is:

      PublicKey         master L key | master R key
      SigningPubKey     ephemeral L key | ephemeral R key
      MasterSignature   L signature | R signature, by the master keys
      Signature         L signature | R signature, by the ephemeral keys

    and whatever an ephemeral key of such a manifest signs afterwards (a
    validation, a proposal, a validator list) carries L signature | R
    signature where it carried the L signature before, with nothing added
    to the key beside it: the manifest already says what the R key is. For a
    validation or a proposal, "the bytes the classical key signed" are the
    32 bytes of its signing hash. See Manifest and ManifestCache.
*/

/** Scheme + parameter set. Values are never reused: a parameter tweak is a
    new type, so existing ledger objects and signatures stay verifiable. */
enum class KeyType : std::uint8_t {
    /// UOV, OV(256,119,45), compressed public key (pqov round-3 parameters)
    uovIp = 0x01,
};

std::optional<KeyType>
keyTypeFromByte(std::uint8_t b) noexcept;

/// Size of the raw public key for a type (46,591 for uovIp)
std::size_t
publicKeyBytes(KeyType t) noexcept;

/// Size of a signature for a type (135 for uovIp)
std::size_t
signatureBytes(KeyType t) noexcept;

/// Size of the longest signature of any known type, for fixed buffers
constexpr std::size_t maxSignatureBytes = 135;

/** The type of a well-formed encoded public key: a known type byte followed
    by exactly publicKeyBytes(type) bytes. std::nullopt otherwise. */
std::optional<KeyType>
keyTypeOf(Slice const& key) noexcept;

inline bool
isPublicKey(Slice const& key) noexcept
{
    return keyTypeOf(key).has_value();
}

/** True if `sig` has the length of a signature of some known type. This is
    all that can be said about a signature without its key. */
bool
isSignature(Slice const& sig) noexcept;

/// Build the encoding of a public key from its type and raw bytes
Blob
makePublicKey(KeyType t, Slice const& rawKey);

//------------------------------------------------------------------------------
//
// The two halves of a SigningPubKey and of a signature field.
//
//------------------------------------------------------------------------------

/** A SigningPubKey split into its halves. `pq` is empty when the field is
    the classical key alone. Both slices point into the field. */
struct SigningKeyParts
{
    Slice classical;
    Slice pq;
};

/** Split a SigningPubKey. std::nullopt unless the field is a valid classical
    public key (33 bytes), alone or followed by a well formed post-quantum
    key (isPublicKey). */
std::optional<SigningKeyParts>
splitSigningKey(Slice const& signingPubKey) noexcept;

/** The classical half of a SigningPubKey.

    With `pqEnabled` (featurePQSignatures), the first 33 bytes of a field
    that splitSigningKey() accepts. Otherwise, and for any field it does not
    accept, the field itself, so that existing checks treat it exactly as
    they did before the amendment. A place that turns a SigningPubKey into
    a PublicKey or an AccountID must use this, or the classical half that
    splitSigningKey() returns when it needs the appended key as well
    (STTx::checkMultiSign, STTx::checkPQSign); never the whole field. */
Slice
classicalSigningKey(bool pqEnabled, Slice const& signingPubKey) noexcept;

/** A signature field split into its halves. `pq` is empty when the field is
    a classical signature alone. Both slices point into the field. */
struct SignatureParts
{
    Slice classical;
    Slice pq;
};

/** Split a signature field made by a classical key of type `classical`.

    If the field is exactly a classical signature of that type's length
    followed by a post-quantum signature (isSignature), returns the two.
    Anything else is returned whole as the classical half, for the classical
    verification to judge as it always has.

    No classical signature that verifies today has the two-part form: an
    ed25519 signature is 64 bytes, and a secp256k1 signature must be exactly
    the DER structure its own length byte describes. */
SignatureParts
splitSignature(ripple::KeyType classical, Slice const& signature) noexcept;

/// `left` followed by `right`
Blob
join(Slice const& left, Slice const& right);

/** The message the post-quantum key signs: HashPrefix::pqSign, then the
    bytes the classical key signed, then the classical signature. */
Blob
signingData(Slice const& classicalData, Slice const& classicalSignature);

//------------------------------------------------------------------------------
//
// Verification.
//
// A key is 46 KB and has to be expanded to 321 KB before it can verify
// anything. Three things keep that off the path of an ordinary transaction:
//
//   1. A memo of verifications already made. A check is a pure function of
//      (key, message, signature), and the same transaction is checked on
//      ingress, when it enters the open ledger, and again each time
//      consensus applies it. Only the first costs anything.
//   2. A cache of expanded keys, in memory, for the keys in current use.
//   3. A loader, supplied by the caller, that is asked for the expanded key
//      only if (1) and (2) both miss. The node's loader takes it from a
//      memory-mapped file of expanded keys, and expands the ledger's copy
//      only for a key that is not there either (pqkey::KeySource).
//
// Everything is addressed by the fingerprint of the key (keyHash), so a
// cached entry can never be stale: another key is another fingerprint.
//
//------------------------------------------------------------------------------

/** The fingerprint of an encoded public key: SHA-512Half of its bytes
    (type | key). The ledger stores it in the binding record (sfPQKeyHash). */
uint256
keyHash(Slice const& key);

/** A public key in the form verification uses: expandedKeyBytes() bytes.
    Shared and immutable. Where the bytes live is the owner's business: the
    heap, or a page of a mapped file that stays put for as long as this is
    held. */
using ExpandedKey = std::shared_ptr<std::uint8_t const[]>;

/// Size of the expanded form of a key of this type: 321,300 for uovIp
std::size_t
expandedKeyBytes(KeyType type) noexcept;

/// Expand a well-formed encoded key (type | key) on the heap. nullptr if it
/// is not one.
ExpandedKey
expand(Slice const& key);

/// The expanded key with this fingerprint, if it is in memory
ExpandedKey
findExpanded(uint256 const& hash);

enum class Verdict {
    good,
    bad,
    /// the key was in no cache and the loader could not supply it
    unavailable
};

/** Supplies the expanded key whose fingerprint is being verified against.
    The loader vouches for it: it expanded a key that it read from the
    ledger object the fingerprint names, or that it hashed, or it kept such
    an expansion somewhere it trusts. nullptr if it has no such key. */
using KeyLoader = std::function<ExpandedKey()>;

/** Asked when a verification fails: is the key that was used, and is passed
    here, still what the loader stored? A loader that keeps expanded keys in
    a file answers by checking those bytes, discards a damaged copy, and
    says false; the verification is then repeated once with a key loaded
    afresh. This is what makes a failure final: no cache can turn a good
    signature bad.

    The question is about the bytes the verification read, not about
    whatever the loader holds under that fingerprint by now. Keys are shared
    between threads: by the time one of them asks, another may already have
    found the same damage, discarded the copy and filed a sound one, and
    "the copy I hold now is fine" would then make the failure final for a
    signature that is good. */
using KeyRecheck = std::function<bool(ExpandedKey const&)>;

/** Verify `sig` over `msg` with the key whose fingerprint is `hash`.
    `load` is called only if the expanded key is not in memory; without one
    the answer is `unavailable` in that case, which lets a caller ask "is
    this cheap to settle now?". */
Verdict
verifyByHash(
    uint256 const& hash,
    Slice const& msg,
    Slice const& sig,
    KeyLoader const& load,
    KeyRecheck const& intact = {}) noexcept;

/** Verify `sig` over `msg` with a well-formed encoded public key.

    With `cache`, this is verifyByHash() under the key's own fingerprint, so
    a key that arrives in a transaction is expanded once however often the
    transaction is checked, and is ready for the transactions that follow.
    Without it the key is expanded, used and dropped; that is for callers
    that can be handed arbitrary keys (a hook) and must not be able to push
    real ones out of the cache.

    Returns false for malformed input. */
bool
verify(
    Slice const& key,
    Slice const& msg,
    Slice const& sig,
    bool cache = true) noexcept;

/// Number of expanded keys (321 KB each) kept in memory. Default 128.
void
setExpandedCacheEntries(std::size_t entries) noexcept;

/** Counters since start, for tests and diagnostics. */
struct CacheStats
{
    std::uint64_t memoHits = 0;      // answered without verifying
    std::uint64_t expandedHits = 0;  // verified with a cached expanded key
    std::uint64_t loads = 0;         // key loaded and expanded
};

CacheStats
cacheStats() noexcept;

//------------------------------------------------------------------------------
//
// Secret keys. xahaud verifies; it signs only for the `sign` family of RPC
// commands and for tests.
//
//------------------------------------------------------------------------------

/** The 32 byte secret from which a post-quantum key pair is generated.
    Erased on destruction. */
class SecretSeed
{
    std::array<std::uint8_t, 32> buf_;

public:
    SecretSeed() = delete;
    SecretSeed(SecretSeed const&) = default;
    SecretSeed&
    operator=(SecretSeed const&) = default;

    explicit SecretSeed(Slice const& slice);

    ~SecretSeed();

    std::uint8_t const*
    data() const noexcept
    {
        return buf_.data();
    }

    std::size_t
    size() const noexcept
    {
        return buf_.size();
    }
};

/** Derive the post-quantum secret from a family seed.

    By convention a wallet derives both halves from the one family seed it
    already stores:

        SHA-512Half( seed (16 bytes) | "xahau-pq-seed" | pq type | classical )

    where `classical` is 0x00 if the seed's classical key is secp256k1, 0x01
    if it is ed25519, and 0xFF for a family seed that is used for the
    post-quantum key only (an account whose classical key was not generated
    from a family seed). The derivation is one way in both directions:
    neither secret reveals the other, or the seed.

    The ledger neither knows nor checks how a key was derived.

    @param classical the classical key type the seed is used with, or
        std::nullopt for a post-quantum-only seed. */
SecretSeed
deriveSecretSeed(
    Seed const& seed,
    KeyType type,
    std::optional<ripple::KeyType> classical);

/** The encoded public key for a secret. std::nullopt on failure. */
std::optional<Blob>
derivePublicKey(KeyType t, SecretSeed const& secret);

/** Sign `msg`. UOV signatures are salted and therefore not deterministic.
    std::nullopt on failure. */
std::optional<Blob>
sign(KeyType t, SecretSeed const& secret, Slice const& msg);

/** The two-part signature L | R: `classicalSignature` followed by the
    signature of signingData(classicalData, classicalSignature) by `secret`.
    std::nullopt on failure, of any kind: this does not throw. */
std::optional<Blob>
cosign(
    KeyType t,
    SecretSeed const& secret,
    Slice const& classicalData,
    Slice const& classicalSignature) noexcept;

/// Name of the SIMD variant in use ("avx2" or "portable")
char const*
implementationName() noexcept;

}  // namespace pq
}  // namespace ripple

#endif
