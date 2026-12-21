//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2012, 2013 Ripple Labs Inc.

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

#include <xrpl/protocol/SOTemplate.h>
#include <algorithm>
#include <limits>

namespace ripple {

SOTemplate::SOTemplate(
    std::initializer_list<SOElement> uniqueFields,
    std::initializer_list<SOElement> commonFields)
    : indices_(SField::getNumFields() + 1, -1)  // Unmapped indices == -1
{
    // Add all SOElements.
    elements_.reserve(uniqueFields.size() + commonFields.size());
    elements_.assign(uniqueFields);
    elements_.insert(elements_.end(), commonFields);

    // Validate and index elements_.
    for (std::size_t i = 0; i < elements_.size(); ++i)
    {
        SField const& sField{elements_[i].sField()};

        // Make sure the field's index is in range
        //
        if (sField.getNum() <= 0 || sField.getNum() >= indices_.size())
            Throw<std::runtime_error>("Invalid field index for SOTemplate.");

        // Make sure that this field hasn't already been assigned
        //
        if (getIndex(sField) != -1)
            Throw<std::runtime_error>(
                std::string("Duplicate field index for SOTemplate. ") +
                sField.fieldName);

        // Add the field to the index mapping table
        //
        indices_[sField.getNum()] = i;
    }

    if (elements_.size() > std::numeric_limits<std::uint16_t>::max())
        Throw<std::runtime_error>("SOTemplate exceeds maximum element count.");

    sortedIndicesAll_.reserve(elements_.size());
    sortedIndicesSigning_.reserve(elements_.size());
    for (std::size_t i = 0; i < elements_.size(); ++i)
    {
        SField const& sf = elements_[i].sField();
        if (sf.shouldInclude(true))
            sortedIndicesAll_.push_back(static_cast<std::uint16_t>(i));
        if (sf.shouldInclude(false))
            sortedIndicesSigning_.push_back(static_cast<std::uint16_t>(i));
    }

    auto const byFieldCode = [this](std::uint16_t lhs, std::uint16_t rhs) {
        return elements_[lhs].sField().fieldCode <
            elements_[rhs].sField().fieldCode;
    };
    std::sort(sortedIndicesAll_.begin(), sortedIndicesAll_.end(), byFieldCode);
    std::sort(
        sortedIndicesSigning_.begin(),
        sortedIndicesSigning_.end(),
        byFieldCode);
}

}  // namespace ripple
