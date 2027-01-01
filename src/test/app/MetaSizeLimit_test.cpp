//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2024 XRPL Labs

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

// Transaction metadata by serialized size: what happens when it exceeds
// Serializer::kMaxValueOfLengthFor3ByteHeader. SetHook (10 hooks, every field
// at its maximum length) and hook state are used only because they make large
// metadata with few nodes. testWeakEntryLimit covers the other limit, the
// number of ledger entries (oversizeMetaDataCap).

#include <test/app/StateHook.h>
#include <test/jtx.h>
#include <test/jtx/WSClient.h>
#include <test/jtx/hook.h>
#include <xrpld/app/ledger/OpenLedger.h>
#include <xrpld/app/tx/apply.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/hook/Misc.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/digest.h>
#include <xrpl/protocol/jss.h>
#include <map>

namespace ripple {
namespace test {

class MetaSizeLimit_test : public beast::unit_test::suite
{
    // Expected number of affected nodes of one kind and the serialized size of
    // each, counted as the node appears inside sfAffectedNodes (its fields
    // plus the 1-byte field header and 1-byte end marker).
    struct Node
    {
        int count;
        std::size_t size;
    };
    using Nodes = std::map<std::string, Node>;

    static constexpr int chainLen = 10;

    // Largest number of max-size CREATE hooks next to chainLen - maxCreate
    // full INSTALL hooks in one SetHook: the hex tx blob (~71 KB per CREATE,
    // ~5.5 KB per full INSTALL, doubled as hex) must fit in
    // RPC::Tuning::maxRequestSize (1,000,000 bytes) so the tx is submittable.
    // 7 CREATE + 3 INSTALL is 513,536 bytes = 1,027,072 hex characters: too
    // big.
    static constexpr int maxCreate = 6;

    // HookDefinition: dominated by CreateCode (65,535 B + 3-byte VL) and 16
    // parameters (32 B name + 256 B value). Created nodes carry NewFields only
    // (HookApiVersion 0 is a default value and dropped); Deleted and Modified
    // carry FinalFields and PreviousFields.ReferenceCount (Deleted also has
    // PreviousTxnID/LgrSeq). All three are the analytic model plus one byte
    // for HookFeeV2: HookCost and HookCallbackCost (UINT64 with code >= 16,
    // 2+8 bytes each) take the place of Fee (1+8) and HookCallbackFee (2+8).
    static constexpr std::size_t defCreated = 70589;
    static constexpr std::size_t defDeleted = 70643;
    static constexpr std::size_t defModified = 70643;

    // Scenario A, ltHOOK node: CreatedNode, 6 CREATE + 4 full entries (model
    // 25,421; OwnerNode 0 is a default value and not in NewFields: -9).
    static constexpr std::size_t hookA = 25412;

    // AccountRoot: model 145 + 30 for AccountIndex (Final) and TouchCount
    // (Final and Previous), UINT64 fields with code >= 16, 2+8 bytes each.
    static constexpr std::size_t acctA = 175;

    // A: the account's owner directory root is created (Owner, RootIndex);
    // the model assumed a modified page (138).
    static constexpr std::size_t dirA = 95;

    // Total serialized metadata size of A: model 731,811 = -9 (ltHOOK) +
    // 30 (AccountRoot) - 43 (directory) + 10 (HookFeeV2, one byte for each of
    // the ten HookDefinitions).
    static constexpr std::size_t totalA = 731799;

