//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2025 XRPL-Labs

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

#include <xrpld/app/hook/HookAPI.h>
#include <xrpld/app/hook/XFL.h>
#include <xrpl/beast/unit_test/suite.h>
#include <boost/multiprecision/cpp_bin_float.hpp>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

namespace ripple {
namespace test {

// The XFL class on its own: the constructors, the encoding, the comparison,
// toInteger and the arithmetic. What rounds is checked in the five rounding
// modes. Expected values are fixed decimals, worked out in exact arithmetic.
class XFL_test : public beast::unit_test::suite
{
    using XFL = hook::XFL;

    // the results in the order of modes; no value: std::overflow_error
    using PerMode = std::array<std::optional<XFL>, 5>;
    static constexpr std::array<XFL::rounding_mode, 5> modes{
        XFL::to_nearest,
        XFL::towards_zero,
        XFL::downward,
        XFL::upward,
        XFL::away_from_zero};
    static constexpr std::array<char const*, 5> modeNames{
        "to_nearest",
        "towards_zero",
        "downward",
        "upward",
        "away_from_zero"};

    static XFL
    xfl(std::int64_t m, std::int32_t e)
    {
        return XFL{m, e};
    }
    XFL const zero{};
    std::optional<XFL> const throws{};

    static bool
    isZero(XFL const& v)
    {
        return v == XFL{} && v.mantissa() == 0 && v.exponent() == 0 &&
            v.toXFL() == 0;
    }

    // whether f throws an E, and nothing else
    template <class E, class F>
    static bool
    threw(F&& f)
    {
        try
        {
            f();
        }
        catch (E const&)
        {
            return true;
        }
        catch (...)
        {
        }
        return false;
    }

    // f() in each mode against the expectation. A throw that is not expected
    // fails the row and the rest goes on.
    template <class F>
    void
    expectInModes(PerMode const& want, F&& f, std::string const& what)
    {
        for (std::size_t i = 0; i < modes.size(); ++i)
        {
            hook::XFLRoundModeGuard const g{modes[i]};
            auto const why = what + " in " + modeNames[i];
            try
            {
                auto const got = f();
                BEAST_EXPECTS(want[i] && got == *want[i], why);
            }
            catch (std::overflow_error const&)
            {
                BEAST_EXPECTS(!want[i], why);
            }
            catch (std::exception const& e)
            {
                fail(why + ": " + e.what());
            }
        }
    }

    // The exact result, which is not negative, as its two neighbours of 16
    // digits: lo is truncated, hi is the next one up (the same when exact).
    // For an underflow lo is zero and hi the smallest value; no value means
    // std::overflow_error.
    struct Bracket
    {
        std::optional<XFL> lo;
        std::optional<XFL> hi;
        bool nearestHi;
    };

    static Bracket
    exact(std::int64_t m, std::int32_t e)
    {
        return {xfl(m, e), xfl(m, e), false};
    }
    // hi is the next mantissa
    static Bracket
    between(std::int64_t m, std::int32_t e, bool nearestHi)
    {
        return {xfl(m, e), xfl(m + 1, e), nearestHi};
    }
    // lo is the largest mantissa, hi the smallest with the next exponent
    static Bracket
    carry(std::int32_t e, bool nearestHi)
    {
        return {
            xfl(9999999999999999, e), xfl(1000000000000000, e + 1), nearestHi};
    }

    // The five results for a bracket, or for the negated result:
    //   mode            result   negated
    //   to_nearest      nearest  -nearest
    //   towards_zero    lo       -lo
    //   downward        lo       -hi
    //   upward          hi       -lo
    //   away_from_zero  hi       -hi
    static PerMode
    perMode(Bracket const& r, bool negated)
    {
        auto const pick = [&](bool hi) {
            auto const& v = hi ? r.hi : r.lo;
            return negated && v ? std::optional<XFL>{-*v} : v;
        };
        return {
            pick(r.nearestHi),
            pick(false),
            pick(negated),
            pick(!negated),
            pick(true)};
    }

    // f(false) is the result, f(true) the same with the operands negated
    template <class F>
    void
    expectAndNegated(Bracket const& r, F&& f, std::string const& what)
    {
        expectInModes(perMode(r, false), [&] { return f(false); }, what);
        expectInModes(
            perMode(r, true), [&] { return f(true); }, what + " negated");
    }

    static std::string
    describe(XFL const& v)
    {
        return std::to_string(v.mantissa()) + "e" +
            std::to_string(v.exponent());
    }

    struct Bin
    {
        XFL a;
        XFL b;
        Bracket res;
    };

