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
#include <xrpl/beast/unit_test.h>
#include <xrpl/json/json_reader.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/SecretKey.h>
#include <xrpl/protocol/jss.h>
#include <xrpl/protocol/st.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <type_traits>

namespace ripple {

class STObject_test : public beast::unit_test::suite
{
public:
    bool
    parseJSONString(std::string const& json, Json::Value& to)
    {
        Json::Reader reader;
        return reader.parse(json, to) && to.isObject();
    }

    void
    testParseJSONArrayWithInvalidChildrenObjects()
    {
        testcase("parse json array invalid children");
        try
        {
            /*

            STArray/STObject constructs don't really map perfectly to json
            arrays/objects.

            STObject is an associative container, mapping fields to value, but
            an STObject may also have a Field as its name, stored outside the
            associative structure. The name is important, so to maintain
            fidelity, it will take TWO json objects to represent them.

            */
            std::string faulty(
                "{\"Template\":[{"
                "\"ModifiedNode\":{\"Sequence\":1}, "
                "\"DeletedNode\":{\"Sequence\":1}"
                "}]}");

            std::unique_ptr<STObject> so;
            Json::Value faultyJson;
            bool parsedOK(parseJSONString(faulty, faultyJson));
            unexpected(!parsedOK, "failed to parse");
            STParsedJSONObject parsed("test", faultyJson);
            BEAST_EXPECT(!parsed.object);
        }
        catch (std::runtime_error& e)
        {
            std::string what(e.what());
            unexpected(what.find("First level children of `Template`") != 0);
        }
    }

    void
    testParseJSONArray()
    {
        testcase("parse json array");
        std::string const json(
            "{\"Template\":[{\"ModifiedNode\":{\"Sequence\":1}}]}");

        Json::Value jsonObject;
        bool parsedOK(parseJSONString(json, jsonObject));
        if (parsedOK)
        {
            STParsedJSONObject parsed("test", jsonObject);
            BEAST_EXPECT(parsed.object);
            std::string const& serialized(
                to_string(parsed.object->getJson(JsonOptions::none)));
            BEAST_EXPECT(serialized == json);
        }
        else
        {
            fail("Couldn't parse json: " + json);
        }
    }

