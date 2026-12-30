//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 XRPL-Labs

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

#include <test/app/SetHook_wasm.h>
#include <test/jtx.h>
#include <test/jtx/hook.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/applySteps.h>
#include <xrpld/app/tx/detail/ApplyContext.h>
#include <xrpld/app/tx/detail/Export.h>
#include <xrpld/app/tx/detail/Import.h>
#include <xrpld/ledger/OpenView.h>
#include <xrpld/ledger/Sandbox.h>
#include <xrpl/basics/base64.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/json/json_writer.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/STValidation.h>
#include <xrpl/protocol/Sign.h>
#include <xrpl/protocol/TxMeta.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/jss.h>

#include <deque>
#include <utility>

namespace ripple {
namespace test {

/** The export transactors (see Export.h): ttEXPORT's checks, its use of the
    account's signer list and shadow tickets, and validators signing and
    finalizing pending exports.

    ttEXPORT is hook-emitted, so its preflight runs as emit() runs it and its
    doApply runs directly. The Import that brings a ticketed export back is
    tested end to end with XPOPs built here, in the list form ExportRelay
    produces; a full hook round trip is left to the hook suites. */
class Export_test : public beast::unit_test::suite
{
    using KeyPair = std::pair<PublicKey, SecretKey>;

    // An export names another network (Export::destination, absent NetworkID
    // meaning 0, XRPL) and is refused for this one, so the node under test
    // must not be network 0 itself, as the default test config is.
    static std::unique_ptr<Config>
    xahau(std::unique_ptr<Config> cfg = jtx::envconfig())
    {
        cfg->NETWORK_ID = 21337;
        return cfg;
    }

    // a payment from `from` on the other network, ready to be multisigned
    static STObject
    payment(
        AccountID const& from,
        std::uint32_t drops,
        std::optional<std::uint32_t> ticket = std::nullopt,
        std::optional<std::uint32_t> boundTo = std::nullopt)
    {
        STObject t(sfExportedTxn);
        t.setFieldU16(sfTransactionType, ttPAYMENT);
        t.setAccountID(sfAccount, from);
        t.setAccountID(sfDestination, noAccount());
        t.setFieldAmount(sfAmount, XRPAmount{drops});
        t.setFieldAmount(sfFee, XRPAmount{1000});
        t.setFieldU32(sfSequence, 0);
        t.setFieldVL(sfSigningPubKey, Slice{});
        if (ticket)
            t.setFieldU32(sfTicketSequence, *ticket);
        if (boundTo)
            t.setFieldU32(sfOperationLimit, *boundTo);
        return t;
    }

    static uint256
    txid(STObject const& inner)
    {
        Serializer s;
        inner.add(s);
        return STTx{SerialIter{s.slice()}}.getTransactionID();
    }

    static STArray
    signerEntries(std::vector<AccountID> const& accounts)
    {
        STArray a(sfSignerEntries);
        for (auto const& acc : accounts)
        {
            STObject e(sfSignerEntry);
            e.setAccountID(sfAccount, acc);
            e.setFieldU16(sfSignerWeight, 1);
            a.push_back(std::move(e));
        }
        return a;
    }

    // `acc`'s signer list on network `nid`, as Import records it: in its
    // ltEXPORTER, made here if need be
    static void
    setSignerList(
        OpenView& view,
        AccountID const& acc,
        STArray const& entries,
        std::uint32_t quorum = 1,
        std::uint32_t nid = 0)
    {
        Sandbox sb(&view, tapNONE);
        auto const account = sb.peek(keylet::account(acc));
        bool const had = sb.exists(keylet::exporter(acc, nid));
        auto const ex = exporterOf(
            sb, account, nid, beast::Journal{beast::Journal::getNullSink()});
        auto l = STObject::makeInnerObject(sfExportSignerList);
        l[sfSignerQuorum] = quorum;
        l.setFieldArray(sfSignerEntries, entries);
        l[sfLedgerSequence] = 1;
        l[sfTransactionIndex] = 0;
        ex->peekFieldObject(sfExportSignerList) = std::move(l);
        if (had)
            sb.update(ex);
        else
            sb.insert(ex);
        sb.update(account);
        sb.apply(view);
    }

    // Makes `keys` export keys of the UNL, as its key reports would have:
    // each the key of a validator of its own on the UNLReport, recorded on
    // that validator's account. A signer list naming the account of any of
    // them is then "one of ours" (listsExportKey), which is what lets the
    // ledger act for an exporter. Nobody holds their secrets, so nothing
    // listing them is ever signed here.
    static void
    registerExportKeys(OpenView& view, std::vector<PublicKey> const& keys)
    {
        auto const k = keylet::UNLReport();
        bool const had = view.exists(k);
        auto unl = had ? std::make_shared<SLE>(*view.read(k))
                       : std::make_shared<SLE>(k);
        STArray validators = unl->isFieldPresent(sfActiveValidators)
            ? unl->getFieldArray(sfActiveValidators)
            : STArray(sfActiveValidators);
        for (auto const& key : keys)
        {
            auto const master = randomKeyPair(KeyType::ed25519).first;
            auto const id = calcAccountID(master);
            STObject v(sfActiveValidator);
            v.setFieldVL(sfPublicKey, master.slice());
            v.setAccountID(sfAccount, id);
            validators.push_back(std::move(v));

            auto acc = std::make_shared<SLE>(keylet::account(id));
            acc->setAccountID(sfAccount, id);
            acc->setFieldU32(sfSequence, 1);
            STArray held(sfExportKeys);
            STObject e(sfExportKeyEntry);
            e.setFieldVL(sfExportKey, key.slice());
            e.setFieldU32(sfCloseTime, 1);
            held.push_back(std::move(e));
            acc->setFieldArray(sfExportKeys, held);
            view.rawInsert(acc);
        }
        unl->setFieldArray(sfActiveValidators, validators);
        if (had)
            view.rawReplace(unl);
        else
            view.rawInsert(unl);
    }
    // `acc`'s ltEXPORTER on network `nid`, as the open ledger has it
    static std::shared_ptr<SLE const>
    exporter(jtx::Env& env, jtx::Account const& acc, std::uint32_t nid = 0)
    {
        return env.le(keylet::exporter(acc.id(), nid));
    }

    // ttEXPORT's doApply, as the hook's emission would reach it
    static TER
    applyExport(jtx::Env& env, OpenView& view, STTx const& tx)
    {
        ApplyContext ctx(
            env.app(),
            view,
            tx,
            tesSUCCESS,
            XRPAmount{0},
            tapNONE,
            env.journal);
        Export ex(ctx);
        auto const ter = ex.doApply();
        if (isTesSuccess(ter))
            ctx.apply(ter);
        return ter;
    }

    // ttEXPORT as a hook would emit it
    static STTx
    exportTx(
        jtx::Env& env,
        AccountID const& from,
        STObject const& inner,
        std::uint32_t flags = 0,
        bool emitted = true,
        uint256 const& hook = uint256{3})
    {
        auto const nid = env.app().config().NETWORK_ID;
        auto const seq = env.current()->seq();
        return STTx(ttEXPORT, [&](STObject& o) {
            o.setAccountID(sfAccount, from);
            o.setFieldAmount(sfFee, XRPAmount{100000});
            o.setFieldU32(sfSequence, 0);
            o.setFieldVL(sfSigningPubKey, Slice{});
            o.setFieldU32(sfFirstLedgerSequence, seq);
            o.setFieldU32(sfLastLedgerSequence, seq + 5);
            if (flags)
                o.setFieldU32(sfFlags, flags);
            if (nid > 1024)
                o.setFieldU32(sfNetworkID, nid);
            o.set(std::make_unique<STObject>(inner));
            if (emitted)
            {
                auto d = std::make_unique<STObject>(sfEmitDetails);
                d->setFieldU32(sfEmitGeneration, 1);
                d->setFieldU64(sfEmitBurden, 1);
                d->setFieldH256(sfEmitParentTxnID, uint256{1});
                d->setFieldH256(sfEmitNonce, uint256{2});
                d->setFieldH256(sfEmitHookHash, hook);
                d->setAccountID(sfEmitCallback, from);
                o.set(std::move(d));
            }
        });
    }

    static STTx
    signTx(
        std::uint32_t nid,
        std::uint32_t created,
        uint256 const& id,
        KeyPair const& kp,
        Slice const& data)
    {
        auto const acc = calcAccountID(kp.first);
        return STTx(ttEXPORT_SIGN, [&](STObject& o) {
            o[sfAccount] = AccountID();
            if (nid > 1024)
                o[sfNetworkID] = nid;
            o[sfLedgerSequence] = created;
            o[sfTransactionHash] = id;
            auto& s = o.peekFieldObject(sfSigner);
            s[sfAccount] = acc;
            s[sfSigningPubKey] = kp.first.slice();
            s[sfTxnSignature] = sign(kp.first, kp.second, data);
        });
    }

    // a pending export, as ttEXPORT would have left it in ledger `created`
    static Keylet
    pending(
        OpenView& view,
        AccountID const& owner,
        STObject const& inner,
        std::uint32_t created,
        STArray const& entries,
        std::optional<uint256> hook = std::nullopt)
    {
        auto const k = keylet::exportedTxn(created, txid(inner));
        auto const sle = std::make_shared<SLE>(k);
        sle->setAccountID(sfOwner, owner);
        sle->set(std::make_unique<STObject>(inner));
        sle->setFieldH256(sfTransactionHash, txid(inner));
        sle->setFieldU32(sfLedgerSequence, created);
        sle->setFieldArray(sfSignerEntries, entries);
        sle->setFieldU32(sfSignerQuorum, 1);
        (*sle)[~sfEmitHookHash] = hook;
        view.rawInsert(sle);
        return k;
    }

    static std::vector<AccountID>
    signersOf(ReadView const& view, Keylet const& k)
    {
        std::vector<AccountID> out;
        auto const sle = view.read(k);
        if (!sle)
            return out;
        auto const& inner =
            sle->peekAtField(sfExportedTxn).downcast<STObject>();
        if (inner.isFieldPresent(sfSigners))
            for (auto const& s : inner.getFieldArray(sfSigners))
                out.push_back(s[sfAccount]);
        return out;
    }

    // the metadata node an export transaction left on ltEXPORTED_TXN
    static std::optional<STObject>
    exportNode(OpenView const& view, TxType type, SField const& nodeType)
    {
        for (auto const& [tx, meta] : view.txs)
        {
            if (tx->getTxnType() != type || !meta)
                continue;
            for (auto const& n : meta->getFieldArray(sfAffectedNodes))
                if (n.getFName() == nodeType &&
                    n.getFieldU16(sfLedgerEntryType) == ltEXPORTED_TXN)
                    return n;
        }
        return std::nullopt;
    }

    void
    testPreflight()
    {
        testcase("export preflight");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        auto const nid = env.app().config().NETWORK_ID;
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        auto const b = calcAccountID(randomKeyPair(KeyType::ed25519).first);

        auto const pf = [&](STTx const& tx) {
            return preflight(
                       env.app(),
                       env.current()->rules(),
                       tx,
                       tapPREFLIGHT_EMIT,
                       env.journal)
                .ter;
        };

        auto const good = payment(alice.id(), 10, 7, nid);
        BEAST_EXPECT(pf(exportTx(env, alice.id(), good)) == tesSUCCESS);
        // without a ticket too: the pool supplies one when it applies
        BEAST_EXPECT(
            pf(exportTx(env, alice.id(), payment(alice.id(), 10, {}, nid))) ==
            tesSUCCESS);
        // never unbound
        BEAST_EXPECT(
            pf(exportTx(env, alice.id(), payment(alice.id(), 10))) ==
            temMALFORMED);

        // emitted only
        BEAST_EXPECT(
            isTemMalformed(pf(exportTx(env, alice.id(), good, 0, false))));

        BEAST_EXPECT(
            pf(exportTx(env, alice.id(), good, 0x00010000)) == temINVALID_FLAG);

        // the inner transaction: from the hook account, unsigned, elsewhere
        BEAST_EXPECT(
            pf(exportTx(env, alice.id(), payment(a, 10, 7, nid))) ==
            temMALFORMED);
        {
            auto signed_ = good;
            signed_.setFieldVL(sfTxnSignature, Blob{1, 2, 3});
            BEAST_EXPECT(
                pf(exportTx(env, alice.id(), signed_)) == temMALFORMED);
        }
        {
            auto here = good;
            here.setFieldU32(sfNetworkID, nid);
            BEAST_EXPECT(pf(exportTx(env, alice.id(), here)) == temMALFORMED);
        }

        // every export is bound back here (OperationLimit, Sequence 0); the
        // ticket, if the hook left it out, comes from the pool when it applies
        {
            STObject sls(sfExportedTxn);
            sls.setFieldU16(sfTransactionType, ttSIGNER_LIST_SET);
            sls.setAccountID(sfAccount, alice.id());
            sls.setFieldAmount(sfFee, XRPAmount{1000});
            sls.setFieldU32(sfSequence, 0);
            sls.setFieldU32(sfSignerQuorum, 0);
            sls.setFieldVL(sfSigningPubKey, Slice{});
            BEAST_EXPECT(pf(exportTx(env, alice.id(), sls)) == temMALFORMED);
            sls.setFieldU32(sfOperationLimit, nid);
            BEAST_EXPECT(pf(exportTx(env, alice.id(), sls)) == tesSUCCESS);
            sls.setFieldU32(sfTicketSequence, 3);
            BEAST_EXPECT(pf(exportTx(env, alice.id(), sls)) == tesSUCCESS);
            sls.setFieldU32(sfSequence, 5);
            BEAST_EXPECT(pf(exportTx(env, alice.id(), sls)) == temMALFORMED);
        }

        // Nothing is filled in for a hook, so the Fee it emits is the Fee
        // the UNL signs: a Fee of 0, which once asked the ledger for one,
        // is no fee. (xport_prepare() is what prices an export now.)
        {
            auto unpriced = good;
            unpriced.setFieldAmount(sfFee, XRPAmount{0});
            BEAST_EXPECT(pf(exportTx(env, alice.id(), unpriced)) == temBAD_FEE);
            unpriced.setFieldAmount(sfFee, XRPAmount{1});
            BEAST_EXPECT(pf(exportTx(env, alice.id(), unpriced)) == tesSUCCESS);
        }

        // one base fee per signer in the account's list
        {
            env.fund(XRP(10000), alice);
            env.close();
            OpenView view(open_ledger, env.closed()->rules(), env.closed());
            auto const fee = [&](std::vector<AccountID> const& signers) {
                setSignerList(view, alice.id(), signerEntries(signers));
                return Export::calculateBaseFee(
                    view, exportTx(env, alice.id(), good));
            };
            BEAST_EXPECT(fee({a, b}) - fee({a}) == view.fees().base);
        }

        {
            Env off{*this, supported_amendments() - featureExport};
            BEAST_EXPECT(
                preflight(
                    off.app(),
                    off.current()->rules(),
                    exportTx(off, alice.id(), good),
                    tapPREFLIGHT_EMIT,
                    off.journal)
                    .ter == temDISABLED);
        }
    }