    void
    testZero()
    {
        testcase("zero is canonical");

        auto const a = xfl(7, -80);
        for (auto const m : modes)
        {
            hook::XFLRoundModeGuard const g{m};
            BEAST_EXPECT(isZero(XFL{0, 5}));
            BEAST_EXPECT(isZero(XFL{false, 0, -3}));
            BEAST_EXPECT(isZero(-XFL{}));
            BEAST_EXPECT(isZero(a + (-a)));
            BEAST_EXPECT(XFL{} + a == a);
            BEAST_EXPECT(a + XFL{} == a);
            BEAST_EXPECT(isZero((-a) + a));
            BEAST_EXPECT(isZero(XFL{} / a));
            BEAST_EXPECT(isZero(a * XFL{}));
            BEAST_EXPECT(isZero(XFL{} * a));
            BEAST_EXPECT(isZero(mulRatio(a, 0, 3)));
            BEAST_EXPECT(isZero(mulRatio(XFL{}, 5, 3)));
            BEAST_EXPECT(isZero(*XFL::fromXFL(0)));
        }
        BEAST_EXPECT(isZero(XFL{}));
    }

    void
    testConstructors()
    {
        testcase("constructors");

        // fewer than 16 digits are scaled up, 16 digits are kept
        BEAST_EXPECT(xfl(1, 0).mantissa() == 1000000000000000);
        BEAST_EXPECT(xfl(1, 0).exponent() == -15);
        BEAST_EXPECT(xfl(-123, 2).mantissa() == -1230000000000000);
        BEAST_EXPECT(xfl(-123, 2).exponent() == -11);
        BEAST_EXPECT(xfl(1234567890123456, 7).mantissa() == 1234567890123456);
        BEAST_EXPECT(xfl(1234567890123456, 7).exponent() == 7);
        BEAST_EXPECT(xfl(-1234567890123456, 7).mantissa() == -1234567890123456);

        // magnitude and exponent: the digits beyond the 16th are rounded,
        // and the range is checked after rounding
        struct CRow
        {
            std::uint64_t mag;
            std::int32_t exp;
            Bracket res;
        };
        for (auto const& r : {
                 // 17 digits, below half: 1.234567890123456|3e16
                 CRow{
                     12345678901234563ULL,
                     0,
                     between(1234567890123456, 1, false)},
                 // 17 digits, above half: 1.234567890123456|7e16
                 CRow{
                     12345678901234567ULL,
                     0,
                     between(1234567890123456, 1, true)},
                 // tie, kept digit even: 1.234567890123456|5e16
                 CRow{
                     12345678901234565ULL,
                     0,
                     between(1234567890123456, 1, false)},
                 // tie, kept digit odd: 1.234567890123457|5e16
                 CRow{
                     12345678901234575ULL,
                     0,
                     between(1234567890123457, 1, true)},
                 // 17 digits, last digit 0: 1.234567890123456e16
                 CRow{12345678901234560ULL, 0, exact(1234567890123456, 1)},
                 // 15 digits, scaled up: 1.23456789012345e14
                 CRow{123456789012345ULL, 0, exact(1234567890123450, -1)},
                 // 18 digits: 1.234567890123456|78e17
                 CRow{
                     123456789012345678ULL,
                     0,
                     between(1234567890123456, 2, true)},
                 // 20 digits, tie: 1.234567890123456|5e19
                 CRow{
                     12345678901234565000ULL,
                     0,
                     between(1234567890123456, 4, false)},
                 // 20 digits, just above the tie: 1.234567890123456|5001e19
                 CRow{
                     12345678901234565001ULL,
                     0,
                     between(1234567890123456, 4, true)},
                 // tie, kept digit odd, carries into the exponent:
                 // 9.999999999999999|5e16
                 CRow{99999999999999995ULL, 0, carry(1, true)},
                 // below half, carries only when rounding up:
                 // 9.999999999999999|1e16
                 CRow{99999999999999991ULL, 0, carry(1, false)},
                 // UINT64_MAX: 1.844674407370955|1615e19
                 CRow{
                     18446744073709551615ULL,
                     0,
                     between(1844674407370955, 4, false)},
                 // 2^63: 9.223372036854775|808e18
                 CRow{
                     9223372036854775808ULL,
                     0,
                     between(9223372036854775, 3, true)},
                 // overflow only after rounding up: 9.999999999999999|9e95
                 CRow{
                     99999999999999999ULL,
                     79,
                     {xfl(9999999999999999, 80), throws, true}},
                 // largest exponent: 1e95
                 CRow{1ULL, 95, exact(1000000000000000, 80)},
                 // overflow before rounding: 1e96
                 CRow{1ULL, 96, {throws, throws, false}},
                 // smallest value: 1e-81
                 CRow{1ULL, -81, exact(1000000000000000, -96)},
                 // underflow, a tenth of the smallest value: 1e-82
                 CRow{1ULL, -82, {zero, xfl(1000000000000000, -96), false}},
                 // one digit dropped to reach exponent -96, carries:
                 // 9.999999999999999|5e-81
                 CRow{99999999999999995ULL, -97, carry(-96, true)},
                 // underflow, to_nearest does not round up to the smallest
                 // value: 9.999999999999999e-82
                 CRow{
                     9999999999999999ULL,
                     -97,
                     {zero, xfl(1000000000000000, -96), false}},
                 // underflow rescued by the carry: 9.999999999999999|5e-82
                 CRow{
                     99999999999999995ULL,
                     -98,
                     {zero, xfl(1000000000000000, -96), true}},
                 // exponent far below the range
                 CRow{
                     1ULL,
                     std::numeric_limits<std::int32_t>::min(),
                     {zero, xfl(1000000000000000, -96), false}},
                 // exponent far above the range
                 CRow{
                     18446744073709551615ULL,
                     std::numeric_limits<std::int32_t>::max(),
                     {throws, throws, false}},
             })
        {
            auto const what =
                std::to_string(r.mag) + "e" + std::to_string(r.exp);
            expectAndNegated(
                r.res, [&](bool neg) { return XFL{neg, r.mag, r.exp}; }, what);
            if (r.mag <= std::numeric_limits<std::int64_t>::max())
                expectAndNegated(
                    r.res,
                    [&](bool neg) {
                        auto const sm = static_cast<std::int64_t>(r.mag);
                        return XFL{neg ? -sm : sm, r.exp};
                    },
                    what + " as int64");
        }
        // -2^63 as an int64: 9.223372036854775|808e18
        expectInModes(
            perMode(
                {xfl(9223372036854775, 3), xfl(9223372036854776, 3), true},
                true),
            [] { return XFL{std::numeric_limits<std::int64_t>::min(), 0}; },
            "INT64_MIN");
    }

