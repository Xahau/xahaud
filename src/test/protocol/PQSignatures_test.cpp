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

    // A post-quantum signature by `signer`. Throws if it cannot be made, so
    // that a broken fixture is reported and not dereferenced.
    static Blob
    signR(Signer const& signer, Slice const& message)
    {
        auto sig = pq::sign(uov, signer.pqSecret, message);
        if (!sig)
            Throw<std::runtime_error>("pq::sign failed");
        return std::move(*sig);
    }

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

    // A ledger, as far as STTx::checkPQSign is concerned: which classical
    // keys have a post-quantum key bound, and that key.
    using Bindings = std::map<AccountID, Blob>;

    // Counts how often the key itself had to be fetched.
    int loads_ = 0;
    STTx::PQKeySource held_;

    STTx::PQKeySource const*
    in(Bindings const& bindings)
    {
        held_.bound =
            [&bindings](AccountID const& id) -> std::optional<uint256> {
            if (auto it = bindings.find(id); it != bindings.end())
                return pq::keyHash(makeSlice(it->second));
            return std::nullopt;
        };
        held_.load = [&bindings, this](
                         AccountID const& id,
                         uint256 const&) -> pq::ExpandedKey {
            ++loads_;
            if (auto it = bindings.find(id); it != bindings.end())
                return pq::expand(makeSlice(it->second));
            return nullptr;
        };
        held_.intact = nullptr;
        return &held_;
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

    // Single-signed by `s`: L, or LR, with or without the post-quantum key
    // appended to the SigningPubKey.
    static STTx
    signedTx(Signer const& s, bool pqSign, bool carryKey, std::uint32_t seq = 1)
    {
        STTx tx = carryKey
            ? makeTx(
                  s.id,
                  makeSlice(pq::join(s.pk.slice(), makeSlice(s.pqKey))),
                  seq)
            : makeTx(s.id, s.pk.slice(), seq);
        tx.sign(s.pk, s.sk);
        if (pqSign && !tx.signPQ(uov, s.pqSecret))
            Throw<std::runtime_error>("signPQ failed");
        return tx;
    }

    // The two halves of a slot's signature.
    static pq::SignatureParts
    halves(Signer const& s, Blob const& signature)
    {
        return pq::splitSignature(
            *publicKeyType(s.pk.slice()), makeSlice(signature));
    }

    static Blob
    toBlob(Slice const& s)
    {
        return Blob(s.data(), s.data() + s.size());
    }

    // One Signers entry for `tx`, made as a wallet would make it.
    static STObject
    signerEntry(STTx const& tx, Signer const& s, bool pqSign, bool carryKey)
    {
        Serializer data = buildMultiSigningData(tx, s.id);
        if (carryKey)
            // a signer that carries its key signs over it
            data.addRaw(makeSlice(s.pqKey));
        auto const sig = ripple::sign(s.pk, s.sk, data.slice());
        Slice const sigL{sig.data(), sig.size()};

        STObject entry{sfSigner};
        entry.setAccountID(sfAccount, s.id);
        entry.setFieldVL(
            sfSigningPubKey,
            carryKey ? pq::join(s.pk.slice(), makeSlice(s.pqKey))
                     : toBlob(s.pk.slice()));
        if (pqSign)
        {
            auto const message = pq::signingData(data.slice(), sigL);
            auto const sigR = signR(s, makeSlice(message));
            entry.setFieldVL(sfTxnSignature, pq::join(sigL, makeSlice(sigR)));
        }
        else
            entry.setFieldVL(sfTxnSignature, sigL);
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
        BEAST_EXPECT(pq::expandedKeyBytes(uov) == 321300);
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

        // --- the two halves of a SigningPubKey
        {
            Signer const alice{"alice", KeyType::secp256k1};
            Slice const l = alice.pk.slice();
            Blob const lr = pq::join(l, makeSlice(alice.pqKey));
            BEAST_EXPECT(lr.size() == 33 + 1 + 46591);

            auto const one = pq::splitSigningKey(l);
            BEAST_EXPECT(one && one->classical == l && one->pq.empty());
            auto const two = pq::splitSigningKey(makeSlice(lr));
            BEAST_EXPECT(
                two && two->classical == l &&
                two->pq == makeSlice(alice.pqKey));

            // not a classical key; too short; junk after the classical key;
            // a key of an unknown type; one byte too many
            BEAST_EXPECT(!pq::splitSigningKey(makeSlice(Blob(33, 0))));
            BEAST_EXPECT(!pq::splitSigningKey(Slice{l.data(), 32}));
            Blob junk = toBlob(l);
            junk.push_back(0x01);
            BEAST_EXPECT(!pq::splitSigningKey(makeSlice(junk)));
            Blob unknown = lr;
            unknown[33] = 0x7f;
            BEAST_EXPECT(!pq::splitSigningKey(makeSlice(unknown)));
            Blob longer = lr;
            longer.push_back(0);
            BEAST_EXPECT(!pq::splitSigningKey(makeSlice(longer)));

            // The classical half is taken only with the amendment, and only
            // from a field that splits; otherwise the field is returned as
            // it is, for the existing checks to refuse.
            BEAST_EXPECT(pq::classicalSigningKey(true, makeSlice(lr)) == l);
            BEAST_EXPECT(
                pq::classicalSigningKey(false, makeSlice(lr)) == makeSlice(lr));
            BEAST_EXPECT(
                pq::classicalSigningKey(true, makeSlice(unknown)) ==
                makeSlice(unknown));
            BEAST_EXPECT(pq::classicalSigningKey(true, l) == l);
        }

        // --- the two halves of a signature
        {
            Blob const r(135, 0xAB);

            // ed25519: 64 bytes, or 64 + 135
            Blob const ed(64, 0x11);
            auto p = pq::splitSignature(KeyType::ed25519, makeSlice(ed));
            BEAST_EXPECT(p.classical == makeSlice(ed) && p.pq.empty());
            Blob const edLR = pq::join(makeSlice(ed), makeSlice(r));
            p = pq::splitSignature(KeyType::ed25519, makeSlice(edLR));
            BEAST_EXPECT(p.classical == makeSlice(ed) && p.pq == makeSlice(r));
            // any other length is left whole
            Blob edOdd = edLR;
            edOdd.push_back(0);
            p = pq::splitSignature(KeyType::ed25519, makeSlice(edOdd));
            BEAST_EXPECT(p.classical == makeSlice(edOdd) && p.pq.empty());

            // secp256k1: the DER length byte says where the left half ends
            for (std::uint8_t body : {std::uint8_t{68}, std::uint8_t{70}})
            {
                Blob der(2 + body, 0x22);
                der[0] = 0x30;
                der[1] = body;
                p = pq::splitSignature(KeyType::secp256k1, makeSlice(der));
                BEAST_EXPECT(p.classical == makeSlice(der) && p.pq.empty());
                Blob const derLR = pq::join(makeSlice(der), makeSlice(r));
                p = pq::splitSignature(KeyType::secp256k1, makeSlice(derLR));
                BEAST_EXPECT(
                    p.classical == makeSlice(der) && p.pq == makeSlice(r));

                // a length byte that disagrees: left whole
                Blob wrong = derLR;
                wrong[1] = body - 1;
                p = pq::splitSignature(KeyType::secp256k1, makeSlice(wrong));
                BEAST_EXPECT(p.classical == makeSlice(wrong) && p.pq.empty());
                // not DER at all
                wrong = derLR;
                wrong[0] = 0x31;
                p = pq::splitSignature(KeyType::secp256k1, makeSlice(wrong));
                BEAST_EXPECT(p.classical == makeSlice(wrong) && p.pq.empty());
            }
        }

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
                makeSlice(alice.pqKey), makeSlice(msg), makeSlice(*sig)));
        }

        // salted: a second signature differs and verifies too
        auto const sig2 = pq::sign(uov, alice.pqSecret, makeSlice(msg));
        BEAST_EXPECT(sig2 && *sig2 != *sig);
        BEAST_EXPECT(
            sig2 &&
            pq::verify(
                makeSlice(alice.pqKey), makeSlice(msg), makeSlice(*sig2)));

        // wrong message, wrong key, damaged signature, wrong sizes
        Blob const other{'h', 'e', 'l', 'l', 'O'};
        BEAST_EXPECT(!pq::verify(
            makeSlice(alice.pqKey), makeSlice(other), makeSlice(*sig)));
        BEAST_EXPECT(
            !pq::verify(makeSlice(bob.pqKey), makeSlice(msg), makeSlice(*sig)));
        for (std::size_t at :
             {std::size_t{0}, std::size_t{60}, sig->size() - 1})
        {
            Blob damaged = *sig;
            damaged[at] ^= 0x01;
            BEAST_EXPECT(!pq::verify(
                makeSlice(alice.pqKey), makeSlice(msg), makeSlice(damaged)));
        }
        Blob shortSig(sig->begin(), sig->end() - 1);
        BEAST_EXPECT(!pq::verify(
            makeSlice(alice.pqKey), makeSlice(msg), makeSlice(shortSig)));
        Blob shortKey(alice.pqKey.begin(), alice.pqKey.end() - 1);
        BEAST_EXPECT(
            !pq::verify(makeSlice(shortKey), makeSlice(msg), makeSlice(*sig)));

        // The caches are addressed by the fingerprint of the key, so one
        // key can never answer for another. Alternate two keys.
        auto const bobSig = pq::sign(uov, bob.pqSecret, makeSlice(msg));
        if (!BEAST_EXPECT(bobSig))
            return;
        for (int i = 0; i < 3; ++i)
        {
            BEAST_EXPECT(pq::verify(
                makeSlice(alice.pqKey), makeSlice(msg), makeSlice(*sig)));
            BEAST_EXPECT(pq::verify(
                makeSlice(bob.pqKey), makeSlice(msg), makeSlice(*bobSig)));
            BEAST_EXPECT(!pq::verify(
                makeSlice(bob.pqKey), makeSlice(msg), makeSlice(*sig)));
            BEAST_EXPECT(!pq::verify(
                makeSlice(alice.pqKey), makeSlice(msg), makeSlice(*bobSig)));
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

        // --- L
        {
            auto const tx = signedTx(alice, false, false);
            BEAST_EXPECT(!tx.usesPQSignatures());
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkSign(canonical, off)));
            // a ledger that binds nothing to the key: still fine
            BEAST_EXPECT(good(tx.checkPQSign(on, in(none))));
            // a ledger that binds a key: the classical signature alone is
            // no longer enough
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, in(bound)),
                    "requires a post-quantum signature"));
        }

        // --- LR, key carried (the binding transaction)
        {
            auto const tx = signedTx(alice, true, true);
            BEAST_EXPECT(tx.usesPQSignatures());
            BEAST_EXPECT(
                tx.getFieldVL(sfSigningPubKey) ==
                pq::join(alice.pk.slice(), makeSlice(alice.pqKey)));
            auto const keys = tx.inlinePQKeys();
            BEAST_EXPECT(
                keys.size() == 1 && keys[0].first == alice.id &&
                keys[0].second == alice.pqKey);

            // proves itself, with no ledger at all
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on)));
            // against a ledger with no binding (it will make one)
            BEAST_EXPECT(good(tx.checkPQSign(on, in(none))));
            // against a ledger that already binds this key
            BEAST_EXPECT(good(tx.checkPQSign(on, in(bound))));
            // against a ledger that binds another key
            Bindings const otherKey{{alice.id, mallory.pqKey}};
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, in(otherKey)),
                    "differs from the key bound"));

            // Without the amendment nothing is split: the field is not a
            // public key, exactly as before.
            BEAST_EXPECT(
                bad(tx.checkSign(canonical, off), "Invalid signature"));
        }

        // --- LR, key not carried (the usual transaction)
        {
            auto const tx = signedTx(alice, true, false);
            BEAST_EXPECT(tx.usesPQSignatures());
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(tx.getFieldVL(sfSigningPubKey).size() == 33);
            auto const sig = tx.getFieldVL(sfTxnSignature);
            auto const parts = halves(alice, sig);
            BEAST_EXPECT(parts.pq.size() == 135);
            BEAST_EXPECT(parts.classical.size() + 135 == sig.size());

            // Without a ledger there is nothing to verify the right half
            // against, and that is not an error here.
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on, in(bound))));
            BEAST_EXPECT(bad(
                tx.checkPQSign(on, in(none)), "No post-quantum key is bound"));
            Bindings const otherKey{{alice.id, mallory.pqKey}};
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, in(otherKey)),
                    "Invalid post-quantum signature"));

            // Without the amendment the signature is not split and is
            // simply not a signature.
            BEAST_EXPECT(
                bad(tx.checkSign(canonical, off), "Invalid signature"));
        }

        // --- the right half of one transaction's signature on another
        {
            auto const one = signedTx(alice, true, false, 1);
            auto two = signedTx(alice, true, false, 2);
            auto const sigOne = one.getFieldVL(sfTxnSignature);
            auto const sigTwo = two.getFieldVL(sfTxnSignature);
            two.setFieldVL(
                sfTxnSignature,
                pq::join(
                    halves(alice, sigTwo).classical, halves(alice, sigOne).pq));
            BEAST_EXPECT(good(two.checkSign(canonical, on)));
            BEAST_EXPECT(
                bad(two.checkPQSign(on, in(bound)),
                    "Invalid post-quantum signature"));
        }

        // --- the right half covers the left half
        {
            // Whoever can forge the classical half must not be able to
            // swap it for another classical signature and keep the
            // post-quantum half, or they could give someone else's
            // transaction a new ID. Any change to the left half breaks the
            // right one.
            auto tx = signedTx(alice, true, false);
            Blob sig = tx.getFieldVL(sfTxnSignature);
            sig[sig.size() - 135 - 1] ^= 0x01;  // last byte of the left half
            tx.setFieldVL(sfTxnSignature, sig);
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, in(bound)),
                    "Invalid post-quantum signature"));
        }

        // --- someone else's key appended, with their signature
        {
            // Mallory cannot bind her key to Alice's classical key. The
            // SigningPubKey is a signing field, so Alice's classical
            // signature does not survive a key being appended to it.
            auto tx = signedTx(alice, false, false);
            Blob const sigL = tx.getFieldVL(sfTxnSignature);
            tx.setFieldVL(
                sfSigningPubKey,
                pq::join(alice.pk.slice(), makeSlice(mallory.pqKey)));
            auto const data = [&tx] {
                Serializer s;
                s.add32(HashPrefix::txSign);
                tx.addWithoutSigningFields(s);
                return s.getData();
            }();
            auto const message =
                pq::signingData(makeSlice(data), makeSlice(sigL));
            auto const sigR = signR(mallory, makeSlice(message));
            tx.setFieldVL(
                sfTxnSignature, pq::join(makeSlice(sigL), makeSlice(sigR)));
            // her post-quantum signature is fine...
            BEAST_EXPECT(good(tx.checkPQSign(on, in(none))));
            // ...but the classical one no longer is
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
        }

        // --- a key appended and no right half on the signature
        {
            STTx tx = makeTx(
                alice.id,
                makeSlice(pq::join(alice.pk.slice(), makeSlice(alice.pqKey))));
            tx.sign(alice.pk, alice.sk);
            BEAST_EXPECT(tx.usesPQSignatures());
            BEAST_EXPECT(
                bad(tx.checkPQSign(on),
                    "post-quantum key without a post-quantum signature"));
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "without"));
        }

        // --- a right half of the wrong length is not a right half
        {
            auto tx = signedTx(alice, true, false);
            Blob sig = tx.getFieldVL(sfTxnSignature);
            sig.pop_back();
            tx.setFieldVL(sfTxnSignature, sig);
            BEAST_EXPECT(!tx.usesPQSignatures());
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
        }

        // --- something that is not a key appended to the classical key
        {
            Blob key = alice.pqKey;
            key[0] = 0x7f;
            STTx tx = makeTx(
                alice.id,
                makeSlice(pq::join(alice.pk.slice(), makeSlice(key))));
            tx.sign(alice.pk, alice.sk);
            BEAST_EXPECT(!tx.usesPQSignatures());
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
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
            BEAST_EXPECT(!tx.usesPQSignatures());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkSign(canonical, off)));
            BEAST_EXPECT(good(tx.checkPQSign(on, in(none))));
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, in(aliceBound)),
                    "requires a post-quantum signature"));
        }

        // --- mixed: alice signs LR (already bound), bob signs L
        {
            auto const tx = withSigners(
                base,
                {signerEntry(base, alice, true, false),
                 signerEntry(base, bob, false, false)});
            BEAST_EXPECT(tx.usesPQSignatures());
            BEAST_EXPECT(tx.inlinePQKeys().empty());
            BEAST_EXPECT(good(tx.checkSign(canonical, on)));
            BEAST_EXPECT(good(tx.checkPQSign(on, in(aliceBound))));
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, in(bothBound)),
                    "requires a post-quantum signature"));
            BEAST_EXPECT(bad(
                tx.checkPQSign(on, in(none)), "No post-quantum key is bound"));
            BEAST_EXPECT(
                bad(tx.checkSign(canonical, off), "Invalid signature"));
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
            BEAST_EXPECT(good(tx.checkPQSign(on, in(none))));
            BEAST_EXPECT(good(tx.checkPQSign(on, in(bothBound))));
            // An entry is still exactly Account, SigningPubKey,
            // TxnSignature.
            for (auto const& e : tx.getFieldArray(sfSigners))
                BEAST_EXPECT(e.getCount() == 3);
        }

        // --- a key appended to someone else's entry
        {
            // sfSigners is not a signing field, so anyone relaying this
            // transaction can edit an entry. Mallory appends her own key to
            // the SigningPubKey of Alice's classical-only entry, and a
            // valid signature by it to the TxnSignature, hoping to have her
            // key bound to Alice's. A signer that carries a key signs over
            // it, so Alice's classical signature, made without one, no
            // longer verifies.
            STObject entry = signerEntry(base, alice, false, false);
            Blob const sigL = entry.getFieldVL(sfTxnSignature);
            Serializer data = buildMultiSigningData(base, alice.id);
            data.addRaw(makeSlice(mallory.pqKey));
            auto const message = pq::signingData(data.slice(), makeSlice(sigL));
            auto const sigR = signR(mallory, makeSlice(message));
            entry.setFieldVL(
                sfSigningPubKey,
                pq::join(alice.pk.slice(), makeSlice(mallory.pqKey)));
            entry.setFieldVL(
                sfTxnSignature, pq::join(makeSlice(sigL), makeSlice(sigR)));

            auto const tx = withSigners(
                base, {std::move(entry), signerEntry(base, bob, false, false)});
            // Mallory's own signature is good...
            BEAST_EXPECT(good(tx.checkPQSign(on, in(none))));
            // ...and the transaction is not.
            BEAST_EXPECT(bad(tx.checkSign(canonical, on), "Invalid signature"));
        }

        // --- a key stripped from an entry
        {
            STObject entry = signerEntry(base, alice, true, true);
            entry.setFieldVL(sfSigningPubKey, alice.pk.slice());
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
                Slice const sigL{sig.data(), sig.size()};
                auto const message = pq::signingData(data.slice(), sigL);
                auto const sigR = signR(pqFrom, makeSlice(message));

                STObject entry{sfSigner};
                entry.setAccountID(sfAccount, signerAccount);
                entry.setFieldVL(
                    sfSigningPubKey,
                    pq::join(alice.pk.slice(), makeSlice(pqFrom.pqKey)));
                entry.setFieldVL(
                    sfTxnSignature, pq::join(sigL, makeSlice(sigR)));
                return entry;
            };

            auto const same = withSigners(
                base, {entryFor(bob.id, alice), entryFor(carol.id, alice)});
            BEAST_EXPECT(good(same.checkSign(canonical, on)));
            BEAST_EXPECT(same.inlinePQKeys().size() == 1);

            auto const differ = withSigners(
                base, {entryFor(bob.id, alice), entryFor(carol.id, mallory)});
            BEAST_EXPECT(
                bad(differ.checkSign(canonical, on),
                    "Conflicting post-quantum keys"));
        }
    }

    void
    testCaches()
    {
        testcase("Memo, expanded keys, loader");

        // Signers nobody else in this suite uses, so nothing about them is
        // cached yet.
        Signer const dave{"dave-caches", KeyType::secp256k1};
        Signer const erin{"erin-caches", KeyType::ed25519};
        Rules const on = rulesWith(true);
        Bindings const bound{{dave.id, dave.pqKey}, {erin.id, erin.pqKey}};

        auto const one = signedTx(dave, true, false, 1);
        auto const two = signedTx(dave, true, false, 2);
        auto const three = signedTx(dave, true, false, 3);
        auto const other = signedTx(erin, true, false, 1);

        // First check of the first transaction: the key is in no cache, so
        // it is fetched, once.
        loads_ = 0;
        auto before = pq::cacheStats();
        BEAST_EXPECT(good(one.checkPQSign(on, in(bound))));
        auto after = pq::cacheStats();
        BEAST_EXPECT(loads_ == 1);
        BEAST_EXPECT(after.loads == before.loads + 1);

        // The same transaction again (as on each later application): the
        // verification is remembered. Nothing is fetched or verified.
        before = after;
        BEAST_EXPECT(good(one.checkPQSign(on, in(bound))));
        BEAST_EXPECT(good(one.checkPQSign(on, in(bound))));
        after = pq::cacheStats();
        BEAST_EXPECT(loads_ == 1);
        BEAST_EXPECT(after.memoHits == before.memoHits + 2);
        BEAST_EXPECT(after.loads == before.loads);
        BEAST_EXPECT(after.expandedHits == before.expandedHits);

        // Another transaction by the same key: verified, with the expanded
        // key already in memory.
        before = after;
        BEAST_EXPECT(good(two.checkPQSign(on, in(bound))));
        after = pq::cacheStats();
        BEAST_EXPECT(loads_ == 1);
        BEAST_EXPECT(after.expandedHits == before.expandedHits + 1);
        BEAST_EXPECT(after.loads == before.loads);

        // A failure is not remembered: it fails again, by verifying again.
        {
            auto bad2 = signedTx(dave, true, false, 9);
            Blob sig = bad2.getFieldVL(sfTxnSignature);
            sig.back() ^= 0x01;
            bad2.setFieldVL(sfTxnSignature, sig);
            before = pq::cacheStats();
            BEAST_EXPECT(
                bad(bad2.checkPQSign(on, in(bound)),
                    "Invalid post-quantum signature"));
            BEAST_EXPECT(
                bad(bad2.checkPQSign(on, in(bound)),
                    "Invalid post-quantum signature"));
            after = pq::cacheStats();
            BEAST_EXPECT(after.memoHits == before.memoHits);
            BEAST_EXPECT(after.expandedHits == before.expandedHits + 2);
        }

        // Room for one expanded key: Erin's pushes Dave's out, and Dave's
        // next transaction fetches it again.
        pq::setExpandedCacheEntries(1);
        BEAST_EXPECT(good(other.checkPQSign(on, in(bound))));
        BEAST_EXPECT(loads_ == 2);
        BEAST_EXPECT(good(three.checkPQSign(on, in(bound))));
        BEAST_EXPECT(loads_ == 3);
        // ...but what was verified before is still remembered.
        BEAST_EXPECT(good(one.checkPQSign(on, in(bound))));
        BEAST_EXPECT(loads_ == 3);

        // A key that is bound, in no cache, and that the source cannot
        // supply: refused, and said to be unavailable rather than invalid.
        {
            Signer const frank{"frank-caches", KeyType::secp256k1};
            auto const tx = signedTx(frank, true, false);
            STTx::PQKeySource source;
            source.bound = [&](AccountID const&) -> std::optional<uint256> {
                return pq::keyHash(makeSlice(frank.pqKey));
            };
            source.load = [](AccountID const&,
                             uint256 const&) -> pq::ExpandedKey {
                return nullptr;
            };
            BEAST_EXPECT(
                bad(tx.checkPQSign(on, &source), "could not be loaded"));
        }

        // The cheap check, as run at ingress before the classical
        // signature is verified. It never loads a key.
        {
            auto const cheap = STTx::PQCheck::cheap;
            Signer const gina{"gina-caches", KeyType::ed25519};
            Bindings const b{{dave.id, dave.pqKey}, {gina.id, gina.pqKey}};
            pq::setExpandedCacheEntries(128);

            // Gina's key is in memory nowhere. A good signature and a bad
            // one are both left alone...
            auto const fine = signedTx(gina, true, false, 1);
            auto broken = signedTx(gina, true, false, 2);
            {
                Blob sig = broken.getFieldVL(sfTxnSignature);
                sig.back() ^= 0x01;
                broken.setFieldVL(sfTxnSignature, sig);
            }
            loads_ = 0;
            BEAST_EXPECT(good(fine.checkPQSign(on, in(b), cheap)));
            BEAST_EXPECT(good(broken.checkPQSign(on, in(b), cheap)));
            BEAST_EXPECT(loads_ == 0);

            // ...but what the binding record alone decides is decided: a
            // bound key signing alone, and a carried key that is not the
            // bound one.
            BEAST_EXPECT(
                bad(signedTx(gina, false, false).checkPQSign(on, in(b), cheap),
                    "requires a post-quantum signature"));
            {
                Bindings const other{{gina.id, dave.pqKey}};
                BEAST_EXPECT(
                    bad(signedTx(gina, true, true)
                            .checkPQSign(on, in(other), cheap),
                        "differs from the key bound"));
            }
            {
                Bindings const nobody;
                BEAST_EXPECT(
                    bad(fine.checkPQSign(on, in(nobody), cheap),
                        "No post-quantum key is bound"));
                // a carried key for an unbound signer is not cheap: left
                BEAST_EXPECT(good(signedTx(gina, true, true)
                                      .checkPQSign(on, in(nobody), cheap)));
            }
            BEAST_EXPECT(loads_ == 0);

            // The full check loads the key. After that the cheap check
            // does verify: the bad signature is refused without a load,
            // and the good one is answered from the memo.
            BEAST_EXPECT(good(fine.checkPQSign(on, in(b))));
            BEAST_EXPECT(loads_ == 1);
            BEAST_EXPECT(
                bad(broken.checkPQSign(on, in(b), cheap),
                    "Invalid post-quantum signature"));
            BEAST_EXPECT(good(fine.checkPQSign(on, in(b), cheap)));
            BEAST_EXPECT(loads_ == 1);
        }

        // A failure is final only if the key is what was stored. A source
        // that keeps keys somewhere they can be damaged is asked, and if
        // it says the key was damaged the check is repeated with a key
        // loaded afresh.
        {
            Signer const hank{"hank-caches", KeyType::secp256k1};
            Signer const ivan{"ivan-caches", KeyType::secp256k1};
            auto const tx = signedTx(hank, true, false, 1);

            int loads = 0;
            int asked = 0;
            STTx::PQKeySource source;
            source.bound = [&](AccountID const&) -> std::optional<uint256> {
                return pq::keyHash(makeSlice(hank.pqKey));
            };
            // The first load returns the wrong key, as a damaged store
            // would; the second returns the right one.
            source.load = [&](AccountID const&,
                              uint256 const&) -> pq::ExpandedKey {
                return pq::expand(
                    makeSlice(++loads == 1 ? ivan.pqKey : hank.pqKey));
            };
            source.intact = [&](AccountID const&,
                                uint256 const&,
                                pq::ExpandedKey const&) {
                ++asked;
                return false;
            };
            BEAST_EXPECT(good(tx.checkPQSign(on, &source)));
            BEAST_EXPECT(loads == 2);
            BEAST_EXPECT(asked == 1);

            // A genuinely bad signature against an intact key: asked once,
            // not reloaded, and refused.
            auto bad2 = signedTx(hank, true, false, 2);
            Blob sig = bad2.getFieldVL(sfTxnSignature);
            sig.back() ^= 0x01;
            bad2.setFieldVL(sfTxnSignature, sig);
            source.intact = [&](AccountID const&,
                                uint256 const&,
                                pq::ExpandedKey const&) {
                ++asked;
                return true;
            };
            BEAST_EXPECT(
                bad(bad2.checkPQSign(on, &source),
                    "Invalid post-quantum signature"));
            BEAST_EXPECT(loads == 2);
            BEAST_EXPECT(asked == 2);
        }

        // Expanding by hand gives what verification uses.
        BEAST_EXPECT(pq::expandedKeyBytes(pq::KeyType::uovIp) == 321300);
        BEAST_EXPECT(pq::expand(makeSlice(dave.pqKey)) != nullptr);
        BEAST_EXPECT(pq::expand(Slice{dave.pqKey.data(), 100}) == nullptr);
        BEAST_EXPECT(
            pq::findExpanded(pq::keyHash(makeSlice(dave.pqKey))) != nullptr);

        pq::setExpandedCacheEntries(128);

        // The fingerprint is the SHA-512Half of the encoded key.
        BEAST_EXPECT(
            pq::keyHash(makeSlice(dave.pqKey)) ==
            sha512Half(makeSlice(dave.pqKey)));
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
        testCaches();
    }
};

BEAST_DEFINE_TESTSUITE(PQSignatures, protocol, ripple);

}  // namespace ripple