    // Hand-assembled hook wasm of exactly maxHookWasmSize bytes; `id` is
    // stored in the (otherwise zero) data segment so every id hashes
    // differently. No custom sections are allowed, so the padding is a data
    // segment. Exports hook and cbak: (i32) -> i64, each `_g(1,1);
    // accept(0,0,0)`.
    static Blob
    wasm(std::uint32_t id)
    {
        Blob w{0x00, 'a', 's', 'm', 1, 0, 0, 0};
        auto leb = [&](Blob& out, std::size_t n) {
            do
            {
                std::uint8_t b = n & 0x7f;
                n >>= 7;
                out.push_back(n ? (b | 0x80) : b);
            } while (n);
        };
        auto section = [&](std::uint8_t sid, Blob const& body) {
            w.push_back(sid);
            leb(w, body.size());
            w.insert(w.end(), body.begin(), body.end());
        };
        // (i32,i32)->i32 for _g, (i32,i32,i64)->i64 for accept, (i32)->i64
        section(
            1,
            {3,
             0x60,
             2,
             0x7f,
             0x7f,
             1,
             0x7f,
             0x60,
             3,
             0x7f,
             0x7f,
             0x7e,
             1,
             0x7e,
             0x60,
             1,
             0x7f,
             1,
             0x7e});
        section(2, {2,   3,   'e', 'n', 'v', 2,   '_', 'g', 0,   0, 3, 'e',
                    'n', 'v', 6,   'a', 'c', 'c', 'e', 'p', 't', 0, 1});
        section(3, {2, 2, 2});
        section(5, {1, 0, 1});
        section(
            7, {2, 4, 'h', 'o', 'o', 'k', 0, 2, 4, 'c', 'b', 'a', 'k', 0, 3});
        Blob const body{
            0x00,
            0x41,
            1,
            0x41,
            1,
            0x10,
            0,
            0x1a,
            0x41,
            0,
            0x41,
            0,
            0x42,
            0,
            0x10,
            1,
            0x0b};
        Blob code{2};
        for (int i = 0; i < 2; ++i)
        {
            leb(code, body.size());
            code.insert(code.end(), body.begin(), body.end());
        }
        section(10, code);

        // data section: id, flags, `i32.const 0; end`, size (3-byte leb),
        // bytes; 3-byte section length. Pad to exactly maxHookWasmSize.
        std::size_t const n = hook::maxHookWasmSize() - w.size() - (1 + 3 + 8);
        Blob data{1, 0, 0x41, 0, 0x0b};
        leb(data, n);
        Blob bytes(n, 0);
        for (int i = 0; i < 4; ++i)
            bytes[i] = (id >> (8 * (3 - i))) & 0xff;
        data.insert(data.end(), bytes.begin(), bytes.end());
        section(11, data);
        return w;
    }

    // HookOn style value: all bits set (nothing fires) except bit `k`, and
    // bit ttHOOK_SET is kept clear (active high for SetHook) so no hook ever
    // fires on SetHook.
    static std::string
    hookOn(int k)
    {
        return to_string(~(UINT256_BIT[ttHOOK_SET] | UINT256_BIT[k]));
    }

    // variant 0 = values stored on the HookDefinition, variant 1 = per-account
    // overrides that differ from it in every overridable field.
    static void
    maxFields(Json::Value& jv, std::uint32_t id, int variant)
    {
        static std::vector<jtx::Account> const grantees = [] {
            std::vector<jtx::Account> v;
            for (int i = 0; i < 8; ++i)
                v.emplace_back("grantee" + std::to_string(i));
            return v;
        }();

        jv[jss::HookNamespace] =
            to_string(sha512Half(std::uint32_t{id}, std::uint32_t(variant)));
        jv[jss::HookOnIncoming] = hookOn(variant * 2);
        jv[jss::HookOnOutgoing] = hookOn(variant * 2 + 1);
        jv[jss::HookCanEmit] = hookOn(10 + variant);
        jv[jss::HookName] = strHex(std::string("0123456789abcdef"));
        jv[jss::HookParameters] = Json::arrayValue;
        for (int i = 0; i < 16; ++i)
        {
            auto& p = jv[jss::HookParameters][i][jss::HookParameter];
            p[jss::HookParameterName] = strHex(std::string(32, 'a' + i));
            p[jss::HookParameterValue] =
                strHex(std::string(256, 'A' + variant));
        }
        jv[jss::HookGrants] = Json::arrayValue;
        for (int i = 0; i < 8; ++i)
        {
            auto& g = jv[jss::HookGrants][i][jss::HookGrant];
            g[jss::HookHash] = to_string(sha512Half(std::uint32_t{id}, i));
            g[jss::Authorize] = grantees[i].human();
            g[jss::Flags] = 0;
        }
    }