    void
    testEncoding()
    {
        testcase("fromXFL and toXFL");

        using hook::hook_float::make_float;
        struct Enc
        {
            std::int64_t mantissa;
            std::int32_t exponent;
        };
        for (auto const& [m, e] : {
                 Enc{1000000000000000, -96},
                 Enc{9999999999999999, 80},
                 Enc{1234567890123456, 0},
                 Enc{1000000000000000, -15},
             })
        {
            for (bool const neg : {false, true})
            {
                auto const enc = make_float(m, e, neg).value();
                auto const x = XFL::fromXFL(enc);
                BEAST_EXPECT(x && *x == xfl(neg ? -m : m, e));
                BEAST_EXPECT(x && x->mantissa() == (neg ? -m : m));
                BEAST_EXPECT(x && x->exponent() == e);
                BEAST_EXPECT(x && x->toXFL() == enc);
                BEAST_EXPECT(xfl(neg ? -m : m, e).toXFL() == enc);
            }
        }
        // 1.0: bit 62 (positive), the exponent -15 plus 97 in bits 54 to 61,
        // and the mantissa 10^15
        BEAST_EXPECT(
            xfl(1, 0).toXFL() ==
            ((std::uint64_t{1} << 62) | (std::uint64_t{82} << 54) |
             std::uint64_t{1000000000000000}));
        BEAST_EXPECT(
            xfl(-1, 0).toXFL() ==
            ((std::uint64_t{82} << 54) | std::uint64_t{1000000000000000}));
        BEAST_EXPECT(XFL::fromXFL(0) && isZero(*XFL::fromXFL(0)));

        // not canonical
        constexpr std::uint64_t pos = std::uint64_t{1} << 62;
        constexpr std::uint64_t mant = 1000000000000000;
        for (std::uint64_t const bad : std::array<std::uint64_t, 12>{
                 // sign bit (bit 63) set
                 (std::uint64_t{1} << 63) | pos | (std::uint64_t{82} << 54) |
                     mant,
                 std::uint64_t{1} << 63,
                 // not zero, with a zero mantissa field
                 pos | (std::uint64_t{97} << 54),
                 std::uint64_t{1} << 54,
                 1,
                 // mantissa below 10^15, above 10^16 - 1
                 pos | (std::uint64_t{97} << 54) | (mant - 1),
                 (std::uint64_t{97} << 54) | (mant - 1),
                 pos | (std::uint64_t{97} << 54) |
                     std::uint64_t{10000000000000000},
                 // exponent field 0 (-97), 178 (81)
                 pos | mant,
                 pos | (std::uint64_t{178} << 54) | mant,
                 (std::uint64_t{178} << 54) | mant,
                 pos | (std::uint64_t{255} << 54) | mant})
            BEAST_EXPECT(!XFL::fromXFL(bad));
        // the limits of the exponent field are fine
        BEAST_EXPECT(XFL::fromXFL(pos | (std::uint64_t{1} << 54) | mant));
        BEAST_EXPECT(XFL::fromXFL(pos | (std::uint64_t{177} << 54) | mant));
    }

