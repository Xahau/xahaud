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

#include <xrpl/protocol/HashPrefix.h>
#include <xrpl/protocol/HotPatch.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/digest.h>

#include <cstring>

namespace ripple {
namespace hotpatch {

namespace {

std::uint32_t
le32(std::uint8_t const* p) noexcept
{
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) |
        (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[3]} << 24);
}

std::uint64_t
le64(std::uint8_t const* p) noexcept
{
    return std::uint64_t{le32(p)} | (std::uint64_t{le32(p + 4)} << 32);
}

}  // namespace

char const*
to_string(BlobError e) noexcept
{
    switch (e)
    {
        case BlobError::none:
            return "none";
        case BlobError::truncated:
            return "truncated";
        case BlobError::badMagic:
            return "bad magic";
        case BlobError::badFlags:
            return "unknown flags";
        case BlobError::badReserved:
            return "reserved bytes are not zero";
        case BlobError::wrongImage:
            return "blob is for a different image";
        case BlobError::badArena:
            return "arena offset is not page aligned";
        case BlobError::badCounts:
            return "too many sites or fixups";
        case BlobError::badSize:
            return "sizes in the header do not match the blob";
        case BlobError::badPayload:
            return "payload is empty or too large";
        case BlobError::badSite:
            return "bad site";
        case BlobError::badFixup:
            return "bad fixup";
        case BlobError::badEhFrame:
            return "bad eh_frame offset";
    }
    return "unknown";
}

BlobSite
BlobView::site(std::size_t i) const noexcept
{
    auto const p = sites + i * blobSiteSize;
    return BlobSite{le64(p), le32(p + 8), le32(p + 12)};
}

std::uint32_t
BlobView::fixup(std::size_t i) const noexcept
{
    return le32(fixups + i * blobFixupSize);
}

std::pair<BlobView, BlobError>
checkBlob(Slice blob, uint256 const& imageID) noexcept
{
    BlobView v;
    auto fail = [&v](BlobError e) { return std::make_pair(v, e); };

    if (blob.size() < blobHeaderSize)
        return fail(BlobError::truncated);

    auto const p = blob.data();

    if (std::memcmp(p, blobMagic, sizeof(blobMagic)) != 0)
        return fail(BlobError::badMagic);

    auto& h = v.header;
    h.flags = le32(p + 4);
    h.imageID = uint256::fromVoid(p + 8);
    h.arenaOffset = le64(p + 40);
    h.codeSize = le32(p + 48);
    h.dataSize = le32(p + 52);
    h.bssSize = le32(p + 56);
    h.siteCount = le32(p + 60);
    h.fixupCount = le32(p + 64);
    h.ehFrameOffset = le32(p + 68);
    h.textSize = le32(p + 72);

    if (h.flags & ~blobFlagsMask)
        return fail(BlobError::badFlags);

    if (le32(p + 76) != 0)
        return fail(BlobError::badReserved);

    if (h.imageID != imageID)
        return fail(BlobError::wrongImage);

    // The image, arena included, is smaller than 2 GiB, so that a 32 bit
    // displacement reaches from anywhere in it to anywhere else.
    if (h.arenaOffset == 0 || h.arenaOffset % payloadAlign != 0 ||
        h.arenaOffset > maxImageSpan)
        return fail(BlobError::badArena);

    if (h.siteCount > maxSites || h.fixupCount > maxFixups)
        return fail(BlobError::badCounts);

    // None of these can overflow: every term is bounded by 2^32 or by the
    // count limits above.
    std::uint64_t const sitesAt = blobHeaderSize;
    std::uint64_t const fixupsAt =
        sitesAt + std::uint64_t{h.siteCount} * blobSiteSize;
    std::uint64_t const codeAt =
        fixupsAt + std::uint64_t{h.fixupCount} * blobFixupSize;
    std::uint64_t const dataAt = codeAt + h.codeSize;
    std::uint64_t const end = dataAt + h.dataSize;

    if (end != blob.size())
        return fail(BlobError::badSize);

    // A patch with sites must have code for them to jump to. A patch with no
    // sites is the way to return an image to its unpatched state.
    if (h.payloadMem() > maxPayloadMem || h.textSize > h.codeSize ||
        (h.siteCount != 0 && h.textSize == 0))
        return fail(BlobError::badPayload);

    if (h.arenaOffset + h.payloadMem() > maxImageSpan)
        return fail(BlobError::badArena);

    v.sites = p + sitesAt;
    v.fixups = p + fixupsAt;
    v.code = p + codeAt;
    v.data = p + dataAt;

    // Sites ascend and their pads do not overlap.
    std::uint64_t nextFree = 0;
    for (std::size_t i = 0; i < h.siteCount; ++i)
    {
        auto const s = v.site(i);
        if (s.siteOffset < nextFree || s.funcSize < siteBytes ||
            s.target >= h.textSize || s.siteOffset + s.funcSize > maxImageSpan)
            return fail(BlobError::badSite);
        nextFree = s.siteOffset + siteBytes;
    }

    // Fixups ascend, do not overlap, and each lies wholly inside the code or
    // wholly inside the initialised data.
    std::uint64_t const dataOffset = h.dataOffset();
    nextFree = 0;
    for (std::size_t i = 0; i < h.fixupCount; ++i)
    {
        std::uint64_t const f = v.fixup(i);
        bool const inCode = f + 8 <= h.codeSize;
        bool const inData = f >= dataOffset && f + 8 <= dataOffset + h.dataSize;
        if (f < nextFree || (!inCode && !inData))
            return fail(BlobError::badFixup);
        nextFree = f + 8;
    }

    if (h.ehFrameOffset != blobNoEhFrame &&
        (h.ehFrameOffset % 4 != 0 ||
         std::uint64_t{h.ehFrameOffset} + 4 > h.codeSize))
        return fail(BlobError::badEhFrame);

    return std::make_pair(v, BlobError::none);
}

