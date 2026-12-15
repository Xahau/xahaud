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
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/TrustBalance.h>
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {

/** featureIntegerBalances end to end: trust lines move from the legacy form
    to the compact one, with its exact integer balance, the first time their
    balance or a limit is written; the arithmetic on them is exact; and
    everything that reports a line keeps reporting it the way it always has. */
class IntegerBalances_test : public beast::unit_test::suite
{
    enum class Form { none, legacy, integer, broken };

    static Form
    form(jtx::Env& env, jtx::Account const& holder, jtx::IOU const& iou)
    {
        auto const sle = env.le(keylet::line(holder.id(), iou.issue()));
        if (!sle)
            return Form::none;
        // A line is wholly legacy or wholly compact.
        bool const legacy = sle->isFieldPresent(sfBalance) &&
            sle->isFieldPresent(sfLowLimit) &&
            sle->isFieldPresent(sfHighLimit) &&
            !sle->isFieldPresent(sfLowAccount) &&
            !sle->isFieldPresent(sfLineCurrency);
        bool const integer = sle->isFieldPresent(sfBalanceInt) &&
            sle->isFieldPresent(sfLowLimitInt) &&
            sle->isFieldPresent(sfHighLimitInt) &&
            sle->isFieldPresent(sfLowAccount) &&
            sle->isFieldPresent(sfHighAccount) &&
            sle->isFieldPresent(sfLineCurrency) &&
            !sle->isFieldPresent(sfLowLimit) &&
            !sle->isFieldPresent(sfHighLimit);
        if (legacy == integer)
            return Form::broken;
        return integer ? Form::integer : Form::legacy;
    }

    // The exact balance, in tokens, from the holder's side of the line.
    static std::string
    exact(jtx::Env& env, jtx::Account const& holder, jtx::IOU const& iou)
    {
        auto const sle = env.le(keylet::line(holder.id(), iou.issue()));
        if (!sle)
            return "none";
        Int640 v = trustBalanceExact(*sle);
        if (holder.id() > iou.issue().account)
            v = -v;
        return int640::toDecimal(v);
    }

    void
    testDisabled(FeatureBitset features)
    {
        testcase("Disabled");
        using namespace jtx;

        Account const gw{"gateway"};
        Account const alice{"alice"};
        auto const USD = gw["USD"];

        Env env{*this, features - featureIntegerBalances};
        env.fund(XRP(10000), gw, alice);
        env.close();
        env.trust(USD(1000), alice);
        env(pay(gw, alice, USD(100)));
        env.close();

        BEAST_EXPECT(form(env, alice, USD) == Form::legacy);
        env.require(balance(alice, USD(100)));

        auto const jv = ledgerEntryState(env, alice, gw, "USD");
        BEAST_EXPECT(jv[jss::node].isMember(sfBalance.fieldName));
        BEAST_EXPECT(!jv[jss::node].isMember(sfBalanceInt.fieldName));
    }

    void
    testConversion(FeatureBitset features)
    {
        testcase("Amortised conversion");
        using namespace jtx;

        Account const gw{"gateway"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        Account const carol{"carol"};
        auto const USD = gw["USD"];

        // Two funded lines from before the amendment.
        Env env{*this, features - featureIntegerBalances};
        env.fund(XRP(10000), gw, alice, bob, carol);
        env.close();
        env.trust(USD(1000), alice, bob);
        env(pay(gw, alice, USD(100)));
        env(pay(gw, bob, USD(100)));
        env.close();
        BEAST_EXPECT(form(env, alice, USD) == Form::legacy);
        BEAST_EXPECT(form(env, bob, USD) == Form::legacy);

        env.enableFeature(featureIntegerBalances);
        env.close();

        // Enabling the amendment converts nothing by itself.
        BEAST_EXPECT(form(env, alice, USD) == Form::legacy);
        BEAST_EXPECT(form(env, bob, USD) == Form::legacy);

        // A TrustSet writes a limit, and that converts the line: the
        // balance is carried over exactly and the limit is the new one.
        env(trust(alice, USD(2000)));
        env.close();
        BEAST_EXPECT(form(env, alice, USD) == Form::integer);
        BEAST_EXPECT(form(env, bob, USD) == Form::legacy);
        BEAST_EXPECT(exact(env, alice, USD) == "100");
        env.require(balance(alice, USD(100)));
        {
            auto const jv = env.rpc("account_lines", alice.human());
            auto const& lines = jv[jss::result][jss::lines];
            if (BEAST_EXPECT(lines.isArray() && lines.size() == 1))
            {
                BEAST_EXPECT(lines[0u][jss::limit] == "2000");
                BEAST_EXPECT(lines[0u][jss::balance] == "100");
                BEAST_EXPECT(lines[0u][jss::account] == gw.human());
            }
        }

        // So does the first balance write, for that line only, and the
        // metadata shows the hand-over.
        env(pay(gw, bob, USD(1)));
        {
            auto const meta = env.meta();
            bool seen = false;
            if (BEAST_EXPECT(meta))
            {
                for (auto const& node : meta->getFieldArray(sfAffectedNodes))
                {
                    if (node.getFieldU16(sfLedgerEntryType) != ltRIPPLE_STATE)
                        continue;
                    seen = true;
                    auto const& prev =
                        node.peekAtField(sfPreviousFields).downcast<STObject>();
                    auto const& fin =
                        node.peekAtField(sfFinalFields).downcast<STObject>();
                    for (auto const* f :
                         {&sfBalance, &sfLowLimit, &sfHighLimit})
                    {
                        BEAST_EXPECT(prev.isFieldPresent(*f));
                        BEAST_EXPECT(!fin.isFieldPresent(*f));
                    }
                    BEAST_EXPECT(!prev.isFieldPresent(sfBalanceInt));
                    BEAST_EXPECT(fin.isFieldPresent(sfBalanceInt));
                    BEAST_EXPECT(fin.isFieldPresent(sfLowLimitInt));
                    BEAST_EXPECT(fin.isFieldPresent(sfHighLimitInt));
                    BEAST_EXPECT(fin.isFieldPresent(sfLowAccount));
                    BEAST_EXPECT(fin.isFieldPresent(sfHighAccount));
                    BEAST_EXPECT(fin.isFieldPresent(sfLineCurrency));
                }
            }
            BEAST_EXPECT(seen);
        }
        env.close();
        BEAST_EXPECT(form(env, bob, USD) == Form::integer);
        BEAST_EXPECT(exact(env, bob, USD) == "101");
        env.require(balance(alice, USD(100)), balance(bob, USD(101)));

        // A payment through the issuer moves both lines exactly.
        env(pay(bob, alice, USD(10)));
        env.close();
        BEAST_EXPECT(exact(env, alice, USD) == "110");
        BEAST_EXPECT(exact(env, bob, USD) == "91");

        // New lines are created in integer form.
        env.trust(USD(1000), carol);
        env.close();
        BEAST_EXPECT(form(env, carol, USD) == Form::integer);
        BEAST_EXPECT(exact(env, carol, USD) == "0");
    }

    void
    testExact(FeatureBitset features)
    {
        testcase("Exact arithmetic");
        using namespace jtx;

        Account const gw{"gateway"};
        Account const alice{"alice"};
        Account const bob{"bob"};
        auto const USD = gw["USD"];
        // 10^-12 USD: seven digits below what a 16 digit balance of a
        // million can hold.
        STAmount const dust{USD.issue(), std::uint64_t{1}, -12};

        for (bool const integer : {false, true})
        {
            Env env{
                *this, integer ? features : features - featureIntegerBalances};
            env.fund(XRP(10000), gw, alice, bob);
            env.close();
            env.trust(USD(10'000'000), alice, bob);
            env(pay(gw, alice, USD(1'000'000)));
            env(pay(gw, alice, dust));
            env.close();

            // The 16 digit view is the same either way...
            env.require(balance(alice, USD(1'000'000)));
            // ... but only the integer balance still has the dust.
            BEAST_EXPECT(
                exact(env, alice, USD) ==
                (integer ? "1000000.000000000001" : "1000000"));

            if (!integer)
                continue;

            // What leaves one line arrives on the other, to the quantum.
            env(pay(alice, bob, dust));
            env.close();
            BEAST_EXPECT(exact(env, alice, USD) == "1000000");
            BEAST_EXPECT(exact(env, bob, USD) == "0.000000000001");

            env(pay(gw, alice, dust));
            env(pay(alice, gw, USD(1)));
            env.close();
            BEAST_EXPECT(exact(env, alice, USD) == "999999.000000000001");
        }
    }

    void
    testSendEverything(FeatureBitset features)
    {
        testcase("Send everything");
        using namespace jtx;

        Account const gw{"gateway"};
        Account const alice{"alice"};
        auto const USD = gw["USD"];
        STAmount const dust{USD.issue(), std::uint64_t{1}, -12};

        Env env{*this, features};
        env.fund(XRP(10000), gw, alice);
        env.close();
        env.trust(USD(10'000'000), alice);
        env(pay(gw, alice, USD(1'000'000)));
        env(pay(gw, alice, dust));
        env.close();
        BEAST_EXPECT(exact(env, alice, USD) == "1000000.000000000001");

        // Paying away the whole visible balance leaves nothing behind, so
        // the line can be removed just as it could before the amendment.
        env(pay(alice, gw, USD(1'000'000)));
        env.close();
        BEAST_EXPECT(exact(env, alice, USD) == "0");
        env.require(balance(alice, USD(0)));

        env(trust(alice, USD(0)));
        env.close();
        BEAST_EXPECT(form(env, alice, USD) == Form::none);
    }

    void
    testReporting(FeatureBitset features)
    {
        testcase("Reporting");
        using namespace jtx;

        Account const gw{"gateway"};
        Account const alice{"alice"};
        auto const USD = gw["USD"];
        STAmount const dust{USD.issue(), std::uint64_t{1}, -12};

        Env env{*this, features};
        env.fund(XRP(10000), gw, alice);
        env.close();
        env.trust(USD(10'000'000), alice);
        env(pay(gw, alice, USD(1'000'000)));
        env(pay(gw, alice, dust));
        auto const txid = to_string(env.tx()->getTransactionID());
        env.close();

        bool const aliceHigh = alice.id() > gw.id();
        std::string const sign = aliceHigh ? "-" : "";

        // ledger_entry: the legacy Balance, plus the exact value.
        {
            auto const jv = ledgerEntryState(env, alice, gw, "USD");
            auto const& node = jv[jss::node];
            BEAST_EXPECT(
                node[sfBalance.fieldName][jss::value] == sign + "1000000");
            BEAST_EXPECT(node[sfBalance.fieldName][jss::currency] == "USD");

            // ... and the limits, in their legacy shape, beside the compact
            // fields that now hold the line.
            auto const& mine =
                node[aliceHigh ? sfHighLimit.fieldName : sfLowLimit.fieldName];
            auto const& theirs =
                node[aliceHigh ? sfLowLimit.fieldName : sfHighLimit.fieldName];
            BEAST_EXPECT(mine[jss::value] == "10000000");
            BEAST_EXPECT(mine[jss::issuer] == alice.human());
            BEAST_EXPECT(mine[jss::currency] == "USD");
            BEAST_EXPECT(theirs[jss::value] == "0");
            BEAST_EXPECT(theirs[jss::issuer] == gw.human());
            BEAST_EXPECT(node[sfLineCurrency.fieldName] == "USD");
            BEAST_EXPECT(
                node
                    [aliceHigh ? sfHighAccount.fieldName
                               : sfLowAccount.fieldName] == alice.human());
            BEAST_EXPECT(
                node[sfBalanceInt.fieldName] == sign + "1000000.000000000001");
        }

        // account_lines is what it always was.
        {
            auto const jv = env.rpc("account_lines", alice.human());
            auto const& lines = jv[jss::result][jss::lines];
            if (BEAST_EXPECT(lines.isArray() && lines.size() == 1))
                BEAST_EXPECT(lines[0u][jss::balance] == "1000000");
        }

        // Transaction metadata reports Balance in every trust line node.
        {
            auto const jv = env.rpc("tx", txid);
            auto const& nodes =
                jv[jss::result][jss::meta][sfAffectedNodes.fieldName];
            bool seen = false;
            if (BEAST_EXPECT(nodes.isArray()))
            {
                for (auto const& wrapped : nodes)
                {
                    auto const& node = wrapped[sfModifiedNode.fieldName];
                    if (!node.isObject() ||
                        node[sfLedgerEntryType.fieldName] != jss::RippleState)
                        continue;
                    seen = true;
                    auto const& fin = node[sfFinalFields.fieldName];
                    auto const& prev = node[sfPreviousFields.fieldName];
                    BEAST_EXPECT(fin[sfLowLimit.fieldName].isObject());
                    BEAST_EXPECT(fin[sfHighLimit.fieldName].isObject());
                    BEAST_EXPECT(
                        fin[sfBalance.fieldName][jss::value] ==
                        sign + "1000000");
                    BEAST_EXPECT(
                        fin[sfBalanceInt.fieldName] ==
                        sign + "1000000.000000000001");
                    BEAST_EXPECT(
                        prev[sfBalance.fieldName][jss::value] ==
                        sign + "1000000");
                    BEAST_EXPECT(
                        prev[sfBalanceInt.fieldName] == sign + "1000000");
                }
            }
            BEAST_EXPECT(seen);
        }
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testDisabled(features);
        testConversion(features);
        testExact(features);
        testSendEverything(features);
        testReporting(features);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        testWithFeats(supported_amendments() | featureIntegerBalances);
    }
};

BEAST_DEFINE_TESTSUITE(IntegerBalances, app, ripple);

}  // namespace test
}  // namespace ripple
