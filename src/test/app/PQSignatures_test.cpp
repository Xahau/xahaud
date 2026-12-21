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

#include <test/jtx.h>
#include <xrpld/app/misc/PQKeyFile.h>
#include <xrpld/app/tx/detail/PQKeyLedger.h>
#include <xrpl/basics/StringUtilities.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/beast/utility/temp_dir.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/Seed.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/jss.h>

#include <algorithm>
#include <vector>

namespace ripple {
namespace test {

/** featurePQSignatures against a ledger: binding a post-quantum key to a
    classical key, the fee for it, the rule that a bound key no longer signs
    alone, and removal. The signature rules themselves, which need no
    ledger, are in test/protocol/PQSignatures_test.cpp. */
class PQSignatures_test : public beast::unit_test::suite
{
    static constexpr pq::KeyType uov = pq::KeyType::uovIp;

    // Too little to pay for storing a key, whatever else the fee covers.
    static constexpr std::uint64_t tooLittle = 46000;

    struct PQ
    {
        pq::SecretSeed secret;
        Blob key;
    };

    // The post-quantum key a wallet would derive for a jtx Account, whose
    // classical keys come from generateSeed(name).
    static PQ
    pqOf(jtx::Account const& a)
    {
        auto const type = *publicKeyType(a.pk().slice());
        auto secret = pq::deriveSecretSeed(generateSeed(a.name()), uov, type);
        auto key = pq::derivePublicKey(uov, secret);
        if (!key)
            Throw<std::runtime_error>("derivePublicKey failed");
        return PQ{secret, *key};
    }

    // A post-quantum signature. Like pqOf(), it throws if the fixture
    // cannot be made, so that a failure is reported and not dereferenced.
    static Blob
    signR(PQ const& pqk, Blob const& message)
    {
        auto sig = pq::sign(uov, pqk.secret, makeSlice(message));
        if (!sig)
            Throw<std::runtime_error>("pq::sign failed");
        return std::move(*sig);
    }

    // What the ledger charges, unloaded, for a transaction that binds
    // `key`: a base fee for the transaction and one for each multi-signer,
    // and a drop per byte of key.
    static std::uint64_t
    bindingFee(jtx::Env& env, Blob const& key, std::size_t signers = 0)
    {
        auto const base =
            static_cast<std::uint64_t>(env.current()->fees().base.drops());
        return base * (1 + signers) + key.size();
    }

    enum Mode {
        classical,  // L
        both,       // LR, key not carried
        binding     // LR, key carried
    };

    /** Single-sign LR with `signer`'s classical key and its post-quantum
        key: the post-quantum signature is appended to the TxnSignature.
        With `carry`, the post-quantum public key is appended to the
        SigningPubKey as well. `pqFrom` substitutes another account's
        post-quantum key, to build transactions that must be refused. */
    struct lr
    {
        jtx::Account signer;
        bool carry;
        std::optional<jtx::Account> pqFrom;

        lr(jtx::Account const& signer_, bool carry_)
            : signer(signer_), carry(carry_)
        {
        }

        lr(jtx::Account const& signer_,
           bool carry_,
           jtx::Account const& pqFrom_)
            : signer(signer_), carry(carry_), pqFrom(pqFrom_)
        {
        }

        void
        operator()(jtx::Env&, jtx::JTx& jt) const
        {
            jt.signer = [signer = signer, carry = carry, pqFrom = pqFrom](
                            jtx::Env&, jtx::JTx& jtx) {
                auto const pqk = pqOf(pqFrom ? *pqFrom : signer);

                // L key, or L key | R key. It is a signing field, so it is
                // set before anything is signed.
                jtx[sfSigningPubKey.getJsonName()] = strHex(
                    carry ? pq::join(signer.pk().slice(), makeSlice(pqk.key))
                          : Blob(
                                signer.pk().slice().data(),
                                signer.pk().slice().data() +
                                    signer.pk().slice().size()));

                Serializer ss;
                ss.add32(HashPrefix::txSign);
                jtx::parse(jtx.jv).addWithoutSigningFields(ss);
                auto const sigL =
                    ripple::sign(signer.pk(), signer.sk(), ss.slice());
                Slice const left{sigL.data(), sigL.size()};

                auto const message = pq::signingData(ss.slice(), left);
                auto const sigR = signR(pqk, message);

                // L signature | R signature
                jtx[sfTxnSignature.getJsonName()] =
                    strHex(pq::join(left, makeSlice(sigR)));
            };
        }
    };

