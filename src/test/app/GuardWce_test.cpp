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
#include <test/jtx/hook.h>
#include <xrpld/app/hook/applyHook.h>
#include <xrpl/hook/Enum.h>
#include <xrpl/hook/Guard.h>
#include <xrpl/protocol/Indexes.h>

#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace ripple {
namespace test {

// Worst case execution (WCE) accounting in the hook guard checker, before and
// after fixGuardWce.
class GuardWce_test : public beast::unit_test::suite
{
    static constexpr uint64_t rulesBefore =
        hook_api::GuardRuleFix20250131 | hook_api::GuardRuleDepth32;
    static constexpr uint64_t rulesAfter = rulesBefore | hook_api::GuardRuleWce;

    static void
    uleb(std::vector<uint8_t>& out, uint64_t v)
    {
        do
        {
            uint8_t b = v & 0x7FU;
            v >>= 7;
            if (v)
                b |= 0x80U;
            out.push_back(b);
        } while (v);
    }

    static void
    sleb(std::vector<uint8_t>& out, int64_t v)
    {
        while (true)
        {
            uint8_t const b = v & 0x7FU;
            v >>= 7;
            if ((v == 0 && !(b & 0x40U)) || (v == -1 && (b & 0x40U)))
            {
                out.push_back(b);
                return;
            }
            out.push_back(b | 0x80U);
        }
    }

    // loop (empty block type) followed by the guard prologue
    // i32.const id, i32.const maxiter, call _g (function 0), and a drop of
    // _g's result when the code has to be valid webassembly
    static void
    guardedLoop(
        std::vector<uint8_t>& out,
        int32_t id,
        int32_t maxiter,
        bool drop = false)
    {
        out.insert(out.end(), {0x03, 0x40, 0x41});
        sleb(out, id);
        out.push_back(0x41);
        sleb(out, maxiter);
        out.insert(out.end(), {0x10, 0x00});
        if (drop)
            out.push_back(0x1A);
    }

    // run the guard checker over one function body (its expression only)
    static std::optional<uint64_t>
    wceOf(std::vector<uint8_t> const& expr, uint64_t rules, std::string& log)
    {
        std::stringstream ss;
        auto const result = check_guard(
            expr, 0, 0, static_cast<int>(expr.size()), 0, 0, ss, "", rules);
        log = ss.str();
        return result;
    }

    static std::optional<uint64_t>
    wceOf(std::vector<uint8_t> const& expr, uint64_t rules)
    {
        std::string log;
        return wceOf(expr, rules, log);
    }

