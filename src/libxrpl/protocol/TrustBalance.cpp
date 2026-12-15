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
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STCompactCurrency.h>
#include <xrpl/protocol/STInt640.h>
#include <xrpl/protocol/STInteger.h>
#include <xrpl/protocol/STLedgerEntry.h>

#include <stdexcept>

namespace ripple {

namespace {

STInt640 const&
intField(STObject const& rs, SField const& field)
{
    return rs.peekAtField(field).downcast<STInt640>();
}

STAmount
legacyView(STObject const& rs, SField const& field, Issue const& issue)
{
    return int640::toAmount(intField(rs, field).view16(), issue);
}

// The issuer a legacy sfLockedBalance carries is the real issuer of the
// tokens. The locking party is always the other side, and the amount is
// stored from the low account's perspective, so the sign says which is
// which: positive, the low account holds and the high account issues.
AccountID const&
lockedIssuer(Int640 const& locked, AccountID const& low, AccountID const& high)
{
    return locked > 0 ? high : low;
}

}  // namespace

//------------------------------------------------------------------------------

bool
hasIntegerBalance(STObject const& rs)
{
    return rs.isFieldPresent(sfBalanceInt);
}

AccountID
trustLowAccount(STObject const& rs)
{
    if (rs.isFieldPresent(sfLowAccount))
        return rs.getAccountID(sfLowAccount);
    return rs.getFieldAmount(sfLowLimit).getIssuer();
}

AccountID
trustHighAccount(STObject const& rs)
{
    if (rs.isFieldPresent(sfHighAccount))
        return rs.getAccountID(sfHighAccount);
    return rs.getFieldAmount(sfHighLimit).getIssuer();
}

Currency
trustCurrency(STObject const& rs)
{
    if (rs.isFieldPresent(sfLineCurrency))
        return rs[sfLineCurrency];
    return rs.getFieldAmount(sfLowLimit).getCurrency();
}

//------------------------------------------------------------------------------

Int640
trustBalanceExact(STObject const& rs)
{
    if (hasIntegerBalance(rs))
        return intField(rs, sfBalanceInt).value();
    if (rs.isFieldPresent(sfBalance))
        return int640::fromAmount(rs.getFieldAmount(sfBalance));
    return Int640{0};
}

STAmount
trustBalance(STObject const& rs)
{
    if (hasIntegerBalance(rs))
        return legacyView(
            rs, sfBalanceInt, Issue{trustCurrency(rs), noAccount()});
    return rs.getFieldAmount(sfBalance);
}

std::optional<STAmount>
trustBalanceIfPresent(STObject const& fragment, Currency const& currency)
{
    if (hasIntegerBalance(fragment))
        return legacyView(fragment, sfBalanceInt, Issue{currency, noAccount()});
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
    compactTrustLine(rs);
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

STAmount
trustLimit(STObject const& rs, bool high)
{
    auto const& compact = high ? sfHighLimitInt : sfLowLimitInt;
    if (rs.isFieldPresent(compact))
        return legacyView(
            rs,
            compact,
            Issue{
                trustCurrency(rs),
                high ? trustHighAccount(rs) : trustLowAccount(rs)});
    return rs.getFieldAmount(high ? sfHighLimit : sfLowLimit);
}

void
setTrustLimit(STObject& rs, bool high, STAmount const& limit)
{
    if (isCompactTrustLine(rs))
    {
        XRPL_ASSERT(
            limit.getCurrency() == trustCurrency(rs),
            "ripple::setTrustLimit : limit is in the line's currency");
        rs[high ? sfHighLimitInt : sfLowLimitInt] = int640::fromAmount(limit);
    }
    else
        rs.setFieldAmount(high ? sfHighLimit : sfLowLimit, limit);
}

//------------------------------------------------------------------------------

std::optional<STAmount>
trustLockedBalance(STObject const& rs)
{
    if (rs.isFieldPresent(sfLockedBalanceInt))
    {
        auto const& field = intField(rs, sfLockedBalanceInt);
        auto const low = trustLowAccount(rs);
        auto const high = trustHighAccount(rs);
        return int640::toAmount(
            field.view16(),
            Issue{trustCurrency(rs), lockedIssuer(field.value(), low, high)});
    }
    if (rs.isFieldPresent(sfLockedBalance))
        return rs.getFieldAmount(sfLockedBalance);
    return std::nullopt;
}

void
setTrustLockedBalance(STObject& rs, STAmount const& locked)
{
    if (isCompactTrustLine(rs))
        rs[sfLockedBalanceInt] = int640::fromAmount(locked);
    else
        rs.setFieldAmount(sfLockedBalance, locked);
}

void
clearTrustLockedBalance(STObject& rs)
{
    if (rs.isFieldPresent(sfLockedBalanceInt))
        rs.makeFieldAbsent(sfLockedBalanceInt);
    if (rs.isFieldPresent(sfLockedBalance))
        rs.makeFieldAbsent(sfLockedBalance);
}

//------------------------------------------------------------------------------

void
compactTrustLine(STObject& rs)
{
    if (isCompactTrustLine(rs))
        return;

    // Copies: the fields they came from are about to go.
    STAmount const low = rs.getFieldAmount(sfLowLimit);
    STAmount const high = rs.getFieldAmount(sfHighLimit);

    if (low.native() || high.native() || !low.holds<Issue>() ||
        !high.holds<Issue>() || low.getCurrency() != high.getCurrency() ||
        low < beast::zero || high < beast::zero)
        Throw<std::runtime_error>("compactTrustLine: malformed trust line");

    // From here on the limits' issuers are the only record of whose line
    // this is. Where the object knows its own key, prove they are right
    // before the limits are thrown away.
    if (auto const* sle = dynamic_cast<STLedgerEntry const*>(&rs); sle &&
        (low.getIssuer() >= high.getIssuer() ||
         keylet::line(low.getIssuer(), high.getIssuer(), low.getCurrency())
                 .key != sle->key()))
        Throw<std::runtime_error>(
            "compactTrustLine: limits do not identify the line");

    Int640 balance{0};
    if (rs.isFieldPresent(sfBalance))
    {
        STAmount const& legacy = rs.getFieldAmount(sfBalance);
        if (legacy.getCurrency() != low.getCurrency())
            Throw<std::runtime_error>("compactTrustLine: balance currency");
        balance = int640::fromAmount(legacy);
        rs.makeFieldAbsent(sfBalance);
    }

    std::optional<Int640> locked;
    if (rs.isFieldPresent(sfLockedBalance))
    {
        locked = int640::fromAmount(rs.getFieldAmount(sfLockedBalance));
        rs.makeFieldAbsent(sfLockedBalance);
    }

    rs.makeFieldAbsent(sfLowLimit);
    rs.makeFieldAbsent(sfHighLimit);

    rs.setAccountID(sfLowAccount, low.getIssuer());
    rs.setAccountID(sfHighAccount, high.getIssuer());
    rs[sfLineCurrency] = low.getCurrency();
    rs[sfLowLimitInt] = int640::fromAmount(low);
    rs[sfHighLimitInt] = int640::fromAmount(high);
    rs[sfBalanceInt] = balance;
    if (locked)
        rs[sfLockedBalanceInt] = *locked;

    // A directory hint of zero is what an absent one reads as.
    for (auto const* node : {&sfLowNode, &sfHighNode})
    {
        if (rs.isFieldPresent(*node) && rs.getFieldU64(*node) == 0)
            rs.makeFieldAbsent(*node);
    }
}

//------------------------------------------------------------------------------

namespace {

// Who and what a trust line is between, as far as an object, or the
// fragments of a metadata node, can say.
struct Identity
{
    std::optional<AccountID> low;
    std::optional<AccountID> high;
    std::optional<Currency> currency;

    void
    gather(STObject const& o)
    {
        if (o.isFieldPresent(sfLowAccount))
            low = o.getAccountID(sfLowAccount);
        if (o.isFieldPresent(sfHighAccount))
            high = o.getAccountID(sfHighAccount);
        if (o.isFieldPresent(sfLineCurrency))
            currency = o[sfLineCurrency];
        if (o.isFieldPresent(sfLowLimit))
        {
            auto const& limit = o.getFieldAmount(sfLowLimit);
            if (!low)
                low = limit.getIssuer();
            if (!currency)
                currency = limit.getCurrency();
        }
        if (o.isFieldPresent(sfHighLimit))
        {
            auto const& limit = o.getFieldAmount(sfHighLimit);
            if (!high)
                high = limit.getIssuer();
            if (!currency)
                currency = limit.getCurrency();
        }
    }
};

void
drop(STObject& o, SField const& field)
{
    if (o.isFree())
        o.delField(field);
    else
        o.makeFieldAbsent(field);
}

// Give a RippleState, or a fragment of one, the legacy counterpart of each
// compact field it carries. Returns true if it carried any.
bool
addLegacyFields(STObject& o, Identity const& id, LegacyView mode)
{
    bool compact = false;

    auto const convert = [&](SField const& from,
                             SF_AMOUNT const& to,
                             std::optional<AccountID> const& issuer) {
        if (!o.isFieldPresent(from))
            return;
        compact = true;
        if (id.currency && issuer && !o.isFieldPresent(to))
            o.setFieldAmount(
                to, legacyView(o, from, Issue{*id.currency, *issuer}));
        if (mode == LegacyView::replace)
            drop(o, from);
    };

    std::optional<AccountID> lockIssuer;
    if (o.isFieldPresent(sfLockedBalanceInt) && id.low && id.high)
        lockIssuer = lockedIssuer(
            intField(o, sfLockedBalanceInt).value(), *id.low, *id.high);

    convert(sfBalanceInt, sfBalance, noAccount());
    convert(sfLowLimitInt, sfLowLimit, id.low);
    convert(sfHighLimitInt, sfHighLimit, id.high);
    convert(sfLockedBalanceInt, sfLockedBalance, lockIssuer);

    for (auto const* field : {&sfLowAccount, &sfHighAccount})
    {
        if (!o.isFieldPresent(*field))
            continue;
        compact = true;
        if (mode == LegacyView::replace)
            drop(o, *field);
    }
    if (o.isFieldPresent(sfLineCurrency))
    {
        compact = true;
        if (mode == LegacyView::replace)
            drop(o, sfLineCurrency);
    }

    return compact;
}

// The amounts a legacy line always states, even when zero. A zero STInt640
// is a default value and so, unlike a zero IOU STAmount, is left out of
// NewFields.
void
addLegacyZeros(STObject& o, Identity const& id)
{
    if (!id.currency)
        return;
    if (!o.isFieldPresent(sfBalance))
        o.setFieldAmount(sfBalance, STAmount{Issue{*id.currency, noAccount()}});
    if (id.low && !o.isFieldPresent(sfLowLimit))
        o.setFieldAmount(sfLowLimit, STAmount{Issue{*id.currency, *id.low}});
    if (id.high && !o.isFieldPresent(sfHighLimit))
        o.setFieldAmount(sfHighLimit, STAmount{Issue{*id.currency, *id.high}});
}

void
addLegacyNodes(STObject& o)
{
    for (auto const* node : {&sfLowNode, &sfHighNode})
    {
        if (!o.isFieldPresent(*node))
            o.setFieldU64(*node, 0);
    }
}

}  // namespace

STObject
withLegacyTrustLines(STObject meta, LegacyView mode)
{
    if (!meta.isFieldPresent(sfAffectedNodes))
        return meta;

    static SField const* const fragments[] = {
        &sfFinalFields, &sfNewFields, &sfPreviousFields};

    for (STObject& node : meta.peekFieldArray(sfAffectedNodes))
    {
        if (!node.isFieldPresent(sfLedgerEntryType) ||
            node.getFieldU16(sfLedgerEntryType) != ltRIPPLE_STATE)
            continue;

        // The compact numbers carry no currency or account of their own.
        // Every created, modified or deleted line states who and what it is
        // in NewFields or FinalFields, in one form or the other.
        Identity id;
        for (auto const* f : fragments)
        {
            if (node.isFieldPresent(*f))
                id.gather(node.peekAtField(*f).downcast<STObject>());
        }

        bool finalWasCompact = false;
        for (auto const* f : fragments)
        {
            if (!node.isFieldPresent(*f))
                continue;
            auto& fragment = node.peekFieldObject(*f);
            bool const compact = addLegacyFields(fragment, id, mode);
            if (!compact)
                continue;

            if (*f == sfNewFields)
                addLegacyZeros(fragment, id);
            else if (*f == sfFinalFields)
            {
                finalWasCompact = true;
                if (mode == LegacyView::replace)
                    addLegacyNodes(fragment);
            }
        }

        // A transaction that converts a line reports every legacy field as
        // "previous", because the field itself went away. To something that
        // only knows the legacy form, most of them did not change.
        if (mode == LegacyView::replace && finalWasCompact &&
            node.isFieldPresent(sfPreviousFields))
        {
            auto const& fin =
                node.peekAtField(sfFinalFields).downcast<STObject>();
            auto& prev = node.peekFieldObject(sfPreviousFields);
            for (auto const* f : std::initializer_list<SField const*>{
                     &sfBalance,
                     &sfLowLimit,
                     &sfHighLimit,
                     &sfLockedBalance,
                     &sfLowNode,
                     &sfHighNode})
            {
                if (prev.isFieldPresent(*f) && fin.isFieldPresent(*f) &&
                    prev.peekAtField(*f).isEquivalent(fin.peekAtField(*f)))
                    prev.delField(*f);
            }
        }
    }
    return meta;
}

std::shared_ptr<STObject const>
legacyTrustLine(std::shared_ptr<STLedgerEntry const> const& sle)
{
    if (!sle || sle->getType() != ltRIPPLE_STATE || !isCompactTrustLine(*sle))
        return sle;

    auto copy = std::make_shared<STLedgerEntry>(*sle);
    Identity id;
    id.gather(*copy);
    addLegacyFields(*copy, id, LegacyView::replace);
    addLegacyNodes(*copy);
    return copy;
}

void
addLegacyTrustLineJson(STObject const& rs, Json::Value& jv, JsonOptions options)
{
    if (!isCompactTrustLine(rs))
        return;

    jv[sfBalance.jsonName] = trustBalance(rs).getJson(options);
    jv[sfLowLimit.jsonName] = trustLowLimit(rs).getJson(options);
    jv[sfHighLimit.jsonName] = trustHighLimit(rs).getJson(options);
    if (auto const locked = trustLockedBalance(rs))
        jv[sfLockedBalance.jsonName] = locked->getJson(options);
    for (auto const* node : {&sfLowNode, &sfHighNode})
    {
        if (!rs.isFieldPresent(*node))
            jv[node->jsonName] = STUInt64{*node, 0}.getJson(options);
    }
}

}  // namespace ripple
