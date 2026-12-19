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

#ifndef RIPPLE_PROTOCOL_HOTPATCH_H_INCLUDED
#define RIPPLE_PROTOCOL_HOTPATCH_H_INCLUDED

#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace ripple {

class STArray;
class STObject;

/** featureHotPatch: on-ledger voted hot patches.

    A hot patch replaces functions of a running xahaud. It is identified by a
    PatchID, and carries one blob per *image* it applies to. An image is one
    exact xahaud binary, identified by its ImageID. A blob is prelinked
    machine code for that image only.

    Everything in this header is part of the protocol: the limits, the blob
    wire format and the two identifiers are all checked by transactors.
*/
namespace hotpatch {

/** Bytes of blob stored per ltHOT_PATCH_DATA entry.

    Every HotPatchData transaction carries exactly this many bytes, except
    the one that completes the blob.
*/
std::size_t constexpr dataPageSize = 16384;

/** Largest blob, in ltHOT_PATCH_DATA entries. */
std::size_t constexpr maxDataPages = 32;

/** Largest blob, in bytes. */
std::size_t constexpr maxBlobSize = dataPageSize * maxDataPages;

/** Most images a single patch may carry a blob for. */
std::size_t constexpr maxImages = 4;

/** Most patches that can have a majority, be armed or be active at once.

    These are the patches listed in the ltHOT_PATCHES singleton. Proposals
    that have not reached a majority are not counted.
*/
std::size_t constexpr maxListed = 16;

/** Most PatchIDs a validator may vote for in one validation. */
std::size_t constexpr maxVotes = 8;

/** Ledgers a proposal may exist without reaching a majority.

    After this anyone may remove it. About 48 days of 4 second ledgers.
*/
std::uint32_t constexpr proposalLifetime = 1u << 20;

/** Ledgers between a patch being armed and the earliest it can activate.

    Servers stage and apply the patch's code during this window.
*/
std::uint32_t constexpr armingLedgers = 256;

/** A HotPatchData transaction pays one base fee, plus one for every this
    many bytes it stores. */
std::size_t constexpr feeBytesPerUnit = 4;

/** Longest sfURI on a proposal. */
std::size_t constexpr maxURILength = 256;

//------------------------------------------------------------------------------
//
// Blob wire format. All integers are little endian.
//
//   BlobHeader                       blobHeaderSize bytes:
//     uint8    magic[4]              "XHP1"
//     uint32   flags
//     uint8    imageID[32]
//     uint64   arenaOffset
//     uint32   codeSize, dataSize, bssSize
//     uint32   siteCount, fixupCount
//     uint32   ehFrameOffset
//     uint32   textSize
//     uint32   reserved              zero
//   BlobSite   sites[siteCount]      ascending by siteOffset
//     uint64   siteOffset
//     uint32   funcSize, target
//   uint32     fixups[fixupCount]    ascending
//   uint8      code[codeSize]        instructions first, then constants
//   uint8      data[dataSize]
//
// Offsets inside a blob are *payload relative*. The payload is the blob's
// memory image: code at 0, then data and bss starting at the next 4096 byte
// boundary. The payload is mapped at image base + arenaOffset, code read and
// execute, data and bss read and write.
//
// A blob is prelinked against one image: every reference from its code to
// the image is already resolved, relative to the image base. The only load
// time fixups are 8 byte slots holding an image relative address, to which
// the image base is added.

/** First four bytes of every blob. */
std::uint8_t constexpr blobMagic[4] = {'X', 'H', 'P', '1'};

/** Blob flag: skip the stack check when applying.

    The author asserts that old and new versions of the patched functions
    can run concurrently and call one another.
*/
std::uint32_t constexpr blobImmediate = 0x00000001;

std::uint32_t constexpr blobFlagsMask = blobImmediate;

/** No .eh_frame in this blob. */
std::uint32_t constexpr blobNoEhFrame = 0xFFFFFFFF;

/** Bytes of a patch site: the pad at the entry of a patchable function. */
std::size_t constexpr siteBytes = 5;

/** Alignment of the payload and of its data section. */
std::size_t constexpr payloadAlign = 4096;

std::size_t constexpr maxSites = 4096;
std::size_t constexpr maxFixups = 65536;

/** Largest payload memory image (code, data and bss). */
std::size_t constexpr maxPayloadMem = 16 * 1024 * 1024;

/** No image relative address may exceed this.

    An image, its arena included, spans less than 2 GiB, so that a 32 bit
    displacement reaches from anywhere in it to anywhere else.
*/
std::uint64_t constexpr maxImageSpan = 0x7FFF0000;

std::size_t constexpr blobHeaderSize = 80;
std::size_t constexpr blobSiteSize = 16;
std::size_t constexpr blobFixupSize = 4;

/** Decoded blob header. */
struct BlobHeader
{
    std::uint32_t flags = 0;
    uint256 imageID;
    /** Image relative address the payload is mapped at. */
    std::uint64_t arenaOffset = 0;
    std::uint32_t codeSize = 0;
    std::uint32_t dataSize = 0;
    std::uint32_t bssSize = 0;
    std::uint32_t siteCount = 0;
    std::uint32_t fixupCount = 0;
    /** Payload relative offset of a zero terminated .eh_frame, or
        blobNoEhFrame. */
    std::uint32_t ehFrameOffset = blobNoEhFrame;
    /** Bytes at the start of the code that are instructions. The rest of
        the code is constants, exception tables and unwind information. */
    std::uint32_t textSize = 0;

