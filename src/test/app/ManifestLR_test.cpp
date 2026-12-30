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

#include <xrpld/app/misc/Manifest.h>
#include <xrpld/app/misc/ValidatorKeys.h>
#include <xrpld/app/misc/ValidatorList.h>
#include <xrpld/core/Config.h>
#include <xrpld/core/ConfigSections.h>
#include <xrpld/core/TimeKeeper.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/base64.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/STValidation.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/digest.h>

#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace ripple {
namespace test {

/** Post-quantum keys on validator and publisher keys (featurePQSignatures):
    L and LR manifests, what the manifest cache then demands of a master key
    and of an ephemeral key, validations, the validator token, and the
    publisher keys of a validator list.

    Everything here is signed for real. Nothing needs a ledger; the on-ledger
    rules are tested in SetManifest_test.
*/
class ManifestLR_test : public beast::unit_test::suite
{
    static constexpr std::uint32_t revocation =
        std::numeric_limits<std::uint32_t>::max();

    /// A post-quantum key pair, made from a fixed seed.
    struct Right
    {
        pq::SecretSeed secret;
        Blob key;

        explicit Right(std::uint8_t n)
            : secret(makeSlice(Blob(32, n)))
            , key(*pq::derivePublicKey(pq::KeyType::uovIp, secret))
        {
        }

        uint256
        hash() const
        {
            return pq::keyHash(makeSlice(key));
        }
    };

    /// A classical key pair.
    struct Left
    {
        PublicKey pk;
        SecretKey sk;

        explicit Left(std::pair<PublicKey, SecretKey> const& kp)
            : pk(kp.first), sk(kp.second)
        {
        }

        explicit Left(KeyType type) : Left(randomKeyPair(type))
        {
        }
    };

    /// What can be wrong with the manifest makeManifest() is asked for.
    enum class Flaw {
        none,
        badMasterRight,   // master's post-quantum signature altered
        badSigningRight,  // ephemeral post-quantum signature altered
        noMasterRight,    // master signature left classical
    };

    static Blob
    keyField(Left const& left, Right const* right)
    {
        if (right)
            return pq::join(left.pk.slice(), makeSlice(right->key));
        return Blob(left.pk.slice().begin(), left.pk.slice().end());
    }

    /** A manifest: L if `masterRight` and `signingRight` are null, LR if
        neither is, and neither of those (so not a manifest) if one is. A
        revocation if `signing` is null.
    */
    static std::string
    makeManifest(
        Left const& master,
        Right const* masterRight,
        Left const* signing,
        Right const* signingRight,
        std::uint32_t seq,
        Flaw flaw = Flaw::none)
    {
        STObject st(sfGeneric);
        st[sfSequence] = seq;
        st.setFieldVL(sfPublicKey, keyField(master, masterRight));
        if (signing)
            st.setFieldVL(sfSigningPubKey, keyField(*signing, signingRight));

        // What every key signs. The key fields are in it as they stand.
        Serializer ss;
        ss.add32(HashPrefix::manifest);
        st.addWithoutSigningFields(ss);

        auto const signature =
            [&ss](Left const& left, Right const* right, bool damage) {
                auto const l = ripple::sign(left.pk, left.sk, ss.slice());
                Blob sig(l.data(), l.data() + l.size());
                if (right)
                {
                    sig = *pq::cosign(
                        pq::KeyType::uovIp,
                        right->secret,
                        ss.slice(),
                        makeSlice(sig));
                    if (damage)
                        sig.back() ^= 1;
                }
                return sig;
            };

        if (signing)
            st.setFieldVL(
                sfSignature,
                signature(
                    *signing, signingRight, flaw == Flaw::badSigningRight));
        st.setFieldVL(
            sfMasterSignature,
            signature(
                master,
                flaw == Flaw::noMasterRight ? nullptr : masterRight,
                flaw == Flaw::badMasterRight));

        Serializer s;
        st.add(s);
        return std::string(static_cast<char const*>(s.data()), s.size());
    }