    void
    testParseJSONEdgeCases()
    {
        testcase("parse json object");

        {
            std::string const goodJson(R"({"CloseResolution":19,"Method":250,)"
                                       R"("TransactionResult":"tecFROZEN"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(goodJson, jv)))
            {
                STParsedJSONObject parsed("test", jv);
                if (BEAST_EXPECT(parsed.object))
                {
                    std::string const& serialized(
                        to_string(parsed.object->getJson(JsonOptions::none)));
                    BEAST_EXPECT(serialized == goodJson);
                }
            }
        }

        {
            std::string const goodJson(
                R"({"CloseResolution":19,"Method":"250",)"
                R"("TransactionResult":"tecFROZEN"})");
            std::string const expectedJson(
                R"({"CloseResolution":19,"Method":250,)"
                R"("TransactionResult":"tecFROZEN"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(goodJson, jv)))
            {
                // Integer values are always parsed as int,
                // unless they're too big. We want a small uint.
                jv["CloseResolution"] = Json::UInt(19);
                STParsedJSONObject parsed("test", jv);
                if (BEAST_EXPECT(parsed.object))
                {
                    std::string const& serialized(
                        to_string(parsed.object->getJson(JsonOptions::none)));
                    BEAST_EXPECT(serialized == expectedJson);
                }
            }
        }

        {
            std::string const json(R"({"CloseResolution":19,"Method":250,)"
                                   R"("TransactionResult":"terQUEUED"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(json, jv)))
            {
                STParsedJSONObject parsed("test", jv);
                BEAST_EXPECT(!parsed.object);
                BEAST_EXPECT(parsed.error);
                BEAST_EXPECT(parsed.error[jss::error] == "invalidParams");
                BEAST_EXPECT(
                    parsed.error[jss::error_message] ==
                    "Field 'test.TransactionResult' is out of range.");
            }
        }

        {
            std::string const json(R"({"CloseResolution":19,"Method":"pony",)"
                                   R"("TransactionResult":"tesSUCCESS"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(json, jv)))
            {
                STParsedJSONObject parsed("test", jv);
                BEAST_EXPECT(!parsed.object);
                BEAST_EXPECT(parsed.error);
                BEAST_EXPECT(parsed.error[jss::error] == "invalidParams");
                BEAST_EXPECT(
                    parsed.error[jss::error_message] ==
                    "Field 'test.Method' has bad type.");
            }
        }

        {
            std::string const json(
                R"({"CloseResolution":19,"Method":3294967296,)"
                R"("TransactionResult":"tesSUCCESS"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(json, jv)))
            {
                STParsedJSONObject parsed("test", jv);
                BEAST_EXPECT(!parsed.object);
                BEAST_EXPECT(parsed.error);
                BEAST_EXPECT(parsed.error[jss::error] == "invalidParams");
                BEAST_EXPECT(
                    parsed.error[jss::error_message] ==
                    "Field 'test.Method' is out of range.");
            }
        }

        {
            std::string const json(R"({"CloseResolution":-10,"Method":42,)"
                                   R"("TransactionResult":"tesSUCCESS"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(json, jv)))
            {
                STParsedJSONObject parsed("test", jv);
                BEAST_EXPECT(!parsed.object);
                BEAST_EXPECT(parsed.error);
                BEAST_EXPECT(parsed.error[jss::error] == "invalidParams");
                BEAST_EXPECT(
                    parsed.error[jss::error_message] ==
                    "Field 'test.CloseResolution' is out of range.");
            }
        }

        {
            std::string const json(
                R"({"CloseResolution":19,"Method":3.141592653,)"
                R"("TransactionResult":"tesSUCCESS"})");

            Json::Value jv;
            if (BEAST_EXPECT(parseJSONString(json, jv)))
            {
                STParsedJSONObject parsed("test", jv);
                BEAST_EXPECT(!parsed.object);
                BEAST_EXPECT(parsed.error);
                BEAST_EXPECT(parsed.error[jss::error] == "invalidParams");
                BEAST_EXPECT(
                    parsed.error[jss::error_message] ==
                    "Field 'test.Method' has bad type.");
            }
        }
    }

    void
    testSerialization()
    {
        testcase("serialization");

        unexpected(sfGeneric.isUseful(), "sfGeneric must not be useful");
        {
            // Try to put sfGeneric in an SOTemplate.
            except<std::runtime_error>(
                [&]() { SOTemplate elements{{sfGeneric, soeREQUIRED}}; });
        }

        unexpected(sfInvalid.isUseful(), "sfInvalid must not be useful");
        {
            // Test return of sfInvalid.
            auto testInvalid = [this](SerializedTypeID tid, int fv) {
                SField const& shouldBeInvalid{SField::getField(tid, fv)};
                BEAST_EXPECT(shouldBeInvalid == sfInvalid);
            };
            testInvalid(STI_VL, 255);
            testInvalid(STI_UINT256, 255);
            testInvalid(STI_UINT32, 255);
            testInvalid(STI_VECTOR256, 255);
            testInvalid(STI_OBJECT, 255);
        }
        {
            // Try to put sfInvalid in an SOTemplate.
            except<std::runtime_error>(
                [&]() { SOTemplate elements{{sfInvalid, soeREQUIRED}}; });
        }
        {
            // Try to put the same SField into an SOTemplate twice.
            except<std::runtime_error>([&]() {
                SOTemplate elements{
                    {sfAccount, soeREQUIRED},
                    {sfAccount, soeREQUIRED},
                };
            });
        }

        // Put a variety of SFields of different types in an SOTemplate.
        SField const& sfTestVL = sfMasterSignature;
        SField const& sfTestH256 = sfCheckID;
        SField const& sfTestU32 = sfSettleDelay;
        SField const& sfTestV256 = sfAmendments;
        SField const& sfTestObject = sfMajority;

        SOTemplate const elements{
            {sfFlags, soeREQUIRED},
            {sfTestVL, soeREQUIRED},
            {sfTestH256, soeOPTIONAL},
            {sfTestU32, soeREQUIRED},
            {sfTestV256, soeOPTIONAL},
        };

        STObject object1(elements, sfTestObject);
        STObject object2(object1);

        unexpected(
            object1.getSerializer() != object2.getSerializer(),
            "STObject error 1");

        unexpected(
            object1.isFieldPresent(sfTestH256) ||
                !object1.isFieldPresent(sfTestVL),
            "STObject error");

        object1.makeFieldPresent(sfTestH256);

        unexpected(!object1.isFieldPresent(sfTestH256), "STObject Error 2");

        unexpected(
            object1.getFieldH256(sfTestH256) != uint256(), "STObject error 3");

        if (object1.getSerializer() == object2.getSerializer())
        {
            log << "O1: " << object1.getJson(JsonOptions::none) << '\n'
                << "O2: " << object2.getJson(JsonOptions::none) << std::endl;
            fail("STObject error 4");
        }
        else
        {
            pass();
        }

        object1.makeFieldAbsent(sfTestH256);

        unexpected(object1.isFieldPresent(sfTestH256), "STObject error 5");

        unexpected(object1.getFlags() != 0, "STObject error 6");

        unexpected(
            object1.getSerializer() != object2.getSerializer(),
            "STObject error 7");

        STObject copy(object1);

        unexpected(object1.isFieldPresent(sfTestH256), "STObject error 8");

        unexpected(copy.isFieldPresent(sfTestH256), "STObject error 9");

        unexpected(
            object1.getSerializer() != copy.getSerializer(),
            "STObject error 10");

        copy.setFieldU32(sfTestU32, 1);

        unexpected(
            object1.getSerializer() == copy.getSerializer(),
            "STObject error 11");

        for (int i = 0; i < 1000; i++)
        {
            Blob j(i, 2);

            object1.setFieldVL(sfTestVL, j);

            Serializer s;
            object1.add(s);
            SerialIter it(s.slice());

            STObject object3(elements, it, sfTestObject);

            unexpected(object1.getFieldVL(sfTestVL) != j, "STObject error");

            unexpected(object3.getFieldVL(sfTestVL) != j, "STObject error");
        }

        {
            std::vector<uint256> uints;
            uints.reserve(5);
            for (int i = 0; i < uints.capacity(); ++i)
            {
                uints.emplace_back(i);
            }
            object1.setFieldV256(sfTestV256, STVector256(uints));

            Serializer s;
            object1.add(s);
            SerialIter it(s.slice());

            STObject object3(elements, it, sfTestObject);

            auto const& uints1 = object1.getFieldV256(sfTestV256);
            auto const& uints3 = object3.getFieldV256(sfTestV256);

            BEAST_EXPECT(uints1 == uints3);
        }
    }

    // Exercise field accessors
    void
    testFields()
    {
        testcase("fields");

        auto const& sf1Outer = sfSequence;
        auto const& sf2Outer = sfExpiration;
        auto const& sf3Outer = sfQualityIn;
        auto const& sf4Outer = sfAmount;
        auto const& sf4 = sfSignature;
        auto const& sf5 = sfPublicKey;

        // read free object

        {
            auto const st = [&]() {
                STObject s(sfGeneric);
                s.setFieldU32(sf1Outer, 1);
                s.setFieldU32(sf2Outer, 2);
                return s;
            }();

            BEAST_EXPECT(st[sf1Outer] == 1);
            BEAST_EXPECT(st[sf2Outer] == 2);
            except<STObject::FieldErr>([&]() { st[sf3Outer]; });
            BEAST_EXPECT(*st[~sf1Outer] == 1);
            BEAST_EXPECT(*st[~sf2Outer] == 2);
            BEAST_EXPECT(st[~sf3Outer] == std::nullopt);
            BEAST_EXPECT(!!st[~sf1Outer]);
            BEAST_EXPECT(!!st[~sf2Outer]);
            BEAST_EXPECT(!st[~sf3Outer]);
            BEAST_EXPECT(st[sf1Outer] != st[sf2Outer]);
            BEAST_EXPECT(st[~sf1Outer] != st[~sf2Outer]);
        }

        // read templated object
        SOTemplate const sotOuter{
            {sf1Outer, soeREQUIRED},
            {sf2Outer, soeOPTIONAL},
            {sf3Outer, soeDEFAULT},
            {sf4Outer, soeOPTIONAL},
            {sf4, soeOPTIONAL},
            {sf5, soeDEFAULT},
        };

        {
            auto const st = [&]() {
                STObject s(sotOuter, sfGeneric);
                s.setFieldU32(sf1Outer, 1);
                s.setFieldU32(sf2Outer, 2);
                return s;
            }();

            BEAST_EXPECT(st[sf1Outer] == 1);
            BEAST_EXPECT(st[sf2Outer] == 2);
            BEAST_EXPECT(st[sf3Outer] == 0);
            BEAST_EXPECT(*st[~sf1Outer] == 1);
            BEAST_EXPECT(*st[~sf2Outer] == 2);
            BEAST_EXPECT(*st[~sf3Outer] == 0);
            BEAST_EXPECT(!!st[~sf1Outer]);
            BEAST_EXPECT(!!st[~sf2Outer]);
            BEAST_EXPECT(!!st[~sf3Outer]);
        }

        // write free object

        {
            STObject st(sfGeneric);
            unexcept([&]() { st[sf1Outer]; });
            except([&]() { return st[sf1Outer] == 0; });
            BEAST_EXPECT(st[~sf1Outer] == std::nullopt);
            BEAST_EXPECT(st[~sf1Outer] == std::optional<std::uint32_t>{});
            BEAST_EXPECT(st[~sf1Outer] != std::optional<std::uint32_t>(1));
            BEAST_EXPECT(!st[~sf1Outer]);
            st[sf1Outer] = 2;
            BEAST_EXPECT(st[sf1Outer] == 2);
            BEAST_EXPECT(st[~sf1Outer] != std::nullopt);
            BEAST_EXPECT(st[~sf1Outer] == std::optional<std::uint32_t>(2));
            BEAST_EXPECT(!!st[~sf1Outer]);
            st[sf1Outer] = 1;
            BEAST_EXPECT(st[sf1Outer] == 1);
            BEAST_EXPECT(!!st[sf1Outer]);
            BEAST_EXPECT(!!st[~sf1Outer]);
            st[sf1Outer] = 0;
            BEAST_EXPECT(!st[sf1Outer]);
            BEAST_EXPECT(!!st[~sf1Outer]);
            st[~sf1Outer] = std::nullopt;
            BEAST_EXPECT(!st[~sf1Outer]);
            BEAST_EXPECT(st[~sf1Outer] == std::nullopt);
            BEAST_EXPECT(st[~sf1Outer] == std::optional<std::uint32_t>{});
            st[~sf1Outer] = std::nullopt;
            BEAST_EXPECT(!st[~sf1Outer]);
            except([&]() { return st[sf1Outer] == 0; });
            except([&]() { return *st[~sf1Outer]; });
            st[sf1Outer] = 1;
            BEAST_EXPECT(st[sf1Outer] == 1);
            BEAST_EXPECT(!!st[sf1Outer]);
            BEAST_EXPECT(!!st[~sf1Outer]);
            st[sf1Outer] = 3;
            st[sf2Outer] = st[sf1Outer];
            BEAST_EXPECT(st[sf1Outer] == 3);
            BEAST_EXPECT(st[sf2Outer] == 3);
            BEAST_EXPECT(st[sf2Outer] == st[sf1Outer]);
            st[sf1Outer] = 4;
            st[sf2Outer] = st[sf1Outer];
            BEAST_EXPECT(st[sf1Outer] == 4);
            BEAST_EXPECT(st[sf2Outer] == 4);
            BEAST_EXPECT(st[sf2Outer] == st[sf1Outer]);
            st[sf1Outer] += 1;
            BEAST_EXPECT(st[sf1Outer] == 5);
            st[sf4Outer] = STAmount{1};
            BEAST_EXPECT(st[sf4Outer] == STAmount{1});
            st[sf4Outer] += STAmount{1};
            BEAST_EXPECT(st[sf4Outer] == STAmount{2});
            st[sf1Outer] -= 1;
            BEAST_EXPECT(st[sf1Outer] == 4);
            st[sf4Outer] -= STAmount{1};
            BEAST_EXPECT(st[sf4Outer] == STAmount{1});
        }

        // Write templated object

        {
            STObject st(sotOuter, sfGeneric);
            BEAST_EXPECT(!!st[~sf1Outer]);
            BEAST_EXPECT(st[~sf1Outer] != std::nullopt);
            BEAST_EXPECT(st[sf1Outer] == 0);
            BEAST_EXPECT(*st[~sf1Outer] == 0);
            BEAST_EXPECT(!st[~sf2Outer]);
            BEAST_EXPECT(st[~sf2Outer] == std::nullopt);
            except([&]() { return st[sf2Outer] == 0; });
            BEAST_EXPECT(!!st[~sf3Outer]);
            BEAST_EXPECT(st[~sf3Outer] != std::nullopt);
            BEAST_EXPECT(st[sf3Outer] == 0);
            except([&]() { st[~sf1Outer] = std::nullopt; });
            st[sf1Outer] = 1;
            BEAST_EXPECT(st[sf1Outer] == 1);
            BEAST_EXPECT(*st[~sf1Outer] == 1);
            BEAST_EXPECT(!!st[~sf1Outer]);
            st[sf1Outer] = 0;
            BEAST_EXPECT(st[sf1Outer] == 0);
            BEAST_EXPECT(*st[~sf1Outer] == 0);
            BEAST_EXPECT(!!st[~sf1Outer]);
            st[sf2Outer] = 2;
            BEAST_EXPECT(st[sf2Outer] == 2);
            BEAST_EXPECT(*st[~sf2Outer] == 2);
            BEAST_EXPECT(!!st[~sf2Outer]);
            st[~sf2Outer] = std::nullopt;
            except([&]() { return *st[~sf2Outer]; });
            BEAST_EXPECT(!st[~sf2Outer]);
            st[sf3Outer] = 3;
            BEAST_EXPECT(st[sf3Outer] == 3);
            BEAST_EXPECT(*st[~sf3Outer] == 3);
            BEAST_EXPECT(!!st[~sf3Outer]);
            st[sf3Outer] = 2;
            BEAST_EXPECT(st[sf3Outer] == 2);
            BEAST_EXPECT(*st[~sf3Outer] == 2);
            BEAST_EXPECT(!!st[~sf3Outer]);
            st[sf3Outer] = 0;
            BEAST_EXPECT(st[sf3Outer] == 0);
            BEAST_EXPECT(*st[~sf3Outer] == 0);
            BEAST_EXPECT(!!st[~sf3Outer]);
            except([&]() { st[~sf3Outer] = std::nullopt; });
            BEAST_EXPECT(st[sf3Outer] == 0);
            BEAST_EXPECT(*st[~sf3Outer] == 0);
            BEAST_EXPECT(!!st[~sf3Outer]);
            st[sf1Outer] += 1;
            BEAST_EXPECT(st[sf1Outer] == 1);
            st[sf4Outer] = STAmount{1};
            BEAST_EXPECT(st[sf4Outer] == STAmount{1});
            st[sf4Outer] += STAmount{1};
            BEAST_EXPECT(st[sf4Outer] == STAmount{2});
            st[sf1Outer] -= 1;
            BEAST_EXPECT(st[sf1Outer] == 0);
            st[sf4Outer] -= STAmount{1};
            BEAST_EXPECT(st[sf4Outer] == STAmount{1});
        }

        // coercion operator to std::optional

        {
            STObject st(sfGeneric);
            auto const v = ~st[~sf1Outer];
            static_assert(
                std::is_same<
                    std::decay_t<decltype(v)>,
                    std::optional<std::uint32_t>>::value,
                "");
        }

        // UDT scalar fields

        {
            STObject st(sfGeneric);
            st[sfAmount] = STAmount{};
            st[sfAccount] = AccountID{};
            st[sfDigest] = uint256{};
            [&](STAmount) {}(st[sfAmount]);
            [&](AccountID) {}(st[sfAccount]);
            [&](uint256) {}(st[sfDigest]);
        }

        // STBlob and slice

        {
            {
                STObject st(sfGeneric);
                Buffer b(1);
                BEAST_EXPECT(!b.empty());
                st[sf4] = std::move(b);
                BEAST_EXPECT(b.empty());
                BEAST_EXPECT(Slice(st[sf4]).size() == 1);
                st[~sf4] = std::nullopt;
                BEAST_EXPECT(!~st[~sf4]);
                b = Buffer{2};
                st[sf4] = Slice(b);
                BEAST_EXPECT(b.size() == 2);
                BEAST_EXPECT(Slice(st[sf4]).size() == 2);
                st[sf5] = st[sf4];
                BEAST_EXPECT(Slice(st[sf4]).size() == 2);
                BEAST_EXPECT(Slice(st[sf5]).size() == 2);
            }
            {
                STObject st(sotOuter, sfGeneric);
                BEAST_EXPECT(st[sf5] == Slice{});
                BEAST_EXPECT(!!st[~sf5]);
                BEAST_EXPECT(!!~st[~sf5]);
                Buffer b(1);
                st[sf5] = std::move(b);
                BEAST_EXPECT(b.empty());
                BEAST_EXPECT(Slice(st[sf5]).size() == 1);
                st[~sf4] = std::nullopt;
                BEAST_EXPECT(!~st[~sf4]);
            }
        }

        // UDT blobs

        {
            STObject st(sfGeneric);
            BEAST_EXPECT(!st[~sf5]);
            auto const kp = generateKeyPair(
                KeyType::secp256k1, generateSeed("masterpassphrase"));
            st[sf5] = kp.first;
            st[~sf5] = std::nullopt;
        }

        // By reference fields

        {
            auto const& sf = sfIndexes;
            STObject st(sfGeneric);
            std::vector<uint256> v;
            v.emplace_back(1);
            v.emplace_back(2);
            st[sf] = v;
            st[sf] = std::move(v);
            auto const& cst = st;
            BEAST_EXPECT(cst[sf].size() == 2);
            BEAST_EXPECT(cst[~sf]->size() == 2);
            BEAST_EXPECT(cst[sf][0] == 1);
            BEAST_EXPECT(cst[sf][1] == 2);
            static_assert(
                std::is_same<
                    decltype(cst[sfIndexes]),
                    std::vector<uint256> const&>::value,
                "");
        }

        // Default by reference field

        {
            auto const& sf1 = sfIndexes;
            auto const& sf2 = sfHashes;
            auto const& sf3 = sfAmendments;
            SOTemplate const sot{
                {sf1, soeREQUIRED},
                {sf2, soeOPTIONAL},
                {sf3, soeDEFAULT},
            };

            STObject st(sot, sfGeneric);
            auto const& cst(st);
            BEAST_EXPECT(cst[sf1].size() == 0);
            BEAST_EXPECT(!cst[~sf2]);
            BEAST_EXPECT(cst[sf3].size() == 0);
            std::vector<uint256> v;
            v.emplace_back(1);
            st[sf1] = v;
            BEAST_EXPECT(cst[sf1].size() == 1);
            BEAST_EXPECT(cst[sf1][0] == uint256{1});
            st[sf2] = v;
            BEAST_EXPECT(cst[sf2].size() == 1);
            BEAST_EXPECT(cst[sf2][0] == uint256{1});
            st[~sf2] = std::nullopt;
            BEAST_EXPECT(!st[~sf2]);
            st[sf3] = v;
            BEAST_EXPECT(cst[sf3].size() == 1);
            BEAST_EXPECT(cst[sf3][0] == uint256{1});
            st[sf3] = std::vector<uint256>{};
            BEAST_EXPECT(cst[sf3].size() == 0);
        }
    }  // namespace ripple

    void
    testMalformed()
    {
        testcase("Malformed serialized forms");

        try
        {
            std::array<std::uint8_t, 7> const payload{
                {0xe9, 0x12, 0xab, 0xcd, 0x12, 0xfe, 0xdc}};
            SerialIter sit{makeSlice(payload)};
            auto obj = std::make_shared<STArray>(sit, sfMetadata);
            BEAST_EXPECT(!obj);
        }
        catch (std::exception const& e)
        {
            BEAST_EXPECT(strcmp(e.what(), "Duplicate field detected") == 0);
        }

        try
        {
            std::array<std::uint8_t, 3> const payload{{0xe2, 0xe1, 0xe2}};
            SerialIter sit{makeSlice(payload)};
            auto obj = std::make_shared<STObject>(sit, sfMetadata);
            BEAST_EXPECT(!obj);
        }
        catch (std::exception const& e)
        {
            BEAST_EXPECT(strcmp(e.what(), "Duplicate field detected") == 0);
        }
    }

    void
    testTemplateAndSortEdgeCases()
    {
        testcase("template fast-path and canonical sorting edge cases");

        AccountID acctA;
        AccountID acctB;
        uint256 key;
        for (std::size_t i = 0; i < acctA.size(); ++i)
        {
            acctA.data()[i] = static_cast<unsigned char>(0x10 + i);
            acctB.data()[i] = static_cast<unsigned char>(0x20 + i);
        }
        for (std::size_t i = 0; i < key.size(); ++i)
            key.data()[i] = static_cast<unsigned char>(0x30 + i);

        // 1. Out-of-order wire bytes for SLE (sfLedgerEntryType NOT first)
        {
            STLedgerEntry canonical(Keylet{ltACCOUNT_ROOT, key});
            canonical.setAccountID(sfAccount, acctA);
            canonical.setFieldAmount(sfBalance, XRPAmount{50'000'000});
            canonical.setFieldU32(sfFlags, 0);
            canonical.setFieldU32(sfOwnerCount, 1);
            canonical.setFieldH256(sfPreviousTxnID, key);
            canonical.setFieldU32(sfPreviousTxnLgrSeq, 100);
            canonical.setFieldU32(sfSequence, 7);

            Serializer canonSer;
            canonical.add(canonSer);
            uint256 const canonHash = canonical.getHash(HashPrefix::leafNode);

            // Build non-canonical stream: sfSequence before sfLedgerEntryType
            Serializer nonCanon;
            STUInt32(sfSequence, 7).addFieldID(nonCanon);
            STUInt32(sfSequence, 7).add(nonCanon);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).addFieldID(nonCanon);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).add(nonCanon);
            STUInt32(sfFlags, 0).addFieldID(nonCanon);
            STUInt32(sfFlags, 0).add(nonCanon);
            STUInt32(sfOwnerCount, 1).addFieldID(nonCanon);
            STUInt32(sfOwnerCount, 1).add(nonCanon);
            STUInt32(sfPreviousTxnLgrSeq, 100).addFieldID(nonCanon);
            STUInt32(sfPreviousTxnLgrSeq, 100).add(nonCanon);
            STUInt256(sfPreviousTxnID, key).addFieldID(nonCanon);
            STUInt256(sfPreviousTxnID, key).add(nonCanon);
            STAmount(sfBalance, XRPAmount{50'000'000}).addFieldID(nonCanon);
            STAmount(sfBalance, XRPAmount{50'000'000}).add(nonCanon);
            STAccount(sfAccount, acctA).addFieldID(nonCanon);
            STAccount(sfAccount, acctA).add(nonCanon);

            SerialIter sit{nonCanon.slice()};
            STLedgerEntry parsed{sit, key};
            Serializer reSer;
            parsed.add(reSer);
            BEAST_EXPECT(reSer.slice() == canonSer.slice());
            BEAST_EXPECT(parsed.getHash(HashPrefix::leafNode) == canonHash);
            BEAST_EXPECT(parsed == canonical);

            // Canonical fast-path round-trip
            SerialIter sit2{canonSer.slice()};
            STLedgerEntry parsedFast{sit2, key};
            Serializer reSer2;
            parsedFast.add(reSer2);
            BEAST_EXPECT(reSer2.slice() == canonSer.slice());
            BEAST_EXPECT(parsedFast.getHash(HashPrefix::leafNode) == canonHash);
        }

        // 2. Duplicate sfLedgerEntryType in canonical fast-path -> Duplicate
        // field detected
        {
            Serializer dup;
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).addFieldID(dup);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).add(dup);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).addFieldID(dup);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).add(dup);
            bool caught = false;
            try
            {
                SerialIter sit{dup.slice()};
                STLedgerEntry sle{sit, key};
                (void)sle;
            }
            catch (std::runtime_error const& e)
            {
                caught = (std::string(e.what()) == "Duplicate field detected");
            }
            BEAST_EXPECT(caught);
        }

        // 3. Duplicate untemplated field in setWithTemplate -> Duplicate field
        // detected
        {
            Serializer dup;
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).addFieldID(dup);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).add(dup);
            // sfDestinationTag is not in ltACCOUNT_ROOT template
            STUInt32(sfDestinationTag, 1).addFieldID(dup);
            STUInt32(sfDestinationTag, 1).add(dup);
            STUInt32(sfDestinationTag, 2).addFieldID(dup);
            STUInt32(sfDestinationTag, 2).add(dup);
            bool caught = false;
            try
            {
                SerialIter sit{dup.slice()};
                STLedgerEntry sle{sit, key};
                (void)sle;
            }
            catch (std::runtime_error const& e)
            {
                caught = (std::string(e.what()) == "Duplicate field detected");
            }
            BEAST_EXPECT(caught);
        }

