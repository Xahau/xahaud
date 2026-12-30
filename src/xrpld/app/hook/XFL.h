#ifndef HOOK_XFL_INCLUDED
#define HOOK_XFL_INCLUDED 1

#include <cstdint>
#include <optional>

namespace hook {

// The Hook float: a sign, a mantissa of 16 decimal digits and an exponent,
// with zero as 0. The arithmetic is exact and rounds once, in the mode set by
// setround. A result above the range throws std::overflow_error. A result
// below it is zero, except when the mode rounds away from zero for its sign
// (away_from_zero; upward, positive; downward, negative): then it is the
// smallest value.
class XFL
{
    // signed, 0 or 10^15 <= |mantissa_| < 10^16
    std::int64_t mantissa_{0};
    std::int32_t exponent_{0};

public:
    constexpr static std::int64_t minMantissa = 1'000'000'000'000'000LL;
    constexpr static std::int64_t maxMantissa = 9'999'999'999'999'999LL;
    constexpr static std::int32_t minExponent = -96;
    constexpr static std::int32_t maxExponent = 80;

    explicit XFL() = default;

    // mantissa * 10^exponent, normalized to 16 digits
    explicit XFL(std::int64_t mantissa, std::int32_t exponent);
    explicit XFL(bool negative, std::uint64_t magnitude, std::int32_t exponent);

    std::int64_t
    mantissa() const noexcept
    {
        return mantissa_;
    }

    std::int32_t
    exponent() const noexcept
    {
        return exponent_;
    }

    // The 64 bit encoding. nullopt when the value is not canonical: the sign
    // bit set, or a mantissa or exponent out of range.
    static std::optional<XFL>
    fromXFL(std::uint64_t encoded) noexcept;

    std::uint64_t
    toXFL() const noexcept;

    // Zero stays zero.
    XFL
    operator-() const noexcept
    {
        XFL x{*this};
        x.mantissa_ = -x.mantissa_;
        return x;
    }

    friend bool
    operator==(XFL const& x, XFL const& y) noexcept = default;

    friend bool
    operator<(XFL const& x, XFL const& y) noexcept
    {
        bool const xneg = x.mantissa_ < 0;
        if (xneg != (y.mantissa_ < 0))
            return xneg;
        if (x.mantissa_ == 0 || y.mantissa_ == 0)
            return xneg ? false : x.mantissa_ == 0 && y.mantissa_ != 0;
        if (x.exponent_ != y.exponent_)
            return (x.exponent_ < y.exponent_) != xneg;
        return x.mantissa_ < y.mantissa_;
    }

    // |*this| * 10^decimalPlaces truncated to an integer, whatever the
    // rounding mode. Throws std::overflow_error when the integer has more
    // than 16 digits.
    std::uint64_t
    toInteger(unsigned decimalPlaces = 0) const;

    XFL&
    operator+=(XFL const& x);
    XFL&
    operator*=(XFL const& x);
    // Division by zero throws std::overflow_error.
    XFL&
    operator/=(XFL const& x);

    // Thread local rounding control. Default is towards_zero.
    // The first four are those of Number. away_from_zero is the opposite of
    // towards_zero: the magnitude is rounded up.
    enum rounding_mode {
        to_nearest,
        towards_zero,
        downward,
        upward,
        away_from_zero
    };
    static rounding_mode
    getround();
    // Returns previously set mode
    static rounding_mode
    setround(rounding_mode mode);

private:
    static thread_local rounding_mode mode_;

    friend XFL
    logBase10(XFL const& x);
    friend XFL
    root(XFL const& x, unsigned n);
    friend XFL
    mulRatio(XFL const& x, std::uint32_t num, std::uint32_t den);

    // Sets *this to the rounded value; mag 0 gives zero. inexact: nonzero
    // digits below mag were already dropped, which requires mag to have
    // more than 16 digits.
    void
    round(
        bool negative,
        unsigned __int128 mag,
        std::int64_t exponent,
        bool inexact);
};

inline XFL
operator+(XFL const& x, XFL const& y)
{
    XFL z{x};
    z += y;
    return z;
}

inline XFL
operator*(XFL const& x, XFL const& y)
{
    XFL z{x};
    z *= y;
    return z;
}

inline XFL
operator/(XFL const& x, XFL const& y)
{
    XFL z{x};
    z /= y;
    return z;
}

// x * num / den, rounded once. Throws std::overflow_error when den is 0.
XFL
mulRatio(XFL const& x, std::uint32_t num, std::uint32_t den);

// log10(x), x > 0, rounded from the exact value
XFL
logBase10(XFL const& x);

// x^(1/n), x > 0, n >= 1, rounded from the exact value
XFL
root(XFL const& x, unsigned n);

// Sets the new mode and restores the old mode when it leaves scope.
class XFLRoundModeGuard
{
    XFL::rounding_mode saved_;

public:
    explicit XFLRoundModeGuard(XFL::rounding_mode mode) noexcept
        : saved_{XFL::setround(mode)}
    {
    }

    ~XFLRoundModeGuard()
    {
        XFL::setround(saved_);
    }

    XFLRoundModeGuard(XFLRoundModeGuard const&) = delete;

    XFLRoundModeGuard&
    operator=(XFLRoundModeGuard const&) = delete;
};

}  // namespace hook

#endif
