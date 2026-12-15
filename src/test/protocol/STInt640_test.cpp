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
#include <xrpl/protocol/STInt640.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STParsedJSON.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TrustBalance.h>
#include <xrpl/protocol/jss.h>

#include <initializer_list>
#include <string>

namespace ripple {

struct STInt640_test : public beast::unit_test::suite
{
    static Issue
    usd()
    {
        return Issue{to_currency("USD"), noAccount()};
    }

    static STAmount
    amt(std::uint64_t mantissa, int exponent, bool negative = false)
    {
        return STAmount{usd(), mantissa, exponent, negative};
    }

    static Int640
    dec(std::string const& text)
    {
        auto const v = int640::fromDecimal(text);
        if (!v)
            Throw<std::runtime_error>("bad test value " + text);
        return *v;
    }

    static Blob
    wire(Int640 const& v)
    {
        Serializer s;
        int640::serialize(v, s);
        return s.peekData();
    }

    static Int640
    unwire(Blob const& b)
    {
        SerialIter sit(makeSlice(b));
        Int640 const v = int640::deserialize(sit);
        if (!sit.empty())
            Throw<std::runtime_error>("trailing bytes");
        return v;
    }

    bool
    rejects(Blob const& b)
    {
        try
        {
            unwire(b);
        }
        catch (std::exception const&)
        {
            return true;
        }
        return false;
    }

    void
    testRange()
    {
        testcase("Range");

        BEAST_EXPECT(int640::pow10(0) == 1);
        BEAST_EXPECT(int640::pow10(3) == 1000);
        BEAST_EXPECT(int640::decimalDigits(int640::pow10(192)) == 193);
        BEAST_EXPECT(int640::decimalDigits(int640::pow10(192) - 1) == 192);
        for (unsigned n = 0; n < 192; ++n)
        {
            BEAST_EXPECT(int640::decimalDigits(int640::pow10(n)) == n + 1);
            if (n > 0)
                BEAST_EXPECT(int640::decimalDigits(int640::pow10(n) - 1) == n);
        }

        // The domain is exactly the legacy domain.
        auto const largest = amt(STAmount::cMaxValue, STAmount::cMaxOffset);
        auto const smallest = amt(STAmount::cMinValue, STAmount::cMinOffset);
        BEAST_EXPECT(int640::fromAmount(largest) == int640::maxMagnitude());
        BEAST_EXPECT(int640::fromAmount(smallest) == int640::minVisible());
        BEAST_EXPECT(int640::inRange(int640::maxMagnitude()));
        BEAST_EXPECT(int640::inRange(Int640(-int640::maxMagnitude())));
        BEAST_EXPECT(!int640::inRange(int640::maxMagnitude() + 1));

        // ... and it fits in 640 bits with room for the sign and a carry.
        BEAST_EXPECT(boost::multiprecision::msb(int640::maxMagnitude()) < 638);
        Int640 const twice = int640::maxMagnitude() + int640::maxMagnitude();
        BEAST_EXPECT(twice > int640::maxMagnitude());
    }

