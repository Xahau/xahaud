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

#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>
#include <xrpl/json/to_string.h>
#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/STValidation.h>

#include <exception>
namespace ripple {

STBase*
STValidation::copy(std::size_t n, void* buf) const
{
    return emplace(n, buf, *this);
}

STBase*
STValidation::move(std::size_t n, void* buf)
{
    return emplace(n, buf, std::move(*this));
}

SOTemplate const&
STValidation::validationFormat()
{
    // We can't have this be a magic static at namespace scope because
    // it relies on the SField's below being initialized, and we can't
    // guarantee the initialization order.
    // clang-format off
    static SOTemplate const format{
        {sfFlags,               soeREQUIRED},
        {sfLedgerHash,          soeREQUIRED},
        {sfLedgerSequence,      soeREQUIRED},
        {sfCloseTime,           soeOPTIONAL},
        {sfLoadFee,             soeOPTIONAL},
        {sfAmendments,          soeOPTIONAL},
        {sfBaseFee,             soeOPTIONAL},
        {sfReserveBase,         soeOPTIONAL},
        {sfReserveIncrement,    soeOPTIONAL},
        {sfSigningTime,         soeREQUIRED},
        {sfSigningPubKey,       soeREQUIRED},
        {sfSignature,           soeREQUIRED},
        {sfConsensusHash,       soeOPTIONAL},
        // featureHardenedValidations
        {sfCookie,              soeDEFAULT},
        {sfValidatedHash,       soeOPTIONAL},
        {sfServerVersion,       soeOPTIONAL},
        // featureXRPFees
        {sfBaseFeeDrops,          soeOPTIONAL},
        {sfReserveBaseDrops,      soeOPTIONAL},
        {sfReserveIncrementDrops, soeOPTIONAL},
    };
    // clang-format on

    return format;
};

uint256
STValidation::getSigningHash() const
{
    return STObject::getSigningHash(HashPrefix::validation);
}

uint256
STValidation::getLedgerHash() const
{
    return getFieldH256(sfLedgerHash);
}

uint256
STValidation::getConsensusHash() const
{
    return getFieldH256(sfConsensusHash);
}

NetClock::time_point
STValidation::getSignTime() const
{
    return NetClock::time_point{NetClock::duration{getFieldU32(sfSigningTime)}};
}

NetClock::time_point
STValidation::getSeenTime() const noexcept
{
    return seenTime_;
}

bool
STValidation::isValid() const noexcept
{
    return checkValid(nullptr);
}

bool
STValidation::isValid(SignatureCheck const& check) const noexcept
{
    return checkValid(&check);
}

bool
STValidation::checkValid(SignatureCheck const* check) const noexcept
{
    if (!valid_)
    {
        XRPL_ASSERT(
            publicKeyType(getSignerPublic()) == KeyType::secp256k1,
            "ripple::STValidation::isValid : valid key type");

        // Log that the signature was never checked, so an operator does not
        // read this as a bad key. The log is guarded because it can throw too.
        auto reportUncheckable = [this](char const* reason) noexcept {
            try
            {
                JLOG(debugLog().error()) << "Cannot check the signature of the "
                                            "validation for ledger "
                                         << getLedgerHash() << ": " << reason;
            }
            catch (...)  // NOLINT(bugprone-empty-catch)
            {
                // Nothing can be reported when reporting is what failed.
            }
        };

        // The signing hash re-serializes the fields, which can fail. This
        // function is noexcept, so report the validation as invalid instead of
        // throwing. valid_ stays unset, so a later call checks again.
        try
        {
            auto const signature = getFieldVL(sfSignature);
            bool const canonical = (getFlags() & vfFullyCanonicalSig) != 0u;

            // Without a check the whole field has to be one classical
            // signature. With one, the check decides which forms the
            // signing key may sign in.
            valid_ = (check && *check) ? (*check)(
                                             getSignerPublic(),
                                             getSigningHash(),
                                             makeSlice(signature),
                                             canonical)
                                       : verifyDigest(
                                             getSignerPublic(),
                                             getSigningHash(),
                                             makeSlice(signature),
                                             canonical);
        }
        catch (std::exception const& e)
        {
            reportUncheckable(e.what());
            return false;
        }
        catch (...)
        {
            reportUncheckable("unknown exception");
            return false;
        }
    }

    return valid_.value();
}

bool
STValidation::cosign(pq::SecretSeed const& secret)
{
    auto const digest = getSigningHash();
    auto const classical = getFieldVL(sfSignature);

    // Once only.
    if (!pq::splitSignature(KeyType::secp256k1, makeSlice(classical))
             .pq.empty())
        return false;

    auto const both = pq::cosign(
        pq::KeyType::uovIp,
        secret,
        Slice{digest.data(), digest.size()},
        makeSlice(classical));
    if (!both)
        return false;

    setFieldVL(sfSignature, *both);
    return true;
}

bool
STValidation::isFull() const noexcept
{
    return (getFlags() & vfFullValidation) != 0;
}

Blob
STValidation::getSignature() const
{
    return getFieldVL(sfSignature);
}

Blob
STValidation::getSerialized() const
{
    Serializer s;
    add(s);
    return s.peekData();
}

}  // namespace ripple
