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

#include <test/shamap/common.h>
#include <test/unit_test/SuiteJournal.h>
#include <xrpld/nodestore/NodeObject.h>
#include <xrpld/shamap/SHAMap.h>
#include <xrpld/shamap/SHAMapInnerNode.h>
#include <xrpld/shamap/SHAMapTreeNode.h>
#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Buffer.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/protocol/Serializer.h>

#include <algorithm>
#include <optional>
#include <vector>

namespace ripple {
namespace tests {

#ifndef __INTELLISENSE__
static_assert(std::is_nothrow_destructible<SHAMap>{}, "");
static_assert(!std::is_default_constructible<SHAMap>{}, "");
static_assert(!std::is_copy_constructible<SHAMap>{}, "");
static_assert(!std::is_copy_assignable<SHAMap>{}, "");
static_assert(!std::is_move_constructible<SHAMap>{}, "");
static_assert(!std::is_move_assignable<SHAMap>{}, "");

static_assert(std::is_nothrow_destructible<SHAMap::const_iterator>{}, "");
static_assert(std::is_copy_constructible<SHAMap::const_iterator>{}, "");
static_assert(std::is_copy_assignable<SHAMap::const_iterator>{}, "");
static_assert(std::is_move_constructible<SHAMap::const_iterator>{}, "");
static_assert(std::is_move_assignable<SHAMap::const_iterator>{}, "");

static_assert(std::is_nothrow_destructible<SHAMapItem>{}, "");
static_assert(!std::is_default_constructible<SHAMapItem>{}, "");
static_assert(!std::is_copy_constructible<SHAMapItem>{}, "");

static_assert(std::is_nothrow_destructible<SHAMapNodeID>{}, "");
static_assert(std::is_default_constructible<SHAMapNodeID>{}, "");
static_assert(std::is_copy_constructible<SHAMapNodeID>{}, "");
static_assert(std::is_copy_assignable<SHAMapNodeID>{}, "");
static_assert(std::is_move_constructible<SHAMapNodeID>{}, "");
static_assert(std::is_move_assignable<SHAMapNodeID>{}, "");

static_assert(std::is_nothrow_destructible<SHAMapHash>{}, "");
static_assert(std::is_default_constructible<SHAMapHash>{}, "");
static_assert(std::is_copy_constructible<SHAMapHash>{}, "");
static_assert(std::is_copy_assignable<SHAMapHash>{}, "");
static_assert(std::is_move_constructible<SHAMapHash>{}, "");
static_assert(std::is_move_assignable<SHAMapHash>{}, "");

static_assert(std::is_nothrow_destructible<SHAMapTreeNode>{}, "");
static_assert(!std::is_default_constructible<SHAMapTreeNode>{}, "");
static_assert(!std::is_copy_constructible<SHAMapTreeNode>{}, "");
static_assert(!std::is_copy_assignable<SHAMapTreeNode>{}, "");
static_assert(!std::is_move_constructible<SHAMapTreeNode>{}, "");
static_assert(!std::is_move_assignable<SHAMapTreeNode>{}, "");

static_assert(std::is_nothrow_destructible<SHAMapInnerNode>{}, "");
static_assert(!std::is_default_constructible<SHAMapInnerNode>{}, "");
static_assert(!std::is_copy_constructible<SHAMapInnerNode>{}, "");
static_assert(!std::is_copy_assignable<SHAMapInnerNode>{}, "");
static_assert(!std::is_move_constructible<SHAMapInnerNode>{}, "");
static_assert(!std::is_move_assignable<SHAMapInnerNode>{}, "");

static_assert(std::is_nothrow_destructible<SHAMapLeafNode>{}, "");
static_assert(!std::is_default_constructible<SHAMapLeafNode>{}, "");
static_assert(!std::is_copy_constructible<SHAMapLeafNode>{}, "");
static_assert(!std::is_copy_assignable<SHAMapLeafNode>{}, "");
static_assert(!std::is_move_constructible<SHAMapLeafNode>{}, "");
static_assert(!std::is_move_assignable<SHAMapLeafNode>{}, "");
#endif

inline bool
operator==(SHAMapItem const& a, SHAMapItem const& b)
{
    return a.key() == b.key();
}
inline bool
operator!=(SHAMapItem const& a, SHAMapItem const& b)
{
    return a.key() != b.key();
}
inline bool
operator==(SHAMapItem const& a, uint256 const& b)
{
    return a.key() == b;
}
inline bool
operator!=(SHAMapItem const& a, uint256 const& b)
{
    return a.key() != b;
}

class SHAMap_test : public beast::unit_test::suite
{
public:
    static Buffer
    IntToVUC(int v)
    {
        Buffer vuc(32);
        std::fill_n(vuc.data(), vuc.size(), static_cast<std::uint8_t>(v));
        return vuc;
    }

