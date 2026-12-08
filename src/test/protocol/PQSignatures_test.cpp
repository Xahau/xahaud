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

#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Seed.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/digest.h>

#include <algorithm>
#include <map>
#include <unordered_set>

namespace ripple {

/** featurePQSignatures, as far as it can be tested without a ledger: the
    key and seed primitives, and STTx::checkSign / STTx::checkPQSign for
    single- and multi-signed transactions. The ledger's part (binding, fee,
    removal) is in test/app/PQSignatures_test.cpp. */
class PQSignatures_test : public beast::unit_test::suite
{
    static constexpr pq::KeyType uov = pq::KeyType::uovIp;

    // Everything a signer holds, derived from one family seed as a wallet
    // would.
    struct Signer
    {
        PublicKey pk;
        SecretKey sk;
        AccountID id;
        pq::SecretSeed pqSecret;
        Blob pqKey;

        Signer(char const* passphrase, KeyType type)
            : Signer(generateSeed(passphrase), type)
        {
        }

        Signer(Seed const& seed, KeyType type)
            : Signer(generateKeyPair(type, seed), seed, type)
        {
        }

    private:
        Signer(
            std::pair<PublicKey, SecretKey> const& keys,
            Seed const& seed,
            KeyType type)
            : pk(keys.first)
            , sk(keys.second)
            , id(calcAccountID(keys.first))
            , pqSecret(pq::deriveSecretSeed(seed, uov, type))
            , pqKey(*pq::derivePublicKey(uov, pqSecret))
        {
        }
    };

    // Rules keeps a reference to the set it is given, so the sets must
    // outlive it.
    static Rules
    rulesWith(bool pqEnabled)
    {
        static std::unordered_set<uint256, beast::uhash<>> const off{
            featureExpandedSignerList};
        static std::unordered_set<uint256, beast::uhash<>> const on{
            featureExpandedSignerList, featurePQSignatures};
        return Rules(pqEnabled ? on : off);
    }

    // A ledger, as far as STTx::checkPQSign is concerned.
    using Bindings = std::map<AccountID, Blob>;

    static STTx::PQKeyLookup
    lookupIn(Bindings const& bindings)
    {
        return [&bindings](AccountID const& id) -> std::optional<Blob> {
            if (auto it = bindings.find(id); it != bindings.end())
                return it->second;
            return std::nullopt;
        };
    }

    static STTx
    makeTx(
        AccountID const& account,
        Slice const& signingPubKey,
        std::uint32_t seq = 1)
    {
        return STTx(ttACCOUNT_SET, [&](STObject& obj) {
            obj.setAccountID(sfAccount, account);
            obj.setFieldU32(sfSequence, seq);
            obj.setFieldU32(sfFlags, tfFullyCanonicalSig);
            obj.setFieldAmount(sfFee, STAmount{std::uint64_t{50000}});
            obj.setFieldVL(sfSigningPubKey, signingPubKey);
        });
    }

    // Single-signed by `s`: classical only, or with the post-quantum
    // signature, with or without the key carried inline.
    static STTx
    signedTx(Signer const& s, bool pqSign, bool carryKey, std::uint32_t seq = 1)
    {
        STTx tx = makeTx(s.id, s.pk.slice(), seq);
        if (carryKey)
            tx.setFieldVL(sfPQPublicKey, s.pqKey);
        tx.sign(s.pk, s.sk);
        if (pqSign && !tx.signPQ(uov, s.pqSecret))
            Throw<std::runtime_error>("signPQ failed");
        return tx;
    }

    // One Signers entry for `tx`, made as a wallet would make it.
    static STObject
    signerEntry(STTx const& tx, Signer const& s, bool pqSign, bool carryKey)
    {
        Serializer data = buildMultiSigningData(tx, s.id);
        if (carryKey)
            data.addRaw(makeSlice(s.pqKey));
        auto const sig = ripple::sign(s.pk, s.sk, data.slice());

        STObject entry{sfSigner};
        entry.setAccountID(sfAccount, s.id);
        entry.setFieldVL(sfSigningPubKey, s.pk.slice());
        entry.setFieldVL(sfTxnSignature, sig);
        if (carryKey)
            entry.setFieldVL(sfPQPublicKey, s.pqKey);
        if (pqSign)
        {
            auto const message =
                pq::signingData(data.slice(), Slice{sig.data(), sig.size()});
            entry.setFieldVL(
                sfPQSignature, *pq::sign(uov, s.pqSecret, makeSlice(message)));
        }
        return entry;
    }