    void
    testOrder()
    {
        testcase("operator< and operator==");

        // in increasing order
        std::array<XFL, 13> const v{
            -xfl(9999999999999999, 80),
            -xfl(1000000000000000, 80),
            -xfl(2, 0),
            -xfl(1, 0),
            -xfl(1000000000000001, -96),
            -xfl(1000000000000000, -96),
            XFL{},
            xfl(1000000000000000, -96),
            xfl(1000000000000001, -96),
            xfl(1, 0),
            xfl(2, 0),
            xfl(1000000000000000, 80),
            xfl(9999999999999999, 80)};
        for (std::size_t i = 0; i < v.size(); ++i)
            for (std::size_t j = 0; j < v.size(); ++j)
            {
                BEAST_EXPECT((v[i] < v[j]) == (i < j));
                BEAST_EXPECT((v[i] == v[j]) == (i == j));
            }
    }

    void
    testToInteger()
    {
        testcase("toInteger");

        // value, decimalPlaces, the magnitude truncated; no value: 17 or more
        // digits
        struct Int
        {
            XFL v;
            unsigned dp;
            std::optional<std::uint64_t> want;
        };
        for (auto const m : modes)
        {
            hook::XFLRoundModeGuard const g{m};
            for (auto const& r : {
                     // 16 digits is the most
                     Int{xfl(9999999999999999, 0), 0u, 9999999999999999ULL},
                     Int{xfl(1000000000000000, 0), 0u, 1000000000000000ULL},
                     // 17 digits
                     Int{xfl(9999999999999999, 0), 1u, std::nullopt},
                     Int{xfl(1, 0), 0u, 1ULL},
                     // 9.999...: one digit is left, then none
                     Int{xfl(9999999999999999, -15), 0u, 9ULL},
                     Int{xfl(9999999999999999, -16), 0u, 0ULL},
                     // 1.9 is truncated; the sign is dropped
                     Int{xfl(19, -1), 0u, 1ULL},
                     Int{xfl(-19, -1), 1u, 19ULL},
                     Int{xfl(9999999999999999, -16), 1u, 9ULL},
                     // far too large, with either argument
                     Int{xfl(1, 95), 0u, std::nullopt},
                     Int{xfl(1, 0), 4294967295u, std::nullopt},
                     Int{xfl(1, 0), 16u, std::nullopt},
                     // zero, with any argument
                     Int{XFL{}, 4294967295u, 0ULL},
                     // the smallest value
                     Int{xfl(1000000000000000, -96), 0u, 0ULL},
                     Int{xfl(1234567890123456, -10), 3u, 123456789ULL},
                     Int{xfl(1234567890123456, -10), 10u, 1234567890123456ULL},
                 })
            {
                auto const what = describe(r.v) + " dp " + std::to_string(r.dp);
                try
                {
                    auto const got = r.v.toInteger(r.dp);
                    BEAST_EXPECTS(r.want && got == *r.want, what);
                }
                catch (std::overflow_error const&)
                {
                    BEAST_EXPECTS(!r.want, what);
                }
            }
        }
    }

    void
    testAdd()
    {
        testcase("operator+");

        // The sum is not negative; the negated operands give the negation.
        for (auto const& r : {
                 // 1 + 1e-20, shift 20: 1.000000000000000|00001
                 Bin{xfl(1, 0),
                     xfl(1, -20),
                     between(1000000000000000, -15, false)},
                 // 1 - 1e-20, shift 20: 9.999999999999999|9999e-1
                 Bin{xfl(1, 0), xfl(-1, -20), carry(-16, true)},
                 // shift 17: 9.999999999999999|0000000000000001e-1
                 Bin{xfl(1, 0), xfl(-9999999999999999, -32), carry(-16, false)},
                 // 1 - 1e-40, shift 40:
                 // 9.999999999999999|999999999999999999999999e-1
                 Bin{xfl(1, 0), xfl(-1, -40), carry(-16, true)},
                 // shift 23: 9.999999999999999|00000001e15
                 Bin{xfl(9999999999999999, 0),
                     xfl(1000000000000000, -23),
                     carry(0, false)},
                 // shift 24, subtracted: 9.999999999999998|999999999e15
                 Bin{xfl(9999999999999999, 0),
                     xfl(-1000000000000000, -24),
                     between(9999999999999998, 0, true)},
                 // shift 30: 9.999999999999999|000000000000001e15
                 Bin{xfl(9999999999999999, 0),
                     xfl(1000000000000000, -30),
                     carry(0, false)},
                 // carry after rounding up: 9.999999999999999|6e15
                 Bin{xfl(9999999999999999, 0), xfl(6, -1), carry(0, true)},
                 // exact carry: 1e16
                 Bin{xfl(9999999999999999, 0),
                     xfl(1, 0),
                     exact(1000000000000000, 1)},
                 // tie, kept digit even: 1.000000000000000|5e15
                 Bin{xfl(1000000000000000, 0),
                     xfl(5, -1),
                     between(1000000000000000, 0, false)},
                 // tie, kept digit odd: 1.000000000000001|5e15
                 Bin{xfl(1000000000000001, 0),
                     xfl(5, -1),
                     between(1000000000000001, 0, true)},
                 // exact difference: 1e-16
                 Bin{xfl(1, 0),
                     xfl(-9999999999999999, -16),
                     exact(1000000000000000, -31)},
                 // unequal exponents, opposite signs:
                 // 1.234567791358023|89012346e20
                 Bin{xfl(1234567890123456, 5),
                     xfl(-9876543210987654, -3),
                     between(1234567791358023, 5, true)},
                 // cancels to 1e-96, below the smallest value
                 Bin{xfl(1000000000000001, -96),
                     xfl(-1000000000000000, -96),
                     {zero, xfl(1000000000000000, -96), false}},
                 // cancels to zero: 0
                 Bin{xfl(5, 0), xfl(-5, 0), {zero, zero, false}},
                 // overflow only after rounding up: 9.999999999999999|1e95
                 Bin{xfl(9999999999999999, 80),
                     xfl(1, 79),
                     {xfl(9999999999999999, 80), throws, false}},
                 // overflow before rounding: 1e96
                 Bin{xfl(9999999999999999, 80),
                     xfl(1, 80),
                     {throws, throws, false}},
             })
        {
            auto const what = describe(r.a) + " + " + describe(r.b);
            expectAndNegated(
                r.res,
                [&](bool n) { return n ? -r.a + -r.b : r.a + r.b; },
                what);
            expectAndNegated(
                r.res,
                [&](bool n) { return n ? -r.b + -r.a : r.b + r.a; },
                what + " commuted");
            expectAndNegated(
                r.res,
                [&](bool n) {
                    XFL z{n ? -r.a : r.a};
                    z += n ? -r.b : r.b;
                    return z;
                },
                what + " by +=");
        }
    }