    static Json::Value
    createHook(std::uint32_t id, std::uint32_t flags)
    {
        Json::Value jv;
        jv[jss::CreateCode] = strHex(wasm(id));
        jv[jss::HookApiVersion] = 0;
        jv[jss::Flags] = flags | hsfCOLLECT;
        maxFields(jv, id, 0);
        return jv;
    }

    static Json::Value
    installHook(std::uint32_t id, std::uint32_t flags)
    {
        Json::Value jv;
        auto const code = wasm(id);
        jv[jss::HookHash] = to_string(sha512Half_s(makeSlice(code)));
        jv[jss::Flags] = flags | hsfCOLLECT;
        maxFields(jv, id, 1);
        return jv;
    }

    // Hooks array: `pad` empty (NOOP) slots, then the given hooks.
    static Json::Value
    chain(
        jtx::Account const& acct,
        std::size_t pad,
        std::vector<Json::Value> hooks)
    {
        hooks.insert(hooks.begin(), pad, Json::Value{Json::objectValue});
        return jtx::sethook(acct, hooks);
    }

    // Create definitions ids [first, first + n) on `acct`, at most
    // maxCreate per transaction.
    void
    createIds(jtx::Env& env, jtx::Account const& acct, int first, int n)
    {
        using namespace jtx;
        for (int s = 0; s < n; s += maxCreate)
        {
            std::vector<Json::Value> hooks;
            for (int i = s; i < std::min(n, s + maxCreate); ++i)
                hooks.push_back(createHook(first + i, 0));
            env(chain(acct, s, hooks), fee(XRP(1000)));
            env.close();
        }
    }

    // Submit through the normal RPC path (this enforces the request size
    // limit), close the ledger and return the metadata from it.
    std::shared_ptr<STObject const>
    submit(jtx::Env& env, Json::Value const& jv, jtx::Account const& acct)
    {
        using namespace jtx;
        auto const jt = env.jt(jv, acct, fee(XRP(1000)));
        auto const id = jt.stx->getTransactionID();
        env(jt);
        BEAST_EXPECT(env.close());
        return env.closed()->txRead(id).second;
    }

    static std::size_t
    size(STObject const& o)
    {
        Serializer s;
        o.add(s);
        return s.size();
    }

    void
    check(
        std::shared_ptr<STObject const> const& meta,
        Nodes const& expected,
        std::size_t total)
    {
        BEAST_EXPECT(!meta->isFieldPresent(sfHookExecutions));
        std::map<std::string, int> counts;
        for (auto const& n : meta->getFieldArray(sfAffectedNodes))
        {
            auto const name = LedgerFormats::getInstance()
                                  .findByType(static_cast<LedgerEntryType>(
                                      n.getFieldU16(sfLedgerEntryType)))
                                  ->getName();
            auto const key = n.getFName().getName() + "/" + name;
            ++counts[key];
            auto const it = expected.find(key);
            if (BEAST_EXPECTS(it != expected.end(), key))
                BEAST_EXPECTS(
                    size(n) + 2 == it->second.size,
                    key + " " + std::to_string(size(n) + 2));
        }
        for (auto const& [key, node] : expected)
            BEAST_EXPECTS(counts[key] == node.count, key);
        BEAST_EXPECT(counts.size() == expected.size());
        BEAST_EXPECTS(size(*meta) == total, std::to_string(size(*meta)));
    }

    // Ten hooks: maxCreate x CREATE (ids createFirst..), the rest INSTALL of
    // existing definitions (ids installFirst..).
    Json::Value
    mixed(
        jtx::Account const& acct,
        int createFirst,
        int installFirst,
        std::uint32_t flags)
    {
        std::vector<Json::Value> hooks;
        for (int i = 0; i < maxCreate; ++i)
            hooks.push_back(createHook(createFirst + i, flags));
        for (int i = maxCreate; i < chainLen; ++i)
            hooks.push_back(installHook(installFirst + i - maxCreate, flags));
        return chain(acct, 0, hooks);
    }