    void
    testWire()
    {
        testcase("Wire format");

        BEAST_EXPECT(wire(Int640{0}) == Blob({0x00}));
        // 123.45 tokens is 12345 * 10^94 quanta
        BEAST_EXPECT(wire(dec("123.45")) == Blob({0x02, 94, 0x30, 0x39}));
        BEAST_EXPECT(wire(dec("-1")) == Blob({0x81, 96, 0x01}));
        BEAST_EXPECT(wire(Int640{1}) == Blob({0x01, 0, 0x01}));
        BEAST_EXPECT(wire(Int640{-255}) == Blob({0x81, 0, 0xFF}));
        BEAST_EXPECT(wire(Int640{256}) == Blob({0x02, 0, 0x01, 0x00}));
        BEAST_EXPECT(wire(Int640{1000}) == Blob({0x01, 3, 0x01}));
        BEAST_EXPECT(
            wire(int640::maxMagnitude()) ==
            Blob({0x07, 176, 0x23, 0x86, 0xF2, 0x6F, 0xC0, 0xFF, 0xFF}));

        // The widest mantissa there is: 192 digits, none of them a
        // trailing zero.
        {
            Int640 const widest = int640::maxMagnitude() - 1;
            auto const b = wire(widest);
            BEAST_EXPECT(b.size() == int640::maxSerializedBytes);
            BEAST_EXPECT(b[0] == 80 && b[1] == 0);
            BEAST_EXPECT(unwire(b) == widest);
            BEAST_EXPECT(unwire(wire(Int640(-widest))) == -widest);
        }

        // Round trips.
        for (char const* text :
             {"0",
              "1",
              "-1",
              "0.1",
              "1000000.000000000001",
              "-99999999999999990000000000000000000000000000000000",
              "0.000000000000000000000000000000000000000000000000000000000000"
              "000000000000000000000000000000000001",
              "123456789012345678901234567890.123456789012345678901234567890",
              "9999999999999999e80",
              "1e-81",
              "1e-96"})
        {
            Int640 const v = dec(text);
            BEAST_EXPECT(unwire(wire(v)) == v);
            BEAST_EXPECT(unwire(wire(Int640(-v))) == -v);
        }
        for (unsigned n = 0; n <= 192; ++n)
        {
            for (int k : {1, 7, 9999})
            {
                // stay inside 640 bits, then inside the legal range
                if (n + std::to_string(k).size() > int640::maxZeros)
                    continue;
                Int640 const v = int640::pow10(n) * k;
                if (!int640::inRange(v))
                    continue;
                auto const b = wire(v);
                BEAST_EXPECT(unwire(b) == v);
                // every trailing zero is stripped
                BEAST_EXPECT(b[1] == n);
            }
        }

        // Each value has one encoding only; everything else is refused.
        BEAST_EXPECT(rejects({}));
        BEAST_EXPECT(rejects({0x80}));                 // negative zero
        BEAST_EXPECT(rejects({0x01}));                 // truncated
        BEAST_EXPECT(rejects({0x01, 0}));              // truncated
        BEAST_EXPECT(rejects({0x02, 0, 0x01}));        // truncated
        BEAST_EXPECT(rejects({0x01, 0, 0x00}));        // zero mantissa
        BEAST_EXPECT(rejects({0x02, 0, 0x00, 0x01}));  // leading zero byte
        BEAST_EXPECT(rejects({0x01, 0, 0x0A}));        // 10: zero not stripped
        BEAST_EXPECT(rejects({0x01, 2, 0x64}));        // 100 * 10^2
        BEAST_EXPECT(rejects({0x01, 193, 0x01}));      // too many zeros
        BEAST_EXPECT(rejects({0x01, 192, 0x01}));      // 10^192: out of range
        BEAST_EXPECT(
            rejects({0x07, 177, 0x23, 0x86, 0xF2, 0x6F, 0xC0, 0xFF, 0xFF}));
        {
            // 81 mantissa bytes
            Blob b(83, 0x01);
            b[0] = 81;
            b[1] = 0;
            BEAST_EXPECT(rejects(b));
        }
        {
            // one quantum more than the largest legal value
            Int640 const over = int640::maxMagnitude() + 1;
            Blob b(2);
            boost::multiprecision::export_bits(over, std::back_inserter(b), 8);
            b[0] = static_cast<std::uint8_t>(b.size() - 2);
            b[1] = 0;
            BEAST_EXPECT(b.size() == 82);
            BEAST_EXPECT(rejects(b));
        }
        try
        {
            wire(int640::maxMagnitude() + 1);
            fail("serialized an out of range value");
        }
        catch (std::runtime_error const&)
        {
            pass();
        }
    }