        // 4. Disallowed extra field in setWithTemplate -> FieldErr
        {
            STLedgerEntry base(Keylet{ltACCOUNT_ROOT, key});
            base.setAccountID(sfAccount, acctA);
            base.setFieldAmount(sfBalance, XRPAmount{10});
            base.setFieldU32(sfFlags, 0);
            base.setFieldU32(sfOwnerCount, 0);
            base.setFieldH256(sfPreviousTxnID, key);
            base.setFieldU32(sfPreviousTxnLgrSeq, 1);
            base.setFieldU32(sfSequence, 1);
            Serializer s;
            base.add(s);
            // Append disallowed field sfDestinationTag
            STUInt32(sfDestinationTag, 99).addFieldID(s);
            STUInt32(sfDestinationTag, 99).add(s);
            bool caught = false;
            try
            {
                SerialIter sit{s.slice()};
                STLedgerEntry sle{sit, key};
                (void)sle;
            }
            catch (STObject::FieldErr const& e)
            {
                caught =
                    (std::string(e.what()).find("disallowed location") !=
                     std::string::npos);
            }
            BEAST_EXPECT(caught);
        }

        // 5. Missing soeREQUIRED field in setWithTemplate -> FieldErr
        {
            Serializer s;
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).addFieldID(s);
            STUInt16(sfLedgerEntryType, ltACCOUNT_ROOT).add(s);
            bool caught = false;
            try
            {
                SerialIter sit{s.slice()};
                STLedgerEntry sle{sit, key};
                (void)sle;
            }
            catch (STObject::FieldErr const& e)
            {
                caught =
                    (std::string(e.what()).find("is required but missing") !=
                     std::string::npos);
            }
            BEAST_EXPECT(caught);
        }

        // 6. STTx with object terminator + missing required field -> object
        // terminator error first
        {
            Serializer s;
            STUInt16(sfTransactionType, ttPAYMENT).addFieldID(s);
            STUInt16(sfTransactionType, ttPAYMENT).add(s);
            s.addFieldID(STI_OBJECT, 1);  // end-of-object terminator
            // Pad to >= txMinSizeBytes (32 bytes)
            for (int i = 0; i < 32; ++i)
                s.add8(0);
            bool caught = false;
            try
            {
                SerialIter sit{s.slice()};
                STTx tx{sit};
                (void)tx;
            }
            catch (std::runtime_error const& e)
            {
                caught =
                    (std::string(e.what()) ==
                     "Transaction contains an object terminator");
            }
            BEAST_EXPECT(caught);
        }

        // 7. Mutations after deserialization preserve canonical serialization &
        // signing exclusion
        {
            Blob const pubKey(33, 0x02);
            Blob const sig(71, 0x30);
            STTx tx(ttPAYMENT, [&](STObject& obj) {
                obj.setAccountID(sfAccount, acctA);
                obj.setAccountID(sfDestination, acctB);
                obj.setFieldAmount(sfAmount, XRPAmount{1000});
                obj.setFieldAmount(sfFee, XRPAmount{12});
                obj.setFieldU32(sfFlags, 0);
                obj.setFieldU32(sfSequence, 1);
                obj.setFieldVL(sfSigningPubKey, pubKey);
                obj.setFieldVL(sfTxnSignature, sig);
            });
            Serializer sAll;
            tx.add(sAll);
            SerialIter sit{sAll.slice()};
            STTx parsed{sit};
            BEAST_EXPECT(parsed.getTransactionID() == tx.getTransactionID());
            BEAST_EXPECT(parsed.getSigningHash() == tx.getSigningHash());

            // Mutate optional fields & flags on a cloned STObject
            STObject mut = parsed;
            mut.setFieldU32(sfDestinationTag, 555);
            mut.setFlag(0x80000000);
            mut.makeFieldAbsent(sfTxnSignature);
            Serializer sMut;
            mut.add(sMut);
            Serializer sNoSig;
            mut.addWithoutSigningFields(sNoSig);
            BEAST_EXPECT(sMut.slice() == sNoSig.slice());

            // Untemplated object with fields added in reverse order still
            // serializes canonically
            STObject freeObj(sfGeneric);
            freeObj.setAccountID(sfDestination, acctB);
            freeObj.setAccountID(sfAccount, acctA);
            freeObj.setFieldU32(sfSequence, 9);
            freeObj.setFieldU16(sfTransactionType, ttPAYMENT);
            Serializer sFree;
            freeObj.add(sFree);
            SerialIter sitFree{sFree.slice()};
            STObject reFree{sitFree, sfGeneric};
            Serializer sReFree;
            reFree.add(sReFree);
            BEAST_EXPECT(sFree.slice() == sReFree.slice());
        }
    }

    void
    run() override
    {
        // Instantiate a jtx::Env so debugLog writes are exercised.
        test::jtx::Env env(*this);

        testFields();
        testSerialization();
        testParseJSONArray();
        testParseJSONArrayWithInvalidChildrenObjects();
        testParseJSONEdgeCases();
        testMalformed();
        testTemplateAndSortEdgeCases();
    }
};

