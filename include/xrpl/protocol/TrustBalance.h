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

#ifndef RIPPLE_PROTOCOL_TRUSTBALANCE_H_INCLUDED
#define RIPPLE_PROTOCOL_TRUSTBALANCE_H_INCLUDED

#include <xrpl/json/json_value.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Int640.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/UintTypes.h>

#include <memory>
#include <optional>

namespace ripple {

class STLedgerEntry;

/** Trust line field access (featureIntegerBalances).

    A RippleState is in one of two forms, never a mixture.

    Legacy form. Three STAmounts, each carrying a currency and an issuer:

      sfBalance     16 significant digits; issuer noAccount()
      sfLowLimit    issuer is the low account
      sfHighLimit   issuer is the high account
      sfLockedBalance (optional)

    The two accounts and the currency exist only as the issuers and currency
    of the limits, and the currency is stored three or four times.

    Compact form. Everything stated once, and the numbers as counts of IOU
    quanta (STInt640):

      sfLowAccount, sfHighAccount, sfLineCurrency
      sfBalanceInt        exact
      sfLowLimitInt, sfHighLimitInt
      sfLockedBalanceInt  (optional)

    and sfLowNode / sfHighNode are left out when zero.

    A line moves from the first form to the second, whole, the first time
    its balance or one of its limits is written after the amendment; new
    lines are created compact. A line nothing writes to stays in the legacy
    form indefinitely. So nothing may read these fields from a RippleState
    directly: an absent optional STAmount reads as a zero *native* amount
    without complaint. Use the functions here; every one of them works on
    either form and returns what the legacy field would have held.

    Balances are from the low account's perspective, as on the ledger.
*/

//------------------------------------------------------------------------------
//
// Form and identity

/** True if the object carries sfBalanceInt. For a whole RippleState this is
    the same as being in the compact form. */
bool
hasIntegerBalance(STObject const& rs);

inline bool
isCompactTrustLine(STObject const& rs)
{
    return hasIntegerBalance(rs);
}

AccountID
trustLowAccount(STObject const& rs);

AccountID
trustHighAccount(STObject const& rs);

Currency
trustCurrency(STObject const& rs);

//------------------------------------------------------------------------------
//
// Balance

/** The exact balance, in quanta, from whichever field is present. */
Int640
trustBalanceExact(STObject const& rs);

/** The balance as a legacy amount.

    For a legacy line this is sfBalance itself. For a compact line it is the
    exact balance truncated toward zero to 16 significant digits, with the
    line's currency and noAccount() as issuer, exactly as sfBalance carries.
    Because a balance is never a non-zero value below the smallest legacy
    amount, the result is zero only when the exact balance is zero, and its
    sign is always the exact sign.
*/
STAmount
trustBalance(STObject const& rs);

/** As trustBalance(), for objects that may hold only part of a RippleState,
    such as the PreviousFields of a metadata node. Returns nullopt when
    neither balance field is present. */
std::optional<STAmount>
trustBalanceIfPresent(STObject const& fragment, Currency const& currency);

/** Sign of (balance of `to`) - (balance of `from`); a null pointer stands
    for a zero balance. When both sides are legacy this is exactly the
    pre-amendment STAmount computation. */
int
trustBalanceDeltaSign(STObject const* from, STObject const* to);

/** (balance of `to`) - (balance of `from`) as a legacy amount. When both
    sides are legacy this is exactly the pre-amendment STAmount subtraction;
    otherwise it is the exact difference truncated to 16 digits. */
STAmount
trustBalanceDelta(STObject const& from, STObject const& to);

/** Store an exact balance. This converts the line to the compact form if it
    is not in it already. `balance` must already be normalized. */
void
setTrustBalance(STObject& rs, Int640 const& balance);

/** Bring a freshly computed balance into the domain of legal balances:

    - a non-zero magnitude below int640::minVisible() becomes zero. No 16
      digit amount can express such a value, so it could never be spent, and
      it is what the legacy arithmetic does (underflow to zero);
    - a magnitude above int640::maxMagnitude() throws std::runtime_error, as
      legacy STAmount arithmetic does on overflow.
*/
Int640
normalizeTrustBalance(Int640 const& balance);

/** Subtract `amount` from a balance expressed in the debited party's terms.

    The result is exact, with one exception besides normalization: if the
    balance is positive and `amount` equals its 16 digit view, i.e. the
    party is spending everything any amount can express, the result is zero.
    Whatever lies below the sixteenth digit is forgiven in the counterparty's
    favour. Without this a "send everything" would leave dust behind and the
    line could not be deleted; with it, this case gives the same answer the
    legacy arithmetic gives.
*/
Int640
debitTrustBalance(Int640 const& balance, STAmount const& amount);

/** Add `amount` to a balance. Exact, then normalized. */
Int640
creditTrustBalance(Int640 const& balance, STAmount const& amount);

//------------------------------------------------------------------------------
//
// Limits

/** A limit in its legacy shape: the value, the line's currency, and the
    low (or high) account as issuer. */
STAmount
trustLimit(STObject const& rs, bool high);

inline STAmount
trustLowLimit(STObject const& rs)
{
    return trustLimit(rs, false);
}

inline STAmount
trustHighLimit(STObject const& rs)
{
    return trustLimit(rs, true);
}

/** Store a limit in whichever form the line is in. This does not convert
    the line; call compactTrustLine() first where the amendment requires
    it. */
void
setTrustLimit(STObject& rs, bool high, STAmount const& limit);

//------------------------------------------------------------------------------
//
// Locked balance
//
// Only the representation changes here. A locked balance is still a 16
// digit quantity maintained with STAmount arithmetic; in a compact line it
// is stored as the (exact) integer equal to that amount, which saves the
// forty bytes of currency and issuer a second time.

/** The locked balance in its legacy shape, low account's perspective, or
    nullopt if the line has none. */
std::optional<STAmount>
trustLockedBalance(STObject const& rs);

/** Store a locked balance in whichever form the line is in. */
void
setTrustLockedBalance(STObject& rs, STAmount const& locked);

void
clearTrustLockedBalance(STObject& rs);

//------------------------------------------------------------------------------
//
// Conversion

/** Convert a legacy RippleState to the compact form, in place. Does nothing
    to a line that is already compact.

    @throws std::runtime_error if the line is not well formed (limits in
    different currencies, a negative limit, a native amount).
*/
void
compactTrustLine(STObject& rs);

//------------------------------------------------------------------------------
//
// Legacy presentation
//
// Everything that hands a RippleState, or metadata about one, to something
// outside the transaction engine (RPC JSON, Hooks) presents the legacy
// fields so existing consumers keep working unchanged.

enum class LegacyView {
    /** Add the legacy fields next to the compact ones. Used for JSON. */
    augment,
    /** Swap the compact fields for the legacy ones, so the object has
        exactly the shape it had before the amendment. Used for Hooks. */
    replace
};

/** Transaction metadata with every RippleState node given its legacy
    fields. */
STObject
withLegacyTrustLines(STObject meta, LegacyView mode = LegacyView::augment);

/** A RippleState as a Hook must see it. Returns `sle` itself unless it is a
    compact RippleState, in which case a legacy-shaped copy: byte for byte
    what the line would be had it never been converted, with the balance
    truncated to 16 digits. */
std::shared_ptr<STObject const>
legacyTrustLine(std::shared_ptr<STLedgerEntry const> const& sle);

/** Add the legacy fields of a compact RippleState to its JSON. */
void
addLegacyTrustLineJson(
    STObject const& rs,
    Json::Value& jv,
    JsonOptions options);

}  // namespace ripple

#endif
