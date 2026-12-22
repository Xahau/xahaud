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

#include <xrpl/protocol/STInt640.h>

#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/Serializer.h>

#include <stdexcept>

namespace ripple {

STInt640::STInt640(SField const& field, Int640 const& value) : STBase(field)
{
    setValue(value);
}

STInt640::STInt640(SerialIter& sit, SField const& field) : STBase(field)
{
    value_ = int640::deserialize(sit);
    view_ = int640::truncate16(value_);
}

STInt640&
STInt640::operator=(Int640 const& value)
{
    setValue(value);
    return *this;
}

SerializedTypeID
STInt640::getSType() const
{
    return STI_INT640;
}

std::string
STInt640::getText() const
{
    return int640::toDecimal(value_);
}

void
STInt640::add(Serializer& s) const
{
    XRPL_ASSERT(
        getFName().isBinary(), "ripple::STInt640::add : field is binary");
    XRPL_ASSERT(
        getFName().fieldType == getSType(),
        "ripple::STInt640::add : field type match");
    int640::serialize(value_, s);
}

bool
STInt640::isEquivalent(STBase const& t) const
{
    auto const* v = dynamic_cast<STInt640 const*>(&t);
    return v && value_ == v->value_;
}

bool
STInt640::isDefault() const
{
    return value_ == 0;
}

Int640 const&
STInt640::value() const noexcept
{
    return value_;
}

void
STInt640::setValue(Int640 const& v)
{
    if (!int640::inRange(v))
        Throw<std::runtime_error>("STInt640: value out of range");
    value_ = v;
    view_ = int640::truncate16(v);
}

int640::View16 const&
STInt640::view16() const noexcept
{
    return view_;
}

STBase*
STInt640::copy(std::size_t n, void* buf) const
{
    return emplace(n, buf, *this);
}

STBase*
STInt640::move(std::size_t n, void* buf)
{
    return emplace(n, buf, std::move(*this));
}

std::ostream&
operator<<(std::ostream& out, STInt640 const& rhs)
{
    return out << rhs.getText();
}

}  // namespace ripple
