//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2025 Ripple Labs Inc.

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

#include <test/jtx.h>
#include <test/jtx/network.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/misc/HashRouter.h>
#include <xrpld/app/misc/Manifest.h>
#include <xrpld/app/misc/ManifestLedger.h>
#include <xrpld/app/misc/NetworkOPs.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/detail/SetManifest.h>
#include <xrpld/core/Config.h>
#include <xrpld/ledger/OpenView.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/PublicKey.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/protocol/st.h>

#include <functional>
#include <limits>
#include <utility>
#include <vector>

namespace ripple {
namespace test {

/** Tests the OnChainManifests amendment: the SetManifest transactor, the
    submit RPC path that builds its transaction, and reading manifests back out
    of the ledger into the manifest cache.
*/
struct SetManifest_test : public beast::unit_test::suite
{
    // A manifest transaction is unsigned, so the network id is mandatory and
    // the network must be one that requires it (id > 1024).
    static std::unique_ptr<Config>
    makeConfig(std::string fee = "10")
    {
        return jtx::network::makeNetworkConfig(
            21337, std::move(fee), "1000000", "200000");
    }

    /** Builds a manifest signed by `master` nominating `ephemeral`.

        A sequence of UINT32_MAX makes it a revocation, which by definition
        names no signing key and carries no ephemeral signature.
    */
    static std::string
    makeManifest(
        jtx::Account const& master,
        jtx::Account const& ephemeral,
        std::uint32_t seq)
    {
        STObject st(sfGeneric);
        st[sfSequence] = seq;
        st[sfPublicKey] = master.pk();

        if (seq != std::numeric_limits<std::uint32_t>::max())
        {
            st[sfSigningPubKey] = ephemeral.pk();
            sign(
                st,
                HashPrefix::manifest,
                *publicKeyType(ephemeral.pk()),
                ephemeral.sk());
        }

        sign(
            st,
            HashPrefix::manifest,
            *publicKeyType(master.pk()),
            master.sk(),
            sfMasterSignature);

        Serializer s;
        st.add(s);
        return std::string(static_cast<char const*>(s.data()), s.size());
    }

    /** A post-quantum key pair, made from a fixed seed. */
    struct Right
    {
        pq::SecretSeed secret;
        Blob key;

        explicit Right(std::uint8_t n)
            : secret(makeSlice(Blob(32, n)))
            , key(*pq::derivePublicKey(pq::KeyType::uovIp, secret))
        {
        }
    };

    /** Builds an LR manifest: makeManifest(), with a post-quantum key
        appended to each key and a post-quantum signature to each signature.

        Each classical key signs the fields as they stand, both post-quantum
        keys included; each post-quantum key then signs that and its
        classical key's signature (pq::cosign).
    */
    static std::string
    makeManifestLR(
        jtx::Account const& master,
        Right const& masterRight,
        jtx::Account const& ephemeral,
        Right const& ephemeralRight,
        std::uint32_t seq)
    {
        bool const revocation =
            seq == std::numeric_limits<std::uint32_t>::max();

        STObject st(sfGeneric);
        st[sfSequence] = seq;
        st.setFieldVL(
            sfPublicKey,
            pq::join(master.pk().slice(), makeSlice(masterRight.key)));
        if (!revocation)
            st.setFieldVL(
                sfSigningPubKey,
                pq::join(
                    ephemeral.pk().slice(), makeSlice(ephemeralRight.key)));

        Serializer ss;
        ss.add32(HashPrefix::manifest);
        st.addWithoutSigningFields(ss);

        auto const both = [&ss](jtx::Account const& left, Right const& right) {
            auto const l = ripple::sign(left.pk(), left.sk(), ss.slice());
            return *pq::cosign(
                pq::KeyType::uovIp,
                right.secret,
                ss.slice(),
                Slice{l.data(), l.size()});
        };

        if (!revocation)
            st.setFieldVL(sfSignature, both(ephemeral, ephemeralRight));
        st.setFieldVL(sfMasterSignature, both(master, masterRight));

        Serializer s;
        st.add(s);
        return std::string(static_cast<char const*>(s.data()), s.size());
    }

    /** Submits a manifest through the submit RPC.

        The transaction is unsigned -- authority comes from the manifest's own
        master and ephemeral signatures -- so it cannot be submitted through
        env() the way a signed transaction can.
    */
    static Json::Value
    submit(jtx::Env& env, std::string const& manifest)
    {
        Json::Value params;
        params[jss::manifest] = strHex(manifest);
        return env.rpc("json", "submit", to_string(params))[jss::result];
    }

    /** Submits an already formed SetManifest transaction. */
    static Json::Value
    submit(jtx::Env& env, std::shared_ptr<STTx const> const& tx)
    {
        Serializer s;
        tx->add(s);
        return env.rpc("submit", strHex(s.slice()))[jss::result];
    }

    static std::string
    engineResult(Json::Value const& result)
    {
        return result[jss::engine_result].asString();
    }

    /** A well formed STObject that is not a well formed manifest.

        The manifest format requires sfPublicKey and sfMasterSignature, so this
        parses as an object and then fails applyTemplate.
    */
    static std::string
    makeUnparseableManifest()
    {
        STObject st(sfGeneric);
        st[sfSequence] = 1;

        Serializer s;
        st.add(s);
        return std::string(static_cast<char const*>(s.data()), s.size());
    }

    /** The envelope Submit would build for `manifest`, optionally tweaked.

        makeSetManifestTx() rejects any manifest the transactor would reject,
        and checkValidity() rejects any envelope whose signatures do not check
        out, so several of the transactor's own rejections cannot be provoked
        through the submit RPC at all. Building the envelope here and applying
        it straight to the open view reaches them.
    */
    static std::shared_ptr<STTx const>
    envelope(
        jtx::Env& env,
        std::string const& manifest,
        AccountID const& account,
        std::function<void(STObject&)> const& tweak = {})
    {
        auto const build = [&](XRPAmount fee, bool tweaked) {
            return std::make_shared<STTx const>(
                ttMANIFEST_SET, [&](STObject& obj) {
                    obj.setAccountID(sfAccount, account);
                    obj.setFieldU32(sfSequence, 0);
                    obj.setFieldU32(sfNetworkID, env.app().config().NETWORK_ID);
                    obj.setFieldAmount(sfFee, fee);
                    obj.setFieldVL(sfSigningPubKey, Blob{});
                    obj.setFieldVL(sfTxnSignature, Blob{});

                    SerialIter mit{makeSlice(manifest)};
                    obj.peekFieldObject(sfManifest).set(mit);

                    if (tweaked && tweak)
                        tweak(obj);
                });
        };

        // The canonical Fee makeSetManifestTx() uses for the open ledger.
        SerialIter mit{makeSlice(manifest)};
        STObject const manifestObject{mit, sfManifest};
        return build(
            canonicalSetManifestFee(env.current()->fees().base, manifestObject)
                .value_or(XRPAmount{0}),
            true);
    }

