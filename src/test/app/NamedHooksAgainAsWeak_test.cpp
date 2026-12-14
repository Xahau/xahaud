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

#include <test/app/SetHook_wasm.h>
#include <test/jtx.h>
#include <test/jtx/hook.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/jss.h>

#include <utility>

namespace ripple {
namespace test {

using TestHook = std::vector<uint8_t> const&;

// fixNamedHooksAgainAsWeak: a hook that calls hook_again() in its strong
// execution is executed again as weak after the transaction has applied. Only
// the hook position that made the request may be run again. Before the fix
// every position holding the same hook hash was run again, including a
// position whose HookName or HookOn kept it from executing at all.
class NamedHooksAgainAsWeak_test : public beast::unit_test::suite
{
    // HookOn is active low, bit 0 is ttPAYMENT: this position never fires on
    // a Payment
    static constexpr char const* const kNoPaymentHookOn =
        "0000000000000000000000000000000000000000000000000000000000000001";
    static constexpr char const* const kHookName = "41424344";  // "ABCD"

    static void
    overrideFlag(Json::Value& jv)
    {
        jv[jss::Flags] = hsfOVERRIDE;
    }

    // (strong executions, weak executions) recorded in the meta of the last
    // transaction; the hook used here calls hook_again() on every strong
    // execution, so every weak execution in the meta is an again-as-weak one
    std::pair<std::size_t, std::size_t>
    executions(test::jtx::Env& env)
    {
        std::size_t strong = 0;
        std::size_t weak = 0;
        auto const meta = env.meta();
        if (!BEAST_EXPECT(meta) || !meta->isFieldPresent(sfHookExecutions))
            return {0, 0};
        for (auto const& e : meta->getFieldArray(sfHookExecutions))
        {
            if (e.getFieldU32(sfFlags) & hefSTRONG)
                ++strong;
            else
                ++weak;
        }
        return {strong, weak};
    }

    void
    install(
        test::jtx::Env& env,
        test::jtx::Account const& acc,
        std::vector<Json::Value> const& hooks)
    {
        using namespace test::jtx;
        env(ripple::test::jtx::hook(acc, hooks, 0),
            fee(100'000'000),
            memo("install", "", ""));
        env.close();
    }

    void
    testNamedPosition(FeatureBitset features)
    {
        testcase("named position is not run again as weak");
        using namespace test::jtx;
        bool const fixed = features[fixNamedHooksAgainAsWeak];

        Env env{*this, features};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);

        TestHook hook_wasm = wasm[
            R"[test.hook](
            #include <stdint.h>
            extern int32_t _g       (uint32_t id, uint32_t maxiter);
            extern int64_t accept   (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t rollback (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t hook_again (void);
            #define PREREQUISITE_NOT_MET	(-9)
            #define ALREADY_SET (-8)
            int64_t hook(uint32_t r)
            {
                _g(1,1);

                if (r > 0)
                {
                    if (hook_again() != PREREQUISITE_NOT_MET)
                        return rollback(0,0,253);

                    return accept(0,0,1);
                }
                
                if (hook_again() != 1)
                    return rollback(0,0,254);
                               
                if (hook_again() != ALREADY_SET)
                    return rollback(0,0,255);
 
                return accept(0,0,0);
            }
        )[test.hook]"];

        // position 1 is named, position 2 is the same hook without a name
        auto named = hso(hook_wasm);
        named[jss::HookName] = kHookName;
        auto const plain = hso(hook_wasm);
        install(env, alice, {named, plain});

        // no HookName on the transaction: only position 2 fires, strongly
        env(invoke::invoke(alice), fee(XRP(1)));
        env.close();
        {
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 1);
            // before the fix the named position is run again as weak as well
            BEAST_EXPECT(weak == (fixed ? 1 : 2));
        }

        // a different name behaves like no name
        {
            auto jv = invoke::invoke(alice);
            jv[jss::HookName] = "41424345";
            env(jv, fee(XRP(1)));
            env.close();
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 1);
            BEAST_EXPECT(weak == (fixed ? 1 : 2));
        }

