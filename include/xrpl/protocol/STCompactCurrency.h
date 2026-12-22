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

#ifndef RIPPLE_PROTOCOL_STCOMPACTCURRENCY_H_INCLUDED
#define RIPPLE_PROTOCOL_STCOMPACTCURRENCY_H_INCLUDED

#include <xrpl/basics/CountedObject.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/UintTypes.h>

namespace ripple {

/** A serializable Currency that does not spend 17 bytes on zeros.

    A standard three character currency code occupies bytes 12..14 of the
    160 bit Currency and leaves the rest zero. On the wire this type is a
    length byte followed by either those three bytes, or all twenty for any
    other currency:

        0x03  c0 c1 c2          standard code
        0x14  <20 bytes>        anything else

    Each currency has exactly one encoding: the twenty byte form is refused
    for a currency the three byte form can express. In JSON it reads exactly
    as an STCurrency does ("USD", or 40 hex digits).
*/
class STCompactCurrency final : public STBase,
                                public CountedObject<STCompactCurrency>
{
private:
    Currency currency_{};

public:
    using value_type = Currency;

    STCompactCurrency() = default;
    explicit STCompactCurrency(
        SField const& name,
        Currency const& currency = Currency{});
    STCompactCurrency(SerialIter& sit, SField const& name);

    STCompactCurrency&
    operator=(Currency const& currency);

    SerializedTypeID
    getSType() const override;
    std::string
    getText() const override;
    Json::Value getJson(JsonOptions) const override;
    void
    add(Serializer& s) const override;
    bool
    isEquivalent(STBase const& t) const override;
    bool
    isDefault() const override;

    Currency const&
    value() const noexcept;
    void
    setValue(Currency const& currency);

    /** True if the currency is a standard code: three bytes at offset 12,
        not all zero, and nothing else set. */
    static bool
    isShort(Currency const& currency);

private:
    STBase*
    copy(std::size_t n, void* buf) const override;
    STBase*
    move(std::size_t n, void* buf) override;
};

}  // namespace ripple

#endif