    /// The two-part signature of a digest, as a validator makes it.
    static Blob
    cosignDigest(Left const& left, Right const& right, uint256 const& digest)
    {
        auto const l = signDigest(left.pk, left.sk, digest);
        return *pq::cosign(
            pq::KeyType::uovIp,
            right.secret,
            Slice{digest.data(), digest.size()},
            Slice{l.data(), l.size()});
    }

    // Made once: generating a key is the slow part.
    Right const masterRight_{1};
    Right const signingRight_{2};
    Right const signingRight2_{3};
    Right const otherRight_{4};

    void
    testManifest(KeyType masterType)
    {
        testcase(
            std::string("LR manifest, ") + to_string(masterType) +
            " master: parse and "
            "verify");

        Left const master(masterType);
        Left const eph(KeyType::secp256k1);

        {
            auto const m = deserializeManifest(
                makeManifest(master, nullptr, &eph, nullptr, 1));
            if (BEAST_EXPECT(m))
            {
                BEAST_EXPECT(!m->isLR() && m->verify());
                BEAST_EXPECT(m->getMasterPQKey().empty());
                BEAST_EXPECT(m->getSigningPQKey().empty());
                BEAST_EXPECT(deserializeClassicalManifest(m->serialized));
            }
        }

        auto const lr =
            makeManifest(master, &masterRight_, &eph, &signingRight_, 2);
        {
            auto const m = deserializeManifest(lr);
            if (BEAST_EXPECT(m))
            {
                BEAST_EXPECT(m->isLR() && m->verify());

                // The identities are the classical keys, as ever.
                BEAST_EXPECT(m->masterKey == master.pk);
                BEAST_EXPECT(m->signingKey == eph.pk);

                BEAST_EXPECT(m->masterPQKeyHash == masterRight_.hash());
                BEAST_EXPECT(m->signingPQKeyHash == signingRight_.hash());
                BEAST_EXPECT(m->getMasterPQKey() == masterRight_.key);
                BEAST_EXPECT(m->getSigningPQKey() == signingRight_.key);
            }

            // Where a manifest has to be classical, it is not one.
            BEAST_EXPECT(!deserializeClassicalManifest(lr));
        }

        // L or LR, never half of each.
        BEAST_EXPECT(!deserializeManifest(
            makeManifest(master, &masterRight_, &eph, nullptr, 2)));
        BEAST_EXPECT(!deserializeManifest(
            makeManifest(master, nullptr, &eph, &signingRight_, 2)));

        // The two post-quantum keys cannot be the same, as the two
        // classical ones cannot.
        BEAST_EXPECT(!deserializeManifest(
            makeManifest(master, &masterRight_, &eph, &masterRight_, 2)));

        // Each of the four signatures is needed.
        for (auto flaw :
             {Flaw::badMasterRight, Flaw::badSigningRight, Flaw::noMasterRight})
        {
            auto const m = deserializeManifest(makeManifest(
                master, &masterRight_, &eph, &signingRight_, 2, flaw));
            BEAST_EXPECT(m && !m->verify());
        }

        // Naming a post-quantum key is not the same as holding it.
        {
            Right forged{9};
            forged.key = masterRight_.key;
            auto const m = deserializeManifest(
                makeManifest(master, &forged, &eph, &signingRight_, 2));
            BEAST_EXPECT(m && !m->verify());
        }

        // A revocation has only the master's pair.
        {
            auto const m = deserializeManifest(makeManifest(
                master, &masterRight_, nullptr, nullptr, revocation));
            if (BEAST_EXPECT(m))
            {
                BEAST_EXPECT(m->isLR() && m->revoked() && m->verify());
                BEAST_EXPECT(!m->signingPQKeyHash);
            }
        }
    }