    static STTx
    withSigners(STTx tx, std::vector<STObject> entries)
    {
        std::sort(
            entries.begin(),
            entries.end(),
            [](STObject const& a, STObject const& b) {
                return a.getAccountID(sfAccount) < b.getAccountID(sfAccount);
            });
        STArray signers{sfSigners};
        for (auto& e : entries)
            signers.push_back(std::move(e));
        tx.setFieldArray(sfSigners, signers);
        // The transaction ID is computed on construction; round-trip so it
        // (and the cached form) describe the final bytes.
        Serializer s;
        tx.add(s);
        SerialIter sit{s.slice()};
        return STTx{sit};
    }

    bool
    good(Expected<void, std::string> const& r)
    {
        if (!r)
            log << "unexpected failure: " << r.error() << std::endl;
        return static_cast<bool>(r);
    }

    bool
    bad(Expected<void, std::string> const& r, std::string const& expect)
    {
        if (r)
        {
            log << "unexpected success, wanted: " << expect << std::endl;
            return false;
        }
        if (r.error().find(expect) == std::string::npos)
        {
            log << "wanted: " << expect << "\n   got: " << r.error()
                << std::endl;
            return false;
        }
        return true;
    }

    static constexpr auto canonical = STTx::RequireFullyCanonicalSig::yes;

public:
    void
    testEncodings()
    {
        testcase("Encodings");

        BEAST_EXPECT(pq::publicKeyBytes(uov) == 46591);
        log << "pqov implementation: " << pq::implementationName() << std::endl;
        BEAST_EXPECT(pq::signatureBytes(uov) == 135);
        BEAST_EXPECT(pq::expandedPublicKeyBytes(uov) == 321300);
        BEAST_EXPECT(pq::keyTypeFromByte(0x01) == uov);
        BEAST_EXPECT(!pq::keyTypeFromByte(0x00));
        BEAST_EXPECT(!pq::keyTypeFromByte(0x02));

        Blob key(1 + 46591, 0);
        key[0] = 0x01;
        BEAST_EXPECT(pq::isPublicKey(makeSlice(key)));
        BEAST_EXPECT(pq::keyTypeOf(makeSlice(key)) == uov);
        key[0] = 0x02;
        BEAST_EXPECT(!pq::isPublicKey(makeSlice(key)));
        key[0] = 0x01;
        key.push_back(0);
        BEAST_EXPECT(!pq::isPublicKey(makeSlice(key)));
        key.resize(46591);
        BEAST_EXPECT(!pq::isPublicKey(makeSlice(key)));
        BEAST_EXPECT(!pq::isPublicKey(Slice{}));

        BEAST_EXPECT(pq::isSignature(makeSlice(Blob(135, 0))));
        BEAST_EXPECT(!pq::isSignature(makeSlice(Blob(134, 0))));
        BEAST_EXPECT(!pq::isSignature(makeSlice(Blob(136, 0))));
        BEAST_EXPECT(!pq::isSignature(Slice{}));

        // prefix | classical data | classical signature
        Blob const data{1, 2, 3};
        Blob const sig{9, 8};
        auto const message = pq::signingData(makeSlice(data), makeSlice(sig));
        BEAST_EXPECT((message == Blob{'P', 'Q', 'S', 0, 1, 2, 3, 9, 8}));
    }

