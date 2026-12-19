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

#include <xrpld/app/tx/detail/HotPatch.h>
#include <xrpld/ledger/View.h>
#include <xrpl/basics/Log.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/st.h>

#include <algorithm>

namespace ripple {

namespace hotpatch {

std::vector<uint256>
listedPatches(ReadView const& view)
{
    auto const sle = view.read(keylet::hotPatches());
    if (!sle)
        return {};
    auto const& ids = sle->getFieldV256(sfHotPatches);
    return std::vector<uint256>(ids.begin(), ids.end());
}

STObject const*
findImage(SLE const& patch, uint256 const& imageID)
{
    for (auto const& image : patch.getFieldArray(sfHotPatchImages))
        if (image.getFieldH256(sfImageID) == imageID)
            return &image;
    return nullptr;
}

bool
isComplete(STObject const& image)
{
    return image.getFieldU32(sfHotPatchStored) ==
        image.getFieldU32(sfHotPatchSize);
}

bool
isComplete(SLE const& patch)
{
    auto const& images = patch.getFieldArray(sfHotPatchImages);
    return std::all_of(images.begin(), images.end(), [](auto const& image) {
        return isComplete(image);
    });
}

std::optional<Blob>
readBlob(ReadView const& view, SLE const& patch, STObject const& image)
{
    if (!isComplete(image))
        return std::nullopt;

    auto const size = image.getFieldU32(sfHotPatchSize);
    auto const patchID = patch.getFieldH256(sfHotPatchID);
    auto const imageID = image.getFieldH256(sfImageID);

    Blob blob;
    blob.reserve(size);
    for (std::uint32_t page = 0; page < dataPages(size); ++page)
    {
        auto const sle =
            view.read(keylet::hotPatchPage(patchID, imageID, page));
        if (!sle)
            return std::nullopt;
        auto const data = sle->getFieldVL(sfBlob);
        blob.insert(blob.end(), data.begin(), data.end());
    }

    if (blob.size() != size)
        return std::nullopt;
    return blob;
}

std::shared_ptr<SLE const>
patchFor(
    ReadView const& view,
    uint256 const& imageID,
    bool orArmed,
    uint256 const& except)
{
    std::shared_ptr<SLE const> ret;
    for (auto const& id : listedPatches(view))
    {
        if (id == except)
            continue;
        auto const sle = view.read(keylet::hotPatch(id));
        if (!sle || !findImage(*sle, imageID))
            continue;
        if (sle->isFlag(lsfHotPatchActive) ||
            (orArmed && sle->isFlag(lsfHotPatchArmed)))
            ret = sle;
    }
    return ret;
}

void
erasePatch(ApplyView& view, std::shared_ptr<SLE> const& patch)
{
    auto const patchID = patch->getFieldH256(sfHotPatchID);
    for (auto const& image : patch->getFieldArray(sfHotPatchImages))
    {
        auto const imageID = image.getFieldH256(sfImageID);
        // An upload that was restarted can have left pages beyond the
        // stored count, so every page the blob could occupy is tried.
        auto const pages = dataPages(image.getFieldU32(sfHotPatchSize));
        for (std::uint32_t page = 0; page < pages; ++page)
            if (auto const sle =
                    view.peek(keylet::hotPatchPage(patchID, imageID, page)))
                view.erase(sle);
    }
    view.erase(patch);
}

}  // namespace hotpatch

//------------------------------------------------------------------------------

std::uint32_t
HotPatchPropose::getFlagsMask(PreflightContext const& ctx)
{
    return tfHotPatchProposeMask;
}

NotTEC
HotPatchPropose::preflight(PreflightContext const& ctx)
{
    auto const& tx = ctx.tx;

    if (tx.isFlag(tfHotPatchWithdraw))
    {
        if (!tx.isFieldPresent(sfHotPatchID) ||
            tx.isFieldPresent(sfHotPatchImages) ||
            tx.isFieldPresent(sfAmendment) || tx.isFieldPresent(sfAmendments) ||
            tx.isFieldPresent(sfURI))
        {
            JLOG(ctx.j.debug()) << "HotPatchPropose: a withdrawal takes a "
                                   "HotPatchID and nothing else.";
            return temMALFORMED;
        }
        return tesSUCCESS;
    }

    if (!tx.isFieldPresent(sfHotPatchImages))
    {
        JLOG(ctx.j.debug()) << "HotPatchPropose: HotPatchImages is required.";
        return temMALFORMED;
    }

    if (tx.isFieldPresent(sfAmendment) && tx.getFieldH256(sfAmendment).isZero())
        return temMALFORMED;

    if (tx.isFieldPresent(sfAmendments))
    {
        // ascending, so that the PatchID is well defined
        auto const& carried = tx.getFieldV256(sfAmendments);
        if (carried.empty() || carried.size() > hotpatch::maxCarried)
            return temMALFORMED;

        uint256 previous;
        for (auto const& a : carried)
        {
            if (a <= previous ||
                (tx.isFieldPresent(sfAmendment) &&
                 a == tx.getFieldH256(sfAmendment)))
            {
                JLOG(ctx.j.debug())
                    << "HotPatchPropose: Amendments must be ascending and "
                       "must not repeat Amendment.";
                return temMALFORMED;
            }
            previous = a;
        }
    }

    if (tx.isFieldPresent(sfURI))
    {
        auto const uri = tx.getFieldVL(sfURI);
        if (uri.empty() || uri.size() > hotpatch::maxURILength)
            return temMALFORMED;
    }

    auto const& images = tx.getFieldArray(sfHotPatchImages);
    if (images.empty() || images.size() > hotpatch::maxImages)
    {
        JLOG(ctx.j.debug()) << "HotPatchPropose: between 1 and "
                            << hotpatch::maxImages << " images are allowed.";
        return temMALFORMED;
    }

    std::optional<uint256> previous;
    for (auto const& image : images)
    {
        if (image.getFName() != sfHotPatchImage ||
            image.isFieldPresent(sfHotPatchStored))
            return temMALFORMED;

        auto const imageID = image.getFieldH256(sfImageID);
        auto const size = image.getFieldU32(sfHotPatchSize);

        // The PatchID is only well defined for one ordering.
        if (imageID.isZero() || (previous && imageID <= *previous))
        {
            JLOG(ctx.j.debug()) << "HotPatchPropose: images must be in "
                                   "ascending ImageID order.";
            return temMALFORMED;
        }
        previous = imageID;

        if (image.getFieldH256(sfDigest).isZero() ||
            size < hotpatch::blobHeaderSize || size > hotpatch::maxBlobSize)
        {
            JLOG(ctx.j.debug()) << "HotPatchPropose: bad blob size or digest.";
            return temMALFORMED;
        }
    }

    // A client that states the PatchID it expects is told if it is wrong.
    if (tx.isFieldPresent(sfHotPatchID) &&
        tx.getFieldH256(sfHotPatchID) != hotpatch::patchID(tx))
    {
        JLOG(ctx.j.debug()) << "HotPatchPropose: HotPatchID does not match "
                               "the proposal.";
        return temMALFORMED;
    }

    return tesSUCCESS;
}

XRPAmount
HotPatchPropose::calculateBaseFee(ReadView const& view, STTx const& tx)
{
    if (tx.isFlag(tfHotPatchWithdraw))
        return Transactor::calculateBaseFee(view, tx);

    // A proposal is not owned by anyone and has no reserve. Instead it
    // costs one owner reserve to make.
    return calculateOwnerReserveFee(view, tx);
}

TER
HotPatchPropose::preclaim(PreclaimContext const& ctx)
{
    auto const& tx = ctx.tx;

    if (!tx.isFlag(tfHotPatchWithdraw))
    {
        if (ctx.view.exists(keylet::hotPatch(hotpatch::patchID(tx))))
            return tecDUPLICATE;
        return tesSUCCESS;
    }

    auto const sle = ctx.view.read(keylet::hotPatch(tx[sfHotPatchID]));
    if (!sle)
        return tecNO_ENTRY;

    // Once validators have given a patch a majority it is theirs.
    if (sle->isFieldPresent(sfCloseTime) || sle->isFlag(lsfHotPatchArmed) ||
        sle->isFlag(lsfHotPatchActive))
        return tecNO_PERMISSION;

    // The proposer can withdraw at any time, anyone else once it is stale.
    if (tx[sfAccount] != sle->getAccountID(sfOwner) &&
        ctx.view.seq() <=
            sle->getFieldU32(sfLedgerSequence) + hotpatch::proposalLifetime)
        return tecNO_PERMISSION;

    return tesSUCCESS;
}

TER
HotPatchPropose::doApply()
{
    auto const& tx = ctx_.tx;

    if (tx.isFlag(tfHotPatchWithdraw))
    {
        auto const sle = view().peek(keylet::hotPatch(tx[sfHotPatchID]));
        if (!sle)
            return tefINTERNAL;
        hotpatch::erasePatch(view(), sle);
        return tesSUCCESS;
    }

    auto const id = hotpatch::patchID(tx);

    auto const sle = std::make_shared<SLE>(keylet::hotPatch(id));
    sle->setFieldH256(sfHotPatchID, id);
    sle->setAccountID(sfOwner, account_);
    sle->setFieldU32(sfLedgerSequence, view().seq());
    if (tx.isFieldPresent(sfAmendment))
        sle->setFieldH256(sfAmendment, tx.getFieldH256(sfAmendment));
    if (tx.isFieldPresent(sfAmendments))
        sle->setFieldV256(sfAmendments, tx.getFieldV256(sfAmendments));
    if (tx.isFieldPresent(sfURI))
        sle->setFieldVL(sfURI, tx.getFieldVL(sfURI));

    STArray images(sfHotPatchImages);
    for (auto const& image : tx.getFieldArray(sfHotPatchImages))
    {
        images.push_back(image);
        images.back().setFieldU32(sfHotPatchStored, 0);
    }
    sle->setFieldArray(sfHotPatchImages, images);

    view().insert(sle);
    return tesSUCCESS;
}

//------------------------------------------------------------------------------

std::uint32_t
HotPatchData::getFlagsMask(PreflightContext const& ctx)
{
    return tfHotPatchDataMask;
}

NotTEC
HotPatchData::preflight(PreflightContext const& ctx)
{
    auto const size = ctx.tx.getFieldVL(sfBlob).size();
    if (size == 0 || size > hotpatch::dataPageSize)
    {
        JLOG(ctx.j.debug()) << "HotPatchData: Blob must hold between 1 and "
                            << hotpatch::dataPageSize << " bytes.";
        return temMALFORMED;
    }
    return tesSUCCESS;
}

XRPAmount
HotPatchData::calculateBaseFee(ReadView const& view, STTx const& tx)
{
    auto const baseFee = Transactor::calculateBaseFee(view, tx);
    auto const bytes = tx.getFieldVL(sfBlob).size();
    auto const units = static_cast<std::int64_t>(
        (bytes + hotpatch::feeBytesPerUnit - 1) / hotpatch::feeBytesPerUnit);

    // bytes is bounded by the transaction size limit, so this cannot
    // overflow for any base fee a ledger can hold.
    auto const extra = view.fees().base * units;
    if (baseFee + extra < baseFee)
        return baseFee;
    return baseFee + extra;
}

// Where the next page for `image` goes, and how long it must be.
static std::pair<std::uint32_t, std::uint32_t>
nextPage(STObject const& image, bool restart)
{
    auto const size = image.getFieldU32(sfHotPatchSize);
    auto const stored = restart ? 0u : image.getFieldU32(sfHotPatchStored);
    return {
        stored,
        std::min<std::uint32_t>(
            size - stored, static_cast<std::uint32_t>(hotpatch::dataPageSize))};
}

TER
HotPatchData::preclaim(PreclaimContext const& ctx)
{
    auto const& tx = ctx.tx;

    auto const sle = ctx.view.read(keylet::hotPatch(tx[sfHotPatchID]));
    if (!sle)
        return tecNO_ENTRY;

    if (tx[sfAccount] != sle->getAccountID(sfOwner))
        return tecNO_PERMISSION;

    // An armed patch is what validators voted for, byte for byte.
    if (sle->isFlag(lsfHotPatchArmed) || sle->isFlag(lsfHotPatchActive))
        return tecNO_PERMISSION;

    auto const image = hotpatch::findImage(*sle, tx[sfImageID]);
    if (!image)
        return tecNO_ENTRY;

    bool const restart = tx.isFlag(tfHotPatchRestart);
    if (!restart && hotpatch::isComplete(*image))
        return tecDUPLICATE;

    // Pages arrive in order and every page but the last is full, so the
    // number of bytes stored says which page comes next.
    if (tx.getFieldVL(sfBlob).size() != nextPage(*image, restart).second)
    {
        JLOG(ctx.j.debug()) << "HotPatchData: Blob is not the next page.";
        return tecBAD_HOT_PATCH;
    }

    return tesSUCCESS;
}

TER
HotPatchData::doApply()
{
    auto const& tx = ctx_.tx;
    auto const patchID = tx.getFieldH256(sfHotPatchID);
    auto const imageID = tx.getFieldH256(sfImageID);
    auto const data = tx.getFieldVL(sfBlob);

    auto const sle = view().peek(keylet::hotPatch(patchID));
    if (!sle)
        return tefINTERNAL;

    STArray images = sle->getFieldArray(sfHotPatchImages);
    auto const it =
        std::find_if(images.begin(), images.end(), [&](auto const& image) {
            return image.getFieldH256(sfImageID) == imageID;
        });
    if (it == images.end())
        return tefINTERNAL;

    auto const size = it->getFieldU32(sfHotPatchSize);
    auto const [stored, expected] = nextPage(*it, tx.isFlag(tfHotPatchRestart));
    if (data.size() != expected)
        return tefINTERNAL;

    auto const page =
        static_cast<std::uint32_t>(stored / hotpatch::dataPageSize);
    auto const pageKeylet = keylet::hotPatchPage(patchID, imageID, page);

    // A restarted upload writes over the pages of the one before it.
    if (auto const pageSLE = view().peek(pageKeylet))
    {
        pageSLE->setFieldVL(sfBlob, data);
        view().update(pageSLE);
    }
    else
    {
        auto const fresh = std::make_shared<SLE>(pageKeylet);
        fresh->setFieldVL(sfBlob, data);
        view().insert(fresh);
    }

    it->setFieldU32(sfHotPatchStored, stored + expected);
    sle->setFieldArray(sfHotPatchImages, images);
    view().update(sle);

    if (stored + expected != size)
        return tesSUCCESS;

    // That was the last page. The blob has to be exactly what the proposal
    // committed to, and well formed, or it never becomes complete: a tec
    // result leaves the count of stored bytes where it was.
    auto const blob = hotpatch::readBlob(view(), *sle, *it);
    if (!blob)
        return tefINTERNAL;

    if (hotpatch::blobDigest(makeSlice(*blob)) != it->getFieldH256(sfDigest))
    {
        JLOG(j_.debug()) << "HotPatchData: blob does not match its digest.";
        return tecBAD_HOT_PATCH;
    }

    auto const [parsed, error] = hotpatch::checkBlob(makeSlice(*blob), imageID);
    if (error != hotpatch::BlobError::none)
    {
        JLOG(j_.debug()) << "HotPatchData: malformed blob: "
                         << hotpatch::to_string(error);
        return tecBAD_HOT_PATCH;
    }

    // A server maps the new payload while the one in force is still mapped,
    // so the two must not overlap.
    if (auto const current = hotpatch::patchFor(view(), imageID, true, patchID))
    {
        auto const image = hotpatch::findImage(*current, imageID);
        auto const other =
            image ? hotpatch::readBlob(view(), *current, *image) : std::nullopt;
        if (other)
        {
            auto const [old, oldError] =
                hotpatch::checkBlob(makeSlice(*other), imageID);
            if (oldError == hotpatch::BlobError::none &&
                parsed.header.arenaOffset <
                    old.header.arenaOffset + old.header.payloadMem() &&
                old.header.arenaOffset <
                    parsed.header.arenaOffset + parsed.header.payloadMem())
            {
                JLOG(j_.debug()) << "HotPatchData: payload overlaps the one "
                                    "in force for this image.";
                return tecBAD_HOT_PATCH;
            }
        }
    }

    return tesSUCCESS;
}

}  // namespace ripple