    /** A mutable copy of a ledger object, suitable for the RawView interface.

        Round-tripped through the wire format rather than copy constructed.
        applyTemplate() rejects an object carrying a materialised soeDEFAULT
        field that holds its default value, and that is exactly what reading one
        out of a view hands back: an AccountRoot arrives with sfMintedNFTokens
        present and zero. Serializing omits those fields and deserializing
        re-materialises them.
    */
    static std::shared_ptr<SLE>
    rawCopy(std::shared_ptr<SLE const> const& sle)
    {
        Serializer s;
        sle->add(s);
        SerialIter sit{s.slice()};
        return std::make_shared<SLE>(sit, sle->key());
    }

    /** Removes a ledger object from a view, if present.

        OpenView exposes only the RawView interface, so the entry has to be
        copied off the read side before it can be handed back to rawErase.
    */
    static void
    rawErase(OpenView& view, Keylet const& kl)
    {
        if (auto const sle = view.read(kl))
            view.rawErase(rawCopy(sle));
    }

    /** Applies `tx` to a throwaway copy of the open ledger and reports the TER.

        `prepare` runs against the same view first, so a test can corrupt state
        that no ordinary transaction could produce. Nothing is retained.
    */
    TER
    applyDirect(
        jtx::Env& env,
        std::shared_ptr<STTx const> const& tx,
        std::function<void(OpenView&)> const& prepare = {})
    {
        TER ret = tesSUCCESS;
        env.app().openLedger().modify([&](OpenView& view, beast::Journal j) {
            if (prepare)
                prepare(view);
            ret = ripple::apply(env.app(), view, *tx, tapNONE, j).ter;
            return false;  // discard, corrupt or otherwise
        });
        return ret;
    }

    void
    testSubmission(FeatureBitset features)
    {
        testcase("submission");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const ephemeral = Account("ephemeral", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, ephemeral, 1))) ==
            "tesSUCCESS");
        env.close();

        // A manifest is written twice so it can be found from either key, and
        // each copy points at the other.
        auto const byMaster = env.le(keylet::manifest(master.pk()));
        auto const byEphemeral = env.le(keylet::manifest(ephemeral.pk()));
        if (!BEAST_EXPECT(byMaster))
            return;
        if (!BEAST_EXPECT(byEphemeral))
            return;

        BEAST_EXPECT(byMaster->getAccountID(sfAccount) == master.id());
        BEAST_EXPECT(byEphemeral->getAccountID(sfAccount) == master.id());
        BEAST_EXPECT(byMaster->getFieldU32(sfSequence) == 1);
        BEAST_EXPECT(
            byMaster->getFieldH256(sfManifestID) ==
            keylet::manifest(ephemeral.pk()).key);
        BEAST_EXPECT(
            byEphemeral->getFieldH256(sfManifestID) ==
            keylet::manifest(master.pk()).key);

        // Both signatures are mirrored so the object can be verified, and
        // re-served, by any node that reads it.
        BEAST_EXPECT(byMaster->isFieldPresent(sfMasterSignature));
        BEAST_EXPECT(byMaster->isFieldPresent(sfSignature));

        // The account root points at the master key's copy.
        auto const sleAcct = env.le(master);
        if (!BEAST_EXPECT(sleAcct))
            return;
        BEAST_EXPECT(
            sleAcct->getFieldH256(sfManifestID) ==
            keylet::manifest(master.pk()).key);