    void
    testCache(KeyType masterType)
    {
        testcase(
            std::string("LR manifest, ") + to_string(masterType) +
            " master: cache rules");

        using D = ManifestDisposition;

        Left const master(masterType);
        Left const eph(KeyType::secp256k1);
        Left const eph2(KeyType::secp256k1);
        Left const eph3(KeyType::secp256k1);

        auto const lr =
            makeManifest(master, &masterRight_, &eph2, &signingRight_, 2);
        auto const digest = sha512Half(std::string("signed by a validator"));

        ManifestCache cache;
        auto const apply = [&cache](
                               std::string const& s,
                               ManifestSource source = ManifestSource::list) {
            return cache.applyManifest(*deserializeManifest(s), source);
        };

        // A classical manifest: its ephemeral key signs alone, and only
        // alone.
        BEAST_EXPECT(
            apply(makeManifest(master, nullptr, &eph, nullptr, 5)) ==
            D::accepted);
        BEAST_EXPECT(!cache.getMasterPQKeyHash(master.pk));
        {
            auto const l = signDigest(eph.pk, eph.sk, digest);
            BEAST_EXPECT(
                cache.verifyDigest(eph.pk, digest, Slice{l.data(), l.size()}));
            BEAST_EXPECT(!cache.verifyDigest(
                eph.pk,
                digest,
                makeSlice(cosignDigest(eph, signingRight_, digest))));
        }

        // An LR manifest replaces it, though its sequence is lower.
        BEAST_EXPECT(apply(lr) == D::accepted);
        BEAST_EXPECT(cache.getSequence(master.pk) == 2u);
        BEAST_EXPECT(
            cache.getMasterPQKeyHash(master.pk) == masterRight_.hash());
        BEAST_EXPECT(cache.getSigningKey(master.pk) == eph2.pk);
        BEAST_EXPECT(cache.getMasterKey(eph.pk) == eph.pk);
        BEAST_EXPECT(apply(lr) == D::stale);

        // From here the master key cannot sign alone. An older classical
        // manifest is merely stale; a newer one, a revocation included, is
        // not something this master key can make any more.
        BEAST_EXPECT(
            apply(makeManifest(master, nullptr, &eph, nullptr, 1)) == D::stale);
        BEAST_EXPECT(
            apply(makeManifest(master, nullptr, &eph3, nullptr, 9)) ==
            D::invalid);
        BEAST_EXPECT(
            apply(makeManifest(
                master, nullptr, nullptr, nullptr, revocation)) == D::invalid);
        BEAST_EXPECT(!cache.revoked(master.pk));

        // Nor can it take another post-quantum key, from an equal source.
        BEAST_EXPECT(
            apply(makeManifest(
                master, &otherRight_, &eph3, &signingRight2_, 9)) ==
            D::invalid);
        BEAST_EXPECT(cache.getSequence(master.pk) == 2u);

        // What the bound ephemeral key signs has to be two-part, and the
        // second part by the key its manifest binds.
        {
            auto const l = signDigest(eph2.pk, eph2.sk, digest);
            BEAST_EXPECT(!cache.verifyDigest(
                eph2.pk, digest, Slice{l.data(), l.size()}));

            auto const good = cosignDigest(eph2, signingRight_, digest);
            BEAST_EXPECT(cache.verifyDigest(eph2.pk, digest, makeSlice(good)));
            BEAST_EXPECT(cache.verifyDigest(eph2.pk, digest, makeSlice(good)));

            auto bad = good;
            bad.back() ^= 1;
            BEAST_EXPECT(!cache.verifyDigest(eph2.pk, digest, makeSlice(bad)));

            BEAST_EXPECT(!cache.verifyDigest(
                eph2.pk,
                digest,
                makeSlice(cosignDigest(eph2, otherRight_, digest))));

            // Why a signature was refused is reported apart from whether
            // it was. A good classical part refused for its form or its
            // second part is this cache's verdict: a cache that holds no
            // manifest for the key accepts the same bytes (below), so the
            // peer that relays them is not the source of a bad signature.
            bool classicalGood = false;
            BEAST_EXPECT(!cache.verifyDigest(
                eph2.pk,
                digest,
                Slice{l.data(), l.size()},
                true,
                &classicalGood));
            BEAST_EXPECT(classicalGood);

            classicalGood = false;
            BEAST_EXPECT(!cache.verifyDigest(
                eph2.pk, digest, makeSlice(bad), true, &classicalGood));
            BEAST_EXPECT(classicalGood);
            {
                ManifestCache empty;
                BEAST_EXPECT(
                    empty.verifyDigest(eph2.pk, digest, makeSlice(bad)));
                BEAST_EXPECT(empty.verifyDigest(
                    eph2.pk, digest, Slice{l.data(), l.size()}));
            }

            classicalGood = false;
            BEAST_EXPECT(cache.verifyDigest(
                eph2.pk, digest, makeSlice(good), true, &classicalGood));
            BEAST_EXPECT(classicalGood);

            // A classical part that does not verify is a bad signature
            // for everyone.
            auto badLeft = good;
            badLeft[10] ^= 1;
            classicalGood = true;
            BEAST_EXPECT(!cache.verifyDigest(
                eph2.pk, digest, makeSlice(badLeft), true, &classicalGood));
            BEAST_EXPECT(!classicalGood);
        }

        // A key no manifest names: the classical part decides.
        {
            Left const stranger(KeyType::secp256k1);
            auto const l = signDigest(stranger.pk, stranger.sk, digest);
            BEAST_EXPECT(cache.verifyDigest(
                stranger.pk, digest, Slice{l.data(), l.size()}));
            BEAST_EXPECT(cache.verifyDigest(
                stranger.pk,
                digest,
                makeSlice(cosignDigest(stranger, signingRight_, digest))));

            Blob bad(l.data(), l.data() + l.size());
            bad[10] ^= 1;
            bool classicalGood = true;
            BEAST_EXPECT(!cache.verifyDigest(
                stranger.pk, digest, makeSlice(bad), true, &classicalGood));
            BEAST_EXPECT(!classicalGood);
        }

        // The master key is no manifest's signing key either, but it is not
        // a stranger: a validator is trusted by its master key, so what
        // that key signs directly counts as the validator's. Held LR, it
        // has handed signing to the pair its manifest names, and the
        // classical master key is not enough to sign in its place, with or
        // without a second part.
        {
            std::string const data = "signed by the master key";
            auto const l = ripple::sign(master.pk, master.sk, makeSlice(data));
            Slice const ls{l.data(), l.size()};
            BEAST_EXPECT(!cache.verify(master.pk, makeSlice(data), ls));
            BEAST_EXPECT(!cache.verify(
                master.pk,
                makeSlice(data),
                makeSlice(*pq::cosign(
                    pq::KeyType::uovIp,
                    masterRight_.secret,
                    makeSlice(data),
                    ls))));

            if (masterType == KeyType::secp256k1)
            {
                auto const d = signDigest(master.pk, master.sk, digest);
                BEAST_EXPECT(!cache.verifyDigest(
                    master.pk, digest, Slice{d.data(), d.size()}));
                BEAST_EXPECT(!cache.verifyDigest(
                    master.pk,
                    digest,
                    makeSlice(cosignDigest(master, masterRight_, digest))));
            }

            // A master key held with a classical manifest signs for itself
            // as it always could.
            Left const plain(masterType);
            Left const plainEph(KeyType::secp256k1);
            BEAST_EXPECT(
                apply(makeManifest(plain, nullptr, &plainEph, nullptr, 1)) ==
                D::accepted);
            auto const p = ripple::sign(plain.pk, plain.sk, makeSlice(data));
            BEAST_EXPECT(cache.verify(
                plain.pk, makeSlice(data), Slice{p.data(), p.size()}));
        }

        // The same for data that is signed whole: a validator list.
        {
            std::string const data = "a validator list";
            auto const l = ripple::sign(eph2.pk, eph2.sk, makeSlice(data));
            Slice const ls{l.data(), l.size()};
            BEAST_EXPECT(!cache.verify(eph2.pk, makeSlice(data), ls));

            auto const both = *pq::cosign(
                pq::KeyType::uovIp, signingRight_.secret, makeSlice(data), ls);
            BEAST_EXPECT(
                cache.verify(eph2.pk, makeSlice(data), makeSlice(both)));
            BEAST_EXPECT(!cache.verify(
                eph2.pk, makeSlice(std::string("another")), makeSlice(both)));
        }

        // Validations.
        {
            auto const nodeID = calcNodeID(master.pk);
            STValidation::SignatureCheck const check = [&cache](
                                                           PublicKey const& key,
                                                           uint256 const& d,
                                                           Slice const& sig,
                                                           bool canonical) {
                return cache.verifyDigest(key, d, sig, canonical);
            };
            auto const fill = [](STValidation& v) {
                v.setFieldH256(sfLedgerHash, uint256{7});
                v.setFieldH256(sfConsensusHash, uint256{8});
                v.setFieldU32(sfLedgerSequence, 9);
            };
            auto const parse = [&nodeID](Blob const& serialized) {
                SerialIter sit(makeSlice(serialized));
                return STValidation(
                    sit, [&nodeID](PublicKey const&) { return nodeID; }, false);
            };

            // Signed by both keys: the signature is 135 bytes longer, and
            // the signing key field unchanged.
            STValidation const alone(
                NetClock::time_point{}, eph2.pk, eph2.sk, nodeID, fill);
            STValidation both(
                NetClock::time_point{}, eph2.pk, eph2.sk, nodeID, fill);
            BEAST_EXPECT(both.cosign(signingRight_.secret));
            BEAST_EXPECT(!both.cosign(signingRight_.secret));  // once only
            BEAST_EXPECT(both.isValid() && alone.isValid());   // made here
            BEAST_EXPECT(
                both.getFieldVL(sfSignature).size() ==
                alone.getFieldVL(sfSignature).size() +
                    pq::signatureBytes(pq::KeyType::uovIp));
            BEAST_EXPECT(
                both.getFieldVL(sfSigningPubKey) ==
                alone.getFieldVL(sfSigningPubKey));

            {
                auto const v = parse(both.getSerialized());
                BEAST_EXPECT(v.isValid(check));
                BEAST_EXPECT(v.isValid());  // remembered
            }
            // Without a check, only a classical signature is one: what a
            // validation from a network without these keys is held to.
            BEAST_EXPECT(!parse(both.getSerialized()).isValid());

            // The bound key signing alone is refused by the check, though
            // the signature is a good classical one.
            BEAST_EXPECT(!parse(alone.getSerialized()).isValid(check));
            BEAST_EXPECT(parse(alone.getSerialized()).isValid());
        }

        // The ephemeral pair rotates under the same master pair.
        BEAST_EXPECT(
            apply(makeManifest(
                master, &masterRight_, &eph3, &signingRight2_, 3)) ==
            D::accepted);
        BEAST_EXPECT(cache.getSigningKey(master.pk) == eph3.pk);
        BEAST_EXPECT(cache.verifyDigest(
            eph3.pk,
            digest,
            makeSlice(cosignDigest(eph3, signingRight2_, digest))));

        // And the master pair revokes itself.
        BEAST_EXPECT(
            apply(makeManifest(
                master, &otherRight_, nullptr, nullptr, revocation)) ==
            D::invalid);
        BEAST_EXPECT(
            apply(makeManifest(
                master, &masterRight_, nullptr, nullptr, revocation)) ==
            D::accepted);
        BEAST_EXPECT(cache.revoked(master.pk));

        // A classical revocation is final: an LR manifest does not replace
        // it.
        {
            ManifestCache revoked;
            BEAST_EXPECT(
                revoked.applyManifest(*deserializeManifest(makeManifest(
                    master, nullptr, nullptr, nullptr, revocation))) ==
                D::accepted);
            BEAST_EXPECT(
                revoked.applyManifest(*deserializeManifest(lr)) == D::stale);
            BEAST_EXPECT(revoked.revoked(master.pk));
        }

        // Two post-quantum keys for one master key: the better source is
        // believed, whatever the sequences, and the other is then refused.
        {
            ManifestCache conflict;

            // Pinned, so that gossip is held at all without a validation.
            conflict.pin(hash_set<PublicKey>{master.pk});

            auto const forged =
                makeManifest(master, &otherRight_, &eph3, &signingRight2_, 50);
            auto const from = [&conflict](
                                  std::string const& s, ManifestSource source) {
                return conflict.applyManifest(*deserializeManifest(s), source);
            };

            BEAST_EXPECT(from(forged, ManifestSource::gossip) == D::accepted);
            BEAST_EXPECT(
                conflict.getMasterPQKeyHash(master.pk) == otherRight_.hash());

            BEAST_EXPECT(from(lr, ManifestSource::gossip) == D::stale);
            BEAST_EXPECT(from(lr, ManifestSource::list) == D::accepted);
            BEAST_EXPECT(
                conflict.getMasterPQKeyHash(master.pk) == masterRight_.hash());
            BEAST_EXPECT(conflict.getSequence(master.pk) == 2u);
            BEAST_EXPECT(conflict.getSigningKey(master.pk) == eph2.pk);
            BEAST_EXPECT(conflict.getMasterKey(eph3.pk) == eph3.pk);

            BEAST_EXPECT(from(forged, ManifestSource::gossip) == D::invalid);
        }
    }