    void
    run() override
    {
        using namespace beast::severities;
        test::SuiteJournal journal("SHAMap_test", *this);

        run(true, journal);
        run(false, journal);
        testCanonicalizeMergesInnerChildren(journal);
        testCanonicalizeSharesDuplicateContent(journal);
        testGetLinkedNode(journal);
        testUpsertAndFlushToSink(journal);
        testLargeLeavesNotKeptAttached(journal);
    }

    static Blob
    filled(std::size_t size, std::uint8_t v)
    {
        return Blob(size, v);
    }

    void
    testLargeLeavesNotKeptAttached(beast::Journal const& journal)
    {
        testcase("large leaves are not kept attached once stored");

        using namespace std::string_literals;
        constexpr uint256 h1(
            "092891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");
        constexpr uint256 h2(
            "436ccbac3347baa1f1e53baeef1f43334da88f1f6d70d963b833afd6dfa289fe");
        constexpr uint256 h3(
            "b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e5a772c6ca8");
        constexpr uint256 h4(
            "c92891fe4ef6cee585fdc6fda2e09eb4d386363158ec3321b8123e5a772c6ca8");
        constexpr uint256 h5(
            "c12891fe4ef6cee585fdc6fda2e09eb4d386363158ec3321b8123e5a772c6ca8");
        auto const big = SHAMap::residentLeafBytes + 1;
        auto const nm = SHAMapNodeType::tnACCOUNT_STATE;

        auto fill = [&](SHAMap& m) {
            BEAST_EXPECT(m.addItem(nm, make_shamapitem(h1, IntToVUC(1))));
            BEAST_EXPECT(m.addItem(nm, make_shamapitem(h2, IntToVUC(2))));
            auto const b3 = filled(big, 3);
            auto const b4 = filled(SHAMap::residentLeafBytes, 4);
            auto const b5 = filled(46665, 5);
            BEAST_EXPECT(m.addItem(nm, make_shamapitem(h3, makeSlice(b3))));
            BEAST_EXPECT(m.addItem(nm, make_shamapitem(h4, makeSlice(b4))));
            BEAST_EXPECT(m.addItem(nm, make_shamapitem(h5, makeSlice(b5))));
        };

        tests::TestNodeFamily f(journal);
        SHAMap map{SHAMapType::STATE, f};
        fill(map);

        tests::TestNodeFamily rf(journal);
        SHAMap ref{SHAMapType::STATE, rf};
        ref.setUnbacked();
        fill(ref);

        // The root before flushing still holds all its children.
        BEAST_EXPECT(map.getLinkedNode(SHAMapNodeID{}.getChildNodeID(0xb)));

        BEAST_EXPECT(map.flushDirty(hotACCOUNT_NODE) > 0);
        map.invariants();
        BEAST_EXPECT(map.getHash() == ref.getHash());

        auto const root = SHAMapNodeID{};
        auto linked = [&](SHAMap const& m, uint256 const& key) {
            // Depth of h1..h3: one below the root. h4, h5 share 'c' and sit
            // under an inner node at depth 1.
            auto id = root.getChildNodeID(selectBranch(root, key));
            if (key == h4 || key == h5)
                id = id.getChildNodeID(selectBranch(id, key));
            return m.getLinkedNode(id) != nullptr;
        };
        BEAST_EXPECT(linked(map, h1));
        BEAST_EXPECT(linked(map, h2));
        BEAST_EXPECT(!linked(map, h3));  // larger than residentLeafBytes
        BEAST_EXPECT(linked(map, h4));   // exactly residentLeafBytes
        BEAST_EXPECT(!linked(map, h5));

        // Reads still find them, with the right bytes, and leave them
        // detached; and still after the caches are emptied (node store).
        for (int pass = 0; pass < 2; ++pass)
        {
            if (pass == 1)
                f.reset();
            auto const i3 = map.peekItem(h3);
            auto const i5 = map.peekItem(h5);
            BEAST_EXPECT(i3 && i3->size() == big && i3->slice()[0] == 3);
            BEAST_EXPECT(i5 && i5->size() == 46665 && i5->slice()[46664] == 5);
            SHAMapHash hash;
            BEAST_EXPECT(map.peekItem(h5, hash) && hash.isNonZero());
            BEAST_EXPECT(map.hasItem(h3));
            BEAST_EXPECT(!linked(map, h3));
            BEAST_EXPECT(!linked(map, h5));
            int n = 0;
            for (auto const& item : map)
            {
                (void)item;
                ++n;
            }
            BEAST_EXPECT(n == 5);
            BEAST_EXPECT(!linked(map, h3));
        }

        // An immutable copy and a mutable copy of it: change, delete and
        // add large items, and the hashes still agree with the reference.
        auto imm = map.snapShot(false);
        auto mut = imm->snapShot(true);
        auto ref2 = ref.snapShot(true);
        for (auto* m : {mut.get(), ref2.get()})
        {
            auto const b3 = filled(big + 7, 9);
            BEAST_EXPECT(
                m->updateGiveItem(nm, make_shamapitem(h3, makeSlice(b3))));
            BEAST_EXPECT(m->delItem(h5));
            BEAST_EXPECT(m->delItem(h1));
        }
        // Flush before getHash(): getHash() unshares the map and flushDirty
        // then has nothing to write.
        BEAST_EXPECT(mut->flushDirty(hotACCOUNT_NODE) > 0);
        mut->invariants();
        BEAST_EXPECT(mut->getHash() == ref2->getHash());
        BEAST_EXPECT(!linked(*mut, h3));
        BEAST_EXPECT(imm->getHash() == ref.getHash());
        f.reset();
        auto const i3 = mut->peekItem(h3);
        BEAST_EXPECT(i3 && i3->size() == big + 7 && i3->slice()[0] == 9);
        BEAST_EXPECT(!mut->hasItem(h5) && !mut->hasItem(h1));
        BEAST_EXPECT(imm->peekItem(h5) && imm->peekItem(h1));

        // An unbacked map keeps everything attached.
        BEAST_EXPECT(ref.flushDirty(hotACCOUNT_NODE) >= 0);
        BEAST_EXPECT(linked(ref, h3) && linked(ref, h5));

        // So does a backed map over [node_db] type=rwdb (null backend),
        // through flush, a snapshot and a changed copy.
        {
            tests::TestNodeFamily nf(journal);
            nf.setNullBackend(true);
            SHAMap rw{SHAMapType::STATE, nf};
            fill(rw);
            BEAST_EXPECT(rw.flushDirty(hotACCOUNT_NODE) > 0);
            rw.invariants();
            BEAST_EXPECT(rw.getHash() == ref.getHash());
            BEAST_EXPECT(linked(rw, h3) && linked(rw, h5));
            auto rwMut = rw.snapShot(false)->snapShot(true);
            auto const b3 = filled(big + 7, 9);
            BEAST_EXPECT(
                rwMut->updateGiveItem(nm, make_shamapitem(h3, makeSlice(b3))));
            BEAST_EXPECT(rwMut->flushDirty(hotACCOUNT_NODE) > 0);
            BEAST_EXPECT(linked(*rwMut, h3) && linked(*rwMut, h5));
            nf.reset();
            BEAST_EXPECT(linked(rw, h3) && linked(rw, h5));
            auto const i5 = rw.peekItem(h5);
            BEAST_EXPECT(i5 && i5->size() == 46665);
        }
    }

