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

#include <test/jtx.h>
#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/tx/apply.h>
#include <xrpld/app/tx/detail/HotPatch.h>
#include <xrpld/ledger/OpenView.h>
#include <xrpl/basics/strHex.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/HotPatch.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/jss.h>

namespace ripple {
namespace test {

// The live patching itself is tested by bin/hotpatch/selftest, which needs
// a binary linked with the hot patch layout. Everything here is the part
// every build shares: the blob format, the PatchID, the two transactions
// and the pseudo-transaction that moves a patch from proposed to active.
struct HotPatch_test : public beast::unit_test::suite
{
    static void
    put32(Blob& b, std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }

    static void
    put64(Blob& b, std::uint64_t v)
    {
        put32(b, static_cast<std::uint32_t>(v));
        put32(b, static_cast<std::uint32_t>(v >> 32));
    }

    // A well formed blob: one site, one fixup, 16 bytes of code of which 8
    // are instructions, and `dataBytes` of data.
    static Blob
    makeBlob(
        uint256 const& imageID,
        std::uint32_t dataBytes,
        std::uint64_t arena = 0x10000000)
    {
        Blob b(std::begin(hotpatch::blobMagic), std::end(hotpatch::blobMagic));
        put32(b, 0);  // flags
        b.insert(b.end(), imageID.begin(), imageID.end());
        put64(b, arena);
        put32(b, 16);  // code
        put32(b, dataBytes);
        put32(b, 32);  // bss
        put32(b, 1);   // sites
        put32(b, 1);   // fixups
        put32(b, hotpatch::blobNoEhFrame);
        put32(b, 8);  // text
        put32(b, 0);  // reserved
        // the site
        put64(b, 0x04000100);
        put32(b, 64);
        put32(b, 0);
        // the fixup
        put32(b, 8);
        b.insert(b.end(), 16, 0xC3);
        b.insert(b.end(), dataBytes, 0xAB);
        return b;
    }

