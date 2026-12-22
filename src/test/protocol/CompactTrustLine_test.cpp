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

#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STCompactCurrency.h>
#include <xrpl/protocol/STInt640.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STParsedJSON.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TrustBalance.h>
#include <xrpl/protocol/jss.h>

#include <string>

namespace ripple {

/** The two forms of a RippleState (featureIntegerBalances): conversion from
    the legacy to the compact form, the accessors that read either, and the
    legacy presentation handed to JSON and to Hooks. */
struct CompactTrustLine_test : public beast::unit_test::suite
{
    AccountID const low{1};
    AccountID const high{2};
    Currency const usd = to_currency("USD");

    static Int640
    dec(std::string const& text)
    {
        auto const v = int640::fromDecimal(text);
        if (!v)
            Throw<std::runtime_error>("bad test value " + text);
        return *v;
    }

    static Blob
    bytes(STObject const& o)
    {
        Serializer s;
        o.add(s);
        return s.peekData();
    }

    // A line as the legacy code builds it: the low account holds 123.45
    // against a limit of 10^9, the high account is the issuer.
    std::shared_ptr<STLedgerEntry>
    makeLegacy(Currency const& currency, int lock = 0) const
    {
        auto sle =
            std::make_shared<STLedgerEntry>(keylet::line(low, high, currency));
        sle->setFieldU32(sfFlags, lsfLowReserve);
        sle->setFieldU64(sfLowNode, 0);
        sle->setFieldU64(sfHighNode, 0);
        sle->setFieldAmount(
            sfLowLimit, STAmount{Issue{currency, low}, 1'000'000'000});
        sle->setFieldAmount(sfHighLimit, STAmount{Issue{currency, high}});
        sle->setFieldAmount(
            sfBalance,
            STAmount{
                Issue{currency, noAccount()}, std::uint64_t{12345}, -2, false});
        sle->setFieldH256(sfPreviousTxnID, uint256{7});
        sle->setFieldU32(sfPreviousTxnLgrSeq, 100);
        if (lock != 0)
        {
            // Locked by the holder; the amount carries the real issuer.
            sle->setFieldAmount(
                sfLockedBalance,
                STAmount{
                    Issue{currency, lock > 0 ? high : low},
                    std::uint64_t{2345},
                    -2,
                    lock < 0});
            sle->setFieldU32(sfLockCount, 1);
        }
        return sle;
    }

    void
    testCurrency()
    {
        testcase("Compact currency");

        Currency other;
        BEAST_EXPECT(
            other.parseHex("0158415500000000C1F76FF6ECB0BAC600000000"));

        BEAST_EXPECT(STCompactCurrency::isShort(usd));
        BEAST_EXPECT(!STCompactCurrency::isShort(other));
        BEAST_EXPECT(!STCompactCurrency::isShort(Currency{}));
        BEAST_EXPECT(!STCompactCurrency::isShort(noCurrency()));

        auto const wire = [](Currency const& c) {
            Serializer s;
            STCompactCurrency{sfLineCurrency, c}.add(s);
            return s.peekData();
        };
        auto const unwire = [](Blob const& b) {
            SerialIter sit(makeSlice(b));
            STCompactCurrency const f{sit, sfLineCurrency};
            if (!sit.empty())
                Throw<std::runtime_error>("trailing bytes");
            return f.value();
        };
        auto const rejects = [&](Blob const& b) {
            try
            {
                unwire(b);
            }
            catch (std::exception const&)
            {
                return true;
            }
            return false;
        };

        BEAST_EXPECT(wire(usd) == Blob({0x03, 'U', 'S', 'D'}));
        BEAST_EXPECT(unwire(wire(usd)) == usd);
        BEAST_EXPECT(wire(other).size() == 21 && wire(other)[0] == 20);
        BEAST_EXPECT(unwire(wire(other)) == other);
        BEAST_EXPECT(unwire(wire(Currency{})) == Currency{});

        BEAST_EXPECT(rejects({}));
        BEAST_EXPECT(rejects({0x03, 'U', 'S'}));
        BEAST_EXPECT(rejects({0x03, 0, 0, 0}));
        BEAST_EXPECT(rejects({0x04, 'U', 'S', 'D', 'X'}));
        {
            // a standard code written out in full
            Blob b{20};
            b.insert(b.end(), usd.begin(), usd.end());
            BEAST_EXPECT(b.size() == 21);
            BEAST_EXPECT(rejects(b));
        }

        STCompactCurrency const f{sfLineCurrency, usd};
        BEAST_EXPECT(f.getSType() == STI_COMPACT_CURRENCY);
        BEAST_EXPECT(f.getJson(JsonOptions::none) == "USD");
        BEAST_EXPECT(
            STCompactCurrency(sfLineCurrency, other)
                .getJson(JsonOptions::none) ==
            "0158415500000000C1F76FF6ECB0BAC600000000");

        Json::Value jv;
        jv[sfLineCurrency.jsonName] = "USD";
        STParsedJSONObject parsed("test", jv);
        if (BEAST_EXPECT(parsed.object))
            BEAST_EXPECT((*parsed.object)[sfLineCurrency] == usd);
        jv[sfLineCurrency.jsonName] = 5;
        BEAST_EXPECT(!STParsedJSONObject("test", jv).object);
    }

    void
    testConversion()
    {
        testcase("Conversion");

        auto const legacy = makeLegacy(usd);
        auto const sle = makeLegacy(usd);
        BEAST_EXPECT(!isCompactTrustLine(*sle));
        BEAST_EXPECT(bytes(*sle).size() == 211);

        compactTrustLine(*sle);
        BEAST_EXPECT(isCompactTrustLine(*sle));
        for (auto const* gone :
             {&sfBalance, &sfLowLimit, &sfHighLimit, &sfLockedBalance})
            BEAST_EXPECT(!sle->isFieldPresent(*gone));
        BEAST_EXPECT(!sle->isFieldPresent(sfLowNode));
        BEAST_EXPECT(!sle->isFieldPresent(sfHighNode));
        BEAST_EXPECT(sle->getFieldU64(sfLowNode) == 0);
        BEAST_EXPECT(sle->getAccountID(sfLowAccount) == low);
        BEAST_EXPECT(sle->getAccountID(sfHighAccount) == high);
        BEAST_EXPECT((*sle)[sfLineCurrency] == usd);
        BEAST_EXPECT((*sle)[sfBalanceInt] == dec("123.45"));
        BEAST_EXPECT((*sle)[sfLowLimitInt] == dec("1000000000"));
        BEAST_EXPECT((*sle)[sfHighLimitInt] == Int640{0});

        // 211 bytes of legacy line:
        //    3 type, 5 flags, 33 + 5 threading, unchanged
        //    6 balance, 5 + 3 limits, 23 + 23 accounts, 6 currency
        BEAST_EXPECT(bytes(*sle).size() == 112);

        // Converting again changes nothing.
        {
            auto const once = bytes(*sle);
            compactTrustLine(*sle);
            BEAST_EXPECT(bytes(*sle) == once);
        }

        // Every accessor answers as it does for the legacy line.
        auto const same = [this](STObject const& a, STObject const& b) {
            BEAST_EXPECT(trustLowAccount(a) == trustLowAccount(b));
            BEAST_EXPECT(trustHighAccount(a) == trustHighAccount(b));
            BEAST_EXPECT(trustCurrency(a) == trustCurrency(b));
            BEAST_EXPECT(trustBalanceExact(a) == trustBalanceExact(b));
            for (auto const& [x, y] :
                 {std::pair{trustBalance(a), trustBalance(b)},
                  std::pair{trustLowLimit(a), trustLowLimit(b)},
                  std::pair{trustHighLimit(a), trustHighLimit(b)}})
            {
                BEAST_EXPECT(x == y);
                BEAST_EXPECT(x.issue() == y.issue());
            }
            auto const la = trustLockedBalance(a);
            auto const lb = trustLockedBalance(b);
            BEAST_EXPECT(la.has_value() == lb.has_value());
            if (la && lb)
            {
                BEAST_EXPECT(*la == *lb);
                BEAST_EXPECT(la->issue() == lb->issue());
            }
        };
        same(*sle, *legacy);
        BEAST_EXPECT(trustLowAccount(*sle) == low);
        BEAST_EXPECT(trustLowLimit(*sle).getIssuer() == low);
        BEAST_EXPECT(trustHighLimit(*sle).getIssuer() == high);
        BEAST_EXPECT(trustBalance(*sle).getIssuer() == noAccount());

        // It survives the wire, template check included.
        {
            auto const b = bytes(*sle);
            SerialIter sit(makeSlice(b));
            auto const back = std::make_shared<STLedgerEntry>(sit, sle->key());
            BEAST_EXPECT(back->getType() == ltRIPPLE_STATE);
            same(*back, *legacy);
            BEAST_EXPECT(bytes(*back) == b);

            // What a Hook is given is the legacy line, byte for byte.
            auto const hook = legacyTrustLine(back);
            BEAST_EXPECT(hook != back);
            BEAST_EXPECT(bytes(*hook) == bytes(*legacy));
            // and the ledger's own copy is untouched
            BEAST_EXPECT(isCompactTrustLine(*back));
        }
        BEAST_EXPECT(legacyTrustLine(legacy) == legacy);

        // JSON states the compact fields and the legacy ones.
        {
            auto const jv = sle->getJson(JsonOptions::none);
            BEAST_EXPECT(jv[sfBalanceInt.jsonName] == "123.45");
            BEAST_EXPECT(jv[sfLowLimitInt.jsonName] == "1000000000");
            BEAST_EXPECT(jv[sfHighLimitInt.jsonName] == "0");
            BEAST_EXPECT(jv[sfLineCurrency.jsonName] == "USD");
            BEAST_EXPECT(jv[sfLowAccount.jsonName] == to_string(low));
            BEAST_EXPECT(jv[sfHighAccount.jsonName] == to_string(high));

            auto const was = legacy->getJson(JsonOptions::none);
            for (auto const* f : std::initializer_list<SField const*>{
                     &sfBalance,
                     &sfLowLimit,
                     &sfHighLimit,
                     &sfLowNode,
                     &sfHighNode})
                BEAST_EXPECTS(
                    jv[f->jsonName] == was[f->jsonName], f->getName());
            BEAST_EXPECT(!was.isMember(sfBalanceInt.jsonName));
        }

        // A directory hint that is not zero is kept.
        {
            auto const l = makeLegacy(usd);
            l->setFieldU64(sfHighNode, 5);
            auto const c = std::make_shared<STLedgerEntry>(*l);
            compactTrustLine(*c);
            BEAST_EXPECT(!c->isFieldPresent(sfLowNode));
            BEAST_EXPECT(c->getFieldU64(sfHighNode) == 5);
            BEAST_EXPECT(bytes(*legacyTrustLine(c)) == bytes(*l));
        }

        // A non-standard currency costs its twenty bytes once.
        {
            Currency other;
            BEAST_EXPECT(
                other.parseHex("0158415500000000C1F76FF6ECB0BAC600000000"));
            auto const l = makeLegacy(other);
            auto const c = std::make_shared<STLedgerEntry>(*l);
            compactTrustLine(*c);
            BEAST_EXPECT(bytes(*c).size() == 112 + 17);
            same(*c, *l);
            BEAST_EXPECT(bytes(*legacyTrustLine(c)) == bytes(*l));
        }

        // Locked balances, whichever side holds.
        for (int lock : {1, -1})
        {
            auto const l = makeLegacy(usd, lock);
            auto const c = std::make_shared<STLedgerEntry>(*l);
            compactTrustLine(*c);
            BEAST_EXPECT(!c->isFieldPresent(sfLockedBalance));
            BEAST_EXPECT((*c)[sfLockedBalanceInt] == dec("23.45") * lock);
            same(*c, *l);
            BEAST_EXPECT(
                trustLockedBalance(*c)->getIssuer() == (lock > 0 ? high : low));
            // 50 + 5 bytes of lock in the legacy line; 6 + 5 here
            BEAST_EXPECT(bytes(*l).size() - bytes(*c).size() == 99 + 44);
            BEAST_EXPECT(bytes(*legacyTrustLine(c)) == bytes(*l));

            auto const jv = c->getJson(JsonOptions::none);
            BEAST_EXPECT(
                jv[sfLockedBalance.jsonName] ==
                l->getJson(JsonOptions::none)[sfLockedBalance.jsonName]);
        }

        // A line whose limits do not say whose line it is does not convert.
        auto const throws = [this](STLedgerEntry& bad) {
            try
            {
                compactTrustLine(bad);
                fail("converted a malformed line");
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
            BEAST_EXPECT(!isCompactTrustLine(bad));
        };
        {
            auto const bad = makeLegacy(usd);
            bad->setFieldAmount(
                sfHighLimit, STAmount{Issue{usd, AccountID{3}}});
            throws(*bad);
        }
        {
            auto const bad = makeLegacy(usd);
            bad->setFieldAmount(
                sfHighLimit, STAmount{Issue{to_currency("EUR"), high}});
            throws(*bad);
        }
        {
            auto const bad = makeLegacy(usd);
            bad->setFieldAmount(sfLowLimit, STAmount{Issue{usd, high}});
            bad->setFieldAmount(sfHighLimit, STAmount{Issue{usd, low}});
            throws(*bad);
        }
    }

    void
    testWrites()
    {
        testcase("Writes");

        // Writing an exact balance converts the whole line.
        {
            auto const sle = makeLegacy(usd, 1);
            Int640 const exact = dec("-1000000.000000000001");
            setTrustBalance(*sle, exact);
            BEAST_EXPECT(isCompactTrustLine(*sle));
            BEAST_EXPECT(trustBalanceExact(*sle) == exact);
            BEAST_EXPECT(
                trustBalance(*sle) ==
                (STAmount{
                    Issue{usd, noAccount()}, std::uint64_t{1000000}, 0, true}));
            BEAST_EXPECT(trustLowLimit(*sle).getIssuer() == low);
            BEAST_EXPECT(trustLockedBalance(*sle).has_value());
            BEAST_EXPECT(
                sle->getJson(
                    JsonOptions::none)[sfBalance.jsonName][jss::value] ==
                "-1000000");
        }

        // Limits and locked balances are written in the form the line has.
        for (bool const compact : {false, true})
        {
            auto const sle = makeLegacy(usd);
            if (compact)
                compactTrustLine(*sle);

            STAmount const limit{Issue{usd, high}, 250};
            setTrustLimit(*sle, true, limit);
            BEAST_EXPECT(isCompactTrustLine(*sle) == compact);
            BEAST_EXPECT(trustHighLimit(*sle) == limit);
            BEAST_EXPECT(trustHighLimit(*sle).getIssuer() == high);
            BEAST_EXPECT(sle->isFieldPresent(sfHighLimit) == !compact);
            BEAST_EXPECT(
                trustLowLimit(*sle) ==
                (STAmount{Issue{usd, low}, 1'000'000'000}));

            BEAST_EXPECT(!trustLockedBalance(*sle));
            STAmount const locked{Issue{usd, high}, 7};
            setTrustLockedBalance(*sle, locked);
            BEAST_EXPECT(isCompactTrustLine(*sle) == compact);
            BEAST_EXPECT(trustLockedBalance(*sle) == locked);
            BEAST_EXPECT(sle->isFieldPresent(sfLockedBalance) == !compact);
            BEAST_EXPECT(sle->isFieldPresent(sfLockedBalanceInt) == compact);
            clearTrustLockedBalance(*sle);
            BEAST_EXPECT(!trustLockedBalance(*sle));
        }

        // Change signs come from the exact balances.
        {
            auto const a = makeLegacy(usd);
            auto const b = makeLegacy(usd);
            auto const l = makeLegacy(usd);
            compactTrustLine(*a);
            setTrustBalance(*b, Int640(dec("123.45") + 1));  // one quantum
            BEAST_EXPECT(trustBalance(*a) == trustBalance(*b));
            BEAST_EXPECT(trustBalanceDeltaSign(a.get(), b.get()) == 1);
            BEAST_EXPECT(trustBalanceDeltaSign(b.get(), a.get()) == -1);
            BEAST_EXPECT(trustBalanceDeltaSign(a.get(), a.get()) == 0);
            BEAST_EXPECT(trustBalanceDeltaSign(nullptr, a.get()) == 1);
            BEAST_EXPECT(trustBalanceDeltaSign(a.get(), nullptr) == -1);
            BEAST_EXPECT(trustBalanceDeltaSign(l.get(), b.get()) == 1);
            BEAST_EXPECT(trustBalanceDeltaSign(l.get(), a.get()) == 0);
            BEAST_EXPECT(trustBalanceDeltaSign(l.get(), l.get()) == 0);
            BEAST_EXPECT(trustBalanceDeltaSign(nullptr, l.get()) == 1);
            BEAST_EXPECT(trustBalanceDelta(*l, *l) == beast::zero);

            setTrustBalance(*b, dec("123.450000000001"));
            BEAST_EXPECT(
                trustBalanceDelta(*l, *b) ==
                (STAmount{
                    Issue{usd, noAccount()}, std::uint64_t{1}, -12, false}));
        }
    }

    // The fields of a ledger entry as a metadata fragment reports them.
    static STObject
    fragment(SField const& name, STObject const& from, bool created = false)
    {
        STObject out(name);
        for (auto const& field : from)
        {
            if (field.getSType() == STI_NOTPRESENT ||
                field.getFName() == sfLedgerEntryType)
                continue;
            if (created && field.isDefault())
                continue;
            out.emplace_back(field);
        }
        return out;
    }

    void
    testMeta()
    {
        testcase("Metadata");

        auto const before = makeLegacy(usd);
        auto const converted = makeLegacy(usd);
        setTrustBalance(*converted, dec("124.45"));
        auto const later = std::make_shared<STLedgerEntry>(*converted);
        setTrustBalance(*later, dec("124.450000000000000001"));

        STObject meta(sfTransactionMetaData);
        {
            STArray nodes(sfAffectedNodes);

            // [0] A line this transaction converted: every legacy field is
            // "previous", because the fields themselves went away.
            {
                STObject node(sfModifiedNode);
                node.setFieldU16(sfLedgerEntryType, ltRIPPLE_STATE);
                STObject prev(sfPreviousFields);
                for (auto const* f : std::initializer_list<SField const*>{
                         &sfBalance,
                         &sfLowLimit,
                         &sfHighLimit,
                         &sfLowNode,
                         &sfHighNode})
                    prev.emplace_back(before->peekAtField(*f));
                node.emplace_back(std::move(prev));
                node.emplace_back(fragment(sfFinalFields, *converted));
                nodes.push_back(std::move(node));
            }
            // [1] A compact line whose balance moved below the 16th digit.
            {
                STObject node(sfModifiedNode);
                node.setFieldU16(sfLedgerEntryType, ltRIPPLE_STATE);
                STObject prev(sfPreviousFields);
                prev.emplace_back(converted->peekAtField(sfBalanceInt));
                node.emplace_back(std::move(prev));
                node.emplace_back(fragment(sfFinalFields, *later));
                nodes.push_back(std::move(node));
            }
            // [2] A line created compact with nothing on it but a limit:
            // the zero balance and zero limit are defaults and unreported.
            {
                auto const fresh = makeLegacy(usd);
                fresh->setFieldAmount(
                    sfBalance, STAmount{Issue{usd, noAccount()}});
                compactTrustLine(*fresh);
                STObject node(sfCreatedNode);
                node.setFieldU16(sfLedgerEntryType, ltRIPPLE_STATE);
                auto created = fragment(sfNewFields, *fresh, true);
                BEAST_EXPECT(!created.isFieldPresent(sfBalanceInt));
                BEAST_EXPECT(!created.isFieldPresent(sfHighLimitInt));
                node.emplace_back(std::move(created));
                nodes.push_back(std::move(node));
            }
            // [3] Something that is not a trust line.
            {
                STObject node(sfModifiedNode);
                node.setFieldU16(sfLedgerEntryType, ltACCOUNT_ROOT);
                STObject fin(sfFinalFields);
                fin.setFieldAmount(sfBalance, STAmount{XRPAmount{10}});
                node.emplace_back(std::move(fin));
                nodes.push_back(std::move(node));
            }
            meta.setFieldArray(sfAffectedNodes, nodes);
        }
        auto const untouched = bytes(meta);

        static SField const* const compactFields[] = {
            &sfBalanceInt,
            &sfLowLimitInt,
            &sfHighLimitInt,
            &sfLowAccount,
            &sfHighAccount,
            &sfLineCurrency};
        auto const part = [](STObject const& node,
                             SField const& f) -> STObject const& {
            return node.peekAtField(f).downcast<STObject>();
        };
        STAmount const lowLimit{Issue{usd, low}, 1'000'000'000};
        STAmount const highLimit{Issue{usd, high}};
        STAmount const zero{Issue{usd, noAccount()}};
        STAmount const b12345{
            Issue{usd, noAccount()}, std::uint64_t{12345}, -2, false};
        STAmount const b12445{
            Issue{usd, noAccount()}, std::uint64_t{12445}, -2, false};

        for (auto mode : {LegacyView::augment, LegacyView::replace})
        {
            bool const replace = mode == LegacyView::replace;
            auto const out = withLegacyTrustLines(meta, mode);
            auto const& nodes = out.getFieldArray(sfAffectedNodes);
            if (!BEAST_EXPECT(nodes.size() == 4))
                continue;

            // Every trust line fragment that reports a compact field
            // reports its legacy counterpart, and in the Hook view only
            // that.
            for (std::size_t i = 0; i < 3; ++i)
            {
                for (auto const* f :
                     {&sfFinalFields, &sfNewFields, &sfPreviousFields})
                {
                    if (!nodes[i].isFieldPresent(*f))
                        continue;
                    for (auto const* c : compactFields)
                        BEAST_EXPECT(
                            !replace || !part(nodes[i], *f).isFieldPresent(*c));
                }
            }

            // [0] conversion
            {
                auto const& fin = part(nodes[0], sfFinalFields);
                auto const& prev = part(nodes[0], sfPreviousFields);
                BEAST_EXPECT(fin.getFieldAmount(sfBalance) == b12445);
                BEAST_EXPECT(fin.getFieldAmount(sfLowLimit) == lowLimit);
                BEAST_EXPECT(fin.getFieldAmount(sfLowLimit).getIssuer() == low);
                BEAST_EXPECT(fin.getFieldAmount(sfHighLimit) == highLimit);
                BEAST_EXPECT(
                    fin.getFieldAmount(sfHighLimit).getIssuer() == high);
                BEAST_EXPECT(fin.isFieldPresent(sfBalanceInt) == !replace);
                BEAST_EXPECT(fin.isFieldPresent(sfLowNode) == replace);

                // Only the balance really changed.
                BEAST_EXPECT(prev.getFieldAmount(sfBalance) == b12345);
                BEAST_EXPECT(prev.isFieldPresent(sfLowLimit) == !replace);
                BEAST_EXPECT(prev.isFieldPresent(sfHighLimit) == !replace);
                BEAST_EXPECT(prev.isFieldPresent(sfLowNode) == !replace);
            }
            // [1] already compact
            {
                auto const& fin = part(nodes[1], sfFinalFields);
                auto const& prev = part(nodes[1], sfPreviousFields);
                BEAST_EXPECT(fin.getFieldAmount(sfBalance) == b12445);
                BEAST_EXPECT(fin.getFieldAmount(sfLowLimit) == lowLimit);
                // Below the sixteenth digit: a legacy reader sees no change,
                // and the Hook view says so.
                BEAST_EXPECT(prev.isFieldPresent(sfBalance) == !replace);
                BEAST_EXPECT(prev.isFieldPresent(sfBalanceInt) == !replace);
                if (!replace)
                    BEAST_EXPECT(prev.getFieldAmount(sfBalance) == b12445);
            }
            // [2] created
            {
                auto const& created = part(nodes[2], sfNewFields);
                BEAST_EXPECT(created.isFieldPresent(sfBalance));
                BEAST_EXPECT(created.getFieldAmount(sfBalance) == zero);
                BEAST_EXPECT(created.getFieldAmount(sfLowLimit) == lowLimit);
                BEAST_EXPECT(created.isFieldPresent(sfHighLimit));
                BEAST_EXPECT(created.getFieldAmount(sfHighLimit) == highLimit);
                BEAST_EXPECT(
                    created.getFieldAmount(sfHighLimit).getIssuer() == high);
            }
            // [3] not a trust line
            BEAST_EXPECT(part(nodes[3], sfFinalFields)
                             .getFieldAmount(sfBalance)
                             .native());

            // the result still serializes
            BEAST_EXPECT(!bytes(out).empty());
        }

        // The input is left alone.
        BEAST_EXPECT(bytes(meta) == untouched);
    }

    void
    run() override
    {
        testCurrency();
        testConversion();
        testWrites();
        testMeta();
    }
};

BEAST_DEFINE_TESTSUITE(CompactTrustLine, protocol, ripple);

}  // namespace ripple
