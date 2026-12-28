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
#include <xrpl/protocol/AccountNumber.h>

#include <cstdint>
#include <limits>

namespace ripple {
namespace test {

class AccountNumber_test : public beast::unit_test::suite
{
    void
    testMake()
    {
        testcase("check, make and split");

        AccountID const id{0xBEEF};
        BEAST_EXPECT(accountNumber::check(id) == 879u);
        BEAST_EXPECT(accountNumber::make(18723, id) == 18723879u);

        auto const s = accountNumber::split(18723879);
        BEAST_EXPECT(s.index == 18723u);
        BEAST_EXPECT(s.check == 879u);

        // Only the last two bytes count.
        BEAST_EXPECT(accountNumber::check(AccountID{0x12BEEF}) == 879u);

        // Index 0 leaves just the check digits, without padding.
        BEAST_EXPECT(accountNumber::make(0, AccountID{7}) == 7u);

        // The largest uint64 is 18446744073709551615.
        std::uint64_t const top = 18446744073709551u;
        BEAST_EXPECT(
            accountNumber::make(top, AccountID{615}) ==
            std::numeric_limits<std::uint64_t>::max());
        BEAST_EXPECT(!accountNumber::make(top, AccountID{616}));
        BEAST_EXPECT(!accountNumber::make(top + 1, AccountID{0}));
    }

    void
    testParse()
    {
        testcase("parse and toString");

        BEAST_EXPECT(accountNumber::parse("0") == 0u);
        BEAST_EXPECT(accountNumber::parse("18723879") == 18723879u);
        BEAST_EXPECT(
            accountNumber::parse("18446744073709551615") ==
            std::numeric_limits<std::uint64_t>::max());

        for (auto const* bad :
             {"",
              "00",
              "018723879",
              "18 723 879",
              " 1",
              "+1",
              "-1",
              "1.0",
              "beef",
              "18446744073709551616",
              "100000000000000000000"})
            BEAST_EXPECTS(!accountNumber::parse(bad), bad);

        BEAST_EXPECT(accountNumber::toString(18723879) == "18723879");
    }

public:
    void
    run() override
    {
        testMake();
        testParse();
    }
};

BEAST_DEFINE_TESTSUITE(AccountNumber, protocol, ripple);

}  // namespace test
}  // namespace ripple