    void
    testDerivation()
    {
        testcase("Seed derivation");

        // Known answers, so that wallets can check their derivation. The
        // seed is the family seed of the passphrase "masterpassphrase"
        // (snoPBrXtMeMyMHUVTgbuqAfg1SUTb).
        auto const seed = generateSeed("masterpassphrase");
        BEAST_EXPECT(
            strHex(Slice{seed.data(), seed.size()}) ==
            "DEDCE9CE67B451D852FD4E846FCDE31C");

        struct Vector
        {
            std::optional<KeyType> classical;
            char const* secret;
            char const* publicKeySha512Half;
        };
        Vector const vectors[] = {
            {KeyType::secp256k1,
             "A06C186C37D5E458D18BEFF3E3972A7407E8CE915B7E7B870C0F244413014E65",
             "4E0AF676B35C8CC7884FA67EF40613F20DA7598F58484FBFC0F60866D292E62"
             "3"},
            {KeyType::ed25519,
             "6E7AF486CAF919F5FC9BEAB968C39435F7A49168035EF696BACB971BDDDEE9C0",
             "AF06439AEC4EA5B543DBCD80420A902F83017576398CF687BCEEB41CD475504"
             "5"},
            {std::nullopt,
             "00A4DB87E6F93FA9B3E0E3E03B032E8E990636762C5640FF87A8EC607E87CBE4",
             "BCAA5BEDC7315F8EE75666121ECD24A83DBA5F67A43A2669E610CB13C41E8CB"
             "4"},
        };

        for (auto const& v : vectors)
        {
            auto const secret = pq::deriveSecretSeed(seed, uov, v.classical);
            BEAST_EXPECT(
                strHex(Slice{secret.data(), secret.size()}) == v.secret);

            auto const key = pq::derivePublicKey(uov, secret);
            if (!BEAST_EXPECT(key))
                continue;
            BEAST_EXPECT(pq::isPublicKey(makeSlice(*key)));
            BEAST_EXPECT(
                to_string(sha512Half(makeSlice(*key))) ==
                v.publicKeySha512Half);

            // deterministic
            auto const again = pq::derivePublicKey(
                uov, pq::deriveSecretSeed(seed, uov, v.classical));
            BEAST_EXPECT(again && *again == *key);
        }

        // The post-quantum secret is not either classical secret.
        for (auto type : {KeyType::secp256k1, KeyType::ed25519})
        {
            auto const classical = generateKeyPair(type, seed).second;
            auto const secret = pq::deriveSecretSeed(seed, uov, type);
            BEAST_EXPECT(
                secret.size() == classical.size() &&
                !std::equal(
                    secret.data(),
                    secret.data() + secret.size(),
                    classical.data()));
        }

        // Another seed, another key.
        auto const other = pq::deriveSecretSeed(
            generateSeed("another"), uov, KeyType::secp256k1);
        auto const mine = pq::deriveSecretSeed(seed, uov, KeyType::secp256k1);
        BEAST_EXPECT(
            !std::equal(mine.data(), mine.data() + mine.size(), other.data()));
    }

    void
    testPrimitive()
    {
        testcase("Sign and verify");

        Signer const alice{"alice", KeyType::secp256k1};
        Signer const bob{"bob", KeyType::ed25519};

        Blob const msg{'h', 'e', 'l', 'l', 'o'};
        auto const sig = pq::sign(uov, alice.pqSecret, makeSlice(msg));
        if (!BEAST_EXPECT(sig && sig->size() == 135))
            return;

        // with and without the cache, twice each (miss, then hit)
        for (int i = 0; i < 2; ++i)
        {
            BEAST_EXPECT(pq::verify(
                makeSlice(alice.pqKey), makeSlice(msg), makeSlice(*sig)));
            BEAST_EXPECT(pq::verify(
                makeSlice(alice.pqKey),
                makeSlice(msg),
                makeSlice(*sig),
                &alice.id));
        }

        // salted: a second signature differs and verifies too
        auto const sig2 = pq::sign(uov, alice.pqSecret, makeSlice(msg));
        BEAST_EXPECT(sig2 && *sig2 != *sig);
        BEAST_EXPECT(
            sig2 &&
            pq::verify(
                makeSlice(alice.pqKey),
                makeSlice(msg),
                makeSlice(*sig2),
                &alice.id));

        // wrong message, wrong key, damaged signature, wrong sizes
        Blob const other{'h', 'e', 'l', 'l', 'O'};
        BEAST_EXPECT(!pq::verify(
            makeSlice(alice.pqKey),
            makeSlice(other),
            makeSlice(*sig),
            &alice.id));
        BEAST_EXPECT(
            !pq::verify(makeSlice(bob.pqKey), makeSlice(msg), makeSlice(*sig)));
        for (std::size_t at :
             {std::size_t{0}, std::size_t{60}, sig->size() - 1})
        {
            Blob damaged = *sig;
            damaged[at] ^= 0x01;
            BEAST_EXPECT(!pq::verify(
                makeSlice(alice.pqKey),
                makeSlice(msg),
                makeSlice(damaged),
                &alice.id));
        }
        Blob shortSig(sig->begin(), sig->end() - 1);
        BEAST_EXPECT(!pq::verify(
            makeSlice(alice.pqKey), makeSlice(msg), makeSlice(shortSig)));
        Blob shortKey(alice.pqKey.begin(), alice.pqKey.end() - 1);
        BEAST_EXPECT(
            !pq::verify(makeSlice(shortKey), makeSlice(msg), makeSlice(*sig)));

        // The cache is keyed by the classical key's address but must never
        // answer for a key other than the one asked about: the binding of
        // an address can change, and differ between ledgers. Alternate two
        // keys under one address.
        auto const bobSig = pq::sign(uov, bob.pqSecret, makeSlice(msg));
        if (!BEAST_EXPECT(bobSig))
            return;
        for (int i = 0; i < 3; ++i)
        {
            BEAST_EXPECT(pq::verify(
                makeSlice(alice.pqKey),
                makeSlice(msg),
                makeSlice(*sig),
                &alice.id));
            BEAST_EXPECT(pq::verify(
                makeSlice(bob.pqKey),
                makeSlice(msg),
                makeSlice(*bobSig),
                &alice.id));
            BEAST_EXPECT(!pq::verify(
                makeSlice(bob.pqKey),
                makeSlice(msg),
                makeSlice(*sig),
                &alice.id));
            BEAST_EXPECT(!pq::verify(
                makeSlice(alice.pqKey),
                makeSlice(msg),
                makeSlice(*bobSig),
                &alice.id));
        }
    }

