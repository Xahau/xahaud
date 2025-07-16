//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012-2016 Ripple Labs Inc.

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

#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/misc/AmendmentTable.h>
#include <xrpld/rpc/Context.h>
#include <xrpld/rpc/handlers/Handlers.h>

#include <xrpl/basics/chrono.h>
#include <xrpl/beast/insight/NullCollector.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/json/json_reader.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/resource/Consumer.h>
#include <xrpl/resource/Fees.h>

namespace ripple {

namespace test {

class ServerDefinitions_test : public beast::unit_test::suite
{
public:
    static Json::Value
    loadJson(std::string content)
    {
        // If the string is empty, return an empty Json::Value
        if (content.empty())
        {
            std::cout << "JSON string was empty"
                      << "\n";
            return {};
        }

        Json::Value jsonValue;
        Json::Reader reader;
        reader.parse(content, jsonValue);
        return jsonValue;
    }

    void
    testDefinitions(FeatureBitset features)
    {
        testcase("Definitions");

        using namespace test::jtx;

        Env env(*this);
        auto const result = env.rpc("server_definitions");
        {
            BEAST_EXPECT(!result[jss::result].isMember(jss::error));
            BEAST_EXPECT(result[jss::result].isMember(jss::FIELDS));
            BEAST_EXPECT(result[jss::result].isMember(jss::LEDGER_ENTRY_TYPES));
            BEAST_EXPECT(
                result[jss::result].isMember(jss::TRANSACTION_RESULTS));
            BEAST_EXPECT(result[jss::result].isMember(jss::TRANSACTION_TYPES));
            BEAST_EXPECT(result[jss::result].isMember(jss::TRANSACTION_FLAGS));
            BEAST_EXPECT(
                result[jss::result].isMember(jss::TRANSACTION_FLAGS_INDICES));
            BEAST_EXPECT(result[jss::result].isMember(jss::TYPES));
            BEAST_EXPECT(result[jss::result].isMember(jss::hash));
            BEAST_EXPECT(result[jss::result][jss::status] == "success");
        }

        // check exception SFields
        {
            auto const fieldExists = [&](std::string name) {
                for (auto& field : result[jss::result][jss::FIELDS])
                {
                    if (field[0u].asString() == name)
                    {
                        return true;
                    }
                }
                return false;
            };
            BEAST_EXPECT(fieldExists("Generic"));
            BEAST_EXPECT(fieldExists("Invalid"));
            BEAST_EXPECT(fieldExists("ObjectEndMarker"));
            BEAST_EXPECT(fieldExists("ArrayEndMarker"));
            BEAST_EXPECT(fieldExists("taker_gets_funded"));
            BEAST_EXPECT(fieldExists("taker_pays_funded"));
            BEAST_EXPECT(fieldExists("hash"));
            BEAST_EXPECT(fieldExists("index"));
        }

        // verify no duplicate field names in FIELDS array
        {
            std::set<std::string> fieldNames;
            for (auto const& field : result[jss::result][jss::FIELDS])
            {
                auto const name = field[0u].asString();
                BEAST_EXPECT(fieldNames.insert(name).second);
            }
        }

        // hook api, keylet types and return codes
        {
            auto const& hook = result[jss::result][jss::HOOK];
            BEAST_EXPECT(hook.isMember(jss::API));
            BEAST_EXPECT(hook.isMember(jss::KEYLET_TYPES));
            BEAST_EXPECT(hook.isMember(jss::RETURN_CODES));

            auto const& accept = hook[jss::API]["accept"];
            BEAST_EXPECT(accept["return"] == "int64_t");
            BEAST_EXPECT(accept["params"].size() == 3);
            BEAST_EXPECT(accept["params"][0u][jss::type] == "uint32_t");
            BEAST_EXPECT(accept["params"][0u][jss::name] == "read_ptr");
            BEAST_EXPECT(accept["params"][2u][jss::type] == "int64_t");
            BEAST_EXPECT(accept["params"][2u][jss::name] == "error_code");
            BEAST_EXPECT(!accept.isMember("amendment"));

            auto const& burden = hook[jss::API]["etxn_burden"];
            BEAST_EXPECT(burden["params"].size() == 0);

            auto const& xpop = hook[jss::API]["xpop_slot"];
            BEAST_EXPECT(xpop["amendment"] == "HooksUpdate1");

            BEAST_EXPECT(hook[jss::KEYLET_TYPES]["HOOK"] == 1);
            BEAST_EXPECT(hook[jss::KEYLET_TYPES]["MANIFEST"] == 37);
            BEAST_EXPECT(hook[jss::RETURN_CODES]["SUCCESS"] == 0);
            BEAST_EXPECT(hook[jss::RETURN_CODES]["INVALID_FLOAT"] == -10024);
            BEAST_EXPECT(hook[jss::RETURN_CODES]["TOO_MANY_NAMESPACES"] == -45);
        }
    }