    // alice holds 10 full entries on definitions 0..9 (ReferenceCount 1).
    void
    holdTen(jtx::Env& env, jtx::Account const& alice, jtx::Account const& bob)
    {
        using namespace jtx;
        env.fund(XRP(100000), alice, bob);
        env.close();
        createIds(env, bob, 0, chainLen);
        std::vector<Json::Value> hooks;
        for (int i = 0; i < chainLen; ++i)
            hooks.push_back(installHook(i, 0));
        env(chain(alice, 0, hooks), fee(XRP(1000)));
        env.close();
        env(sethook(bob, std::vector<Json::Value>(chainLen, hso_delete())),
            fee(XRP(1000)));
        env.close();
    }

    void
    testFresh()
    {
        testcase("A: fresh account, 6 x CREATE + 4 x INSTALL");
        using namespace jtx;
        Env env{*this, supported_amendments()};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(100000), alice, bob);
        env.close();
        createIds(env, bob, 100, chainLen - maxCreate);

        auto const meta = submit(env, mixed(alice, 0, 100, 0), alice);
        check(
            meta,
            {{"CreatedNode/HookDefinition", {6, defCreated}},
             {"ModifiedNode/HookDefinition", {4, defModified}},
             {"CreatedNode/Hook", {1, hookA}},
             {"CreatedNode/DirectoryNode", {1, dirA}},
             {"ModifiedNode/AccountRoot", {1, acctA}}},
            totalA);
    }

    // Replacing alice's 10 full entries is a transaction whose metadata does
    // not fit in a ledger: with `install` 10 x INSTALL (measured 1,522,743
    // bytes of metadata), otherwise 6 x CREATE + 4 x INSTALL (measured
    // 1,492,952), both over the VL limit (918,744). It only claims the fee
    // (tecOVERSIZE).
    void
    testOversize(bool install)
    {
        testcase(install ? "B': 10 x INSTALL" : "B: 6 CREATE + 4 INSTALL");
        using namespace jtx;
        Env env{*this, supported_amendments()};
        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        holdTen(env, alice, bob);
        env.fund(XRP(100000), carol);
        env.close();
        createIds(env, carol, install ? 100 : 300, install ? chainLen : 4);

        Json::Value jv;
        if (install)
        {
            std::vector<Json::Value> hooks;
            for (int i = 0; i < chainLen; ++i)
                hooks.push_back(installHook(100 + i, hsfOVERRIDE));
            jv = chain(alice, 0, hooks);
        }
        else
            jv = mixed(alice, 100, 300, hsfOVERRIDE);

        auto const acct = keylet::account(alice);
        auto const before = env.closed()->read(acct);
        auto const hookBefore = env.closed()->read(keylet::hook(alice));
        auto const defKeylet = [&](int id) {
            auto const code = wasm(id);
            return keylet::hookDefinition(sha512Half_s(makeSlice(code)));
        };
        auto refCount = [&](int id) {
            auto const sle = env.closed()->read(defKeylet(id));
            return sle ? sle->getFieldU64(sfReferenceCount) : 0;
        };

        auto const jt = env.jt(jv, alice, fee(XRP(1000)));
        auto const id = jt.stx->getTransactionID();
        env(jt);  // applies in the open ledger, which builds no metadata
        BEAST_EXPECT(env.close());

        auto const after = env.closed()->read(acct);
        auto const meta = env.closed()->txRead(id).second;
        // alice's chain is untouched
        BEAST_EXPECT(*env.closed()->read(keylet::hook(alice)) == *hookBefore);
        for (int i = 0; i < chainLen; ++i)
            BEAST_EXPECT(refCount(i) == 1);  // old definitions
        // new definitions: neither created (B) nor referenced again (B')
        for (int i = 100; i < 100 + chainLen; ++i)
            BEAST_EXPECT(refCount(i) == (install ? 1 : 0));
        for (int i = 300; i < 304; ++i)
            BEAST_EXPECT(refCount(i) == (install ? 0 : 1));

        BEAST_EXPECT(
            after->getFieldU32(sfSequence) ==
            before->getFieldU32(sfSequence) + 1);
        BEAST_EXPECT(
            after->getFieldAmount(sfBalance) ==
            before->getFieldAmount(sfBalance) - XRP(1000));
        if (BEAST_EXPECT(meta))
        {
            BEAST_EXPECT(
                meta->getFieldU8(sfTransactionResult) == TERtoInt(tecOVERSIZE));
            BEAST_EXPECT(!meta->getFieldArray(sfAffectedNodes).empty());
            BEAST_EXPECT(size(*meta) < 1000);
            BEAST_EXPECT(
                after->getFieldU32(sfOwnerCount) ==
                before->getFieldU32(sfOwnerCount));
        }
        BEAST_EXPECT(env.close());
    }