    void
    testMultiply()
    {
        testcase("operator*");

        for (auto const& r : {
                 // 32 digits: 9.999999999999998|0000000000000001e31
                 Bin{xfl(9999999999999999, 0),
                     xfl(9999999999999999, 0),
                     between(9999999999999998, 16, false)},
                 // 32 digits, above half: 1.111111111111110|8888888888888889e-1
                 Bin{xfl(3333333333333333, -16),
                     xfl(3333333333333333, -16),
                     between(1111111111111110, -16, true)},
                 // exact: 9.999999999999999e-1
                 Bin{xfl(3, 0),
                     xfl(3333333333333333, -16),
                     exact(9999999999999999, -16)},
                 // underflow: 1e-100
                 Bin{xfl(1, -50),
                     xfl(1, -50),
                     {zero, xfl(1000000000000000, -96), false}},
                 // half the smallest value: 5e-82
                 Bin{xfl(1, -81),
                     xfl(5, -1),
                     {zero, xfl(1000000000000000, -96), false}},
                 // overflow before rounding: 1.099999999999999|89e96
                 Bin{xfl(9999999999999999, 80),
                     xfl(11, -1),
                     {throws, throws, false}},
                 // exact, the largest value: 9.999999999999999e95
                 Bin{xfl(9999999999999999, 80),
                     xfl(1, 0),
                     exact(9999999999999999, 80)},
                 // unequal exponents: 1.219326311370217|1333485751812224e8
                 Bin{xfl(1234567890123456, 7),
                     xfl(9876543210987654, -30),
                     between(1219326311370217, -7, false)},
             })
        {
            auto const what = describe(r.a) + " * " + describe(r.b);
            expectAndNegated(
                r.res, [&](bool n) { return (n ? -r.a : r.a) * r.b; }, what);
            expectAndNegated(
                r.res,
                [&](bool n) { return r.b * (n ? -r.a : r.a); },
                what + " commuted");
        }
    }