    static std::string
    makeToken(
        std::string const& manifest,
        Left const& eph,
        Right const* right,
        std::string const& extraHex = {})
    {
        std::string secret = strHex(eph.sk);
        if (right)
            secret += strHex(Slice{right->secret.data(), right->secret.size()});
        secret += extraHex;

        return base64_encode(
            "{\"manifest\":\"" + base64_encode(manifest) +
            "\",\"validation_secret_key\":\"" + secret + "\"}");
    }

    void
    testValidatorKeys()
    {
        testcase("validator token");

        Left const master(KeyType::ed25519);
        Left const eph(KeyType::secp256k1);

        auto const lr =
            makeManifest(master, &masterRight_, &eph, &signingRight_, 1);
        auto const l = makeManifest(master, nullptr, &eph, nullptr, 1);

        // validation_secret_key is the classical secret, or that followed
        // by the post-quantum secret, and nothing else.
        {
            auto const token =
                loadValidatorToken({makeToken(lr, eph, &signingRight_)});
            if (BEAST_EXPECT(token && token->pqSecret))
            {
                BEAST_EXPECT(
                    derivePublicKey(
                        KeyType::secp256k1, token->validationSecret) == eph.pk);
                BEAST_EXPECT(
                    pq::derivePublicKey(pq::KeyType::uovIp, *token->pqSecret) ==
                    signingRight_.key);
            }

            auto const classical =
                loadValidatorToken({makeToken(l, eph, nullptr)});
            BEAST_EXPECT(classical && !classical->pqSecret);

            BEAST_EXPECT(
                !loadValidatorToken({makeToken(l, eph, nullptr, "00")}));
        }

        // The token has the post-quantum secret exactly when its manifest
        // binds a post-quantum key, and then it is that key's.
        beast::Journal const j{beast::Journal::getNullSink()};
        auto const keys = [&j](std::string const& token) {
            Config c;
            c.section(SECTION_VALIDATOR_TOKEN).append(token);
            return ValidatorKeys(c, j);
        };

        {
            auto const k = keys(makeToken(lr, eph, &signingRight_));
            if (BEAST_EXPECT(!k.configInvalid() && k.keys))
            {
                BEAST_EXPECT(k.keys->pqSecret.has_value());
                BEAST_EXPECT(k.keys->publicKey == eph.pk);
                BEAST_EXPECT(k.keys->masterPublicKey == master.pk);
            }
        }
        {
            auto const k = keys(makeToken(l, eph, nullptr));
            BEAST_EXPECT(!k.configInvalid() && k.keys && !k.keys->pqSecret);
        }
        BEAST_EXPECT(keys(makeToken(lr, eph, nullptr)).configInvalid());
        BEAST_EXPECT(keys(makeToken(lr, eph, &otherRight_)).configInvalid());
        BEAST_EXPECT(keys(makeToken(l, eph, &signingRight_)).configInvalid());
    }