        // The account sequence must be untouched: the transaction is unsigned
        // and pinned to sequence 0, so consuming a sequence would let a third
        // party burn the validator's sequence numbers -- and writing seq + 1
        // would reset the account to 1.
        BEAST_EXPECT(sleAcct->getFieldU32(sfSequence) == env.seq(master));
    }

    void
    testUpdate(FeatureBitset features)
    {
        testcase("update and stale rejection");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::ed25519);
        auto const eph2 = Account("eph2", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        submit(env, makeManifest(master, eph1, 1));
        env.close();

        // Rotating the ephemeral key erases both old copies and writes two
        // new ones, so the two can never drift apart.
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, eph2, 2))) ==
            "tesSUCCESS");
        env.close();

        BEAST_EXPECT(!env.le(keylet::manifest(eph1.pk())));
        if (!BEAST_EXPECT(env.le(keylet::manifest(eph2.pk()))))
            return;
        BEAST_EXPECT(
            env.le(keylet::manifest(master.pk()))->getFieldU32(sfSequence) ==
            2);

        // Replaying the manifest we just applied, and anything older, is
        // rejected on sequence. This is what prevents replay: the transaction
        // is unsigned, so nothing else would.
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, eph2, 2))) ==
            "tefPAST_MANIFEST_SEQ");
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, eph1, 1))) ==
            "tefPAST_MANIFEST_SEQ");
    }

    void
    testRevocation(FeatureBitset features)
    {
        testcase("revocation");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const ephemeral = Account("ephemeral", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        submit(env, makeManifest(master, ephemeral, 1));
        env.close();

        BEAST_EXPECT(
            engineResult(submit(
                env,
                makeManifest(
                    master,
                    ephemeral,
                    std::numeric_limits<std::uint32_t>::max()))) ==
            "tesSUCCESS");
        env.close();

        // A revocation has no signing key, so only the master key's copy
        // exists and it points at nothing.
        auto const byMaster = env.le(keylet::manifest(master.pk()));
        if (!BEAST_EXPECT(byMaster))
            return;
        BEAST_EXPECT(!env.le(keylet::manifest(ephemeral.pk())));
        BEAST_EXPECT(!byMaster->isFieldPresent(sfManifestID));
        BEAST_EXPECT(!byMaster->isFieldPresent(sfSigningPubKey));
        BEAST_EXPECT(
            byMaster->getFieldU32(sfSequence) ==
            std::numeric_limits<std::uint32_t>::max());

        // Nothing supersedes a revocation.
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, ephemeral, 2))) ==
            "tefREVOKED_MANIFEST");
    }

    void
    testRetrieval(FeatureBitset features)
    {
        testcase("retrieval into the manifest cache");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::ed25519);
        auto const eph2 = Account("eph2", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        submit(env, makeManifest(master, eph1, 1));
        env.close();

        auto& cache = env.app().validatorManifests();

        // Nothing has fed the cache yet, so an unknown key maps to itself.
        BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == eph1.pk());

        // Reading the ledger resolves both directions of the mapping. The
        // manifest is reconstructed from the ledger object and verified, so a
        // lossy round trip would fail here rather than be accepted.
        BEAST_EXPECT(cache.applyLedger(*env.closed(), {master.pk()}) == 1);
        BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == master.pk());
        BEAST_EXPECT(cache.getSigningKey(master.pk()) == eph1.pk());
        BEAST_EXPECT(cache.getSequence(master.pk()) == 1);

        // Applying the same ledger again is a no-op: the cache is already at
        // that sequence.
        BEAST_EXPECT(cache.applyLedger(*env.closed(), {master.pk()}) == 0);

        // A rotation on-ledger is picked up, and the superseded ephemeral key
        // stops resolving.
        submit(env, makeManifest(master, eph2, 2));
        env.close();

        BEAST_EXPECT(cache.applyLedger(*env.closed(), {master.pk()}) == 1);
        BEAST_EXPECT(cache.getSigningKey(master.pk()) == eph2.pk());
        BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == eph1.pk());

        // A key we never ask about is never read.
        BEAST_EXPECT(cache.applyLedger(*env.closed(), {eph2.pk()}) == 0);

        // A revocation reaches the cache too, and is the one thing that must
        // never be lost: forgetting it would mean trusting the old key again.
        submit(
            env,
            makeManifest(
                master, eph2, std::numeric_limits<std::uint32_t>::max()));
        env.close();

        BEAST_EXPECT(cache.applyLedger(*env.closed(), {master.pk()}) == 1);
        BEAST_EXPECT(cache.revoked(master.pk()));
    }

    void
    testSigningKeyRetrieval(FeatureBitset features)
    {
        testcase("retrieval by ephemeral key");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::ed25519);
        auto const eph2 = Account("eph2", KeyType::ed25519);
        auto const stranger = Account("stranger", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        submit(env, makeManifest(master, eph1, 1));
        env.close();

        auto& cache = env.app().validatorManifests();

        // The situation applyLedger() cannot serve: a validation arrives
        // signed by eph1 and the node holds no manifest naming it, so the
        // master key to probe for is exactly what is missing.
        BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == eph1.pk());

        BEAST_EXPECT(
            cache.applyLedgerSigningKey(*env.closed(), eph1.pk()) ==
            master.pk());
        BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == master.pk());
        BEAST_EXPECT(cache.getSigningKey(master.pk()) == eph1.pk());
        BEAST_EXPECT(cache.getSequence(master.pk()) == 1);

        // A key with no manifest on-ledger resolves to nothing and leaves the
        // cache untouched.
        BEAST_EXPECT(
            !cache.applyLedgerSigningKey(*env.closed(), stranger.pk()));
        BEAST_EXPECT(cache.getMasterKey(stranger.pk()) == stranger.pk());

        // A rotation is recovered from the new ephemeral key alone, and the
        // superseded key stops resolving because its object is gone.
        submit(env, makeManifest(master, eph2, 2));
        env.close();

        BEAST_EXPECT(
            cache.applyLedgerSigningKey(*env.closed(), eph2.pk()) ==
            master.pk());
        BEAST_EXPECT(cache.getSigningKey(master.pk()) == eph2.pk());
        BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == eph1.pk());
        BEAST_EXPECT(!env.le(keylet::manifest(eph1.pk())));
        BEAST_EXPECT(!cache.applyLedgerSigningKey(*env.closed(), eph1.pk()));

        // Asking again is answered from the cache, ahead of the per-ledger
        // probe bookkeeping.
        BEAST_EXPECT(
            cache.applyLedgerSigningKey(*env.closed(), eph2.pk()) ==
            master.pk());

        // A master key is not a signing key. The object at its keylet is a
        // perfectly good manifest and is ingested, but it binds eph2, not the
        // master key, so nothing is reported for the key asked about.
        BEAST_EXPECT(!cache.applyLedgerSigningKey(*env.closed(), master.pk()));

        // A revoked master publishes no ephemeral object at all, so this
        // direction goes quiet. The revocation still reaches the cache by
        // master key, which is what applyLedger() is for.
        submit(
            env,
            makeManifest(
                master, eph2, std::numeric_limits<std::uint32_t>::max()));
        env.close();

        BEAST_EXPECT(!env.le(keylet::manifest(eph2.pk())));
        BEAST_EXPECT(cache.applyLedger(*env.closed(), {master.pk()}) == 1);
        BEAST_EXPECT(cache.revoked(master.pk()));
    }

    void
    testMalformed(FeatureBitset features)
    {
        testcase("malformed submissions");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const other = Account("other", KeyType::ed25519);
        auto const ephemeral = Account("ephemeral", KeyType::ed25519);
        env.fund(XRP(1000), master, other);
        env.close();

        // Not a manifest at all.
        BEAST_EXPECT(
            submit(env, "not a manifest")[jss::error].asString() ==
            "invalidManifest");

        // A manifest whose ephemeral signature does not check out.
        {
            auto blob = makeManifest(master, ephemeral, 1);
            blob[blob.size() - 1] ^= 0xFF;
            BEAST_EXPECT(
                submit(env, blob)[jss::error].asString() == "invalidManifest");
        }

        // The master key's account must exist: it pays the fee and holds the
        // pointer to the manifest.
        auto const unfunded = Account("unfunded", KeyType::ed25519);
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(unfunded, ephemeral, 1))) ==
            "terNO_ACCOUNT");

        // An ephemeral key already claimed by a different account would
        // collide with -- and clobber -- that account's manifest object.
        submit(env, makeManifest(master, ephemeral, 1));
        env.close();

        // Every refusal over a key in use is tef. The transaction is unsigned
        // and consumes no sequence, so anyone holding it could resubmit it in
        // every ledger; a tec would charge the master account each time.
        auto const masterBalance = env.balance(master);
        auto const otherBalance = env.balance(other);

        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(other, ephemeral, 1))) ==
            "tefMANIFEST_KEY_IN_USE");

        // A newer manifest that keeps the current ephemeral key. Every
        // manifest cache refuses it, so the ledger must too, or it would stay
        // ahead of what any node believes.
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, ephemeral, 2))) ==
            "tefMANIFEST_KEY_IN_USE");

        // A master key that is already another account's ephemeral key: the
        // two kinds of manifest keylet share one namespace.
        auto const third = Account("third", KeyType::ed25519);
        auto const thirdEph = Account("thirdEph", KeyType::ed25519);
        env.fund(XRP(1000), third);
        env.close();

        auto const thirdBalance = env.balance(third);
        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(other, third, 1))) ==
            "tesSUCCESS");
        env.close();

        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(third, thirdEph, 1))) ==
            "tefMANIFEST_KEY_IN_USE");
        env.close();

        // Nothing was charged and nothing was written.
        BEAST_EXPECT(env.balance(master) == masterBalance);
        BEAST_EXPECT(env.balance(third) == thirdBalance);
        BEAST_EXPECT(env.balance(other) < otherBalance);
        if (auto const sle = env.le(keylet::manifest(master.pk()));
            BEAST_EXPECT(sle))
            BEAST_EXPECT(sle->getFieldU32(sfSequence) == 1);
        if (auto const sle = env.le(keylet::manifest(third.pk()));
            BEAST_EXPECT(sle))
            BEAST_EXPECT(sle->getAccountID(sfAccount) == other.id());
        BEAST_EXPECT(!env.le(keylet::manifest(thirdEph.pk())));
        BEAST_EXPECT(
            !env.le(keylet::account(third.id()))->isFieldPresent(sfManifestID));
    }

    void
    testAccountDelete(FeatureBitset features)
    {
        testcase("account delete");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const ephemeral = Account("ephemeral", KeyType::ed25519);
        auto const plain = Account("plain", KeyType::ed25519);
        auto const dest = Account("dest");
        env.fund(XRP(1000), master, plain, dest);
        env.close();

        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, ephemeral, 1))) ==
            "tesSUCCESS");
        env.close();

        // Old enough to delete, so the manifest is the only obstacle.
        incLgrSeqForAccDel(env, master);
        incLgrSeqForAccDel(env, plain);

        // An on-ledger manifest outlives its account: neither copy is in the
        // owner directory, and the master copy stays listed in the manifest
        // directory for good.
        env(acctdelete(master, dest),
            fee(drops(env.current()->fees().increment)),
            ter(tecHAS_OBLIGATIONS));
        env.close();

        BEAST_EXPECT(env.le(keylet::account(master.id())));
        BEAST_EXPECT(env.le(keylet::manifest(master.pk())));
        BEAST_EXPECT(env.le(keylet::manifest(ephemeral.pk())));

        // An account of the same age without one goes as usual.
        env(acctdelete(plain, dest),
            fee(drops(env.current()->fees().increment)),
            ter(tesSUCCESS));
        env.close();

        BEAST_EXPECT(!env.le(keylet::account(plain.id())));
    }

    void
    testEnvelopeRejections(FeatureBitset features)
    {
        testcase("envelope rejections");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const other = Account("other", KeyType::ed25519);
        auto const ephemeral = Account("ephemeral", KeyType::ed25519);
        env.fund(XRP(1000), master, other);
        env.close();

        auto const good = makeManifest(master, ephemeral, 1);

        // Sanity check: the unmodified envelope is the one Submit builds, so
        // every rejection below is attributable to the tweak and nothing else.
        BEAST_EXPECT(
            applyDirect(env, envelope(env, good, master.id())) == tesSUCCESS);

        // Any bit but tfFullyCanonicalSig (0x80000000), which is tfUniversal
        // and so permitted on every transaction.
        BEAST_EXPECT(
            applyDirect(
                env, envelope(env, good, master.id(), [](STObject& obj) {
                    obj.setFieldU32(sfFlags, 0x00000001);
                })) == temINVALID_FLAG);

        // sfManifest parses as an object but not as a manifest.
        BEAST_EXPECT(
            applyDirect(
                env, envelope(env, makeUnparseableManifest(), master.id())) ==
            temMALFORMED);

        // A manifest whose signatures do not check out. checkValidity() would
        // stop this before preflight, so only a direct apply reaches the
        // transactor's own verify() call.
        {
            auto bad = good;
            bad[bad.size() - 1] ^= 0xFF;
            BEAST_EXPECT(
                applyDirect(env, envelope(env, bad, master.id())) ==
                temMALFORMED);
        }

        // The envelope's account must be the manifest's master key.
        BEAST_EXPECT(
            applyDirect(env, envelope(env, good, other.id())) == temMALFORMED);

        // Every envelope field a relayer could otherwise choose is pinned: the
        // envelope is one exact transaction, with Account and NetworkID derived
        // rather than mirrored.
        for (auto const& [name, tweak] : std::vector<
                 std::pair<char const*, std::function<void(STObject&)>>>{
                 {"Sequence",
                  [](STObject& obj) { obj.setFieldU32(sfSequence, 1); }},
                 {"AccountTxnID",
                  [](STObject& obj) {
                      obj.setFieldH256(sfAccountTxnID, uint256{1});
                  }},
                 {"TicketSequence",
                  [](STObject& obj) { obj.setFieldU32(sfTicketSequence, 1); }},
                 {"SigningPubKey",
                  [&](STObject& obj) {
                      obj.setFieldVL(sfSigningPubKey, master.pk().slice());
                  }},
                 {"Memos",
                  [](STObject& obj) {
                      obj.setFieldArray(sfMemos, STArray(sfMemos, 1));
                      STObject memo{sfMemo};
                      memo.setFieldVL(sfMemoData, Blob{0x01});
                      obj.peekFieldArray(sfMemos).emplace_back(std::move(memo));
                  }},
                 {"SourceTag",
                  [](STObject& obj) { obj.setFieldU32(sfSourceTag, 1); }},
                 {"LastLedgerSequence",
                  [](STObject& obj) {
                      obj.setFieldU32(sfLastLedgerSequence, 1'000'000);
                  }},
                 {"NetworkID",
                  [](STObject& obj) { obj.setFieldU32(sfNetworkID, 21338); }}})
        {
            auto const variant = envelope(env, good, master.id(), tweak);
            // The generic network check runs first for a foreign NetworkID.
            auto const expected = std::string(name) == "NetworkID"
                ? TER{telWRONG_NETWORK}
                : TER{temMALFORMED};
            BEAST_EXPECTS(applyDirect(env, variant) == expected, name);

            // Ingress rejects the variant as a bad envelope before any
            // manifest signature work, and never as a soft fee miss.
            auto const [validity, reason] = checkValidity(
                env.app().getHashRouter(),
                *variant,
                env.current()->rules(),
                env.app().config());
            BEAST_EXPECTS(validity == Validity::SigBad, name);
            BEAST_EXPECTS(
                checkManifestIngressFee(env.app(), *variant).first ==
                    ManifestIngressFee::NotApplicable,
                name);
        }

        // The Fee is pinned to the one canonical value for the applying view's
        // base fee. A different value is a local miss, not a malformed
        // transaction, and ingress drops it before manifest crypto.
        auto const priced = envelope(env, good, master.id());
        auto const canonicalFee = priced->getFieldAmount(sfFee).xrp();
        BEAST_EXPECT(
            checkManifestIngressFee(env.app(), *priced).first ==
            ManifestIngressFee::Canonical);
        for (auto const fee :
             {canonicalFee + XRPAmount{1}, canonicalFee - XRPAmount{1}})
        {
            auto const variant =
                envelope(env, good, master.id(), [&](STObject& obj) {
                    obj.setFieldAmount(sfFee, fee);
                });
            BEAST_EXPECT(
                checkManifestIngressFee(env.app(), *variant).first ==
                ManifestIngressFee::Refused);
            BEAST_EXPECT(applyDirect(env, variant) == telMANIFEST_FEE_MISMATCH);
        }

        // At the canonical value exactly, which is what Submit sends.
        BEAST_EXPECT(applyDirect(env, priced) == tesSUCCESS);
    }

    void
    testCanonicalFee(FeatureBitset features)
    {
        testcase("canonical fee");
        using namespace jtx;

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::ed25519);
        auto const units = [](STObject const& manifestObject) {
            return 100 +
                10 *
                static_cast<std::int64_t>(
                    manifestObject.getSerializer().getDataLength());
        };
        auto const manifest = makeManifest(master, eph1, 1);

        // The builder prices against the voted base fee of the open ledger.
        auto const build = [&](Env& env) -> std::shared_ptr<STTx const> {
            auto const hex = makeSetManifestTx(
                makeSlice(manifest),
                env.app().config().NETWORK_ID,
                *env.current(),
                env.app().journal("SetManifest_test"));
            if (!BEAST_EXPECT(hex))
                return nullptr;
            auto const bytes = strUnHex(*hex);
            if (!BEAST_EXPECT(bytes))
                return nullptr;
            SerialIter txIter{makeSlice(*bytes)};
            return std::make_shared<STTx const>(std::ref(txIter));
        };
        auto const manifestOf = [](STTx const& tx) -> STObject const& {
            return const_cast<STTx&>(tx)
                .getField(sfManifest)
                .downcast<STObject>();
        };

        std::shared_ptr<STTx const> ordinaryTx;
        {
            Env ordinary{*this, makeConfig("10"), features};
            ordinaryTx = build(ordinary);
            if (!ordinaryTx)
                return;
            BEAST_EXPECT(
                (*ordinaryTx)[sfFee].xrp().drops() ==
                10 * units(manifestOf(*ordinaryTx)));

            // A zero base would make the transaction free, so there is no
            // canonical Fee for it at all.
            BEAST_EXPECT(!canonicalSetManifestFee(
                XRPAmount{0}, manifestOf(*ordinaryTx)));
        }

        // A different fee setting maps the same manifest to exactly one
        // different txid.
        Env expensive{*this, makeConfig("100000"), features};
        auto const expensiveTx = build(expensive);
        if (!expensiveTx)
            return;
        BEAST_EXPECT(
            (*expensiveTx)[sfFee].xrp().drops() ==
            100'000 * units(manifestOf(*expensiveTx)));
        BEAST_EXPECT(
            expensiveTx->getTransactionID() != ordinaryTx->getTransactionID());

        expensive.fund(XRP(10000), master);
        expensive.close();

        // A wrapper priced for another fee setting is a local miss, not a bad
        // signature: ingress drops it before manifest crypto without marking
        // it bad, and preclaim refuses it with a tel result.
        BEAST_EXPECT(
            checkManifestIngressFee(expensive.app(), *ordinaryTx).first ==
            ManifestIngressFee::Refused);
        BEAST_EXPECT(
            submit(expensive, ordinaryTx)[jss::error] == "invalidTransaction");
        BEAST_EXPECT(
            (expensive.app().getHashRouter().getFlags(
                 ordinaryTx->getTransactionID()) &
             SF_BAD) == 0);
        BEAST_EXPECT(
            applyDirect(expensive, ordinaryTx) == telMANIFEST_FEE_MISMATCH);

        BEAST_EXPECT(
            checkManifestIngressFee(expensive.app(), *expensiveTx).first ==
            ManifestIngressFee::Canonical);
        BEAST_EXPECT(engineResult(submit(expensive, manifest)) == "tesSUCCESS");
        expensive.close();
        BEAST_EXPECT(expensive.le(keylet::manifest(master.pk())));

        // An amendment-blocked server has no base fee it can trust, so ingress
        // refuses even the canonical transaction rather than verify it.
        Env blocked{*this, makeConfig("10"), features};
        auto const blockedTx = build(blocked);
        if (!blockedTx)
            return;
        BEAST_EXPECT(
            checkManifestIngressFee(blocked.app(), *blockedTx).first ==
            ManifestIngressFee::Canonical);
        blocked.app().getOPs().setAmendmentBlocked();
        BEAST_EXPECT(
            checkManifestIngressFee(blocked.app(), *blockedTx).first ==
            ManifestIngressFee::Refused);
    }

    void
    testCorruptLedger(FeatureBitset features)
    {
        testcase("corrupt manifest state");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::ed25519);
        auto const eph2 = Account("eph2", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        BEAST_EXPECT(
            engineResult(submit(env, makeManifest(master, eph1, 1))) ==
            "tesSUCCESS");
        env.close();

        auto const update =
            envelope(env, makeManifest(master, eph2, 2), master.id());

        // sfManifestID on the account root points at nothing.
        BEAST_EXPECT(applyDirect(env, update, [&](OpenView& view) {
                         rawErase(view, keylet::manifest(master.pk()));
                     }) == tefBAD_LEDGER);

        // The master copy survives but the ephemeral copy it points at is
        // gone.
        BEAST_EXPECT(applyDirect(env, update, [&](OpenView& view) {
                         rawErase(view, keylet::manifest(eph1.pk()));
                     }) == tefBAD_LEDGER);

        // The reverse: the account root has forgotten its manifest, so the
        // erase pass is skipped and the keylet is found occupied.
        BEAST_EXPECT(applyDirect(env, update, [&](OpenView& view) {
                         auto replacement =
                             rawCopy(view.read(keylet::account(master.id())));
                         replacement->makeFieldAbsent(sfManifestID);
                         view.rawReplace(replacement);
                     }) == tefBAD_LEDGER);

        // None of the above was retained, so the ledger is still intact and an
        // ordinary update still works.
        BEAST_EXPECT(applyDirect(env, update) == tesSUCCESS);
    }

    void
    testGossipSelection(FeatureBitset features)
    {
        testcase("gossip selection");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        std::vector<Account> masters;
        for (int i = 0; i < 4; ++i)
            masters.emplace_back("gm" + std::to_string(i), KeyType::ed25519);

        auto const ephemeral = Account("gossipeph", KeyType::ed25519);

        for (auto const& m : masters)
            env.fund(XRP(1000), m);
        env.close();

        // Each master needs its own ephemeral key: preclaim rejects a key
        // already claimed by another account.
        std::vector<Account> ephs;
        for (int i = 0; i < 4; ++i)
            ephs.emplace_back("ge" + std::to_string(i), KeyType::ed25519);

        for (int i = 0; i < 4; ++i)
        {
            BEAST_EXPECT(
                engineResult(
                    submit(env, makeManifest(masters[i], ephs[i], 1))) ==
                "tesSUCCESS");
            env.close();
        }

        ManifestCache cache;

        hash_set<PublicKey> all;
        for (auto const& m : masters)
            all.insert(m.pk());

        BEAST_EXPECT(cache.applyLedger(*env.closed(), all) == 4);

        // Read from the ledger and pinned by nothing, all four are held as
        // ledger lookup cache entries.
        for (auto const& m : masters)
            BEAST_EXPECT(cache.getTier(m.pk()) == ManifestSource::ledger);

        // The raw form is what a republishing node needs: the exact bytes the
        // master key signed, plus the sequence to compare against the ledger.
        auto const raw = cache.getRawManifest(masters[0].pk());
        if (BEAST_EXPECT(raw))
        {
            BEAST_EXPECT(raw->first == 1);
            BEAST_EXPECT(!raw->second.empty());
        }
        BEAST_EXPECT(!cache.getRawManifest(ephemeral.pk()));

        // Pinning bumps the sequence so a cached gossip message is rebuilt,
        // and pinning the same set again does not.
        auto const seq = cache.sequence();
        cache.pin({masters[0].pk(), masters[1].pk()});
        BEAST_EXPECT(cache.sequence() > seq);
        BEAST_EXPECT(cache.getTier(masters[0].pk()) == ManifestSource::list);

        auto const seq2 = cache.sequence();
        cache.pin({masters[0].pk(), masters[1].pk()});
        BEAST_EXPECT(cache.sequence() == seq2);

        // Only the pinned two are offered. The other two are on the ledger,
        // where any peer that is not amendment blocked can read them.
        std::size_t reserved = 0;
        std::vector<PublicKey> offered;
        cache.for_each_gossip_manifest(
            [&](std::size_t n) { reserved = n; },
            [&](Manifest const& m) { offered.push_back(m.masterKey); });

        BEAST_EXPECT(reserved == 2);
        BEAST_EXPECT(
            hash_set<PublicKey>(offered.begin(), offered.end()) ==
            hash_set<PublicKey>({masters[0].pk(), masters[1].pk()}));

        // Unpinned, a master key falls back to the lookup cache. A pinned key
        // with no manifest is neither offered nor counted.
        cache.pin({masters[0].pk(), ephemeral.pk()});
        BEAST_EXPECT(cache.getTier(masters[1].pk()) == ManifestSource::ledger);
        offered.clear();
        cache.for_each_gossip_manifest(
            [&](std::size_t n) { reserved = n; },
            [&](Manifest const& m) { offered.push_back(m.masterKey); });

        BEAST_EXPECT(reserved == 1);
        BEAST_EXPECT(offered.size() == 1);
    }

    void
    testLedgerOutranksGossip(FeatureBitset features)
    {
        testcase("ledger outranks gossip");
        using namespace jtx;

        Env env{*this, makeConfig(), features};

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::ed25519);
        auto const eph2 = Account("eph2", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        submit(env, makeManifest(master, eph1, 1));
        env.close();

        auto const fromPeer = [](std::string const& s) {
            auto mo = deserializeManifest(s);
            return std::move(*mo);
        };
        auto const gossip = ManifestSource::gossip;

        {
            // Gossip repeating what the ledger holds is stale, and it is the
            // ledger's copy that is kept, as a lookup cache entry.
            TestStopwatch clock;
            ManifestCache cache{env.journal, clock};
            cache.noteValidation(eph1.pk());
            BEAST_EXPECT(
                cache.applyManifest(
                    fromPeer(makeManifest(master, eph1, 1)),
                    gossip,
                    env.closed().get()) == ManifestDisposition::stale);
            BEAST_EXPECT(cache.getTier(master.pk()) == ManifestSource::ledger);
            BEAST_EXPECT(cache.getMasterKey(eph1.pk()) == master.pk());
        }

        submit(
            env,
            makeManifest(
                master, eph1, std::numeric_limits<std::uint32_t>::max()));
        env.close();

        {
            // Revoked on-ledger, a master key cannot come back by gossip with
            // a fresh ephemeral key, even one seen validating, and even in a
            // cache that never held it.
            TestStopwatch clock;
            ManifestCache cache{env.journal, clock};
            cache.noteValidation(eph2.pk());
            BEAST_EXPECT(
                cache.applyManifest(
                    fromPeer(makeManifest(master, eph2, 5)),
                    gossip,
                    env.closed().get()) == ManifestDisposition::stale);
            BEAST_EXPECT(cache.revoked(master.pk()));
            BEAST_EXPECT(cache.getTier(master.pk()) == ManifestSource::ledger);
            BEAST_EXPECT(cache.getMasterKey(eph2.pk()) == eph2.pk());
        }

        {
            // A cache that took the gossip without a ledger to check it
            // against learns of the revocation at its next refresh, though it
            // never misses on the ephemeral key.
            TestStopwatch clock;
            ManifestCache cache{env.journal, clock};
            cache.noteValidation(eph2.pk());
            BEAST_EXPECT(
                cache.applyManifest(
                    fromPeer(makeManifest(master, eph2, 5)), gossip) ==
                ManifestDisposition::accepted);
            BEAST_EXPECT(cache.getMasterKey(eph2.pk()) == master.pk());
            BEAST_EXPECT(cache.applyLedger(*env.closed()) == 1);
            BEAST_EXPECT(cache.revoked(master.pk()));
            BEAST_EXPECT(cache.getMasterKey(eph2.pk()) == eph2.pk());
        }
    }

    void
    testDirectory(FeatureBitset features)
    {
        testcase("manifest directory");
        using namespace jtx;

        Env env{*this, makeConfig(), features};
        auto const revoke = std::numeric_limits<std::uint32_t>::max();

        std::vector<Account> masters;
        std::vector<Account> ephs;
        for (int i = 0; i < 40; ++i)
        {
            masters.emplace_back("dm" + std::to_string(i), KeyType::ed25519);
            ephs.emplace_back("de" + std::to_string(i), KeyType::ed25519);
            env.fund(XRP(1000), masters.back());
        }
        env.close();

        for (int i = 0; i < 40; ++i)
            BEAST_EXPECT(
                engineResult(
                    submit(env, makeManifest(masters[i], ephs[i], 1))) ==
                "tesSUCCESS");
        env.close();

        auto const listed = [&]() {
            std::map<PublicKey, std::uint32_t> out;
            forEachLedgerManifest(
                *env.closed(), [&](std::shared_ptr<SLE const> const& sle) {
                    out.emplace(
                        PublicKey{makeSlice(sle->getFieldVL(sfPublicKey))},
                        sle->getFieldU32(sfSequence));
                });
            return out;
        };

        auto const pageOf = [&](Account const& a) {
            auto const sle = env.le(keylet::manifest(a.pk()));
            return sle && sle->isFieldPresent(sfOwnerNode)
                ? std::optional<std::uint64_t>{sle->getFieldU64(sfOwnerNode)}
                : std::nullopt;
        };

        // Each master object listed once, on the page it records; the
        // ephemeral copies are not listed.
        {
            auto const all = listed();
            BEAST_EXPECT(all.size() == 40);
            for (auto const& m : masters)
                BEAST_EXPECT(all.count(m.pk()) && all.at(m.pk()) == 1);
            for (auto const& e : ephs)
            {
                auto const sle = env.le(keylet::manifest(e.pk()));
                BEAST_EXPECT(sle && !sle->isFieldPresent(sfOwnerNode));
            }
        }

        std::vector<std::optional<std::uint64_t>> pages;
        for (auto const& m : masters)
        {
            pages.push_back(pageOf(m));
            BEAST_EXPECT(pages.back());
        }

        // Rotated to a new ephemeral key...
        std::vector<Account> rotated;
        for (int i = 0; i < 10; ++i)
        {
            rotated.emplace_back("dr" + std::to_string(i), KeyType::ed25519);
            BEAST_EXPECT(
                engineResult(
                    submit(env, makeManifest(masters[i], rotated.back(), 2))) ==
                "tesSUCCESS");
        }
        env.close();

        // ...revoked...
        for (int i = 10; i < 15; ++i)
            BEAST_EXPECT(
                engineResult(
                    submit(env, makeManifest(masters[i], ephs[i], revoke))) ==
                "tesSUCCESS");
        env.close();

        // ...or replaced unsuccessfully, which changes nothing.
        BEAST_EXPECT(
            engineResult(
                submit(env, makeManifest(masters[0], rotated[0], 2))) ==
            "tefPAST_MANIFEST_SEQ");
        env.close();

        // Still each master key once, at its latest, on the same page.
        auto const all = listed();
        BEAST_EXPECT(all.size() == 40);
        for (int i = 0; i < 40; ++i)
        {
            auto const expected = i < 10 ? 2u : i < 15 ? revoke : 1u;
            BEAST_EXPECT(
                all.count(masters[i].pk()) &&
                all.at(masters[i].pk()) == expected);
            BEAST_EXPECT(pageOf(masters[i]) == pages[i]);
        }
        for (int i = 0; i < 10; ++i)
        {
            BEAST_EXPECT(!env.le(keylet::manifest(ephs[i].pk())));
            BEAST_EXPECT(env.le(keylet::manifest(rotated[i].pk())));
        }
        for (int i = 10; i < 15; ++i)
            BEAST_EXPECT(!env.le(keylet::manifest(ephs[i].pk())));

        // Read from the directory alone, with no key to start from.
        TestStopwatch clock;
        ManifestCache cache{env.journal, clock};
        BEAST_EXPECT(cache.applyLedgerDirectory(*env.closed()) == 40);
        BEAST_EXPECT(cache.getMasterKey(rotated[0].pk()) == masters[0].pk());
        BEAST_EXPECT(cache.getMasterKey(ephs[0].pk()) == ephs[0].pk());
        BEAST_EXPECT(cache.getMasterKey(ephs[20].pk()) == masters[20].pk());
        BEAST_EXPECT(cache.revoked(masters[10].pk()));
        BEAST_EXPECT(cache.applyLedgerDirectory(*env.closed()) == 0);
    }

    void
    testDisabled(FeatureBitset features)
    {
        testcase("amendment gate");
        using namespace jtx;

        Env env{*this, makeConfig(), features - featureOnChainManifests};

        auto const master = Account("master", KeyType::ed25519);
        auto const ephemeral = Account("ephemeral", KeyType::ed25519);
        env.fund(XRP(1000), master);
        env.close();

        // The submitted transaction carries no account signature, so with the
        // amendment off it would otherwise be rejected as unsigned and never
        // reach preflight's temDISABLED. The RPC therefore refuses it up
        // front, and says why.
        auto const result = submit(env, makeManifest(master, ephemeral, 1));
        BEAST_EXPECT(result[jss::error].asString() == "notEnabled");
        BEAST_EXPECT(!result.isMember(jss::engine_result));
        env.close();

        BEAST_EXPECT(!env.le(keylet::manifest(master.pk())));
    }

    void
    testLR(FeatureBitset features)
    {
        testcase("post-quantum keys (LR manifests)");
        using namespace jtx;

        constexpr auto revocation = std::numeric_limits<std::uint32_t>::max();

        Right const masterRight{1};
        Right const otherRight{2};
        Right const ephRight{3};
        Right const ephRight2{4};

        auto const master = Account("master", KeyType::ed25519);
        auto const eph1 = Account("eph1", KeyType::secp256k1);
        auto const eph2 = Account("eph2", KeyType::secp256k1);
        auto const eph3 = Account("eph3", KeyType::secp256k1);
        auto const eph4 = Account("eph4", KeyType::secp256k1);

        auto const lr = makeManifestLR(master, masterRight, eph2, ephRight, 2);

        {
            Env env{*this, makeConfig(), features};

            // An LR manifest is two keys of 46.6 KB each, and its fee is by
            // the byte.
            env.fund(XRP(10000), master);
            env.close();

            // A classical manifest, at a sequence above the LR one to come.
            BEAST_EXPECT(
                engineResult(submit(env, makeManifest(master, eph1, 5))) ==
                "tesSUCCESS");
            env.close();

            // The LR manifest replaces it whatever their sequences: a
            // classical manifest forged with a high sequence cannot keep
            // the real one out.
            BEAST_EXPECT(engineResult(submit(env, lr)) == "tesSUCCESS");
            env.close();

            // Stored as signed: the post-quantum keys are in the key fields
            // and the objects are still found by the classical keys.
            auto const byMaster = env.le(keylet::manifest(master.pk()));
            auto const byEphemeral = env.le(keylet::manifest(eph2.pk()));
            if (!BEAST_EXPECT(byMaster && byEphemeral))
                return;
            BEAST_EXPECT(byMaster->getFieldU32(sfSequence) == 2);
            BEAST_EXPECT(
                byMaster->getFieldVL(sfPublicKey) ==
                pq::join(master.pk().slice(), makeSlice(masterRight.key)));
            BEAST_EXPECT(
                byMaster->getFieldVL(sfSigningPubKey) ==
                pq::join(eph2.pk().slice(), makeSlice(ephRight.key)));
            BEAST_EXPECT(byMaster->getAccountID(sfAccount) == master.id());
            BEAST_EXPECT(!env.le(keylet::manifest(eph1.pk())));

            // Replay is still refused on sequence.
            BEAST_EXPECT(
                engineResult(submit(env, lr)) == "tefPAST_MANIFEST_SEQ");

            // The master key can no longer sign alone, to rotate or to
            // revoke, nor take another post-quantum key.
            BEAST_EXPECT(
                engineResult(submit(env, makeManifest(master, eph3, 9))) ==
                "tefBAD_AUTH");
            BEAST_EXPECT(
                engineResult(
                    submit(env, makeManifest(master, eph3, revocation))) ==
                "tefBAD_AUTH");
            BEAST_EXPECT(
                engineResult(submit(
                    env,
                    makeManifestLR(master, otherRight, eph3, ephRight2, 9))) ==
                "tefBAD_AUTH");
            env.close();
            BEAST_EXPECT(
                env.le(keylet::manifest(master.pk()))
                    ->getFieldU32(sfSequence) == 2);

            // Read back out of the ledger, the manifest verifies with all
            // four of its signatures and binds the cache as well.
            {
                ManifestCache cache;
                BEAST_EXPECT(
                    cache.applyLedger(*env.closed(), {master.pk()}) == 1);
                BEAST_EXPECT(cache.getSigningKey(master.pk()) == eph2.pk());
                BEAST_EXPECT(
                    cache.getMasterPQKeyHash(master.pk()) ==
                    pq::keyHash(makeSlice(masterRight.key)));
                BEAST_EXPECT(
                    cache.applyManifest(*deserializeManifest(makeManifest(
                        master, eph3, 9))) == ManifestDisposition::invalid);
            }

            // The ephemeral pair rotates under the same master pair.
            BEAST_EXPECT(
                engineResult(submit(
                    env,
                    makeManifestLR(master, masterRight, eph3, ephRight2, 3))) ==
                "tesSUCCESS");
            env.close();
            BEAST_EXPECT(!env.le(keylet::manifest(eph2.pk())));
            BEAST_EXPECT(env.le(keylet::manifest(eph3.pk())));

            // And the master pair revokes itself.
            BEAST_EXPECT(
                engineResult(submit(
                    env,
                    makeManifestLR(
                        master, masterRight, eph4, ephRight, revocation))) ==
                "tesSUCCESS");
            env.close();
            BEAST_EXPECT(
                env.le(keylet::manifest(master.pk()))
                    ->getFieldU32(sfSequence) == revocation);
        }

        // A classical revocation is final: an LR manifest does not replace
        // it.
        {
            Env env{*this, makeConfig(), features};
            env.fund(XRP(10000), master);
            env.close();

            BEAST_EXPECT(
                engineResult(
                    submit(env, makeManifest(master, eph1, revocation))) ==
                "tesSUCCESS");
            env.close();
            BEAST_EXPECT(
                engineResult(submit(env, lr)) == "tefREVOKED_MANIFEST");
        }

        // Without PQSignatures an LR manifest is what it was before a
        // server could read one: not a manifest.
        {
            Env env{*this, makeConfig(), features - featurePQSignatures};
            env.fund(XRP(10000), master);
            env.close();

            auto const result = submit(env, lr);
            BEAST_EXPECT(result[jss::error].asString() == "invalidManifest");
            BEAST_EXPECT(!result.isMember(jss::engine_result));

            // Nor does the transactor take one built by hand.
            BEAST_EXPECT(
                applyDirect(env, envelope(env, lr, master.id())) ==
                temMALFORMED);
            env.close();
            BEAST_EXPECT(!env.le(keylet::manifest(master.pk())));

            // Classical manifests are untouched by any of this.
            BEAST_EXPECT(
                engineResult(submit(env, makeManifest(master, eph1, 1))) ==
                "tesSUCCESS");
        }
    }

public:
    void
    run() override
    {
        using namespace test::jtx;
        auto const sa = supported_amendments();
        testSubmission(sa);
        testUpdate(sa);
        testRevocation(sa);
        testRetrieval(sa);
        testSigningKeyRetrieval(sa);
        testMalformed(sa);
        testAccountDelete(sa);
        testEnvelopeRejections(sa);
        testCanonicalFee(sa);
        testCorruptLedger(sa);
        testGossipSelection(sa);
        testLedgerOutranksGossip(sa);
        testDirectory(sa);
        testDisabled(sa);
        testLR(sa);
    }
};

BEAST_DEFINE_TESTSUITE(SetManifest, app, ripple);

}  // namespace test
}  // namespace ripple