    void
    testDivide()
    {
        testcase("operator/");

        for (auto const& r : {
                 // 2/3: 6.666666666666666|666666666666666666666666...e-1
                 Bin{xfl(2, 0),
                     xfl(3, 0),
                     between(6666666666666666, -16, true)},
                 // 1/7: 1.428571428571428|571428571428571428571428...e-1
                 Bin{xfl(1, 0),
                     xfl(7, 0),
                     between(1428571428571428, -16, true)},
                 // 17 digit quotient: 1.000000000000000|10000000000000001...e-1
                 Bin{xfl(1000000000000000, 0),
                     xfl(9999999999999999, 0),
                     between(1000000000000000, -16, false)},
                 // 18 digit quotient:
                 // 2.333333333333333|333333333333333333333333...e0
                 Bin{xfl(7, 0),
                     xfl(3, 0),
                     between(2333333333333333, -15, false)},
                 // dropped digit 0, remainder not zero:
                 // 9.999999999999990|000000000000009999999999...e-1
                 Bin{xfl(1, 0),
                     xfl(1000000000000001, -15),
                     between(9999999999999990, -16, false)},
                 // exact: 2.5e-1
                 Bin{xfl(1, 0), xfl(4, 0), exact(2500000000000000, -16)},
                 // exact, one: 1
                 Bin{xfl(7, 0), xfl(7, 0), exact(1000000000000000, -15)},
                 // underflow: 1e-130
                 Bin{xfl(1, -80),
                     xfl(1, 50),
                     {zero, xfl(1000000000000000, -96), false}},
                 // overflow before rounding: 9.999999999999999e96
                 Bin{xfl(9999999999999999, 80),
                     xfl(1, -1),
                     {throws, throws, false}},
             })
        {
            auto const what = describe(r.a) + " / " + describe(r.b);
            expectAndNegated(
                r.res, [&](bool n) { return (n ? -r.a : r.a) / r.b; }, what);
            expectAndNegated(
                r.res,
                [&](bool n) { return -r.a / (n ? r.b : -r.b); },
                what + " negative divisor");
        }

        // 1/3 rounded, times 3 rounded again
        expectInModes(
            {xfl(9999999999999999, -16),
             xfl(9999999999999999, -16),
             xfl(9999999999999999, -16),
             xfl(1000000000000001, -15),
             xfl(1000000000000001, -15)},
            [&] { return (xfl(1, 0) / xfl(3, 0)) * xfl(3, 0); },
            "1/3*3");

        for (auto const m : modes)
        {
            hook::XFLRoundModeGuard const g{m};
            BEAST_EXPECT(
                threw<std::overflow_error>([&] { return xfl(1, 0) / XFL{}; }));
            BEAST_EXPECT(
                threw<std::overflow_error>([&] { return XFL{} / XFL{}; }));
        }
    }

    void
    testMulRatio()
    {
        testcase("mulRatio");

        // x * num / den, rounded once
        struct Ratio
        {
            XFL x;
            std::uint32_t num;
            std::uint32_t den;
            Bracket res;
        };
        for (
            auto const& r : {
                // 2/3: 6.666666666666666|666666666666666666666666...e-1
                Ratio{xfl(1, 0), 2u, 3u, between(6666666666666666, -16, true)},
                // 0xFFFFFFFF, exact: 4.294967295e9
                Ratio{xfl(1, 0), 4294967295u, 1u, exact(4294967295000000, -6)},
                // 1/0xFFFFFFFF: 2.328306437080797|375431469961868475648078...e-10
                Ratio{
                    xfl(1, 0),
                    1u,
                    4294967295u,
                    between(2328306437080797, -25, false)},
                // dropped digits 00, remainder not zero:
                // 2.328306437080816|001882966608247479099837...e-10
                Ratio{
                    xfl(1000000000000008, -15),
                    1u,
                    4294967295u,
                    between(2328306437080816, -25, false)},
                // 0xFFFFFFFE/0xFFFFFFFF: 9.999999997671693|562919202624568530038131...e-1
                Ratio{
                    xfl(1, 0),
                    4294967294u,
                    4294967295u,
                    between(9999999997671693, -16, true)},
                // 26 digits: 4.294967294999999|5705032705e25
                Ratio{
                    xfl(9999999999999999, 0),
                    4294967295u,
                    1u,
                    between(4294967294999999, 10, true)},
                // overflow: 4.294967294999999|5705032705e105
                Ratio{
                    xfl(9999999999999999, 80),
                    4294967295u,
                    1u,
                    {throws, throws, false}},
                // underflow: 5e-82
                Ratio{
                    xfl(1, -81),
                    1u,
                    2u,
                    {zero, xfl(1000000000000000, -96), false}},
                // 7/9: 9.602194700960213|333333333333333333333333...e17
                Ratio{
                    xfl(1234567890123456, 3),
                    7u,
                    9u,
                    between(9602194700960213, 2, false)},
            })
        {
            auto const what = describe(r.x) + " * " + std::to_string(r.num) +
                " / " + std::to_string(r.den);
            expectAndNegated(
                r.res,
                [&](bool n) { return mulRatio(n ? -r.x : r.x, r.num, r.den); },
                what);
        }

        for (auto const m : modes)
        {
            hook::XFLRoundModeGuard const g{m};
            BEAST_EXPECT(threw<std::overflow_error>(
                [&] { return mulRatio(xfl(1, 0), 5, 0); }));
            BEAST_EXPECT(threw<std::overflow_error>(
                [&] { return mulRatio(XFL{}, 0, 0); }));
        }
    }

    void
    testLogRootErrors()
    {
        testcase("logBase10 and root errors");

        for (auto const m : modes)
        {
            hook::XFLRoundModeGuard const g{m};
            BEAST_EXPECT(
                threw<std::domain_error>([&] { return logBase10(XFL{}); }));
            BEAST_EXPECT(threw<std::domain_error>(
                [&] { return logBase10(xfl(-1, 0)); }));
            BEAST_EXPECT(
                threw<std::domain_error>([&] { return root(XFL{}, 2); }));
            BEAST_EXPECT(
                threw<std::domain_error>([&] { return root(xfl(-4, 0), 2); }));
            BEAST_EXPECT(
                threw<std::domain_error>([&] { return root(xfl(4, 0), 0); }));
            // the first root of a value is the value
            BEAST_EXPECT(root(xfl(4, 0), 1) == xfl(4, 0));
            BEAST_EXPECT(
                root(xfl(1234567890123456, 7), 1) == xfl(1234567890123456, 7));
            BEAST_EXPECT(
                root(xfl(1000000000000000, -96), 1) ==
                xfl(1000000000000000, -96));
            BEAST_EXPECT(
                root(xfl(9999999999999999, 80), 1) ==
                xfl(9999999999999999, 80));
        }
    }

