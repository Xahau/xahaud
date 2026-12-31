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
#include <test/jtx/envconfig.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/misc/AccountIndexer.h>
#include <xrpld/core/Config.h>
#include <xrpl/protocol/AccountNumber.h>
#include <xrpl/protocol/jss.h>

#include <chrono>
#include <memory>
#include <string>
#include <thread>

namespace ripple {
namespace test {

class AccountByIndex_test : public beast::unit_test::suite
{
    static std::unique_ptr<Config>
    indexConfig()
    {
        auto cfg = jtx::envconfig();
        cfg->ACCOUNT_INDEX = true;
        return cfg;
    }

    // Indexing happens on the indexer's own thread: wait for it to reach the
    // validated ledger.
    static bool
    waitForIndex(jtx::Env& env)
    {
        using namespace std::chrono_literals;
        auto const ledger = env.app().getLedgerMaster().getValidatedLedger();
        if (!ledger)
            return false;
        for (int i = 0; i < 2000; ++i)
        {
            auto const s = env.app().getAccountIndexer().status();
            if (s.built && s.indexedSeq >= ledger->info().seq)
                return true;
            std::this_thread::sleep_for(10ms);
        }
        return false;
    }

    template <class T>
    static Json::Value
    query(jtx::Env& env, Json::StaticString const& field, T const& value)
    {
        Json::Value params(Json::objectValue);
        params[field] = value;
        return env.rpc(
            "json", "account_by_index", to_string(params))[jss::result];
    }

    void
    testParams()
    {
        testcase("parameters");
        using namespace jtx;
        Env env{*this, indexConfig()};

        // Neither selector, then both.
        for (auto const* params :
             {"{}", R"({"account_index": "0", "account_number": "0"})"})
        {
            auto const r = env.rpc("json", "account_by_index", params);
            BEAST_EXPECTS(
                r[jss::result][jss::error] == "invalidParams", params);
        }

        for (auto const* bad : {"", "0x1", "g", "-1", "11111111111111111"})
            BEAST_EXPECTS(
                query(env, jss::account_index, bad)[jss::error] ==
                    "invalidParams",
                bad);
        for (auto const* bad :
             {"", "beef", "01", "1 000", "-1", "18446744073709551616"})
            BEAST_EXPECTS(
                query(env, jss::account_number, bad)[jss::error] ==
                    "invalidParams",
                bad);
        for (auto const& field : {jss::account_index, jss::account_number})
        {
            BEAST_EXPECT(query(env, field, -1)[jss::error] == "invalidParams");
            BEAST_EXPECT(query(env, field, 1.5)[jss::error] == "invalidParams");
            BEAST_EXPECT(
                query(env, field, true)[jss::error] == "invalidParams");
        }
    }

    void
    testDisabled()
    {
        testcase("disabled");
        using namespace jtx;
        Env env{*this};
        Account const alice{"alice"};
        env.fund(XRP(1000), alice);
        env.close();

        BEAST_EXPECT(!env.app().getAccountIndexer().enabled());
        BEAST_EXPECT(
            query(env, jss::account_index, "0")[jss::error] == "notEnabled");
    }

    void
    testLookup()
    {
        testcase("lookup");
        using namespace jtx;
        Env env{*this, indexConfig()};
        auto& indexer = env.app().getAccountIndexer();
        BEAST_EXPECT(indexer.enabled());

        // Finish the initial scan first, so that the accounts below are
        // indexed from metadata. That includes AccountIndex 0, which
        // metadata omits because it is the default value.
        BEAST_EXPECT(waitForIndex(env));
        BEAST_EXPECT(indexer.status().count == 0);
        BEAST_EXPECT(
            query(env, jss::account_index, "0")[jss::error] == "actNotFound");

        Account const alice{"alice"}, bob{"bob"}, carol{"carol"};
        // noripple: the AccountSet that fund() otherwise sends would modify
        // the new account, and so put AccountIndex 0 in the metadata.
        env.fund(XRP(1000), noripple(alice, bob));
        env.close();
        env.fund(XRP(1000), noripple(carol));
        env.close();
        BEAST_EXPECT(waitForIndex(env));
        BEAST_EXPECT(indexer.status().count == 3);

        std::uint64_t expected = 0;
        for (auto const& account : {alice, bob, carol})
        {
            auto const sle = env.le(account);
            if (!BEAST_EXPECT(sle && sle->isFieldPresent(sfAccountIndex)))
                continue;
            auto const index = sle->getFieldU64(sfAccountIndex);
            BEAST_EXPECT(index == expected++);
            auto const number = accountNumber::make(index, account.id());
            if (!BEAST_EXPECT(number))
                continue;
            auto const numberStr = accountNumber::toString(*number);

            // account_info shows the number.
            Json::Value params(Json::objectValue);
            params[jss::account] = account.human();
            auto const info = env.rpc(
                "json", "account_info", to_string(params))[jss::result];
            BEAST_EXPECT(info[jss::account_number] == numberStr);

            // Every form of either selector gives the same answer. The
            // indices here are below 10: hex and decimal look the same.
            auto const small = static_cast<unsigned>(index);
            for (auto const& r :
                 {query(env, jss::account_index, std::to_string(index)),
                  query(env, jss::account_index, small),
                  query(env, jss::account_number, numberStr),
                  query(
                      env,
                      jss::account_number,
                      static_cast<unsigned>(*number))})
            {
                BEAST_EXPECT(r[jss::account] == account.human());
                BEAST_EXPECT(r[jss::account_index] == std::to_string(index));
                BEAST_EXPECT(r[jss::account_number] == numberStr);
                BEAST_EXPECT(r[jss::account_count] == "3");
                BEAST_EXPECT(r[jss::validated] == true);
            }

            // Wrong check digits.
            auto const s = accountNumber::split(*number);
            auto const wrong = s.index * accountNumber::checkModulus +
                (s.check + 1) % accountNumber::checkModulus;
            BEAST_EXPECT(
                query(
                    env,
                    jss::account_number,
                    accountNumber::toString(wrong))[jss::error] ==
                "actNumberMismatch");
        }

        // Past the end.
        BEAST_EXPECT(
            query(env, jss::account_index, "3")[jss::error] == "actNotFound");
        BEAST_EXPECT(
            query(env, jss::account_index, "ffffffffffffffff")[jss::error] ==
            "actNotFound");
        BEAST_EXPECT(
            query(env, jss::account_number, "3000")[jss::error] ==
            "actNotFound");
    }

public:
    void
    run() override
    {
        testParams();
        testDisabled();
        testLookup();
    }
};

BEAST_DEFINE_TESTSUITE(AccountByIndex, rpc, ripple);

}  // namespace test
}  // namespace ripple