    void
    testDefinitionsHash(FeatureBitset features)
    {
        testcase("Definitions Hash");

        using namespace test::jtx;
        // test providing the same hash
        {
            Env env(*this, features);
            auto const firstResult = env.rpc("server_definitions");
            auto const hash = firstResult[jss::result][jss::hash].asString();
            Json::Value params;
            params[jss::hash] = hash;
            auto const result =
                env.rpc("json", "server_definitions", to_string(params));
            BEAST_EXPECT(!result[jss::result].isMember(jss::error));
            BEAST_EXPECT(result[jss::result][jss::status] == "success");
            BEAST_EXPECT(!result[jss::result].isMember(jss::FIELDS));
            BEAST_EXPECT(
                !result[jss::result].isMember(jss::LEDGER_ENTRY_TYPES));
            BEAST_EXPECT(
                !result[jss::result].isMember(jss::TRANSACTION_RESULTS));
            BEAST_EXPECT(!result[jss::result].isMember(jss::TRANSACTION_TYPES));
            BEAST_EXPECT(!result[jss::result].isMember(jss::TRANSACTION_FLAGS));
            BEAST_EXPECT(
                !result[jss::result].isMember(jss::TRANSACTION_FLAGS_INDICES));
            BEAST_EXPECT(!result[jss::result].isMember(jss::TYPES));
            BEAST_EXPECT(!result[jss::result].isMember(jss::HOOK));
            BEAST_EXPECT(result[jss::result].isMember(jss::hash));
        }

        // test providing a different hash
        {
            Env env(*this, features);
            std::string const hash =
                "54296160385A27154BFA70A239DD8E8FD4CC2DB7BA32D970BA3A5B132CF749"
                "D1";
            Json::Value params;
            params[jss::hash] = hash;
            auto const result =
                env.rpc("json", "server_definitions", to_string(params));
            BEAST_EXPECT(!result[jss::result].isMember(jss::error));
            BEAST_EXPECT(result[jss::result][jss::status] == "success");
            BEAST_EXPECT(result[jss::result].isMember(jss::FIELDS));
            BEAST_EXPECT(result[jss::result].isMember(jss::LEDGER_ENTRY_TYPES));
            BEAST_EXPECT(
                result[jss::result].isMember(jss::TRANSACTION_RESULTS));
            BEAST_EXPECT(result[jss::result].isMember(jss::TRANSACTION_TYPES));
            BEAST_EXPECT(result[jss::result].isMember(jss::TRANSACTION_FLAGS));
            BEAST_EXPECT(
                result[jss::result].isMember(jss::TRANSACTION_FLAGS_INDICES));
            BEAST_EXPECT(result[jss::result].isMember(jss::TYPES));
            BEAST_EXPECT(result[jss::result].isMember(jss::HOOK));
            BEAST_EXPECT(result[jss::result].isMember(jss::hash));
        }
    }

