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

#include <xrpl/basics/hardened_hash.h>
#include <xrpl/crypto/secure_erase.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/digest.h>

#include <algorithm>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

// pqov shim symbols (external/pqov/pqov_shim.c), one set per SIMD variant.
extern "C" {
int
pqov_portable_verify_cpk(
    const std::uint8_t* msg,
    std::size_t mlen,
    const std::uint8_t* sig,
    const std::uint8_t* cpk);
int
pqov_portable_expand_public_key(std::uint8_t* pk, const std::uint8_t* cpk);
int
pqov_portable_verify_pk(
    const std::uint8_t* msg,
    std::size_t mlen,
    const std::uint8_t* sig,
    const std::uint8_t* pk);
int
pqov_portable_keypair_from_seed(std::uint8_t* cpk, const std::uint8_t* seed);
int
pqov_portable_sign_from_seed(
    std::uint8_t* sig,
    const std::uint8_t* seed,
    const std::uint8_t* msg,
    std::size_t mlen);
#if PQOV_HAVE_AVX2
int
pqov_avx2_verify_cpk(
    const std::uint8_t* msg,
    std::size_t mlen,
    const std::uint8_t* sig,
    const std::uint8_t* cpk);
int
pqov_avx2_expand_public_key(std::uint8_t* pk, const std::uint8_t* cpk);
int
pqov_avx2_verify_pk(
    const std::uint8_t* msg,
    std::size_t mlen,
    const std::uint8_t* sig,
    const std::uint8_t* pk);
int
pqov_avx2_keypair_from_seed(std::uint8_t* cpk, const std::uint8_t* seed);
int
pqov_avx2_sign_from_seed(
    std::uint8_t* sig,
    const std::uint8_t* seed,
    const std::uint8_t* msg,
    std::size_t mlen);
#endif
#if PQOV_HAVE_NEON
int
pqov_neon_verify_cpk(
    const std::uint8_t* msg,
    std::size_t mlen,
    const std::uint8_t* sig,
    const std::uint8_t* cpk);
int
pqov_neon_expand_public_key(std::uint8_t* pk, const std::uint8_t* cpk);
int
pqov_neon_verify_pk(
    const std::uint8_t* msg,
    std::size_t mlen,
    const std::uint8_t* sig,
    const std::uint8_t* pk);
int
pqov_neon_keypair_from_seed(std::uint8_t* cpk, const std::uint8_t* seed);
int
pqov_neon_sign_from_seed(
    std::uint8_t* sig,
    const std::uint8_t* seed,
    const std::uint8_t* msg,
    std::size_t mlen);
#endif
}