    // logBase10 and root round in the mode in effect. The expected values are
    // fixed, and a random set is checked against 400-bit arithmetic.
    void
    testLogRootModes()
    {
        testcase("logBase10 and root in each mode");

        namespace mp = boost::multiprecision;
        using float400 =
            mp::number<mp::cpp_bin_float<400, mp::digit_base_2>, mp::et_off>;

        // fixed values: the result for to_nearest, towards_zero, downward,
        // upward and away_from_zero, in this order
        struct Case
        {
            XFL x;
            unsigned n;  // 0: log10
            std::array<XFL, 5> want;
        };
        auto const two = xfl(2, 0);
        auto const half = xfl(5, -1);
        for (auto const& c : {
                 // 1.4142135623730950488...
                 Case{
                     two,
                     2,
                     {xfl(1414213562373095LL, -15),
                      xfl(1414213562373095LL, -15),
                      xfl(1414213562373095LL, -15),
                      xfl(1414213562373096LL, -15),
                      xfl(1414213562373096LL, -15)}},
                 // 0.30102999566398119521...
                 Case{
                     two,
                     0,
                     {xfl(3010299956639812LL, -16),
                      xfl(3010299956639811LL, -16),
                      xfl(3010299956639811LL, -16),
                      xfl(3010299956639812LL, -16),
                      xfl(3010299956639812LL, -16)}},
                 // 1.00000000000000000000000023283064...
                 Case{
                     xfl(1000000000000001LL, -15),
                     4294967295u,
                     {xfl(1000000000000000LL, -15),
                      xfl(1000000000000000LL, -15),
                      xfl(1000000000000000LL, -15),
                      xfl(1000000000000001LL, -15),
                      xfl(1000000000000001LL, -15)}},
                 // -0.30102999566398119521...
                 Case{
                     half,
                     0,
                     {xfl(-3010299956639812LL, -16),
                      xfl(-3010299956639811LL, -16),
                      xfl(-3010299956639812LL, -16),
                      xfl(-3010299956639811LL, -16),
                      xfl(-3010299956639812LL, -16)}},
             })
        {
            int i = 0;
            for (auto const m : modes)
            {
                hook::XFLRoundModeGuard const g{m};
                auto const got = c.n == 0 ? logBase10(c.x) : root(c.x, c.n);
                BEAST_EXPECTS(
                    got == c.want[i],
                    std::string{c.n == 0 ? "log10 " : "root "} +
                        std::to_string(c.n) + " of " + describe(c.x) + " in " +
                        modeNames[i]);
                ++i;
            }
        }

        // exact results are the same in every mode
        for (auto const m : modes)
        {
            hook::XFLRoundModeGuard const g{m};
            BEAST_EXPECT(root(xfl(4, 0), 2) == xfl(2, 0));
            BEAST_EXPECT(root(xfl(8, 0), 3) == xfl(2, 0));
            BEAST_EXPECT(logBase10(xfl(1000, 0)) == xfl(3, 0));
            BEAST_EXPECT(logBase10(xfl(1, 0)) == XFL{});
            BEAST_EXPECT(
                root(xfl(9999999800000001LL, 0), 2) ==
                xfl(9999999900000000LL, -8));
        }

        std::mt19937_64 rng{31};
        auto const ten = float400(10);
        int checked = 0;
        int wrong = 0;
        auto const compareExact = [&](XFL const& in, unsigned n) {
            float400 const man = in.mantissa();
            float400 v = n == 0
                ? mp::log10(man * mp::pow(ten, in.exponent()))
                : mp::exp(mp::log(man * mp::pow(ten, in.exponent())) / n);
            bool const neg = v < 0;
            v = mp::abs(v);
            // log10 of 1
            if (v < mp::ldexp(float400(1), -200))
                return;
            // the value as a 16 digit mantissa and a fraction
            std::int32_t e =
                static_cast<std::int32_t>(mp::ilogb(v) * 0.30103) - 3;
            float400 scaled = v * mp::pow(ten, 15 - e);
            while (scaled >= 1e16)
            {
                scaled /= 10;
                ++e;
            }
            while (scaled < 1e15)
            {
                scaled *= 10;
                --e;
            }
            float400 whole = mp::floor(scaled);
            float400 frac = scaled - whole;
            float400 const eps = mp::ldexp(float400(1), -300);
            bool isExact = false;
            if (frac < eps)
                isExact = true;
            else if (1 - frac < eps)
            {
                whole += 1;
                isExact = true;
            }
            ++checked;
            for (auto const m : modes)
            {
                bool up = false;
                if (!isExact)
                {
                    switch (m)
                    {
                        case XFL::to_nearest:
                            up = frac > 0.5;
                            break;
                        case XFL::towards_zero:
                            break;
                        case XFL::downward:
                            up = neg;
                            break;
                        case XFL::upward:
                            up = !neg;
                            break;
                        case XFL::away_from_zero:
                            up = true;
                            break;
                    }
                }
                auto mag = (whole + (up ? 1 : 0)).convert_to<std::int64_t>();
                std::int32_t exp = e - 15;
                if (mag > 9999999999999999LL)
                {
                    mag /= 10;
                    ++exp;
                }
                hook::XFLRoundModeGuard const g{m};
                auto const got = n == 0 ? logBase10(in) : root(in, n);
                wrong += got != XFL{neg ? -mag : mag, exp};
            }
        };
        for (int i = 0; i < 600; ++i)
        {
            XFL const in{
                1000000000000000LL +
                    static_cast<std::int64_t>(rng() % 9000000000000000ULL),
                static_cast<std::int32_t>(rng() % 177) - 96};
            compareExact(in, 0);
            if (i % 3 == 0)
                for (unsigned const n : {2u, 3u, 7u, 10u, 4294967295u})
                    compareExact(in, n);
        }
        for (std::int64_t r = 2; r < 400; r += 7)
            for (unsigned const n : {2u, 3u, 4u})
            {
                std::int64_t p = 1;
                for (unsigned j = 0; j < n; ++j)
                    p *= r;
                compareExact(XFL{p, 0}, n);
            }
        for (int j = -80; j <= 80; j += 3)
            compareExact(XFL{1, j}, 0);
        BEAST_EXPECT(checked > 1000);
        BEAST_EXPECTS(wrong == 0, std::to_string(wrong));
    }

