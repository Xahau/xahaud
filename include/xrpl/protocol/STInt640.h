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

#ifndef RIPPLE_PROTOCOL_STINT640_H_INCLUDED
#define RIPPLE_PROTOCOL_STINT640_H_INCLUDED

#include <xrpl/basics/CountedObject.h>
#include <xrpl/protocol/Int640.h>
#include <xrpl/protocol/STBase.h>

#include <ostream>

namespace ripple {

/** A serializable Int640: a signed count of IOU quanta (10^-96 of a token).

    On the wire this is the decimal-zero-compressed form documented at
    int640::serialize(), so an ordinary balance costs a handful of bytes.
    In JSON it is the exact decimal value in tokens, as a string.

    The object also carries the 16 significant digit truncation of its value
    so that reading it as a legacy amount needs no big-integer division.
*/
class STInt640 final : public STBase, public CountedObject<STInt640>
{
private:
    Int640 value_{};
    int640::View16 view_{};

public:
    using value_type = Int640;

    STInt640() = default;
    explicit STInt640(SField const& field, Int640 const& value = Int640{});
    STInt640(SerialIter& sit, SField const& field);

    STInt640&
    operator=(Int640 const& value);

    SerializedTypeID
    getSType() const override;
    std::string
    getText() const override;
    void
    add(Serializer& s) const override;
    bool
    isEquivalent(STBase const& t) const override;
    bool
    isDefault() const override;

    Int640 const&
    value() const noexcept;
    void
    setValue(Int640 const& v);

    /** The value truncated toward zero to 16 significant digits. */
    int640::View16 const&
    view16() const noexcept;

private:
    STBase*
    copy(std::size_t n, void* buf) const override;
    STBase*
    move(std::size_t n, void* buf) override;
};

std::ostream&
operator<<(std::ostream& out, STInt640 const& rhs);

}  // namespace ripple

#endif