    void
    testNetworkTxPreflight()
    {
        testcase("export sign and final preflight");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        auto const nid = env.app().config().NETWORK_ID;
        auto const kp = randomKeyPair(KeyType::ed25519);
        auto const acc = calcAccountID(kp.first);
        auto const inner = payment(alice.id(), 1);
        auto const data = buildMultiSigningData(inner, acc);

        auto const pf = [&](STTx const& tx) {
            return preflight(
                       env.app(),
                       env.current()->rules(),
                       tx,
                       tapNONE,
                       env.journal)
                .ter;
        };
        // a good ttEXPORT_SIGN or ttEXPORT_FINAL, with `tweak` applied last
        auto const make = [&](TxType type, auto&& tweak) {
            return STTx(type, [&](STObject& o) {
                o[sfAccount] = AccountID();
                if (nid > 1024)
                    o[sfNetworkID] = nid;
                o[sfLedgerSequence] = 10u;
                o[sfTransactionHash] = txid(inner);
                if (type == ttEXPORT_SIGN)
                {
                    auto& s = o.peekFieldObject(sfSigner);
                    s[sfAccount] = acc;
                    s[sfSigningPubKey] = kp.first.slice();
                    s[sfTxnSignature] = sign(kp.first, kp.second, data.slice());
                }
                else
                    o[sfOwner] = alice.id();
                tweak(o);
            });
        };
        auto const none = [](STObject&) {};

        for (auto const type : {ttEXPORT_SIGN, ttEXPORT_FINAL})
        {
            BEAST_EXPECT(pf(make(type, none)) == tesSUCCESS);

            // network generated: account zero, free, unsigned, unsequenced,
            // no flags, no ticket
            using F = std::function<void(STObject&)>;
            for (F const& bad : std::initializer_list<F>{
                     [&](STObject& o) { o[sfAccount] = alice.id(); },
                     [](STObject& o) {
                         o.setFieldAmount(sfFee, XRPAmount{10});
                     },
                     [](STObject& o) { o[sfSequence] = 1u; },
                     [](STObject& o) { o.setFieldU32(sfFlags, 0x00010000); },
                     [&](STObject& o) {
                         o[sfSigningPubKey] = kp.first.slice();
                     },
                     [](STObject& o) {
                         o.setFieldVL(sfTxnSignature, Blob{1, 2});
                     },
                     [](STObject& o) {
                         o.setFieldArray(sfSigners, STArray(sfSigners));
                     },
                     [](STObject& o) { o[sfTicketSequence] = 1u; }})
                BEAST_EXPECT(pf(make(type, bad)) == temMALFORMED);
        }

        // a signature carries nothing but what the ledger builds: it is
        // free, and any other field would give one signature another txid
        BEAST_EXPECT(pf(make(ttEXPORT_SIGN, [](STObject& o) {
                         o[sfLastLedgerSequence] = 100u;
                     })) == temMALFORMED);
        BEAST_EXPECT(pf(make(ttEXPORT_SIGN, [](STObject& o) {
                         o[sfSourceTag] = 1u;
                     })) == temMALFORMED);
        BEAST_EXPECT(pf(make(ttEXPORT_SIGN, [](STObject& o) {
                         o.setFieldU32(sfFlags, 0);
                     })) == temMALFORMED);

        // the signer must be the account of a real key
        BEAST_EXPECT(pf(make(ttEXPORT_SIGN, [&](STObject& o) {
                         o.peekFieldObject(sfSigner)[sfAccount] = alice.id();
                     })) == temMALFORMED);
        BEAST_EXPECT(pf(make(ttEXPORT_SIGN, [](STObject& o) {
                         o.peekFieldObject(sfSigner).setFieldVL(
                             sfSigningPubKey, Blob{1, 2, 3});
                     })) == temMALFORMED);

        // nothing to sign or close: preclaim, not preflight, says so
        {
            OpenView view(open_ledger, env.closed()->rules(), env.closed());
            BEAST_EXPECT(
                Export::preclaim(PreclaimContext(
                    env.app(),
                    view,
                    tesSUCCESS,
                    make(ttEXPORT_SIGN, none),
                    tapNONE)) == tefFAILURE);
            BEAST_EXPECT(
                Export::preclaim(PreclaimContext(
                    env.app(),
                    view,
                    tesSUCCESS,
                    make(ttEXPORT_FINAL, none),
                    tapNONE)) == tefFAILURE);
        }

        {
            Env off{*this, supported_amendments() - featureExport};
            BEAST_EXPECT(
                preflight(
                    off.app(),
                    off.current()->rules(),
                    make(ttEXPORT_FINAL, none),
                    tapNONE,
                    off.journal)
                    .ter == temDISABLED);
        }
    }

    void
    testShadowTicket()
    {
        testcase("shadow tickets");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        auto const nid = env.app().config().NETWORK_ID;
        OpenView view(open_ledger, env.closed()->rules(), env.closed());
        setSignerList(
            view,
            alice.id(),
            signerEntries(
                {calcAccountID(randomKeyPair(KeyType::ed25519).first)}));

        auto const owners = [&]() {
            return view.read(keylet::account(alice.id()))
                ->getFieldU32(sfOwnerCount);
        };
        auto const apply = [&](STObject const& inner) {
            return applyExport(env, view, exportTx(env, alice.id(), inner));
        };
        auto const ticket = [&](std::uint32_t t) {
            return view.read(keylet::shadowTicket(alice.id(), 0, t));
        };

        auto const before = owners();

        // no ticket named and none pooled: nothing to export with
        BEAST_EXPECT(apply(payment(alice.id(), 1, {}, nid)) == tecNO_ENTRY);
        BEAST_EXPECT(!ticket(7));
        BEAST_EXPECT(owners() == before);

        // a ticket the hook named: a shadow ticket, held against the reserve
        auto const first = payment(alice.id(), 4, 7, nid);
        BEAST_EXPECT(apply(first) == tesSUCCESS);
        BEAST_EXPECT(ticket(7));
        BEAST_EXPECT(
            ticket(7) && (*ticket(7))[sfTransactionHash] == txid(first));
        BEAST_EXPECT(owners() == before + 1);

        // both name the hook its Import (or a close below quorum) calls back
        BEAST_EXPECT(ticket(7) && (*ticket(7))[~sfEmitHookHash] == uint256{3});

        // the pending export is attributed to the exporter
        auto const k = keylet::exportedTxn(view.seq(), txid(first));
        BEAST_EXPECT(view.read(k) && (*view.read(k))[sfOwner] == alice.id());
        BEAST_EXPECT(
            view.read(k) && (*view.read(k))[~sfEmitHookHash] == uint256{3});

        // the same export again in this ledger
        BEAST_EXPECT(apply(first) == tecDUPLICATE);

        // exporting again with the ticket repoints it
        auto const second = payment(alice.id(), 5, 7, nid);
        BEAST_EXPECT(apply(second) == tesSUCCESS);
        BEAST_EXPECT(
            ticket(7) && (*ticket(7))[sfTransactionHash] == txid(second));
        BEAST_EXPECT(owners() == before + 1);

        // The pool's last ticket is the ledger's, for its refill: a hook
        // gets no ticket from a pool of one, named or not, but with two
        // draws the lowest, and the last stays.
        auto const setPool = [&](std::vector<std::uint32_t> tickets) {
            auto sle = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            ExportTickets t;
            for (auto const x : tickets)
                t.insert(x);
            t.store(*sle);
            view.rawReplace(sle);
        };
        auto const pool = [&]() {
            return ExportTickets::load(
                *view.read(keylet::exporter(alice.id(), 0)));
        };
        setPool({20});
        BEAST_EXPECT(apply(payment(alice.id(), 6, {}, nid)) == tecNO_ENTRY);
        BEAST_EXPECT(apply(payment(alice.id(), 6, 20, nid)) == tecNO_ENTRY);
        BEAST_EXPECT(pool().count() == 1 && !ticket(20));
        // a ticket of its own is not the pool's to keep
        BEAST_EXPECT(apply(payment(alice.id(), 6, 21, nid)) == tesSUCCESS);
        BEAST_EXPECT(pool().count() == 1 && ticket(21));
        setPool({20, 30});
        BEAST_EXPECT(apply(payment(alice.id(), 8, {}, nid)) == tesSUCCESS);
        BEAST_EXPECT(pool().count() == 1 && pool().contains(30));
        BEAST_EXPECT(ticket(20));
    }

    void
    testSignerList()
    {
        testcase("export signer list");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const nid = env.app().config().NETWORK_ID;
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        OpenView view(open_ledger, env.closed()->rules(), env.closed());
        setSignerList(view, alice.id(), signerEntries({a}), 1);

        // only an account whose signer list is known can export
        auto const preclaim = [&](AccountID const& from) {
            return Export::preclaim(PreclaimContext(
                env.app(),
                view,
                tesSUCCESS,
                exportTx(env, from, payment(from, 1)),
                tapNONE));
        };
        BEAST_EXPECT(preclaim(alice.id()) == tesSUCCESS);
        BEAST_EXPECT(preclaim(bob.id()) == tecNO_TARGET);

        // A ticket the hook names must be one the ledger knows of there: in
        // its pool (and not the pool's last, which is the ledger's), or
        // held by an export of its own in flight. Anything else is refused
        // before it can wait on a ticket that never was, or is long spent.
        {
            auto const named = [&](std::uint32_t ticket) {
                return Export::preclaim(PreclaimContext(
                    env.app(),
                    view,
                    tesSUCCESS,
                    exportTx(env, alice.id(), payment(alice.id(), 1, ticket)),
                    tapNONE));
            };
            auto const pool = [&](std::vector<std::uint32_t> const& held) {
                auto ex = std::make_shared<SLE>(
                    *view.read(keylet::exporter(alice.id(), 0)));
                ExportTickets t;
                for (auto const ticket : held)
                    t.insert(ticket);
                t.store(*ex);
                view.rawReplace(ex);
            };
            BEAST_EXPECT(named(55) == tecNO_ENTRY);
            pool({55, 56});
            BEAST_EXPECT(named(55) == tesSUCCESS);
            BEAST_EXPECT(named(57) == tecNO_ENTRY);
            pool({55});
            BEAST_EXPECT(named(55) == tecNO_ENTRY);
            pool({});
            BEAST_EXPECT(
                Export::ticketUsable(view, alice.id(), 0, 55) == false);
        }

        // the pending export snapshots it
        auto const pay = payment(alice.id(), 1, 7, nid);
        BEAST_EXPECT(
            applyExport(env, view, exportTx(env, alice.id(), pay)) ==
            tesSUCCESS);
        if (auto const p =
                view.read(keylet::exportedTxn(view.seq(), txid(pay)));
            BEAST_EXPECT(p))
        {
            BEAST_EXPECT(p->getFieldArray(sfSignerEntries).size() == 1);
            BEAST_EXPECT((*p)[sfSignerQuorum] == 1);
        }

        // one UNL validator with an export key on its account
        auto const master = randomKeyPair(KeyType::secp256k1);
        auto const key = randomKeyPair(KeyType::ed25519);
        {
            auto unl = std::make_shared<SLE>(keylet::UNLReport());
            STArray avs(sfActiveValidators);
            avs.push_back(STObject::makeInnerObject(sfActiveValidator));
            avs.back()[sfPublicKey] = master.first.slice();
            unl->setFieldArray(sfActiveValidators, avs);
            if (view.exists(keylet::UNLReport()))
                view.rawReplace(unl);
            else
                view.rawInsert(unl);

            auto const id = calcAccountID(master.first);
            auto acc = std::make_shared<SLE>(keylet::account(id));
            acc->setAccountID(sfAccount, id);
            acc->setFieldAmount(sfBalance, XRPAmount{100'000'000});
            acc->setFieldU32(sfSequence, 1);
            STArray keys(sfExportKeys);
            keys.push_back(STObject::makeInnerObject(sfExportKeyEntry));
            keys.back().setFieldVL(sfExportKey, key.first.slice());
            keys.back().setFieldU32(sfCloseTime, 0);
            acc->setFieldArray(sfExportKeys, keys);
            view.rawInsert(acc);
        }

        // a SignerListSet without entries moves onto the current export keys
        STObject sls(sfExportedTxn);
        sls.setFieldU16(sfTransactionType, ttSIGNER_LIST_SET);
        sls.setAccountID(sfAccount, alice.id());
        sls.setFieldAmount(sfFee, XRPAmount{1000});
        sls.setFieldU32(sfSequence, 0);
        sls.setFieldU32(sfTicketSequence, 3);
        sls.setFieldU32(sfOperationLimit, nid);
        sls.setFieldU32(sfSignerQuorum, 0);
        sls.setFieldVL(sfSigningPubKey, Slice{});
        BEAST_EXPECT(
            applyExport(env, view, exportTx(env, alice.id(), sls)) ==
            tesSUCCESS);

        auto const st = view.read(keylet::shadowTicket(alice.id(), 0, 3));
        auto const p = st ? view.read(keylet::exportedTxn(
                                view.seq(), (*st)[sfTransactionHash]))
                          : nullptr;
        BEAST_EXPECT(p);
        if (!p)
            return;
        auto const& inner = p->peekAtField(sfExportedTxn).downcast<STObject>();
        BEAST_EXPECT(inner[sfSignerQuorum] == 1);
        BEAST_EXPECT(
            inner.getFieldArray(sfSignerEntries).size() == 1 &&
            inner.getFieldArray(sfSignerEntries)[0][sfAccount] ==
                calcAccountID(key.first));
        // signed by the list the account holds now, not the new one
        BEAST_EXPECT(
            p->getFieldArray(sfSignerEntries).size() == 1 &&
            p->getFieldArray(sfSignerEntries)[0][sfAccount] == a);
    }

