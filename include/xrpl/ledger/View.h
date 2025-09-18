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

#ifndef RIPPLE_LEDGER_VIEW_H_INCLUDED
#define RIPPLE_LEDGER_VIEW_H_INCLUDED

#include <xrpl/basics/Log.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/ledger/Sandbox.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/Rate.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/Serializer.h>
#include <xrpl/protocol/TER.h>

#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <type_traits>
#include <utility>

namespace ripple {

enum class WaiveTransferFee : bool { No = false, Yes };
enum class SkipEntry : bool { No = false, Yes };

//------------------------------------------------------------------------------
//
// Observers
//
//------------------------------------------------------------------------------

/** Determines whether the given expiration time has passed.

    In the XRP Ledger, expiration times are defined as the number of whole
    seconds after the "Ripple Epoch" which, for historical reasons, is set
    to January 1, 2000 (00:00 UTC).

    This is like the way the Unix epoch works, except the Ripple Epoch is
    precisely 946,684,800 seconds after the Unix Epoch.

    See https://xrpl.org/basic-data-types.html#specifying-time

    Expiration is defined in terms of the close time of the parent ledger,
    because we definitively know the time that it closed (since consensus
    agrees on time) but we do not know the closing time of the ledger that
    is under construction.

    @param view The ledger whose parent time is used as the clock.
    @param exp The optional expiration time we want to check.

    @returns `true` if `exp` is in the past; `false` otherwise.
 */
[[nodiscard]] bool
hasExpired(ReadView const& view, std::optional<std::uint32_t> const& exp);

/** Controls the treatment of frozen account balances */
enum FreezeHandling { fhIGNORE_FREEZE, fhZERO_IF_FROZEN };

/** Controls the treatment of locked balances */
enum LockHandling { lhLOCKING, lhUNLOCKING_RETURN, lhUNLOCKING_FORWARD };

/** Controls the treatment of unauthorized MPT balances */
enum AuthHandling { ahIGNORE_AUTH, ahZERO_IF_UNAUTHORIZED };

[[nodiscard]] bool
isGlobalFrozen(ReadView const& view, AccountID const& issuer);

[[nodiscard]] bool
isGlobalFrozen(ReadView const& view, MPTIssue const& mptIssue);

[[nodiscard]] bool
isGlobalFrozen(ReadView const& view, Asset const& asset);

// Note, depth parameter is used to limit the recursion depth
[[nodiscard]] bool
isVaultPseudoAccountFrozen(
    ReadView const& view,
    AccountID const& account,
    MPTIssue const& mptShare,
    int depth);

[[nodiscard]] bool
isIndividualFrozen(
    ReadView const& view,
    AccountID const& account,
    Currency const& currency,
    AccountID const& issuer);

[[nodiscard]] inline bool
isIndividualFrozen(
    ReadView const& view,
    AccountID const& account,
    Issue const& issue)
{
    return isIndividualFrozen(view, account, issue.currency, issue.account);
}

[[nodiscard]] bool
isIndividualFrozen(
    ReadView const& view,
    AccountID const& account,
    MPTIssue const& mptIssue);

[[nodiscard]] inline bool
isIndividualFrozen(
    ReadView const& view,
    AccountID const& account,
    Asset const& asset)
{
    return std::visit(
        [&](auto const& issue) {
            return isIndividualFrozen(view, account, issue);
        },
        asset.value());
}

[[nodiscard]] bool
isFrozen(
    ReadView const& view,
    AccountID const& account,
    Currency const& currency,
    AccountID const& issuer);

[[nodiscard]] inline bool
isFrozen(
    ReadView const& view,
    AccountID const& account,
    Issue const& issue,
    int = 0 /*ignored*/)
{
    return isFrozen(view, account, issue.currency, issue.account);
}

[[nodiscard]] bool
isFrozen(
    ReadView const& view,
    AccountID const& account,
    MPTIssue const& mptIssue,
    int depth = 0);

/**
 *   isFrozen check is recursive for MPT shares in a vault, descending to
 *   assets in the vault, up to maxAssetCheckDepth recursion depth. This is
 *   purely defensive, as we currently do not allow such vaults to be created.
 */
[[nodiscard]] inline bool
isFrozen(
    ReadView const& view,
    AccountID const& account,
    Asset const& asset,
    int depth = 0)
{
    return std::visit(
        [&](auto const& issue) {
            return isFrozen(view, account, issue, depth);
        },
        asset.value());
}

[[nodiscard]] inline TER
checkFrozen(ReadView const& view, AccountID const& account, Issue const& issue)
{
    return isFrozen(view, account, issue) ? (TER)tecFROZEN : (TER)tesSUCCESS;
}

[[nodiscard]] inline TER
checkFrozen(
    ReadView const& view,
    AccountID const& account,
    MPTIssue const& mptIssue)
{
    return isFrozen(view, account, mptIssue) ? (TER)tecLOCKED : (TER)tesSUCCESS;
}

[[nodiscard]] inline TER
checkFrozen(ReadView const& view, AccountID const& account, Asset const& asset)
{
    return std::visit(
        [&](auto const& issue) { return checkFrozen(view, account, issue); },
        asset.value());
}

[[nodiscard]] bool
isAnyFrozen(
    ReadView const& view,
    std::initializer_list<AccountID> const& accounts,
    MPTIssue const& mptIssue,
    int depth = 0);

[[nodiscard]] inline bool
isAnyFrozen(
    ReadView const& view,
    std::initializer_list<AccountID> const& accounts,
    Issue const& issue)
{
    for (auto const& account : accounts)
    {
        if (isFrozen(view, account, issue.currency, issue.account))
            return true;
    }
    return false;
}

[[nodiscard]] inline bool
isAnyFrozen(
    ReadView const& view,
    std::initializer_list<AccountID> const& accounts,
    Asset const& asset,
    int depth = 0)
{
    return std::visit(
        [&]<ValidIssueType TIss>(TIss const& issue) {
            if constexpr (std::is_same_v<TIss, Issue>)
                return isAnyFrozen(view, accounts, issue);
            else
                return isAnyFrozen(view, accounts, issue, depth);
        },
        asset.value());
}

[[nodiscard]] bool
isDeepFrozen(
    ReadView const& view,
    AccountID const& account,
    Currency const& currency,
    AccountID const& issuer);

[[nodiscard]] bool
isLPTokenFrozen(
    ReadView const& view,
    AccountID const& account,
    Issue const& asset,
    Issue const& asset2);

// Returns the amount an account can spend without going into debt.
//
// <-- saAmount: amount of currency held by account. May be negative.
[[nodiscard]] STAmount
accountHolds(
    ReadView const& view,
    AccountID const& account,
    Currency const& currency,
    AccountID const& issuer,
    FreezeHandling zeroIfFrozen,
    beast::Journal j);

[[nodiscard]] STAmount
accountHolds(
    ReadView const& view,
    AccountID const& account,
    Issue const& issue,
    FreezeHandling zeroIfFrozen,
    beast::Journal j);

[[nodiscard]] STAmount
accountHolds(
    ReadView const& view,
    AccountID const& account,
    MPTIssue const& mptIssue,
    FreezeHandling zeroIfFrozen,
    AuthHandling zeroIfUnauthorized,
    beast::Journal j);

[[nodiscard]] STAmount
accountHolds(
    ReadView const& view,
    AccountID const& account,
    Asset const& asset,
    FreezeHandling zeroIfFrozen,
    AuthHandling zeroIfUnauthorized,
    beast::Journal j);

// Returns the amount an account can spend of the currency type saDefault, or
// returns saDefault if this account is the issuer of the currency in
// question. Should be used in favor of accountHolds when questioning how much
// an account can spend while also allowing currency issuers to spend
// unlimited amounts of their own currency (since they can always issue more).
[[nodiscard]] STAmount
accountFunds(
    ReadView const& view,
    AccountID const& id,
    STAmount const& saDefault,
    FreezeHandling freezeHandling,
    beast::Journal j);

// Return the account's liquid (not reserved) XRP.  Generally prefer
// calling accountHolds() over this interface.  However, this interface
// allows the caller to temporarily adjust the owner count should that be
// necessary.
//
// @param ownerCountAdj positive to add to count, negative to reduce count.
[[nodiscard]] XRPAmount
xrpLiquid(
    ReadView const& view,
    AccountID const& id,
    std::int32_t ownerCountAdj,
    beast::Journal j);

/** Iterate all items in the given directory. */
void
forEachItem(
    ReadView const& view,
    Keylet const& root,
    std::function<void(std::shared_ptr<SLE const> const&)> const& f);

/** Iterate all items after an item in the given directory.
    @param after The key of the item to start after
    @param hint The directory page containing `after`
    @param limit The maximum number of items to return
    @return `false` if the iteration failed
*/
bool
forEachItemAfter(
    ReadView const& view,
    Keylet const& root,
    uint256 const& after,
    std::uint64_t const hint,
    unsigned int limit,
    std::function<bool(std::shared_ptr<SLE const> const&)> const& f);

/** Iterate all items in an account's owner directory. */
inline void
forEachItem(
    ReadView const& view,
    AccountID const& id,
    std::function<void(std::shared_ptr<SLE const> const&)> const& f)
{
    return forEachItem(view, keylet::ownerDir(id), f);
}

/** Iterate all items after an item in an owner directory.
    @param after The key of the item to start after
    @param hint The directory page containing `after`
    @param limit The maximum number of items to return
    @return `false` if the iteration failed
*/
inline bool
forEachItemAfter(
    ReadView const& view,
    AccountID const& id,
    uint256 const& after,
    std::uint64_t const hint,
    unsigned int limit,
    std::function<bool(std::shared_ptr<SLE const> const&)> const& f)
{
    return forEachItemAfter(view, keylet::ownerDir(id), after, hint, limit, f);
}

/** Returns IOU issuer transfer fee as Rate. Rate specifies
 * the fee as fractions of 1 billion. For example, 1% transfer rate
 * is represented as 1,010,000,000.
 * @param issuer The IOU issuer
 */
[[nodiscard]] Rate
transferRate(ReadView const& view, AccountID const& issuer);

/** Returns MPT transfer fee as Rate. Rate specifies
 * the fee as fractions of 1 billion. For example, 1% transfer rate
 * is represented as 1,010,000,000.
 * @param issuanceID MPTokenIssuanceID of MPTTokenIssuance object
 */
[[nodiscard]] Rate
transferRate(ReadView const& view, MPTID const& issuanceID);

/** Returns `true` if the directory is empty
    @param key The key of the directory
*/
[[nodiscard]] bool
dirIsEmpty(ReadView const& view, Keylet const& k);

// Return the list of enabled amendments
[[nodiscard]] std::set<uint256>
getEnabledAmendments(ReadView const& view);

// Return a map of amendments that have achieved majority
using majorityAmendments_t = std::map<uint256, NetClock::time_point>;
[[nodiscard]] majorityAmendments_t
getMajorityAmendments(ReadView const& view);

/** Return the hash of a ledger by sequence.
    The hash is retrieved by looking up the "skip list"
    in the passed ledger. As the skip list is limited
    in size, if the requested ledger sequence number is
    out of the range of ledgers represented in the skip
    list, then std::nullopt is returned.
    @return The hash of the ledger with the
            given sequence number or std::nullopt.
*/
[[nodiscard]] std::optional<uint256>
hashOfSeq(ReadView const& ledger, LedgerIndex seq, beast::Journal journal);

/** Find a ledger index from which we could easily get the requested ledger

    The index that we return should meet two requirements:
        1) It must be the index of a ledger that has the hash of the ledger
            we are looking for. This means that its sequence must be equal to
            greater than the sequence that we want but not more than 256 greater
            since each ledger contains the hashes of the 256 previous ledgers.

        2) Its hash must be easy for us to find. This means it must be 0 mod 256
            because every such ledger is permanently enshrined in a LedgerHashes
            page which we can easily retrieve via the skip list.
*/
inline LedgerIndex
getCandidateLedger(LedgerIndex requested)
{
    return (requested + 255) & (~255);
}

/** Return false if the test ledger is provably incompatible
    with the valid ledger, that is, they could not possibly
    both be valid. Use the first form if you have both ledgers,
    use the second form if you have not acquired the valid ledger yet
*/
[[nodiscard]] bool
areCompatible(
    ReadView const& validLedger,
    ReadView const& testLedger,
    beast::Journal::Stream& s,
    char const* reason);

[[nodiscard]] bool
areCompatible(
    uint256 const& validHash,
    LedgerIndex validIndex,
    ReadView const& testLedger,
    beast::Journal::Stream& s,
    char const* reason);

//------------------------------------------------------------------------------
//
// Modifiers
//
//------------------------------------------------------------------------------

/** Adjust the owner count up or down. */
void
adjustOwnerCount(
    ApplyView& view,
    std::shared_ptr<SLE> const& sle,
    std::int32_t amount,
    beast::Journal j);

/** @{ */
/** Returns the first entry in the directory, advancing the index

    @deprecated These are legacy function that are considered deprecated
                and will soon be replaced with an iterator-based model
                that is easier to use. You should not use them in new code.

    @param view The view against which to operate
    @param root The root (i.e. first page) of the directory to iterate
    @param page The current page
    @param index The index inside the current page
    @param entry The entry at the current index

    @return true if the directory isn't empty; false otherwise
 */
bool
cdirFirst(
    ReadView const& view,
    uint256 const& root,
    std::shared_ptr<SLE const>& page,
    unsigned int& index,
    uint256& entry);

bool
dirFirst(
    ApplyView& view,
    uint256 const& root,
    std::shared_ptr<SLE>& page,
    unsigned int& index,
    uint256& entry);
/** @} */

/** @{ */
/** Returns the next entry in the directory, advancing the index

    @deprecated These are legacy function that are considered deprecated
                and will soon be replaced with an iterator-based model
                that is easier to use. You should not use them in new code.

    @param view The view against which to operate
    @param root The root (i.e. first page) of the directory to iterate
    @param page The current page
    @param index The index inside the current page
    @param entry The entry at the current index

    @return true if the directory isn't empty; false otherwise
 */
bool
cdirNext(
    ReadView const& view,
    uint256 const& root,
    std::shared_ptr<SLE const>& page,
    unsigned int& index,
    uint256& entry);

bool
dirNext(
    ApplyView& view,
    uint256 const& root,
    std::shared_ptr<SLE>& page,
    unsigned int& index,
    uint256& entry);
/** @} */

[[nodiscard]] std::function<void(SLE::ref)>
describeOwnerDir(AccountID const& account);

[[nodiscard]] TER
dirLink(ApplyView& view, AccountID const& owner, std::shared_ptr<SLE>& object);

AccountID
pseudoAccountAddress(ReadView const& view, uint256 const& pseudoOwnerKey);

/**
 *
 * Create pseudo-account, storing pseudoOwnerKey into ownerField.
 *
 * The list of valid ownerField is maintained in View.cpp and the caller to
 * this function must perform necessary amendment check(s) before using a
 * field. The amendment check is **not** performed in createPseudoAccount.
 */
[[nodiscard]] Expected<std::shared_ptr<SLE>, TER>
createPseudoAccount(
    ApplyView& view,
    uint256 const& pseudoOwnerKey,
    SField const& ownerField);

// Returns true iff sleAcct is a pseudo-account.
//
// Returns false if sleAcct is
// * NOT a pseudo-account OR
// * NOT a ltACCOUNT_ROOT OR
// * null pointer
[[nodiscard]] bool
isPseudoAccount(std::shared_ptr<SLE const> sleAcct);

// Returns the list of fields that define an ACCOUNT_ROOT as a pseudo-account if
// set
// Pseudo-account designator fields MUST be maintained by including the
// SField::sMD_PseudoAccount flag in the SField definition. (Don't forget to
// "| SField::sMD_Default"!) The fields do NOT need to be amendment-gated,
// since a non-active amendment will not set any field, by definition.
// Specific properties of a pseudo-account are NOT checked here, that's what
// InvariantCheck is for.
[[nodiscard]] std::vector<SField const*> const&
getPseudoAccountFields();

[[nodiscard]] inline bool
isPseudoAccount(ReadView const& view, AccountID accountId)
{
    return isPseudoAccount(view.read(keylet::account(accountId)));
}

[[nodiscard]] TER
canAddHolding(ReadView const& view, Asset const& asset);

/// Any transactors that call addEmptyHolding() in doApply must call
/// canAddHolding() in preflight with the same View and Asset
[[nodiscard]] TER
addEmptyHolding(
    ApplyView& view,
    AccountID const& accountID,
    XRPAmount priorBalance,
    Issue const& issue,
    beast::Journal journal);

[[nodiscard]] TER
addEmptyHolding(
    ApplyView& view,
    AccountID const& accountID,
    XRPAmount priorBalance,
    MPTIssue const& mptIssue,
    beast::Journal journal);

[[nodiscard]] inline TER
addEmptyHolding(
    ApplyView& view,
    AccountID const& accountID,
    XRPAmount priorBalance,
    Asset const& asset,
    beast::Journal journal)
{
    return std::visit(
        [&]<ValidIssueType TIss>(TIss const& issue) -> TER {
            return addEmptyHolding(
                view, accountID, priorBalance, issue, journal);
        },
        asset.value());
}

[[nodiscard]] TER
authorizeMPToken(
    ApplyView& view,
    XRPAmount const& priorBalance,
    MPTID const& mptIssuanceID,
    AccountID const& account,
    beast::Journal journal,
    std::uint32_t flags = 0,
    std::optional<AccountID> holderID = std::nullopt);

// VFALCO NOTE Both STAmount parameters should just
//             be "Amount", a unit-less number.
//
/** Create a trust line

    This can set an initial balance.
*/
[[nodiscard]] TER
trustCreate(
    ApplyView& view,
    bool const bSrcHigh,
    AccountID const& uSrcAccountID,
    AccountID const& uDstAccountID,
    uint256 const& uIndex,      // --> ripple state entry
    SLE::ref sleAccount,        // --> the account being set.
    bool const bAuth,           // --> authorize account.
    bool const bNoRipple,       // --> others cannot ripple through
    bool const bFreeze,         // --> funds cannot leave
    bool bDeepFreeze,           // --> can neither receive nor send funds
    STAmount const& saBalance,  // --> balance of account being set.
                                // Issuer should be noAccount()
    STAmount const& saLimit,    // --> limit for account being set.
                                // Issuer should be the account being set.
    std::uint32_t uSrcQualityIn,
    std::uint32_t uSrcQualityOut,
    beast::Journal j);

[[nodiscard]] TER
removeEmptyHolding(
    ApplyView& view,
    AccountID const& accountID,
    Issue const& issue,
    beast::Journal journal);

[[nodiscard]] TER
removeEmptyHolding(
    ApplyView& view,
    AccountID const& accountID,
    MPTIssue const& mptIssue,
    beast::Journal journal);

[[nodiscard]] inline TER
removeEmptyHolding(
    ApplyView& view,
    AccountID const& accountID,
    Asset const& asset,
    beast::Journal journal)
{
    return std::visit(
        [&]<ValidIssueType TIss>(TIss const& issue) -> TER {
            return removeEmptyHolding(view, accountID, issue, journal);
        },
        asset.value());
}

[[nodiscard]] TER
trustDelete(
    ApplyView& view,
    std::shared_ptr<SLE> const& sleRippleState,
    AccountID const& uLowAccountID,
    AccountID const& uHighAccountID,
    beast::Journal j);

/** Delete an offer.

    Requirements:
        The passed `sle` be obtained from a prior
        call to view.peek()
*/
// [[nodiscard]] // nodiscard commented out so Flow, BookTip and others compile.
TER
offerDelete(ApplyView& view, std::shared_ptr<SLE> const& sle, beast::Journal j);

//------------------------------------------------------------------------------

//
// Money Transfers
//

// Direct send w/o fees:
// - Redeeming IOUs and/or sending sender's own IOUs.
// - Create trust line of needed.
// --> bCheckIssuer : normally require issuer to be involved.
// [[nodiscard]] // nodiscard commented out so DirectStep.cpp compiles.

/** Calls static rippleCreditIOU if saAmount represents Issue.
 * Calls static rippleCreditMPT if saAmount represents MPTIssue.
 */
TER
rippleCredit(
    ApplyView& view,
    AccountID const& uSenderID,
    AccountID const& uReceiverID,
    STAmount const& saAmount,
    bool bCheckIssuer,
    beast::Journal j);

/** Calls static accountSendIOU if saAmount represents Issue.
 * Calls static accountSendMPT if saAmount represents MPTIssue.
 */
[[nodiscard]] TER
accountSend(
    ApplyView& view,
    AccountID const& from,
    AccountID const& to,
    STAmount const& saAmount,
    beast::Journal j,
    WaiveTransferFee waiveFee = WaiveTransferFee::No,
    bool const senderPaysXferFees = true);

[[nodiscard]] TER
issueIOU(
    ApplyView& view,
    AccountID const& account,
    STAmount const& amount,
    Issue const& issue,
    beast::Journal j);

[[nodiscard]] TER
redeemIOU(
    ApplyView& view,
    AccountID const& account,
    STAmount const& amount,
    Issue const& issue,
    beast::Journal j);

[[nodiscard]] TER
transferXRP(
    ApplyView& view,
    AccountID const& from,
    AccountID const& to,
    STAmount const& amount,
    beast::Journal j);

//------------------------------------------------------------------------------

//
// Trustline Locking and Transfer (PaychanAndEscrowForTokens)
//

// In functions white require a `RunType`
// pass DryRun (don't apply changes) or WetRun (do apply changes)
// to allow compile time evaluation of which types and calls to use

// For all functions below that take a Dry/Wet run parameter
// View may be ReadView const or ApplyView for DryRuns.
// View *must* be ApplyView for a WetRun.
// Passed SLEs must be non-const for WetRun.
#define DryRun RunType<bool, true>()
#define WetRun RunType<bool, false>()
template <class T, T V>
struct RunType
{
    // see:
    // http://alumni.media.mit.edu/~rahimi/compile-time-flags/
    constexpr
    operator T() const
    {
        static_assert(std::is_same<bool, T>::value);
        return V;
    }