    static std::optional<uint256>
    findTx(jtx::Env& env, TxType tt)
    {
        for (auto const& [tx, meta] : env.closed()->txs)
            if (tx->getTxnType() == tt)
                return tx->getTransactionID();
        return std::nullopt;
    }

    // The 256 state entries the hook erases would make the metadata exceed
    // the VL limit: a weak hook on a ttCRON pseudo-transaction. A
    // pseudo-transaction has no account to claim a fee from. With
    // fixOversizeFeeClaim it is applied without the effects of its hooks.
    // Without, it is not applied at all: the cron stays as it was and is tried
    // again in every ledger.
    void
    testCronOversize(FeatureBitset features)
    {
        bool const fixed = features[fixOversizeFeeClaim];
        testcase(
            std::string("oversize ttCRON, ") + (fixed ? "with" : "without") +
            " fixOversizeFeeClaim");
        using namespace jtx;
        using namespace std::literals;
        Env env{*this, features};
        Account const alice{"alice"};
        env.fund(XRP(1000000), alice);
        env.close();
        BEAST_EXPECT(installStateHook(env, alice, ttCRON, true));

        auto const base =
            env.current()->parentCloseTime().time_since_epoch().count();
        env(cron::set(alice),
            cron::startTime(base + 100),
            cron::delay(100000),
            cron::repeat(1),
            fee(XRP(1)));
        env.close();
        auto const cronBefore =
            env.closed()->read(keylet::account(alice))->getFieldH256(sfCron);

        env.close(110s);
        int applied = 0;
        for (int i = 0; i < 3; ++i)
        {
            if (auto const id = findTx(env, ttCRON))
            {
                ++applied;
                auto const meta = env.closed()->txRead(*id).second;
                if (BEAST_EXPECT(meta))
                {
                    BEAST_EXPECT(
                        meta->getFieldU8(sfTransactionResult) ==
                        TERtoInt(tecOVERSIZE));
                    // the hook ran, its effects were dropped
                    BEAST_EXPECT(meta->isFieldPresent(sfHookExecutions));
                    BEAST_EXPECT(size(*meta) < 2000);
                }
            }
            auto const acct = env.closed()->read(keylet::account(alice));
            BEAST_EXPECT(acct->getFieldU32(sfHookStateCount) == 256);
            env.close();
        }

        // applied once, which moves the cron on to its next start time
        BEAST_EXPECT(applied == (fixed ? 1 : 0));
        auto const cronAfter =
            env.closed()->read(keylet::account(alice))->getFieldH256(sfCron);
        BEAST_EXPECT((cronAfter != cronBefore) == fixed);
        BEAST_EXPECT(
            env.closed()->exists(Keylet{ltCRON, cronBefore}) == !fixed);
        BEAST_EXPECT(env.closed()->exists(Keylet{ltCRON, cronAfter}));
    }

