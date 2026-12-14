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
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/TxFlags.h>

namespace ripple {
namespace test {

// fixClaimRewardOptOutFlags: ClaimReward used to test "Flags == tfOptOut"
// instead of the tfOptOut bit, so an opt-out that also carried another valid
// flag (tfFullyCanonicalSig) was either rejected (no issuer) or processed as
// a claim (with issuer).
struct ClaimRewardOptOutFlags_test : public beast::unit_test::suite
{
    static bool
    hasRewards(jtx::Env& env, jtx::Account const& acct)
    {
        auto const sle = env.le(acct);
        return sle && sle->isFieldPresent(sfRewardLgrFirst);
    }

    // Installs the hook the claim issuer needs and funds alice.
    void
    setup(jtx::Env& env, jtx::Account const& alice)
    {
        using namespace jtx;
        env.fund(XRP(1000), alice);
        env.close();
        env(hook(Account::master, {{hso(jtx::genesis::AcceptHook)}}, 0),
            fee(XRP(1)));
        env.close();
    }

    // Opts alice in with a plain claim.
    void
    optIn(jtx::Env& env, jtx::Account const& alice)
    {
        using namespace jtx;
        env(reward::claim(alice),
            reward::issuer(Account::master),
            fee(XRP(1)),
            ter(tesSUCCESS));
        env.close();
        BEAST_EXPECT(hasRewards(env, alice));
    }

    void
    testOptOutAlone(FeatureBitset features, bool fixOn)
    {
        testcase(
            fixOn ? "opt-out, tfOptOut only (fix on)"
                  : "opt-out, tfOptOut only (fix off)");
        using namespace jtx;

        Env env{*this, fixOn ? features : features - fixClaimRewardOptOutFlags};
        Account const alice("alice");
        setup(env, alice);
        optIn(env, alice);

        // Exactly tfOptOut works with and without the amendment.
        env(reward::claim(alice), txflags(tfOptOut), ter(tesSUCCESS));
        env.close();
        BEAST_EXPECT(!hasRewards(env, alice));
    }

    void
    testOptOutCanonicalNoIssuer(FeatureBitset features, bool fixOn)
    {
        testcase(
            fixOn ? "opt-out with tfFullyCanonicalSig, no issuer (fix on)"
                  : "opt-out with tfFullyCanonicalSig, no issuer (fix off)");
        using namespace jtx;

        Env env{*this, fixOn ? features : features - fixClaimRewardOptOutFlags};
        Account const alice("alice");
        setup(env, alice);
        optIn(env, alice);

        env(reward::claim(alice),
            txflags(tfOptOut | tfFullyCanonicalSig),
            ter(fixOn ? TER(tesSUCCESS) : TER(temMALFORMED)));
        env.close();
        // fix off: rejected, still opted in. fix on: opted out.
        BEAST_EXPECT(hasRewards(env, alice) == !fixOn);
    }

    void
    testOptOutCanonicalWithIssuer(FeatureBitset features, bool fixOn)
    {
        testcase(
            fixOn ? "opt-out with tfFullyCanonicalSig, with issuer (fix on)"
                  : "opt-out with tfFullyCanonicalSig, with issuer (fix off)");
        using namespace jtx;

        Env env{*this, fixOn ? features : features - fixClaimRewardOptOutFlags};
        Account const alice("alice");
        setup(env, alice);

        // tfOptOut plus an issuer is malformed, whatever else is set.
        env(reward::claim(alice),
            reward::issuer(Account::master),
            fee(XRP(1)),
            txflags(tfOptOut),
            ter(temMALFORMED));
        env.close();
        BEAST_EXPECT(!hasRewards(env, alice));

        // fix off: the opt-out flag is missed and this is a claim.
        // fix on: it is the same malformed opt-out + issuer as above.
        env(reward::claim(alice),
            reward::issuer(Account::master),
            fee(XRP(1)),
            txflags(tfOptOut | tfFullyCanonicalSig),
            ter(fixOn ? TER(temMALFORMED) : TER(tesSUCCESS)));
        env.close();
        BEAST_EXPECT(hasRewards(env, alice) == !fixOn);
    }