    // Before a ledger is validated: the definitions without features.
    void
    testNoValidatedLedger()
    {
        testcase("No validated ledger");

        using namespace test::jtx;
        Env env{*this};

        auto const call = [&env](LedgerMaster& lm, Json::Value const& params) {
            Resource::Charge loadType = Resource::feeMediumBurdenRPC;
            Resource::Consumer consumer;
            RPC::JsonContext context{
                {env.app().journal("RPCHandler"),
                 env.app(),
                 loadType,
                 env.app().getOPs(),
                 lm,
                 consumer,
                 Role::USER,
                 {},
                 {},
                 RPC::apiVersionIfUnspecified},
                params,
                {}};
            return doServerDefinitions(context);
        };

        // Same thread first with a validated ledger, so the features cached
        // by that call must not leak into the one below.
        auto const synced =
            call(env.app().getLedgerMaster(), Json::objectValue);
        BEAST_EXPECT(synced.isMember(jss::features));

        // A LedgerMaster that has never validated a ledger.
        LedgerMaster lm(
            env.app(),
            stopwatch(),
            beast::insight::NullCollector::New(),
            env.app().journal("LedgerMaster"));
        if (!BEAST_EXPECT(lm.getValidatedLedger() == nullptr))
            return;

        auto const jv = call(lm, Json::objectValue);
        BEAST_EXPECT(!jv.isMember(jss::error));
        BEAST_EXPECT(jv.isMember(jss::FIELDS));
        BEAST_EXPECT(!jv.isMember(jss::features));
        BEAST_EXPECT(jv[jss::hash] == getStaticServerDefinitions()[jss::hash]);
        BEAST_EXPECT(jv[jss::hash] != synced[jss::hash]);

        // Polling with that hash: only the hash until a ledger is validated,
        // then the full response with features.
        Json::Value params = Json::objectValue;
        params[jss::hash] = jv[jss::hash];

        auto const unchanged = call(lm, params);
        BEAST_EXPECT(unchanged[jss::hash] == jv[jss::hash]);
        BEAST_EXPECT(!unchanged.isMember(jss::FIELDS));
        BEAST_EXPECT(!unchanged.isMember(jss::features));

        auto const changed = call(env.app().getLedgerMaster(), params);
        BEAST_EXPECT(changed[jss::hash] == synced[jss::hash]);
        BEAST_EXPECT(changed.isMember(jss::FIELDS));
        BEAST_EXPECT(changed.isMember(jss::features));
    }

    void
    testNoParams(FeatureBitset features)
    {
        testcase("Default Env: config-forced, none on-ledger");

        using namespace test::jtx;
        // using supported_amendments() to test voting behavior (like
        // Supported::no)
        Env env{*this, supported_amendments()};

        std::map<std::string, VoteBehavior> const& votes =
            ripple::detail::supportedAmendments();

        auto jrr = env.rpc("server_definitions")[jss::result];
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;
        for (auto const& feature : jrr[jss::features])
        {
            if (!BEAST_EXPECT(feature.isMember(jss::name)))
                return;
            bool expectVeto =
                (votes.at(feature[jss::name].asString()) ==
                 VoteBehavior::DefaultNo);
            bool expectObsolete =
                (votes.at(feature[jss::name].asString()) ==
                 VoteBehavior::Obsolete);
            BEAST_EXPECTS(
                feature.isMember(jss::enabled) &&
                    feature[jss::enabled].asBool(),
                feature[jss::name].asString() + " enabled");
            BEAST_EXPECTS(
                feature.isMember(jss::ledger_enabled) &&
                    !feature[jss::ledger_enabled].asBool(),
                feature[jss::name].asString() + " ledger_enabled");
            BEAST_EXPECTS(
                feature.isMember(jss::vetoed) &&
                    feature[jss::vetoed].isBool() == !expectObsolete &&
                    (!feature[jss::vetoed].isBool() ||
                     feature[jss::vetoed].asBool() == expectVeto) &&
                    (feature[jss::vetoed].isBool() ||
                     feature[jss::vetoed].asString() == "Obsolete"),
                feature[jss::name].asString() + " vetoed");
            BEAST_EXPECTS(
                feature.isMember(jss::supported) &&
                    feature[jss::supported].asBool(),
                feature[jss::name].asString() + " supported");
        }
    }

