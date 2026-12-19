//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
    Copyright (c) 2026 XRPL-Labs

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

#ifndef RIPPLE_TX_HOTPATCH_H_INCLUDED
#define RIPPLE_TX_HOTPATCH_H_INCLUDED

#include <xrpld/app/tx/detail/Transactor.h>
#include <xrpld/ledger/ApplyView.h>
#include <xrpld/ledger/ReadView.h>
#include <xrpl/basics/Blob.h>
#include <xrpl/protocol/HotPatch.h>

#include <optional>
#include <vector>

namespace ripple {

namespace hotpatch {

/** The PatchIDs listed in the ltHOT_PATCHES singleton, oldest first. */
std::vector<uint256>
listedPatches(ReadView const& view);

/** The entry of `patch`'s sfHotPatchImages for `imageID`, or nullptr. */
STObject const*
findImage(SLE const& patch, uint256 const& imageID);

/** Whether every byte of the blob for `image` is on the ledger.

    The last page is only accepted if the whole blob matches its digest and
    passes checkBlob, so a complete blob is always a valid one.
*/
bool
isComplete(STObject const& image);

/** Whether the blob for every image of `patch` is complete. */
bool
isComplete(SLE const& patch);

/** Read the blob `patch` carries for `image` off the ledger.

    @return the blob, or nullopt if it is incomplete or a page is missing
*/
std::optional<Blob>
readBlob(ReadView const& view, SLE const& patch, STObject const& image);

/** The patch in force for an image: the last listed patch that is active
    (or, with `orArmed`, armed) and carries a blob for it.

    @param except a PatchID to skip
*/
std::shared_ptr<SLE const>
patchFor(
    ReadView const& view,
    uint256 const& imageID,
    bool orArmed,
    uint256 const& except = uint256{});

/** Erase a patch and every page of its blobs. */
void
erasePatch(ApplyView& view, std::shared_ptr<SLE> const& patch);

}  // namespace hotpatch

/** Propose a hot patch, or withdraw a proposal.

    A proposal commits to the amendment the patch enables, if any, and to
    the digest and size of one blob per image. The blobs themselves follow
    in HotPatchData transactions, at any time before the patch is armed:
    validators that were given a blob privately can vote for it before it is
    published.
*/
class HotPatchPropose : public Transactor
{
public:
    static constexpr ConsequencesFactoryType ConsequencesFactory{Normal};

    explicit HotPatchPropose(ApplyContext& ctx) : Transactor(ctx)
    {
    }

    static XRPAmount
    calculateBaseFee(ReadView const& view, STTx const& tx);

    static std::uint32_t
    getFlagsMask(PreflightContext const& ctx);

    static NotTEC
    preflight(PreflightContext const& ctx);

    static TER
    preclaim(PreclaimContext const& ctx);

    TER
    doApply() override;
};

/** Store the next page of one image's blob. */
class HotPatchData : public Transactor
{
public:
    static constexpr ConsequencesFactoryType ConsequencesFactory{Normal};

    explicit HotPatchData(ApplyContext& ctx) : Transactor(ctx)
    {
    }

    static XRPAmount
    calculateBaseFee(ReadView const& view, STTx const& tx);

    static std::uint32_t
    getFlagsMask(PreflightContext const& ctx);

    static NotTEC
    preflight(PreflightContext const& ctx);

    static TER
    preclaim(PreclaimContext const& ctx);

    TER
    doApply() override;
};

}  // namespace ripple

#endif