uint256
blobDigest(Slice blob)
{
    sha512_half_hasher h;
    h(blob.data(), blob.size());
    return static_cast<uint256>(h);
}

uint256
patchID(
    std::optional<uint256> const& amendment,
    std::vector<uint256> const& carried,
    std::vector<ImageCommitment> const& images)
{
    sha512_half_hasher h;
    using beast::hash_append;
    hash_append(h, HashPrefix::hotPatch);
    hash_append(h, amendment ? *amendment : uint256{});
    hash_append(h, static_cast<std::uint32_t>(carried.size()));
    for (auto const& a : carried)
        hash_append(h, a);
    hash_append(h, static_cast<std::uint32_t>(images.size()));
    for (auto const& image : images)
    {
        hash_append(h, image.imageID);
        hash_append(h, image.digest);
        hash_append(h, image.size);
    }
    return static_cast<uint256>(h);
}

uint256
patchID(STObject const& proposal)
{
    std::vector<uint256> carried;
    if (proposal.isFieldPresent(sfAmendments))
    {
        auto const& v = proposal.getFieldV256(sfAmendments);
        carried.assign(v.begin(), v.end());
    }
    return patchID(
        proposal[~sfAmendment],
        carried,
        imageCommitments(proposal.getFieldArray(sfHotPatchImages)));
}

std::vector<uint256>
amendmentsOf(STObject const& patch)
{
    std::vector<uint256> ret;
    if (patch.isFieldPresent(sfAmendments))
    {
        auto const& v = patch.getFieldV256(sfAmendments);
        ret.assign(v.begin(), v.end());
    }
    if (patch.isFieldPresent(sfAmendment))
        ret.push_back(patch.getFieldH256(sfAmendment));
    return ret;
}

std::vector<ImageCommitment>
imageCommitments(STArray const& images)
{
    std::vector<ImageCommitment> ret;
    ret.reserve(images.size());
    for (auto const& image : images)
        ret.push_back(ImageCommitment{
            image.getFieldH256(sfImageID),
            image.getFieldH256(sfDigest),
            image.getFieldU32(sfHotPatchSize)});
    return ret;
}

}  // namespace hotpatch
}  // namespace ripple
