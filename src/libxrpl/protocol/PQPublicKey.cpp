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
#include <atomic>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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

static_assert(uovIpSigBytes <= maxSignatureBytes);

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

/** Expanded public keys, in memory, by fingerprint.

    Expanding a compressed UOV key takes about three times as long as
    verifying with the expanded one, so the keys in current use are kept
    expanded. An entry is 321 KB. On a node with a key file the bytes are
    pages of that file, mapped, and an entry here only pins them in place;
    without one they are on the heap. See the memo below, and
    pqkey::KeySource for where a key comes from when it is not here.

    Addressed by the fingerprint of the key, an entry cannot go stale: a
    binding that changes names another fingerprint, and two ledgers that
    disagree about an address simply ask for different entries.

    Entries are immutable and shared, so the lock is held only to find or
    replace a pointer, never while expanding or verifying. */
class ExpandedKeyCache
{
    using Entry = std::pair<uint256, ExpandedKey>;

    std::mutex mutex_;
    std::size_t limit_ = 128;
    std::list<Entry> lru_;
    std::unordered_map<uint256, std::list<Entry>::iterator, hardened_hash<>>
        index_;

    // Entries are released after the lock is, because releasing one that
    // lives in a mapped file calls back into the file.
    void
    trim(std::vector<ExpandedKey>& released)
    {
        while (lru_.size() > limit_)
        {
            released.push_back(std::move(lru_.back().second));
            index_.erase(lru_.back().first);
            lru_.pop_back();
        }
    }

public:
    void
    setLimit(std::size_t entries)
    {
        std::vector<ExpandedKey> released;
        std::lock_guard lock(mutex_);
        limit_ = std::max<std::size_t>(entries, 1);
        trim(released);
    }

    ExpandedKey
    find(uint256 const& hash)
    {
        std::lock_guard lock(mutex_);
        auto const it = index_.find(hash);
        if (it == index_.end())
            return nullptr;
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
    }

    /// Make `pk` the entry for `hash`, unless there already is one.
    ExpandedKey
    insert(uint256 const& hash, ExpandedKey pk)
    {
        std::vector<ExpandedKey> released;
        std::lock_guard lock(mutex_);
        if (auto const it = index_.find(hash); it != index_.end())
        {
            // Someone else loaded the same key meanwhile. Keep theirs.
            lru_.splice(lru_.begin(), lru_, it->second);
            released.push_back(std::move(pk));
            return it->second->second;
        }
        lru_.emplace_front(hash, pk);
        index_[hash] = lru_.begin();
        trim(released);
        return pk;
    }

    void
    erase(uint256 const& hash)
    {
        ExpandedKey released;
        std::lock_guard lock(mutex_);
        if (auto const it = index_.find(hash); it != index_.end())
        {
            released = std::move(it->second->second);
            lru_.erase(it->second);
            index_.erase(it);
        }
    }
};

ExpandedKeyCache&
cache()
{
    static ExpandedKeyCache c;
    return c;
}

/** Verifications that have already succeeded.

    Whether a signature verifies is a function of the key, the message and
    the signature and of nothing else, so the answer for one triple never
    changes. The same transaction is checked several times on its way into a
    ledger; this makes every check after the first a hash and a lookup.

    Only successes are remembered. Two generations bound the size: when the
    current one is full it becomes the previous one and the oldest is
    dropped. */
class VerifiedMemo
{
    static constexpr std::size_t generationSize = 65536;

    std::mutex mutex_;
    std::unordered_set<uint256, hardened_hash<>> current_;
    std::unordered_set<uint256, hardened_hash<>> previous_;

public:
    static uint256
    key(uint256 const& keyHash, Slice const& msg, Slice const& sig)
    {
        // Two fixed-size parts and then the message: unambiguous.
        sha512_half_hasher h;
        h(keyHash.data(), keyHash.size());
        h(sig.data(), sig.size());
        h(msg.data(), msg.size());
        return static_cast<sha512_half_hasher::result_type>(h);
    }

    bool
    contains(uint256 const& k)
    {
        std::lock_guard lock(mutex_);
        return current_.count(k) != 0 || previous_.count(k) != 0;
    }

    void
    insert(uint256 const& k)
    {
        std::lock_guard lock(mutex_);
        if (current_.size() >= generationSize)
        {
            previous_ = std::move(current_);
            current_.clear();
        }
        current_.insert(k);
    }
};

VerifiedMemo&
memo()
{
    static VerifiedMemo m;
    return m;
}