BEAST_DEFINE_TESTSUITE(STObject, protocol, ripple);

class STObject_bench_test : public beast::unit_test::suite
{
    static AccountID
    makeAccount(std::uint8_t seed)
    {
        AccountID id;
        for (std::size_t i = 0; i < id.size(); ++i)
            id.data()[i] = static_cast<unsigned char>(seed + i);
        return id;
    }

    static uint256
    makeHash(std::uint8_t seed)
    {
        uint256 h;
        for (std::size_t i = 0; i < h.size(); ++i)
            h.data()[i] = static_cast<unsigned char>(seed + i * 7);
        return h;
    }

    template <class Fn>
    void
    runBench(
        char const* label,
        std::size_t iters,
        std::size_t rounds,
        Fn&& fn,
        std::uint64_t& checksumOut)
    {
        // Warmup
        std::uint64_t acc = 0;
        for (std::size_t i = 0; i < 2000; ++i)
            acc ^= fn();

        std::vector<double> nsPerOp;
        nsPerOp.reserve(rounds);
        for (std::size_t r = 0; r < rounds; ++r)
        {
            auto const t0 = std::chrono::steady_clock::now();
            std::uint64_t roundAcc = 0;
            for (std::size_t i = 0; i < iters; ++i)
                roundAcc ^= fn();
            auto const t1 = std::chrono::steady_clock::now();
            acc ^= roundAcc;
            double const ns =
                std::chrono::duration<double, std::nano>(t1 - t0).count();
            nsPerOp.push_back(ns / static_cast<double>(iters));
        }

        std::sort(nsPerOp.begin(), nsPerOp.end());
        double const medianNs = nsPerOp[rounds / 2];
        double const opsPerSec = 1e9 / medianNs;

        // Volatile sink so compiler cannot elide acc
        static volatile std::uint64_t sink = 0;
        sink ^= acc;
        checksumOut = acc;

        char buf[256];
        std::snprintf(
            buf,
            sizeof(buf),
            "%-38s %8.1f ns/op  %10.0f ops/s  (chk=%016llx)",
            label,
            medianNs,
            opsPerSec,
            static_cast<unsigned long long>(acc));
        log << buf << std::endl;
    }

public:
    void
    run() override
    {
        testcase("STObject / SLE / STTx microbenchmark");

        AccountID const acctA = makeAccount(0x11);
        AccountID const acctB = makeAccount(0x22);
        AccountID const issuer = makeAccount(0x33);
        uint256 const key1 = makeHash(0x44);
        uint256 const key2 = makeHash(0x55);
        Currency const usd = to_currency("USD");
        Issue const usdIssue{usd, issuer};
        Blob const pubKey(33, 0x02);
        Blob const sig(71, 0x30);

        // 1. AccountRoot SLE
        STLedgerEntry sleAcct(Keylet{ltACCOUNT_ROOT, key1});
        sleAcct.setAccountID(sfAccount, acctA);
        sleAcct.setFieldAmount(sfBalance, XRPAmount{100'000'000});
        sleAcct.setFieldU32(sfFlags, 0);
        sleAcct.setFieldU32(sfOwnerCount, 3);
        sleAcct.setFieldH256(sfPreviousTxnID, makeHash(0x66));
        sleAcct.setFieldU32(sfPreviousTxnLgrSeq, 27'000'000);
        sleAcct.setFieldU32(sfSequence, 42);
        sleAcct.setFieldH256(sfAccountTxnID, makeHash(0x77));
        sleAcct.setFieldVL(sfDomain, Slice{"example.com", 11});
        Serializer sleAcctSer;
        sleAcct.add(sleAcctSer);
        Slice const sleAcctSlice = sleAcctSer.slice();

        // 2. RippleState SLE
        STLedgerEntry sleLine(Keylet{ltRIPPLE_STATE, key2});
        sleLine.setFieldAmount(sfBalance, STAmount{usdIssue, 1234567, -2});
        sleLine.setFieldU32(sfFlags, 0x00010000);
        sleLine.setFieldAmount(sfLowLimit, STAmount{Issue{usd, acctA}, 10000});
        sleLine.setFieldAmount(sfHighLimit, STAmount{Issue{usd, acctB}, 50000});
        sleLine.setFieldU64(sfLowNode, 1);
        sleLine.setFieldU64(sfHighNode, 2);
        sleLine.setFieldH256(sfPreviousTxnID, makeHash(0x88));
        sleLine.setFieldU32(sfPreviousTxnLgrSeq, 27'000'001);
        Serializer sleLineSer;
        sleLine.add(sleLineSer);
        Slice const sleLineSlice = sleLineSer.slice();

        // 3. Payment STTx with Memo
        STTx txPay(ttPAYMENT, [&](STObject& obj) {
            obj.setAccountID(sfAccount, acctA);
            obj.setAccountID(sfDestination, acctB);
            obj.setFieldAmount(sfAmount, XRPAmount{5'000'000});
            obj.setFieldAmount(sfFee, XRPAmount{12});
            obj.setFieldU32(sfFlags, 0x80000000);
            obj.setFieldU32(sfSequence, 42);
            obj.setFieldU32(sfLastLedgerSequence, 27'000'100);
            obj.setFieldU32(sfDestinationTag, 12345);
            obj.setFieldVL(sfSigningPubKey, pubKey);
            obj.setFieldVL(sfTxnSignature, sig);
            STArray memos(sfMemos, 1);
            STObject memo(sfMemo);
            memo.setFieldVL(sfMemoType, Slice{"text/plain", 10});
            memo.setFieldVL(sfMemoData, Slice{"hello xahau", 11});
            memos.push_back(std::move(memo));
            obj.setFieldArray(sfMemos, memos);
        });
        Serializer txPaySer;
        txPay.add(txPaySer);
        Slice const txPaySlice = txPaySer.slice();

        // 4. OfferCreate STTx
        STTx txOffer(ttOFFER_CREATE, [&](STObject& obj) {
            obj.setAccountID(sfAccount, acctA);
            obj.setFieldAmount(sfTakerPays, STAmount{usdIssue, 50000, -2});
            obj.setFieldAmount(sfTakerGets, XRPAmount{100'000'000});
            obj.setFieldAmount(sfFee, XRPAmount{12});
            obj.setFieldU32(sfFlags, 0);
            obj.setFieldU32(sfSequence, 43);
            obj.setFieldU32(sfExpiration, 800'000'000);
            obj.setFieldU32(sfOfferSequence, 40);
            obj.setFieldVL(sfSigningPubKey, pubKey);
            obj.setFieldVL(sfTxnSignature, sig);
        });
        Serializer txOfferSer;
        txOffer.add(txOfferSer);
        Slice const txOfferSlice = txOfferSer.slice();

        // 5. Invoke STTx (Xahau hook invoke with HookParameters)
        STTx txInvoke(ttINVOKE, [&](STObject& obj) {
            obj.setAccountID(sfAccount, acctA);
            obj.setAccountID(sfDestination, acctB);
            obj.setFieldAmount(sfFee, XRPAmount{100});
            obj.setFieldU32(sfFlags, 0);
            obj.setFieldU32(sfSequence, 44);
            obj.setFieldVL(sfBlob, Blob(64, 0xaa));
            obj.setFieldVL(sfSigningPubKey, pubKey);
            obj.setFieldVL(sfTxnSignature, sig);
            STArray params(sfHookParameters, 2);
            for (int i = 0; i < 2; ++i)
            {
                STObject p(sfHookParameter);
                std::string k = "param_" + std::to_string(i);
                std::string v = "value_" + std::to_string(i);
                p.setFieldVL(sfHookParameterName, Slice{k.data(), k.size()});
                p.setFieldVL(sfHookParameterValue, Slice{v.data(), v.size()});
                params.push_back(std::move(p));
            }
            obj.setFieldArray(sfHookParameters, params);
        });
        Serializer txInvokeSer;
        txInvoke.add(txInvokeSer);
        Slice const txInvokeSlice = txInvokeSer.slice();

        constexpr std::size_t iters = 100'000;
        constexpr std::size_t rounds = 5;
        std::uint64_t chk = 0;

        runBench(
            "SLE(AccountRoot) deserialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                SerialIter sit{sleAcctSlice};
                STLedgerEntry sle{sit, key1};
                return sle.getFieldU32(sfSequence);
            },
            chk);

