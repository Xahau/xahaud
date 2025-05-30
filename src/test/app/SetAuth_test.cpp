//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012, 2013 Ripple Labs Inc.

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
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {

struct SetAuth_test : public beast::unit_test::suite
{
    // Set just the tfSetfAuth flag on a trust line
    // If the trust line does not exist, then it should
    // be created under the new rules.
    static Json::Value
    auth(
        jtx::Account const& account,
        jtx::Account const& dest,
        std::string const& currency)
    {
        using namespace jtx;
        Json::Value jv;
        jv[jss::Account] = account.human();
        jv[jss::LimitAmount] = STAmount(Issue{to_currency(currency), dest})
                                   .getJson(JsonOptions::none);
        jv[jss::TransactionType] = jss::TrustSet;
        jv[jss::Flags] = tfSetfAuth;
        return jv;
    }

    void
    testAuth(FeatureBitset features)
    {
        using namespace jtx;
        auto const gw = Account("gw");
        auto const USD = gw["USD"];

        Env env(*this);

        env.fund(XRP(100000), "alice", "bob", gw);
        env(fset(gw, asfRequireAuth));
        env.close();
        env(auth(gw, "alice", "USD"));
        BEAST_EXPECT(
            env.le(keylet::line(Account("alice").id(), gw.id(), USD.currency)));
        env(trust("alice", USD(1000)));
        env(trust("bob", USD(1000)));
        env(pay(gw, "alice", USD(100)));
        env(pay(gw, "bob", USD(100)),
            ter(tecPATH_DRY));  // Should be terNO_AUTH
        env(pay("alice", "bob", USD(50)),
            ter(tecPATH_DRY));  // Should be terNO_AUTH
    }

    void
    testPaymentRedeemThenIssue(FeatureBitset features)
    {
        testcase("payment redeems then issues");
        using namespace jtx;

        Account const a("alice");
        Account const b("bob");

        // Swap the roles so the issuer is on either side of the trust line.
        for (auto const& [gw, holder] : {std::pair{a, b}, std::pair{b, a}})
        {
            for (bool const withFix : {false, true})
            {
                Env env{
                    *this, withFix ? features : features - fixIOUPaymentAuth};
                auto const USD = gw["USD"];

                env.fund(XRP(10000), gw, holder);
                env.close();
                env(fset(gw, asfRequireAuth));
                env.close();
                env(trust(gw, holder["USD"](100)));
                env(trust(holder, USD(100)));
                env.close();

                // With a zero balance gw can't issue, with or without the fix.
                env(pay(gw, holder, USD(1)), ter(tecPATH_DRY));
                env.close();

                // gw holds 5 of holder's USD
                env(pay(holder, gw, holder["USD"](5)));
                env.close();
                env.require(balance(holder, USD(-5)));

                if (!withFix)
                {
                    env(pay(gw, holder, USD(10)));
                    env.close();
                    env.require(balance(holder, USD(5)));
                    continue;
                }

                // Only the 5 that gw can redeem is deliverable.
                env(pay(gw, holder, USD(10)), ter(tecPATH_PARTIAL));
                env.close();
                env.require(balance(holder, USD(-5)));

                env(pay(gw, holder, USD(10)), txflags(tfPartialPayment));
                env.close();
                env.require(balance(holder, USD(0)));

                env(pay(gw, holder, USD(1)), ter(tecPATH_DRY));
                env.close();

                // Once authorized, gw can issue.
                env(trust(gw, holder["USD"](100)), txflags(tfSetfAuth));
                env.close();
                env(pay(gw, holder, USD(10)));
                env.close();
                env.require(balance(holder, USD(10)));
            }
        }
    }

    void
    testPaymentExistingBalance(FeatureBitset features)
    {
        testcase("payment to unauthorized line with existing balance");
        using namespace jtx;

        Account const a("alice");
        Account const b("bob");

        for (auto const& [gw, holder] : {std::pair{a, b}, std::pair{b, a}})
        {
            Env env{*this, features - fixIOUPaymentAuth};
            auto const USD = gw["USD"];

            env.fund(XRP(10000), gw, holder);
            env.close();
            env(fset(gw, asfRequireAuth));
            env.close();
            env(trust(gw, holder["USD"](100)));
            env(trust(holder, USD(100)));
            env.close();

            // Before the amendment the unauthorized line can gain a balance.
            env(pay(holder, gw, holder["USD"](5)));
            env(pay(gw, holder, USD(10)));
            env.close();
            env.require(balance(holder, USD(5)));

            env.enableFeature(fixIOUPaymentAuth);
            env.close();

            // The balance can't grow, but it can still be redeemed.
            env(pay(gw, holder, USD(1)), ter(tecPATH_DRY));
            env.close();
            env.require(balance(holder, USD(5)));

            env(pay(holder, gw, USD(2)));
            env.close();
            env.require(balance(holder, USD(3)));
        }
    }

    void
    testPaymentIntermediateStep(FeatureBitset features)
    {
        testcase("payment through unauthorized intermediary");
        using namespace jtx;

        for (bool const withFix : {false, true})
        {
            Env env{*this, withFix ? features : features - fixIOUPaymentAuth};
            Account const gw("gw");
            Account const alice("alice");
            Account const bob("bob");
            Account const carol("carol");
            auto const USD = gw["USD"];
            auto const carolUSD = carol["USD"];

            env.fund(XRP(10000), gw, alice, bob, carol);
            env.close();
            env(fset(gw, asfRequireAuth));
            env.close();

            // alice is authorized, carol is not
            env(trust(gw, alice["USD"](100)), txflags(tfSetfAuth));
            env(trust(alice, USD(100)));
            env(trust(gw, carolUSD(100)));
            env(trust(carol, USD(100)));
            env(trust(bob, carolUSD(100)));
            env.close();
            env(pay(gw, alice, USD(50)));
            env(pay(carol, gw, carolUSD(5)));
            env.close();
            env.require(balance(carol, USD(-5)));

            // alice -> gw -> carol -> bob
            if (!withFix)
            {
                env(pay(alice, bob, carolUSD(10)), sendmax(USD(10)));
                env.close();
                env.require(balance(alice, USD(40)));
                env.require(balance(carol, USD(5)));
                env.require(balance(bob, carolUSD(10)));
                continue;
            }

            env(pay(alice, bob, carolUSD(10)),
                sendmax(USD(10)),
                ter(tecPATH_PARTIAL));
            env.close();
            env.require(balance(carol, USD(-5)));

            env(pay(alice, bob, carolUSD(10)),
                sendmax(USD(10)),
                txflags(tfPartialPayment));
            env.close();
            env.require(balance(alice, USD(45)));
            env.require(balance(carol, USD(0)));
            env.require(balance(bob, carolUSD(5)));
        }
    }

    void
    run() override
    {
        using namespace jtx;
        auto const sa = supported_amendments();
        testAuth(sa - featureFlowCross - featurePermissionedDEX);
        testAuth(sa - featurePermissionedDEX);
        testAuth(sa);
        testPaymentRedeemThenIssue(sa);
        testPaymentExistingBalance(sa);
        testPaymentIntermediateStep(sa);
    }
};

BEAST_DEFINE_TESTSUITE(SetAuth, test, ripple);

}  // namespace test
}  // namespace ripple