    void
    testText()
    {
        testcase("Decimal text");

        auto const check = [this](char const* in, char const* out) {
            auto const v = int640::fromDecimal(in);
            if (BEAST_EXPECT(v))
                BEAST_EXPECTS(int640::toDecimal(*v) == out, in);
        };
        check("0", "0");
        check("-0", "0");
        check("0.000", "0");
        check("1", "1");
        check("-1", "-1");
        check("001.500", "1.5");
        check(".5", "0.5");
        check("5.", "5");
        check("1e3", "1000");
        check("1E+3", "1000");
        check("12.5e-1", "1.25");
        check("1000000.000000000001", "1000000.000000000001");
        check("1e-96", std::string("0." + std::string(95, '0') + "1").c_str());
        check(
            "9999999999999999e80",
            std::string("9999999999999999" + std::string(80, '0')).c_str());
        check("10e-97", std::string("0." + std::string(95, '0') + "1").c_str());

        for (char const* bad :
             {"",
              "-",
              ".",
              "+1",
              "1e",
              "1e+",
              "1x",
              "1.2.3",
              " 1",
              "1 ",
              "0x10",
              "1e-97",                 // finer than a quantum
              "1e96",                  // out of range
              "10000000000000000e80",  // just out of range
              "1e99999"})
            BEAST_EXPECTS(!int640::fromDecimal(bad), bad);
    }

    void
    testAmounts()
    {
        testcase("Legacy amounts");

        // Legacy -> integer -> legacy is the identity on legacy amounts.
        for (int e = STAmount::cMinOffset; e <= STAmount::cMaxOffset; ++e)
        {
            for (std::uint64_t m :
                 {STAmount::cMinValue,
                  std::uint64_t{1234567890123456},
                  STAmount::cMaxValue})
            {
                for (bool negative : {false, true})
                {
                    auto const a = amt(m, e, negative);
                    Int640 const v = int640::fromAmount(a);
                    BEAST_EXPECT(int640::inRange(v));
                    BEAST_EXPECT(int640::isExact16(v));
                    BEAST_EXPECT(int640::toAmount(v, usd()) == a);
                    BEAST_EXPECT((v < 0) == negative);
                }
            }
        }
        BEAST_EXPECT(int640::fromAmount(STAmount{usd()}) == 0);
        BEAST_EXPECT(int640::toAmount(Int640{0}, usd()) == STAmount{usd()});
        BEAST_EXPECT(
            int640::toDecimal(int640::fromAmount(amt(12345, -2))) == "123.45");

        // Wider values truncate toward zero, whatever the sign.
        {
            Int640 const v = dec("1000000.000000000001");
            BEAST_EXPECT(!int640::isExact16(v));
            BEAST_EXPECT(int640::toAmount(v, usd()) == amt(1000000, 0));
            BEAST_EXPECT(
                int640::toAmount(Int640(-v), usd()) == amt(1000000, 0, true));
        }
        {
            Int640 const v = dec("1.9999999999999999999");
            BEAST_EXPECT(
                int640::toAmount(v, usd()) == amt(1999999999999999, -15));
            BEAST_EXPECT(
                int640::toAmount(Int640(-v), usd()) ==
                amt(1999999999999999, -15, true));
        }

        // Anything below the smallest legacy amount has no legacy view.
        {
            Int640 const v = int640::minVisible() - 1;
            BEAST_EXPECT(!int640::isExact16(v));
            BEAST_EXPECT(int640::toAmount(v, usd()) == beast::zero);
            BEAST_EXPECT(
                int640::toAmount(int640::minVisible(), usd()) ==
                amt(STAmount::cMinValue, STAmount::cMinOffset));
        }

        try
        {
            int640::fromAmount(STAmount{XRPAmount{1}});
            fail("converted a native amount");
        }
        catch (std::logic_error const&)
        {
            pass();
        }
    }