    void
    testCanonicalizeSharesDuplicateContent(beast::Journal const& journal)
    {
        testcase("canonicalize shares nodes of identical maps");

        tests::TestNodeFamily f(journal);
        SHAMap a{SHAMapType::FREE, f};
        SHAMap b{SHAMapType::FREE, f};

        constexpr uint256 h1(
            "092891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");
        constexpr uint256 h2(
            "436ccbac3347baa1f1e53baeef1f43334da88f1f6d70d963b833afd6dfa289fe");
        for (auto* map : {&a, &b})
        {
            BEAST_EXPECT(map->addItem(
                SHAMapNodeType::tnTRANSACTION_NM,
                make_shamapitem(h1, IntToVUC(1))));
            BEAST_EXPECT(map->addItem(
                SHAMapNodeType::tnTRANSACTION_NM,
                make_shamapitem(h2, IntToVUC(2))));
        }

        // Do not call getHash() first: it unshares the map and flushDirty
        // then has nothing to write.
        auto const harvestedBefore = SHAMap::canonicalInnerBranchesHarvested();
        a.flushDirty(hotTRANSACTION_NODE);
        b.flushDirty(hotTRANSACTION_NODE);

        // b's root and leaves were canonicalized onto a's. a's root was
        // already fully linked, so there was nothing to harvest, and the
        // leaf duplicates take the non-inner early return.
        auto const rootA = a.getLinkedNode(SHAMapNodeID{});
        auto const rootB = b.getLinkedNode(SHAMapNodeID{});
        if (!BEAST_EXPECT(rootA && rootB && rootA->isInner()))
            return;
        BEAST_EXPECT(rootA.get() == rootB.get());
        BEAST_EXPECT(
            SHAMap::canonicalInnerBranchesHarvested() == harvestedBefore);

        auto* inner = static_cast<SHAMapInnerNode*>(rootA.get());
        int shared = 0;
        for (int branch = 0; branch < SHAMapInnerNode::branchFactor; ++branch)
        {
            if (inner->isEmptyBranch(branch))
                continue;
            auto const id = SHAMapNodeID{}.getChildNodeID(branch);
            auto const leafA = a.getLinkedNode(id);
            auto const leafB = b.getLinkedNode(id);
            BEAST_EXPECT(leafA && leafB && leafA.get() == leafB.get());
            ++shared;
        }
        BEAST_EXPECT(shared == 2);
    }