    // The same hook as a strong hook on the sender's Payment: tecOVERSIZE,
    // which only claims the fee. The transaction reaches the accounts stream,
    // the transactions stream and account_tx like any other.
    void
    testStrongOversize()
    {
        testcase("oversize strong hook");
        using namespace jtx;
        Env env{*this, supported_amendments()};
        Account const alice{"alice"}, bob{"bob"};
        env.fund(XRP(1000000), alice, bob);
        env.close();
        BEAST_EXPECT(installStateHook(env, alice, ttPAYMENT, false));

        auto const subscribe = [&](Json::Value const& request) {
            auto wsc = makeWSClient(env.app().config());
            BEAST_EXPECT(
                wsc->invoke("subscribe", request)[jss::status] == "success");
            return wsc;
        };
        Json::Value request;
        request[jss::accounts].append(alice.human());
        request[jss::accounts].append(bob.human());
        auto const wsAccounts = subscribe(request);
        request = Json::objectValue;
        request[jss::streams].append("transactions");
        auto const wsTransactions = subscribe(request);

        auto const before = env.closed()->read(keylet::account(alice));
        auto const bobBefore = env.closed()->read(keylet::account(bob));
        auto const jt = env.jt(pay(alice, bob, XRP(1)), fee(XRP(100)));
        auto const id = jt.stx->getTransactionID();
        env(jt);
        BEAST_EXPECT(env.close());

        auto const after = env.closed()->read(keylet::account(alice));
        // only the fee is claimed
        BEAST_EXPECT(after->getFieldU32(sfHookStateCount) == 256);
        BEAST_EXPECT(
            env.closed()
                ->read(keylet::account(bob))
                ->getFieldAmount(sfBalance) ==
            bobBefore->getFieldAmount(sfBalance));
        BEAST_EXPECT(
            after->getFieldU32(sfSequence) ==
            before->getFieldU32(sfSequence) + 1);
        BEAST_EXPECT(
            after->getFieldAmount(sfBalance) ==
            before->getFieldAmount(sfBalance) - XRP(100));
        if (auto const meta = env.closed()->txRead(id).second;
            BEAST_EXPECT(meta))
        {
            BEAST_EXPECT(
                meta->getFieldU8(sfTransactionResult) == TERtoInt(tecOVERSIZE));
            // the hook ran, its effects were dropped
            BEAST_EXPECT(meta->isFieldPresent(sfHookExecutions));
            BEAST_EXPECT(size(*meta) < 1000);
        }

        // A later transaction of alice marks the end of what the streams
        // have delivered for the Payment's ledger.
        auto const last = env.jt(noop(alice), fee(XRP(1)));
        env(last);
        BEAST_EXPECT(env.close());
        auto const is = [](uint256 const& txid) {
            return [hash = to_string(txid)](Json::Value const& jv) {
                return jv[jss::validated] == true &&
                    jv[jss::transaction][jss::hash] == hash;
            };
        };
        using namespace std::chrono_literals;
        auto const lastId = last.stx->getTransactionID();
        BEAST_EXPECT(wsAccounts->findMsg(5s, is(lastId)));
        BEAST_EXPECT(wsAccounts->findMsg(0ms, is(id)).has_value());
        BEAST_EXPECT(wsTransactions->findMsg(5s, is(id)));

        auto const inAccountTx = [&](Account const& account) {
            auto const txs = env.rpc(
                "account_tx", account.human())[jss::result][jss::transactions];
            for (auto const& tx : txs)
                if (tx[jss::tx][jss::hash] == to_string(id))
                    return true;
            return false;
        };
        BEAST_EXPECT(inAccountTx(alice));
        BEAST_EXPECT(!inAccountTx(bob));
    }

