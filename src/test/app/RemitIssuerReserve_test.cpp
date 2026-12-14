//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/xahau/xahaud
    Copyright (c) 2026, the Xahaud developers.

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
#include <test/jtx/remit.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>

namespace ripple {
namespace test {

// Regression tests for fixRemitIssuerReserve. A Remit whose IOU AmountEntry is
// issued by the destination returns the IOU to its issuer; rippleCreditIOU
// redeems it on the sender's trust line and creates nothing for the issuer.
// Remit nevertheless probed keylet::line(dst, issuer), a line from the issuer
// to itself that never exists, and charged the sender one object reserve per
// such entry, paid to the issuer.
struct RemitIssuerReserve_test : public beast::unit_test::suite
{
    static STAmount
    lineBalance(
        jtx::Env& env,
        jtx::Account const& a,
        jtx::Account const& gw,
        Currency const& cur)
    {
        auto const sle = env.le(keylet::line(a, gw, cur));
        if (!sle)
            return STAmount{Issue{cur, gw}, 0};
        STAmount b = (*sle)[sfBalance];
        if (a.id() > gw.id())
            b.negate();
        b.setIssuer(gw);
        return b;
    }

    static XRPAmount
    balance(jtx::Env& env, jtx::Account const& a)
    {
        return env.le(a)->getFieldAmount(sfBalance).xrp();
    }

    static std::uint32_t
    owners(jtx::Env& env, jtx::Account const& a)
    {
        return env.le(a)->getFieldU32(sfOwnerCount);
    }

    // A holder returns one IOU to its issuer.
    void
    testSingleEntry(FeatureBitset features)
    {
        testcase("single entry to issuer");
        using namespace jtx;
        bool const fixed = features[fixRemitIssuerReserve];

        for (bool const issuerAboveHolder : {true, false})
        {
            // pick names so that both sides of the trust line are covered
            Account const gw{issuerAboveHolder ? "zzgateway" : "aagateway"};
            Account const alice{"mmalice"};
            auto const USD = gw["USD"];

            Env env{*this, features};
            env.fund(XRP(10000), alice, gw);
            env.close();
            env.trust(USD(100000), alice);
            env.close();
            env(pay(gw, alice, USD(1000)));
            env.close();

            auto const base = env.current()->fees().base;
            auto const inc = env.current()->fees().accountReserve(1) -
                env.current()->fees().accountReserve(0);

            auto const a0 = balance(env, alice);
            auto const g0 = balance(env, gw);
            auto const go0 = owners(env, gw);
            auto const ao0 = owners(env, alice);

            env(remit::remit(alice, gw),
                remit::amts({USD(100)}),
                ter(tesSUCCESS));
            env.close();

            auto const paid = a0 - balance(env, alice);
            auto const got = balance(env, gw) - g0;
            log << (fixed ? "on " : "off") << " issuer "
                << (issuerAboveHolder ? ">" : "<") << " holder: paid=" << paid
                << " got=" << got << " issuer owners " << go0 << "->"
                << owners(env, gw) << std::endl;

            BEAST_EXPECT(lineBalance(env, alice, gw, USD.currency) == USD(900));
            // no object is created for the issuer either way
            BEAST_EXPECT(owners(env, gw) == go0);
            BEAST_EXPECT(!env.le(keylet::line(gw.id(), gw.id(), USD.currency)));
            if (fixed)
            {
                BEAST_EXPECT(paid == base);
                BEAST_EXPECT(got == XRPAmount{0});
            }
            else
            {
                // the overcharge: one object reserve for nothing
                BEAST_EXPECT(paid == base + inc);
                BEAST_EXPECT(got == inc);
            }

            // control: the source keeps its line, owner count unchanged
            BEAST_EXPECT(owners(env, alice) == ao0);

            // control: holder to holder with an existing line never charges
            Account const bob{"mmbob"};
            env.fund(XRP(10000), bob);
            env.close();
            env.trust(USD(100000), bob);
            env.close();
            auto const a1 = balance(env, alice);
            env(remit::remit(alice, bob),
                remit::amts({USD(100)}),
                ter(tesSUCCESS));
            env.close();
            BEAST_EXPECT(a1 - balance(env, alice) == base);

            // control: a new line for a holder is still charged
            Account const carol{"mmcarol"};
            env.fund(XRP(10000), carol);
            env.close();
            auto const a2 = balance(env, alice);
            env(remit::remit(alice, carol),
                remit::amts({USD(100)}),
                ter(tesSUCCESS));
            env.close();
            BEAST_EXPECT(a2 - balance(env, alice) == base + inc);
            BEAST_EXPECT(owners(env, carol) == 1);
        }
    }