    void
    testPlainClaim(FeatureBitset features, bool fixOn)
    {
        testcase(fixOn ? "plain claim (fix on)" : "plain claim (fix off)");
        using namespace jtx;

        Env env{*this, fixOn ? features : features - fixClaimRewardOptOutFlags};
        Account const alice("alice");
        Account const bob("bob");
        env.fund(XRP(1000), bob);
        env.close();
        setup(env, alice);

        // Claim with no flags and with tfFullyCanonicalSig: both unchanged.
        env(reward::claim(alice),
            reward::issuer(Account::master),
            fee(XRP(1)),
            ter(tesSUCCESS));
        env(reward::claim(bob),
            reward::issuer(Account::master),
            fee(XRP(1)),
            txflags(tfFullyCanonicalSig),
            ter(tesSUCCESS));
        env.close();
        BEAST_EXPECT(hasRewards(env, alice));
        BEAST_EXPECT(hasRewards(env, bob));

        // No issuer and no opt-out is still malformed.
        env(reward::claim(alice), ter(temMALFORMED));
        env(reward::claim(alice),
            txflags(tfFullyCanonicalSig),
            ter(temMALFORMED));
        env.close();
    }

    void
    testUnknownFlags(FeatureBitset features, bool fixOn)
    {
        testcase(
            fixOn ? "unknown flags rejected (fix on)"
                  : "unknown flags rejected (fix off)");
        using namespace jtx;

        Env env{*this, fixOn ? features : features - fixClaimRewardOptOutFlags};
        Account const alice("alice");
        setup(env, alice);
        optIn(env, alice);

        // Unknown bits are rejected by the flag mask, with or without
        // tfOptOut, with or without an issuer.
        std::uint32_t const bad[] = {
            tfClose,
            0x00000002,
            0x00000004,
            tfOptOut | 0x00000002,
            tfOptOut | tfFullyCanonicalSig | 0x00000002,
            tfOptOut | 0x40000000,
            tfFullyCanonicalSig | 0x00010000,
        };
        for (auto const f : bad)
        {
            env(reward::claim(alice), txflags(f), ter(temINVALID_FLAG));
            env(reward::claim(alice),
                reward::issuer(Account::master),
                fee(XRP(1)),
                txflags(f),
                ter(temINVALID_FLAG));
        }
        env.close();
        BEAST_EXPECT(hasRewards(env, alice));
    }

    // With fixRewardClaimFlags off, any flag above tfOptOut is invalid in
    // preflight; the new amendment must not change that.
    void
    testLegacyFlagCheck(FeatureBitset features, bool fixOn)
    {
        testcase(
            fixOn ? "legacy flag check (fix on)"
                  : "legacy flag check (fix off)");
        using namespace jtx;

        auto f = features - fixRewardClaimFlags;
        Env env{*this, fixOn ? f : f - fixClaimRewardOptOutFlags};
        Account const alice("alice");
        setup(env, alice);

        env(reward::claim(alice),
            txflags(tfOptOut | tfFullyCanonicalSig),
            ter(temINVALID_FLAG));
        env(reward::claim(alice),
            reward::issuer(Account::master),
            fee(XRP(1)),
            txflags(tfFullyCanonicalSig),
            ter(temINVALID_FLAG));
        env.close();
        BEAST_EXPECT(!hasRewards(env, alice));
    }

    void
    run() override
    {
        using namespace test::jtx;
        auto const sa = supported_amendments();
        for (bool const fixOn : {false, true})
        {
            testOptOutAlone(sa, fixOn);
            testOptOutCanonicalNoIssuer(sa, fixOn);
            testOptOutCanonicalWithIssuer(sa, fixOn);
            testPlainClaim(sa, fixOn);
            testUnknownFlags(sa, fixOn);
            testLegacyFlagCheck(sa, fixOn);
        }
    }
};

BEAST_DEFINE_TESTSUITE(ClaimRewardOptOutFlags, app, ripple);

}  // namespace test
}  // namespace ripple