    void
    testSomeEnabled(FeatureBitset features)
    {
        testcase("Two config-forced, none on-ledger");

        using namespace test::jtx;
        Env env{
            *this, FeatureBitset(featureDepositAuth, featureDepositPreauth)};

        std::map<std::string, VoteBehavior> const& votes =
            ripple::detail::supportedAmendments();

        auto jrr = env.rpc("server_definitions")[jss::result];
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;
        for (auto it = jrr[jss::features].begin();
             it != jrr[jss::features].end();
             ++it)
        {
            uint256 id;
            (void)id.parseHex(it.key().asString().c_str());
            if (!BEAST_EXPECT((*it).isMember(jss::name)))
                return;
            bool const expectOnLedger =
                env.app().getAmendmentTable().isEnabled(id);
            bool const expectForced =
                id == featureDepositAuth || id == featureDepositPreauth;
            bool expectSupported =
                env.app().getAmendmentTable().isSupported(id);
            bool expectVeto =
                (votes.at((*it)[jss::name].asString()) ==
                 VoteBehavior::DefaultNo);
            bool expectObsolete =
                (votes.at((*it)[jss::name].asString()) ==
                 VoteBehavior::Obsolete);
            BEAST_EXPECTS(
                (*it).isMember(jss::enabled) &&
                    (*it)[jss::enabled].asBool() ==
                        (expectOnLedger || expectForced),
                (*it)[jss::name].asString() + " enabled");
            BEAST_EXPECTS(
                (*it).isMember(jss::ledger_enabled) &&
                    (*it)[jss::ledger_enabled].asBool() == expectOnLedger,
                (*it)[jss::name].asString() + " ledger_enabled");
            if (expectOnLedger)
                BEAST_EXPECTS(
                    !(*it).isMember(jss::vetoed),
                    (*it)[jss::name].asString() + " vetoed");
            else
                BEAST_EXPECTS(
                    (*it).isMember(jss::vetoed) &&
                        (*it)[jss::vetoed].isBool() == !expectObsolete &&
                        (!(*it)[jss::vetoed].isBool() ||
                         (*it)[jss::vetoed].asBool() == expectVeto) &&
                        ((*it)[jss::vetoed].isBool() ||
                         (*it)[jss::vetoed].asString() == "Obsolete"),
                    (*it)[jss::name].asString() + " vetoed");
            BEAST_EXPECTS(
                (*it).isMember(jss::supported) &&
                    (*it)[jss::supported].asBool() == expectSupported,
                (*it)[jss::name].asString() + " supported");
        }
    }