    void
    testBalanceRules()
    {
        testcase("Balance arithmetic");

        // Exact where the legacy arithmetic rounds.
        {
            Int640 b = creditTrustBalance(Int640{0}, amt(1000000, 0));
            b = creditTrustBalance(b, amt(1, -12));
            BEAST_EXPECT(int640::toDecimal(b) == "1000000.000000000001");
            BEAST_EXPECT(
                (amt(1000000, 0) + amt(1, -12)) != int640::toAmount(b, usd()) ||
                int640::toAmount(b, usd()) == amt(1000000, 0));

            b = debitTrustBalance(b, amt(1, 0));
            BEAST_EXPECT(int640::toDecimal(b) == "999999.000000000001");
            b = debitTrustBalance(b, amt(1, -12));
            BEAST_EXPECT(int640::toDecimal(b) == "999999");
            // a debit may take the balance negative
            b = debitTrustBalance(b, amt(1000000, 0));
            BEAST_EXPECT(int640::toDecimal(b) == "-1");
        }

        // Spending everything an amount can express empties the balance.
        {
            Int640 const b = dec("1000000.000000000001");
            auto const all = int640::toAmount(b, usd());
            BEAST_EXPECT(debitTrustBalance(b, all) == 0);
            // one unit in the last place less, and nothing is forgiven
            BEAST_EXPECT(
                int640::toDecimal(debitTrustBalance(
                    b, amt(9999999999999999, -10))) == "0.000000000101");
            // the issue the amount is quoted in does not matter
            Issue const other{to_currency("USD"), xrpAccount()};
            BEAST_EXPECT(debitTrustBalance(b, int640::toAmount(b, other)) == 0);
            // only a positive balance is swept
            BEAST_EXPECT(
                debitTrustBalance(Int640(-b), all) ==
                Int640(-b - dec("1000000")));
        }

        // A result too small for any amount to express is zero, as it is
        // for the legacy arithmetic.
        {
            Int640 const b =
                int640::fromAmount(amt(1000000000000001, STAmount::cMinOffset));
            BEAST_EXPECT(b == int640::minVisible() + 1);
            // not everything visible: 10^15 of 10^15 + 1 quanta
            BEAST_EXPECT(
                debitTrustBalance(
                    Int640(b + int640::minVisible()),
                    amt(STAmount::cMinValue, STAmount::cMinOffset)) == b);
            BEAST_EXPECT(normalizeTrustBalance(Int640{1}) == 0);
            BEAST_EXPECT(normalizeTrustBalance(Int640{-1}) == 0);
            BEAST_EXPECT(
                normalizeTrustBalance(Int640(int640::minVisible() - 1)) == 0);
            BEAST_EXPECT(
                normalizeTrustBalance(int640::minVisible()) ==
                int640::minVisible());
            // 2 * 10^15 + 1 quanta less 2 * 10^15 leaves one quantum
            Int640 const c = int640::minVisible() * 2 + 1;
            BEAST_EXPECT(
                creditTrustBalance(
                    c, amt(2000000000000000, STAmount::cMinOffset, true)) == 0);
        }

        // Overflow throws, as it does for STAmount.
        try
        {
            creditTrustBalance(
                int640::maxMagnitude(),
                amt(STAmount::cMinValue, STAmount::cMinOffset));
            fail("balance overflowed silently");
        }
        catch (std::runtime_error const&)
        {
            pass();
        }
    }