    /** Multi-sign. Each signer signs for itself with its master key, in the
        given mode. */
    struct lrmsig
    {
        struct Reg
        {
            jtx::Account acct;
            Mode mode;
        };
        std::vector<Reg> signers;

        lrmsig(std::vector<Reg> signers_) : signers(std::move(signers_))
        {
            std::sort(
                signers.begin(), signers.end(), [](Reg const& a, Reg const& b) {
                    return a.acct.id() < b.acct.id();
                });
        }

        void
        operator()(jtx::Env&, jtx::JTx& jt) const
        {
            jt.signer = [mySigners = signers](jtx::Env&, jtx::JTx& jtx) {
                jtx[sfSigningPubKey.getJsonName()] = "";
                auto const st = jtx::parse(jtx.jv);
                auto& js = jtx[sfSigners.getJsonName()];
                for (std::size_t i = 0; i < mySigners.size(); ++i)
                {
                    auto const& e = mySigners[i];
                    auto& jo =
                        js[static_cast<Json::UInt>(i)][sfSigner.getJsonName()];
                    jo[jss::Account] = e.acct.human();

                    Serializer ss{buildMultiSigningData(st, e.acct.id())};
                    std::optional<PQ> pqk;
                    if (e.mode != classical)
                        pqk = pqOf(e.acct);

                    Slice const pk = e.acct.pk().slice();
                    if (e.mode == binding)
                    {
                        // a signer that carries its key signs over it
                        ss.addRaw(makeSlice(pqk->key));
                        jo[jss::SigningPubKey] =
                            strHex(pq::join(pk, makeSlice(pqk->key)));
                    }
                    else
                        jo[jss::SigningPubKey] = strHex(pk);

                    auto const sig = ripple::sign(
                        *publicKeyType(pk), e.acct.sk(), ss.slice());
                    Slice const left{sig.data(), sig.size()};

                    if (pqk)
                    {
                        auto const message = pq::signingData(ss.slice(), left);
                        auto const sigR = signR(*pqk, message);
                        jo[sfTxnSignature.getJsonName()] =
                            strHex(pq::join(left, makeSlice(sigR)));
                    }
                    else
                        jo[sfTxnSignature.getJsonName()] = strHex(left);
                }
            };
        }
    };

    static bool
    isBound(jtx::Env const& env, jtx::Account const& a)
    {
        return env.le(keylet::pqPublicKey(a.id())) != nullptr;
    }

    // An AccountSet that asks for the signing key's binding to be removed.
    static Json::Value
    removal(jtx::Account const& account)
    {
        Json::Value jv = jtx::noop(account);
        jv[jss::SetFlag] = asfRemovePQKey;
        return jv;
    }

public:
    void
    testDisabled()
    {
        testcase("Amendment disabled");
        using namespace jtx;

        Env env{*this, supported_amendments() - featurePQSignatures};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        // A two-part key or signature is refused before anything is
        // verified or charged.
        env(noop(alice), lr(alice, true), fee(XRP(1)), ter(telENV_RPC_FAILED));
        env(noop(alice), lr(alice, false), ter(telENV_RPC_FAILED));
        env.close();
        BEAST_EXPECT(!isBound(env, alice));

        // and classical signing is what it always was
        env(noop(alice));
        env.close();
    }