    void
    testWithMajorities(FeatureBitset features)
    {
        testcase("With Majorities");

        using namespace test::jtx;
        // using supported_amendments() to test voting behavior
        Env env{*this, envconfig(validator, ""), supported_amendments()};

        auto jrr = env.rpc("server_definitions")[jss::result];
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;

        // at this point, there are no majorities so no fields related to
        // amendment voting
        for (auto const& feature : jrr[jss::features])
        {
            if (!BEAST_EXPECT(feature.isMember(jss::name)))
                return;
            BEAST_EXPECTS(
                !feature.isMember(jss::majority),
                feature[jss::name].asString() + " majority");
            BEAST_EXPECTS(
                !feature.isMember(jss::count),
                feature[jss::name].asString() + " count");
            BEAST_EXPECTS(
                !feature.isMember(jss::threshold),
                feature[jss::name].asString() + " threshold");
            BEAST_EXPECTS(
                !feature.isMember(jss::validations),
                feature[jss::name].asString() + " validations");
            BEAST_EXPECTS(
                !feature.isMember(jss::vote),
                feature[jss::name].asString() + " vote");
        }

        auto majorities = getMajorityAmendments(*env.closed());
        if (!BEAST_EXPECT(majorities.empty()))
            return;

        // close ledgers until the amendments show up.
        for (auto i = 0; i <= 256; ++i)
        {
            env.close();
            majorities = getMajorityAmendments(*env.closed());
            if (!majorities.empty())
                break;
        }

        // There should be at least 5 amendments.  Don't do exact comparison
        // to avoid maintenance as more amendments are added in the future.
        BEAST_EXPECT(majorities.size() >= 5);
        std::map<std::string, VoteBehavior> const& votes =
            ripple::detail::supportedAmendments();

        jrr = env.rpc("server_definitions")[jss::result];
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;
        for (auto const& feature : jrr[jss::features])
        {
            if (!BEAST_EXPECT(feature.isMember(jss::name)))
                return;
            bool expectVeto =
                (votes.at(feature[jss::name].asString()) ==
                 VoteBehavior::DefaultNo);
            bool expectObsolete =
                (votes.at(feature[jss::name].asString()) ==
                 VoteBehavior::Obsolete);
            BEAST_EXPECTS(
                (expectVeto || expectObsolete) ^
                    feature.isMember(jss::majority),
                feature[jss::name].asString() + " majority");
            BEAST_EXPECTS(
                feature.isMember(jss::vetoed) &&
                    feature[jss::vetoed].isBool() == !expectObsolete &&
                    (!feature[jss::vetoed].isBool() ||
                     feature[jss::vetoed].asBool() == expectVeto) &&
                    (feature[jss::vetoed].isBool() ||
                     feature[jss::vetoed].asString() == "Obsolete"),
                feature[jss::name].asString() + " vetoed");
            BEAST_EXPECTS(
                feature.isMember(jss::count),
                feature[jss::name].asString() + " count");
            BEAST_EXPECTS(
                feature.isMember(jss::threshold),
                feature[jss::name].asString() + " threshold");
            BEAST_EXPECTS(
                feature.isMember(jss::validations),
                feature[jss::name].asString() + " validations");
            BEAST_EXPECT(
                feature[jss::count] ==
                ((expectVeto || expectObsolete) ? 0 : 1));
            BEAST_EXPECT(feature[jss::threshold] == 1);
            BEAST_EXPECT(feature[jss::validations] == 1);
            BEAST_EXPECTS(
                expectVeto || expectObsolete || feature[jss::majority] == 2540,
                "Majority: " + feature[jss::majority].asString());
        }
    }

    void
    testNonAdmin(FeatureBitset features)
    {
        testcase("Non-admin features");

        using namespace test::jtx;
        using namespace std::chrono_literals;
        // using supported_amendments() to test voting behavior
        Env env{
            *this, no_admin(envconfig(validator, "")), supported_amendments()};

        // Close ledgers until amendments have been voted on. Use a specific
        // consensus delay, because the ledger_accept RPC needs admin access.
        for (auto i = 0; i <= 256; ++i)
        {
            env.close(env.now() + 5s, 100ms);
            if (!getMajorityAmendments(*env.closed()).empty())
                break;
        }
        if (!BEAST_EXPECT(!getMajorityAmendments(*env.closed()).empty()))
            return;

        // The table holds vote details, which only an admin is shown.
        bool tableHasVotes = false;
        for (auto const& feature : env.app().getAmendmentTable().getJson(true))
        {
            if (feature.isMember(jss::vetoed) && feature.isMember(jss::count) &&
                feature.isMember(jss::validations) &&
                feature.isMember(jss::threshold))
                tableHasVotes = true;
        }
        BEAST_EXPECT(tableHasVotes);

        auto const jrr = env.rpc("server_definitions")[jss::result];
        BEAST_EXPECT(jrr.isMember(jss::hash));
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;

        bool sawMajority = false;
        for (auto const& feature : jrr[jss::features])
        {
            if (!BEAST_EXPECT(feature.isMember(jss::name)))
                return;
            auto const name = feature[jss::name].asString();
            BEAST_EXPECTS(feature.isMember(jss::enabled), name + " enabled");
            BEAST_EXPECTS(
                feature.isMember(jss::ledger_enabled),
                name + " ledger_enabled");
            BEAST_EXPECTS(
                feature.isMember(jss::supported), name + " supported");
            BEAST_EXPECTS(!feature.isMember(jss::vetoed), name + " vetoed");
            BEAST_EXPECTS(!feature.isMember(jss::count), name + " count");
            BEAST_EXPECTS(
                !feature.isMember(jss::validations), name + " validations");
            BEAST_EXPECTS(
                !feature.isMember(jss::threshold), name + " threshold");
            if (feature.isMember(jss::majority))
                sawMajority = true;
        }
        // Majorities are on-ledger, so they are shown to everyone.
        BEAST_EXPECT(sawMajority);
    }

