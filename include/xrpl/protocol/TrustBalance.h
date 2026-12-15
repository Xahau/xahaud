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

#include <xrpl/protocol/Int640.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/UintTypes.h>

#include <memory>
#include <optional>

namespace ripple {

class STLedgerEntry;

/** Trust line balance access (featureIntegerBalances).

    A RippleState holds its balance in exactly one of two fields:

      sfBalance     the legacy STAmount, 16 significant digits
      sfBalanceInt  an exact count of IOU quanta (STInt640)

    Lines move from the first to the second the first time their balance is
    written after the amendment; a line that is never written again stays in
    the legacy form indefinitely. Nothing may therefore read sfBalance from a
    RippleState directly: an absent optional field reads as a zero *native*
    amount without complaint. Use the functions here.

    Balances are always from the low account's perspective, as they are on
    the ledger.
*/

/** True if the object carries sfBalanceInt. */
bool
hasIntegerBalance(STObject const& rs);

/** The exact balance, in quanta, from whichever field is present. */
Int640
trustBalanceExact(STObject const& rs);

/** The balance as a legacy amount.

    For a legacy line this is sfBalance itself. For an integer line it is the
    exact balance truncated toward zero to 16 significant digits, with the
    line's currency and noAccount() as issuer, exactly as sfBalance carries.
    Because a balance is never a non-zero value below the smallest legacy
    amount, the result is zero only when the exact balance is zero, and its
    sign is always the exact sign.

    `rs` must be a whole RippleState (it needs sfLowLimit for the currency).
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

/** Store a balance in integer form, dropping sfBalance if it is there.
    `balance` must already be normalized. */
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
// Legacy presentation
//
// Everything that hands a RippleState, or metadata about one, to something
// outside the transaction engine (RPC JSON, Hooks) presents the legacy
// sfBalance so existing consumers keep working unchanged.

enum class LegacyBalance {
    /** Add sfBalance next to sfBalanceInt. Used for JSON. */
    augment,
    /** Swap sfBalanceInt for sfBalance, so the object has the exact shape
        it had before the amendment. Used for Hooks. */
    replace
};

/** Give one RippleState, or fragment of one, its legacy sfBalance.
    Returns false, and changes nothing, if it has no sfBalanceInt. */
bool
addLegacyBalance(STObject& rs, Currency const& currency, LegacyBalance mode);

/** Transaction metadata with every RippleState node given its legacy
    sfBalance. */
STObject
withLegacyBalances(STObject meta, LegacyBalance mode = LegacyBalance::augment);

/** A RippleState as a Hook must see it. Returns `sle` itself unless it is
    an integer-balance RippleState, in which case a legacy-shaped copy. */
std::shared_ptr<STObject const>
legacyTrustLine(std::shared_ptr<STLedgerEntry const> const& sle);

}  // namespace ripple

#endif