std::atomic<std::uint64_t> statMemoHits{0};
std::atomic<std::uint64_t> statExpandedHits{0};
std::atomic<std::uint64_t> statLoads{0};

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

uint256
keyHash(Slice const& key)
{
    return sha512Half(key);
}

std::size_t
expandedKeyBytes(KeyType type) noexcept
{
    switch (type)
    {
        case KeyType::uovIp:
            return uovIpPkBytes;
    }
    return 0;  // LCOV_EXCL_LINE
}

ExpandedKey
expand(Slice const& key)
{
    auto const t = keyTypeOf(key);
    if (!t || *t != KeyType::uovIp)
        return nullptr;
    std::shared_ptr<std::uint8_t[]> pk(new std::uint8_t[uovIpPkBytes]);
    if (impl().expand(pk.get(), key.data() + 1) != 0)
        return nullptr;
    return pk;
}

ExpandedKey
findExpanded(uint256 const& hash)
{
    return cache().find(hash);
}

Verdict
verifyByHash(
    uint256 const& hash,
    Slice const& msg,
    Slice const& sig,
    KeyLoader const& load,
    KeyRecheck const& intact) noexcept
{
    try
    {
        // One type today, so the signature's length is known without the
        // key. With more, the binding record will have to say which.
        if (sig.size() != signatureBytes(KeyType::uovIp))
            return Verdict::bad;

        uint256 const memoKey = VerifiedMemo::key(hash, msg, sig);
        if (memo().contains(memoKey))
        {
            ++statMemoHits;
            return Verdict::good;
        }

        for (int attempt = 0; attempt < 2; ++attempt)
        {
            auto pk = cache().find(hash);
            if (pk)
            {
                if (attempt == 0)
                    ++statExpandedHits;
            }
            else
            {
                if (!load)
                    return Verdict::unavailable;
                pk = load();
                if (!pk)
                    return Verdict::unavailable;
                pk = cache().insert(hash, std::move(pk));
                ++statLoads;
            }

            if (impl().verifyPk(msg.data(), msg.size(), sig.data(), pk.get()) ==
                0)
            {
                memo().insert(memoKey);
                return Verdict::good;
            }

            // It failed. That is the answer unless the key was damaged
            // where it is kept, in which case forget it and try once more
            // with a key loaded afresh.
            if (attempt == 0 && intact && !intact(pk))
            {
                pk.reset();
                cache().erase(hash);
                continue;
            }
            return Verdict::bad;
        }
    }
    catch (std::exception const&)
    {
    }
    return Verdict::bad;
}

bool
verify(
    Slice const& key,
    Slice const& msg,
    Slice const& sig,
    bool useCache) noexcept
{
    auto const t = keyTypeOf(key);
    if (!t || sig.size() != signatureBytes(*t))
        return false;
    try
    {
        if (useCache)
            return verifyByHash(keyHash(key), msg, sig, [&key] {
                       return expand(key);
                   }) == Verdict::good;

        // Expanded here, on the heap, and dropped. pqov's own
        // expand-and-verify keeps the expanded key, 321 KB of it, on the
        // stack, which is more than a coroutine's stack can be asked for;
        // and a manifest or a hook can bring a key to verify with there.
        auto const pk = expand(key);
        return pk &&
            impl().verifyPk(msg.data(), msg.size(), sig.data(), pk.get()) == 0;
    }
    catch (std::exception const&)
    {
    }
    return false;
}

void
setExpandedCacheEntries(std::size_t entries) noexcept
{
    try
    {
        cache().setLimit(entries);
    }
    catch (std::exception const&)
    {
    }
}

CacheStats
cacheStats() noexcept
{
    return CacheStats{
        statMemoHits.load(), statExpandedHits.load(), statLoads.load()};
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

std::optional<Blob>
cosign(
    KeyType t,
    SecretSeed const& secret,
    Slice const& classicalData,
    Slice const& classicalSignature) noexcept
{
    try
    {
        auto const message = signingData(classicalData, classicalSignature);
        auto const right = sign(t, secret, makeSlice(message));
        if (!right)
            return std::nullopt;
        return join(classicalSignature, makeSlice(*right));
    }
    catch (std::exception const&)
    {
        // Signing runs on a thread of its own, which may not start.
        return std::nullopt;
    }
}

char const*
implementationName() noexcept
{
    return impl().name;
}

}  // namespace pq
}  // namespace ripple