    // a minimal hook: imports _g, declares one page of memory and exports
    // int64_t hook(uint32_t) with the given expression as its body
    static std::vector<uint8_t>
    makeHook(std::vector<uint8_t> const& expr)
    {
        std::vector<uint8_t> wasm = {
            0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
        auto const section = [&](uint8_t id,
                                 std::vector<uint8_t> const& contents) {
            wasm.push_back(id);
            uleb(wasm, contents.size());
            wasm.insert(wasm.end(), contents.begin(), contents.end());
        };
        // types: (i32, i32) -> i32 for _g, (i32) -> i64 for hook
        section(
            0x01,
            {0x02,
             0x60,
             0x02,
             0x7F,
             0x7F,
             0x01,
             0x7F,
             0x60,
             0x01,
             0x7F,
             0x01,
             0x7E});
        section(0x02, {0x01, 0x03, 'e', 'n', 'v', 0x02, '_', 'g', 0x00, 0x00});
        section(0x03, {0x01, 0x01});
        section(0x05, {0x01, 0x00, 0x01});
        section(0x07, {0x01, 0x04, 'h', 'o', 'o', 'k', 0x00, 0x01});
        std::vector<uint8_t> body = {0x00};  // no locals
        body.insert(body.end(), expr.begin(), expr.end());
        std::vector<uint8_t> code = {0x01};
        uleb(code, body.size());
        code.insert(code.end(), body.begin(), body.end());
        section(0x0A, code);
        return wasm;
    }

    void
    testNestedLoopTruncation()
    {
        testcase("Nested loop WCE is not truncated");

        // _g(1, 21844) { _g(2, 43687) { } }
        // root: loop, end = 2; outer body: loop, end = 2; inner body: end = 1
        std::vector<uint8_t> expr;
        guardedLoop(expr, 1, 21844);
        guardedLoop(expr, 2, 43687);
        expr.insert(expr.end(), {0x0B, 0x0B, 0x0B});

        // Before: 2 + (2 + floor(1 * 43687 / 21844)) * 21844 = 65534, which
        // is under the 65535 limit although the hook can run
        // 2 + 2 * 21844 + 1 * 43687 = 87377 instructions without its guard
        // prologues.
        auto const before = wceOf(expr, rulesBefore);
        BEAST_EXPECT(before && *before == 65534);

        // After: 2 + (2 + 3) * 21844 + (1 + 3) * 43687 = 283970
        std::string log;
        BEAST_EXPECT(!wceOf(expr, rulesAfter, log));
        BEAST_EXPECT(log.find("283970") != std::string::npos);
        BEAST_EXPECT(log.find("exceed 65535") != std::string::npos);

        // a small nested case is computed exactly:
        // _g(1, 3) { _g(2, 5) { } } = 2 + (2 + 3) * 3 + (1 + 3) * 5 = 37
        // where truncation gave 2 + (2 + floor(5 / 3)) * 3 = 11
        std::vector<uint8_t> small;
        guardedLoop(small, 1, 3);
        guardedLoop(small, 2, 5);
        small.insert(small.end(), {0x0B, 0x0B, 0x0B});
        auto const smallBefore = wceOf(small, rulesBefore);
        BEAST_EXPECT(smallBefore && *smallBefore == 11);
        auto const smallAfter = wceOf(small, rulesAfter);
        BEAST_EXPECT(smallAfter && *smallAfter == 37);

        // an inner bound below the outer bound: the inner body runs at most
        // 4 times in total. _g(1, 7) { nop nop _g(2, 4) { nop } } is
        // 2 + (4 + 3) * 7 + (2 + 3) * 4 = 71
        std::vector<uint8_t> lower;
        guardedLoop(lower, 1, 7);
        lower.insert(lower.end(), {0x01, 0x01});
        guardedLoop(lower, 2, 4);
        lower.insert(lower.end(), {0x01, 0x0B, 0x0B, 0x0B});
        auto const lowerAfter = wceOf(lower, rulesAfter);
        BEAST_EXPECT(lowerAfter && *lowerAfter == 71);

        // blocks that are not loops run as often as the block around them:
        // _g(1, 10) { block { nop } } = 2 + (2 + 3) * 10 + 2 * 10 = 72
        std::vector<uint8_t> inner;
        guardedLoop(inner, 1, 10);
        inner.insert(inner.end(), {0x02, 0x40, 0x01, 0x0B, 0x0B, 0x0B});
        auto const innerAfter = wceOf(inner, rulesAfter);
        BEAST_EXPECT(innerAfter && *innerAfter == 72);
    }

    void
    testGuardPrologueCounted()
    {
        testcase("Guard prologue is counted in each loop iteration");

        // _g(1, 10) { } : root loop, end = 2; loop body: end = 1
        std::vector<uint8_t> expr;
        guardedLoop(expr, 1, 10);
        expr.insert(expr.end(), {0x0B, 0x0B});

        // before: 2 + 1 * 10
        auto const before = wceOf(expr, rulesBefore);
        BEAST_EXPECT(before && *before == 12);

        // after: 2 + (1 + 3) * 10, the i32.const, i32.const, call _g
        // prologue runs on every iteration
        auto const after = wceOf(expr, rulesAfter);
        BEAST_EXPECT(after && *after == 42);

        // code without loops is unchanged: nop nop end
        std::vector<uint8_t> flat = {0x01, 0x01, 0x0B};
        BEAST_EXPECT(wceOf(flat, rulesBefore) == wceOf(flat, rulesAfter));
        BEAST_EXPECT(wceOf(flat, rulesAfter) == 3);
    }

    void
    testMaxGuardCalls()
    {
        testcase("Guard call limit is 1024");

        auto const loops = [](int count) {
            std::vector<uint8_t> expr;
            for (int i = 0; i < count; ++i)
            {
                guardedLoop(expr, i + 1, 1);
                expr.push_back(0x0B);
            }
            expr.push_back(0x0B);
            return expr;
        };

        // before: one more guard call than the limit was allowed
        BEAST_EXPECT(wceOf(loops(1024), rulesBefore));
        BEAST_EXPECT(wceOf(loops(1025), rulesBefore));
        BEAST_EXPECT(!wceOf(loops(1026), rulesBefore));

        // after: exactly 1024
        BEAST_EXPECT(wceOf(loops(1024), rulesAfter));
        std::string log;
        BEAST_EXPECT(!wceOf(loops(1025), rulesAfter, log));
        BEAST_EXPECT(log.find("Too many guard calls") != std::string::npos);

        // the same limit for _g called outside a loop prologue:
        // i32.const 1, i32.const 1, call _g, drop
        auto const calls = [](int count) {
            std::vector<uint8_t> expr;
            for (int i = 0; i < count; ++i)
                expr.insert(
                    expr.end(), {0x41, 0x01, 0x41, 0x01, 0x10, 0x00, 0x1A});
            expr.push_back(0x0B);
            return expr;
        };
        BEAST_EXPECT(wceOf(calls(1025), rulesBefore));
        BEAST_EXPECT(wceOf(calls(1024), rulesAfter));
        BEAST_EXPECT(!wceOf(calls(1025), rulesAfter));
    }

    void
    testAmendment(FeatureBitset features)
    {
        testcase("SetHook with and without fixGuardWce");
        using namespace jtx;

        // _g(1, 16382) { drop _g(2, 8195) { drop } } i64.const 0
        // root: loop, i64.const, end = 3; outer: drop, loop, end = 3;
        // inner: drop, end = 2.
        // Before: 3 + (3 + floor(2 * 8195 / 16382)) * 16382 = 65531
        // After: 3 + (3 + 3) * 16382 + (2 + 3) * 8195 = 139270
        std::vector<uint8_t> expr;
        guardedLoop(expr, 1, 16382, true);
        guardedLoop(expr, 2, 8195, true);
        expr.insert(expr.end(), {0x0B, 0x0B, 0x42, 0x00, 0x0B});
        auto const wasm = makeHook(expr);

        // a hook that is accepted either way, with a single loop:
        // _g(1, 100) { drop } i64.const 0
        // Before: 3 + 2 * 100 = 203. After: 3 + (2 + 3) * 100 = 503
        std::vector<uint8_t> okExpr;
        guardedLoop(okExpr, 1, 100, true);
        okExpr.insert(okExpr.end(), {0x0B, 0x42, 0x00, 0x0B});
        auto const okWasm = makeHook(okExpr);
        auto const okHash =
            sha512Half_s(ripple::Slice(okWasm.data(), okWasm.size()));

        auto const alice = Account{"alice"};
        auto const bob = Account{"bob"};

        for (bool const withFix : {false, true})
        {
            Env env{
                *this,
                withFix ? features | fixGuardWce : features - fixGuardWce};
            env.fund(XRP(10000), alice, bob);
            env.close();

            env(ripple::test::jtx::hook(alice, {{hso(wasm)}}, 0),
                fee(100'000'000),
                ter(withFix ? TER{temMALFORMED} : TER{tesSUCCESS}));
            env.close();

            env(ripple::test::jtx::hook(bob, {{hso(okWasm)}}, 0),
                fee(100'000'000),
                ter(tesSUCCESS));
            env.close();

            // the definition is charged for the worst case the checker found
            auto const def = env.le(keylet::hookDefinition(okHash));
            BEAST_EXPECT(def);
            if (def)
                BEAST_EXPECT(
                    def->getFieldAmount(sfFee) ==
                    STAmount{XRPAmount{
                        hook::computeExecutionFee(withFix ? 503 : 203)}});
        }
    }

public:
    void
    run() override
    {
        using namespace test::jtx;
        testNestedLoopTruncation();
        testGuardPrologueCounted();
        testMaxGuardCalls();
        testAmendment(supported_amendments());
    }
};

BEAST_DEFINE_TESTSUITE(GuardWce, app, ripple);

}  // namespace test
}  // namespace ripple