namespace ripple {
namespace pq {

namespace {

// OV(256,119,45)-pkc
constexpr std::size_t uovIpCpkBytes = 46591;
constexpr std::size_t uovIpPkBytes = 321300;
constexpr std::size_t uovIpSigBytes = 135;
constexpr std::size_t seedBytes = 32;

// Number of expanded public keys (321,300 bytes each) kept in memory.
// 64 entries is ~23 MB with the compressed keys held beside them.
constexpr std::size_t expandedCacheEntries = 64;

struct Impl
{
    char const* name;
    int (*verifyCpk)(
        const std::uint8_t*,
        std::size_t,
        const std::uint8_t*,
        const std::uint8_t*);
    int (*expand)(std::uint8_t*, const std::uint8_t*);
    int (*verifyPk)(
        const std::uint8_t*,
        std::size_t,
        const std::uint8_t*,
        const std::uint8_t*);
    int (*keypair)(std::uint8_t*, const std::uint8_t*);
    int (*sign)(
        std::uint8_t*,
        const std::uint8_t*,
        const std::uint8_t*,
        std::size_t);
};

Impl const&
impl() noexcept
{
    // Chosen once per process. Every variant computes the same function;
    // only the speed differs.
    static Impl const chosen = []() -> Impl {
#if PQOV_HAVE_AVX2
#if defined(__GNUC__) || defined(__clang__)
        if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("aes") &&
            __builtin_cpu_supports("ssse3"))
            return Impl{
                "avx2",
                pqov_avx2_verify_cpk,
                pqov_avx2_expand_public_key,
                pqov_avx2_verify_pk,
                pqov_avx2_keypair_from_seed,
                pqov_avx2_sign_from_seed};
#endif
#endif
#if PQOV_HAVE_NEON
        return Impl{
            "neon",
            pqov_neon_verify_cpk,
            pqov_neon_expand_public_key,
            pqov_neon_verify_pk,
            pqov_neon_keypair_from_seed,
            pqov_neon_sign_from_seed};
#endif
        return Impl{
            "portable",
            pqov_portable_verify_cpk,
            pqov_portable_expand_public_key,
            pqov_portable_verify_pk,
            pqov_portable_keypair_from_seed,
            pqov_portable_sign_from_seed};
    }();
    return chosen;
}

/** LRU cache of expanded public keys, keyed by the AccountID of the
    classical key each is bound to.

    Expanding a compressed UOV key is most of the cost of a verification
    (roughly 180k of 250k cycles with AVX2, and nearly all of it on the
    portable build). Active accounts verify against the same few keys over
    and over, so caching the expanded form makes those verifications cheap.

    The AccountID alone does not identify a key: a binding can be removed
    and made again with another key, and two ledgers (an open one and a
    closed one, or two forks) can hold different keys for one address. So
    each entry keeps the compressed key it was expanded from, and a lookup
    is only a hit if those bytes equal the key being verified. Comparing
    46 KB is far cheaper than hashing it.

    Entries are immutable and shared, so the lock is held only to find or
    replace a pointer, never while comparing, expanding or verifying. */
class ExpandedKeyCache
{
    struct Material
    {
        Blob cpk;
        std::unique_ptr<std::uint8_t[]> pk;
    };
    using MaterialPtr = std::shared_ptr<Material const>;
    using Entry = std::pair<AccountID, MaterialPtr>;

    std::mutex mutex_;
    std::list<Entry> lru_;
    std::unordered_map<AccountID, std::list<Entry>::iterator, hardened_hash<>>
        index_;

    static MaterialPtr
    expand(Slice const& cpk)
    {
        auto m = std::make_shared<Material>();
        m->cpk.assign(cpk.data(), cpk.data() + cpk.size());
        m->pk = std::make_unique<std::uint8_t[]>(uovIpPkBytes);
        if (impl().expand(m->pk.get(), cpk.data()) != 0)
            return nullptr;
        return m;
    }

public:
    /// The expanded form of `cpk`, from the cache if `owner` has it.
    MaterialPtr
    get(AccountID const& owner, Slice const& cpk)
    {
        MaterialPtr found;
        {
            std::lock_guard lock(mutex_);
            if (auto it = index_.find(owner); it != index_.end())
            {
                lru_.splice(lru_.begin(), lru_, it->second);
                found = it->second->second;
            }
        }
        if (found && found->cpk.size() == cpk.size() &&
            std::memcmp(found->cpk.data(), cpk.data(), cpk.size()) == 0)
            return found;

        // Miss, or the address now has another key: expand outside the
        // lock and make this the entry for the address.
        auto fresh = expand(cpk);
        if (!fresh)
            return nullptr;

        std::lock_guard lock(mutex_);
        if (auto it = index_.find(owner); it != index_.end())
        {
            it->second->second = fresh;
            lru_.splice(lru_.begin(), lru_, it->second);
        }
        else
        {
            lru_.emplace_front(owner, fresh);
            index_[owner] = lru_.begin();
            while (lru_.size() > expandedCacheEntries)
            {
                index_.erase(lru_.back().first);
                lru_.pop_back();
            }
        }
        return fresh;
    }