    void
    testMode()
    {
        testcase("rounding mode state");

        // a guard sets the mode and restores the previous one; the default
        // truncates
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);
        {
            hook::XFLRoundModeGuard const g{XFL::upward};
            BEAST_EXPECT(XFL::getround() == XFL::upward);
            {
                hook::XFLRoundModeGuard const g2{XFL::downward};
                BEAST_EXPECT(XFL::getround() == XFL::downward);
            }
            BEAST_EXPECT(XFL::getround() == XFL::upward);
        }
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);
        // setround returns the previous mode
        {
            auto const prev = XFL::setround(XFL::upward);
            BEAST_EXPECT(prev == XFL::towards_zero);
            BEAST_EXPECT(XFL::getround() == XFL::upward);
            BEAST_EXPECT(XFL::setround(prev) == XFL::upward);
        }
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);

        // the mode is restored when an operation throws inside the scope
        BEAST_EXPECT(threw<std::overflow_error>([&] {
            hook::XFLRoundModeGuard const g{XFL::away_from_zero};
            return xfl(1, 0) / XFL{};
        }));
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);
        BEAST_EXPECT(threw<std::overflow_error>([&] {
            hook::XFLRoundModeGuard const g{XFL::away_from_zero};
            hook::XFLRoundModeGuard const g2{XFL::downward};
            return xfl(1, 96);
        }));
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);

        // the mode is per thread: a new thread starts with towards_zero, and
        // what it sets does not reach this one
        {
            hook::XFLRoundModeGuard const g{XFL::upward};
            XFL::rounding_mode atStart{};
            XFL::rounding_mode inGuard{};
            XFL quotient;
            XFL upQuotient;
            std::thread t{[&] {
                atStart = XFL::getround();
                quotient = xfl(2, 0) / xfl(3, 0);
                hook::XFLRoundModeGuard const g2{XFL::downward};
                inGuard = XFL::getround();
            }};
            t.join();
            upQuotient = xfl(2, 0) / xfl(3, 0);
            BEAST_EXPECT(atStart == XFL::towards_zero);
            BEAST_EXPECT(inGuard == XFL::downward);
            BEAST_EXPECT(XFL::getround() == XFL::upward);
            // 0.6666666666666666 truncated, ...667 upward
            BEAST_EXPECT(quotient == xfl(6666666666666666, -16));
            BEAST_EXPECT(upQuotient == xfl(6666666666666667, -16));
        }
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);
    }

    void
    run() override
    {
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);
        testZero();
        testConstructors();
        testEncoding();
        testOrder();
        testToInteger();
        testAdd();
        testMultiply();
        testDivide();
        testMulRatio();
        testLogRootErrors();
        testLogRootModes();
        testMode();
        BEAST_EXPECT(XFL::getround() == XFL::towards_zero);
    }
};

BEAST_DEFINE_TESTSUITE(XFL, app, ripple);

}  // namespace test
}  // namespace ripple