        runBench(
            "SLE(AccountRoot) serialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                Serializer s;
                sleAcct.add(s);
                return static_cast<std::uint64_t>(s.size()) ^ s.getData()[0];
            },
            chk);

        runBench(
            "SLE(AccountRoot) getHash",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                uint256 const h = sleAcct.getHash(HashPrefix::leafNode);
                return *reinterpret_cast<std::uint64_t const*>(h.data());
            },
            chk);

        runBench(
            "SLE(RippleState) deserialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                SerialIter sit{sleLineSlice};
                STLedgerEntry sle{sit, key2};
                return sle.getFieldU32(sfPreviousTxnLgrSeq);
            },
            chk);

        runBench(
            "SLE(RippleState) serialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                Serializer s;
                sleLine.add(s);
                return static_cast<std::uint64_t>(s.size()) ^ s.getData()[0];
            },
            chk);

        runBench(
            "SLE(RippleState) getHash",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                uint256 const h = sleLine.getHash(HashPrefix::leafNode);
                return *reinterpret_cast<std::uint64_t const*>(h.data());
            },
            chk);

        runBench(
            "STTx(Payment) deserialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                SerialIter sit{txPaySlice};
                STTx tx{sit};
                return *reinterpret_cast<std::uint64_t const*>(
                    tx.getTransactionID().data());
            },
            chk);

        runBench(
            "STTx(Payment) serialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                Serializer s;
                txPay.add(s);
                return static_cast<std::uint64_t>(s.size()) ^ s.getData()[0];
            },
            chk);

        runBench(
            "STTx(Payment) serialize (no sig)",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                Serializer s;
                txPay.addWithoutSigningFields(s);
                return static_cast<std::uint64_t>(s.size()) ^ s.getData()[0];
            },
            chk);

        runBench(
            "STTx(Payment) getHash",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                uint256 const h = txPay.getHash(HashPrefix::transactionID);
                return *reinterpret_cast<std::uint64_t const*>(h.data());
            },
            chk);

        runBench(
            "STTx(Payment) getSigningHash",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                uint256 const h = txPay.getSigningHash();
                return *reinterpret_cast<std::uint64_t const*>(h.data());
            },
            chk);

        runBench(
            "STTx(OfferCreate) deserialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                SerialIter sit{txOfferSlice};
                STTx tx{sit};
                return *reinterpret_cast<std::uint64_t const*>(
                    tx.getTransactionID().data());
            },
            chk);

        runBench(
            "STTx(OfferCreate) serialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                Serializer s;
                txOffer.add(s);
                return static_cast<std::uint64_t>(s.size()) ^ s.getData()[0];
            },
            chk);

        runBench(
            "STTx(OfferCreate) getHash",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                uint256 const h = txOffer.getHash(HashPrefix::transactionID);
                return *reinterpret_cast<std::uint64_t const*>(h.data());
            },
            chk);

        runBench(
            "STTx(Invoke) deserialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                SerialIter sit{txInvokeSlice};
                STTx tx{sit};
                return *reinterpret_cast<std::uint64_t const*>(
                    tx.getTransactionID().data());
            },
            chk);

        runBench(
            "STTx(Invoke) serialize",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                Serializer s;
                txInvoke.add(s);
                return static_cast<std::uint64_t>(s.size()) ^ s.getData()[0];
            },
            chk);

        runBench(
            "STTx(Invoke) getHash",
            iters,
            rounds,
            [&]() -> std::uint64_t {
                uint256 const h = txInvoke.getHash(HashPrefix::transactionID);
                return *reinterpret_cast<std::uint64_t const*>(h.data());
            },
            chk);

        pass();
    }
};

BEAST_DEFINE_TESTSUITE_MANUAL(STObject_bench, protocol, ripple);

}  // namespace ripple
