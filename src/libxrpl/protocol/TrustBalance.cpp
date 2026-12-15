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

#include <xrpl/protocol/TrustBalance.h>

#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STInt640.h>
#include <xrpl/protocol/STLedgerEntry.h>

#include <stdexcept>

namespace ripple {

namespace {

STInt640 const&
intField(STObject const& rs)
{
    return rs.peekAtField(sfBalanceInt).downcast<STInt640>();
}

STAmount
legacyView(STObject const& rs, Currency const& currency)
{
    return int640::toAmount(
        intField(rs).view16(), Issue{currency, noAccount()});
}

}  // namespace

bool
hasIntegerBalance(STObject const& rs)
{
    return rs.isFieldPresent(sfBalanceInt);
}

Int640
trustBalanceExact(STObject const& rs)
{
    if (hasIntegerBalance(rs))
        return intField(rs).value();
    if (rs.isFieldPresent(sfBalance))
        return int640::fromAmount(rs.getFieldAmount(sfBalance));
    return Int640{0};
}

STAmount
trustBalance(STObject const& rs)
{
    if (hasIntegerBalance(rs))
        return legacyView(rs, rs.getFieldAmount(sfLowLimit).getCurrency());
    return rs.getFieldAmount(sfBalance);
}

std::optional<STAmount>
trustBalanceIfPresent(STObject const& fragment, Currency const& currency)
{
    if (hasIntegerBalance(fragment))
        return legacyView(fragment, currency);
    if (fragment.isFieldPresent(sfBalance))
        return fragment.getFieldAmount(sfBalance);
    return std::nullopt;
}

int
trustBalanceDeltaSign(STObject const* from, STObject const* to)
{
    if (!from && !to)
        return 0;

    if ((!from || !hasIntegerBalance(*from)) &&
        (!to || !hasIntegerBalance(*to)))
    {
        // Both legacy: the pre-amendment computation, untouched.
        STAmount const a = to ? to->getFieldAmount(sfBalance)
                              : from->getFieldAmount(sfBalance).zeroed();
        STAmount const b = from ? from->getFieldAmount(sfBalance)
                                : to->getFieldAmount(sfBalance).zeroed();
        return (a - b).signum();
    }

    Int640 const a = to ? trustBalanceExact(*to) : Int640{0};
    Int640 const b = from ? trustBalanceExact(*from) : Int640{0};
    return a.compare(b);
}

STAmount
trustBalanceDelta(STObject const& from, STObject const& to)
{
    if (!hasIntegerBalance(from) && !hasIntegerBalance(to))
        return to.getFieldAmount(sfBalance) - from.getFieldAmount(sfBalance);

    return int640::toAmount(
        Int640(trustBalanceExact(to) - trustBalanceExact(from)),
        trustBalance(to).issue());
}

void
setTrustBalance(STObject& rs, Int640 const& balance)
{
    XRPL_ASSERT(
        normalizeTrustBalance(balance) == balance,
        "ripple::setTrustBalance : normalized balance");
    if (rs.isFieldPresent(sfBalance))
        rs.makeFieldAbsent(sfBalance);
    rs[sfBalanceInt] = balance;
}

Int640
normalizeTrustBalance(Int640 const& balance)
{
    if (balance == 0)
        return balance;
    Int640 const mag = boost::multiprecision::abs(balance);
    if (mag < int640::minVisible())
        return Int640{0};
    if (mag > int640::maxMagnitude())
        Throw<std::runtime_error>("value overflow");
    return balance;
}

Int640
debitTrustBalance(Int640 const& balance, STAmount const& amount)
{
    if (balance > 0 && amount > beast::zero &&
        amount == int640::toAmount(balance, amount.issue()))
        return Int640{0};

    return normalizeTrustBalance(Int640(balance - int640::fromAmount(amount)));
}

Int640
creditTrustBalance(Int640 const& balance, STAmount const& amount)
{
    return normalizeTrustBalance(Int640(balance + int640::fromAmount(amount)));
}

//------------------------------------------------------------------------------

bool
addLegacyBalance(STObject& rs, Currency const& currency, LegacyBalance mode)
{
    if (!hasIntegerBalance(rs))
        return false;

    if (!rs.isFieldPresent(sfBalance))
        rs.setFieldAmount(sfBalance, legacyView(rs, currency));

    if (mode == LegacyBalance::replace)
    {
        if (rs.isFree())
            rs.delField(sfBalanceInt);
        else
            rs.makeFieldAbsent(sfBalanceInt);
    }
    return true;
}

STObject
withLegacyBalances(STObject meta, LegacyBalance mode)
{
    if (!meta.isFieldPresent(sfAffectedNodes))
        return meta;

    static SField const* const fragments[] = {
        &sfFinalFields, &sfNewFields, &sfPreviousFields};
    static SField const* const limits[] = {&sfLowLimit, &sfHighLimit};

    for (STObject& node : meta.peekFieldArray(sfAffectedNodes))
    {
        if (!node.isFieldPresent(sfLedgerEntryType) ||
            node.getFieldU16(sfLedgerEntryType) != ltRIPPLE_STATE)
            continue;

        // The balance fields carry no currency of their own any more; take
        // it from a limit, which every created, modified or deleted line
        // reports in NewFields or FinalFields.
        std::optional<Currency> currency;
        for (auto const* f : fragments)
        {
            if (currency || !node.isFieldPresent(*f))
                continue;
            auto const& fragment = node.peekAtField(*f).downcast<STObject>();
            for (auto const* limit : limits)
            {
                if (!currency && fragment.isFieldPresent(*limit))
                    currency = fragment.getFieldAmount(*limit).getCurrency();
            }
        }
        if (!currency)
            continue;

        for (auto const* f : fragments)
        {
            if (!node.isFieldPresent(*f))
                continue;
            auto& fragment = node.peekFieldObject(*f);
            if (addLegacyBalance(fragment, *currency, mode))
                continue;

            // A zero STInt640 is a default value and so, unlike a zero IOU
            // STAmount, is left out of NewFields. Legacy consumers expect
            // every created line to report its Balance.
            if (*f == sfNewFields && !fragment.isFieldPresent(sfBalance))
                fragment.setFieldAmount(
                    sfBalance, STAmount{Issue{*currency, noAccount()}});
        }
    }
    return meta;
}

std::shared_ptr<STObject const>
legacyTrustLine(std::shared_ptr<STLedgerEntry const> const& sle)
{
    if (!sle || sle->getType() != ltRIPPLE_STATE || !hasIntegerBalance(*sle))
        return sle;

    auto copy = std::make_shared<STLedgerEntry>(*sle);
    addLegacyBalance(
        *copy,
        copy->getFieldAmount(sfLowLimit).getCurrency(),
        LegacyBalance::replace);
    return copy;
}

}  // namespace ripple