    bool
    verify(
        AccountID const& owner,
        Slice const& cpk,
        Slice const& msg,
        Slice const& sig)
    {
        auto const m = get(owner, cpk);
        if (!m)
            return false;
        return impl().verifyPk(
                   msg.data(), msg.size(), sig.data(), m->pk.get()) == 0;
    }
};

ExpandedKeyCache&
cache()
{
    static ExpandedKeyCache c;
    return c;
}

/** Key generation needs about 250 KB of stack and signing about 110 KB
    (see external/pqov/README.md). The RPC handlers that reach them run on
    1 MB coroutine stacks, so both run on a thread of their own. They are
    rare, and slow next to the cost of starting a thread. */
template <class F>
void
runOnOwnStack(F&& f)
{
    std::thread t(std::forward<F>(f));
    t.join();
}

constexpr std::uint8_t classicalNone = 0xFF;

}  // namespace

std::optional<KeyType>
keyTypeFromByte(std::uint8_t b) noexcept
{
    switch (b)
    {
        case static_cast<std::uint8_t>(KeyType::uovIp):
            return KeyType::uovIp;
        default:
            return std::nullopt;
    }
}

std::size_t
publicKeyBytes(KeyType t) noexcept
{
    switch (t)
    {
        case KeyType::uovIp:
            return uovIpCpkBytes;
    }
    return 0;
}

std::size_t
signatureBytes(KeyType t) noexcept
{
    switch (t)
    {
        case KeyType::uovIp:
            return uovIpSigBytes;
    }
    return 0;
}

std::size_t
expandedPublicKeyBytes(KeyType t) noexcept
{
    switch (t)
    {
        case KeyType::uovIp:
            return uovIpPkBytes;
    }
    return 0;
}

std::optional<KeyType>
keyTypeOf(Slice const& key) noexcept
{
    if (key.size() < 1)
        return std::nullopt;
    auto const t = keyTypeFromByte(key[0]);
    if (!t || key.size() != 1 + publicKeyBytes(*t))
        return std::nullopt;
    return t;
}

bool
isSignature(Slice const& sig) noexcept
{
    // One type today. With more, this is "the size of any known type".
    return sig.size() == signatureBytes(KeyType::uovIp);
}

Blob
makePublicKey(KeyType t, Slice const& rawKey)
{
    Blob b;
    b.reserve(1 + rawKey.size());
    b.push_back(static_cast<std::uint8_t>(t));
    b.insert(b.end(), rawKey.data(), rawKey.data() + rawKey.size());
    return b;
}

std::optional<SigningKeyParts>
splitSigningKey(Slice const& signingPubKey) noexcept
{
    constexpr std::size_t classicalBytes = 33;

    if (signingPubKey.size() < classicalBytes)
        return std::nullopt;

    Slice const classical{signingPubKey.data(), classicalBytes};
    if (!ripple::publicKeyType(classical))
        return std::nullopt;

    Slice const rest{
        signingPubKey.data() + classicalBytes,
        signingPubKey.size() - classicalBytes};
    if (!rest.empty() && !isPublicKey(rest))
        return std::nullopt;

    return SigningKeyParts{classical, rest};
}

Slice
classicalSigningKey(bool pqEnabled, Slice const& signingPubKey) noexcept
{
    if (pqEnabled)
        if (auto const parts = splitSigningKey(signingPubKey))
            return parts->classical;
    return signingPubKey;
}

SignatureParts
splitSignature(ripple::KeyType classical, Slice const& signature) noexcept
{
    // One post-quantum type today. With more, try each known size.
    std::size_t const pqBytes = signatureBytes(KeyType::uovIp);

    if (signature.size() > pqBytes)
    {
        std::size_t const left = signature.size() - pqBytes;
        bool isClassicalLength = false;
        switch (classical)
        {
            case ripple::KeyType::ed25519:
                isClassicalLength = left == 64;
                break;
            case ripple::KeyType::secp256k1:
                // DER: 0x30, a one byte length, then that many bytes.
                isClassicalLength = left >= 2 && signature[0] == 0x30 &&
                    signature[1] < 0x80 &&
                    left == std::size_t{2} + signature[1];
                break;
        }
        if (isClassicalLength)
            return SignatureParts{
                Slice{signature.data(), left},
                Slice{signature.data() + left, pqBytes}};
    }
    return SignatureParts{signature, Slice{}};
}

Blob
join(Slice const& left, Slice const& right)
{
    Blob b;
    b.reserve(left.size() + right.size());
    b.insert(b.end(), left.data(), left.data() + left.size());
    b.insert(b.end(), right.data(), right.data() + right.size());
    return b;
}

Blob
signingData(Slice const& classicalData, Slice const& classicalSignature)
{
    auto const prefix = static_cast<std::uint32_t>(HashPrefix::pqSign);
    Blob b;
    b.reserve(4 + classicalData.size() + classicalSignature.size());
    b.push_back(static_cast<std::uint8_t>(prefix >> 24));
    b.push_back(static_cast<std::uint8_t>(prefix >> 16));
    b.push_back(static_cast<std::uint8_t>(prefix >> 8));
    b.push_back(static_cast<std::uint8_t>(prefix));
    b.insert(
        b.end(),
        classicalData.data(),
        classicalData.data() + classicalData.size());
    b.insert(
        b.end(),
        classicalSignature.data(),
        classicalSignature.data() + classicalSignature.size());
    return b;
}

bool
verify(
    Slice const& key,
    Slice const& msg,
    Slice const& sig,
    AccountID const* owner) noexcept
{
    auto const t = keyTypeOf(key);
    if (!t || sig.size() != signatureBytes(*t))
        return false;
    try
    {
        Slice const raw(key.data() + 1, key.size() - 1);
        switch (*t)
        {
            case KeyType::uovIp:
                if (owner)
                    return cache().verify(*owner, raw, msg, sig);
                return impl().verifyCpk(
                           msg.data(), msg.size(), sig.data(), raw.data()) == 0;
        }
    }
    catch (std::exception const&)
    {
    }
    return false;
}

//------------------------------------------------------------------------------

SecretSeed::SecretSeed(Slice const& slice)
{
    if (slice.size() != buf_.size())
        LogicError("pq::SecretSeed: invalid size");
    std::copy_n(slice.data(), buf_.size(), buf_.data());
}

SecretSeed::~SecretSeed()
{
    secure_erase(buf_.data(), buf_.size());
}

SecretSeed
deriveSecretSeed(
    Seed const& seed,
    KeyType type,
    std::optional<ripple::KeyType> classical)
{
    static constexpr char tag[] = "xahau-pq-seed";

    std::uint8_t const typeByte = static_cast<std::uint8_t>(type);
    std::uint8_t const classicalByte = !classical
        ? classicalNone
        : (*classical == ripple::KeyType::ed25519 ? std::uint8_t{0x01}
                                                  : std::uint8_t{0x00});

    // 16 + 13 + 1 + 1 bytes: a length neither classical derivation hashes
    // (ed25519 hashes the 16 byte seed, secp256k1 the seed and a 4 byte
    // counter), so this can never reproduce a classical secret.
    sha512_half_hasher_s h;
    h(seed.data(), seed.size());
    h(tag, sizeof(tag) - 1);
    h(&typeByte, 1);
    h(&classicalByte, 1);
    auto digest = static_cast<sha512_half_hasher_s::result_type>(h);

    SecretSeed secret{Slice{digest.data(), digest.size()}};
    secure_erase(digest.data(), digest.size());
    return secret;
}

std::optional<Blob>
derivePublicKey(KeyType t, SecretSeed const& secret)
{
    static_assert(sizeof(std::array<std::uint8_t, 32>) == seedBytes);
    if (t != KeyType::uovIp)
        return std::nullopt;

    Blob key(1 + uovIpCpkBytes);
    key[0] = static_cast<std::uint8_t>(t);
    int result = -1;
    runOnOwnStack(
        [&] { result = impl().keypair(key.data() + 1, secret.data()); });
    if (result != 0)
        return std::nullopt;
    return key;
}

std::optional<Blob>
sign(KeyType t, SecretSeed const& secret, Slice const& msg)
{
    if (t != KeyType::uovIp)
        return std::nullopt;

    Blob sig(uovIpSigBytes);
    int result = -1;
    runOnOwnStack([&] {
        result = impl().sign(sig.data(), secret.data(), msg.data(), msg.size());
    });
    if (result != 0)
        return std::nullopt;
    return sig;
}

char const*
implementationName() noexcept
{
    return impl().name;
}

}  // namespace pq
}  // namespace ripple