    // Transaction size by number of ledger entries (oversizeMetaDataCap): an
    // OfferCreate that is within the limit until the weak hook of the issuer
    // runs. The open ledger builds no metadata, so there the number of entries
    // is the only limit that applies.
    //
    // Entries changed by the OfferCreate:
    //   4 per maker (offer, account, trust line, owner directory)   4760
    //   order book directory pages, 2 x 19                            38
    //   taker's account and trust line                                 2
    //   taker's strong hook: 256 state entries, 8 directory pages    264
    // which is 5064. The issuer's weak hook adds 256 state entries, 8
    // directory pages and the issuer's account: 5329.
    void
    testWeakEntryLimit(FeatureBitset features)
    {
        bool const fixed = features[fixOversizeFeeClaim];
        testcase(
            std::string("entry limit exceeded by a weak hook, ") +
            (fixed ? "with" : "without") + " fixOversizeFeeClaim");
        using namespace jtx;
        Env env{*this, features};
        Account const gw{"gateway"}, taker{"taker"};
        auto const USD = gw["USD"];
        env.fund(XRP(1000000), gw, taker);
        env.close();
        env(trust(taker, USD(10000)));
        env.close();

        // Two qualities, each below the number of offers one step may consume.
        int const perQuality = 595;
        int const makers = 2 * perQuality;
        // Closing a ledger reorders its transactions and retries them only a
        // few times, so the trust lines go into earlier ledgers than the
        // payments and offers that need them. Otherwise some offers could be
        // unfunded in the closed ledger.
        for (int i = 0; i < makers; ++i)
        {
            Account const maker{"maker" + std::to_string(i)};
            env.fund(XRP(10000), maker);
            env(trust(maker, USD(10)));
            if (i % 50 == 49)
                env.close();
        }
        env.close();
        for (int i = 0; i < makers; ++i)
        {
            Account const maker{"maker" + std::to_string(i)};
            env(pay(gw, maker, USD(2)));
            env(offer(maker, XRP(i < perQuality ? 1 : 2), USD(1)));
            if (i % 50 == 49)
                env.close();
        }
        env.close();
        BEAST_EXPECT(installStateHook(env, taker, ttOFFER_CREATE, false));
        BEAST_EXPECT(installStateHook(env, gw, ttOFFER_CREATE, true));

        auto const stateCount = [&](Account const& acct) {
            return env.le(acct)->getFieldU32(sfHookStateCount);
        };
        auto const xrp = [&] {
            return env.le(taker)->getFieldAmount(sfBalance).xrp();
        };
        auto const xrpBefore = xrp();
        auto const seqBefore = env.seq(taker);
        auto const checkFeeClaim = [&] {
            BEAST_EXPECT(env.balance(taker, USD) == USD(0));
            BEAST_EXPECT(xrp() == xrpBefore - XRPAmount{100'000'000});
            BEAST_EXPECT(env.seq(taker) == seqBefore + 1);
            BEAST_EXPECT(stateCount(taker) == 256);
            BEAST_EXPECT(stateCount(gw) == 256);
        };

        auto const jt =
            env.jt(offer(taker, USD(makers), XRP(3 * makers)), fee(XRP(100)));

        // with tapFAIL_HARD a tec result is not applied at all
        {
            OpenView view{*env.current()};
            auto const txCount = view.txCount();
            auto const res = ripple::apply(
                env.app(), view, *jt.stx, tapFAIL_HARD, env.journal);
            BEAST_EXPECT(res.ter == tecOVERSIZE);
            BEAST_EXPECT(res.applied == !fixed);
            BEAST_EXPECT(view.txCount() == txCount + (fixed ? 0 : 1));
        }

        env(jt, ter(tecOVERSIZE));
        if (fixed)
            checkFeeClaim();
        else
        {
            BEAST_EXPECT(env.balance(taker, USD) == USD(makers));
            BEAST_EXPECT(stateCount(taker) == 0);
            BEAST_EXPECT(stateCount(gw) == 0);
        }

        // The closed ledger is a fee claim either way: with the amendment
        // because of the number of entries, without it because the metadata is
        // also over the VL limit.
        BEAST_EXPECT(env.close());
        checkFeeClaim();
        auto const meta =
            env.closed()->txRead(jt.stx->getTransactionID()).second;
        if (BEAST_EXPECT(meta))
            BEAST_EXPECT(
                meta->getFieldU8(sfTransactionResult) == TERtoInt(tecOVERSIZE));
    }

public:
    void
    run() override
    {
        testFresh();
        for (bool const install : {false, true})
            testOversize(install);
        testStrongOversize();
        auto const sa = jtx::supported_amendments();
        for (auto const& features : {sa - fixOversizeFeeClaim, sa})
        {
            testCronOversize(features);
            testWeakEntryLimit(features);
        }
    }
};

BEAST_DEFINE_TESTSUITE(MetaSizeLimit, app, ripple);

}  // namespace test
}  // namespace ripple