    void
    testSignAndFinal()
    {
        testcase("export sign and final");
        using namespace jtx;

        Env env{
            *this,
            xahau(envconfig(validator, "")),
            supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        for (int i = 0; i < 6; ++i)
            env.close();

        auto const nid = env.app().config().NETWORK_ID;

        // this validator's export key, and another listed one held here
        auto const nominee = env.app().getExportKeys().nominate(*env.closed());
        BEAST_EXPECT(nominee);
        if (!nominee)
            return;
        auto const ours = calcAccountID(nominee->first);
        auto const other = randomKeyPair(KeyType::ed25519);
        auto const stranger = randomKeyPair(KeyType::ed25519);
        auto const entries = signerEntries({ours, calcAccountID(other.first)});

        // A closed-ledger view: ripple::apply only generates metadata for
        // those (ApplyStateTable::apply), as when a ledger is built. The
        // Owner attribution and the DeletedNode result are what relayers
        // read. Its seq is the closed ledger's, so a pending export from
        // the ledger before sorts below it in Export::accept's walk.
        OpenView view(env.closed().get(), env.closed());
        auto const created = view.seq() - 1;
        auto const inner = payment(alice.id(), 10);
        auto const id = txid(inner);
        auto const k = pending(view, alice.id(), inner, created, entries);

        auto const apply = [&](STTx const& tx) {
            return ripple::apply(env.app(), view, tx, tapNONE, env.journal).ter;
        };
        auto const data = [&](KeyPair const& kp) {
            return buildMultiSigningData(inner, calcAccountID(kp.first));
        };

        // the validator signs once
        BEAST_EXPECT(Export::accept(env.app(), view, env.journal));
        BEAST_EXPECT(signersOf(view, k) == std::vector<AccountID>{ours});
        BEAST_EXPECT(!Export::accept(env.app(), view, env.journal));

        // and its signature is attributed to the exporter
        auto const signNode = exportNode(view, ttEXPORT_SIGN, sfModifiedNode);
        BEAST_EXPECT(
            signNode &&
            signNode->peekAtField(sfFinalFields)
                    .downcast<STObject>()
                    .getAccountID(sfOwner) == alice.id());

        // only listed accounts, with good signatures, once each
        BEAST_EXPECT(
            apply(signTx(nid, created, id, stranger, data(stranger).slice())) ==
            tefBAD_AUTH);
        BEAST_EXPECT(
            apply(signTx(nid, created, id, other, data(stranger).slice())) ==
            tefBAD_SIGNATURE);
        BEAST_EXPECT(
            apply(signTx(nid, created, id, other, data(other).slice())) ==
            tesSUCCESS);
        BEAST_EXPECT(
            apply(signTx(nid, created, id, other, data(other).slice())) ==
            tefALREADY);

        // kept sorted, as the other network requires
        auto sorted = std::vector<AccountID>{ours, calcAccountID(other.first)};
        std::sort(sorted.begin(), sorted.end());
        BEAST_EXPECT(signersOf(view, k) == sorted);

        // `window` ledgers on, every node finalizes it
        auto const old = payment(alice.id(), 20);
        auto const createdOld = view.seq() - Export::window;
        auto const kOld = pending(view, alice.id(), old, createdOld, entries);

        auto const finalTx = [&](AccountID const& owner) {
            return STTx(ttEXPORT_FINAL, [&](STObject& o) {
                o[sfAccount] = AccountID();
                o[sfOwner] = owner;
                o[sfLedgerSequence] = createdOld;
                o[sfTransactionHash] = txid(old);
            });
        };
        BEAST_EXPECT(apply(finalTx(ours)) == tefFAILURE);
        BEAST_EXPECT(view.exists(kOld));

        BEAST_EXPECT(Export::accept(env.app(), view, env.journal));
        BEAST_EXPECT(!view.exists(kOld));
        BEAST_EXPECT(view.exists(k));

        // the result is in the DeletedNode, attributed to the exporter
        auto const finalNode = exportNode(view, ttEXPORT_FINAL, sfDeletedNode);
        BEAST_EXPECT(finalNode);
        if (finalNode)
        {
            auto const& ff =
                finalNode->peekAtField(sfFinalFields).downcast<STObject>();
            BEAST_EXPECT(ff.getAccountID(sfOwner) == alice.id());
            BEAST_EXPECT(ff.isFieldPresent(sfExportedTxn));
        }

        // one that names its hook and gathered nothing closes below quorum:
        // deleted all the same, the hook is called back (what == 1), and its
        // ticket goes back to the pool with its shadow ticket gone. Applying
        // it leaves the shadow ticket as ttEXPORT would; a copy pending since
        // createdOld is what closes now.
        setSignerList(view, alice.id(), entries, 1);
        auto const lonely = payment(alice.id(), 30, 9, nid);
        BEAST_EXPECT(
            applyExport(env, view, exportTx(env, alice.id(), lonely)) ==
            tesSUCCESS);
        BEAST_EXPECT(view.exists(keylet::shadowTicket(alice.id(), 0, 9)));
        auto const kLonely =
            pending(view, alice.id(), lonely, createdOld, entries, uint256{3});
        BEAST_EXPECT(Export::accept(env.app(), view, env.journal));
        BEAST_EXPECT(!view.exists(kLonely));
        BEAST_EXPECT(view.exists(k));
        BEAST_EXPECT(!view.exists(keylet::shadowTicket(alice.id(), 0, 9)));
        BEAST_EXPECT(
            ExportTickets::load(*view.read(keylet::exporter(alice.id(), 0)))
                .contains(9));

        // but not when another export has since taken the ticket over: the
        // shadow ticket names that one, so it stays and the pool is unchanged.
        // Ticket 9 is now the pool's only ticket, which is the ledger's for
        // its refill (hookMayUse), so give the pool another: then a hook may
        // name 9 again, as an identical export repeated would.
        {
            auto ex = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            auto tickets = ExportTickets::load(*ex);
            tickets.insert(8);
            tickets.store(*ex);
            view.rawReplace(ex);
        }
        auto const later = payment(alice.id(), 31, 9, nid);
        BEAST_EXPECT(
            applyExport(env, view, exportTx(env, alice.id(), later)) ==
            tesSUCCESS);
        auto const kStale =
            pending(view, alice.id(), lonely, createdOld - 1, entries);
        BEAST_EXPECT(Export::accept(env.app(), view, env.journal));
        BEAST_EXPECT(!view.exists(kStale));
        auto const st = view.read(keylet::shadowTicket(alice.id(), 0, 9));
        BEAST_EXPECT(st && (*st)[sfTransactionHash] == txid(later));
    }

    // a manifest for `master`, delegating to `signing`
    static std::string
    manifest(KeyPair const& master, KeyPair const& signing)
    {
        STObject st(sfGeneric);
        st[sfSequence] = 1;
        st[sfPublicKey] = master.first;
        st[sfSigningPubKey] = signing.first;
        sign(
            st,
            HashPrefix::manifest,
            *publicKeyType(signing.first),
            signing.second);
        sign(
            st,
            HashPrefix::manifest,
            *publicKeyType(master.first),
            master.second,
            sfMasterSignature);
        Serializer s;
        st.add(s);
        return base64_encode(
            std::string(static_cast<char const*>(s.data()), s.size()));
    }

    /** A network Import trusts: a VL whose master key is an [import_vl_keys]
        entry, listing one validator, whose validation closes each XPOP. */
    struct OtherNetwork
    {
        KeyPair vlMaster = randomKeyPair(KeyType::secp256k1);
        KeyPair vlSigning = randomKeyPair(KeyType::secp256k1);
        KeyPair valMaster = randomKeyPair(KeyType::ed25519);
        KeyPair valSigning = randomKeyPair(KeyType::secp256k1);

        std::string
        vlKeyHex() const
        {
            return strHex(vlMaster.first);
        }

        // the XPOP of `tx`, in ledger `seq`, closed at `closeTime`, as the
        // only transaction there (so the proof is one root node), in the
        // list form ExportRelay builds; `result` and `affect` (which may
        // add AffectedNodes) shape its metadata
        Json::Value
        xpop(
            STTx const& tx,
            std::uint32_t seq,
            std::uint32_t closeTime,
            TER result = tesSUCCESS,
            std::function<void(TxMeta&)> const& affect = {},
            std::uint32_t descendants = 0) const
        {
            Serializer txs;
            tx.add(txs);
            TxMeta meta(tx.getTransactionID(), seq);
            meta.setResult(result, 0);
            if (affect)
                affect(meta);
            Serializer ms;
            meta.getAsObject().add(ms);

            // the leaf, hashed as a tnTRANSACTION_MD SHAMap node is
            Serializer leaf;
            leaf.addVL(txs.slice());
            leaf.addVL(ms.slice());
            leaf.addBitString(tx.getTransactionID());
            auto const leafHash = sha512Half(HashPrefix::txNode, leaf.slice());

            // the root: 16 children, the leaf under the key's first nibble
            Json::Value proof{Json::arrayValue};
            sha512_half_hasher h;
            using beast::hash_append;
            hash_append(h, HashPrefix::innerNode);
            int const branch = tx.getTransactionID().data()[0] >> 4;
            for (int b = 0; b < 16; ++b)
            {
                uint256 const c = b == branch ? leafHash : uint256{};
                proof.append(to_string(c));
                hash_append(h, c);
            }
            uint256 const txroot = static_cast<uint256>(h);

            std::uint64_t const coins = 99'999'999'999'999'000ULL;
            uint256 const phash{1}, acroot{2};
            std::uint32_t const pclose = closeTime - 10;
            uint256 const ledgerHash = sha512Half(
                HashPrefix::ledgerMaster,
                seq,
                coins,
                phash,
                txroot,
                acroot,
                pclose,
                closeTime,
                std::uint8_t(10),
                std::uint8_t(0));

            Json::Value x;
            auto& lg = x[jss::ledger];
            lg[jss::index] = seq;
            lg[jss::coins] = std::to_string(coins);
            lg[jss::phash] = to_string(phash);
            lg[jss::txroot] = to_string(txroot);
            lg[jss::acroot] = to_string(acroot);
            lg[jss::pclose] = pclose;
            lg[jss::close] = closeTime;
            lg[jss::cres] = 10;
            lg[jss::flags] = 0;
            auto& xt = x[jss::transaction];
            xt[jss::blob] = strHex(txs.slice());
            xt[jss::meta] = strHex(ms.slice());
            xt[jss::proof] = proof;

            // `descendants` ledgers follow, and only the last is validated
            // (ledger.descendants: each header as it is hashed)
            uint256 validated = ledgerHash;
            for (std::uint32_t i = 1; i <= descendants; ++i)
            {
                Serializer hs;
                hs.add32(seq + i);
                hs.add64(coins);
                hs.addBitString(validated);
                hs.addBitString(uint256{3});
                hs.addBitString(uint256{4});
                hs.add32(closeTime + 10 * (i - 1));
                hs.add32(closeTime + 10 * i);
                hs.add8(10);
                hs.add8(0);
                lg[jss::descendants].append(strHex(hs.slice()));
                validated = sha512Half(HashPrefix::ledgerMaster, hs.slice());
            }

            STValidation const val(
                NetClock::time_point{NetClock::duration{closeTime + 1}},
                valSigning.first,
                valSigning.second,
                calcNodeID(valMaster.first),
                [&](STValidation& v) {
                    v.setFieldH256(sfLedgerHash, validated);
                    v.setFieldU32(sfLedgerSequence, seq + descendants);
                });
            Serializer vs;
            val.add(vs);
            x[jss::validation][jss::data][toBase58(
                TokenType::NodePublic, valSigning.first)] = strHex(vs.slice());

            Json::Value list;
            list[jss::sequence] = 1;
            list[jss::effective] = 0;
            list[jss::expiration] = closeTime + 365 * 24 * 60 * 60;
            auto& entry = list[jss::validators].append(Json::objectValue);
            entry[jss::validation_public_key] = strHex(valMaster.first);
            entry[jss::manifest] = manifest(valMaster, valSigning);
            auto const blob = Json::FastWriter().write(list);
            auto const sig =
                sign(vlSigning.first, vlSigning.second, makeSlice(blob));
            auto& unl = x[jss::validation][jss::unl];
            unl[jss::public_key] = vlKeyHex();
            unl[jss::manifest] = manifest(vlMaster, vlSigning);
            unl[jss::blob] = base64_encode(blob);
            unl[jss::signature] = strHex(sig);
            unl[jss::version] = 1;
            return x;
        }
    };

    void
    testTicketPool()
    {
        testcase("export ticket pool");

        // packing: six ranges per element, sorted, merged, byte counts
        ExportTickets t;
        BEAST_EXPECT(t.empty() && t.count() == 0 && !t.take());
        t.add(100, 50);
        t.add(150, 50);  // adjacent: merged
        t.add(10, 5);
        BEAST_EXPECT(t.count() == 105);
        BEAST_EXPECT(
            (t.ranges() ==
             std::vector<ExportTickets::Range>{{10, 5}, {100, 100}}));
        BEAST_EXPECT(t.contains(199) && !t.contains(200) && !t.contains(15));

        auto const v = t.pack();
        BEAST_EXPECT(v.size() == 1);
        BEAST_EXPECT(ExportTickets(v).ranges() == t.ranges());

        // the lowest of the smallest range first, so fragments go first
        BEAST_EXPECT(t.take() == 10);
        BEAST_EXPECT(t.take() == 11);
        BEAST_EXPECT((t.ranges()[0] == ExportTickets::Range{12, 3}));

        // removing from the middle splits; adding back merges
        BEAST_EXPECT(t.remove(150) && !t.remove(150));
        BEAST_EXPECT(
            (t.ranges() ==
             std::vector<ExportTickets::Range>{{12, 3}, {100, 50}, {151, 49}}));
        t.insert(150);
        BEAST_EXPECT(t.ranges().size() == 2 && t.ranges()[1].count == 100);

        // more than six ranges spill into a second element; a run longer
        // than 255 is abutting ranges
        for (std::uint32_t i = 0; i < 10; ++i)
            t.add(1000 + 10 * i, 1);
        BEAST_EXPECT(t.ranges().size() == 12 && t.pack().size() == 2);
        BEAST_EXPECT(ExportTickets(t.pack()).ranges() == t.ranges());
        ExportTickets u;
        u.add(5000, 250);
        u.add(5250, 250);
        BEAST_EXPECT(u.count() == 500 && u.ranges().size() == 2);
        BEAST_EXPECT(u.ranges()[0].count == 255 && u.ranges()[1].count == 245);
        BEAST_EXPECT(ExportTickets(u.pack()).count() == 500);

        // on an ltEXPORTER: absent when empty
        auto sle = std::make_shared<SLE>(keylet::exporter(AccountID{1}, 0));
        t.store(*sle);
        BEAST_EXPECT(sle->isFieldPresent(sfExportTickets));
        BEAST_EXPECT(ExportTickets::load(*sle).count() == t.count());
        ExportTickets{}.store(*sle);
        BEAST_EXPECT(!sle->isFieldPresent(sfExportTickets));

        // what a hook may spend: never the pool's last ticket, which is the
        // ledger's for its refill; a ticket outside the pool is its own
        ExportTickets one;
        one.insert(40);
        BEAST_EXPECT(!Export::hookMayUse(one, std::nullopt));
        BEAST_EXPECT(!Export::hookMayUse(one, 40));
        BEAST_EXPECT(Export::hookMayUse(one, 41));
        BEAST_EXPECT(!Export::hookMayUse(ExportTickets{}, std::nullopt));
        BEAST_EXPECT(Export::hookMayUse(ExportTickets{}, 7));
        one.insert(41);
        BEAST_EXPECT(Export::hookMayUse(one, std::nullopt));
        BEAST_EXPECT(Export::hookMayUse(one, 40));
    }

    void
    testExporterFlag()
    {
        testcase("exporter flag");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        // only an account whose export signer list is recorded (as the
        // Import of its SignerListSet does) can be an exporter
        env(fset(bob, asfExporter), ter(tecNO_TARGET));

        // nor can one whose list there is its own keys: the ledger can only
        // sign for a list that names an export key of the UNL
        auto const own = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            setSignerList(view, bob.id(), signerEntries({own}), 1);
            return true;
        });
        env(fset(bob, asfExporter), ter(tecNO_TARGET));
        if (auto const ex = exporter(env, bob); BEAST_EXPECT(ex))
            BEAST_EXPECT(!isExporter(*ex));

        // alice's list, as Import would record it: one of ours, naming an
        // export key of a UNLReport validator. The open ledger is what
        // the AccountSets below apply to and what env.le reads, so nothing
        // closes in between (a close rebuilds the ledger from the txns).
        auto const ka = randomKeyPair(KeyType::ed25519).first;
        auto const a = calcAccountID(ka);
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            registerExportKeys(view, {ka});
            setSignerList(view, alice.id(), signerEntries({a}), 1);
            return true;
        });
        env(fset(alice, asfExporter));
        if (auto const ex = exporter(env, alice); BEAST_EXPECT(ex))
        {
            // listed, so Export::accept looks after its tickets and keys
            BEAST_EXPECT(isExporter(*ex));
            BEAST_EXPECT(env.current()->exists(keylet::exporterDir()));
            // the record is the account's, against its reserve
            BEAST_EXPECT((*ex)[sfRemoteNetworkID] == 0);
            BEAST_EXPECT(env.le(alice)->getFieldU32(sfOwnerCount) == 1);
        }

        // and can opt out again
        env(fclear(alice, asfExporter));
        if (auto const ex = exporter(env, alice); BEAST_EXPECT(ex))
            BEAST_EXPECT(!isExporter(*ex));
        BEAST_EXPECT(!env.current()->exists(keylet::exporterDir()));