    void
    testField()
    {
        testcase("Field and ledger entry");

        Int640 const exact = dec("-1000000.000000000001");

        {
            STInt640 const f{sfBalanceInt, exact};
            BEAST_EXPECT(f.getSType() == STI_INT640);
            BEAST_EXPECT(f.getText() == "-1000000.000000000001");
            BEAST_EXPECT(!f.isDefault());
            BEAST_EXPECT(STInt640{sfBalanceInt}.isDefault());
            BEAST_EXPECT(f.view16().negative);

            Serializer s;
            f.add(s);
            SerialIter sit(s.slice());
            STInt640 const g{sit, sfBalanceInt};
            BEAST_EXPECT(g.isEquivalent(f));
            BEAST_EXPECT(g.value() == exact);
        }

        AccountID const low{1};
        AccountID const high{2};
        auto const cur = to_currency("USD");
        auto const k = keylet::line(low, high, cur);

        auto const makeLine = [&](bool integer) {
            auto sle = std::make_shared<STLedgerEntry>(k);
            sle->setFieldAmount(sfLowLimit, STAmount{Issue{cur, low}});
            sle->setFieldAmount(sfHighLimit, STAmount{Issue{cur, high}});
            if (integer)
                setTrustBalance(*sle, exact);
            else
                sle->setFieldAmount(sfBalance, amt(1000000, 0, true));
            return sle;
        };

        // A legacy line is read back as it is.
        {
            auto const sle = makeLine(false);
            BEAST_EXPECT(!hasIntegerBalance(*sle));
            BEAST_EXPECT(trustBalance(*sle) == amt(1000000, 0, true));
            BEAST_EXPECT(trustBalanceExact(*sle) == dec("-1000000"));
            BEAST_EXPECT(legacyTrustLine(sle) == sle);
            auto const jv = sle->getJson(JsonOptions::none);
            BEAST_EXPECT(!jv.isMember(sfBalanceInt.jsonName));
        }

        // Converting a line swaps the fields.
        {
            auto const sle = makeLine(false);
            Serializer before;
            sle->add(before);
            setTrustBalance(*sle, exact);
            BEAST_EXPECT(!sle->isFieldPresent(sfBalance));
            BEAST_EXPECT(sle->isFieldPresent(sfBalanceInt));
            Serializer after;
            sle->add(after);
            // 49 bytes of Balance become 2 of field id and 10 of value:
            // header, zero count and the 8 byte mantissa 10^18 + 1
            BEAST_EXPECT(before.size() - after.size() == 49 - 12);
        }

        // An integer line survives the wire, template check included, and
        // reads through the same accessors.
        {
            auto const sle = makeLine(true);
            Serializer s;
            sle->add(s);
            SerialIter sit(s.slice());
            auto const back = std::make_shared<STLedgerEntry>(sit, k.key);
            BEAST_EXPECT(back->getType() == ltRIPPLE_STATE);
            BEAST_EXPECT(hasIntegerBalance(*back));
            BEAST_EXPECT(!back->isFieldPresent(sfBalance));
            BEAST_EXPECT(trustBalanceExact(*back) == exact);

            auto const view = trustBalance(*back);
            BEAST_EXPECT(view == amt(1000000, 0, true));
            BEAST_EXPECT(view.getCurrency() == cur);
            BEAST_EXPECT(view.getIssuer() == noAccount());

            // JSON carries both the exact value and the legacy Balance.
            auto const jv = back->getJson(JsonOptions::none);
            BEAST_EXPECT(jv[sfBalanceInt.jsonName] == "-1000000.000000000001");
            BEAST_EXPECT(jv[sfBalance.jsonName][jss::value] == "-1000000");
            BEAST_EXPECT(jv[sfBalance.jsonName][jss::currency] == "USD");
            BEAST_EXPECT(
                jv[sfBalance.jsonName][jss::issuer] == to_string(noAccount()));

            // What a Hook is given has the pre-amendment shape exactly.
            auto const legacy = legacyTrustLine(back);
            BEAST_EXPECT(legacy != back);
            BEAST_EXPECT(!legacy->isFieldPresent(sfBalanceInt));
            BEAST_EXPECT(
                legacy->getFieldAmount(sfBalance) == amt(1000000, 0, true));
            Serializer a, b;
            legacy->add(a);
            makeLine(false)->add(b);
            BEAST_EXPECT(a.peekData() == b.peekData());
            // and the ledger's own copy is untouched
            BEAST_EXPECT(hasIntegerBalance(*back));
        }

        // The field parses from JSON.
        {
            Json::Value jv;
            jv[sfBalanceInt.jsonName] = "-1000000.000000000001";
            STParsedJSONObject parsed("test", jv);
            if (BEAST_EXPECT(parsed.object))
                BEAST_EXPECT(trustBalanceExact(*parsed.object) == exact);

            jv[sfBalanceInt.jsonName] = "1e-97";
            BEAST_EXPECT(!STParsedJSONObject("test", jv).object);
            jv[sfBalanceInt.jsonName] = 5;
            BEAST_EXPECT(!STParsedJSONObject("test", jv).object);
        }

        // Change signs come from the exact balances.
        {
            auto const a = makeLine(true);
            auto const b = makeLine(true);
            setTrustBalance(*b, Int640(exact + 1));  // one quantum
            BEAST_EXPECT(trustBalance(*a) == trustBalance(*b));
            BEAST_EXPECT(trustBalanceDeltaSign(a.get(), b.get()) == 1);
            BEAST_EXPECT(trustBalanceDeltaSign(b.get(), a.get()) == -1);
            BEAST_EXPECT(trustBalanceDeltaSign(a.get(), a.get()) == 0);
            BEAST_EXPECT(trustBalanceDeltaSign(nullptr, a.get()) == -1);
            BEAST_EXPECT(trustBalanceDeltaSign(a.get(), nullptr) == 1);

            auto const l = makeLine(false);
            BEAST_EXPECT(trustBalanceDeltaSign(l.get(), a.get()) == -1);
            BEAST_EXPECT(trustBalanceDeltaSign(l.get(), l.get()) == 0);
            BEAST_EXPECT(trustBalanceDeltaSign(nullptr, l.get()) == -1);
            BEAST_EXPECT(trustBalanceDelta(*l, *l) == beast::zero);
            BEAST_EXPECT(trustBalanceDelta(*l, *a) == amt(1, -12, true));
        }
    }

