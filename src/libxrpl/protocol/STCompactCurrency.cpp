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

#include <xrpl/protocol/STCompactCurrency.h>

#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/Serializer.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace ripple {

namespace {
constexpr std::size_t codeOffset = 12;
constexpr std::size_t codeLength = 3;
}  // namespace

STCompactCurrency::STCompactCurrency(
    SField const& name,
    Currency const& currency)
    : STBase(name), currency_(currency)
{
}

STCompactCurrency::STCompactCurrency(SerialIter& sit, SField const& name)
    : STBase(name)
{
    auto const length = sit.get8();
    if (length == codeLength)
    {
        Slice const code = sit.getSlice(codeLength);
        std::memcpy(currency_.data() + codeOffset, code.data(), codeLength);
        if (!isShort(currency_))
            Throw<std::runtime_error>("CompactCurrency: empty currency code");
    }
    else if (length == Currency::bytes)
    {
        currency_ = sit.get160();
        if (isShort(currency_))
            Throw<std::runtime_error>(
                "CompactCurrency: standard code in long form");
    }
    else
        Throw<std::runtime_error>("CompactCurrency: invalid length");
}

STCompactCurrency&
STCompactCurrency::operator=(Currency const& currency)
{
    currency_ = currency;
    return *this;
}

SerializedTypeID
STCompactCurrency::getSType() const
{
    return STI_COMPACT_CURRENCY;
}

std::string
STCompactCurrency::getText() const
{
    return to_string(currency_);
}

Json::Value
STCompactCurrency::getJson(JsonOptions) const
{
    return to_string(currency_);
}

void
STCompactCurrency::add(Serializer& s) const
{
    XRPL_ASSERT(
        getFName().isBinary(),
        "ripple::STCompactCurrency::add : field is binary");
    XRPL_ASSERT(
        getFName().fieldType == getSType(),
        "ripple::STCompactCurrency::add : field type match");
    if (isShort(currency_))
    {
        s.add8(codeLength);
        s.addRaw(currency_.data() + codeOffset, codeLength);
    }
    else
    {
        s.add8(Currency::bytes);
        s.addBitString(currency_);
    }
}

bool
STCompactCurrency::isEquivalent(STBase const& t) const
{
    auto const* v = dynamic_cast<STCompactCurrency const*>(&t);
    return v && currency_ == v->currency_;
}

bool
STCompactCurrency::isDefault() const
{
    return currency_.isZero();
}

Currency const&
STCompactCurrency::value() const noexcept
{
    return currency_;
}

void
STCompactCurrency::setValue(Currency const& currency)
{
    currency_ = currency;
}

bool
STCompactCurrency::isShort(Currency const& currency)
{
    auto const* const b = currency.data();
    auto const zero = [](std::uint8_t c) { return c == 0; };
    return std::all_of(b, b + codeOffset, zero) &&
        std::all_of(b + codeOffset + codeLength, b + Currency::bytes, zero) &&
        !std::all_of(b + codeOffset, b + codeOffset + codeLength, zero);
}

STBase*
STCompactCurrency::copy(std::size_t n, void* buf) const
{
    return emplace(n, buf, *this);
}

STBase*
STCompactCurrency::move(std::size_t n, void* buf)
{
    return emplace(n, buf, std::move(*this));
}

}  // namespace ripple