    void
    testValidatorList()
    {
        testcase("validator list publisher keys");

        beast::Journal const j{beast::Journal::getNullSink()};
        TimeKeeper timeKeeper;
        auto const validUntil = (timeKeeper.now() + std::chrono::seconds(3600))
                                    .time_since_epoch()
                                    .count();

        // One LR validator, to be listed.
        Left const validator(KeyType::ed25519);
        Left const validatorEph(KeyType::secp256k1);
        Right const validatorRight{5};
        Right const validatorEphRight{6};
        auto const validatorManifest = base64_encode(makeManifest(
            validator, &validatorRight, &validatorEph, &validatorEphRight, 1));

        auto const makeList = [&](std::size_t sequence) {
            return base64_encode(
                "{\"sequence\":" + std::to_string(sequence) +
                ",\"expiration\":" + std::to_string(validUntil) +
                ",\"validators\":[{\"validation_public_key\":\"" +
                strHex(validator.pk) + "\",\"manifest\":\"" +
                validatorManifest + "\"}]}");
        };
        auto const signList =
            [](std::string const& blob, Left const& key, Right const* right) {
                auto const data = base64_decode(blob);
                auto const l = ripple::sign(key.pk, key.sk, makeSlice(data));
                if (!right)
                    return strHex(l);
                return strHex(*pq::cosign(
                    pq::KeyType::uovIp,
                    right->secret,
                    makeSlice(data),
                    Slice{l.data(), l.size()}));
            };

        // The publisher, with an LR manifest, a classical one, and an LR
        // one that gives it another post-quantum key.
        Left const publisher(KeyType::ed25519);
        Left const eph(KeyType::secp256k1);
        Left const eph2(KeyType::secp256k1);
        auto const manifestLR = base64_encode(
            makeManifest(publisher, &masterRight_, &eph, &signingRight_, 1));
        auto const manifestL =
            base64_encode(makeManifest(publisher, nullptr, &eph2, nullptr, 7));
        auto const manifestOther = base64_encode(
            makeManifest(publisher, &otherRight_, &eph, &signingRight_, 9));

        auto const blob = makeList(1);
        auto const sigLR = signList(blob, eph, &signingRight_);
        auto const sigL = signList(blob, eph, nullptr);
        auto const sigL2 = signList(blob, eph2, nullptr);

        // [validator_list_keys]: the classical key, alone or followed by
        // the post-quantum key's fingerprint. Never by the key itself: that
        // is in the manifest.
        std::string const keyL = strHex(publisher.pk);
        std::string const keyPinned = keyL + to_string(masterRight_.hash());

        {
            ManifestCache validators, publishers;
            ValidatorList list(validators, publishers, timeKeeper, "", j);
            BEAST_EXPECT(!list.load({}, {}, {keyL + "00"}));
            BEAST_EXPECT(!list.load({}, {}, {keyL + std::string(62, 'A')}));
            BEAST_EXPECT(!list.load({}, {}, {std::string(66, '0')}));
            BEAST_EXPECT(!list.load({}, {}, {keyL + strHex(masterRight_.key)}));
        }

        // The same publisher twice is tolerated, as it always was, but not
        // with two answers about its post-quantum key: the second line is
        // skipped, and the publisher would be left without the fingerprint
        // that line configures, or with one of two.
        {
            std::string const keyOther = keyL + to_string(otherRight_.hash());
            auto const loads = [&](std::vector<std::string> const& keys) {
                ManifestCache validators, publishers;
                ValidatorList list(validators, publishers, timeKeeper, "", j);
                return list.load({}, {}, keys);
            };
            BEAST_EXPECT(loads({keyL, keyL}));
            BEAST_EXPECT(loads({keyPinned, keyPinned}));
            BEAST_EXPECT(!loads({keyL, keyPinned}));
            BEAST_EXPECT(!loads({keyPinned, keyL}));
            BEAST_EXPECT(!loads({keyPinned, keyOther}));
        }

        auto const apply = [&](std::string const& configKey,
                               std::string const& manifest,
                               std::string const& signature) {
            ManifestCache validators, publishers;
            ValidatorList list(validators, publishers, timeKeeper, "", j);
            BEAST_EXPECT(list.load({}, {}, {configKey}));

            auto const disposition =
                list.applyLists(manifest, 1, {{blob, signature, {}}}, "test")
                    .bestDisposition();

            // The listed validator's LR manifest came with the list.
            if (disposition == ListDisposition::accepted)
                BEAST_EXPECT(
                    validators.getMasterPQKeyHash(validator.pk) ==
                    validatorRight.hash());
            return disposition;
        };

        // A publisher configured by its classical key alone may be either
        // kind. If its manifest is LR, so must its signature be.
        BEAST_EXPECT(
            apply(keyL, manifestLR, sigLR) == ListDisposition::accepted);
        BEAST_EXPECT(apply(keyL, manifestLR, sigL) == ListDisposition::invalid);
        BEAST_EXPECT(
            apply(keyL, manifestL, sigL2) == ListDisposition::accepted);

        // A publisher configured with its post-quantum key is believed only
        // through an LR manifest that carries that key.
        {
            auto const& configKey = keyPinned;
            BEAST_EXPECT(
                apply(configKey, manifestLR, sigLR) ==
                ListDisposition::accepted);
            BEAST_EXPECT(
                apply(configKey, manifestLR, sigL) == ListDisposition::invalid);
            BEAST_EXPECT(
                apply(configKey, manifestL, sigL2) ==
                ListDisposition::untrusted);
            BEAST_EXPECT(
                apply(configKey, manifestOther, sigLR) ==
                ListDisposition::untrusted);
        }

        // Unpinned, the publisher is still bound by its own LR manifest
        // once this node has seen it.
        {
            ManifestCache validators, publishers;
            ValidatorList list(validators, publishers, timeKeeper, "", j);
            BEAST_EXPECT(list.load({}, {}, {keyL}));

            auto const applyTo = [&list](
                                     std::string const& manifest,
                                     std::string const& b,
                                     std::string const& signature) {
                return list
                    .applyLists(manifest, 1, {{b, signature, {}}}, "test")
                    .bestDisposition();
            };

            BEAST_EXPECT(
                applyTo(manifestLR, blob, sigLR) == ListDisposition::accepted);

            auto const blob2 = makeList(2);
            BEAST_EXPECT(
                applyTo(manifestL, blob2, signList(blob2, eph2, nullptr)) ==
                ListDisposition::untrusted);
            BEAST_EXPECT(
                applyTo(manifestLR, blob2, signList(blob2, eph, nullptr)) ==
                ListDisposition::invalid);
            BEAST_EXPECT(
                applyTo(
                    manifestLR, blob2, signList(blob2, eph, &signingRight_)) ==
                ListDisposition::accepted);
        }
    }

public:
    void
    run() override
    {
        for (auto type : {KeyType::ed25519, KeyType::secp256k1})
        {
            testManifest(type);
            testCache(type);
        }
        testValidatorKeys();
        testValidatorList();
    }
};

BEAST_DEFINE_TESTSUITE(ManifestLR, app, ripple);

}  // namespace test
}  // namespace ripple