    static void
    poke32(Blob& b, std::size_t at, std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            b[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
    }

    static Json::Value
    image(uint256 const& imageID, Blob const& blob)
    {
        Json::Value inner;
        inner[sfImageID.jsonName] = to_string(imageID);
        inner[sfDigest.jsonName] =
            to_string(hotpatch::blobDigest(makeSlice(blob)));
        inner[sfHotPatchSize.jsonName] = static_cast<Json::UInt>(blob.size());
        Json::Value outer;
        outer[sfHotPatchImage.jsonName] = inner;
        return outer;
    }

    static Json::Value
    propose(jtx::Account const& account, Json::Value const& images)
    {
        Json::Value jv;
        jv[jss::TransactionType] = jss::HotPatchPropose;
        jv[jss::Account] = account.human();
        jv[sfHotPatchImages.jsonName] = images;
        return jv;
    }

    static Json::Value
    withdraw(jtx::Account const& account, uint256 const& id)
    {
        Json::Value jv;
        jv[jss::TransactionType] = jss::HotPatchPropose;
        jv[jss::Account] = account.human();
        jv[jss::Flags] = tfHotPatchWithdraw;
        jv[sfHotPatchID.jsonName] = to_string(id);
        return jv;
    }

    static Json::Value
    data(
        jtx::Account const& account,
        uint256 const& id,
        uint256 const& imageID,
        Blob const& blob,
        std::size_t from,
        std::size_t count)
    {
        Json::Value jv;
        jv[jss::TransactionType] = jss::HotPatchData;
        jv[jss::Account] = account.human();
        jv[sfHotPatchID.jsonName] = to_string(id);
        jv[sfImageID.jsonName] = to_string(imageID);
        jv[sfBlob.jsonName] = strHex(Slice(blob.data() + from, count));
        return jv;
    }

    static uint256
    idOf(
        std::optional<uint256> const& amendment,
        uint256 const& imageID,
        Blob const& blob)
    {
        return hotpatch::patchID(
            amendment,
            {},
            {{imageID,
              hotpatch::blobDigest(makeSlice(blob)),
              static_cast<std::uint32_t>(blob.size())}});
    }

    void
    testBlobFormat()
    {
        testcase("blob format");
        using namespace hotpatch;

        uint256 const imageID{0xABCDu};
        auto const good = makeBlob(imageID, 100);

        auto check = [&](Blob const& b) {
            return checkBlob(makeSlice(b), imageID).second;
        };

        {
            auto const [view, error] = checkBlob(makeSlice(good), imageID);
            BEAST_EXPECT(error == BlobError::none);
            BEAST_EXPECT(view.header.codeSize == 16);
            BEAST_EXPECT(view.header.textSize == 8);
            BEAST_EXPECT(view.header.dataSize == 100);
            BEAST_EXPECT(view.header.dataOffset() == 4096);
            BEAST_EXPECT(view.header.payloadMem() == 4096 + 100 + 32);
            BEAST_EXPECT(view.site(0).siteOffset == 0x04000100);
            BEAST_EXPECT(view.site(0).funcSize == 64);
            BEAST_EXPECT(view.fixup(0) == 8);
        }

        BEAST_EXPECT(
            checkBlob(makeSlice(good), uint256{1u}).second ==
            BlobError::wrongImage);

        {
            Blob b(good.begin(), good.begin() + 40);
            BEAST_EXPECT(check(b) == BlobError::truncated);
        }
        {
            auto b = good;
            b[0] = 'Y';
            BEAST_EXPECT(check(b) == BlobError::badMagic);
        }
        {
            auto b = good;
            poke32(b, 4, 0x80);
            BEAST_EXPECT(check(b) == BlobError::badFlags);
        }
        {
            auto b = good;
            poke32(b, 76, 1);
            BEAST_EXPECT(check(b) == BlobError::badReserved);
        }
        {
            // not page aligned
            auto b = good;
            poke32(b, 40, 0x10000001);
            BEAST_EXPECT(check(b) == BlobError::badArena);
        }
        {
            // beyond the image span
            auto b = makeBlob(imageID, 100, 0x7FFF0000);
            BEAST_EXPECT(check(b) == BlobError::badArena);
        }
        {
            auto b = good;
            b.push_back(0);
            BEAST_EXPECT(check(b) == BlobError::badSize);
        }
        {
            // text longer than code
            auto b = good;
            poke32(b, 72, 17);
            BEAST_EXPECT(check(b) == BlobError::badPayload);
        }
        {
            // a site that jumps past the instructions
            auto b = good;
            poke32(b, blobHeaderSize + 12, 8);
            BEAST_EXPECT(check(b) == BlobError::badSite);
        }
        {
            // a function shorter than its own pad
            auto b = good;
            poke32(b, blobHeaderSize + 8, 4);
            BEAST_EXPECT(check(b) == BlobError::badSite);
        }
        {
            // a fixup hanging off the end of the code
            auto b = good;
            poke32(b, blobHeaderSize + blobSiteSize, 12);
            BEAST_EXPECT(check(b) == BlobError::badFixup);
        }
        {
            // a fixup in the gap between code and data
            auto b = good;
            poke32(b, blobHeaderSize + blobSiteSize, 2048);
            BEAST_EXPECT(check(b) == BlobError::badFixup);
        }
        {
            // a fixup in the data is fine
            auto b = good;
            poke32(b, blobHeaderSize + blobSiteSize, 4096 + 8);
            BEAST_EXPECT(check(b) == BlobError::none);
        }
        {
            auto b = good;
            poke32(b, 68, 14);
            BEAST_EXPECT(check(b) == BlobError::badEhFrame);
        }
    }

    void
    testPatchID()
    {
        testcase("patch id");
        using namespace hotpatch;

        uint256 const a{1u}, b{2u}, c{3u};
        std::vector<ImageCommitment> const images{{a, b, 100}};

        auto const id = patchID(std::nullopt, {}, images);
        BEAST_EXPECT(id == patchID(std::nullopt, {}, images));
        BEAST_EXPECT(id != patchID(c, {}, images));
        BEAST_EXPECT(id != patchID(std::nullopt, {c}, images));
        BEAST_EXPECT(
            patchID(c, {}, images) != patchID(std::nullopt, {c}, images));
        BEAST_EXPECT(id != patchID(std::nullopt, {}, {{a, b, 101}}));
        BEAST_EXPECT(id != patchID(std::nullopt, {}, {{a, c, 100}}));
        BEAST_EXPECT(id != patchID(std::nullopt, {}, {{c, b, 100}}));
        BEAST_EXPECT(
            id != patchID(std::nullopt, {}, {{a, b, 100}, {c, b, 100}}));

        BEAST_EXPECT(dataPages(1) == 1);
        BEAST_EXPECT(dataPages(dataPageSize) == 1);
        BEAST_EXPECT(dataPages(dataPageSize + 1) == 2);
    }

    void
    testPropose(FeatureBitset features)
    {
        testcase("propose and withdraw");
        using namespace jtx;

        auto const alice = Account("alice");
        auto const bob = Account("bob");
        uint256 const imageA{0xA1u};
        uint256 const imageB{0xB2u};
        auto const blobA = makeBlob(imageA, 100);
        auto const blobB = makeBlob(imageB, 200);

        {
            Env env{*this, features - featureHotPatch};
            env.fund(XRP(10000), alice);
            env.close();

            Json::Value images(Json::arrayValue);
            images.append(image(imageA, blobA));
            env(propose(alice, images), fee(XRP(100)), ter(temDISABLED));
        }

        Env env{*this, features};
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const reserve = env.current()->fees().increment;

        Json::Value images(Json::arrayValue);
        images.append(image(imageA, blobA));
        images.append(image(imageB, blobB));

        // costs an owner reserve
        env(propose(alice, images), ter(telINSUF_FEE_P));

        {
            // images out of order
            Json::Value bad(Json::arrayValue);
            bad.append(image(imageB, blobB));
            bad.append(image(imageA, blobA));
            env(propose(alice, bad), fee(reserve), ter(temMALFORMED));
        }
        {
            // no images
            env(propose(alice, Json::Value(Json::arrayValue)),
                fee(reserve),
                ter(temMALFORMED));
        }
        {
            // a blob too small to hold a header
            Json::Value bad(Json::arrayValue);
            bad.append(image(imageA, blobA));
            bad[0u][sfHotPatchImage.jsonName][sfHotPatchSize.jsonName] = 10;
            env(propose(alice, bad), fee(reserve), ter(temMALFORMED));
        }
        {
            // a stated PatchID that is not the proposal's
            auto jv = propose(alice, images);
            jv[sfHotPatchID.jsonName] = to_string(uint256{7u});
            env(jv, fee(reserve), ter(temMALFORMED));
        }

        auto const id = hotpatch::patchID(
            std::nullopt,
            {},
            {{imageA,
              hotpatch::blobDigest(makeSlice(blobA)),
              static_cast<std::uint32_t>(blobA.size())},
             {imageB,
              hotpatch::blobDigest(makeSlice(blobB)),
              static_cast<std::uint32_t>(blobB.size())}});

        env(propose(alice, images), fee(reserve));
        env.close();

        {
            auto const sle = env.le(keylet::hotPatch(id));
            BEAST_EXPECT(sle);
            if (sle)
            {
                BEAST_EXPECT(sle->getFieldH256(sfHotPatchID) == id);
                BEAST_EXPECT(sle->getAccountID(sfOwner) == alice.id());
                BEAST_EXPECT(!hotpatch::isComplete(*sle));
                BEAST_EXPECT(hotpatch::findImage(*sle, imageB) != nullptr);
                BEAST_EXPECT(hotpatch::findImage(*sle, uint256{9u}) == nullptr);
            }
        }

        env(propose(alice, images), fee(reserve), ter(tecDUPLICATE));

        // only the proposer can withdraw a fresh proposal
        env(withdraw(bob, id), ter(tecNO_PERMISSION));
        env(withdraw(alice, uint256{7u}), ter(tecNO_ENTRY));

        // a page is stored, then the withdrawal takes it away too
        env(data(alice, id, imageA, blobA, 0, blobA.size()), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(env.le(keylet::hotPatchPage(id, imageA, 0)));

        env(withdraw(alice, id));
        env.close();
        BEAST_EXPECT(!env.le(keylet::hotPatch(id)));
        BEAST_EXPECT(!env.le(keylet::hotPatchPage(id, imageA, 0)));
    }

    void
    testData(FeatureBitset features)
    {
        testcase("data");
        using namespace jtx;

        auto const alice = Account("alice");
        auto const bob = Account("bob");
        uint256 const imageA{0xA1u};

        Env env{*this, features};
        env.fund(XRP(10000), alice, bob);
        env.close();

        auto const reserve = env.current()->fees().increment;

        // two pages
        auto const blob = makeBlob(imageA, 20000);
        auto const page = hotpatch::dataPageSize;
        BEAST_EXPECT(blob.size() > page && blob.size() < 2 * page);
        auto const id = idOf(std::nullopt, imageA, blob);

        Json::Value images(Json::arrayValue);
        images.append(image(imageA, blob));
        env(propose(alice, images), fee(reserve));
        env.close();

        auto stored = [&] {
            auto const sle = env.le(keylet::hotPatch(id));
            auto const entry =
                sle ? hotpatch::findImage(*sle, imageA) : nullptr;
            return entry ? entry->getFieldU32(sfHotPatchStored) : 0xFFFFFFFFu;
        };

        // the fee grows with the bytes stored
        env(data(alice, id, imageA, blob, 0, page), ter(telINSUF_FEE_P));

        env(data(bob, id, imageA, blob, 0, page),
            fee(XRP(1)),
            ter(tecNO_PERMISSION));
        env(data(alice, uint256{7u}, imageA, blob, 0, page),
            fee(XRP(1)),
            ter(tecNO_ENTRY));
        env(data(alice, id, uint256{9u}, blob, 0, page),
            fee(XRP(1)),
            ter(tecNO_ENTRY));

        // every page but the last is full
        env(data(alice, id, imageA, blob, 0, 1000),
            fee(XRP(1)),
            ter(tecBAD_HOT_PATCH));
        BEAST_EXPECT(stored() == 0);

        env(data(alice, id, imageA, blob, 0, page), fee(XRP(1)));
        env.close();
        BEAST_EXPECT(stored() == page);

        // the last page must make the blob match its digest
        {
            auto wrong = blob;
            wrong.back() ^= 1;
            env(data(alice, id, imageA, wrong, page, blob.size() - page),
                fee(XRP(1)),
                ter(tecBAD_HOT_PATCH));
            env.close();
            BEAST_EXPECT(stored() == page);
        }

        env(data(alice, id, imageA, blob, page, blob.size() - page),
            fee(XRP(1)));
        env.close();
        BEAST_EXPECT(stored() == blob.size());

        {
            auto const sle = env.le(keylet::hotPatch(id));
            BEAST_EXPECT(sle && hotpatch::isComplete(*sle));
            if (sle)
            {
                auto const read = hotpatch::readBlob(
                    *env.closed(), *sle, *hotpatch::findImage(*sle, imageA));
                BEAST_EXPECT(read && *read == blob);
            }
        }

        env(data(alice, id, imageA, blob, 0, page),
            fee(XRP(1)),
            ter(tecDUPLICATE));

        // starting over
        {
            auto jv = data(alice, id, imageA, blob, 0, page);
            jv[jss::Flags] = tfHotPatchRestart;
            env(jv, fee(XRP(1)));
            env.close();
            BEAST_EXPECT(stored() == page);
        }

        // A blob that matches its digest but is not well formed never
        // becomes complete.
        {
            auto bad = makeBlob(imageA, 50);
            bad[0] = 'Y';
            auto const badID = idOf(std::nullopt, imageA, bad);
            Json::Value badImages(Json::arrayValue);
            badImages.append(image(imageA, bad));
            env(propose(alice, badImages), fee(reserve));
            env.close();
            env(data(alice, badID, imageA, bad, 0, bad.size()),
                fee(XRP(1)),
                ter(tecBAD_HOT_PATCH));
        }
    }

    static STTx
    enableTx(uint256 const& id, std::uint32_t flags, std::uint32_t seq)
    {
        return STTx(ttHOT_PATCH_ENABLE, [&](auto& obj) {
            obj.setAccountID(sfAccount, AccountID());
            obj.setFieldH256(sfHotPatchID, id);
            obj.setFieldU32(sfLedgerSequence, seq);
            obj.setFieldU32(sfFlags, flags);
        });
    }

    static TER
    applyPseudo(
        jtx::Env& env,
        std::shared_ptr<Ledger> const& ledger,
        uint256 const& id,
        std::uint32_t flags)
    {
        OpenView accum(&*ledger);
        auto const result = apply(
            env.app(),
            accum,
            enableTx(id, flags, ledger->seq()),
            tapNONE,
            env.journal);
        if (result.applied)
            accum.apply(*ledger);
        return result.ter;
    }

    void
    testLifecycle(FeatureBitset features)
    {
        testcase("majority, arm, activate");
        using namespace jtx;

        auto const alice = Account("alice");
        uint256 const imageA{0xA1u};

        // The amendment the first patch enables: one this build supports,
        // left out of the ledger, so that enabling it blocks nothing.
        auto const amendment = featureCron;

        Env env{*this, features - amendment};
        env.fund(XRP(10000), alice);
        env.close();

        auto const reserve = env.current()->fees().increment;

        auto const blob1 = makeBlob(imageA, 100, 0x10000000);
        auto const id1 = idOf(amendment, imageA, blob1);
        {
            Json::Value images(Json::arrayValue);
            images.append(image(imageA, blob1));
            auto jv = propose(alice, images);
            jv[sfAmendment.jsonName] = to_string(amendment);
            env(jv, fee(reserve));
            env.close();
        }

        // A second patch for the same image that does not carry the first
        // one's amendment forward, and a third that does.
        auto const blob2 = makeBlob(imageA, 100, 0x10010000);
        auto const id2 = idOf(std::nullopt, imageA, blob2);
        auto const blob3 = makeBlob(imageA, 101, 0x10020000);
        auto const id3 = hotpatch::patchID(
            std::nullopt,
            {amendment},
            {{imageA,
              hotpatch::blobDigest(makeSlice(blob3)),
              static_cast<std::uint32_t>(blob3.size())}});
        {
            Json::Value images(Json::arrayValue);
            images.append(image(imageA, blob2));
            env(propose(alice, images), fee(reserve));
            env(data(alice, id2, imageA, blob2, 0, blob2.size()), fee(XRP(1)));

            Json::Value images3(Json::arrayValue);
            images3.append(image(imageA, blob3));
            auto jv = propose(alice, images3);
            jv[sfAmendments.jsonName] = Json::arrayValue;
            jv[sfAmendments.jsonName].append(to_string(amendment));
            env(jv, fee(reserve));
            env(data(alice, id3, imageA, blob3, 0, blob3.size()), fee(XRP(1)));
            env.close();
        }

        auto next = [&](std::shared_ptr<Ledger> const& l) {
            return std::make_shared<Ledger>(
                *l, env.app().timeKeeper().closeTime());
        };
        auto ledger = next(std::make_shared<Ledger>(
            *env.app().getLedgerMaster().getClosedLedger(),
            env.app().timeKeeper().closeTime()));

        auto state = [&](uint256 const& id) -> std::string {
            auto const sle = ledger->read(keylet::hotPatch(id));
            if (!sle)
                return "gone";
            if (sle->isFlag(lsfHotPatchActive))
                return "active";
            if (sle->isFlag(lsfHotPatchArmed))
                return "armed";
            return sle->isFieldPresent(sfCloseTime) ? "majority" : "proposed";
        };
        auto enabled = [&] {
            auto const sle = ledger->read(keylet::amendments());
            if (!sle)
                return false;
            auto const& v = sle->getFieldV256(sfAmendments);
            return std::find(v.begin(), v.end(), amendment) != v.end();
        };

        // exactly one action
        BEAST_EXPECT(applyPseudo(env, ledger, id1, 0) == temINVALID_FLAG);
        BEAST_EXPECT(
            applyPseudo(
                env,
                ledger,
                id1,
                std::uint32_t{tfGotMajority} | std::uint32_t{tfHotPatchArm}) ==
            temINVALID_FLAG);
        BEAST_EXPECT(
            applyPseudo(env, ledger, uint256{7u}, tfGotMajority) == tefFAILURE);

        // nothing but a majority can be gained from proposed
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfLostMajority) == tefALREADY);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchArm) == tefFAILURE);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchActivate) == tefFAILURE);

        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfGotMajority) == tesSUCCESS);
        BEAST_EXPECT(state(id1) == "majority");
        BEAST_EXPECT(hotpatch::listedPatches(*ledger).size() == 1);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfGotMajority) == tefALREADY);

        // and lost again
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfLostMajority) == tesSUCCESS);
        BEAST_EXPECT(state(id1) == "proposed");
        BEAST_EXPECT(!ledger->exists(keylet::hotPatches()));

        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfGotMajority) == tesSUCCESS);

        // cannot be armed while its blob is not on the ledger
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchArm) == tefFAILURE);
        {
            // reveal it
            OpenView accum(&*ledger);
            auto const sle =
                std::make_shared<SLE>(*ledger->read(keylet::hotPatch(id1)));
            STArray images = sle->getFieldArray(sfHotPatchImages);
            images[0].setFieldU32(sfHotPatchStored, blob1.size());
            sle->setFieldArray(sfHotPatchImages, images);
            accum.rawReplace(sle);
            auto const pageSLE =
                std::make_shared<SLE>(keylet::hotPatchPage(id1, imageA, 0));
            pageSLE->setFieldVL(sfBlob, blob1);
            accum.rawInsert(pageSLE);
            accum.apply(*ledger);
        }

        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchArm) == tesSUCCESS);
        BEAST_EXPECT(state(id1) == "armed");
        auto const armedAt = ledger->seq();
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchArm) == tefALREADY);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfLostMajority) == tefALREADY);

        // the patch for the image is known as soon as it is armed
        {
            auto const sle = hotpatch::patchFor(*ledger, imageA, true);
            BEAST_EXPECT(sle && sle->getFieldH256(sfHotPatchID) == id1);
            BEAST_EXPECT(!hotpatch::patchFor(*ledger, imageA, false));
        }

        // not before the arming window has passed
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchActivate) == tefFAILURE);
        while (ledger->seq() < armedAt + hotpatch::armingLedgers - 1)
            ledger = next(ledger);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchActivate) == tefFAILURE);
        BEAST_EXPECT(!enabled());

        ledger = next(ledger);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchActivate) == tesSUCCESS);
        BEAST_EXPECT(state(id1) == "active");
        BEAST_EXPECT(enabled());
        BEAST_EXPECT(
            applyPseudo(env, ledger, id1, tfHotPatchActivate) == tefALREADY);

        // A patch that would drop the amendment cannot be armed.
        BEAST_EXPECT(
            applyPseudo(env, ledger, id2, tfGotMajority) == tesSUCCESS);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id2, tfHotPatchArm) == tefFAILURE);
        BEAST_EXPECT(state(id2) == "majority");

        // One that carries it forward can, and when it activates the patch
        // it replaces is erased, pages and all.
        BEAST_EXPECT(
            applyPseudo(env, ledger, id3, tfGotMajority) == tesSUCCESS);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id3, tfHotPatchArm) == tesSUCCESS);
        for (std::uint32_t i = 0; i < hotpatch::armingLedgers; ++i)
            ledger = next(ledger);
        BEAST_EXPECT(
            applyPseudo(env, ledger, id3, tfHotPatchActivate) == tesSUCCESS);
        BEAST_EXPECT(state(id3) == "active");
        BEAST_EXPECT(state(id1) == "gone");
        BEAST_EXPECT(!ledger->exists(keylet::hotPatchPage(id1, imageA, 0)));
        BEAST_EXPECT(enabled());
        {
            auto const sle = hotpatch::patchFor(*ledger, imageA, false);
            BEAST_EXPECT(sle && sle->getFieldH256(sfHotPatchID) == id3);
            auto const listed = hotpatch::listedPatches(*ledger);
            BEAST_EXPECT(listed.size() == 2);
        }
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testPropose(features);
        testData(features);
        testLifecycle(features);
    }

public:
    void
    run() override
    {
        using namespace test::jtx;
        testBlobFormat();
        testPatchID();
        testWithFeats(supported_amendments());
    }
};

BEAST_DEFINE_TESTSUITE(HotPatch, app, ripple);

}  // namespace test
}  // namespace ripple
