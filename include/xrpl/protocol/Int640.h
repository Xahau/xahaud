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

#ifndef RIPPLE_PROTOCOL_INT640_H_INCLUDED
#define RIPPLE_PROTOCOL_INT640_H_INCLUDED

#include <boost/multiprecision/cpp_int.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ripple {

class Issue;
class STAmount;
class SerialIter;
class Serializer;

/** A signed 640-bit integer.

    This is the arithmetic type behind integer trust line balances
    (featureIntegerBalances). A balance is a count of IOU quanta, where one
    quantum is 10^-96 of a token: the finest step any legacy
    mantissa/exponent amount can express (mantissa 1, exponent -96).

    Every legacy IOU amount is a whole number of quanta, and the largest one
    ((10^16 - 1) * 10^80 tokens) is (10^16 - 1) * 10^176 quanta, which is
    below 2^638. So 640 bits holds the entire legacy range, with sign, and
    sums and differences of in-range values can never wrap.

    The backend is `checked`, so anything that would exceed 640 bits throws
    std::overflow_error instead of wrapping.
*/
using Int640 = boost::multiprecision::number<
    boost::multiprecision::cpp_int_backend<
        640,
        640,
        boost::multiprecision::signed_magnitude,
        boost::multiprecision::checked,
        void>,
    boost::multiprecision::et_off>;

namespace int640 {

/** A quantum is 10^quantumExponent tokens. Equal to STAmount::cMinOffset. */
inline constexpr int quantumExponent = -96;

/** Largest count of trailing decimal zeros an in-range value can have. */
inline constexpr unsigned maxZeros = 192;

/** Largest mantissa, in bytes, of the serialized form. */
inline constexpr std::size_t maxMantissaBytes = 80;

/** Largest serialized form: header, zero count, mantissa. */
inline constexpr std::size_t maxSerializedBytes = 2 + maxMantissaBytes;

/** 10^n for n in [0, maxZeros]. */
Int640 const&
pow10(unsigned n);

/** Largest magnitude a value may have: the largest legacy IOU amount. */
Int640 const&
maxMagnitude();

/** Smallest non-zero magnitude a 16 digit amount can express (10^-81
    tokens, i.e. 10^15 quanta). */
Int640 const&
minVisible();

bool
inRange(Int640 const& v);

/** Count of decimal digits of a strictly positive value. */
unsigned
decimalDigits(Int640 const& magnitude);

/** The value truncated toward zero to 16 significant decimal digits, in
    STAmount terms: |value| ~= mantissa * 10^exponent tokens.

    `mantissa` is zero only when the value is zero. It is not normalized
    into [10^15, 10^16): STAmount's constructor does that.
*/
struct View16
{
    std::uint64_t mantissa = 0;
    int exponent = 0;
    bool negative = false;
};

View16
truncate16(Int640 const& v);

/** Write the decimal-zero-compressed form.

    byte 0   : 0x00 for zero (and nothing follows), otherwise
               bit 7 = sign (1 is negative), bits 0..6 = N in [1, 80]
    byte 1   : Z in [0, 192], the count of stripped trailing decimal zeros
    byte 2.. : N bytes, big-endian mantissa M; first byte non-zero and
               M not divisible by ten

    value = (-1)^sign * M * 10^Z quanta. Each value has exactly one encoding.

    @throws std::runtime_error if the value is out of range.
*/
void
serialize(Int640 const& v, Serializer& s);

/** Read the decimal-zero-compressed form.

    @throws std::runtime_error on any non-canonical or out of range encoding.
*/
Int640
deserialize(SerialIter& sit);

/** Exact decimal text in tokens, e.g. "-123.45". No exponent is used. */
std::string
toDecimal(Int640 const& v);

/** Parse decimal text in tokens. Accepts an optional leading '-', an
    optional fraction and an optional exponent. Returns nullopt if the text
    is malformed, finer than one quantum or out of range. */
std::optional<Int640>
fromDecimal(std::string_view text);

/** Exact conversion of a legacy IOU amount. Never loses anything.

    @throws std::logic_error if the amount is not an IOU.
*/
Int640
fromAmount(STAmount const& amount);

/** The value as a legacy amount, truncated toward zero to 16 digits.
    Magnitudes below minVisible() come out as zero. */
STAmount
toAmount(Int640 const& v, Issue const& issue);

STAmount
toAmount(View16 const& v, Issue const& issue);

/** True if toAmount() loses nothing. */
bool
isExact16(Int640 const& v);

}  // namespace int640

}  // namespace ripple

#endif