    void
    testMeta()
    {
        testcase("Metadata");

        AccountID const low{1};
        AccountID const high{2};
        auto const cur = to_currency("USD");
        Int640 const exact = dec("5.00000000000000000001");

        STObject meta(sfTransactionMetaData);
        {
            STArray nodes(sfAffectedNodes);

            // A line converted by this transaction.
            {
                STObject node(sfModifiedNode);
                node.setFieldU16(sfLedgerEntryType, ltRIPPLE_STATE);
                STObject prev(sfPreviousFields);
                prev.setFieldAmount(
                    sfBalance, STAmount{Issue{cur, noAccount()}, 4});
                STObject fin(sfFinalFields);
                fin.setFieldAmount(sfLowLimit, STAmount{Issue{cur, low}});
                fin.setFieldAmount(sfHighLimit, STAmount{Issue{cur, high}});
                fin[sfBalanceInt] = exact;
                node.emplace_back(std::move(prev));
                node.emplace_back(std::move(fin));
                nodes.push_back(std::move(node));
            }
            // A line created with a zero balance: no balance field at all.
            {
                STObject node(sfCreatedNode);
                node.setFieldU16(sfLedgerEntryType, ltRIPPLE_STATE);
                STObject created(sfNewFields);
                created.setFieldAmount(sfLowLimit, STAmount{Issue{cur, low}});
                created.setFieldAmount(
                    sfHighLimit, STAmount{Issue{cur, high}, 100});
                node.emplace_back(std::move(created));
                nodes.push_back(std::move(node));
            }
            // Something that is not a trust line.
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

        auto const view = STAmount{Issue{cur, noAccount()}, 5};
        auto const zero = STAmount{Issue{cur, noAccount()}};

        for (auto mode : {LegacyBalance::augment, LegacyBalance::replace})
        {
            auto const out = withLegacyBalances(meta, mode);
            auto const& nodes = out.getFieldArray(sfAffectedNodes);
            if (!BEAST_EXPECT(nodes.size() == 3))
                continue;

            auto const& prev =
                nodes[0].peekAtField(sfPreviousFields).downcast<STObject>();
            auto const& fin =
                nodes[0].peekAtField(sfFinalFields).downcast<STObject>();
            BEAST_EXPECT(prev.getFieldAmount(sfBalance).mantissa() != 0);
            BEAST_EXPECT(!prev.isFieldPresent(sfBalanceInt));
            BEAST_EXPECT(fin.getFieldAmount(sfBalance) == view);
            BEAST_EXPECT(
                fin.isFieldPresent(sfBalanceInt) ==
                (mode == LegacyBalance::augment));

            auto const& created =
                nodes[1].peekAtField(sfNewFields).downcast<STObject>();
            BEAST_EXPECT(created.isFieldPresent(sfBalance));
            BEAST_EXPECT(created.getFieldAmount(sfBalance) == zero);

            auto const& root =
                nodes[2].peekAtField(sfFinalFields).downcast<STObject>();
            BEAST_EXPECT(root.getFieldAmount(sfBalance).native());

            // the result still serializes
            Serializer s;
            out.add(s);
            BEAST_EXPECT(s.size() > 0);
        }

        // The input is left alone.
        BEAST_EXPECT(!meta.getFieldArray(sfAffectedNodes)[0]
                          .peekAtField(sfFinalFields)
                          .downcast<STObject>()
                          .isFieldPresent(sfBalance));
    }

    void
    run() override
    {
        testRange();
        testWire();
        testText();
        testAmounts();
        testBalanceRules();
        testField();
        testMeta();
    }
};

BEAST_DEFINE_TESTSUITE(STInt640, protocol, ripple);

}  // namespace ripple