    // Several currencies issued by the destination in one Remit: the
    // overcharge is one object reserve per entry.
    void
    testMultiEntry(FeatureBitset features)
    {
        testcase("multiple entries to issuer");
        using namespace jtx;
        bool const fixed = features[fixRemitIssuerReserve];

        Account const gw{"gateway"};
        Account const alice{"alice"};
        std::vector<IOU> const ious = {
            gw["USD"], gw["EUR"], gw["GBP"], gw["JPY"], gw["CHF"]};

        Env env{*this, features};
        env.fund(XRP(10000), alice, gw);
        env.close();
        for (auto const& iou : ious)
            env.trust(iou(100000), alice);
        env.close();
        for (auto const& iou : ious)
            env(pay(gw, alice, iou(1000)));
        env.close();

        auto const base = env.current()->fees().base;
        auto const inc = env.current()->fees().accountReserve(1) -
            env.current()->fees().accountReserve(0);
        auto const n = XRPAmount{static_cast<std::int64_t>(ious.size())};

        std::vector<STAmount> amts;
        for (auto const& iou : ious)
            amts.push_back(iou(100));

        auto const a0 = balance(env, alice);
        auto const g0 = balance(env, gw);
        auto const go0 = owners(env, gw);

        env(remit::remit(alice, gw), remit::amts(amts), ter(tesSUCCESS));
        env.close();

        log << (fixed ? "on " : "off")
            << " five entries: paid=" << (a0 - balance(env, alice))
            << " got=" << (balance(env, gw) - g0) << std::endl;
        for (auto const& iou : ious)
            BEAST_EXPECT(lineBalance(env, alice, gw, iou.currency) == iou(900));
        BEAST_EXPECT(owners(env, gw) == go0);
        if (fixed)
        {
            BEAST_EXPECT(a0 - balance(env, alice) == base);
            BEAST_EXPECT(balance(env, gw) - g0 == XRPAmount{0});
        }
        else
        {
            BEAST_EXPECT(a0 - balance(env, alice) == base + inc * n);
            BEAST_EXPECT(balance(env, gw) - g0 == inc * n);
        }

        // mixed: XRP plus an IOU back to the issuer, plus an IOU to a holder
        // that needs a new line: the fix only removes the issuer term
        Account const bob{"bob"};
        env.fund(XRP(10000), bob);
        env.close();
        auto const a1 = balance(env, alice);
        auto const g1 = balance(env, gw);
        env(remit::remit(alice, gw),
            remit::amts({XRP(5), ious[0](50)}),
            ter(tesSUCCESS));
        env.close();
        auto const xrp = XRP(5).value().xrp();
        BEAST_EXPECT(
            g1 + xrp + (fixed ? XRPAmount{0} : inc) == balance(env, gw));
        BEAST_EXPECT(
            a1 - balance(env, alice) ==
            base + xrp + (fixed ? XRPAmount{0} : inc));
    }

    // The issuer creates the destination account in the same Remit. The
    // destination is new, so it cannot be the issuer of an IOU: the account
    // reserve and the new line's reserve are unchanged by the fix, and the
    // new account lands exactly at its reserve.
    void
    testNewDestination(FeatureBitset features)
    {
        testcase("new destination account");
        using namespace jtx;

        Account const gw{"gateway"};
        Account const alice{"alice"};
        Account const carol{"carol"};
        Account const dave{"dave"};
        auto const USD = gw["USD"];

        Env env{*this, features};
        env.fund(XRP(10000), gw, alice);
        env.memoize(carol);
        env.memoize(dave);
        env.close();
        env.trust(USD(100000), alice);
        env.close();
        env(pay(gw, alice, USD(1000)));
        env.close();

        auto const fees = env.current()->fees();
        auto const base = fees.base;
        auto const inc = fees.accountReserve(1) - fees.accountReserve(0);

        // issuer creates carol with its own IOU and a mint
        {
            auto const g0 = balance(env, gw);
            env(remit::remit(gw, carol),
                remit::amts({USD(5)}),
                remit::uri("ipfs://remit-issuer-reserve"),
                ter(tesSUCCESS));
            env.close();
            BEAST_EXPECT(env.le(carol));
            BEAST_EXPECT(owners(env, carol) == 2);
            BEAST_EXPECT(balance(env, carol) == fees.accountReserve(2));
            BEAST_EXPECT(
                g0 - balance(env, gw) == base + fees.accountReserve(2));
            BEAST_EXPECT(lineBalance(env, carol, gw, USD.currency) == USD(5));
        }

        // holder creates dave with a third-party IOU
        {
            auto const a0 = balance(env, alice);
            env(remit::remit(alice, dave),
                remit::amts({USD(5)}),
                ter(tesSUCCESS));
            env.close();
            BEAST_EXPECT(env.le(dave));
            BEAST_EXPECT(owners(env, dave) == 1);
            BEAST_EXPECT(balance(env, dave) == fees.accountReserve(1));
            BEAST_EXPECT(
                a0 - balance(env, alice) == base + fees.accountReserve(1));
        }

        // and a return to the issuer afterwards is charged per the amendment.
        // dave sits exactly at its reserve, so give it enough XAH to pay the
        // fee and, without the fix, the overcharge.
        bool const fixed = features[fixRemitIssuerReserve];
        env(pay(gw, dave, XRP(1000)));
        env.close();
        auto const d0 = balance(env, dave);
        auto const g0 = balance(env, gw);
        env(remit::remit(dave, gw), remit::amts({USD(5)}), ter(tesSUCCESS));
        env.close();
        BEAST_EXPECT(
            d0 - balance(env, dave) == base + (fixed ? XRPAmount{0} : inc));
        BEAST_EXPECT(balance(env, gw) - g0 == (fixed ? XRPAmount{0} : inc));
        BEAST_EXPECT(owners(env, gw) == 0);
        // dave's trust line stays, now empty
        BEAST_EXPECT(lineBalance(env, dave, gw, USD.currency) == USD(0));
    }

    void
    run() override
    {
        using namespace jtx;
        auto const sa = supported_amendments();
        for (auto const& f :
             {sa - fixRemitIssuerReserve, sa | fixRemitIssuerReserve})
        {
            testSingleEntry(f);
            testMultiEntry(f);
            testNewDestination(f);
        }
    }
};

BEAST_DEFINE_TESTSUITE(RemitIssuerReserve, app, ripple);

}  // namespace test
}  // namespace ripple