    /** Payload relative offset of the data section. */
    std::uint64_t
    dataOffset() const noexcept
    {
        return (std::uint64_t{codeSize} + payloadAlign - 1) &
            ~std::uint64_t{payloadAlign - 1};
    }

    /** Bytes of memory the payload occupies. */
    std::uint64_t
    payloadMem() const noexcept
    {
        return dataOffset() + dataSize + bssSize;
    }
};

/** One patched function. */
struct BlobSite
{
    /** Image relative address of the function's pad. */
    std::uint64_t siteOffset = 0;
    /** Bytes from the start of the pad to the end of the function. */
    std::uint32_t funcSize = 0;
    /** Payload relative offset of the replacement function. Less than
        textSize. */
    std::uint32_t target = 0;
};

enum class BlobError {
    none = 0,
    truncated,
    badMagic,
    badFlags,
    badReserved,
    wrongImage,
    badArena,
    badCounts,
    badSize,
    badPayload,
    badSite,
    badFixup,
    badEhFrame,
};

char const*
to_string(BlobError e) noexcept;

/** A blob that has passed checkBlob. Refers to the bytes it was parsed from.
 */
struct BlobView
{
    BlobHeader header;
    /** siteCount entries of blobSiteSize bytes. */
    std::uint8_t const* sites = nullptr;
    /** fixupCount entries of blobFixupSize bytes. */
    std::uint8_t const* fixups = nullptr;
    std::uint8_t const* code = nullptr;
    std::uint8_t const* data = nullptr;

    BlobSite
    site(std::size_t i) const noexcept;

    std::uint32_t
    fixup(std::size_t i) const noexcept;
};

/** Check that `blob` is a well formed blob for image `imageID`.

    This is the whole of what the ledger requires of a blob. It is pure and
    does not depend on the server's own image, so every server reaches the
    same answer. Whether the blob makes sense for the image it names can only
    be decided by a server running that image.

    @return the parsed blob, or the first error found
*/
std::pair<BlobView, BlobError>
checkBlob(Slice blob, uint256 const& imageID) noexcept;

/** The digest that identifies a blob: its SHA512-half. */
uint256
blobDigest(Slice blob);

/** One image a patch carries a blob for, as committed to by its PatchID. */
struct ImageCommitment
{
    uint256 imageID;
    uint256 digest;
    std::uint32_t size = 0;
};

/** Most amendments a patch may carry forward. */
std::size_t constexpr maxCarried = 32;

/** Compute a PatchID.

    The PatchID commits to the amendment the patch enables, if any, to the
    amendments of earlier patches whose code it carries forward, and to the
    exact blob for each image. `carried` must be in ascending order and
    `images` in ascending ImageID order, both with no duplicates.
*/
uint256
patchID(
    std::optional<uint256> const& amendment,
    std::vector<uint256> const& carried,
    std::vector<ImageCommitment> const& images);

/** Compute the PatchID of a HotPatchPropose transaction or an ltHOT_PATCH
    entry. */
uint256
patchID(STObject const& proposal);

/** Every amendment whose code a patch contains: the one it enables and the
    ones it carries forward. */
std::vector<uint256>
amendmentsOf(STObject const& patch);

/** Read the image commitments out of an sfHotPatchImages array. */
std::vector<ImageCommitment>
imageCommitments(STArray const& images);

/** Number of ltHOT_PATCH_DATA entries a blob of `size` bytes occupies. */
inline std::uint32_t
dataPages(std::uint32_t size) noexcept
{
    return static_cast<std::uint32_t>(
        (std::uint64_t{size} + dataPageSize - 1) / dataPageSize);
}

}  // namespace hotpatch
}  // namespace ripple

#endif