    void
    testConfigForced(FeatureBitset features)
    {
        testcase("Config-forced features ([features] stanza)");

        using namespace test::jtx;

        auto const forced = featurePriceOracle;
        auto const forcedHex = to_string(forced);

        Env env{*this, FeatureBitset(forced)};

        auto jrr = env.rpc("server_definitions")[jss::result];
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;

        bool sawForced = false;
        for (auto it = jrr[jss::features].begin();
             it != jrr[jss::features].end();
             ++it)
        {
            auto const& f = *it;
            auto const name = f[jss::name].asString();

            if (!BEAST_EXPECTS(
                    f.isMember(jss::enabled) && f.isMember(jss::ledger_enabled),
                    name + " enabled/ledger_enabled"))
                return;

            BEAST_EXPECTS(
                !f[jss::ledger_enabled].asBool(), name + " ledger_enabled");

            if (it.key().asString() == forcedHex)
            {
                sawForced = true;
                BEAST_EXPECTS(f[jss::enabled].asBool(), name + " enabled");
            }
            else
            {
                BEAST_EXPECTS(!f[jss::enabled].asBool(), name + " enabled");
            }
        }
        BEAST_EXPECT(sawForced);
    }

    void
    testOnLedger(FeatureBitset features)
    {
        testcase("On-ledger plus one config-forced");

        using namespace test::jtx;

        // Veto XahauGenesis: FRESH would otherwise enable it via pseudo-tx.
        auto const forced = featurePriceOracle;
        auto const forcedHex = to_string(forced);

        Env env{
            *this,
            envconfig([](std::unique_ptr<Config> cfg) {
                cfg->START_UP = Config::FRESH;
                cfg->section(SECTION_VETO_AMENDMENTS)
                    .append(to_string(featureXahauGenesis) + " XahauGenesis");
                return cfg;
            }),
            FeatureBitset(forced)};

        auto jrr = env.rpc("server_definitions")[jss::result];
        if (!BEAST_EXPECT(jrr.isMember(jss::features)))
            return;

        bool sawOnLedger = false;
        bool sawForced = false;
        for (auto it = jrr[jss::features].begin();
             it != jrr[jss::features].end();
             ++it)
        {
            uint256 id;
            (void)id.parseHex(it.key().asString().c_str());
            auto const& f = *it;
            auto const name = f[jss::name].asString();

            if (!BEAST_EXPECTS(
                    f.isMember(jss::enabled) && f.isMember(jss::ledger_enabled),
                    name + " enabled/ledger_enabled"))
                return;

            bool const onLedger = env.app().getAmendmentTable().isEnabled(id);
            bool const isForced = it.key().asString() == forcedHex;

            BEAST_EXPECTS(
                f[jss::ledger_enabled].asBool() == onLedger,
                name + " ledger_enabled");
            BEAST_EXPECTS(
                f[jss::enabled].asBool() == (onLedger || isForced),
                name + " enabled");

            if (onLedger)
                sawOnLedger = true;
            if (isForced)
            {
                sawForced = true;
                BEAST_EXPECTS(!onLedger, name + " forced not on-ledger");
            }
        }
        BEAST_EXPECT(sawOnLedger);
        BEAST_EXPECT(sawForced);
    }

    void
    testServerFeatures(FeatureBitset features)
    {
        testNoParams(features);
        testSomeEnabled(features);
        testWithMajorities(features);
        testNonAdmin(features);
        testConfigForced(features);
        testOnLedger(features);
    }

    void
    testServerDefinitions(FeatureBitset features)
    {
        testDefinitions(features);
        testDefinitionsHash(features);
        testNoValidatedLedger();
    }

    void
    run() override
    {
        using namespace test::jtx;
        auto const sa = testable_amendments();
        testServerDefinitions(sa);
        testServerFeatures(sa);
    }
};

BEAST_DEFINE_TESTSUITE(ServerDefinitions, rpc, ripple);

}  // namespace test
}  // namespace ripple