    void
    testBindAndUse(KeyType type)
    {
        testcase(
            std::string("Bind and use, ") +
            (type == KeyType::ed25519 ? "ed25519" : "secp256k1"));
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice", type};
        Account const mallory{"mallory", type};
        env.fund(XRP(10000), alice, mallory);
        env.close();

        auto const pqk = pqOf(alice);

        // Not bound: classical signatures work, and a post-quantum
        // signature without its key has nothing to be verified against.
        // That is a fact about the ledger, not a malformed transaction: it
        // is refused with the result preclaim gives, and not marked bad.
        BEAST_EXPECT(!isBound(env, alice));
        env(noop(alice));
        env(noop(alice), lr(alice, false), ter(tefBAD_AUTH));

        // Binding costs a drop per byte stored (the type byte included), on
        // top of the usual fee: exactly that, and not a drop less.
        auto const minFee = bindingFee(env, pqk.key);
        BEAST_EXPECT(pqk.key.size() == 46592);
        env(noop(alice), lr(alice, true), fee(tooLittle), ter(telINSUF_FEE_P));
        env(noop(alice), lr(alice, true), fee(minFee - 1), ter(telINSUF_FEE_P));
        BEAST_EXPECT(!isBound(env, alice));

        auto const before = env.balance(alice);
        env(noop(alice), lr(alice, true), fee(minFee));
        env.close();
        BEAST_EXPECT(env.balance(alice) == before - drops(minFee));

        // A binding is two objects: a small record with the fingerprint of
        // the key, which every signature check reads, and the key.
        {
            auto const binding = env.le(keylet::pqPublicKey(alice.id()));
            if (BEAST_EXPECT(binding))
            {
                BEAST_EXPECT(binding->getAccountID(sfAccount) == alice.id());
                BEAST_EXPECT(
                    binding->getFieldH256(sfPQKeyHash) ==
                    pq::keyHash(makeSlice(pqk.key)));
                BEAST_EXPECT(!binding->isFieldPresent(sfPQPublicKey));
            }
            auto const data = env.le(keylet::pqPublicKeyData(alice.id()));
            if (BEAST_EXPECT(data))
            {
                BEAST_EXPECT(data->getAccountID(sfAccount) == alice.id());
                BEAST_EXPECT(data->getFieldVL(sfPQPublicKey) == pqk.key);
                BEAST_EXPECT(!data->isFieldPresent(sfPQKeyHash));
            }
        }

        // Bound: the classical key no longer signs alone...
        env(noop(alice), ter(tefBAD_AUTH));
        // ...signs with the post-quantum key, at the ordinary fee...
        env(noop(alice), lr(alice, false));
        // ...and may still carry the key, which is checked against the
        // binding and costs nothing more. (A wallet does this until it has
        // seen the binding validated.)
        env(noop(alice), lr(alice, true));
        env.close();

        // A different key, even with a good signature by it, is refused:
        // carried in place of the bound one...
        env(noop(alice), lr(alice, true, mallory), ter(tefBAD_AUTH));
        // ...or just signing in its place.
        env(noop(alice), lr(alice, false, mallory), ter(tefBAD_AUTH));

        // Mallory is not affected by any of this.
        BEAST_EXPECT(!isBound(env, mallory));
        env(noop(mallory));
        env.close();

        // ledger_entry finds the object by the classical key's address
        {
            Json::Value params;
            params[jss::ledger_index] = jss::validated;
            params["pq_public_key"] = alice.human();
            auto const jr = env.rpc("json", "ledger_entry", to_string(params));
            auto const& node = jr[jss::result][jss::node];
            BEAST_EXPECT(node[sfAccount.jsonName] == alice.human());
            BEAST_EXPECT(
                node[sfPQKeyHash.jsonName] ==
                to_string(pq::keyHash(makeSlice(pqk.key))));
            BEAST_EXPECT(!node.isMember(sfPQPublicKey.jsonName));
        }
    }

    void
    testBindOnTec()
    {
        testcase("A claimed fee buys the binding");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        Account const nobody{"nobody"};
        env.fund(XRP(10000), alice);
        env.close();

        // Too little to create the destination: tec, fee claimed.
        auto const before = env.balance(alice);
        env(pay(alice, nobody, drops(1)),
            lr(alice, true),
            fee(XRP(1)),
            ter(tecNO_DST_INSUF_NATIVE));
        env.close();
        BEAST_EXPECT(env.balance(alice) == before - XRP(1));
        BEAST_EXPECT(isBound(env, alice));
        env(noop(alice), ter(tefBAD_AUTH));
        env(noop(alice), lr(alice, false));
    }