    constexpr T
    operator!() const
    {
        static_assert(std::is_same<bool, T>::value);
        return !(V);
    }
};

// allow party lists to be logged easily
template <class T>
std::ostream&
operator<<(std::ostream& lhs, std::vector<T> const& rhs)
{
    lhs << "{";
    for (int i = 0; i < rhs.size(); ++i)
        lhs << rhs[i] << (i < rhs.size() - 1 ? ", " : "");
    lhs << "}";
    return lhs;
}
// Return true iff the acc side of line is in default state
bool
isTrustDefault(
    std::shared_ptr<SLE> const& acc,    // side to check
    std::shared_ptr<SLE> const& line);  // line to check

/** Add two issued amounts, rounding the result in the given direction.

    sfLockedBalance is rounded up and whatever is released from it, or may be
    spent beside it, is rounded down. The locked balance therefore never falls
    below the total of the escrows and payment channels it backs, and cannot
    reach zero while one of them holds value.
*/
inline STAmount
addRounded(STAmount const& lhs, STAmount const& rhs, Number::rounding_mode mode)
{
    NumberRoundModeGuard const guard{mode};
    Number const sum = static_cast<Number>(lhs) + static_cast<Number>(rhs);
    return STAmount{IOUAmount{sum}, lhs.issue()};
}

/** Lock or unlock a TrustLine balance.
    If positive deltaAmt lock the amount.
    If negative deltaAmt unlock the amount.
*/
template <class V, class S, class R>
[[nodiscard]] TER
trustAdjustLockedBalance(
    V& view,
    S& sleLine,
    STAmount const& deltaAmt,
    int deltaLockCount,  // if +1 lockCount is increased, -1 is decreased, 0
                         // unchanged
    beast::Journal const& j,
    R dryRun)
{
    static_assert(
        (std::is_same<V, ReadView const>::value &&
         std::is_same<S, std::shared_ptr<SLE const>>::value) ||
        (std::is_same<V, ApplyView>::value &&
         std::is_same<S, std::shared_ptr<SLE>>::value));

    // dry runs are explicit in code, but really the view type determines
    // what occurs here, so this combination is invalid.
    static_assert(!(std::is_same<V, ReadView const>::value && !dryRun));

    if (!view.rules().enabled(featurePaychanAndEscrowForTokens))
        return temDISABLED;

    if (!sleLine)
        return tecNO_LINE;

    // auto const currency = deltaAmt.getCurrency();
    auto const issuer = deltaAmt.getIssuer();

    STAmount const lowLimit = sleLine->getFieldAmount(sfLowLimit);

    // the account which is modifying the LockedBalance is always
    // the side that isn't the issuer, so if the low side is the
    // issuer then the high side is the account.
    bool const high = lowLimit.getIssuer() == issuer;

    std::vector<AccountID> parties{
        high ? sleLine->getFieldAmount(sfHighLimit).getIssuer()
             : lowLimit.getIssuer()};

    // adding to an existing channel locks without changing the count
    bool const locking = deltaLockCount == 1 || deltaAmt > beast::zero;

    // check for freezes & auth
    {
        TER const result = trustTransferAllowed(
            view,
            parties,
            deltaAmt.issue(),
            j,
            locking ? lhLOCKING : lhUNLOCKING_RETURN);

        JLOG(j.trace())
            << "trustAdjustLockedBalance: trustTransferAllowed result="
            << result;

        if (!isTesSuccess(result))
            return result;
    }

    // pull the TL balance from the account's perspective
    STAmount balance = high ? -(*sleLine)[sfBalance] : (*sleLine)[sfBalance];

    // A release is allowed whatever the balance, it moves no tokens. A payment
    // used to be able to draw a locked balance down to zero or below.

    // this would mean somehow the issuer is trying to lock balance
    if (balance < beast::zero && locking)
        return tecINTERNAL;

    if (deltaAmt == beast::zero)
        return tesSUCCESS;

    // can't lock or unlock a zero balance
    if (balance == beast::zero && locking)
    {
        JLOG(j.trace()) << "trustAdjustLockedBalance failed, zero balance";
        return tecUNFUNDED_PAYMENT;
    }

    STAmount priorLockedBalance{sfLockedBalance, deltaAmt.issue()};
    if (sleLine->isFieldPresent(sfLockedBalance))
        priorLockedBalance =
            high ? -(*sleLine)[sfLockedBalance] : (*sleLine)[sfLockedBalance];

    uint32_t priorLockCount = 0;
    if (sleLine->isFieldPresent(sfLockCount))
        priorLockCount = sleLine->getFieldU32(sfLockCount);

    uint32_t finalLockCount = priorLockCount + deltaLockCount;
    STAmount finalLockedBalance =
        addRounded(priorLockedBalance, deltaAmt, Number::upward);

    if (!locking)
    {
        // A release must not fail because the stored lock or count fell short
        // in the past, so both stop at zero.
        if (deltaLockCount < 0 && priorLockCount == 0)
            finalLockCount = 0;
        if (finalLockedBalance < beast::zero)
            finalLockedBalance = beast::zero;
    }
    else
    {
        // check if there is significant precision loss
        bool const precisionLoss = !isAddable(balance, deltaAmt) ||
            !isAddable(priorLockedBalance, deltaAmt) ||
            !isAddable(finalLockedBalance, balance);

        // rounding up can by itself push the lock above the balance when the
        // amounts are too far apart, so report the precision loss first
        if (precisionLoss)
            return tecPRECISION_LOSS;

        if (finalLockedBalance > balance)
        {
            JLOG(j.trace()) << "trustAdjustLockedBalance: "
                            << "lockedBalance(" << finalLockedBalance
                            << ") > balance(" << balance << ") = true\n";
            return tecINSUFFICIENT_FUNDS;
        }

        if (finalLockedBalance < beast::zero)
            return tecINTERNAL;

        // sanity check possible overflows on the lock counter
        if ((deltaLockCount > 0 && priorLockCount > finalLockCount) ||
            (deltaLockCount < 0 && priorLockCount < finalLockCount) ||
            (deltaLockCount == 0 && priorLockCount != finalLockCount))
            return tecOVERSIZE;

        // The channel being added to may have lost its lock in the past.
        // Count it again, or the tokens would not be locked.
        if (finalLockCount == 0)
            finalLockCount = 1;
    }

    // we won't update any SLEs if it is a dry run
    if (dryRun)
        return tesSUCCESS;

    if constexpr (
        std::is_same<V, ApplyView>::value &&
        std::is_same<S, std::shared_ptr<SLE>>::value)
    {
        if (finalLockedBalance == beast::zero || finalLockCount == 0)
        {
            sleLine->makeFieldAbsent(sfLockedBalance);
            sleLine->makeFieldAbsent(sfLockCount);
        }
        else
        {
            sleLine->setFieldAmount(
                sfLockedBalance,
                high ? -finalLockedBalance : finalLockedBalance);
            sleLine->setFieldU32(sfLockCount, finalLockCount);
        }

        view.update(sleLine);
    }

    return tesSUCCESS;
}

/** Check if a set of accounts can freely exchange the specified token.
    Read only, does not change any ledger object.
    May be called with ApplyView or ReadView.
    (including unlocking) is forbidden by any flag or condition.
    If parties contains 1 entry then noRipple is not a bar to xfer.
    If parties contains more than 1 entry then any party with noRipple
    on issuer side is a bar to xfer.
    If lockedSource is set, it is the party whose already locked balance is
    being delivered. Only the issuer's freeze flags are a bar for that party,
    not the flags set on its own side.
*/
template <class V>
[[nodiscard]] TER
trustTransferAllowed(
    V& view,
    std::vector<AccountID> const& parties,
    Issue const& issue,
    beast::Journal const& j,
    LockHandling lockHandling = lhUNLOCKING_FORWARD,
    std::optional<AccountID> const& lockedSource = std::nullopt)
{
    static_assert(
        std::is_same<V, ReadView const>::value ||
        std::is_same<V, ApplyView>::value || std::is_same<V, Sandbox>::value);

    if (isBadCurrency(issue.currency))
        return tecNO_PERMISSION;

    auto const sleIssuerAcc = view.read(keylet::account(issue.account));

    bool lockedBalanceAllowed =
        view.rules().enabled(featurePaychanAndEscrowForTokens);

    // missing issuer is always a bar to xfer
    if (!sleIssuerAcc)
        return tecNO_ISSUER;

    // issuer global freeze is always a bar to xfer
    if (isGlobalFrozen(view, issue.account))
        return tecFROZEN;

    uint32_t issuerFlags = sleIssuerAcc->getFieldU32(sfFlags);

    // reject the creation of a locked balance (lhLOCKING) if the
    // issuer has enabled clawback
    if (lockHandling == lhLOCKING && view.rules().enabled(featureClawback) &&
        issuerFlags & lsfAllowTrustLineClawback)
        return tecNO_PERMISSION;

    // LP tokens (issued by an AMM pseudo-account) must never be locked: AMM
    // code assumes the full line balance is spendable.
    if (lockHandling == lhLOCKING && sleIssuerAcc->isFieldPresent(sfAMMID))
        return tecNO_PERMISSION;

    bool requireAuth = issuerFlags & lsfRequireAuth;

    for (AccountID const& p : parties)
    {
        if (p == issue.account)
            continue;

        // isDeepFrozen considers the flags on both sides of the line. A deep
        // freeze by the issuer always comes with a regular freeze, so for the
        // locked source it is still caught by the issuer freeze check below.
        bool const skipDeepFreeze =
            lockHandling == lhUNLOCKING_RETURN || lockedSource == p;

        if (!skipDeepFreeze &&
            isDeepFrozen(view, p, issue.currency, issue.account))
        {
            JLOG(j.trace()) << "trustTransferAllowed: "
                            // << "parties=[" << parties << "], "
                            << "issuer: " << issue.account << " "
                            << "has deep freeze on party: " << p;
            return tecFROZEN;
        }

        auto const line =
            view.read(keylet::line(p, issue.account, issue.currency));
        if (!line)
        {
            if (requireAuth)
            {
                // the line doesn't exist, i.e. it is in default state
                // default state means the line has not been authed
                // therefore if auth is required by issuer then
                // this is now a bar to xfer
                return tecNO_AUTH;
            }

            // missing line is a line in default state, this is not
            // a general bar to xfer, however additional conditions
            // do attach to completing an xfer into a default line
            // but these are checked in trustTransferLockedBalance at
            // the point of transfer.
            continue;
        }

        // sanity check the line, insane lines are a bar to xfer
        if (lockedBalanceAllowed)
        {
            // these "strange" old lines, if they even exist anymore are
            // always a bar to xfer
            if (line->getFieldAmount(sfLowLimit).getIssuer() ==
                line->getFieldAmount(sfHighLimit).getIssuer())
                return tecINTERNAL;

            if (line->isFieldPresent(sfLockedBalance))
            {
                if (!lockedBalanceAllowed)
                {
                    JLOG(j.warn()) << "trustTransferAllowed: "
                                   << "sfLockedBalance found on line when "
                                      "amendment not enabled";
                    return tecINTERNAL;
                }

                STAmount lockedBalance = line->getFieldAmount(sfLockedBalance);
                STAmount balance = line->getFieldAmount(sfBalance);

                if (lockedBalance.getCurrency() != balance.getCurrency())
                {
                    JLOG(j.warn()) << "trustTansferAllowed: "
                                   << "lockedBalance currency did not match "
                                      "balance currency";
                    return tecINTERNAL;
                }
            }
        }

        // check the bars to xfer ... these are:
        // any TL in the set has noRipple on the issuer's side
        // any TL in the set has a freeze on the issuer's side
        // any TL in the set has RequireAuth and the TL lacks lsf*Auth
        {
            bool pHigh = p > issue.account;

            auto const flagIssuerNoRipple{
                pHigh ? lsfLowNoRipple : lsfHighNoRipple};
            auto const flagIssuerFreeze{pHigh ? lsfLowFreeze : lsfHighFreeze};
            auto const flagIssuerAuth{pHigh ? lsfLowAuth : lsfHighAuth};

            uint32_t flags = line->getFieldU32(sfFlags);

            if (flags & flagIssuerFreeze)
            {
                JLOG(j.trace()) << "trustTransferAllowed: "
                                // << "parties=[" << parties << "], "
                                << "issuer: " << issue.account << " "
                                << "has freeze on party: " << p;
                return tecFROZEN;
            }

            // if called with more than one party then any party
            // that has a noripple on the issuer side of their tl
            // blocks any possible xfer
            if (parties.size() > 1 && (flags & flagIssuerNoRipple))
            {
                JLOG(j.trace()) << "trustTransferAllowed: "
                                // << "parties=[" << parties << "], "
                                << "issuer: " << issue.account << " "
                                << "has noRipple on party: " << p;
                return tecPATH_DRY;
            }

            // every party involved must be on an authed trustline if
            // the issuer has specified lsfRequireAuth
            if (requireAuth && !(flags & flagIssuerAuth))
            {
                JLOG(j.trace()) << "trustTransferAllowed: "
                                // << "parties=[" << parties << "], "
                                << "issuer: " << issue.account << " "
                                << "requires TL auth which "
                                << "party: " << p << " "
                                << "does not possess.";
                return tecNO_AUTH;
            }
        }
    }

    return tesSUCCESS;
}

/** Transfer a locked balance from one TL to an unlocked balance on another
    or create a line at the destination if the actingAcc has permission to.
    Used for resolving payment instruments that use locked TL balances.
*/
template <class V, class S, class R>
[[nodiscard]] TER
trustTransferLockedBalance(
    V& view,
    AccountID const& actingAccID,  // the account whose tx is actioning xfer
    S& sleSrcAcc,
    S& sleDstAcc,
    STAmount const& amount,  // issuer, currency are in this field
    int deltaLockCount,      // -1 decrement, +1 increment, 0 unchanged
    Rate const& lXferRate,   // locked transfer rate
    beast::Journal const& j,
    R dryRun)
{
    typedef typename std::conditional<
        std::is_same<V, ApplyView>::value && !dryRun,
        std::shared_ptr<SLE>,
        std::shared_ptr<SLE const>>::type SLEPtr;

    auto peek = [&](Keylet& k) {
        if constexpr (std::is_same<V, ApplyView>::value && !dryRun)
            return const_cast<ApplyView&>(view).peek(k);
        else
            return view.read(k);
    };

    static_assert(std::is_same<V, ApplyView>::value || dryRun);

    if (!view.rules().enabled(featurePaychanAndEscrowForTokens))
        return tefINTERNAL;

    if (!sleSrcAcc || !sleDstAcc)
    {
        JLOG(j.warn()) << "trustTransferLockedBalance without sleSrc/sleDst";
        return tecINTERNAL;
    }

    if (amount <= beast::zero)
    {
        JLOG(j.warn()) << "trustTransferLockedBalance with non-positive amount";
        return tecINTERNAL;
    }

    auto const issuerAccID = amount.getIssuer();
    auto const currency = amount.getCurrency();
    auto const srcAccID = sleSrcAcc->getAccountID(sfAccount);
    auto const dstAccID = sleDstAcc->getAccountID(sfAccount);

    bool const srcHigh = srcAccID > issuerAccID;
    bool const dstHigh = dstAccID > issuerAccID;
    bool const srcIssuer = issuerAccID == srcAccID;
    bool const dstIssuer = issuerAccID == dstAccID;

    // releasing a locked balance back to its owner is not a transfer: no fee
    // is due and the line balance does not change
    bool const selfRelease =
        srcAccID == dstAccID && view.rules().enabled(fixIOUSelfEscrow);

    // check for freezing, auth, no ripple and TL sanity
    {
        TER const result = trustTransferAllowed(
            view,
            {srcAccID, dstAccID},
            {currency, issuerAccID},
            j,
            lhUNLOCKING_FORWARD,
            srcAccID);

        JLOG(j.trace())
            << "trustTransferLockedBalance: trustTransferAlowed result="
            << result;
        if (!isTesSuccess(result))
            return result;
    }

    // default dstAmount to amount
    auto dstAmt = amount;

    // if tx acct not source issuer or dest issuer
    // and not a self release and xfer rate is not parity
    if ((!srcIssuer && !dstIssuer) && !selfRelease && lXferRate != parityRate)
    {
        // compute transfer fee, if any
        auto const xferFee = amount.value() -
            divideRound(amount, lXferRate, amount.issue(), true);
        // compute balance to transfer
        dstAmt = amount.value() - xferFee;
    }
    // ensure source line exists
    Keylet klSrcLine{keylet::line(srcAccID, issuerAccID, currency)};
    SLEPtr sleSrcLine = peek(klSrcLine);

    // if source account is not issuer
    if (!srcIssuer)
    {
        // if source account has no trust line - fail
        if (!sleSrcLine)
            return tecNO_LINE;

        // A lock that fell short in the past does not block the transfer, as
        // long as the tokens are still in the line's balance.
        bool const hasLock = sleSrcLine->isFieldPresent(sfLockedBalance) &&
            sleSrcLine->isFieldPresent(sfLockCount);

        // decrement source balance
        {
            STAmount priorBalance = srcHigh ? -((*sleSrcLine)[sfBalance])
                                            : (*sleSrcLine)[sfBalance];

            STAmount priorLockedBalance{sfLockedBalance, amount.issue()};
            uint32_t priorLockCount = 0;
            if (hasLock)
            {
                priorLockedBalance = srcHigh ? -((*sleSrcLine)[sfLockedBalance])
                                             : (*sleSrcLine)[sfLockedBalance];
                priorLockCount = (*sleSrcLine)[sfLockCount];
            }

            // check they have sufficient funds
            if (amount > priorBalance)
            {
                JLOG(j.trace())
                    << "trustTransferLockedBalance insufficient funds: "
                    << "amount=" << amount
                    << " lockedBalance=" << priorLockedBalance
                    << " balance=" << priorBalance;
                return tecINSUFFICIENT_FUNDS;
            }

            // both are rounded the same way, so that the balance continues to
            // cover the lock
            STAmount finalBalance =
                addRounded(priorBalance, -amount, Number::upward);

            STAmount finalLockedBalance =
                addRounded(priorLockedBalance, -amount, Number::upward);

            uint32_t finalLockCount = priorLockCount + deltaLockCount;

            if (deltaLockCount < 0 && priorLockCount == 0)
                finalLockCount = 0;
            if (finalLockedBalance < beast::zero)
                finalLockedBalance = beast::zero;

            // check if there is significant precision loss
            if (!isAddable(priorBalance, amount))
                return tecPRECISION_LOSS;

            // sanity check possible overflows on the lock counter
            if ((deltaLockCount > 0 && priorLockCount > finalLockCount) ||
                (deltaLockCount < 0 && priorLockCount < finalLockCount) ||
                (deltaLockCount == 0 && priorLockCount != finalLockCount))
                return tecOVERSIZE;

            // this should never happen but defensively check it here before
            // updating sle
            if (finalBalance < beast::zero || finalLockedBalance < beast::zero)
            {
                JLOG(j.warn()) << "trustTransferLockedBalance results in a "
                                  "negative balance on source line";
                return tecINTERNAL;
            }

            if constexpr (!dryRun)
            {
                sleSrcLine->setFieldAmount(
                    sfBalance, srcHigh ? -finalBalance : finalBalance);

                if (finalLockedBalance == beast::zero || finalLockCount == 0)
                {
                    sleSrcLine->makeFieldAbsent(sfLockedBalance);
                    sleSrcLine->makeFieldAbsent(sfLockCount);
                }
                else
                {
                    sleSrcLine->setFieldAmount(
                        sfLockedBalance,
                        srcHigh ? -finalLockedBalance : finalLockedBalance);
                    sleSrcLine->setFieldU32(sfLockCount, finalLockCount);
                }
            }
        }
    }

    // check for a destination line
    Keylet klDstLine = keylet::line(dstAccID, issuerAccID, currency);
    SLEPtr sleDstLine = peek(klDstLine);

    // if dest account is not issuer
    if (!dstIssuer)
    {
        // if dest acct has no trustline
        if (!sleDstLine)
        {
            // if tx acct is not dest acct and src acct is not dest acct
            if (actingAccID != dstAccID && srcAccID != dstAccID)
                return tecNO_LINE;

            STAmount dstBalanceDrops = sleDstAcc->getFieldAmount(sfBalance);

            // no dst line exists, we might be able to create one...
            if (std::uint32_t const ownerCount = {sleDstAcc->at(sfOwnerCount)};
                dstBalanceDrops < view.fees().accountReserve(ownerCount + 1))
                return tecNO_LINE_INSUF_RESERVE;

            // create destination trust line
            if constexpr (!dryRun)
            {
                // clang-format off
                if (TER const ter = trustCreate(
                        view,
                        !dstHigh,                       // is dest low?
                        issuerAccID,                    // source
                        dstAccID,                       // destination
                        klDstLine.key,                  // ledger index
                        sleDstAcc,                      // Account to add to
                        false,                          // authorize account
                        (sleDstAcc->getFlags() & lsfDefaultRipple) == 0,
                        false,                          // freeze trust line
                        false,                          // deep freeze trust line
                        dstAmt,                         // initial balance
                        Issue(currency, dstAccID),      // limit of zero
                        0,                              // quality in
                        0,                              // quality out
                        j);                             // journal
                    !isTesSuccess(ter))
                {
                    return ter;
                }
            }
            // clang-format on
        }
        else
        {
            // dest trust line does exist
            // checked NoRipple and Freeze flags in trustTransferAllowed

            // check the limit
            STAmount dstLimit = dstHigh ? (*sleDstLine)[sfHighLimit]
                                        : (*sleDstLine)[sfLowLimit];

            // get prior balance
            STAmount priorBalance = dstHigh ? -((*sleDstLine)[sfBalance])
                                            : (*sleDstLine)[sfBalance];

            // combine prior with dest amount for final
            STAmount finalBalance = priorBalance + dstAmt;

            // if final is less than prior - fail
            if (finalBalance < priorBalance)
            {
                JLOG(j.warn()) << "trustTransferLockedBalance resulted in a "
                                  "lower/equal final balance on dest line";
                return tecINTERNAL;
            }

            // if final is more than dest limit and tx acct is not dest acct -
            // fail, except on a self release: there a dry run has not debited
            // the line, so final overstates the balance by dstAmt
            if (finalBalance > dstLimit && actingAccID != dstAccID &&
                !selfRelease)
            {
                JLOG(j.trace())
                    << "trustTransferLockedBalance would increase dest "
                       "line above limit without permission";
                return tecPATH_DRY;
            }

            // if there is significant precision loss - fail
            if (!isAddable(priorBalance, dstAmt))
                return tecPRECISION_LOSS;

            // compute final balance to send - reverse sign for high dest
            finalBalance = dstHigh ? -finalBalance : finalBalance;

            // if not dry run - set dst line field
            if constexpr (!dryRun)
                sleDstLine->setFieldAmount(sfBalance, finalBalance);
        }
    }

    if constexpr (!dryRun)
    {
        static_assert(std::is_same<V, ApplyView>::value);

        // if source account is not issuer
        if (!srcIssuer)
        {
            // check if source line ended up in default state
            if (isTrustDefault(sleSrcAcc, sleSrcLine))
            {
                // adjust owner count
                uint32_t flags = sleSrcLine->getFieldU32(sfFlags);
                uint32_t fReserve{srcHigh ? lsfHighReserve : lsfLowReserve};
                if (flags & fReserve)
                {
                    sleSrcLine->setFieldU32(sfFlags, flags & ~fReserve);
                    adjustOwnerCount(view, sleSrcAcc, -1, j);
                    view.update(sleSrcAcc);
                }
            }
            // update source line
            view.update(sleSrcLine);
        }

        // if dest line exists
        if (sleDstLine)
            // update dest line
            view.update(sleDstLine);
    }
    return tesSUCCESS;
}

/* Check if MPToken (for MPT) or trust line (for IOU) exists:
 * - StrongAuth - before checking if authorization is required
 * - WeakAuth
 *    for MPT - after checking lsfMPTRequireAuth flag
 *    for IOU - do not check if trust line exists
 * - Legacy
 *    for MPT - before checking lsfMPTRequireAuth flag i.e. same as StrongAuth
 *    for IOU - do not check if trust line exists i.e. same as WeakAuth
 */
enum class AuthType { StrongAuth, WeakAuth, Legacy };

/** Check if the account lacks required authorization.
 *
 * Return tecNO_AUTH or tecNO_LINE if it does
 * and tesSUCCESS otherwise.
 *
 * If StrongAuth then return tecNO_LINE if the RippleState doesn't exist. Return
 * tecNO_AUTH if lsfRequireAuth is set on the issuer's AccountRoot, and the
 * RippleState does exist, and the RippleState is not authorized.
 *
 * If WeakAuth then return tecNO_AUTH if lsfRequireAuth is set, and the
 * RippleState exists, and is not authorized. Return tecNO_LINE if
 * lsfRequireAuth is set and the RippleState doesn't exist. Consequently, if
 * WeakAuth and lsfRequireAuth is *not* set, this function will return
 * tesSUCCESS even if RippleState does *not* exist.
 *
 * The default "Legacy" auth type is equivalent to WeakAuth.
 */
[[nodiscard]] TER
requireAuth(
    ReadView const& view,
    Issue const& issue,
    AccountID const& account,
    AuthType authType = AuthType::Legacy);

/** Check if the account lacks required authorization.
 *
 * This will also check for expired credentials. If it is called directly
 * from preclaim, the user should convert result tecEXPIRED to tesSUCCESS and
 * proceed to also check permissions with enforceMPTokenAuthorization inside
 * doApply. This will ensure that any expired credentials are deleted.
 *
 * requireAuth check is recursive for MPT shares in a vault, descending to
 * assets in the vault, up to maxAssetCheckDepth recursion depth. This is
 * purely defensive, as we currently do not allow such vaults to be created.
 *
 * If StrongAuth then return tecNO_AUTH if MPToken doesn't exist or
 * lsfMPTRequireAuth is set and MPToken is not authorized.
 *
 * If WeakAuth then return tecNO_AUTH if lsfMPTRequireAuth is set and MPToken
 * doesn't exist or is not authorized (explicitly or via credentials, if
 * DomainID is set in MPTokenIssuance). Consequently, if WeakAuth and
 * lsfMPTRequireAuth is *not* set, this function will return true even if
 * MPToken does *not* exist.
 *
 * The default "Legacy" auth type is equivalent to StrongAuth.
 */
[[nodiscard]] TER
requireAuth(
    ReadView const& view,
    MPTIssue const& mptIssue,
    AccountID const& account,
    AuthType authType = AuthType::Legacy,
    int depth = 0);

[[nodiscard]] TER inline requireAuth(
    ReadView const& view,
    Asset const& asset,
    AccountID const& account,
    AuthType authType = AuthType::Legacy)
{
    return std::visit(
        [&]<ValidIssueType TIss>(TIss const& issue_) {
            return requireAuth(view, issue_, account, authType);
        },
        asset.value());
}

/** Enforce account has MPToken to match its authorization.
 *
 *   Called from doApply - it will check for expired (and delete if found any)
 *   credentials matching DomainID set in MPTokenIssuance. Must be called if
 *   requireAuth(...MPTIssue...) returned tesSUCCESS or tecEXPIRED in preclaim,
 *   which implies that preclaim should replace `tecEXPIRED` with `tesSUCCESS`
 *   in order for the transactor to proceed to doApply.
 *
 *   This function will create MPToken (if needed) on the basis of any
 *   non-expired credentials and will delete any expired credentials, indirectly
 *   via verifyValidDomain, as per DomainID (if set in MPTokenIssuance).
 *
 *   The caller does NOT need to ensure that DomainID is actually set - this
 *   function handles gracefully both cases when DomainID is set and when not.
 *
 *   The caller does NOT need to look for existing MPToken to match
 *   mptIssue/account - this function checks lsfMPTAuthorized of an existing
 *   MPToken iff DomainID is not set.
 *
 *   Do not use for accounts which hold implied permission e.g. object owners or
 *   if MPTokenIssuance does not require authorization. In both cases use
 *   MPTokenAuthorize::authorize if MPToken does not yet exist.
 */
[[nodiscard]] TER
enforceMPTokenAuthorization(
    ApplyView& view,
    MPTID const& mptIssuanceID,
    AccountID const& account,
    XRPAmount const& priorBalance,
    beast::Journal j);

/** Check if the destination account is allowed
 *  to receive MPT. Return tecNO_AUTH if it doesn't
 *  and tesSUCCESS otherwise.
 */
[[nodiscard]] TER
canTransfer(
    ReadView const& view,
    MPTIssue const& mptIssue,
    AccountID const& from,
    AccountID const& to);

/** Deleter function prototype. Returns the status of the entry deletion
 * (if should not be skipped) and if the entry should be skipped. The status
 * is always tesSUCCESS if the entry should be skipped.
 */
using EntryDeleter = std::function<std::pair<TER, SkipEntry>(
    LedgerEntryType,
    uint256 const&,
    std::shared_ptr<SLE>&)>;
/** Cleanup owner directory entries on account delete.
 * Used for a regular and AMM accounts deletion. The caller
 * has to provide the deleter function, which handles details of
 * specific account-owned object deletion.
 * @return tecINCOMPLETE indicates maxNodesToDelete
 * are deleted and there remains more nodes to delete.
 */
[[nodiscard]] TER
cleanupOnAccountDelete(
    ApplyView& view,
    Keylet const& ownerDirKeylet,
    EntryDeleter const& deleter,
    beast::Journal j,
    std::optional<std::uint16_t> maxNodesToDelete = std::nullopt);

/** Delete trustline to AMM. The passed `sle` must be obtained from a prior
 * call to view.peek(). Fail if neither side of the trustline is AMM or
 * if ammAccountID is seated and is not one of the trustline's side.
 */
[[nodiscard]] TER
deleteAMMTrustLine(
    ApplyView& view,
    std::shared_ptr<SLE> sleState,
    std::optional<AccountID> const& ammAccountID,
    beast::Journal j);

[[nodiscard]] inline std::uint32_t
newAccountSeqNo(ReadView const& view)
{
    auto const time = view.info().parentCloseTime.time_since_epoch().count();
    return view.rules().enabled(featureXahauGenesis)
        // TEQU:
        // When creating accounts in GenesisLedger, we previously set
        // the account Sequence to 0. However, since this conflicts with
        // the PseudoAccount requirements, we are changing it to 1.
        // There will be no impact on networks that are already running,
        // and for future networks, there won't be any impact unless you
        // create accounts via GenesisLedger.
        // This specifically addresses an issue that comes up during
        // unittests.
        ? (time == 0 ? 1 : time)
        : view.rules().enabled(featureDeletableAccounts) ? view.seq() : 1;
}

// From the perspective of a vault,
// return the number of shares to give the depositor
// when they deposit a fixed amount of assets.
[[nodiscard]] STAmount
assetsToSharesDeposit(
    std::shared_ptr<SLE const> const& vault,
    std::shared_ptr<SLE const> const& issuance,
    STAmount const& assets);

// From the perspective of a vault,
// return the number of shares to demand from the depositor
// when they ask to withdraw a fixed amount of assets.
[[nodiscard]] STAmount
assetsToSharesWithdraw(
    std::shared_ptr<SLE const> const& vault,
    std::shared_ptr<SLE const> const& issuance,
    STAmount const& assets);

// From the perspective of a vault,
// return the number of assets to give the depositor
// when they redeem a fixed amount of shares.
[[nodiscard]] STAmount
sharesToAssetsWithdraw(
    std::shared_ptr<SLE const> const& vault,
    std::shared_ptr<SLE const> const& issuance,
    STAmount const& shares);

/** Has the specified time passed?

    @param now  the current time
    @param mark the cutoff point
    @return true if \a now refers to a time strictly after \a mark, else false.
*/
bool
after(NetClock::time_point now, std::uint32_t mark);

}  // namespace ripple

#endif