    void
    testSingleSign(KeyType type)
    {
        testcase(
            std::string("Single-signed, ") +
            (type == KeyType::ed25519 ? "ed25519" : "secp256k1"));

        Signer const alice{"alice", type};
        Signer const mallory{"mallory", type};
        Rules const on = rulesWith(true);
        Rules const off = rulesWith(false);

        Bindings const none;
        Bindings const bound{{alice.id, alice.pqKey}};

        // --- classical only
        {
            auto const tx = signedTx(alice, false, false);
            BEAST_EXPECT(!tx.hasPQFields());
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkSign(canonical, off)));
            // a ledger that binds nothing to the key: still fine
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(none))));
            // a ledger that binds a key: the classical signature alone is
            // no longer enough
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(bound)),
                    "requires a post-quantum signature"));
        }

        // --- both signatures, key carried (the binding transaction)
        {
            auto const tx = signedTx(alice, true, true);
            BEAST_EXPECT(tx.hasPQFields());
            auto const keys = tx.inlinePQKeys();
            BEAST_EXPECT(
                keys.size() == 1 && keys[0].first == alice.id &&
                keys[0].second == alice.pqKey);

            // proves itself, with no ledger at all
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on)));
            // against a ledger with no binding (it will make one)
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(none))));
            // against a ledger that already binds this key
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(bound))));
            // against a ledger that binds another key
            Bindings const otherKey{{alice.id, mallory.pqKey}};
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(otherKey)),
                    "differs from the key bound"));

            // amendment disabled: refused, by both entry points
            BEAST_EXPECT(bad(tx.checkSign(canonical, off), "not enabled"));
            BEAST_EXPECT(bad(tx.checkPQSign(off), "not enabled"));
        }

        // --- both signatures, key not carried (the usual transaction)
        {
            auto const tx = signedTx(alice, true, false);
            BEAST_EXPECT(tx.hasPQFields());
            BEAST_EXPECT(tx.inlinePQKeys().empty());

            // Without a ledger there is nothing to verify it against, and
            // that is not an error here.
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(bound))));
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(none)),
                    "No post-quantum key is bound"));
            Bindings const otherKey{{alice.id, mallory.pqKey}};
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(otherKey)),
                    "Invalid post-quantum signature"));
        }

        // --- the post-quantum signature of one transaction on another
        {
            auto const one = signedTx(alice, true, false, 1);
            auto two = signedTx(alice, true, false, 2);
            two.setFieldVL(sfPQSignature, one.getFieldVL(sfPQSignature));
            BEAST_EXPECT(good(two.checkSign(canonical, on)));
            BEAST_EXPECT(
                bad(two.checkPQSign(on, lookupIn(bound)),
                    "Invalid post-quantum signature"));
        }

        // --- the post-quantum signature covers the classical signature
        {
            // Whoever can forge the classical half must not be able to
            // swap it for another classical signature and keep the
            // post-quantum half, or they could give someone else's
            // transaction a new ID. Any change to the classical signature
            // breaks the post-quantum one.
            auto tx = signedTx(alice, true, false);
            Blob sig = tx.getFieldVL(sfTxnSignature);
            sig.back() ^= 0x01;
            tx.setFieldVL(sfTxnSignature, sig);
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(bound)),
                    "Invalid post-quantum signature"));
        }

        // --- someone else's key carried with their signature
        {
            // Mallory cannot bind her key to Alice's classical key: the
            // key is a signing field, so Alice's classical signature does
            // not survive its being added or swapped.
            auto tx = signedTx(alice, false, false);
            tx.setFieldVL(sfPQPublicKey, mallory.pqKey);
            auto const data = [&tx] {
                Serializer s;
                s.add32(HashPrefix::txSign);
                tx.addWithoutSigningFields(s);
                return s.getData();
            }();
            auto const message = pq::signingData(
                makeSlice(data), makeSlice(tx.getFieldVL(sfTxnSignature)));
            tx.setFieldVL(
                sfPQSignature,
                *pq::sign(uov, mallory.pqSecret, makeSlice(message)));
            // her post-quantum signature is fine...
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(none))));
            // ...but the classical one no longer is
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
        }

        // --- malformed
        {
            auto tx = signedTx(alice, true, true);
            tx.makeFieldAbsent(sfPQSignature);
            BEAST_EXPECT(
                bad(tx.checkPQSign(on), "PQPublicKey without PQSignature"));
        }
        {
            auto tx = signedTx(alice, true, false);
            Blob sig = tx.getFieldVL(sfPQSignature);
            sig.pop_back();
            tx.setFieldVL(sfPQSignature, sig);
            BEAST_EXPECT(bad(tx.checkPQSign(on), "Malformed PQSignature"));
        }
        {
            auto tx = makeTx(alice.id, alice.pk.slice());
            Blob key = alice.pqKey;
            key[0] = 0x7f;
            tx.setFieldVL(sfPQPublicKey, key);
            tx.sign(alice.pk, alice.sk);
            BEAST_EXPECT(tx.signPQ(uov, alice.pqSecret));
            BEAST_EXPECT(bad(tx.checkPQSign(on), "Malformed PQPublicKey"));
            BEAST_EXPECT(tx.inlinePQKeys().empty());
        }

        // --- removal request: an empty key is not a key
        {
            auto tx = makeTx(alice.id, alice.pk.slice());
            tx.setFieldVL(sfPQPublicKey, Blob{});
            tx.sign(alice.pk, alice.sk);
            // without the post-quantum signature
            BEAST_EXPECT(
                bad(tx.checkPQSign(on), "PQPublicKey without PQSignature"));
            BEAST_EXPECT(tx.signPQ(uov, alice.pqSecret));
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(bound))));
            // nothing to remove: there is no key to verify against
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(none)),
                    "No post-quantum key is bound"));
        }
    }

    void
    testMultiSign()
    {
        testcase("Multi-signed");

        Signer const owner{"owner", KeyType::secp256k1};
        Signer const alice{"alice", KeyType::secp256k1};
        Signer const bob{"bob", KeyType::ed25519};
        Signer const mallory{"mallory", KeyType::secp256k1};
        Rules const on = rulesWith(true);
        Rules const off = rulesWith(false);

        STTx const base = makeTx(owner.id, Slice{});
        Bindings const none;
        Bindings const aliceBound{{alice.id, alice.pqKey}};
        Bindings const bothBound{{alice.id, alice.pqKey}, {bob.id, bob.pqKey}};

        // --- classical only
        {
            auto const tx = withSigners(
                base,
                {signerEntry(base, alice, false, false),
                 signerEntry(base, bob, false, false)});
            BEAST_EXPECT(!tx.hasPQFields());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkSign(canonical, off)));
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(none))));
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(aliceBound)),
                    "requires a post-quantum signature"));
        }

        // --- mixed: alice co-signs (already bound), bob is classical
        {
            auto const tx = withSigners(
                base,
                {signerEntry(base, alice, true, false),
                 signerEntry(base, bob, false, false)});
            BEAST_EXPECT(tx.hasPQFields());
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(aliceBound))));
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(bothBound)),
                    "requires a post-quantum signature"));
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, lookupIn(none)),
                    "No post-quantum key is bound"));
            BEAST_EXPECT(bad(tx.checkSign(canonical, off), "not enabled"));
        }

        // --- both bind in this transaction
        {
            auto const tx = withSigners(
                base,
                {signerEntry(base, alice, true, true),
                 signerEntry(base, bob, true, true)});
            auto const keys = tx.inlinePQKeys();
            BEAST_EXPECT(keys.size() == 2);
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(none))));
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(bothBound))));
        }

        // --- a key added to someone else's entry
        {
            // sfSigners is not a signing field, so anyone relaying this
            // transaction can edit an entry. Mallory adds her own key and a
            // valid signature by it to Alice's classical-only entry, hoping
            // to have her key bound to Alice's. A signer that carries a key
            // signs over it, so Alice's classical signature, made without
            // one, no longer verifies.
            STObject entry = signerEntry(base, alice, false, false);
            Serializer data = buildMultiSigningData(base, alice.id);
            data.addRaw(makeSlice(mallory.pqKey));
            auto const message = pq::signingData(
                data.slice(), makeSlice(entry.getFieldVL(sfTxnSignature)));
            entry.setFieldVL(sfPQPublicKey, mallory.pqKey);
            entry.setFieldVL(
                sfPQSignature,
                *pq::sign(uov, mallory.pqSecret, makeSlice(message)));

            auto const tx = withSigners(
                base, {std::move(entry), signerEntry(base, bob, false, false)});
            // Mallory's own signature is good...
            BEAST_EXPECT(good(tx.checkPQSign(on, lookupIn(none))));
            // ...and the transaction is not.
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
        }

        // --- a key stripped from an entry
        {
            STObject entry = signerEntry(base, alice, true, true);
            entry.makeFieldAbsent(sfPQPublicKey);
            auto const tx = withSigners(
                base, {std::move(entry), signerEntry(base, bob, false, false)});
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
        }

        // --- one classical key in two entries must bring one key
        {
            // The same classical key can sign for two signer accounts (as
            // the regular key of both). Give the two entries different
            // post-quantum keys.
            Signer const carol{"carol", KeyType::secp256k1};
            auto entryFor = [&](AccountID const& signerAccount,
                                Signer const& pqFrom) {
                Serializer data = buildMultiSigningData(base, signerAccount);
                data.addRaw(makeSlice(pqFrom.pqKey));
                auto const sig = ripple::sign(alice.pk, alice.sk, data.slice());
                STObject entry{sfSigner};
                entry.setAccountID(sfAccount, signerAccount);
                entry.setFieldVL(sfSigningPubKey, alice.pk.slice());
                entry.setFieldVL(sfTxnSignature, sig);
                entry.setFieldVL(sfPQPublicKey, pqFrom.pqKey);
                auto const message = pq::signingData(
                    data.slice(), Slice{sig.data(), sig.size()});
                entry.setFieldVL(
                    sfPQSignature,
                    *pq::sign(uov, pqFrom.pqSecret, makeSlice(message)));
                return entry;
            };

            auto const same = withSigners(
                base, {entryFor(bob.id, alice), entryFor(carol.id, alice)});
            BEAST_EXPECT(good(same.checkSign(canonical, on)));
            BEAST_EXPECT(same.inlinePQKeys().size() == 1);

            auto const differ = withSigners(
                base, {entryFor(bob.id, alice), entryFor(carol.id, mallory)});
            BEAST_EXPECT(bad(
                differ.checkSign(canonical, on), "Conflicting PQPublicKeys"));
        }

        // --- the fields belong in the entries, not on the transaction
        {
            STTx top = base;
            top.setFieldVL(sfPQSignature, Blob(135, 0));
            auto const tx = withSigners(
                top,
                {signerEntry(top, alice, false, false),
                 signerEntry(top, bob, false, false)});
            BEAST_EXPECT(
                bad(tx.checkPQSign(on), "transaction with no signing key"));
        }
    }

    void
    run() override
    {
        testEncodings();
        testDerivation();
        testPrimitive();
        testSingleSign(KeyType::secp256k1);
        testSingleSign(KeyType::ed25519);
        testMultiSign();
    }
};

BEAST_DEFINE_TESTSUITE(PQSignatures, protocol, ripple);

}  // namespace ripple