        // a record on a second network is listed and unlisted along with it
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            setSignerList(view, alice.id(), signerEntries({a}), 1, 2);
            return true;
        });
        env(fset(alice, asfExporter));
        BEAST_EXPECT(
            exporter(env, alice, 2) && isExporter(*exporter(env, alice, 2)));
        BEAST_EXPECT(
            exporter(env, alice, 0) && isExporter(*exporter(env, alice, 0)));
        BEAST_EXPECT(env.le(alice)->getFieldU32(sfOwnerCount) == 2);
        env(fclear(alice, asfExporter));
        BEAST_EXPECT(!isExporter(*exporter(env, alice, 2)));
        BEAST_EXPECT(!env.current()->exists(keylet::exporterDir()));
    }

    void
    testAutomatic()
    {
        testcase("automatic exports");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};

        // An exporter is looked at in ledgers where (seq + slot) is a
        // multiple of autoEvery. Raw state injected into the open ledger is
        // lost by a close, so everything happens in the one open ledger
        // after the funding closes; pick an alice whose slot is that ledger.
        env.close();
        auto const seq = env.current()->seq() + 1;
        auto const slotOf = [](AccountID const& id) {
            return Export::slotOf(keylet::exporter(id, 0).key);
        };
        std::string name = "alice";
        for (int i = 0; (seq + slotOf(Account{name}.id())) % Export::autoEvery;
             ++i)
            name = "alice" + std::to_string(i);
        Account const alice{name};
        env.fund(XRP(10000), alice);
        env.close();
        BEAST_EXPECT(env.current()->seq() == seq);

        // an exporter with three listed signers, quorum two, and a pool of
        // two tickets: low, so the ledger exports a TicketCreate for more
        // (export keys of the UNL, so the list is one of ours and the
        // ledger acts for it; see registerExportKeys)
        std::vector<PublicKey> signerKeys;
        std::vector<AccountID> signers;
        for (int i = 0; i < 3; ++i)
        {
            signerKeys.push_back(randomKeyPair(KeyType::ed25519).first);
            signers.push_back(calcAccountID(signerKeys.back()));
        }
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            registerExportKeys(view, signerKeys);
            setSignerList(view, alice.id(), signerEntries(signers), 2);
            auto sle = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            ExportTickets t;
            t.add(100, 2);
            t.store(*sle);
            view.rawReplace(sle);
            return true;
        });
        env(fset(alice, asfExporter));
        auto const pool = [&](ReadView const& view) {
            auto const sle = view.read(keylet::exporter(alice.id(), 0));
            return sle ? ExportTickets::load(*sle).count() : 0;
        };
        BEAST_EXPECT(pool(*env.current()) == 2);

        // what Export::accept does when TxQ::accept closes the ledger,
        // transactor and invariants included
        auto const before = env.balance(alice).value().xrp();
        bool changed = false;
        env.app().openLedger().modify([&](OpenView& view, beast::Journal j) {
            changed = Export::accept(env.app(), view, j);
            return changed;
        });
        BEAST_EXPECT(changed);

        auto const cur = env.current();
        auto const cost = Export::autoFee(*cur, alice.id(), 0);
        BEAST_EXPECT(cost == cur->fees().base * 5);
        BEAST_EXPECT(env.balance(alice).value().xrp() == before - cost);
        BEAST_EXPECT(pool(*cur) == 1);
        if (auto const sle = exporter(env, alice); BEAST_EXPECT(sle))
            BEAST_EXPECT((*sle)[~sfExportTicketPending] == 100u);

        // the open ledger keeps no metadata, so look at what was left
        bool found = false;
        for (auto const& [tx, meta] : cur->txs)
            if (tx->getTxnType() == ttEXPORT_AUTO)
            {
                found = true;
                BEAST_EXPECT(tx->getAccountID(sfOwner) == alice.id());
            }
        BEAST_EXPECT(found);
        auto const key = cur->succ(
            keylet::exportedTxn(0, beast::zero).key,
            keylet::exportedTxn(seq + 1, beast::zero).key);
        auto const exported =
            key ? cur->read(Keylet{ltEXPORTED_TXN, *key}) : nullptr;
        if (BEAST_EXPECT(exported))
        {
            BEAST_EXPECT((*exported)[sfOwner] == alice.id());
            BEAST_EXPECT((*exported)[sfRemoteNetworkID] == 0);
            BEAST_EXPECT((*exported)[sfLedgerSequence] == seq);
            auto const& inner =
                exported->peekAtField(sfExportedTxn).downcast<STObject>();
            BEAST_EXPECT(
                inner.getFieldU16(sfTransactionType) == ttTICKET_CREATE);
            BEAST_EXPECT(
                inner.getFieldU32(sfTicketCount) == Export::ticketBatch);
            BEAST_EXPECT(inner.getFieldU32(sfTicketSequence) == 100);
            BEAST_EXPECT(
                inner.getFieldAmount(sfFee).xrp() == Export::xrplBaseFee * 4);
        }

        // nobody here holds an export key, so nothing is signed and the
        // export closes below quorum once the window has passed, returning
        // its ticket. Later ledgers are layered on this one since a close
        // would drop the raw state.
        std::deque<OpenView> later;
        ReadView const* base = &*cur;
        for (std::uint32_t i = 0; i < Export::window; ++i)
        {
            auto& v = later.emplace_back(open_ledger, base, cur->rules());
            BEAST_EXPECT(
                Export::accept(env.app(), v, env.journal) ==
                (i + 1 == Export::window));
            base = &v;
        }
        BEAST_EXPECT(pool(*base) == 2);
        if (auto const sle = base->read(keylet::exporter(alice.id(), 0));
            BEAST_EXPECT(sle))
            BEAST_EXPECT(!sle->isFieldPresent(sfExportTicketPending));
    }

    void
    testBackstop()
    {
        testcase("sequenced backstop");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        env.close();
        auto const seq = env.current()->seq() + 1;
        auto const slotOf = [](AccountID const& id) {
            return Export::slotOf(keylet::exporter(id, 0).key);
        };
        std::string name = "alice";
        for (int i = 0; (seq + slotOf(Account{name}.id())) % Export::autoEvery;
             ++i)
            name = "alice" + std::to_string(i);
        Account const alice{name};
        env.fund(XRP(10000), alice);
        env.close();
        BEAST_EXPECT(env.current()->seq() == seq);

        auto const nid = env.app().config().NETWORK_ID;
        // (export keys of the UNL, so the list is one of ours and the
        // ledger acts for it; see registerExportKeys)
        std::vector<PublicKey> signerKeys;
        std::vector<AccountID> signers;
        for (int i = 0; i < 3; ++i)
        {
            signerKeys.push_back(randomKeyPair(KeyType::ed25519).first);
            signers.push_back(calcAccountID(signerKeys.back()));
        }
        bool registered = false;
        auto const setup = [&](std::optional<std::uint32_t> sequence) {
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                if (!std::exchange(registered, true))
                    registerExportKeys(view, signerKeys);
                setSignerList(view, alice.id(), signerEntries(signers), 2);
                auto sle = std::make_shared<SLE>(
                    *view.read(keylet::exporter(alice.id(), 0)));
                (*sle)[~sfExportSequence] = sequence;
                view.rawReplace(sle);
                return true;
            });
        };
        auto const accept = [&]() {
            bool changed = false;
            env.app().openLedger().modify(
                [&](OpenView& view, beast::Journal j) {
                    changed = Export::accept(env.app(), view, j);
                    return changed;
                });
            return changed;
        };
        auto const pending = [&](ReadView const& view) {
            std::optional<std::uint32_t> p;
            if (auto const sle = view.read(keylet::exporter(alice.id(), 0)))
                p = (*sle)[~sfExportTicketPending];
            return p;
        };

        // an exporter with an empty pool, and nothing known of its
        // Sequence there: nothing can be done for it
        setup(std::nullopt);
        env(fset(alice, asfExporter));
        BEAST_EXPECT(!accept());

        // with its Sequence there known, the ledger exports a TicketCreate
        // sequenced with it: no ticket drawn, no shadow ticket, paid as any
        // automatic export, and remembered as out by that Sequence
        setup(1000);
        auto const before = env.balance(alice).value().xrp();
        auto const owners = (*env.le(alice))[sfOwnerCount];
        BEAST_EXPECT(accept());
        auto const cur = env.current();
        BEAST_EXPECT(
            env.balance(alice).value().xrp() ==
            before - Export::autoFee(*cur, alice.id(), 0));
        BEAST_EXPECT((*env.le(alice))[sfOwnerCount] == owners);
        BEAST_EXPECT(pending(*cur) == 1000u);
        BEAST_EXPECT(!exporter(env, alice)->isFieldPresent(sfExportTickets));
        auto const key = cur->succ(
            keylet::exportedTxn(0, beast::zero).key,
            keylet::exportedTxn(seq + 1, beast::zero).key);
        auto const exported =
            key ? cur->read(Keylet{ltEXPORTED_TXN, *key}) : nullptr;
        if (BEAST_EXPECT(exported))
        {
            auto const& inner =
                exported->peekAtField(sfExportedTxn).downcast<STObject>();
            BEAST_EXPECT(
                inner.getFieldU16(sfTransactionType) == ttTICKET_CREATE);
            BEAST_EXPECT(inner.getFieldU32(sfSequence) == 1000);
            BEAST_EXPECT(!inner.isFieldPresent(sfTicketSequence));
            BEAST_EXPECT(
                inner.getFieldU32(sfTicketCount) == Export::ticketBatch);
        }

        // what preclaim admits as a backstop: only the Sequence the ledger
        // knows, only once while that one is out, and only for an empty pool
        auto const backstop = [&](std::uint32_t sequence) {
            return STTx(ttEXPORT_AUTO, [&](STObject& o) {
                o[sfAccount] = AccountID();
                o[sfOwner] = alice.id();
                o[sfLedgerSequence] = seq;
                auto& in = o.peekFieldObject(sfExportedTxn);
                in[sfTransactionType] =
                    static_cast<std::uint16_t>(ttTICKET_CREATE);
                in[sfAccount] = alice.id();
                in[sfSequence] = sequence;
                in[sfTicketCount] = Export::ticketBatch;
                in[sfOperationLimit] = nid;
                in.setFieldAmount(sfFee, XRPAmount{0});
                in[sfSigningPubKey] = Slice{};
            });
        };
        auto const tryApply = [&](STTx const& tx) {
            TER ter = tesSUCCESS;
            env.app().openLedger().modify(
                [&](OpenView& view, beast::Journal j) {
                    ter = ripple::apply(env.app(), view, tx, tapNONE, j).ter;
                    return false;
                });
            return ter;
        };
        BEAST_EXPECT(tryApply(backstop(1000)) == tefFAILURE);
        BEAST_EXPECT(tryApply(backstop(999)) == tefPAST_SEQ);
        BEAST_EXPECT(tryApply(backstop(1001)) == tefPAST_SEQ);
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            auto sle = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            sle->makeFieldAbsent(sfExportTicketPending);
            ExportTickets t;
            t.insert(5);
            t.store(*sle);
            view.rawReplace(sle);
            return true;
        });
        BEAST_EXPECT(tryApply(backstop(1000)) == tefFAILURE);
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            auto sle = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            sle->setFieldU32(sfExportTicketPending, 1000);
            ExportTickets{}.store(*sle);
            view.rawReplace(sle);
            return true;
        });

        // nobody signs, so it closes below quorum at the window: nothing to
        // return to the pool, but the ledger may try again, which it does
        // at the exporter's next slot, with the same Sequence
        std::deque<OpenView> later;
        auto const now = env.current();
        ReadView const* base = &*now;
        for (std::uint32_t i = 1; i <= Export::autoEvery; ++i)
        {
            auto& v = later.emplace_back(open_ledger, base, base->rules());
            bool const changed = Export::accept(env.app(), v, env.journal);
            BEAST_EXPECT(
                changed == (i == Export::window || i == Export::autoEvery));
            if (i == Export::window)
                BEAST_EXPECT(!pending(v));
            if (i == Export::autoEvery)
                BEAST_EXPECT(pending(v) == 1000u);
            base = &v;
        }
    }

    void
    testExporterUpdateImport()
    {
        testcase("exporter update import");
        using namespace jtx;

        OtherNetwork other;
        Env env{
            *this,
            network::makeNetworkVLConfig(21337, {other.vlKeyHex()}),
            supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        auto const nid = env.app().config().NETWORK_ID;
        auto const ka = randomKeyPair(KeyType::ed25519).first;
        auto const a = calcAccountID(ka);

        // alice exported three ticketed transactions bound back here, so
        // holds three shadow tickets, each naming the hook to call back.
        // This is injected into the open ledger and the whole test stays
        // there: close() rebuilds the ledger from the tx set alone, which
        // drops raw state and rejects the re-applied emitted ttEXPORTs
        // (telNON_LOCAL_EMITTED_TXN / tefNONDIR_EMIT). env() applies into
        // this same open ledger and env.le() reads it.
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            setSignerList(view, alice.id(), signerEntries({a}));
            for (std::uint32_t t : {7u, 8u, 9u})
                applyExport(
                    env,
                    view,
                    exportTx(env, alice.id(), payment(alice.id(), t, t, nid)));
            return true;
        });
        for (auto t : {7u, 8u, 9u})
            BEAST_EXPECT(env.le(keylet::shadowTicket(alice.id(), 0, t)));

        auto const sle = [&]() { return env.le(keylet::account(alice.id())); };
        auto const ex = [&]() { return exporter(env, alice); };
        auto const seqBefore = (*sle())[sfSequence];
        auto const ownersBefore = (*sle())[sfOwnerCount];
        auto const balanceBefore = env.balance(alice);

        // what landed there, signed by whoever holds alice's keys there:
        // for an export the UNL, which Import never checks, so any key does
        auto const signer = randomKeyPair(KeyType::secp256k1);
        auto const landed = [&](TxType type,
                                std::optional<std::uint32_t> ticket,
                                KeyPair const& by,
                                auto&& fill) {
            STTx tx(type, [&](STObject& o) {
                o[sfAccount] = alice.id();
                o.setFieldAmount(sfFee, XRPAmount{1000});
                o[sfSequence] = ticket ? 0u : 5u;
                if (ticket)
                    o[sfTicketSequence] = *ticket;
                o[sfOperationLimit] = nid;
                o[sfSigningPubKey] = by.first.slice();
                fill(o);
            });
            tx.sign(by.first, by.second);
            return tx;
        };
        auto const pay = [&](STObject& o) {
            o[sfDestination] = noAccount();
            o.setFieldAmount(sfAmount, XRPAmount{1});
        };
        auto const closeTime = static_cast<std::uint32_t>(
            env.closed()->info().closeTime.time_since_epoch().count());
        auto const import = [&](STTx const& tx, std::uint32_t seq) {
            return import::import(alice, other.xpop(tx, seq, closeTime));
        };
        auto const update = txflags(tfExporterUpdate);

        // a ticketed XPOP must be an exporter update (tfExporterUpdate),
        // which has Sequence 0 and Fee 0
        auto const paid = landed(ttPAYMENT, 7, signer, pay);
        env(import(paid, 100), ter(temMALFORMED));
        env(import(paid, 100), seq(0u), fee(drops(0)), ter(temMALFORMED));
        env(import(paid, 100), update, seq(0u), ter(temMALFORMED));
        env(import(paid, 100), update, fee(drops(0)), ter(temMALFORMED));
        // no ticket of its own, and no Issuer, whose hooks would run free
        env(import(paid, 100),
            update,
            ticket::use(1),
            fee(drops(0)),
            ter(temMALFORMED));
        env(import(paid, 100),
            update,
            import::issuer(env.master),
            seq(0u),
            fee(drops(0)),
            ter(temMALFORMED));
        // with featureExport, any other flag is refused
        env(import(paid, 100),
            txflags(tfExporterUpdate | 0x00000002),
            seq(0u),
            fee(drops(0)),
            ter(temINVALID_FLAG));

        // and then it needs a shadow ticket
        env(import(landed(ttPAYMENT, 11, signer, pay), 100),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefNO_TICKET));

        // whereas a plain XPOP, which alice signed there herself, cannot
        // ride on the exporter update's free pass; and without the flag
        // Sequence 0 is only alice's Sequence long past
        auto const plain = landed(
            ttPAYMENT, std::nullopt, KeyPair{alice.pk(), alice.sk()}, pay);
        env(import(plain, 100),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefPAST_SEQ));
        env(import(plain, 100), seq(0u), fee(drops(0)), ter(tefPAST_SEQ));

        // nor is it one of an account that does not exist: refused, where
        // without the flag the same Import would be a first Import
        {
            Account const erin{"erin"};
            env.memoize(erin);
            auto const first = [&](std::optional<std::uint32_t> ticket) {
                STTx there(ttPAYMENT, [&](STObject& o) {
                    o[sfAccount] = erin.id();
                    o.setFieldAmount(sfFee, XRPAmount{1000});
                    o[sfSequence] = ticket ? 0u : 5u;
                    if (ticket)
                        o[sfTicketSequence] = *ticket;
                    o[sfOperationLimit] = nid;
                    o[sfSigningPubKey] = erin.pk().slice();
                    pay(o);
                });
                there.sign(erin.pk(), erin.sk());
                return import::import(erin, other.xpop(there, 100, closeTime));
            };
            env(first(std::nullopt),
                update,
                seq(0u),
                fee(drops(0)),
                ter(tefPAST_SEQ));
            env(first(7), update, seq(0u), fee(drops(0)), ter(tefNO_TICKET));
            BEAST_EXPECT(!env.le(erin));
        }

        // the export comes back: free, no sequence used, ticket consumed
        env(import(paid, 100), update, seq(0u), fee(drops(0)), ter(tesSUCCESS));
        BEAST_EXPECT(!env.le(keylet::shadowTicket(alice.id(), 0, 7)));
        BEAST_EXPECT((*sle())[sfSequence] == seqBefore);
        BEAST_EXPECT((*sle())[sfOwnerCount] == ownersBefore - 1);
        BEAST_EXPECT(env.balance(alice) == balanceBefore);
        BEAST_EXPECT(!sle()->isFieldPresent(sfImportSequence));

        // and only once: the ticket is gone, so nothing else that used it
        // there can come back either (the same outer txn again would be
        // tefALREADY in this open ledger, before Import::preclaim runs)
        auto const pay2 = [&](STObject& o) {
            o[sfDestination] = noAccount();
            o.setFieldAmount(sfAmount, XRPAmount{2});
        };
        env(import(landed(ttPAYMENT, 7, signer, pay2), 100),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefNO_TICKET));

        // a SignerListSet coming back is recorded as alice's list there,
        // never installed here
        auto const b = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        auto const sls = [&](std::uint32_t ticket, AccountID const& who) {
            return landed(ttSIGNER_LIST_SET, ticket, signer, [&](STObject& o) {
                o[sfSignerQuorum] = 1;
                o.setFieldArray(sfSignerEntries, signerEntries({who}));
            });
        };
        env(import(sls(8, b), 100),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tesSUCCESS));
        BEAST_EXPECT(!env.le(keylet::signers(alice.id())));
        if (auto const l = ex()->isFieldPresent(sfExportSignerList)
                ? &ex()->peekAtField(sfExportSignerList).downcast<STObject>()
                : nullptr;
            BEAST_EXPECT(l))
        {
            BEAST_EXPECT((*l)[sfSignerQuorum] == 1);
            BEAST_EXPECT((*l)[sfLedgerSequence] == 100);
            BEAST_EXPECT((*l)[sfTransactionIndex] == 0);
            BEAST_EXPECT(
                l->getFieldArray(sfSignerEntries).size() == 1 &&
                l->getFieldArray(sfSignerEntries)[0][sfAccount] == b);
        }

        // one from an earlier ledger there arriving later does not win
        env(import(sls(9, a), 99),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tesSUCCESS));
        BEAST_EXPECT(!env.le(keylet::shadowTicket(alice.id(), 0, 9)));
        if (auto const l = ex()->isFieldPresent(sfExportSignerList)
                ? &ex()->peekAtField(sfExportSignerList).downcast<STObject>()
                : nullptr;
            BEAST_EXPECT(l))
        {
            BEAST_EXPECT((*l)[sfLedgerSequence] == 100);
            BEAST_EXPECT(
                l->getFieldArray(sfSignerEntries).size() == 1 &&
                l->getFieldArray(sfSignerEntries)[0][sfAccount] == b);
        }
        BEAST_EXPECT((*sle())[sfOwnerCount] == ownersBefore - 3);

        // Sync imports: an exporter's own TicketCreates there, sequenced,
        // the way the backstop of an empty pool makes them (see Export.h).
        // Their metadata carries the account root, as every transaction's
        // does there, and the tickets they made.
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            registerExportKeys(view, {ka});
            setSignerList(view, alice.id(), signerEntries({a}));
            return true;
        });
        env(fset(alice, asfExporter));
        auto const seqNow = (*sle())[sfSequence];
        auto const ticketCreate = [&](std::uint32_t sequence,
                                      std::uint32_t count) {
            STTx tx(ttTICKET_CREATE, [&](STObject& o) {
                o[sfAccount] = alice.id();
                o.setFieldAmount(sfFee, XRPAmount{1000});
                o[sfSequence] = sequence;
                o[sfTicketCount] = count;
                o[sfOperationLimit] = nid;
                o[sfSigningPubKey] = signer.first.slice();
            });
            tx.sign(signer.first, signer.second);
            return tx;
        };
        // the account root after it, and the tickets it made
        auto const made = [&](std::uint32_t sequenceAfter,
                              std::vector<std::uint32_t> tickets) {
            return [=, &alice](TxMeta& meta) {
                meta.setAffectedNode(
                    keylet::account(alice).key, sfModifiedNode, ltACCOUNT_ROOT);
                STObject finals(sfFinalFields);
                finals[sfAccount] = alice.id();
                finals[sfSequence] = sequenceAfter;
                finals.setFieldAmount(sfBalance, XRPAmount{1'000'000});
                meta.getAffectedNode(keylet::account(alice).key)
                    .emplace_back(std::move(finals));
                for (auto const t : tickets)
                {
                    auto const k = keylet::ticket(alice, t);
                    meta.setAffectedNode(k.key, sfCreatedNode, ltTICKET);
                    STObject news(sfNewFields);
                    news[sfAccount] = alice.id();
                    news[sfTicketSequence] = t;
                    meta.getAffectedNode(k.key).emplace_back(std::move(news));
                }
            };
        };
        auto const sync =
            [&](STTx const& tx, std::uint32_t seq, TER result, auto&& affect) {
                return import::import(
                    alice, other.xpop(tx, seq, closeTime, result, affect));
            };
        auto const pool = [&]() { return ExportTickets::load(*ex()); };

        // one that made tickets: pooled, watermarks and Sequence recorded
        auto const tc = ticketCreate(5, 3);
        env(sync(tc, 100, tesSUCCESS, made(9, {6, 7, 8})),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tesSUCCESS));
        BEAST_EXPECT(
            (pool().ranges() == std::vector<ExportTickets::Range>{{6, 3}}));
        BEAST_EXPECT((*ex())[~sfExportTicketNext] == 9u);
        BEAST_EXPECT((*ex())[~sfExportSequence] == 9u);
        BEAST_EXPECT(!sle()->isFieldPresent(sfImportSequence));
        BEAST_EXPECT((*sle())[sfSequence] == seqNow);

        // without the flag it is no exporter update, however new what it
        // would record, but an Import of alice's own: and she did not sign
        // this TicketCreate with the key that signs the Import
        env(sync(ticketCreate(9, 1), 101, tesSUCCESS, made(11, {10})),
            seq(0u),
            fee(drops(0)),
            ter(temMALFORMED));

        // again, from another ledger's proof: it records nothing new
        env(sync(tc, 101, tesSUCCESS, made(9, {6, 7, 8})),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefALREADY));

        // one that failed there still consumed its Sequence, which the
        // backstop needs to know: recorded, and the backstop it was (by
        // that Sequence) is no longer out; nothing else changes
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            auto s = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            s->setFieldU32(sfExportTicketPending, 9);
            view.rawReplace(s);
            return true;
        });
        auto const failed = ticketCreate(9, 50);
        env(sync(failed, 102, tecINSUFFICIENT_RESERVE, made(10, {})),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tesSUCCESS));
        BEAST_EXPECT(pool().count() == 3);
        BEAST_EXPECT((*ex())[~sfExportTicketNext] == 9u);
        BEAST_EXPECT((*ex())[~sfExportSequence] == 10u);
        BEAST_EXPECT(!ex()->isFieldPresent(sfExportTicketPending));
        env(sync(failed, 103, tecINSUFFICIENT_RESERVE, made(10, {})),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefALREADY));

        // and a failed one whose metadata shows no Sequence moving (none
        // of the account root at all) records nothing, so is refused
        env(sync(
                ticketCreate(10, 1),
                104,
                tecINSUFFICIENT_RESERVE,
                std::function<void(TxMeta&)>{}),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefALREADY));

        // Whoever holds alice's keys there spent a pooled ticket on
        // something that burned nothing (a key reset is free on the XRPL).
        // The Import of it is taken all the same and takes the ticket out
        // of the pool: ending in a tec it would claim no fee, use no
        // sequence and record nothing, and could be imported without end.
        auto const unpaid = [&](STObject& o) {
            o.setFieldAmount(sfFee, XRPAmount{0});
        };
        BEAST_EXPECT(pool().contains(6));
        env(import(landed(ttREGULAR_KEY_SET, 6, signer, unpaid), 105),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tesSUCCESS));
        BEAST_EXPECT(!pool().contains(6));
        BEAST_EXPECT(pool().count() == 2);
        BEAST_EXPECT(!sle()->isFieldPresent(sfRegularKey));
        BEAST_EXPECT((*sle())[sfSequence] == seqNow);
        // and only once, whichever ledger's proof brings it
        env(import(landed(ttREGULAR_KEY_SET, 6, signer, unpaid), 106),
            update,
            seq(0u),
            fee(drops(0)),
            ter(tefNO_TICKET));

        // A backstop out with a Sequence the account has since moved past
        // there can never apply, so nothing brings it back: whatever shows
        // the Sequence moving on ends it. (Left standing, it would hold
        // back every ticketed refill until the pool had run dry again.) A
        // ticketed refill that is out is another matter: only its own
        // ticket ends that.
        for (std::uint32_t const out : {10u, 7u})
        {
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                auto s = std::make_shared<SLE>(
                    *view.read(keylet::exporter(alice.id(), 0)));
                s->setFieldU32(sfExportTicketPending, out);
                view.rawReplace(s);
                return true;
            });
            auto const seqThere = (*ex())[sfExportSequence];
            BEAST_EXPECT(seqThere == (out == 10u ? 10u : 13u));
            // whoever holds the keys there made tickets of their own, with
            // a later Sequence than the one the backstop is out with
            env(sync(
                    ticketCreate(seqThere + 1, 1),
                    out == 10u ? 110 : 111,
                    tesSUCCESS,
                    made(seqThere + 3, {seqThere + 2})),
                update,
                seq(0u),
                fee(drops(0)),
                ter(tesSUCCESS));
            BEAST_EXPECT((*ex())[~sfExportSequence] == seqThere + 3);
            BEAST_EXPECT(
                ex()->isFieldPresent(sfExportTicketPending) == (out == 7u));
        }
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            auto s = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            s->makeFieldAbsent(sfExportTicketPending);
            view.rawReplace(s);
            return true;
        });

        // Anything else of hers there that used her Sequence is taken too,
        // for the Sequence alone: the backstop is sent with it, and were
        // it left behind (the key holder disabling the master key right
        // after setting the list, say) nothing could sign for the account
        // again. Failed or not, once, and only while it moves the record.
        {
            auto const there = (*ex())[sfExportSequence];
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                auto s = std::make_shared<SLE>(
                    *view.read(keylet::exporter(alice.id(), 0)));
                s->setFieldU32(sfExportTicketPending, there);
                view.rawReplace(s);
                return true;
            });
            auto const count = pool().count();
            auto const set =
                landed(ttACCOUNT_SET, std::nullopt, signer, [&](STObject& o) {
                    o[sfSequence] = there;
                });
            // (its metadata must show the Sequence it left)
            env(sync(set, 120, tesSUCCESS, std::function<void(TxMeta&)>{}),
                update,
                seq(0u),
                fee(drops(0)),
                ter(tefPAST_SEQ));
            env(sync(set, 120, tesSUCCESS, made(there + 1, {})),
                update,
                seq(0u),
                fee(drops(0)),
                ter(tesSUCCESS));
            BEAST_EXPECT((*ex())[~sfExportSequence] == there + 1);
            // the backstop that was out with that Sequence is dead
            BEAST_EXPECT(!ex()->isFieldPresent(sfExportTicketPending));
            BEAST_EXPECT(pool().count() == count);
            BEAST_EXPECT(!sle()->isFieldPresent(sfImportSequence));
            BEAST_EXPECT((*sle())[sfSequence] == seqNow);
            env(sync(set, 121, tesSUCCESS, made(there + 1, {})),
                update,
                seq(0u),
                fee(drops(0)),
                ter(tefPAST_SEQ));
            auto const failed =
                landed(ttPAYMENT, std::nullopt, signer, [&](STObject& o) {
                    pay(o);
                    o[sfSequence] = there + 1;
                });
            env(sync(failed, 122, tecUNFUNDED_PAYMENT, made(there + 2, {})),
                update,
                seq(0u),
                fee(drops(0)),
                ter(tesSUCCESS));
            BEAST_EXPECT((*ex())[~sfExportSequence] == there + 2);
            // and it pays nothing here, like any exporter update
            env(sync(failed, 123, tecUNFUNDED_PAYMENT, made(there + 3, {})),
                update,
                seq(0u),
                ter(temBAD_FEE));
        }

        // A SignerListSet an account signs and imports itself makes it an
        // exporter only if the list names the UNL's export keys: bob's own
        // keys are installed here, as Import always did, and nothing more
        Account const bob{"bob"};
        env.fund(XRP(10000), bob);
        env.close();
        auto const bobSeq = env.seq(bob);
        STTx bobList(ttSIGNER_LIST_SET, [&](STObject& o) {
            o[sfAccount] = bob.id();
            o.setFieldAmount(sfFee, XRPAmount{1000});
            o[sfSequence] = 2;
            o[sfOperationLimit] = nid;
            o[sfSigningPubKey] = bob.pk().slice();
            o[sfSignerQuorum] = 1;
            o.setFieldArray(sfSignerEntries, signerEntries({b}));
        });
        bobList.sign(bob.pk(), bob.sk());
        // not an exporter update, so it pays Import's base fee (ten times the
        // reference fee for an existing account), which autofill does not
        env(import::import(bob, other.xpop(bobList, 105, closeTime)),
            fee(env.current()->fees().base * 10),
            ter(tesSUCCESS));
        env.close();
        if (auto const sb = env.le(bob); BEAST_EXPECT(sb))
            BEAST_EXPECT((*sb)[~sfImportSequence] == 2u);
        if (auto const eb = exporter(env, bob); BEAST_EXPECT(eb))
        {
            BEAST_EXPECT(!isExporter(*eb));
            BEAST_EXPECT(eb->isFieldPresent(sfExportSignerList));
            BEAST_EXPECT((*eb)[sfRemoteNetworkID] == 0);
        }
        BEAST_EXPECT(env.le(keylet::signers(bob.id())));
        BEAST_EXPECT(env.seq(bob) == bobSeq + 1);
    }

    void
    testChainedProof()
    {
        testcase("proof through later ledgers");
        using namespace jtx;

        // An export landed in a ledger of the other network that no quorum
        // validated directly (the network was short of one as it closed),
        // or that nobody kept the validations of. Its proof runs through
        // the ledgers that followed, to one that a quorum did validate.
        OtherNetwork other;
        auto const run = [&](FeatureBitset features) {
            Env env{
                *this,
                network::makeNetworkVLConfig(21337, {other.vlKeyHex()}),
                features};
            Account const alice{"alice"};
            env.fund(XRP(10000), alice);
            env.close();
            bool const enabled = features[featureExport];
            auto const nid = env.app().config().NETWORK_ID;
            auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
            if (enabled)
                env.app().openLedger().modify(
                    [&](OpenView& view, beast::Journal) {
                        setSignerList(view, alice.id(), signerEntries({a}));
                        for (std::uint32_t t : {7u, 8u})
                            applyExport(
                                env,
                                view,
                                exportTx(
                                    env,
                                    alice.id(),
                                    payment(alice.id(), t, t, nid)));
                        return true;
                    });
            auto const signer = randomKeyPair(KeyType::secp256k1);
            auto const landed = [&](std::uint32_t ticket) {
                STTx tx(ttPAYMENT, [&](STObject& o) {
                    o[sfAccount] = alice.id();
                    o.setFieldAmount(sfFee, XRPAmount{1000});
                    o[sfSequence] = 0u;
                    o[sfTicketSequence] = ticket;
                    o[sfOperationLimit] = nid;
                    o[sfSigningPubKey] = signer.first.slice();
                    o[sfDestination] = noAccount();
                    o.setFieldAmount(sfAmount, XRPAmount{1});
                });
                tx.sign(signer.first, signer.second);
                return tx;
            };
            auto const closeTime = static_cast<std::uint32_t>(
                env.closed()->info().closeTime.time_since_epoch().count());
            auto const proof = [&](std::uint32_t ticket, std::uint32_t n) {
                return other.xpop(
                    landed(ticket), 100, closeTime, tesSUCCESS, {}, n);
            };
            auto const import = [&](Json::Value const& xpop, TER expect) {
                env(import::import(alice, xpop),
                    txflags(tfExporterUpdate),
                    seq(0u),
                    fee(drops(0)),
                    ter(expect));
            };
            auto const header = [](Json::Value& x, unsigned i) -> Json::Value& {
                return x[jss::ledger][jss::descendants][i];
            };

            if (!enabled)
            {
                // without the amendment the headers mean nothing: the
                // validations are not of the transaction's ledger
                env(import::import(alice, proof(7, 3)), ter(temMALFORMED));
                return;
            }

            // the validations are of the last header, and of none before
            {
                auto x = proof(7, 3);
                Json::Value two{Json::arrayValue};
                two.append(header(x, 0u));
                two.append(header(x, 1u));
                x[jss::ledger][jss::descendants] = two;
                import(x, temMALFORMED);
                x = proof(7, 3);
                x[jss::ledger].removeMember(jss::descendants);
                import(x, temMALFORMED);
            }
            // each header is the next ledger, and names the one before
            {
                auto x = proof(7, 3);
                auto const first = header(x, 0u).asString();
                auto const second = header(x, 1u).asString();
                // not the next ledger (its seq is 102, after 100)
                header(x, 0u) = second;
                import(x, temMALFORMED);
                // the right seq, the wrong parent
                header(x, 0u) = first.substr(0, 24) + std::string(64, '0') +
                    first.substr(88);
                import(x, temMALFORMED);
                // anything else of it altered: the next does not follow
                header(x, 0u) = first.substr(0, 234) + "01";
                import(x, temMALFORMED);
                // not a header
                header(x, 0u) = first.substr(0, 234);
                import(x, temMALFORMED);
                header(x, 0u) = 5;
                import(x, temMALFORMED);
                x[jss::ledger][jss::descendants] = Json::arrayValue;
                import(x, temMALFORMED);
                x[jss::ledger][jss::descendants] = first;
                import(x, temMALFORMED);
            }
            // no more of them than maxDescendants
            import(proof(7, Import::maxDescendants + 1), temMALFORMED);

            // the export came back, proven through three later ledgers, and
            // through as many as may be
            BEAST_EXPECT(env.le(keylet::shadowTicket(alice.id(), 0, 7)));
            import(proof(7, 3), tesSUCCESS);
            BEAST_EXPECT(!env.le(keylet::shadowTicket(alice.id(), 0, 7)));
            import(proof(8, Import::maxDescendants), tesSUCCESS);
            BEAST_EXPECT(!env.le(keylet::shadowTicket(alice.id(), 0, 8)));
            // and only once, however it is proven
            import(proof(7, 0), tefNO_TICKET);
            import(proof(7, 5), tefNO_TICKET);
        };
        run(supported_amendments() | featureExport);
        run(supported_amendments() - featureExport);
    }

    void
    testNetworks()
    {
        testcase("other networks");
        using namespace jtx;

        // alice holds lists on the XRPL and on testnet; an export names its
        // network by the inner's NetworkID, and draws on that network's
        // pool, shadow tickets and fee record alone
        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        auto const nid = env.app().config().NETWORK_ID;
        OpenView view(open_ledger, env.closed()->rules(), env.closed());
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        setSignerList(view, alice.id(), signerEntries({a}), 1, 0);
        setSignerList(view, alice.id(), signerEntries({a, a}), 1, 1);
        for (std::uint32_t net : {0u, 1u})
        {
            auto ex = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), net)));
            ExportTickets t;
            t.add(10 * (net + 1), 2);
            t.store(*ex);
            view.rawReplace(ex);
        }
        auto const apply = [&](STObject inner) {
            return applyExport(env, view, exportTx(env, alice.id(), inner));
        };
        auto const pool = [&](std::uint32_t net) {
            return ExportTickets::load(
                       *view.read(keylet::exporter(alice.id(), net)))
                .count();
        };

        // to testnet: its ticket, its shadow ticket, no NetworkID sent
        // (testnet refuses the field) and, priced as xport_prepare() prices
        // it, its two signers paid for. Nothing is repriced as it applies.
        auto tn = payment(alice.id(), 1, {}, nid);
        tn[sfNetworkID] = 1;
        tn.makeFieldAbsent(sfFee);
        BEAST_EXPECT(Export::prepare(view, env.app().config(), alice.id(), tn));
        BEAST_EXPECT(tn.getFieldAmount(sfFee).xrp() == Export::xrplBaseFee * 3);
        BEAST_EXPECT(apply(tn) == tesSUCCESS);
        BEAST_EXPECT(pool(1) == 1 && pool(0) == 2);
        BEAST_EXPECT(view.exists(keylet::shadowTicket(alice.id(), 1, 20)));
        BEAST_EXPECT(!view.exists(keylet::shadowTicket(alice.id(), 0, 20)));
        auto const key = view.succ(
            keylet::exportedTxn(0, beast::zero).key,
            keylet::exportedTxn(view.seq() + 1, beast::zero).key);
        if (auto const sle =
                key ? view.read(Keylet{ltEXPORTED_TXN, *key}) : nullptr;
            BEAST_EXPECT(sle))
        {
            BEAST_EXPECT((*sle)[sfRemoteNetworkID] == 1);
            auto const& inner =
                sle->peekAtField(sfExportedTxn).downcast<STObject>();
            BEAST_EXPECT(!inner.isFieldPresent(sfNetworkID));
            BEAST_EXPECT(inner[sfTicketSequence] == 20);
            BEAST_EXPECT(
                inner.getFieldAmount(sfFee).xrp() == Export::xrplBaseFee * 3);
        }

        // to the XRPL by default, and a network with no list is refused
        BEAST_EXPECT(apply(payment(alice.id(), 2, {}, nid)) == tesSUCCESS);
        BEAST_EXPECT(pool(0) == 1);
        auto dn = payment(alice.id(), 3, {}, nid);
        dn[sfNetworkID] = 2;
        BEAST_EXPECT(apply(dn) == tefINTERNAL);
    }

    void
    testSetupOtherNetwork()
    {
        testcase("setup on another network");
        using namespace jtx;

        // the one VL key trusted here is trusted for network 1 (a testnet):
        // the config votes for it, the ledger records it
        OtherNetwork other;
        auto cfg = network::makeNetworkVLConfig(21337, {other.vlKeyHex()});
        cfg->IMPORT_VL_NETWORKS[other.vlKeyHex()] = 1;
        Env env{*this, std::move(cfg), supported_amendments() | featureExport};
        Account const bob{"bob"};
        env.fund(XRP(10000), bob);
        env.close();
        unl::seedImportVLKeys(env, {{other.vlMaster.first, 1}});

        auto const nid = env.app().config().NETWORK_ID;
        // so that is where an export naming no network goes
        BEAST_EXPECT(Import::soleNetwork(*env.current()) == 1);

        // bob's SignerListSet there, naming an export key of the UNL, signed
        // by bob and imported by bob: the Import export_setup describes
        auto const kb = randomKeyPair(KeyType::ed25519).first;
        auto const b = calcAccountID(kb);
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            registerExportKeys(view, {kb});
            return true;
        });
        STTx list(ttSIGNER_LIST_SET, [&](STObject& o) {
            o[sfAccount] = bob.id();
            o.setFieldAmount(sfFee, XRPAmount{1000});
            o[sfSequence] = 2;
            o[sfOperationLimit] = nid;
            o[sfSigningPubKey] = bob.pk().slice();
            o[sfSignerQuorum] = 1;
            o.setFieldArray(sfSignerEntries, signerEntries({b}));
        });
        list.sign(bob.pk(), bob.sk());
        auto const closeTime = static_cast<std::uint32_t>(
            env.closed()->info().closeTime.time_since_epoch().count());
        auto const before = env.balance(bob).value().xrp();
        auto const importFee = env.current()->fees().base * 10;
        env(import::import(bob, other.xpop(list, 105, closeTime)),
            fee(importFee),
            ter(tesSUCCESS));

        // It makes bob an exporter on network 1, and does nothing else: no
        // record on the XRPL, no keys installed here, nothing minted, and
        // the XRPL's import sequence untouched.
        if (auto const ex = exporter(env, bob, 1); BEAST_EXPECT(ex))
        {
            BEAST_EXPECT(isExporter(*ex));
            BEAST_EXPECT(ex->isFieldPresent(sfExportSignerList));
            BEAST_EXPECT((*ex)[~sfExportTicketNext] == 3u);
        }
        BEAST_EXPECT(!exporter(env, bob, 0));
        BEAST_EXPECT(!env.le(keylet::signers(bob.id())));
        if (auto const sle = env.le(bob); BEAST_EXPECT(sle))
            BEAST_EXPECT(!sle->isFieldPresent(sfImportSequence));
        BEAST_EXPECT(env.balance(bob).value().xrp() == before - importFee);

        // the same list again records nothing new
        env(import::import(bob, other.xpop(list, 105, closeTime)),
            fee(importFee),
            ter(tefALREADY));
    }

    void
    testVLNetworkFromLedger()
    {
        testcase("import VL network from the ledger");
        using namespace jtx;

        OtherNetwork other;
        auto const key = other.vlMaster.first;
        auto const hex = other.vlKeyHex();
        auto const lower = [&]() {
            std::string l = hex;
            for (auto& c : l)
                c = std::tolower(static_cast<unsigned char>(c));
            return l;
        }();
        using Keys = std::map<PublicKey, std::uint32_t>;

        // bob's SignerListSet on the other network, imported under `key`,
        // in a ledger that records `ledgerKeys`: it must come to `want`, and
        // make an ltEXPORTER on `net` exactly when that is a success
        auto const run = [&](std::unique_ptr<Config> cfg,
                             FeatureBitset features,
                             Keys const& ledgerKeys,
                             TER want,
                             std::uint32_t net) {
            Env env{*this, std::move(cfg), features};
            Account const bob{"bob"};
            env.fund(XRP(10000), bob);
            env.close();
            unl::seedImportVLKeys(env, ledgerKeys);
            auto const kb = randomKeyPair(KeyType::ed25519).first;
            env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
                registerExportKeys(view, {kb});
                return true;
            });
            STTx list(ttSIGNER_LIST_SET, [&](STObject& o) {
                o[sfAccount] = bob.id();
                o.setFieldAmount(sfFee, XRPAmount{1000});
                o[sfSequence] = 2;
                o[sfOperationLimit] = env.app().config().NETWORK_ID;
                o[sfSigningPubKey] = bob.pk().slice();
                o[sfSignerQuorum] = 1;
                o.setFieldArray(
                    sfSignerEntries, signerEntries({calcAccountID(kb)}));
            });
            list.sign(bob.pk(), bob.sk());
            auto const closeTime = static_cast<std::uint32_t>(
                env.closed()->info().closeTime.time_since_epoch().count());
            env(import::import(bob, other.xpop(list, 105, closeTime)),
                fee(env.current()->fees().base * 10),
                ter(want));
            BEAST_EXPECT(
                static_cast<bool>(exporter(env, bob, net)) ==
                (want == tesSUCCESS));
        };
        auto const cfg = [&](std::string const& spelling,
                             std::uint32_t nid = 0) {
            auto c = network::makeNetworkVLConfig(21337, {spelling});
            if (nid)
                c->IMPORT_VL_NETWORKS[spelling] = nid;
            return c;
        };
        auto const on = supported_amendments() | featureExport;

        // (a) the ledger says network 1, whatever the config says
        run(cfg(hex), on, {{key, 1}}, tesSUCCESS, 1);
        run(cfg(hex, 2), on, {{key, 1}}, tesSUCCESS, 1);
        // ... and the XRPL where it names none
        run(cfg(hex, 1), on, {{key, 0}}, tesSUCCESS, 0);
        // (b) a config-only key for another network is not recognised
        run(cfg(hex, 1), on, {}, telIMPORT_VL_KEY_NOT_RECOGNISED, 1);
        // (c) a config-only XRPL key is, in whatever spelling
        run(cfg(lower), on, {}, tesSUCCESS, 0);

        // (d) soleNetwork counts the ledger's networks, not keys, not config
        {
            auto const k2 = randomKeyPair(KeyType::ed25519).first;
            auto const k3 = randomKeyPair(KeyType::ed25519).first;
            auto c = cfg(hex, 3);
            c->IMPORT_VL_KEYS.emplace(strHex(k2), k2);
            c->IMPORT_VL_KEYS.emplace(strHex(k3), k3);
            Env env{*this, std::move(c), on};
            BEAST_EXPECT(Import::soleNetwork(*env.current()) == 0);
            unl::seedImportVLKeys(env, {{key, 1}, {k2, 1}});
            BEAST_EXPECT(Import::soleNetwork(*env.current()) == 1);
            unl::seedImportVLKeys(env, {{k3, 2}});
            BEAST_EXPECT(Import::soleNetwork(*env.current()) == 0);
        }

        // (e) before the amendment a key the config gives network 1 is not
        // vouched for as an XRPL key
        run(cfg(hex, 1),
            supported_amendments() - featureExport,
            {},
            telIMPORT_VL_KEY_NOT_RECOGNISED,
            0);
    }

    void
    testProofOtherNetwork()
    {
        testcase("proof on another network");
        using namespace jtx;

        OtherNetwork other;
        auto const makeCfg = [&]() {
            auto cfg = network::makeNetworkVLConfig(21337, {other.vlKeyHex()});
            cfg->IMPORT_VL_NETWORKS[other.vlKeyHex()] = 1;
            return cfg;
        };
        Env env{*this, makeCfg(), supported_amendments() | featureExport};
        Account const bob{"bob"};
        Account const carol{"carol"};
        Account const issuer{"issuer"};
        env.fund(XRP(10000), bob, carol, issuer);
        env.close();

        auto const nid = env.app().config().NETWORK_ID;
        unl::seedImportVLKeys(env, {{other.vlMaster.first, 1}});

        // an Issuer whose hook (SetHook_test's xpop_slot one) accepts, with
        // code 2, only after xpop_slot() and slot_subfield() on the XPOP
        // went through; it runs as a weak TSH on the Import, so as a
        // collect call (hsfCOLLECT)
        env(fset(issuer, asfTshCollect));
        env.close();
        std::vector<std::uint8_t> const& issuerHook = wasm[
            R"[test.hook](
            #include <stdint.h>
            extern int32_t _g       (uint32_t id, uint32_t maxiter);
            #define GUARD(maxiter) _g((1ULL << 31U) + __LINE__, (maxiter)+1)
            extern int64_t accept   (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t rollback (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t otxn_type(void);
            extern int64_t otxn_field(uint32_t, uint32_t, uint32_t);
            extern int64_t otxn_slot(uint32_t);
            extern int64_t slot(uint32_t, uint32_t, uint32_t);
            extern int64_t trace(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
            extern int64_t xpop_slot(uint32_t, uint32_t);
            extern int64_t slot_subfield (
                uint32_t parent_slot,
                uint32_t field_id,
                uint32_t new_slot
            );
            #define ttIMPORT 97
            #define DOESNT_EXIST -5
            #define NO_FREE_SLOTS -6
            #define INVALID_ARGUMENT -7
            #define ALREADY_SET -8
            #define PREREQUISITE_NOT_MET -9
            #define INVALID_TXN -37
            #define ASSERT(x)\
                if (!(x))\
                    rollback((uint32_t)#x, sizeof(#x), __LINE__);
            #define sfBlob ((7U << 16U) + 26U)
            #define sfAccount ((8U << 16U) + 1U)
            #define sfTransactionType ((1U << 16U) + 2U)
            #define sfHookExecutions ((15U << 16U) + 18U)
            #define sfTransactionResult ((16U << 16U) + 3U)
            #define sfAffectedNodes ((15U << 16U) + 8U)
            #define sfTransactionIndex ((2U << 16U) + 28U)
            int64_t hook(uint32_t r)
            {
                _g(1,1);
                // invalid tt
                if (otxn_type() != ttIMPORT)
                {
                    ASSERT(xpop_slot(1, 2) == PREREQUISITE_NOT_MET);
                    return accept(0,0,1);
                }

                // invalid slotno
                ASSERT(xpop_slot(256, 1) == INVALID_ARGUMENT);
                ASSERT(xpop_slot(1, 256) == INVALID_ARGUMENT);
                ASSERT(xpop_slot(1, 1) == INVALID_ARGUMENT);

                for (int i = 1; GUARD(255), i <= 255; ++i) {
                    otxn_slot(i);
                }
                ASSERT(xpop_slot(0, 0) == NO_FREE_SLOTS);

                ASSERT(xpop_slot(1, 11) == ((1 << 16) + 11));
                
                ASSERT(slot_subfield(1, sfTransactionType, 2) == 2);
                ASSERT(slot_subfield(1, sfAccount, 3) == 3);

                ASSERT(slot_subfield(11, sfTransactionIndex, 12) == 12);
                ASSERT(slot_subfield(11, sfAffectedNodes, 13) == 13);
                ASSERT(slot_subfield(11, sfTransactionResult, 14) == 14);

                return accept(0,0,2);
            }
        )[test.hook]"];
        env(sethook(
                issuer,
                {{hso(issuerHook, hookflags(hsfOVERRIDE | hsfCOLLECT))}}),
            fee(100'000'000),
            ter(tesSUCCESS));
        env.close();
        BEAST_EXPECT(env.le(keylet::hook(issuer.id())));

        // bob's transaction there, signed by bob
        auto const inner =
            [&](TxType type, std::uint32_t sequence, auto&& fill) {
                STTx tx(type, [&](STObject& o) {
                    o[sfAccount] = bob.id();
                    o.setFieldAmount(sfFee, XRPAmount{1000});
                    o[sfSequence] = sequence;
                    o[sfOperationLimit] = nid;
                    o[sfSigningPubKey] = bob.pk().slice();
                    fill(o);
                });
                tx.sign(bob.pk(), bob.sk());
                return tx;
            };
        auto const payment = [&](std::uint32_t sequence) {
            return inner(ttPAYMENT, sequence, [](STObject& o) {
                o[sfDestination] = noAccount();
                o.setFieldAmount(sfAmount, XRPAmount{1});
            });
        };
        auto const closeTime = static_cast<std::uint32_t>(
            env.closed()->info().closeTime.time_since_epoch().count());
        auto const importFee = env.current()->fees().base * 10;
        auto const ex = [&]() { return exporter(env, bob, 1); };
        auto const owners = [&]() { return (*env.le(bob))[sfOwnerCount]; };
        auto const recorded = [&]() {
            auto const e = ex();
            return e ? (*e)[~sfImportSequence].value_or(0) : 0u;
        };

        // (a) a Payment, imported by bob: a proof and nothing more
        {
            auto const before = env.balance(bob).value().xrp();
            auto const coins = env.closed()->info().drops;
            auto const ownersBefore = owners();
            env(import::import(bob, other.xpop(payment(5), 105, closeTime)),
                fee(importFee),
                ter(tesSUCCESS));
            BEAST_EXPECT(env.balance(bob).value().xrp() == before - importFee);
            env.close();
            BEAST_EXPECT(
                env.closed()->info().drops == coins - importFee.drops());
            if (auto const sle = env.le(bob); BEAST_EXPECT(sle))
                BEAST_EXPECT(!sle->isFieldPresent(sfImportSequence));
            if (auto const e = ex(); BEAST_EXPECT(e))
            {
                BEAST_EXPECT(!isExporter(*e));
                BEAST_EXPECT((*e)[~sfImportSequence] == 5u);
                BEAST_EXPECT(!e->isFieldPresent(sfExportSignerList));
            }
            BEAST_EXPECT(!exporter(env, bob, 0));
            BEAST_EXPECT(owners() == ownersBefore + 1);
        }

        // (b) replays, and a later one
        auto const ownersAfterFirst = owners();
        env(import::import(bob, other.xpop(payment(5), 105, closeTime)),
            fee(importFee),
            ter(tefPAST_IMPORT_SEQ));
        env(import::import(bob, other.xpop(payment(4), 105, closeTime)),
            fee(importFee),
            ter(tefPAST_IMPORT_SEQ));
        env(import::import(bob, other.xpop(payment(6), 105, closeTime)),
            fee(importFee),
            ter(tesSUCCESS));
        BEAST_EXPECT(recorded() == 6u);
        BEAST_EXPECT(owners() == ownersAfterFirst);

        // (c) a SetRegularKey there does not set one here
        {
            auto const key = inner(ttREGULAR_KEY_SET, 7, [&](STObject& o) {
                o[sfRegularKey] = carol.id();
            });
            env(import::import(bob, other.xpop(key, 105, closeTime)),
                fee(importFee),
                ter(tesSUCCESS));
            if (auto const sle = env.le(bob); BEAST_EXPECT(sle))
                BEAST_EXPECT(!sle->isFieldPresent(sfRegularKey));
            BEAST_EXPECT(recorded() == 7u);
        }

        // (d) an Issuer's hook reads the proof: it accepts only after
        // xpop_slot() succeeded (a weak hook cannot roll back, so
        // tesSUCCESS alone proves nothing)
        {
            env(import::import(
                    bob,
                    other.xpop(
                        payment(8),
                        105,
                        closeTime,
                        tesSUCCESS,
                        [&](TxMeta& meta) {
                            meta.setAffectedNode(
                                keylet::account(bob).key,
                                sfModifiedNode,
                                ltACCOUNT_ROOT);
                        })),
                import::issuer(issuer),
                fee(importFee),
                ter(tesSUCCESS));
            auto const meta = env.meta();
            if (BEAST_EXPECT(meta) &&
                BEAST_EXPECT(meta->isFieldPresent(sfHookExecutions)))
            {
                bool seen = false;
                for (auto const& e : meta->getFieldArray(sfHookExecutions))
                    if (e.getAccountID(sfHookAccount) == issuer.id())
                    {
                        seen = true;
                        BEAST_EXPECT(
                            e.getFieldU8(sfHookResult) ==
                            static_cast<std::uint8_t>(
                                hook_api::ExitType::ACCEPT));
                        BEAST_EXPECT(e.getFieldU64(sfHookReturnCode) == 2);
                    }
                BEAST_EXPECT(seen);
            }
            BEAST_EXPECT(recorded() == 8u);
            // and only once: a replay is not applied, so no hook runs on it
            env(import::import(bob, other.xpop(payment(8), 105, closeTime)),
                import::issuer(issuer),
                fee(importFee),
                ter(tefPAST_IMPORT_SEQ));
        }

        // (e) setup after a proof: ordered by its position there, not by
        // sfImportSequence, so a lower Sequence still passes
        auto const kb = randomKeyPair(KeyType::ed25519).first;
        env.app().openLedger().modify([&](OpenView& view, beast::Journal) {
            registerExportKeys(view, {kb});
            return true;
        });
        {
            auto const list = inner(ttSIGNER_LIST_SET, 2, [&](STObject& o) {
                o[sfSignerQuorum] = 1;
                o.setFieldArray(
                    sfSignerEntries, signerEntries({calcAccountID(kb)}));
            });
            auto const ownersBefore = owners();
            env(import::import(bob, other.xpop(list, 106, closeTime)),
                fee(importFee),
                ter(tesSUCCESS));
            if (auto const e = ex(); BEAST_EXPECT(e))
                BEAST_EXPECT(isExporter(*e));
            BEAST_EXPECT(recorded() == 8u);
            BEAST_EXPECT(owners() == ownersBefore);
        }
        {
            auto const pool = ExportTickets::load(*ex()).count();
            env(import::import(bob, other.xpop(payment(9), 107, closeTime)),
                fee(importFee),
                ter(tesSUCCESS));
            if (auto const e = ex(); BEAST_EXPECT(e))
            {
                BEAST_EXPECT(isExporter(*e));
                BEAST_EXPECT(ExportTickets::load(*e).count() == pool);
            }
            BEAST_EXPECT(recorded() == 9u);
        }

        // (f) still refused: a first Import there, and a proof without
        // featureExport
        {
            Account const dave{"dave"};
            env.memoize(dave);
            STTx first(ttPAYMENT, [&](STObject& o) {
                o[sfAccount] = dave.id();
                o.setFieldAmount(sfFee, XRPAmount{0});
                o[sfSequence] = 0;
                o[sfOperationLimit] = nid;
                o[sfSigningPubKey] = dave.pk().slice();
                o[sfDestination] = noAccount();
                o.setFieldAmount(sfAmount, XRPAmount{1});
            });
            first.sign(dave.pk(), dave.sk());
            env(import::import(dave, other.xpop(first, 105, closeTime)),
                seq(0u),
                fee(drops(0)),
                ter(telIMPORT_VL_KEY_NOT_RECOGNISED));
        }
        {
            Env plain{*this, makeCfg(), supported_amendments() - featureExport};
            plain.fund(XRP(10000), bob);
            plain.close();
            plain(
                import::import(bob, other.xpop(payment(5), 105, closeTime)),
                fee(importFee),
                ter(telIMPORT_VL_KEY_NOT_RECOGNISED));
            // nor does tfExporterUpdate mean anything without it: were it
            // honoured, this one's Sequence would make it temMALFORMED
            plain(
                import::import(bob, other.xpop(payment(5), 105, closeTime)),
                txflags(tfExporterUpdate),
                fee(importFee),
                ter(telIMPORT_VL_KEY_NOT_RECOGNISED));
        }

        // a proof that burned nothing there would end in a tec, recording
        // nothing: refused before it can claim a fee
        auto const noBurn = inner(ttPAYMENT, 19, [](STObject& o) {
            o[sfDestination] = noAccount();
            o.setFieldAmount(sfAmount, XRPAmount{1});
            o.setFieldAmount(sfFee, XRPAmount{0});
        });
        env(import::import(bob, other.xpop(noBurn, 105, closeTime)),
            fee(importFee),
            ter(temBAD_FEE));

        // (g) what preflight already asks of any Import
        auto const noLimit = inner(ttPAYMENT, 20, [](STObject& o) {
            o[sfDestination] = noAccount();
            o.setFieldAmount(sfAmount, XRPAmount{1});
            o.makeFieldAbsent(sfOperationLimit);
        });
        env(import::import(bob, other.xpop(noLimit, 105, closeTime)),
            fee(importFee),
            ter(temMALFORMED));
        auto const wrongNet = inner(ttPAYMENT, 21, [&](STObject& o) {
            o[sfDestination] = noAccount();
            o.setFieldAmount(sfAmount, XRPAmount{1});
            o[sfOperationLimit] = nid + 1;
        });
        env(import::import(bob, other.xpop(wrongNet, 105, closeTime)),
            fee(importFee),
            ter(telWRONG_NETWORK));
    }

    void
    testExpiry()
    {
        testcase("expiry");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        // far enough along that an export's own window can be behind it
        for (int i = 0; i < 12; ++i)
            env.close();

        auto const nid = env.app().config().NETWORK_ID;
        OpenView view(open_ledger, env.closed()->rules(), env.closed());
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        setSignerList(view, alice.id(), signerEntries({a}));
        {
            auto ex = std::make_shared<SLE>(
                *view.read(keylet::exporter(alice.id(), 0)));
            ExportTickets t;
            t.add(10, 3);
            t.store(*ex);
            view.rawReplace(ex);
        }
        auto const apply = [&](STObject inner) {
            return applyExport(env, view, exportTx(env, alice.id(), inner));
        };
        auto const ex = [&]() {
            return view.read(keylet::exporter(alice.id(), 0));
        };
        auto const pool = [&]() { return ExportTickets::load(*ex()).count(); };
        auto const shadow = [&](std::uint32_t ticket) {
            return view.read(keylet::shadowTicket(alice.id(), 0, ticket));
        };
        // the ledger last proven for the XRPL, as ttINGEST records it
        auto const proven = [&](std::uint32_t seq) {
            auto const k = keylet::exportFee(0);
            bool const had = view.exists(k);
            auto sle = had ? std::make_shared<SLE>(*view.read(k))
                           : std::make_shared<SLE>(k);
            sle->setFieldU32(sfRemoteNetworkID, 0);
            sle->setFieldU32(sfExportFeeUnit, 10);
            sle->setFieldU32(sfLedgerSequence, seq);
            sle->setFieldU32(sfTransactionCount, 1);
            sle->setFieldU64(sfBurnedDrops, 10);
            sle->setFieldU32(sfSampleFee, 10);
            sle->setFieldU32(sfParentCloseTime, 0);
            if (had)
                view.rawReplace(sle);
            else
                view.rawInsert(sle);
        };
        // the expiry Export::accept injects for the export on `ticket`
        auto const expire = [&](std::uint32_t ticket) {
            auto const st = shadow(ticket);
            STTx const tx(ttEXPORT_FINAL, [&](STObject& o) {
                o[sfAccount] = AccountID();
                o[sfOwner] = alice.id();
                o[sfLedgerSequence] =
                    st ? (*st)[~sfLastLedgerSequence].value_or(0u) : 0u;
                o[sfTransactionHash] =
                    st ? (*st)[sfTransactionHash] : uint256{};
                o[sfLedgerIndex] =
                    keylet::shadowTicket(alice.id(), 0, ticket).key;
            });
            return ripple::apply(env.app(), view, tx, tapNONE, env.journal).ter;
        };

        // as xport_prepare() completes a hook's export before it is emitted
        // (the Fee here is the hook's own already): nothing is added to it
        // as it applies
        auto const prepared = [&](STObject inner) {
            BEAST_EXPECT(
                Export::prepare(view, env.app().config(), alice.id(), inner));
            return inner;
        };

        // Nothing is known of the other network's ledger yet, so there is
        // nothing to count a LastLedgerSequence from: the export goes
        // without. It is listed as in flight like any other, but cannot
        // be expired.
        {
            auto const first = prepared(payment(alice.id(), 1, {}, nid));
            BEAST_EXPECT(!first.isFieldPresent(sfLastLedgerSequence));
            BEAST_EXPECT(apply(first) == tesSUCCESS);
        }
        if (auto const st = shadow(10); BEAST_EXPECT(st))
            BEAST_EXPECT(!st->isFieldPresent(sfLastLedgerSequence));
        auto const key10 = keylet::shadowTicket(alice.id(), 0, 10).key;
        if (BEAST_EXPECT(ex()->isFieldPresent(sfIndexes)))
            BEAST_EXPECT(
                ex()->getFieldV256(sfIndexes).value() ==
                std::vector<uint256>{key10});
        BEAST_EXPECT(expire(10) == tefFAILURE);
        // it names the ttEXPORT that made it, which is what the hook's
        // cbak gets as otxn_id; nothing is signed for it yet
        if (auto const st = shadow(10); BEAST_EXPECT(st))
        {
            BEAST_EXPECT(st->isFieldPresent(sfExportTxnID));
            BEAST_EXPECT(!st->isFieldPresent(sfExportedTxn));
            BEAST_EXPECT(!st->isFieldPresent(sfRemoteTxnID));
        }

        // With ledger 1000 proven there, the next export is prepared to be
        // included up to Export::expiry ledgers later, and is one to look
        // for.
        proven(1000);
        std::uint32_t const last = 1000 + Export::expiry;
        {
            auto const second = prepared(payment(alice.id(), 2, {}, nid));
            BEAST_EXPECT(second[~sfLastLedgerSequence] == last);
            BEAST_EXPECT(apply(second) == tesSUCCESS);
        }
        if (auto const st = shadow(11); BEAST_EXPECT(st))
            BEAST_EXPECT((*st)[~sfLastLedgerSequence] == last);
        BEAST_EXPECT(pool() == 1);
        auto const key = keylet::shadowTicket(alice.id(), 0, 11).key;
        if (BEAST_EXPECT(ex()->isFieldPresent(sfIndexes)))
            BEAST_EXPECT(
                (ex()->getFieldV256(sfIndexes).value() ==
                 std::vector<uint256>{key10, key}));

        // a hook's own LastLedgerSequence is left alone
        {
            auto own = payment(alice.id(), 3, 77, nid);
            own.setFieldU32(sfLastLedgerSequence, 5000);
            own = prepared(own);
            BEAST_EXPECT(apply(own) == tesSUCCESS);
            if (auto const st = shadow(77); BEAST_EXPECT(st))
                BEAST_EXPECT((*st)[~sfLastLedgerSequence] == 5000u);
            BEAST_EXPECT(ex()->getFieldV256(sfIndexes).size() == 3);
        }

        // Not expired while the other network could still include it, nor
        // until the grace its result is given to be imported has passed
        // there as well. (The export's own window here must be behind it
        // too: this view never advances, so say it was created long ago.)
        {
            auto st = std::make_shared<SLE>(*shadow(11));
            st->setFieldU32(sfPreviousTxnLgrSeq, 0);
            view.rawReplace(st);
        }
        BEAST_EXPECT(expire(11) == tefFAILURE);
        proven(last + Export::expiryGrace - 1);
        BEAST_EXPECT(expire(11) == tefFAILURE);

        // Then it is: the shadow ticket goes and it is looked for no
        // longer. The ticket stays out of the pool. An expiry was signed
        // and sent, so a missing Import does not prove the ticket is still
        // unused, and returning a spent one makes every later export draw
        // it. (Its hook is called back with what == 1; none is installed
        // here.)
        proven(last + Export::expiryGrace);
        auto const owners =
            (*view.read(keylet::account(alice.id())))[sfOwnerCount];
        BEAST_EXPECT(expire(11) == tesSUCCESS);
        BEAST_EXPECT(!shadow(11));
        BEAST_EXPECT(pool() == 1);
        BEAST_EXPECT(!ExportTickets::load(*ex()).contains(11));
        BEAST_EXPECT(
            (*view.read(keylet::account(alice.id())))[sfOwnerCount] ==
            owners - 1);
        BEAST_EXPECT(
            (ex()->getFieldV256(sfIndexes).value() ==
             std::vector<uint256>{
                 key10, keylet::shadowTicket(alice.id(), 0, 77).key}));
        // and only once
        BEAST_EXPECT(expire(11) == tefFAILURE);
    }

    // A Hook that only reports: hook() accepts with 0, cbak(what) accepts
    // with 100 + what, so a callback shows in the metadata of the
    // transaction that made it as a hook execution returning 100 + what.
    // Built from this WAT with wat2wasm and passed through the guard
    // checker (include/xrpl/hook/guard_checker).
    //
    // (module
    //   (import "env" "_g" (func $_g (param i32 i32) (result i32)))
    //   (import "env" "accept" (func $accept (param i32 i32 i64) (result i64)))
    //   (memory 1)
    //   (func $hook (param i32) (result i64)
    //     (drop (call $_g (i32.const 1) (i32.const 1)))
    //     (call $accept (i32.const 0) (i32.const 0) (i64.const 0)))
    //   (func $cbak (param i32) (result i64)
    //     (drop (call $_g (i32.const 2) (i32.const 1)))
    //     (call $accept (i32.const 0) (i32.const 0)
    //       (i64.add (i64.const 100) (i64.extend_i32_u (local.get 0)))))
    //   (export "memory" (memory 0))
    //   (export "hook" (func $hook))
    //   (export "cbak" (func $cbak)))
    static std::vector<std::uint8_t> const&
    cbakWasm()
    {
        static std::vector<std::uint8_t> const wasm = {
            0x00U, 0x61U, 0x73U, 0x6DU, 0x01U, 0x00U, 0x00U, 0x00U, 0x01U,
            0x13U, 0x03U, 0x60U, 0x02U, 0x7FU, 0x7FU, 0x01U, 0x7FU, 0x60U,
            0x03U, 0x7FU, 0x7FU, 0x7EU, 0x01U, 0x7EU, 0x60U, 0x01U, 0x7FU,
            0x01U, 0x7EU, 0x02U, 0x17U, 0x02U, 0x03U, 0x65U, 0x6EU, 0x76U,
            0x02U, 0x5FU, 0x67U, 0x00U, 0x00U, 0x03U, 0x65U, 0x6EU, 0x76U,
            0x06U, 0x61U, 0x63U, 0x63U, 0x65U, 0x70U, 0x74U, 0x00U, 0x01U,
            0x03U, 0x03U, 0x02U, 0x02U, 0x02U, 0x05U, 0x03U, 0x01U, 0x00U,
            0x01U, 0x07U, 0x18U, 0x03U, 0x06U, 0x6DU, 0x65U, 0x6DU, 0x6FU,
            0x72U, 0x79U, 0x02U, 0x00U, 0x04U, 0x68U, 0x6FU, 0x6FU, 0x6BU,
            0x00U, 0x02U, 0x04U, 0x63U, 0x62U, 0x61U, 0x6BU, 0x00U, 0x03U,
            0x0AU, 0x2AU, 0x02U, 0x11U, 0x00U, 0x41U, 0x01U, 0x41U, 0x01U,
            0x10U, 0x00U, 0x1AU, 0x41U, 0x00U, 0x41U, 0x00U, 0x42U, 0x00U,
            0x10U, 0x01U, 0x0BU, 0x16U, 0x00U, 0x41U, 0x02U, 0x41U, 0x01U,
            0x10U, 0x00U, 0x1AU, 0x41U, 0x00U, 0x41U, 0x00U, 0x42U, 0xE4U,
            0x00U, 0x20U, 0x00U, 0xADU, 0x7CU, 0x10U, 0x01U, 0x0BU,
        };
        return wasm;
    }

    void
    testCallbackOnce()
    {
        testcase("export callback, once");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();
        env(sethook(alice, {{hso(cbakWasm())}}), fee(XRP(100)));
        // far enough along that an export's own window can be behind it
        for (int i = 0; i < 12; ++i)
            env.close();
        auto const installed = env.le(keylet::hook(alice.id()));
        if (!BEAST_EXPECT(
                installed && installed->getFieldArray(sfHooks).size() == 1))
            return;
        auto const hook =
            installed->getFieldArray(sfHooks)[0].getFieldH256(sfHookHash);

        auto const nid = env.app().config().NETWORK_ID;
        // a closed-ledger view, so each transaction leaves its metadata,
        // which is where a callback's execution shows
        OpenView view(env.closed().get(), env.closed());
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        setSignerList(view, alice.id(), signerEntries({a}));

        auto const shadow = [&](std::uint32_t ticket) {
            return view.read(keylet::shadowTicket(alice.id(), 0, ticket));
        };
        // alice's hook exports `inner`, pending from this ledger
        auto const xport = [&](STObject const& inner) {
            BEAST_EXPECT(
                applyExport(
                    env,
                    view,
                    exportTx(env, alice.id(), inner, 0, true, hook)) ==
                tesSUCCESS);
            auto const k = keylet::exportedTxn(view.seq(), txid(inner));
            BEAST_EXPECT(view.exists(k));
            return k;
        };
        // How often applying `tx` called the hook back with `what`, or
        // nothing if it did not apply.
        auto const told = [&](STTx const& tx,
                              int what = 1) -> std::optional<int> {
            auto const res =
                ripple::apply(env.app(), view, tx, tapNONE, env.journal);
            if (!res.applied || res.ter != tesSUCCESS || !res.metadata)
                return std::nullopt;
            auto const meta = res.metadata->getAsObject();
            int n = 0;
            if (meta.isFieldPresent(sfHookExecutions))
                for (auto const& e : meta.getFieldArray(sfHookExecutions))
                {
                    BEAST_EXPECT(e.getFieldH256(sfHookHash) == hook);
                    if (e.getFieldU64(sfHookReturnCode) ==
                        static_cast<std::uint64_t>(100 + what))
                        ++n;
                }
            return n;
        };
        // the close of `inner`'s signing window
        auto const close = [&](STObject const& inner) {
            return STTx(ttEXPORT_FINAL, [&](STObject& o) {
                o[sfAccount] = AccountID();
                o[sfOwner] = alice.id();
                o[sfLedgerSequence] = view.seq();
                o[sfTransactionHash] = txid(inner);
            });
        };
        // the expiry of the export on `ticket`
        auto const expire = [&](std::uint32_t ticket) {
            auto const st = shadow(ticket);
            return STTx(ttEXPORT_FINAL, [&](STObject& o) {
                o[sfAccount] = AccountID();
                o[sfOwner] = alice.id();
                o[sfLedgerSequence] =
                    st ? (*st)[~sfLastLedgerSequence].value_or(0u) : 0u;
                o[sfTransactionHash] =
                    st ? (*st)[sfTransactionHash] : uint256{};
                o[sfLedgerIndex] =
                    keylet::shadowTicket(alice.id(), 0, ticket).key;
            });
        };
        auto const pooled = [&](std::uint32_t ticket) {
            return ExportTickets::load(
                       *view.read(keylet::exporter(alice.id(), 0)))
                .contains(ticket);
        };

        // Nobody signs here, so every export closes below quorum. One that
        // does so with its shadow ticket standing tells its hook, once.
        {
            auto const inner = payment(alice.id(), 30, 9, nid);
            auto const k = xport(inner);
            if (auto const st = shadow(9); BEAST_EXPECT(st))
                BEAST_EXPECT((*st)[~sfEmitHookHash] == hook);
            BEAST_EXPECT(told(close(inner)) == 1);
            BEAST_EXPECT(!view.exists(k));
            BEAST_EXPECT(!shadow(9));
            BEAST_EXPECT(pooled(9));
            BEAST_EXPECT(!told(close(inner)));
        }

        // One that expired before its window's close was applied has told
        // its hook already: the close still removes it, and says nothing.
        // Nor does it put the ticket back, which an expiry keeps out.
        {
            auto inner = payment(alice.id(), 31, 8, nid);
            inner.setFieldU32(sfLastLedgerSequence, 5000);
            auto const k = xport(inner);
            // (this view never advances: say it was exported long ago, and
            // that the other network is proven past its expiry)
            if (auto const st = shadow(8); BEAST_EXPECT(st))
            {
                auto old = std::make_shared<SLE>(*st);
                old->setFieldU32(sfPreviousTxnLgrSeq, 0);
                view.rawReplace(old);
            }
            {
                auto const fee = std::make_shared<SLE>(keylet::exportFee(0));
                fee->setFieldU32(sfRemoteNetworkID, 0);
                fee->setFieldU32(sfExportFeeUnit, 10);
                fee->setFieldU32(sfLedgerSequence, 5000 + Export::expiryGrace);
                fee->setFieldU32(sfTransactionCount, 1);
                fee->setFieldU64(sfBurnedDrops, 10);
                fee->setFieldU32(sfSampleFee, 10);
                fee->setFieldU32(sfParentCloseTime, 0);
                view.rawInsert(fee);
            }
            // (told so, what == 3: an expiry proves nothing either way,
            // where the 1 of a close below quorum is a failure)
            BEAST_EXPECT(told(expire(8), 3) == 1);
            BEAST_EXPECT(!shadow(8));
            BEAST_EXPECT(view.exists(k));
            BEAST_EXPECT(told(close(inner)) == 0);
            BEAST_EXPECT(!view.exists(k));
            BEAST_EXPECT(!pooled(8));
        }

        // Two exports on one ticket: the shadow ticket is the later one's.
        // The earlier still closes for its hook, the ticket staying with
        // the later, which then closes for its hook in turn.
        {
            auto const first = payment(alice.id(), 32, 7, nid);
            auto const second = payment(alice.id(), 33, 7, nid);
            auto const k1 = xport(first);
            auto const k2 = xport(second);
            if (auto const st = shadow(7); BEAST_EXPECT(st))
                BEAST_EXPECT((*st)[sfTransactionHash] == txid(second));
            BEAST_EXPECT(told(close(first)) == 1);
            BEAST_EXPECT(!view.exists(k1));
            if (auto const st = shadow(7); BEAST_EXPECT(st))
                BEAST_EXPECT((*st)[sfTransactionHash] == txid(second));
            BEAST_EXPECT(!pooled(7));
            BEAST_EXPECT(told(close(second)) == 1);
            BEAST_EXPECT(!view.exists(k2));
            BEAST_EXPECT(!shadow(7));
            BEAST_EXPECT(pooled(7));
        }
    }

    void
    testCallbackResult()
    {
        testcase("export callback, by result");
        using namespace jtx;

        // What an export's hook is told when what used its ticket there is
        // imported: 2 only for the export itself, applied. Included there
        // but ended in a tec, it did nothing but burn its fee, and whoever
        // holds the account's keys there, or its destination, can bring
        // that about: 1, as for anything else that used the ticket.
        OtherNetwork other;
        Env env{
            *this,
            network::makeNetworkVLConfig(21337, {other.vlKeyHex()}),
            supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();
        env(sethook(alice, {{hso(cbakWasm())}}), fee(XRP(100)));
        env.close();
        auto const installed = env.le(keylet::hook(alice.id()));
        if (!BEAST_EXPECT(
                installed && installed->getFieldArray(sfHooks).size() == 1))
            return;
        auto const hook =
            installed->getFieldArray(sfHooks)[0].getFieldH256(sfHookHash);

        auto const nid = env.app().config().NETWORK_ID;
        OpenView view(env.closed().get(), env.closed());
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        setSignerList(view, alice.id(), signerEntries({a}));
        auto const exported = [&](std::uint32_t ticket) {
            auto const inner = payment(alice.id(), ticket, ticket, nid);
            BEAST_EXPECT(
                applyExport(
                    env,
                    view,
                    exportTx(env, alice.id(), inner, 0, true, hook)) ==
                tesSUCCESS);
            BEAST_EXPECT(
                view.exists(keylet::shadowTicket(alice.id(), 0, ticket)));
            return inner;
        };
        auto const closeTime = static_cast<std::uint32_t>(
            env.closed()->info().closeTime.time_since_epoch().count());
        // what the hook was told when `there`, ending in `result` there,
        // is imported: 100 + what, or nothing if it was not called back
        auto const told = [&](STObject const& there,
                              TER result) -> std::optional<std::uint64_t> {
            // as it lands there: multi-signed (Import checks that the
            // signature is one, not whose it is)
            STObject multi{there};
            auto const kp = randomKeyPair(KeyType::ed25519);
            auto const signer = calcAccountID(kp.first);
            auto const sig = sign(
                kp.first,
                kp.second,
                buildMultiSigningData(multi, signer).slice());
            STArray signers(sfSigners);
            STObject entry(sfSigner);
            entry.setAccountID(sfAccount, signer);
            entry.setFieldVL(sfSigningPubKey, kp.first.slice());
            entry.setFieldVL(sfTxnSignature, sig);
            signers.push_back(std::move(entry));
            multi.setFieldArray(sfSigners, signers);
            Serializer s;
            multi.add(s);
            STTx const landed{SerialIter{s.slice()}};
            auto const jt = env.jt(
                import::import(
                    alice, other.xpop(landed, 100, closeTime, result)),
                txflags(tfExporterUpdate),
                seq(0u),
                fee(drops(0)));
            auto const res =
                ripple::apply(env.app(), view, *jt.stx, tapNONE, env.journal);
            BEAST_EXPECT(res.applied && res.ter == tesSUCCESS);
            if (res.ter != tesSUCCESS)
                log << "Import: " << transToken(res.ter) << std::endl;
            std::optional<std::uint64_t> code;
            if (res.metadata)
                if (auto const meta = res.metadata->getAsObject();
                    meta.isFieldPresent(sfHookExecutions))
                    for (auto const& e : meta.getFieldArray(sfHookExecutions))
                        if (e.getFieldU64(sfHookReturnCode) > 100)
                        {
                            BEAST_EXPECT(!code);
                            code = e.getFieldU64(sfHookReturnCode);
                        }
            return code;
        };

        // the export came back applied
        BEAST_EXPECT(told(exported(7), tesSUCCESS) == 102u);
        // the export came back, having failed there
        BEAST_EXPECT(told(exported(8), tecUNFUNDED_PAYMENT) == 101u);
        // something else used the ticket
        exported(9);
        BEAST_EXPECT(told(payment(alice.id(), 1, 9, nid), tesSUCCESS) == 101u);
        for (auto t : {7u, 8u, 9u})
            BEAST_EXPECT(!view.exists(keylet::shadowTicket(alice.id(), 0, t)));
    }

    void
    testPrepare()
    {
        testcase("prepare and fees");
        using namespace jtx;

        Env env{*this, xahau(), supported_amendments() | featureExport};
        Account const alice{"alice"};
        env.fund(XRP(10000), alice);
        env.close();

        auto const nid = env.app().config().NETWORK_ID;
        auto const& config = env.app().config();
        OpenView view(open_ledger, env.closed()->rules(), env.closed());
        auto const a = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        auto const b = calcAccountID(randomKeyPair(KeyType::ed25519).first);
        auto const c = calcAccountID(randomKeyPair(KeyType::ed25519).first);

        // what a hook starts from: a type and that type's own fields
        auto const bare = [](TxType type) {
            STObject t(sfExportedTxn);
            t.setFieldU16(sfTransactionType, type);
            return t;
        };
        auto pay = bare(ttPAYMENT);
        pay.setAccountID(sfDestination, noAccount());
        pay.setFieldAmount(sfAmount, XRPAmount{1});
        auto const asTx = [](STObject const& inner) {
            Serializer s;
            inner.add(s);
            return STTx{SerialIter{s.slice()}};
        };
        auto const drops = [](STObject const& inner) {
            return inner.getFieldAmount(sfFee).xrp();
        };
        // what ttINGEST has proven of network `net` (see Ingest.h)
        auto const proven =
            [&](std::uint32_t net, std::uint32_t unit, std::uint32_t seq) {
                auto const sle = std::make_shared<SLE>(keylet::exportFee(net));
                sle->setFieldU32(sfRemoteNetworkID, net);
                sle->setFieldU32(sfExportFeeUnit, unit);
                sle->setFieldU32(sfLedgerSequence, seq);
                sle->setFieldU32(sfTransactionCount, 1);
                sle->setFieldU64(sfBurnedDrops, unit);
                sle->setFieldU32(sfSampleFee, unit);
                sle->setFieldU32(sfParentCloseTime, 0);
                view.rawInsert(sle);
            };

        // no signer list on the destination: nothing to price an export
        // by, and nothing that could sign it
        {
            auto t = pay;
            BEAST_EXPECT(!Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(!Export::feeUnits(view, alice.id(), 0, pay));
        }

        setSignerList(view, alice.id(), signerEntries({a, b, c}), 3);

        // Completed: from the account, unsigned, ticketed (Sequence 0),
        // bound back here, for the XRPL, and priced at the reference fee
        // for itself and every one of the three signers. No ledger is
        // proven there, so no LastLedgerSequence. And no ticket: that is
        // the pool's to give as the export applies.
        {
            auto t = pay;
            BEAST_EXPECT(Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(t[sfAccount] == alice.id());
            BEAST_EXPECT(t.getFieldVL(sfSigningPubKey).empty());
            BEAST_EXPECT(t[sfSequence] == 0u);
            BEAST_EXPECT(t[sfOperationLimit] == nid);
            BEAST_EXPECT(!t.isFieldPresent(sfNetworkID));
            BEAST_EXPECT(!t.isFieldPresent(sfTicketSequence));
            BEAST_EXPECT(!t.isFieldPresent(sfLastLedgerSequence));
            BEAST_EXPECT(Export::feeUnits(view, alice.id(), 0, t) == 4);
            BEAST_EXPECT(drops(t) == Export::xrplBaseFee * 4);

            // which is what xport() and ttEXPORT's preflight ask of it
            auto const tx = asTx(t);
            BEAST_EXPECT(Export::complete(tx, alice.id(), nid));
            BEAST_EXPECT(!Export::complete(tx, a, nid));
            BEAST_EXPECT(!Export::complete(tx, alice.id(), nid + 1));
            // what the hook starts from is not: it does not even parse
            // (no Account, Fee, Sequence or SigningPubKey), which xport()
            // reports as INVALID_ARGUMENT
            try
            {
                asTx(pay);
                fail("an incomplete export parsed");
            }
            catch (std::exception const&)
            {
                pass();
            }
            // and one field short of complete is not complete
            {
                auto unbound = t;
                unbound.makeFieldAbsent(sfOperationLimit);
                BEAST_EXPECT(!Export::complete(asTx(unbound), alice.id(), nid));
                auto unpriced = t;
                unpriced.setFieldAmount(sfFee, XRPAmount{0});
                BEAST_EXPECT(
                    !Export::complete(asTx(unpriced), alice.id(), nid));
            }
        }

        // whatever the hook set itself is left as it is
        {
            auto t = pay;
            t.setFieldAmount(sfFee, XRPAmount{777});
            t.setFieldU32(sfLastLedgerSequence, 5000);
            t.setFieldU32(sfTicketSequence, 9);
            BEAST_EXPECT(Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(drops(t) == XRPAmount{777});
            BEAST_EXPECT(t[sfLastLedgerSequence] == 5000u);
            BEAST_EXPECT(t[sfTicketSequence] == 9u);
        }

        // Once a ledger has been proven there: the unit it holds (which is
        // what xport_fee() gives a hook), and a deadline counted from it.
        // Each network has its own.
        BEAST_EXPECT(Export::feeUnit(view, 0) == Export::xrplBaseFee);
        proven(0, 25, 1000);
        BEAST_EXPECT(Export::feeUnit(view, 0) == XRPAmount{25});
        BEAST_EXPECT(Export::feeUnit(view, 1) == Export::xrplBaseFee);
        {
            auto t = pay;
            BEAST_EXPECT(Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(drops(t) == XRPAmount{25 * 4});
            BEAST_EXPECT(t[sfLastLedgerSequence] == 1000 + Export::expiry);
        }

        // What a type pays the other network on top comes from the schema:
        // an EscrowFinish is an ordinary transaction until it carries a
        // Fulfillment, then 32 + 36 / 16 reference fees more for one of 36
        // bytes. Priced without them it would be signed, sent and never
        // included.
        auto finish = bare(ttESCROW_FINISH);
        finish.setAccountID(sfOwner, alice.id());
        finish.setFieldU32(sfOfferSequence, 1);
        {
            auto t = finish;
            BEAST_EXPECT(Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(drops(t) == XRPAmount{25 * 4});
        }
        finish.setFieldVL(sfFulfillment, Blob(36, 0xA0));
        BEAST_EXPECT(Export::feeUnits(view, alice.id(), 0, finish) == 4 + 34);
        auto priced = finish;
        BEAST_EXPECT(Export::prepare(view, config, alice.id(), priced));
        BEAST_EXPECT(drops(priced) == XRPAmount{25 * 38});

        // A hook may set a Fee of its own, above that or below it, but not
        // below the same count at the reference fee, which the other
        // network could never take: such an export is refused as it
        // applies, instead of being signed and sent for nothing.
        auto const claim = [&](STObject inner, std::int64_t fee) {
            inner.setFieldAmount(sfFee, XRPAmount{fee});
            return Export::preclaim(PreclaimContext(
                env.app(),
                view,
                tesSUCCESS,
                exportTx(env, alice.id(), inner),
                tapNONE));
        };
        {
            auto t = pay;
            BEAST_EXPECT(Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(claim(t, 25 * 4) == tesSUCCESS);
            BEAST_EXPECT(claim(t, 40) == tesSUCCESS);
            BEAST_EXPECT(claim(t, 39) == tecINSUFF_FEE);
            BEAST_EXPECT(claim(t, 1'000'000) == tesSUCCESS);
        }
        BEAST_EXPECT(claim(priced, 380) == tesSUCCESS);
        BEAST_EXPECT(claim(priced, 379) == tecINSUFF_FEE);

        // That is also what catches a signer list that grew between the
        // hook pricing its export and the export applying, a ledger later:
        // every signer may sign, and each signature is charged for.
        {
            auto t = pay;
            BEAST_EXPECT(Export::prepare(view, config, alice.id(), t));
            BEAST_EXPECT(claim(t, 40) == tesSUCCESS);
            auto const d = calcAccountID(randomKeyPair(KeyType::ed25519).first);
            setSignerList(view, alice.id(), signerEntries({a, b, c, d}), 3);
            BEAST_EXPECT(claim(t, 40) == tecINSUFF_FEE);
            BEAST_EXPECT(claim(t, 50) == tesSUCCESS);
        }

        // The ledger's own exports are priced as they apply, by the same
        // rule: testAutomatic and testBackstop have a TicketCreate at
        // (signers + 1) reference fees.
    }

public:
    void
    run() override
    {
        testPreflight();
        testNetworkTxPreflight();
        testShadowTicket();
        testSignerList();
        testSignAndFinal();
        testTicketPool();
        testExporterFlag();
        testAutomatic();
        testBackstop();
        testExporterUpdateImport();
        testChainedProof();
        testNetworks();
        testSetupOtherNetwork();
        testProofOtherNetwork();
        testVLNetworkFromLedger();
        testExpiry();
        testCallbackOnce();
        testCallbackResult();
        testPrepare();
    }
};

BEAST_DEFINE_TESTSUITE(Export, app, ripple);

}  // namespace test
}  // namespace ripple
