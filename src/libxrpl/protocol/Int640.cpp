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

#include <xrpl/protocol/Int640.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/Serializer.h>

#include <array>
#include <stdexcept>

namespace ripple {
namespace int640 {

namespace {

struct Tables
{
    std::array<Int640, maxZeros + 1> p10;
    Int640 maxMag;

    Tables()
    {
        p10[0] = 1;
        for (unsigned i = 1; i <= maxZeros; ++i)
            p10[i] = p10[i - 1] * 10;
        // (10^16 - 1) * 10^(cMaxOffset - quantumExponent)
        maxMag = (p10[16] - 1) * p10[176];
    }
};

Tables const&
tables()
{
    static Tables const t;
    return t;
}

}  // namespace

Int640 const&
pow10(unsigned n)
{
    XRPL_ASSERT(n <= maxZeros, "ripple::int640::pow10 : exponent in range");
    if (n > maxZeros)
        Throw<std::runtime_error>("int640::pow10 out of range");
    return tables().p10[n];
}

Int640 const&
maxMagnitude()
{
    return tables().maxMag;
}

Int640 const&
minVisible()
{
    return tables().p10[15];
}

bool
inRange(Int640 const& v)
{
    return boost::multiprecision::abs(v) <= maxMagnitude();
}

unsigned
decimalDigits(Int640 const& magnitude)
{
    XRPL_ASSERT(
        magnitude > 0, "ripple::int640::decimalDigits : positive input");
    if (magnitude <= 0)
        return 0;

    // floor(bits * log10(2)) is within one of the answer. The loops make
    // the result exact without relying on how good the estimate is.
    unsigned const bits = boost::multiprecision::msb(magnitude) + 1;
    unsigned d = (bits * 1233u) >> 12;
    while (d <= maxZeros && magnitude >= pow10(d))
        ++d;
    while (d > 0 && magnitude < pow10(d - 1))
        --d;
    return d;
}

View16
truncate16(Int640 const& v)
{
    View16 ret;
    if (v == 0)
        return ret;

    Int640 const mag = boost::multiprecision::abs(v);
    unsigned const d = decimalDigits(mag);
    ret.negative = v < 0;
    if (d <= 16)
    {
        ret.mantissa = mag.convert_to<std::uint64_t>();
        ret.exponent = quantumExponent;
    }
    else
    {
        ret.mantissa = Int640(mag / pow10(d - 16)).convert_to<std::uint64_t>();
        ret.exponent = quantumExponent + static_cast<int>(d - 16);
    }
    return ret;
}

void
serialize(Int640 const& v, Serializer& s)
{
    if (v == 0)
    {
        s.add8(0);
        return;
    }

    if (!inRange(v))
        Throw<std::runtime_error>("Int640 out of range");

    Int640 mag = boost::multiprecision::abs(v);
    unsigned zeros = 0;

    // Strip trailing decimal zeros by binary descent: 128, 64, ... 1.
    for (unsigned k = 128; k != 0; k >>= 1)
    {
        if (zeros + k > maxZeros)
            continue;
        Int640 q, r;
        boost::multiprecision::divide_qr(mag, pow10(k), q, r);
        if (r == 0)
        {
            mag = q;
            zeros += k;
        }
    }

    std::array<std::uint8_t, maxMantissaBytes> buf;
    auto const end = boost::multiprecision::export_bits(mag, buf.begin(), 8);
    auto const n = static_cast<std::size_t>(end - buf.begin());
    XRPL_ASSERT(
        n >= 1 && n <= maxMantissaBytes,
        "ripple::int640::serialize : mantissa length");

    s.add8(static_cast<unsigned char>(n | (v < 0 ? 0x80u : 0u)));
    s.add8(static_cast<unsigned char>(zeros));
    s.addRaw(buf.data(), static_cast<int>(n));
}

Int640
deserialize(SerialIter& sit)
{
    auto const header = sit.get8();
    if (header == 0)
        return Int640{0};

    bool const negative = (header & 0x80u) != 0;
    std::size_t const n = header & 0x7Fu;
    if (n == 0 || n > maxMantissaBytes)
        Throw<std::runtime_error>("Int640: invalid mantissa length");

    unsigned const zeros = sit.get8();
    if (zeros > maxZeros)
        Throw<std::runtime_error>("Int640: invalid zero count");

    Slice const raw = sit.getSlice(n);
    if (raw[0] == 0)
        Throw<std::runtime_error>("Int640: leading zero byte");

    Int640 mantissa;
    boost::multiprecision::import_bits(
        mantissa, raw.data(), raw.data() + raw.size(), 8);

    if (boost::multiprecision::integer_modulus(mantissa, 10u) == 0)
        Throw<std::runtime_error>("Int640: uncompressed decimal zero");

    // 10^(digits + zeros - 1) <= value, so this rejects anything at or
    // above 10^192 before the multiplication could overflow.
    if (decimalDigits(mantissa) + zeros > maxZeros)
        Throw<std::runtime_error>("Int640: value out of range");

    Int640 v = mantissa * pow10(zeros);
    if (v > maxMagnitude())
        Throw<std::runtime_error>("Int640: value out of range");

    return negative ? Int640(-v) : v;
}

std::string
toDecimal(Int640 const& v)
{
    if (v == 0)
        return "0";

    constexpr std::size_t scale = -quantumExponent;
    std::string digits = boost::multiprecision::abs(v).str();
    std::string ret;
    ret.reserve(digits.size() + scale + 3);
    if (v < 0)
        ret.push_back('-');

    std::string frac;
    if (digits.size() > scale)
    {
        ret.append(digits, 0, digits.size() - scale);
        frac.assign(digits, digits.size() - scale, scale);
    }
    else
    {
        ret.push_back('0');
        frac.assign(scale - digits.size(), '0');
        frac += digits;
    }

    if (auto const last = frac.find_last_not_of('0'); last != std::string::npos)
    {
        ret.push_back('.');
        ret.append(frac, 0, last + 1);
    }
    return ret;
}

std::optional<Int640>
fromDecimal(std::string_view text)
{
    if (text.empty() || text.size() > 512)
        return std::nullopt;

    std::size_t i = 0;
    bool negative = false;
    if (text[i] == '-')
    {
        negative = true;
        ++i;
    }

    std::string digits;
    digits.reserve(text.size());
    long fracLen = 0;
    bool seenPoint = false;
    for (; i < text.size(); ++i)
    {
        char const c = text[i];
        if (c >= '0' && c <= '9')
        {
            digits.push_back(c);
            if (seenPoint)
                ++fracLen;
        }
        else if (c == '.' && !seenPoint)
            seenPoint = true;
        else
            break;
    }
    if (digits.empty())
        return std::nullopt;

    long exponent = 0;
    if (i < text.size())
    {
        if (text[i] != 'e' && text[i] != 'E')
            return std::nullopt;
        ++i;
        bool expNegative = false;
        if (i < text.size() && (text[i] == '+' || text[i] == '-'))
        {
            expNegative = text[i] == '-';
            ++i;
        }
        if (i == text.size() || text.size() - i > 4)
            return std::nullopt;
        for (; i < text.size(); ++i)
        {
            char const c = text[i];
            if (c < '0' || c > '9')
                return std::nullopt;
            exponent = exponent * 10 + (c - '0');
        }
        if (expNegative)
            exponent = -exponent;
    }

    auto const first = digits.find_first_not_of('0');
    if (first == std::string::npos)
        return Int640{0};
    digits.erase(0, first);

    // value = digits * 10^shift quanta
    long shift = exponent - fracLen - quantumExponent;
    while (shift < 0 && digits.back() == '0')
    {
        digits.pop_back();
        ++shift;
    }
    if (shift < 0)
        return std::nullopt;  // finer than one quantum
    if (static_cast<long>(digits.size()) + shift > static_cast<long>(maxZeros))
        return std::nullopt;  // at or above 10^192

    Int640 v{digits};
    v *= pow10(static_cast<unsigned>(shift));
    if (v > maxMagnitude())
        return std::nullopt;
    return negative ? Int640(-v) : v;
}

Int640
fromAmount(STAmount const& amount)
{
    if (amount.native() || !amount.holds<Issue>())
        Throw<std::logic_error>("int640::fromAmount: not an IOU amount");

    if (amount == beast::zero)
        return Int640{0};

    XRPL_ASSERT(
        amount.exponent() >= quantumExponent &&
            amount.exponent() <= STAmount::cMaxOffset,
        "ripple::int640::fromAmount : canonical exponent");

    Int640 v{amount.mantissa()};
    v *= pow10(static_cast<unsigned>(amount.exponent() - quantumExponent));
    return amount.negative() ? Int640(-v) : v;
}

STAmount
toAmount(View16 const& v, Issue const& issue)
{
    if (v.mantissa == 0)
        return STAmount{issue};
    return STAmount{issue, v.mantissa, v.exponent, v.negative};
}

STAmount
toAmount(Int640 const& v, Issue const& issue)
{
    return toAmount(truncate16(v), issue);
}

bool
isExact16(Int640 const& v)
{
    if (v == 0)
        return true;
    Int640 const mag = boost::multiprecision::abs(v);
    if (mag < minVisible())
        return false;
    unsigned const d = decimalDigits(mag);
    if (d <= 16)
        return true;
    return mag % pow10(d - 16) == 0;
}

}  // namespace int640
}  // namespace ripple