        // the matching name: both positions fire and both ask to be run
        // again, with or without the fix
        {
            auto jv = invoke::invoke(alice);
            jv[jss::HookName] = kHookName;
            env(jv, fee(XRP(1)));
            env.close();
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 2);
            BEAST_EXPECT(weak == 2);
        }
    }

    void
    testHookOnPosition(FeatureBitset features)
    {
        testcase("position excluded by HookOn is not run again as weak");
        using namespace test::jtx;
        bool const fixed = features[fixNamedHooksAgainAsWeak];

        Env env{*this, features};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);

        TestHook hook_wasm = wasm[
            R"[test.hook](
            #include <stdint.h>
            extern int32_t _g       (uint32_t id, uint32_t maxiter);
            extern int64_t accept   (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t rollback (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t hook_again (void);
            #define PREREQUISITE_NOT_MET	(-9)
            #define ALREADY_SET (-8)
            int64_t hook(uint32_t r)
            {
                _g(1,1);

                if (r > 0)
                {
                    if (hook_again() != PREREQUISITE_NOT_MET)
                        return rollback(0,0,253);

                    return accept(0,0,1);
                }
                
                if (hook_again() != 1)
                    return rollback(0,0,254);
                               
                if (hook_again() != ALREADY_SET)
                    return rollback(0,0,255);
 
                return accept(0,0,0);
            }
        )[test.hook]"];

        // position 1 does not fire on Payment, position 2 fires on everything
        auto noPay = hso(hook_wasm);
        noPay[jss::HookOn] = kNoPaymentHookOn;
        auto const plain = hso(hook_wasm);
        install(env, alice, {noPay, plain});

        env(pay(alice, bob, XRP(1)), fee(XRP(1)));
        env.close();
        {
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 1);
            // before the fix the excluded position is run again as weak
            BEAST_EXPECT(weak == (fixed ? 1 : 2));
        }

        // a transaction type that both positions fire on
        env(invoke::invoke(alice), fee(XRP(1)));
        env.close();
        {
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 2);
            BEAST_EXPECT(weak == 2);
        }
    }

    void
    testNormalAgainAsWeak(FeatureBitset features)
    {
        testcase("again as weak still works");
        using namespace test::jtx;

        Env env{*this, features};
        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);

        TestHook hook_wasm = wasm[
            R"[test.hook](
            #include <stdint.h>
            extern int32_t _g       (uint32_t id, uint32_t maxiter);
            extern int64_t accept   (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t rollback (uint32_t read_ptr, uint32_t read_len, int64_t error_code);
            extern int64_t hook_again (void);
            #define PREREQUISITE_NOT_MET	(-9)
            #define ALREADY_SET (-8)
            int64_t hook(uint32_t r)
            {
                _g(1,1);

                if (r > 0)
                {
                    if (hook_again() != PREREQUISITE_NOT_MET)
                        return rollback(0,0,253);

                    return accept(0,0,1);
                }
                
                if (hook_again() != 1)
                    return rollback(0,0,254);
                               
                if (hook_again() != ALREADY_SET)
                    return rollback(0,0,255);
 
                return accept(0,0,0);
            }
        )[test.hook]"];

        // a single hook
        install(env, alice, {hso(hook_wasm)});
        env(pay(alice, bob, XRP(1)), fee(XRP(1)));
        env.close();
        {
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 1);
            BEAST_EXPECT(weak == 1);
        }

        // the same hook at two positions, both fire and both ask again
        install(
            env,
            alice,
            {hso(hook_wasm, overrideFlag), hso(hook_wasm, overrideFlag)});
        env(pay(alice, bob, XRP(1)), fee(XRP(1)));
        env.close();
        {
            auto const [strong, weak] = executions(env);
            BEAST_EXPECT(strong == 2);
            BEAST_EXPECT(weak == 2);
        }
    }

public:
    void
    run() override
    {
        using namespace test::jtx;
        auto const sa = supported_amendments();
        for (auto const& features : {sa - fixNamedHooksAgainAsWeak, sa})
        {
            testNamedPosition(features);
            testHookOnPosition(features);
            testNormalAgainAsWeak(features);
        }
    }
};

BEAST_DEFINE_TESTSUITE(NamedHooksAgainAsWeak, app, ripple);

}  // namespace test
}  // namespace ripple
