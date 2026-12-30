#include <xrpld/app/hook/HookAPI.h>
#include <xrpld/app/hook/XFL.h>
#include <boost/multiprecision/cpp_bin_float.hpp>
#include <boost/version.hpp>
#include <limits>
#include <stdexcept>
#include <utility>

namespace hook {

using u128 = unsigned __int128;

static_assert(XFL::minMantissa == hook_float::minMantissa);
static_assert(XFL::maxMantissa == hook_float::maxMantissa);
static_assert(XFL::minExponent == hook_float::minExponent);
static_assert(XFL::maxExponent == hook_float::maxExponent);

thread_local XFL::rounding_mode XFL::mode_ = XFL::towards_zero;

XFL::rounding_mode
XFL::getround()
{
    return mode_;
}

XFL::rounding_mode
XFL::setround(rounding_mode mode)
{
    return std::exchange(mode_, mode);
}

namespace {

u128
pow10(int n)
{
    u128 p = 1;
    while (n-- > 0)
        p *= 10;
    return p;
}

int
digits(u128 v)
{
    int n = 0;
    for (; v != 0; v /= 10)
        ++n;
    return n;
}
}  // namespace

XFL::XFL(std::int64_t mantissa, std::int32_t exponent)
    : XFL{mantissa < 0,
          mantissa < 0 ? 0 - static_cast<std::uint64_t>(mantissa)
                       : static_cast<std::uint64_t>(mantissa),
          exponent}
{
}

XFL::XFL(bool negative, std::uint64_t magnitude, std::int32_t exponent)
{
    round(negative, magnitude, exponent, false);
}

std::optional<XFL>
XFL::fromXFL(std::uint64_t encoded) noexcept
{
    XFL x;
    if (encoded == 0)
        return x;
    auto const man = hook_float::get_mantissa(encoded);
    auto const exp = hook_float::get_exponent(encoded);
    if (!man || !exp || man.value() < minMantissa ||
        man.value() > maxMantissa || exp.value() < minExponent ||
        exp.value() > maxExponent)
        return std::nullopt;
    x.mantissa_ = hook_float::is_negative(encoded) ? -man.value() : man.value();
    x.exponent_ = exp.value();
    return x;
}

std::uint64_t
XFL::toXFL() const noexcept
{
    if (mantissa_ == 0)
        return 0;
    return hook_float::make_float(
               mantissa_ < 0 ? -mantissa_ : mantissa_, exponent_, mantissa_ < 0)
        .value();
}

void
XFL::round(bool negative, u128 mag, std::int64_t exponent, bool inexact)
{
    if (mag == 0)
    {
        mantissa_ = 0;
        exponent_ = 0;
        return;
    }

    // compare the dropped digits with one half: -1 less, 0 tie, 1 more
    int cmp = -1;
    bool dropped = inexact;
    int const n = digits(mag);
    if (n < 16)
    {
        mag *= pow10(16 - n);
        exponent -= 16 - n;
    }
    else if (n > 16)
    {
        u128 const div = pow10(n - 16);
        u128 const rem = mag % div;
        mag /= div;
        exponent += n - 16;
        dropped |= rem != 0;
        u128 const half = div / 2;
        cmp = rem > half || (rem == half && inexact) ? 1 : rem == half ? 0 : -1;
    }

    bool up = false;
    switch (mode_)
    {
        case to_nearest:
            up = cmp > 0 || (cmp == 0 && (mag & 1));
            break;
        case towards_zero:
            break;
        case downward:
            up = dropped && negative;
            break;
        case upward:
            up = dropped && !negative;
            break;
        case away_from_zero:
            up = dropped;
            break;
    }
    if (up && ++mag > maxMantissa)
    {
        mag = minMantissa;
        ++exponent;
    }

    if (exponent > maxExponent)
        throw std::overflow_error("XFL overflow");
    if (exponent < minExponent)
    {
        // zero, or the smallest value when the mode rounds away from zero
        if (mode_ == away_from_zero ||
            (negative ? mode_ == downward : mode_ == upward))
        {
            mantissa_ = negative ? -minMantissa : minMantissa;
            exponent_ = minExponent;
        }
        else
        {
            mantissa_ = 0;
            exponent_ = 0;
        }
        return;
    }
    mantissa_ = negative ? -static_cast<std::int64_t>(mag)
                         : static_cast<std::int64_t>(mag);
    exponent_ = static_cast<std::int32_t>(exponent);
}

XFL&
XFL::operator+=(XFL const& x)
{
    if (x.mantissa_ == 0)
        return *this;
    if (mantissa_ == 0)
        return *this = x;

    std::int64_t man1 = mantissa_;
    std::int32_t exp1 = exponent_;
    std::int64_t man2 = x.mantissa_;
    std::int32_t exp2 = x.exponent_;
    if (exp1 < exp2)
    {
        std::swap(man1, man2);
        std::swap(exp1, exp2);
    }

    // More than 20 digits apart, the smaller operand cannot reach the 16
    // digits that are kept: only its sign matters.
    std::int32_t shift = exp1 - exp2;
    if (shift > 20)
    {
        shift = 20;
        man2 = man2 < 0 ? -1 : 1;
    }
    __int128 const sum =
        static_cast<__int128>(man1) * static_cast<__int128>(pow10(shift)) +
        man2;
    bool const negative = sum < 0;
    round(
        negative,
        static_cast<u128>(negative ? -sum : sum),
        exp1 - shift,
        false);
    return *this;
}

XFL&
XFL::operator*=(XFL const& x)
{
    bool const negative = (mantissa_ < 0) != (x.mantissa_ < 0);
    u128 const mag = static_cast<u128>(mantissa_ < 0 ? -mantissa_ : mantissa_) *
        static_cast<u128>(x.mantissa_ < 0 ? -x.mantissa_ : x.mantissa_);
    round(negative, mag, std::int64_t{exponent_} + x.exponent_, false);
    return *this;
}

XFL&
XFL::operator/=(XFL const& x)
{
    if (x.mantissa_ == 0)
        throw std::overflow_error("XFL divide by zero");
    if (mantissa_ == 0)
        return *this;

    // with 16 digit mantissas the quotient has 17 or 18 digits
    u128 const den = x.mantissa_ < 0 ? -x.mantissa_ : x.mantissa_;
    u128 const num = static_cast<u128>(mantissa_ < 0 ? -mantissa_ : mantissa_) *
        100'000'000'000'000'000ULL;
    round(
        (mantissa_ < 0) != (x.mantissa_ < 0),
        num / den,
        std::int64_t{exponent_} - x.exponent_ - 17,
        num % den != 0);
    return *this;
}

std::uint64_t
XFL::toInteger(unsigned decimalPlaces) const
{
    if (mantissa_ == 0)
        return 0;
    std::int64_t const k = std::int64_t{exponent_} + decimalPlaces;
    // |mantissa_| has 16 digits: k > 0 makes 17 or more, k < -15 leaves none
    if (k > 0)
        throw std::overflow_error("XFL integer overflow");
    if (k < -15)
        return 0;
    return static_cast<std::uint64_t>(mantissa_ < 0 ? -mantissa_ : mantissa_) /
        static_cast<std::uint64_t>(pow10(static_cast<int>(-k)));
}

XFL
mulRatio(XFL const& x, std::uint32_t num, std::uint32_t den)
{
    if (den == 0)
        throw std::overflow_error("XFL divide by zero");
    if (x.mantissa_ == 0 || num == 0)
        return XFL{};

    // |mantissa| < 10^16 < 2^54 and num < 2^32, so with 10^12 < 2^40 the
    // product is below 2^126. The quotient has at least 17 digits
    // (10^15 * 10^12 / 2^32), so dropping digits from it is what rounding
    // expects when the division leaves a remainder.
    u128 const prod =
        static_cast<u128>(x.mantissa_ < 0 ? -x.mantissa_ : x.mantissa_) * num *
        1'000'000'000'000ULL;
    XFL r;
    r.round(
        x.mantissa_ < 0,
        prod / den,
        std::int64_t{x.exponent_} - 12,
        prod % den != 0);
    return r;
}

namespace {

// log10 and root round the exact value to 16 digits in the current mode. They
// compute on 160-bit software floats, which carry far more digits than the 16
// that are kept.
using float160 = boost::multiprecision::number<
    boost::multiprecision::
        cpp_bin_float<160, boost::multiprecision::digit_base_2>,
    boost::multiprecision::et_off>;
static_assert(std::numeric_limits<float160>::digits == 160);

// The boost version is part of the results: they are whatever its log and exp
// compute. 1.86 and 1.91 give the same 160-bit values. Before allowing
// another version, check that those values are unchanged (HookAPI_test pins a
// hash of them).
static_assert(
    BOOST_VERSION == 108600 || BOOST_VERSION == 109100,
    "XFL log and root: boost version not checked");

// x, as the arguments of XFL::round. x must be positive. The digits that round
// does not see are only known to be nonzero (inexact), unless x is whole in 16
// digits.
struct Digits
{
    std::uint64_t mag;
    std::int32_t exp;
    bool inexact;
};

Digits
digits_of(float160 const& x)
{
    namespace mp = boost::multiprecision;

    // floor(log10(x)) estimated from the binary exponent. One too high is put
    // right below. One too low leaves a mantissa of 17 digits, which round()
    // takes as it is.
    std::int32_t exp = static_cast<std::int64_t>(mp::ilogb(x)) * 30103 / 100000;
    float160 man = x * mp::pow(float160(10), 15 - exp);
    if (man < XFL::minMantissa)
    {
        man *= 10;
        --exp;
    }

    // A result that is exact in 16 digits (the square root of 4) may be
    // computed slightly off: by up to 2^-96 over the nine million such inputs
    // tried. Anything within 2^-64 of a whole mantissa, on either side, is
    // taken to be that mantissa. The exact value is never a tie at the 17th
    // digit: the log10 of a value is rational only for a power of 10, and the
    // n-th power of a 17 digit root has more digits than an XFL holds.
    float160 const eps = mp::ldexp(float160(1), -64);
    float160 whole = mp::floor(man);
    if (whole + 1 - man < eps)
        whole += 1;
    if (mp::abs(man - whole) < eps)
        return {whole.convert_to<std::uint64_t>(), exp - 15, false};

    // one more digit tells round() which side of a tie the value is on
    auto const next = mp::floor((man - whole) * 10).convert_to<std::uint64_t>();
    return {whole.convert_to<std::uint64_t>() * 10 + next, exp - 16, true};
}
}  // namespace

XFL
logBase10(XFL const& x)
{
    namespace mp = boost::multiprecision;

    if (x.mantissa() <= 0)
        throw std::domain_error("XFL log of a non-positive value");

    // log10(man * 10^exp) = log10(man / 10^k) + (exp + k). k is chosen to
    // leave the log within [-0.5, 0.5], so that the sum does not cancel.
    std::int32_t const k = x.mantissa() > 3162277660168379LL ? 16 : 15;
    float160 const result =
        mp::log10(float160(x.mantissa()) / mp::pow(float160(10), k)) +
        (x.exponent() + k);
    if (result == 0)
        return XFL{};
    auto const d = digits_of(mp::abs(result));
    XFL r;
    r.round(result < 0, d.mag, d.exp, d.inexact);
    return r;
}

XFL
root(XFL const& x, unsigned n)
{
    namespace mp = boost::multiprecision;

    if (x.mantissa() <= 0 || n == 0)
        throw std::domain_error("XFL root of a non-positive value");

    float160 const inp =
        float160(x.mantissa()) * mp::pow(float160(10), x.exponent());
    auto const d = digits_of(mp::exp(mp::log(inp) / n));
    XFL r;
    r.round(false, d.mag, d.exp, d.inexact);
    return r;
}

}  // namespace hook