    void
    testCanonicalizeMergesInnerChildren(beast::Journal const& journal)
    {
        testcase("canonicalize harvests inner children onto cache winner");

        tests::TestNodeFamily f(journal);
        SHAMap map{SHAMapType::FREE, f};

        constexpr uint256 h1(
            "092891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");
        constexpr uint256 h2(
            "436ccbac3347baa1f1e53baeef1f43334da88f1f6d70d963b833afd6dfa289fe");
        constexpr uint256 h3(
            "b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e5a772c6ca8");
        constexpr uint256 h4(
            "c92891fe4ef6cee585fdc6fda2e09eb4d386363158ec3321b8123e5a772c6ca8");

        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h1, IntToVUC(1))));
        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h2, IntToVUC(2))));
        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h3, IntToVUC(3))));
        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h4, IntToVUC(4))));

        // getHash() unshares the map (cowid=0), which makes flushDirty a
        // no-op. Snapshot first so the original stays dirty and still
        // canonicalizes onto the cache shell.
        auto snap = map.snapShot(false);
        auto const rootHash = snap->getHash();
        Serializer s;
        snap->serializeRoot(s);
        auto shell = SHAMapTreeNode::makeFromWire(s.slice());
        if (!BEAST_EXPECT(
                shell && shell->isInner() && shell->getHash() == rootHash))
            return;

        auto innerShell = std::static_pointer_cast<SHAMapInnerNode>(shell);
        int linkedBefore = 0;
        for (int b = 0; b < SHAMapInnerNode::branchFactor; ++b)
        {
            if (!innerShell->isEmptyBranch(b) && innerShell->getChildPointer(b))
                ++linkedBefore;
        }
        BEAST_EXPECT(linkedBefore == 0);

        f.getTreeNodeCache()->canonicalize_replace_client(
            rootHash.as_uint256(), shell);

        auto const harvestedBefore = SHAMap::canonicalInnerBranchesHarvested();
        map.flushDirty(hotTRANSACTION_NODE);

        auto cached = f.getTreeNodeCache()->fetch(rootHash.as_uint256());
        if (!BEAST_EXPECT(cached && cached->isInner()))
            return;
        auto* inner = static_cast<SHAMapInnerNode*>(cached.get());
        int linkedAfter = 0;
        for (int b = 0; b < SHAMapInnerNode::branchFactor; ++b)
        {
            if (!inner->isEmptyBranch(b) && inner->getChildPointer(b))
                ++linkedAfter;
        }
        BEAST_EXPECT(linkedAfter > 0);
        BEAST_EXPECT(
            SHAMap::canonicalInnerBranchesHarvested() > harvestedBefore);

        auto const rootNode = map.getLinkedNode(SHAMapNodeID{});
        if (!BEAST_EXPECT(rootNode && rootNode->isInner()))
            return;
        auto* liveInner = static_cast<SHAMapInnerNode*>(rootNode.get());
        int liveLinked = 0;
        for (int b = 0; b < SHAMapInnerNode::branchFactor; ++b)
        {
            if (liveInner->isEmptyBranch(b))
            {
                BEAST_EXPECT(
                    !map.getLinkedNode(SHAMapNodeID{}.getChildNodeID(b)));
                continue;
            }
            auto const child =
                map.getLinkedNode(SHAMapNodeID{}.getChildNodeID(b));
            if (liveInner->getChildPointer(b))
            {
                ++liveLinked;
                BEAST_EXPECT(
                    child && child->getHash() == liveInner->getChildHash(b));
            }
        }
        BEAST_EXPECT(liveLinked > 0);
    }

    void
    testUpsertAndFlushToSink(beast::Journal const& journal)
    {
        testcase("upsertGiveItem and flushDirty to a sink");

        tests::TestNodeFamily f(journal);
        SHAMap a{SHAMapType::FREE, f};  // built with upsertGiveItem
        SHAMap b{SHAMapType::FREE, f};  // reference: addItem/updateGiveItem

        // Distinct first nibbles: a root with three leaf children.
        constexpr uint256 h1(
            "092891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");
        constexpr uint256 h2(
            "436ccbac3347baa1f1e53baeef1f43334da88f1f6d70d963b833afd6dfa289fe");
        constexpr uint256 h3(
            "b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e5a772c6ca8");
        auto const nm = SHAMapNodeType::tnTRANSACTION_NM;

        // Absent keys are added.
        BEAST_EXPECT(a.upsertGiveItem(nm, make_shamapitem(h1, IntToVUC(1))));
        BEAST_EXPECT(a.upsertGiveItem(nm, make_shamapitem(h2, IntToVUC(2))));
        BEAST_EXPECT(a.upsertGiveItem(nm, make_shamapitem(h3, IntToVUC(3))));
        // A present key has its data replaced.
        BEAST_EXPECT(a.upsertGiveItem(nm, make_shamapitem(h2, IntToVUC(20))));
        // A change of leaf type is refused and leaves the item untouched.
        BEAST_EXPECT(!a.upsertGiveItem(
            SHAMapNodeType::tnTRANSACTION_MD,
            make_shamapitem(h1, IntToVUC(10))));

        BEAST_EXPECT(b.addItem(nm, make_shamapitem(h1, IntToVUC(1))));
        BEAST_EXPECT(b.addItem(nm, make_shamapitem(h2, IntToVUC(2))));
        BEAST_EXPECT(b.addItem(nm, make_shamapitem(h3, IntToVUC(3))));
        BEAST_EXPECT(b.updateGiveItem(nm, make_shamapitem(h2, IntToVUC(20))));

        {
            auto const v20 = IntToVUC(20);
            auto const& item = a.peekItem(h2);
            BEAST_EXPECT(
                item && item->slice() == Slice(v20.data(), v20.size()));
            auto const v1 = IntToVUC(1);
            auto const& item1 = a.peekItem(h1);
            BEAST_EXPECT(
                item1 && item1->slice() == Slice(v1.data(), v1.size()));
        }

        // Flush to a sink. Do not call getHash() on `a` first: it unshares
        // the map and the flush would then have nothing to write.
        auto const cacheBefore = f.getTreeNodeCache()->size();
        std::vector<uint256> written;
        bool sinkArgsOk = true;
        SHAMap::FlushSink const sink =
            [&](NodeObjectType t, Blob&& data, uint256 const& hash) {
                sinkArgsOk =
                    sinkArgsOk && t == hotTRANSACTION_NODE && !data.empty();
                written.push_back(hash);
            };
        a.flushDirty(hotTRANSACTION_NODE, sink);

        BEAST_EXPECT(sinkArgsOk);
        BEAST_EXPECT(written.size() == 4);  // root + three leaves
        // Unlike flushDirty(t), nothing was canonicalized into the cache.
        BEAST_EXPECT(f.getTreeNodeCache()->size() == cacheBefore);

        // The upserted map matches the reference, and its root was written.
        BEAST_EXPECT(a.getHash() == b.getHash());
        BEAST_EXPECT(
            std::find(
                written.begin(), written.end(), a.getHash().as_uint256()) !=
            written.end());

        // Everything is now shared: a second flush writes nothing.
        written.clear();
        a.flushDirty(hotTRANSACTION_NODE, sink);
        BEAST_EXPECT(written.empty());
    }

    void
    testGetLinkedNode(beast::Journal const& journal)
    {
        testcase("getLinkedNode walks only already-linked children");

        tests::TestNodeFamily f(journal);
        SHAMap map{SHAMapType::FREE, f};

        constexpr uint256 h1(
            "092891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");
        constexpr uint256 h2(
            "436ccbac3347baa1f1e53baeef1f43334da88f1f6d70d963b833afd6dfa289fe");
        constexpr uint256 h3(
            "b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e5a772c6ca8");
        constexpr uint256 h4(
            "c92891fe4ef6cee585fdc6fda2e09eb4d386363158ec3321b8123e5a772c6ca8");

        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h1, IntToVUC(1))));
        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h2, IntToVUC(2))));
        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h3, IntToVUC(3))));
        BEAST_EXPECT(map.addItem(
            SHAMapNodeType::tnTRANSACTION_NM,
            make_shamapitem(h4, IntToVUC(4))));

        auto const root = map.getLinkedNode(SHAMapNodeID{});
        if (!BEAST_EXPECT(root && root->isInner()))
            return;

        auto* inner = static_cast<SHAMapInnerNode*>(root.get());
        std::optional<int> leafBranch;
        std::optional<int> emptyBranch;
        for (int b = 0; b < SHAMapInnerNode::branchFactor; ++b)
        {
            if (inner->isEmptyBranch(b))
            {
                if (!emptyBranch)
                    emptyBranch = b;
                continue;
            }
            auto const child =
                map.getLinkedNode(SHAMapNodeID{}.getChildNodeID(b));
            BEAST_EXPECT(child);
            if (child && !child->isInner() && !leafBranch)
                leafBranch = b;
        }
        if (BEAST_EXPECT(emptyBranch))
        {
            BEAST_EXPECT(!map.getLinkedNode(
                SHAMapNodeID{}.getChildNodeID(*emptyBranch)));
        }
        if (BEAST_EXPECT(leafBranch))
        {
            // A leaf has no children. Asking for a grandchild must miss.
            auto const leafId = SHAMapNodeID{}.getChildNodeID(*leafBranch);
            BEAST_EXPECT(!map.getLinkedNode(leafId.getChildNodeID(0)));
        }
    }

    void
    run(bool backed, beast::Journal const& journal)
    {
        if (backed)
            testcase("add/traverse backed");
        else
            testcase("add/traverse unbacked");

        tests::TestNodeFamily f(journal);

        // h3 and h4 differ only in the leaf, same terminal node (level 19)
        constexpr uint256 h1(
            "092891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");
        constexpr uint256 h2(
            "436ccbac3347baa1f1e53baeef1f43334da88f1f6d70d963b833afd6dfa289fe");
        constexpr uint256 h3(
            "b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e5a772c6ca8");
        constexpr uint256 h4(
            "b92891fe4ef6cee585fdc6fda2e09eb4d386363158ec3321b8123e5a772c6ca8");
        constexpr uint256 h5(
            "a92891fe4ef6cee585fdc6fda0e09eb4d386363158ec3321b8123e5a772c6ca7");

        SHAMap sMap(SHAMapType::FREE, f);
        sMap.invariants();
        if (!backed)
            sMap.setUnbacked();

        auto i1 = make_shamapitem(h1, IntToVUC(1));
        auto i2 = make_shamapitem(h2, IntToVUC(2));
        auto i3 = make_shamapitem(h3, IntToVUC(3));
        auto i4 = make_shamapitem(h4, IntToVUC(4));
        auto i5 = make_shamapitem(h5, IntToVUC(5));

        unexpected(
            !sMap.addItem(
                SHAMapNodeType::tnTRANSACTION_NM, make_shamapitem(*i2)),
            "no add");
        sMap.invariants();
        unexpected(
            !sMap.addItem(
                SHAMapNodeType::tnTRANSACTION_NM, make_shamapitem(*i1)),
            "no add");
        sMap.invariants();

        auto i = sMap.begin();
        auto e = sMap.end();
        unexpected(i == e || (*i != *i1), "bad traverse");
        ++i;
        unexpected(i == e || (*i != *i2), "bad traverse");
        ++i;
        unexpected(i != e, "bad traverse");
        sMap.addItem(SHAMapNodeType::tnTRANSACTION_NM, make_shamapitem(*i4));
        sMap.invariants();
        sMap.delItem(i2->key());
        sMap.invariants();
        sMap.addItem(SHAMapNodeType::tnTRANSACTION_NM, make_shamapitem(*i3));
        sMap.invariants();
        i = sMap.begin();
        e = sMap.end();
        unexpected(i == e || (*i != *i1), "bad traverse");
        ++i;
        unexpected(i == e || (*i != *i3), "bad traverse");
        ++i;
        unexpected(i == e || (*i != *i4), "bad traverse");
        ++i;
        unexpected(i != e, "bad traverse");

        if (backed)
            testcase("snapshot backed");
        else
            testcase("snapshot unbacked");

        SHAMapHash mapHash = sMap.getHash();
        std::shared_ptr<SHAMap> map2 = sMap.snapShot(false);
        map2->invariants();
        unexpected(sMap.getHash() != mapHash, "bad snapshot");
        unexpected(map2->getHash() != mapHash, "bad snapshot");

        SHAMap::Delta delta;
        BEAST_EXPECT(sMap.compare(*map2, delta, 100));
        BEAST_EXPECT(delta.empty());

        unexpected(!sMap.delItem(sMap.begin()->key()), "bad mod");
        sMap.invariants();
        unexpected(sMap.getHash() == mapHash, "bad snapshot");
        unexpected(map2->getHash() != mapHash, "bad snapshot");

        BEAST_EXPECT(sMap.compare(*map2, delta, 100));
        BEAST_EXPECT(delta.size() == 1);
        BEAST_EXPECT(delta.begin()->first == h1);
        BEAST_EXPECT(delta.begin()->second.first == nullptr);
        BEAST_EXPECT(delta.begin()->second.second->key() == h1);

        sMap.dump();

        if (backed)
            testcase("build/tear backed");
        else
            testcase("build/tear unbacked");
        {
            constexpr std::array keys{
                uint256("b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92881fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92691fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92791fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b91891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b99891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("f22891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("292891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8")};

            constexpr std::array hashes{
                uint256("B7387CFEA0465759ADC718E8C42B52D2309D179B326E239EB5075C"
                        "64B6281F7F"),
                uint256("FBC195A9592A54AB44010274163CB6BA95F497EC5BA0A883184546"
                        "7FB2ECE266"),
                uint256("4E7D2684B65DFD48937FFB775E20175C43AF0C94066F7D5679F51A"
                        "E756795B75"),
                uint256("7A2F312EB203695FFD164E038E281839EEF06A1B99BFC263F3CECC"
                        "6C74F93E07"),
                uint256("395A6691A372387A703FB0F2C6D2C405DAF307D0817F8F0E207596"
                        "462B0E3A3E"),
                uint256("D044C0A696DE3169CC70AE216A1564D69DE96582865796142CE7D9"
                        "8A84D9DDE4"),
                uint256("76DCC77C4027309B5A91AD164083264D70B77B5E43E08AEDA5EBF9"
                        "4361143615"),
                uint256("DF4220E93ADC6F5569063A01B4DC79F8DB9553B6A3222ADE23DEA0"
                        "2BBE7230E5")};

            SHAMap map(SHAMapType::FREE, f);
            if (!backed)
                map.setUnbacked();

            BEAST_EXPECT(map.getHash() == beast::zero);
            for (int k = 0; k < keys.size(); ++k)
            {
                BEAST_EXPECT(map.addItem(
                    SHAMapNodeType::tnTRANSACTION_NM,
                    make_shamapitem(keys[k], IntToVUC(k))));
                BEAST_EXPECT(map.getHash().as_uint256() == hashes[k]);
                map.invariants();
            }
            for (int k = keys.size() - 1; k >= 0; --k)
            {
                BEAST_EXPECT(map.getHash().as_uint256() == hashes[k]);
                BEAST_EXPECT(map.delItem(keys[k]));
                map.invariants();
            }
            BEAST_EXPECT(map.getHash() == beast::zero);
        }

        if (backed)
            testcase("iterate backed");
        else
            testcase("iterate unbacked");

        {
            constexpr std::array keys{
                uint256("f22891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b99891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92881fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92791fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b92691fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("b91891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8"),
                uint256("292891fe4ef6cee585fdc6fda1e09eb4d386363158ec3321b8123e"
                        "5a772c6ca8")};

            tests::TestNodeFamily tf{journal};
            SHAMap map{SHAMapType::FREE, tf};
            if (!backed)
                map.setUnbacked();
            for (auto const& k : keys)
            {
                map.addItem(
                    SHAMapNodeType::tnTRANSACTION_NM,
                    make_shamapitem(k, IntToVUC(0)));
                map.invariants();
            }

            int h = 7;
            for (auto const& k : map)
            {
                BEAST_EXPECT(k.key() == keys[h]);
                --h;
            }
        }
    }
};

class SHAMapPathProof_test : public beast::unit_test::suite
{
    void
    run() override
    {
        test::SuiteJournal journal("SHAMapPathProof_test", *this);

        tests::TestNodeFamily tf{journal};
        SHAMap map{SHAMapType::FREE, tf};
        map.setUnbacked();

        uint256 key;
        uint256 rootHash;
        std::vector<Blob> goodPath;

        for (unsigned char c = 1; c < 100; ++c)
        {
            uint256 k(c);
            map.addItem(
                SHAMapNodeType::tnACCOUNT_STATE,
                make_shamapitem(k, Slice{k.data(), k.size()}));
            map.invariants();

            auto root = map.getHash().as_uint256();
            auto path = map.getProofPath(k);
            BEAST_EXPECT(path);
            if (!path)
                break;
            BEAST_EXPECT(map.verifyProofPath(root, k, *path));
            if (c == 1)
            {
                // extra node
                path->insert(path->begin(), path->front());
                BEAST_EXPECT(!map.verifyProofPath(root, k, *path));
                // wrong key
                uint256 wrongKey(c + 1);
                BEAST_EXPECT(!map.getProofPath(wrongKey));
            }
            if (c == 99)
            {
                key = k;
                rootHash = root;
                goodPath = std::move(*path);
            }
        }

        // still good
        BEAST_EXPECT(map.verifyProofPath(rootHash, key, goodPath));
        // empty path
        std::vector<Blob> badPath;
        BEAST_EXPECT(!map.verifyProofPath(rootHash, key, badPath));
        // too long
        badPath = goodPath;
        badPath.push_back(goodPath.back());
        BEAST_EXPECT(!map.verifyProofPath(rootHash, key, badPath));
        // bad node
        badPath.clear();
        badPath.emplace_back(100, 100);
        BEAST_EXPECT(!map.verifyProofPath(rootHash, key, badPath));
        // bad node type
        badPath.clear();
        badPath.push_back(goodPath.front());
        badPath.front().back()--;  // change node type
        BEAST_EXPECT(!map.verifyProofPath(rootHash, key, badPath));
        // all inner
        badPath.clear();
        badPath = goodPath;
        badPath.erase(badPath.begin());
        BEAST_EXPECT(!map.verifyProofPath(rootHash, key, badPath));
    }
};

BEAST_DEFINE_TESTSUITE(SHAMap, ripple_app, ripple);
BEAST_DEFINE_TESTSUITE(SHAMapPathProof, ripple_app, ripple);
}  // namespace tests
}  // namespace ripple