    void
    testRemove()
    {
        testcase("Remove");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        // Nothing bound: nothing to remove. (An unknown SetFlag did nothing
        // before the amendment; with it, this one reports what it found.)
        env(removal(alice), ter(tecNO_ENTRY));
        env.close();

        env(noop(alice), lr(alice, true), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(isBound(env, alice));

        // It takes both signatures: the classical key cannot shed its
        // post-quantum key by itself.
        env(removal(alice), ter(tefBAD_AUTH));
        BEAST_EXPECT(isBound(env, alice));

        env(removal(alice), lr(alice, false));
        env.close();
        BEAST_EXPECT(!isBound(env, alice));
        // both records go
        BEAST_EXPECT(!env.le(keylet::pqPublicKeyData(alice.id())));

        // Classical again.
        env(noop(alice));
        env(noop(alice), lr(alice, false), ter(tefBAD_AUTH));

        // Binding again is paid for again.
        env(noop(alice), lr(alice, true), fee(tooLittle), ter(telINSUF_FEE_P));
        env(noop(alice), lr(alice, true), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(isBound(env, alice));

        // A multi-signed AccountSet names no one key and removes nothing.
        env(signers(alice, 1, {{bob, 1}}), lr(alice, false));
        env.close();
        {
            Json::Value jv = removal(alice);
            env(jv, msig(bob), fee(XRP(1)), ter(tecNO_PERMISSION));
            env.close();
            BEAST_EXPECT(isBound(env, alice));
        }
    }

    void
    testFeeOwedWhenApplied()
    {
        testcase("The byte fee is owed in the ledger that binds");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        env(noop(alice), lr(alice, true), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(isBound(env, alice));

        // Two tickets, so that the order in which two transactions enter
        // the open ledger need not be the order they are applied in when it
        // closes: there, the lower ticket goes first.
        std::uint32_t const ticketSeq = env.seq(alice) + 1;
        env(ticket::create(alice, 2), lr(alice, false));
        env.close();

        auto const base =
            static_cast<std::uint64_t>(env.current()->fees().base.drops());

        // While the key is bound, carrying it costs nothing more, and the
        // open ledger takes this at the ordinary fee...
        env(noop(alice),
            lr(alice, true),
            ticket::use(ticketSeq + 1),
            fee(base));
        // ...and then the removal, which the closed ledger applies first.
        env(removal(alice), lr(alice, false), ticket::use(ticketSeq));
        BEAST_EXPECT(!isBound(env, alice));
        env.close();

        // Applied after the removal, the first transaction would bind the
        // key again, and it has not paid for that. It is not applied: the
        // key stays removed and the ticket unused.
        BEAST_EXPECT(!isBound(env, alice));
        BEAST_EXPECT(!env.le(keylet::pqPublicKeyData(alice.id())));
        BEAST_EXPECT(!env.le(keylet::ticket(alice.id(), ticketSeq)));
        BEAST_EXPECT(
            env.le(keylet::ticket(alice.id(), ticketSeq + 1)) != nullptr);

        // Paid for, it binds, whatever the order.
        env(noop(alice),
            lr(alice, true),
            ticket::use(ticketSeq + 1),
            fee(bindingFee(env, pqOf(alice).key)));
        env.close();
        BEAST_EXPECT(isBound(env, alice));
    }

    void
    testRegularKey()
    {
        testcase("Regular key");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        // only ever a key; never funded
        Account const reg{"reg"};
        env.fund(XRP(10000), alice);
        env.close();

        env(regkey(alice, reg));
        env.close();

        // The binding belongs to the key that signs, at that key's address.
        env(noop(alice), lr(reg, true), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(isBound(env, reg));
        BEAST_EXPECT(!isBound(env, alice));

        // The regular key is held to it; the master key is a different key.
        env(noop(alice), sig(reg), ter(tefBAD_AUTH));
        env(noop(alice), lr(reg, false));
        env(noop(alice), sig(alice));
        env.close();

        // The master key binds its own.
        env(noop(alice), lr(alice, true), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(isBound(env, alice));
        env(noop(alice), sig(alice), ter(tefBAD_AUTH));

        // A removal acts on the key that signs it.
        env(removal(alice), lr(reg, false));
        env.close();
        BEAST_EXPECT(!isBound(env, reg));
        BEAST_EXPECT(isBound(env, alice));
        env(noop(alice), sig(reg));
        env.close();
    }

    void
    testSharedKey()
    {
        testcase("One signing key, many accounts");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        // only ever a key; never funded
        Account const reg{"reg"};
        std::vector<Account> accounts;
        for (char const* name : {"shared1", "shared2", "shared3", "shared4"})
            accounts.emplace_back(name);
        for (auto const& a : accounts)
            env.fund(XRP(10000), a);
        env.close();
        for (auto const& a : accounts)
            env(regkey(a, reg));
        env.close();

        // ltPUBLIC_KEY objects in the last closed ledger. A binding is two.
        auto const countKeyObjects = [&env] {
            std::size_t n = 0;
            for (auto const& sle : env.closed()->sles)
                if (sle->getType() == ltPUBLIC_KEY)
                    ++n;
            return n;
        };
        BEAST_EXPECT(countKeyObjects() == 0);

        auto const pqk = pqOf(reg);
        auto const base =
            static_cast<std::uint64_t>(env.current()->fees().base.drops());

        // The first account the key signs LR for binds it, and pays for it.
        {
            auto const minFee = bindingFee(env, pqk.key);
            auto const before = env.balance(accounts[0]);
            env(noop(accounts[0]), lr(reg, true), fee(minFee));
            env.close();
            BEAST_EXPECT(env.balance(accounts[0]) == before - drops(minFee));
        }

        // The binding is at the key's address and nowhere else: one pair of
        // objects, however many accounts name the key.
        BEAST_EXPECT(isBound(env, reg));
        BEAST_EXPECT(countKeyObjects() == 2);
        for (auto const& a : accounts)
            BEAST_EXPECT(!isBound(env, a));

        // Every other account is held to that binding without having done
        // anything, signs LR without carrying the key, and pays the ordinary
        // fee. Carrying it again is accepted, stores nothing and adds no
        // byte fee.
        for (std::size_t i = 1; i < accounts.size(); ++i)
        {
            auto const& a = accounts[i];
            env(noop(a), sig(reg), ter(tefBAD_AUTH));
            auto const before = env.balance(a);
            env(noop(a), lr(reg, false), fee(base));
            env(noop(a), lr(reg, true), fee(base));
            env.close();
            BEAST_EXPECT(env.balance(a) == before - drops(2 * base));
            // The account's master key is another key.
            env(noop(a), sig(a));
        }
        env.close();
        BEAST_EXPECT(countKeyObjects() == 2);

        // Removal is by the key too. Through any one account it signs for,
        // it frees the key for all of them.
        env(removal(accounts.back()), lr(reg, false));
        env.close();
        BEAST_EXPECT(!isBound(env, reg));
        BEAST_EXPECT(countKeyObjects() == 0);
        for (auto const& a : accounts)
            env(noop(a), sig(reg));
        env.close();
    }

    void
    testMultiSign()
    {
        testcase("Multi-sign");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol", KeyType::ed25519};
        env.fund(XRP(10000), alice, bob, carol);
        env.close();

        env(signers(alice, 2, {{bob, 1}, {carol, 1}}));
        env.close();

        // classical
        env(noop(alice), msig(bob, carol), fee(XRP(1)));
        env.close();

        // Bob binds his key while signing for alice; alice pays for it:
        // the multi-signed fee and a drop per byte of his key, exactly.
        auto const minFee = bindingFee(env, pqOf(bob).key, 2);
        env(noop(alice),
            lrmsig({{bob, binding}, {carol, classical}}),
            fee(minFee - 1),
            ter(telINSUF_FEE_P));
        auto const before = env.balance(alice);
        env(noop(alice),
            lrmsig({{bob, binding}, {carol, classical}}),
            fee(minFee));
        env.close();
        BEAST_EXPECT(env.balance(alice) == before - drops(minFee));
        BEAST_EXPECT(isBound(env, bob));
        BEAST_EXPECT(!isBound(env, carol));
        BEAST_EXPECT(!isBound(env, alice));

        // Bob is now held to it wherever his key signs: as a signer...
        env(noop(alice), msig(bob, carol), fee(XRP(1)), ter(tefBAD_SIGNATURE));
        env(noop(alice),
            lrmsig({{bob, both}, {carol, classical}}),
            fee(XRP(1)));
        // ...and for his own account.
        env(noop(bob), ter(tefBAD_AUTH));
        env(noop(bob), lr(bob, false));
        env.close();

        // Carol follows.
        env(noop(alice), lrmsig({{bob, both}, {carol, binding}}), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(isBound(env, carol));
        // Carol signs alone while Bob signs with both keys: every signer
        // is held to its own binding.
        env(noop(alice),
            lrmsig({{bob, both}, {carol, classical}}),
            fee(XRP(1)),
            ter(tefBAD_SIGNATURE));
        // The same omission with nobody signing with both keys.
        env(noop(alice), msig(bob, carol), fee(XRP(1)), ter(tefBAD_SIGNATURE));
        env(noop(alice), lrmsig({{bob, both}, {carol, both}}), fee(XRP(1)));
        env.close();
    }

    void
    testRPCSign()
    {
        testcase("sign RPC");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        auto const pqk = pqOf(alice);
        std::string const keyL = strHex(alice.pk().slice());
        std::string const keyLR =
            strHex(pq::join(alice.pk().slice(), makeSlice(pqk.key)));
        // hex digits of a secp256k1 signature at its longest, and of the
        // post-quantum signature appended to an LR one
        constexpr std::size_t maxL = 2 * 72;
        constexpr std::size_t lenR = 2 * 135;

        auto signWith = [&](Json::Value extra) {
            Json::Value params = std::move(extra);
            params[jss::secret] = alice.name();
            params[jss::tx_json] = noop(alice);
            return env.rpc("json", "sign", to_string(params))[jss::result];
        };
        auto submit = [&](Json::Value const& signedResult) {
            return env.rpc(
                "submit", signedResult[jss::tx_blob].asString())[jss::result];
        };

        // Nothing asked for and nothing bound: L.
        {
            auto const r = signWith(Json::objectValue);
            BEAST_EXPECT(r[jss::status] == "success");
            BEAST_EXPECT(r[jss::tx_json][jss::SigningPubKey] == keyL);
            BEAST_EXPECT(
                r[jss::tx_json][jss::TxnSignature].asString().size() <= maxL);
        }

        // pq: LR, and since nothing is bound yet, the key is appended to
        // the SigningPubKey. It is the key a wallet derives from the same
        // seed.
        {
            Json::Value extra;
            extra[jss::pq] = true;
            auto const r = signWith(extra);
            BEAST_EXPECT(r[jss::status] == "success");
            BEAST_EXPECT(r[jss::tx_json][jss::SigningPubKey] == keyLR);
            BEAST_EXPECT(
                r[jss::tx_json][jss::TxnSignature].asString().size() > lenR);

            auto const s = submit(r);
            BEAST_EXPECT(s[jss::engine_result] == "tesSUCCESS");
            env.close();
            BEAST_EXPECT(isBound(env, alice));
        }

        // Bound: LR without being asked, and the key is not sent again.
        {
            auto const r = signWith(Json::objectValue);
            BEAST_EXPECT(r[jss::status] == "success");
            BEAST_EXPECT(r[jss::tx_json][jss::SigningPubKey] == keyL);
            BEAST_EXPECT(
                r[jss::tx_json][jss::TxnSignature].asString().size() > lenR);

            auto const s = submit(r);
            BEAST_EXPECT(s[jss::engine_result] == "tesSUCCESS");
            env.close();
        }

        // Bad parameters.
        {
            Json::Value extra;
            extra[jss::pq] = "yes";
            BEAST_EXPECT(signWith(extra).isMember(jss::error));
        }
        {
            Json::Value extra;
            extra[jss::pq_seed] = "not a seed";
            BEAST_EXPECT(signWith(extra).isMember(jss::error));
        }
        {
            Json::Value extra;
            extra[jss::pq] = false;
            extra[jss::pq_bind] = true;
            BEAST_EXPECT(signWith(extra).isMember(jss::error));
        }
    }

    void
    testMetadata()
    {
        testcase("The key stays out of metadata");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        // The binding transaction carries the 46 KB key, and creates an
        // object holding it. Its metadata must not repeat it.
        env(noop(alice), lr(alice, true), fee(XRP(1)));
        auto const meta = env.meta();
        if (BEAST_EXPECT(meta))
        {
            Serializer s;
            meta->add(s);
            BEAST_EXPECT(s.size() < 2048);
        }
        BEAST_EXPECT(isBound(env, alice));
    }

    void
    testKeyFile()
    {
        testcase("Key file, then the ledger");
        using namespace jtx;

        Env env{*this, supported_amendments()};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        beast::temp_dir dir;
        auto const entry = static_cast<std::uint32_t>(
            pq::expandedKeyBytes(pq::KeyType::uovIp));
        auto const file =
            PQKeyFile::open(dir.file("pqkeys.cache"), 16, entry, env.journal);
        BEAST_EXPECT(file->isOpen());
        pqkey::setKeyFile(file);
        // Only one key is held in place in memory, so that the two accounts
        // keep pushing each other out and each key has to be found again:
        // in the file, as a pointer into the mapping.
        pq::setExpandedCacheEntries(1);

        // Binding in a closed ledger files the key.
        env(noop(alice), lr(alice, true), fee(XRP(1)));
        env(noop(bob), lr(bob, true), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(file->size() == 2);
        BEAST_EXPECT(
            file->get(pq::keyHash(makeSlice(pqOf(alice).key))) != nullptr);

        // Alice, then Bob, then Alice: each finds the other's key in
        // memory and its own in the file.
        auto const hitsBefore = file->stats().hits;
        env(noop(alice), lr(alice, false));
        env(noop(bob), lr(bob, false));
        env(noop(alice), lr(alice, false));
        env.close();
        BEAST_EXPECT(file->stats().hits > hitsBefore);

        // Without the file the key comes from the ledger, and everything
        // still verifies.
        pqkey::setKeyFile(nullptr);
        env(noop(bob), lr(bob, false));
        env(noop(alice), lr(alice, false));
        env(noop(bob), lr(bob, false));
        env.close();

        // A file that has lost its contents is refilled from the ledger.
        auto const empty =
            PQKeyFile::open(dir.file("pqkeys2.cache"), 16, entry, env.journal);
        pqkey::setKeyFile(empty);
        env(noop(alice), lr(alice, false));
        env(noop(bob), lr(bob, false));
        env(noop(alice), lr(alice, false));
        env.close();
        BEAST_EXPECT(empty->size() >= 1);

        pqkey::setKeyFile(nullptr);
        pq::setExpandedCacheEntries(128);
    }

    void
    run() override
    {
        testDisabled();
        testBindAndUse(KeyType::secp256k1);
        testBindAndUse(KeyType::ed25519);
        testBindOnTec();
        testRemove();
        testFeeOwedWhenApplied();
        testRegularKey();
        testSharedKey();
        testMultiSign();
        testRPCSign();
        testMetadata();
        testKeyFile();
    }
};

BEAST_DEFINE_TESTSUITE(PQSignatures, app, ripple);

}  // namespace test
}  // namespace ripple
