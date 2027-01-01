//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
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

#include <test/jtx.h>
#include <test/jtx/CaptureLogs.h>
#include <test/shamap/common.h>
#include <test/unit_test/SuiteJournal.h>
#include <xrpld/app/ledger/Ledger.h>
#include <xrpld/app/ledger/LedgerMaster.h>
#include <xrpld/app/misc/SHAMapStore.h>
#include <xrpld/app/misc/detail/DatabaseFlatImp.h>
#include <xrpld/app/rdb/RelationalDatabase.h>
#include <xrpld/core/ConfigSections.h>
#include <xrpld/nodestore/Manager.h>
#include <xrpld/nodestore/detail/FlatStateStore.h>
#include <xrpld/nodestore/detail/HistorySegmentStore.h>
#include <xrpld/shamap/SHAMap.h>

#include <xrpl/basics/Slice.h>
#include <xrpl/beast/utility/temp_dir.h>
#include <xrpl/protocol/digest.h>

#include <boost/filesystem.hpp>

#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <random>

#include <sys/stat.h>
#include <unistd.h>

namespace ripple {
namespace NodeStore {

namespace {

uint256
keyOf(std::uint64_t i, std::uint64_t salt = 0)
{
    return sha512Half(i, salt);
}

Blob
randomBlob(std::mt19937_64& rng, std::size_t lo, std::size_t hi)
{
    std::uniform_int_distribution<std::size_t> len(lo, hi);
    Blob b(len(rng));
    for (auto& c : b)
        c = static_cast<std::uint8_t>(rng());
    return b;
}

}  // namespace

class FlatState_test : public beast::unit_test::suite
{
    using Model = std::map<uint256, Blob>;

    bool
    matches(FlatStateStore const& s, Model const& model)
    {
        if (s.size() != model.size())
            return false;
        for (auto const& [key, blob] : model)
        {
            Blob got;
            if (!s.fetch(key, got) || got != blob)
                return false;
        }
        std::size_t seen = 0;
        bool same = true;
        s.forEach([&](uint256 const& key, Slice data) {
            ++seen;
            auto const it = model.find(key);
            same = same && it != model.end() && makeSlice(it->second) == data;
        });
        return same && seen == model.size();
    }

    static std::uint64_t
    slabFileBytes(std::string const& path)
    {
        namespace fs = boost::filesystem;
        // Slots in use, in bytes: the last slot of a file may be partly
        // written, so round up.
        std::uint64_t total = 0;
        for (fs::directory_iterator it(path), end; it != end; ++it)
        {
            auto const name = it->path().filename().string();
            if (name.rfind("slab-", 0) != 0)
                continue;
            std::uint64_t const slot =
                std::stoull(name.substr(5, name.size() - 9));
            total += (fs::file_size(it->path()) + slot - 1) / slot * slot;
        }
        return total;
    }

    static Blob
    headerFor(std::uint32_t seq)
    {
        Serializer s;
        s.add32(seq);
        s.add32(0xfeedf00d);
        return s.peekData();
    }

    void
    testStateStore()
    {
        testcase("flat state put, overwrite, delete and reload");
        test::SuiteJournal journal("FlatState_test", *this);
        beast::temp_dir dir;
        FlatStateStore::Options o;
        o.path = dir.file("state");
        o.checkpointCommits = 4;

        std::mt19937_64 rng(42);
        Model model;
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(!s.committedSeq());
            BEAST_EXPECT(s.size() == 0);

            s.beginBulk(10);
            for (std::uint64_t i = 0; i < 500; ++i)
            {
                auto b = randomBlob(rng, 50, 400);
                s.bulkPut(keyOf(i), makeSlice(b));
                model[keyOf(i)] = std::move(b);
            }
            auto const h10 = headerFor(10);
            s.endBulk(makeSlice(h10));
            BEAST_EXPECT(s.committedSeq() == 10);
            BEAST_EXPECT(s.committedHeader() == h10);
            BEAST_EXPECT(matches(s, model));

            auto const before = s.stats();
            std::vector<Blob> keep;
            std::vector<FlatStateStore::Op> ops;
            // 100 same-size updates: written in place.
            for (std::uint64_t i = 0; i < 100; ++i)
            {
                auto& b = keep.emplace_back(model[keyOf(i)].size());
                for (auto& c : b)
                    c = static_cast<std::uint8_t>(rng());
                ops.push_back({keyOf(i), makeSlice(b), false});
            }
            // 50 updates that grow past their size class: relocated.
            for (std::uint64_t i = 100; i < 150; ++i)
            {
                auto& b = keep.emplace_back(randomBlob(rng, 3000, 4000));
                ops.push_back({keyOf(i), makeSlice(b), false});
            }
            // 50 deletes and 100 inserts.
            for (std::uint64_t i = 150; i < 200; ++i)
                ops.push_back({keyOf(i), Slice{}, true});
            for (std::uint64_t i = 1000; i < 1100; ++i)
            {
                auto& b = keep.emplace_back(randomBlob(rng, 10, 900));
                ops.push_back({keyOf(i), makeSlice(b), false});
            }
            auto const h11 = headerFor(11);
            s.commit(ops, 11, makeSlice(h11));
            for (auto const& op : ops)
            {
                if (op.erase)
                    model.erase(op.key);
                else
                    model[op.key] = Blob(op.data.begin(), op.data.end());
            }

            auto const after = s.stats();
            BEAST_EXPECT(after.inPlaceWrites - before.inPlaceWrites == 100);
            BEAST_EXPECT(after.relocations - before.relocations == 50);
            BEAST_EXPECT(after.erases - before.erases == 50);
            BEAST_EXPECT(after.inserts - before.inserts == 100);
            BEAST_EXPECT(after.commits - before.commits == 1);
            BEAST_EXPECT(after.walBytesWritten > before.walBytesWritten);
            BEAST_EXPECT(matches(s, model));

            // Freed slots are reused rather than growing the slabs.
            auto const slabSize = slabFileBytes(o.path);
            std::vector<FlatStateStore::Op> churn;
            std::vector<Blob> churnData;
            for (std::uint64_t i = 1000; i < 1100; ++i)
                churn.push_back({keyOf(i), Slice{}, true});
            for (std::uint64_t i = 2000; i < 2100; ++i)
            {
                auto& b = churnData.emplace_back(model[keyOf(i - 1000)].size());
                for (auto& c : b)
                    c = static_cast<std::uint8_t>(rng());
                churn.push_back({keyOf(i), makeSlice(b), false});
            }
            auto const h12 = headerFor(12);
            s.commit(churn, 12, makeSlice(h12));
            for (auto const& op : churn)
            {
                if (op.erase)
                    model.erase(op.key);
                else
                    model[op.key] = Blob(op.data.begin(), op.data.end());
            }
            BEAST_EXPECT(matches(s, model));
            BEAST_EXPECT(slabFileBytes(o.path) == slabSize);

            // Commits must move forward.
            try
            {
                s.commit({}, 12, makeSlice(h12));
                fail("commit of an old ledger accepted");
            }
            catch (std::logic_error const&)
            {
                pass();
            }
            s.close();
        }

        FlatStateStore s(o, journal);
        s.open();
        BEAST_EXPECT(s.committedSeq() == 12);
        BEAST_EXPECT(s.committedHeader() == headerFor(12));
        BEAST_EXPECT(matches(s, model));
        BEAST_EXPECT(s.stats().walRecordsReplayed == 0);
    }

    // Find every copy of key in the slab files and damage its data, as a
    // torn write would.
    static std::size_t
    tearSlots(std::string const& dirPath, uint256 const& key)
    {
        namespace fs = boost::filesystem;
        std::size_t torn = 0;
        for (fs::directory_iterator it(dirPath), end; it != end; ++it)
        {
            auto const name = it->path().filename().string();
            if (name.rfind("slab-", 0) != 0)
                continue;
            std::uint64_t const slotSize =
                std::stoull(name.substr(5, name.size() - 9));
            std::fstream f(
                it->path().string(),
                std::ios::in | std::ios::out | std::ios::binary);
            auto const size = fs::file_size(it->path());
            for (std::uint64_t off = 0; off + slotSize <= size + slotSize;
                 off += slotSize)
            {
                char k[32];
                f.seekg(off + 24);
                if (!f.read(k, 32))
                {
                    f.clear();
                    break;
                }
                if (std::memcmp(k, key.data(), 32) != 0)
                    continue;
                f.seekp(off + FlatStateStore::slotHeaderSize);
                char const junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
                f.write(junk, sizeof(junk));
                ++torn;
            }
        }
        return torn;
    }

    static void
    appendBytes(std::string const& path, std::vector<std::uint8_t> const& v)
    {
        std::ofstream f(path, std::ios::binary | std::ios::app);
        f.write(reinterpret_cast<char const*>(v.data()), v.size());
    }

    void
    testStateCrashRecovery()
    {
        testcase("flat state crash recovery");
        test::SuiteJournal journal("FlatState_test", *this);
        beast::temp_dir dir;
        FlatStateStore::Options o;
        o.path = dir.file("state");
        o.checkpointCommits = 1000;  // only the bulk load checkpoints

        std::mt19937_64 rng(7);
        Model model;
        std::vector<Blob> keep;
        auto apply = [&](FlatStateStore& s, std::uint32_t seq) {
            std::vector<FlatStateStore::Op> ops;
            for (int n = 0; n < 40; ++n)
            {
                auto const i = rng() % 300;
                if (rng() % 4 == 0)
                {
                    ops.push_back({keyOf(i), Slice{}, true});
                }
                else
                {
                    auto& b = keep.emplace_back(randomBlob(rng, 20, 700));
                    ops.push_back({keyOf(i), makeSlice(b), false});
                }
            }
            // Later ops on the same key win, in the store and the model.
            auto const h = headerFor(seq);
            s.commit(ops, seq, makeSlice(h));
            for (auto const& op : ops)
            {
                if (op.erase)
                    model.erase(op.key);
                else
                    model[op.key] = Blob(op.data.begin(), op.data.end());
            }
        };

        {
            FlatStateStore s(o, journal);
            s.open();
            s.beginBulk(1);
            for (std::uint64_t i = 0; i < 200; ++i)
            {
                auto b = randomBlob(rng, 20, 700);
                s.bulkPut(keyOf(i), makeSlice(b));
                model[keyOf(i)] = std::move(b);
            }
            auto const h1 = headerFor(1);
            s.endBulk(makeSlice(h1));
            for (std::uint32_t seq = 2; seq <= 6; ++seq)
                apply(s, seq);
            s.abandon();  // crash: slabs never synced, no checkpoint
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 6);
            BEAST_EXPECT(s.committedHeader() == headerFor(6));
            BEAST_EXPECT(s.stats().walRecordsReplayed == 5);
            BEAST_EXPECT(matches(s, model));

            // A torn slot written after the checkpoint is repaired by the
            // redo log.
            apply(s, 7);
            uint256 victim;
            for (auto const& [key, blob] : model)
            {
                if (blob.size() > 16)
                {
                    victim = key;
                    break;
                }
            }
            // Make sure the victim was written after the checkpoint.
            std::vector<FlatStateStore::Op> ops;
            auto& b = keep.emplace_back(model[victim].size());
            for (auto& c : b)
                c = static_cast<std::uint8_t>(rng());
            ops.push_back({victim, makeSlice(b), false});
            auto const h8 = headerFor(8);
            s.commit(ops, 8, makeSlice(h8));
            model[victim] = b;
            s.abandon();
            BEAST_EXPECT(tearSlots(o.path, victim) >= 1);
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 8);
            BEAST_EXPECT(matches(s, model));
            apply(s, 9);
            s.abandon();
        }

        // Garbage after the last record, and a record cut short, are both
        // dropped; the store reopens at the last complete commit.
        auto const wal =
            (boost::filesystem::path(o.path) / "state.wal").string();
        appendBytes(wal, {0xde, 0xad, 0xbe, 0xef, 1, 2, 3});
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 9);
            BEAST_EXPECT(matches(s, model));
            apply(s, 10);
            s.abandon();
        }
        {
            // "FWAL", seq 11, 1 op, no header, 4096-byte payload: torn.
            std::vector<std::uint8_t> partial = {
                'F', 'W', 'A', 'L', 11, 0,    0, 0, 1, 0, 0, 0,
                0,   0,   0,   0,   0,  0x10, 0, 0, 0, 0, 0, 0};
            partial.resize(100, 0x55);
            appendBytes(wal, partial);
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 10);
            BEAST_EXPECT(matches(s, model));
            s.close();
        }
        BEAST_EXPECT(boost::filesystem::file_size(wal) == 0);

        // An interrupted bulk load over a committed ledger keeps it.
        {
            FlatStateStore s(o, journal);
            s.open();
            s.beginBulk(20);
            auto b = randomBlob(rng, 20, 100);
            s.bulkPut(keyOf(1), makeSlice(b));
            s.abandon();
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 10);
            BEAST_EXPECT(matches(s, model));
            BEAST_EXPECT(!boost::filesystem::exists(o.path + ".bulk"));

            // An interrupted load into an empty store reopens empty.
            s.clear();
            s.beginBulk(20);
            auto b = randomBlob(rng, 20, 100);
            s.bulkPut(keyOf(1), makeSlice(b));
            s.abandon();
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(!s.committedSeq());
            BEAST_EXPECT(s.size() == 0);
        }
    }

    void
    testRebuild()
    {
        testcase("rebuild state map from flat store matches account hash");
        test::SuiteJournal journal("FlatState_test", *this);
        tests::TestNodeFamily family(journal);
        beast::temp_dir dir;
        FlatStateStore::Options o;
        o.path = dir.file("state");

        std::mt19937_64 rng(99);
        SHAMap map(SHAMapType::STATE, family);
        for (std::uint64_t i = 0; i < 3000; ++i)
        {
            auto b = randomBlob(rng, 40, 600);
            map.addItem(
                SHAMapNodeType::tnACCOUNT_STATE,
                make_shamapitem(keyOf(i), makeSlice(b)));
        }
        auto const v1 = map.snapShot(false);

        // Mutate: updates, deletes and inserts.
        auto const work = v1->snapShot(true);
        for (std::uint64_t i = 0; i < 300; ++i)
        {
            auto b = randomBlob(rng, 40, 900);
            work->updateGiveItem(
                SHAMapNodeType::tnACCOUNT_STATE,
                make_shamapitem(keyOf(i), makeSlice(b)));
        }
        for (std::uint64_t i = 300; i < 500; ++i)
            work->delItem(keyOf(i));
        for (std::uint64_t i = 5000; i < 5250; ++i)
        {
            auto b = randomBlob(rng, 40, 600);
            work->addItem(
                SHAMapNodeType::tnACCOUNT_STATE,
                make_shamapitem(keyOf(i), makeSlice(b)));
        }
        auto const v2 = work->snapShot(false);
        BEAST_EXPECT(v1->getHash() != v2->getHash());

        {
            FlatStateStore s(o, journal);
            s.open();
            s.beginBulk(1);
            for (auto const& item : *v1)
                s.bulkPut(item.key(), item.slice());
            auto const h1 = headerFor(1);
            s.endBulk(makeSlice(h1));

            SHAMap::Delta delta;
            BEAST_EXPECT(
                v2->compare(*v1, delta, std::numeric_limits<int>::max()));
            BEAST_EXPECT(delta.size() == 300 + 200 + 250);
            std::vector<FlatStateStore::Op> ops;
            for (auto const& [key, items] : delta)
            {
                if (items.first)
                    ops.push_back({key, items.first->slice(), false});
                else
                    ops.push_back({key, Slice{}, true});
            }
            auto const h2 = headerFor(2);
            s.commit(ops, 2, makeSlice(h2));
            s.abandon();  // recovery replays the delta
        }

        FlatStateStore s(o, journal);
        s.open();
        BEAST_EXPECT(s.committedSeq() == 2);
        SHAMap rebuilt(SHAMapType::STATE, family);
        s.forEach([&](uint256 const& key, Slice data) {
            rebuilt.addGiveItem(
                SHAMapNodeType::tnACCOUNT_STATE, make_shamapitem(key, data));
        });
        rebuilt.unshare();
        BEAST_EXPECT(rebuilt.getHash() == v2->getHash());
        BEAST_EXPECT(s.size() == 3000 - 200 + 250);
    }

    void
    testHistorySegments()
    {
        testcase("history segments: append, lookup and zero-copy expiry");
        test::SuiteJournal journal("FlatState_test", *this);
        namespace fs = boost::filesystem;
        beast::temp_dir dir;
        HistorySegmentStore::Options o;
        o.path = dir.file("history");
        o.segmentLedgers = 100;

        std::mt19937_64 rng(5);
        std::map<uint256, std::pair<std::uint32_t, Blob>> model;
        {
            HistorySegmentStore h(o, journal);
            h.open();
            for (std::uint32_t seq = 1; seq < 1000; ++seq)
            {
                for (std::uint64_t k = 0; k < 4; ++k)
                {
                    auto const key = keyOf(seq, k + 1);
                    auto b = randomBlob(rng, 32, 300);
                    BEAST_EXPECT(h.append(
                        k ? hotTRANSACTION_NODE : hotLEDGER,
                        key,
                        makeSlice(b),
                        seq));
                    model[key] = {seq, std::move(b)};
                }
                if (seq % 50 == 0)
                    h.flush();
            }
            // Readable before it is flushed.
            auto const& [seq, blob] = model[keyOf(999, 2)];
            auto obj = h.fetch(keyOf(999, 2));
            BEAST_EXPECT(obj && obj->getData() == blob && seq == 999);
            BEAST_EXPECT(h.pendingBytes() > 0);

            // Same object for the same segment is not written twice.
            BEAST_EXPECT(!h.append(
                hotTRANSACTION_NODE, keyOf(999, 2), makeSlice(blob), 999));
            BEAST_EXPECT(h.stats().duplicates == 1);
            h.close();
        }

        HistorySegmentStore h(o, journal);
        h.open();
        BEAST_EXPECT(h.segments().size() == 10);
        BEAST_EXPECT(h.stats().indexedObjects == model.size());
        bool allFound = true;
        for (auto const& [key, v] : model)
        {
            auto obj = h.fetch(key);
            allFound = allFound && obj && obj->getData() == v.second &&
                obj->getType() ==
                    (key == keyOf(v.first, 1) ? hotLEDGER
                                              : hotTRANSACTION_NODE);
        }
        BEAST_EXPECT(allFound);

        auto const written = h.stats().bytesWritten;
        auto present = [&](std::uint32_t lo, std::uint32_t hi) {
            bool ok = true;
            for (auto const& [key, v] : model)
            {
                if (v.first >= lo && v.first < hi)
                    ok = ok && h.fetch(key);
            }
            return ok;
        };
        auto absent = [&](std::uint32_t lo, std::uint32_t hi) {
            bool ok = true;
            for (auto const& [key, v] : model)
            {
                if (v.first >= lo && v.first < hi)
                    ok = ok && !h.fetch(key);
            }
            return ok;
        };

        // Interval 1: ledgers before 350 may go; segments 0, 100 and 200
        // are entirely older.
        BEAST_EXPECT(h.expireBefore(350) == 3);
        BEAST_EXPECT(absent(0, 300) && present(300, 1000));
        BEAST_EXPECT(!fs::exists(fs::path(o.path) / "seg-0000000000.hist"));
        BEAST_EXPECT(!fs::exists(fs::path(o.path) / "seg-0000000200.hist"));
        BEAST_EXPECT(fs::exists(fs::path(o.path) / "seg-0000000300.hist"));
        // Interval 2: nothing new is wholly older.
        BEAST_EXPECT(h.expireBefore(399) == 0);
        // Interval 3.
        BEAST_EXPECT(h.expireBefore(700) == 4);
        BEAST_EXPECT(absent(0, 700) && present(700, 1000));
        BEAST_EXPECT(h.segments().front() == 700);
        auto const st = h.stats();
        BEAST_EXPECT(st.segmentsUnlinked == 7);
        // Expiry wrote nothing: no copying, no compaction.
        BEAST_EXPECT(st.bytesWritten == written);

        // A torn tail is cut off on open.
        h.close();
        auto const last = (fs::path(o.path) / "seg-0000000900.hist").string();
        auto const goodSize = fs::file_size(last);
        appendBytes(last, {'F', 'H', 'S', 'T', 9, 9, 9});
        HistorySegmentStore h2(o, journal);
        h2.open();
        BEAST_EXPECT(fs::file_size(last) == goodSize);
        BEAST_EXPECT(h2.fetch(keyOf(950, 3)));
        BEAST_EXPECT(h2.segments().size() == 3);
    }

    static std::unique_ptr<Config>
    flatConfig(std::unique_ptr<Config> cfg, std::string const& path)
    {
        cfg->LEDGER_HISTORY = 8;
        auto& section = cfg->section(ConfigSection::nodeDatabase());
        section.set("type", "flat");
        section.set("path", path);
        section.set("online_delete", "8");
        section.set("segment_ledgers", "4");
        section.set("flush_ledgers", "2");
        section.set("checkpoint_flushes", "3");
        return cfg;
    }

    void
    testLedgerLifecycle()
    {
        testcase("type=flat ledger lifecycle, online_delete and restart");
        using namespace test::jtx;
        beast::temp_dir dir;
        auto const path = dir.file("flatdb");

        Account const alice{"alice"};
        Account const bob{"bob"};
        LedgerInfo last;
        STAmount aliceBalance, bobBalance;
        {
            Env env(*this, envconfig(flatConfig, path));
            auto* flat =
                dynamic_cast<DatabaseFlatImp*>(&env.app().getNodeStore());
            if (!BEAST_EXPECT(flat))
                return;
            BEAST_EXPECT(env.app().config().nullBackend());

            env.fund(XRP(10000), alice, bob);
            env.close();
            for (int i = 0; i < 40; ++i)
            {
                env(pay(alice, bob, XRP(1)));
                env.close();
                env.app().getSHAMapStore().rendezvous();
            }

            auto const validated =
                env.app().getLedgerMaster().getValidatedLedger();
            if (!BEAST_EXPECT(validated))
                return;

            // The flat store holds exactly the validated state.
            flat->noteValidated(validated);
            flat->flush();
            auto const& store = flat->stateStore();
            BEAST_EXPECT(store.committedSeq() == validated->info().seq);
            std::size_t items = 0;
            bool same = true;
            for (auto const& item : validated->stateMap())
            {
                Blob got;
                same = same && store.fetch(item.key(), got) &&
                    makeSlice(got) == item.slice();
                ++items;
            }
            BEAST_EXPECT(same && items == store.size());

            auto const s = flat->stats();
            BEAST_EXPECT(s.stateNodesDropped > 0);
            BEAST_EXPECT(s.stateFlushes > 1);
            BEAST_EXPECT(s.fullReloads == 1);
            BEAST_EXPECT(s.history.segmentsUnlinked > 0);
            BEAST_EXPECT(s.history.bytesWritten > 0);
            BEAST_EXPECT(s.history.unsequenced == 0);
            BEAST_EXPECT(s.state.slabBytesWritten > 0);
            // online_delete keeps a bounded number of segments.
            BEAST_EXPECT(s.history.liveSegments <= 6);
            auto const segs = flat->historyStore().segments();
            BEAST_EXPECT(
                !segs.empty() &&
                segs.front() + 4 + 8 + 4 >= validated->info().seq);

            // No state tree node reached the disk.
            std::size_t stateNodes = 0;
            std::size_t headers = 0;
            flat->historyStore().forEach([&](std::shared_ptr<NodeObject> o) {
                if (o->getType() == hotACCOUNT_NODE)
                    ++stateNodes;
                if (o->getType() == hotLEDGER)
                    ++headers;
            });
            BEAST_EXPECT(stateNodes == 0);
            BEAST_EXPECT(headers > 0);

            // Ledger headers and transaction trees come from history.
            BEAST_EXPECT(env.app().getNodeStore().fetchNodeObject(
                validated->info().hash));
            BEAST_EXPECT(env.app().getNodeStore().fetchNodeObject(
                validated->info().txHash));

            last = validated->info();
            aliceBalance = env.balance(alice);
            bobBalance = env.balance(bob);

            auto const counts = env.rpc("get_counts");
            BEAST_EXPECT(counts[jss::result].isMember("flat_node_store"));
        }

        // Restart: the state map is rebuilt from the flat store.
        {
            Env env(*this, envconfig(flatConfig, path));
            env.memoize(alice);
            env.memoize(bob);
            auto* flat =
                dynamic_cast<DatabaseFlatImp*>(&env.app().getNodeStore());
            if (!BEAST_EXPECT(flat))
                return;
            auto const closed = env.app().getLedgerMaster().getClosedLedger();
            if (!BEAST_EXPECT(closed))
                return;
            BEAST_EXPECT(closed->info().seq == last.seq);
            BEAST_EXPECT(closed->info().hash == last.hash);
            BEAST_EXPECT(closed->info().accountHash == last.accountHash);
            BEAST_EXPECT(env.balance(alice) == aliceBalance);
            BEAST_EXPECT(env.balance(bob) == bobBalance);

            for (int i = 0; i < 6; ++i)
            {
                env(pay(bob, alice, XRP(2)));
                env.close();
                env.app().getSHAMapStore().rendezvous();
            }
            BEAST_EXPECT(env.closed()->info().seq == last.seq + 6);
            BEAST_EXPECT(env.balance(bob) < bobBalance);
            // The resumed ledger is retained like any other recent one.
            auto const resumed =
                env.app().getLedgerMaster().getResidentLedgerBySeq(last.seq);
            BEAST_EXPECT(resumed && resumed->info().hash == last.hash);
            auto const s = flat->stats();
            // Later flushes diff against the rebuilt ledger.
            BEAST_EXPECT(s.stateFlushes > 0);
            BEAST_EXPECT(s.fullReloads == 0);
        }
    }

    static void
    copyTree(
        boost::filesystem::path const& from,
        boost::filesystem::path const& to)
    {
        namespace fs = boost::filesystem;
        fs::create_directories(to);
        for (fs::recursive_directory_iterator it(from), end; it != end; ++it)
        {
            auto const dest = to / fs::relative(it->path(), from);
            if (fs::is_directory(it->status()))
                fs::create_directories(dest);
            else
                fs::copy_file(it->path(), dest);
        }
    }

    void
    testLoad()
    {
        testcase("type=flat --load after a crash left SQL ahead of the store");
        using namespace test::jtx;
        namespace fs = boost::filesystem;
        beast::temp_dir dir;
        auto const path = dir.file("flatdb");
        auto const saved = dir.file("flatdb-saved");
        auto const dbPath = dir.file("sqldb");
        fs::create_directories(dbPath);

        auto const config = [&](std::string const& ledgerID,
                                Config::StartUpType type) {
            auto cfg = flatConfig(envconfig(), path);
            cfg->legacy("database_path", dbPath);
            cfg->overwrite(SECTION_RELATIONAL_DB, "backend", "sqlite");
            cfg->START_UP = type;
            cfg->START_LEDGER = ledgerID;
            return cfg;
        };
        auto const quiet = beast::severities::kDisabled;

        Account const alice{"alice"};
        Account const bob{"bob"};
        LedgerInfo flushed;
        {
            // Standalone keeps the relational database on disk only for
            // --load. With nothing in the flat store it starts afresh.
            Env env(*this, config("", Config::LOAD), nullptr, quiet);
            BEAST_EXPECT(env.closed()->info().seq < 4);
            env.fund(XRP(10000), alice, bob);
            env.close();
            for (int i = 0; i < 10; ++i)
            {
                env(pay(alice, bob, XRP(1)));
                env.close();
                env.app().getSHAMapStore().rendezvous();
            }
            flushed = env.closed()->info();
        }
        // The flat store as a SIGKILL would leave it: later ledgers reach
        // the relational database but not the flat store.
        copyTree(path, saved);
        std::uint32_t sqlNewest = 0;
        {
            Env env(*this, config("", Config::LOAD), nullptr, quiet);
            env.memoize(alice);
            env.memoize(bob);
            BEAST_EXPECT(env.closed()->info().hash == flushed.hash);
            for (int i = 0; i < 6; ++i)
            {
                env(pay(bob, alice, XRP(1)));
                env.close();
                env.app().getSHAMapStore().rendezvous();
            }
            sqlNewest = env.closed()->info().seq;
        }
        fs::remove_all(path);
        copyTree(saved, path);
        BEAST_EXPECT(sqlNewest == flushed.seq + 6);

        // Bare --load (what the container entrypoint passes) resumes from
        // the flat state ledger, not the newest relational database one.
        std::string logs;
        {
            Env env(
                *this,
                config("", Config::LOAD),
                std::make_unique<test::CaptureLogs>(&logs),
                beast::severities::kWarning);
            env.memoize(alice);
            env.memoize(bob);
            auto& app = env.app();
            auto const closed = app.getLedgerMaster().getClosedLedger();
            if (BEAST_EXPECT(closed))
            {
                BEAST_EXPECT(closed->info().seq == flushed.seq);
                BEAST_EXPECT(closed->info().hash == flushed.hash);
                BEAST_EXPECT(closed->info().accountHash == flushed.accountHash);
            }
            auto const newest =
                app.getRelationalDatabase().getNewestLedgerInfo();
            BEAST_EXPECTS(
                newest && newest->seq == sqlNewest,
                std::to_string(newest ? newest->seq : 0) + " vs " +
                    std::to_string(sqlNewest) + " flushed " +
                    std::to_string(flushed.seq));
            BEAST_EXPECT(
                app.getLedgerMaster().getCompleteLedgers() ==
                std::to_string(flushed.seq));

            // Ledgers only the relational database has, and older ones
            // whose state was never persisted, are simply not available:
            // no missing node acquisition, no crash. Even the resident
            // ledger is never rebuilt from its relational database header;
            // it is served from the ledger history cache.
            BEAST_EXPECT(!loadByIndex(flushed.seq + 3, app));
            BEAST_EXPECT(!loadByIndex(flushed.seq, app));
            BEAST_EXPECT(!loadByIndex(flushed.seq - 3, app));
            BEAST_EXPECT(!loadByHash(newest->hash, app));
            BEAST_EXPECT(!app.getLedgerMaster().getLedgerBySeq(sqlNewest));
            BEAST_EXPECT(app.getLedgerMaster().getLedgerBySeq(flushed.seq));

            for (int i = 0; i < 8; ++i)
            {
                env(pay(alice, bob, XRP(2)));
                env.close();
                app.getSHAMapStore().rendezvous();
            }
            BEAST_EXPECT(env.closed()->info().seq == flushed.seq + 8);
            flushed = env.closed()->info();
        }
        BEAST_EXPECT(logs.find("Missing node") == std::string::npos);
        BEAST_EXPECT(logs.find("state data root") == std::string::npos);
        BEAST_EXPECT(logs.find("transaction root") == std::string::npos);

        // --load latest, by sequence and by hash name the flat ledger.
        for (auto const& id :
             {std::string("latest"),
              std::to_string(flushed.seq),
              to_string(flushed.hash)})
        {
            Env env(*this, config(id, Config::LOAD), nullptr, quiet);
            BEAST_EXPECT(env.closed()->info().hash == flushed.hash);
        }

        // Any other ledger, and --replay, cannot be loaded: refuse cleanly.
        auto const fails = [&](std::string const& id,
                               Config::StartUpType type) {
            try
            {
                Env env(*this, config(id, type), nullptr, quiet);
            }
            catch (std::exception const&)
            {
                return true;
            }
            return false;
        };
        BEAST_EXPECT(fails(std::to_string(flushed.seq - 1), Config::LOAD));
        BEAST_EXPECT(fails(to_string(flushed.parentHash), Config::LOAD));
        BEAST_EXPECT(fails(std::to_string(flushed.seq), Config::REPLAY));

        // A stored ledger that fails verification (here its transaction
        // tree is gone) is not mistaken for an empty store: every local
        // startup path refuses rather than starting from genesis over it.
        fs::remove_all(fs::path(path) / "history");
        BEAST_EXPECT(fails("", Config::LOAD));
        BEAST_EXPECT(fails("latest", Config::LOAD));
        BEAST_EXPECT(fails("", Config::NORMAL));
        BEAST_EXPECT(fs::exists(fs::path(path) / "state" / "state.meta"));

        // --net takes its ledger from the network (genesis, standalone)
        // without verifying or publishing the stored one, which stays
        // intact until the first flush replaces it.
        LedgerInfo netLast;
        {
            Env env(*this, config("", Config::NETWORK), nullptr, quiet);
            auto* flat =
                dynamic_cast<DatabaseFlatImp*>(&env.app().getNodeStore());
            if (!BEAST_EXPECT(flat))
                return;
            BEAST_EXPECT(env.closed()->info().seq < flushed.seq);
            BEAST_EXPECT(
                env.app().getLedgerMaster().getCompleteLedgers() !=
                std::to_string(flushed.seq));
            // Until the first flush (which may already have run for the
            // ledgers Env closes) the store keeps what it held.
            auto const held = flat->stateStore().committedSeq();
            BEAST_EXPECT(
                held &&
                (*held == flushed.seq || *held <= env.closed()->info().seq));
            env.fund(XRP(10000), alice, bob);
            env.close();
            for (int i = 0; i < 6; ++i)
            {
                env(pay(alice, bob, XRP(1)));
                env.close();
                env.app().getSHAMapStore().rendezvous();
            }
            auto const validated =
                env.app().getLedgerMaster().getValidatedLedger();
            if (!BEAST_EXPECT(validated))
                return;
            flat->noteValidated(validated);
            flat->flush();
            BEAST_EXPECT(
                flat->stateStore().committedSeq() == validated->info().seq);
            BEAST_EXPECT(validated->info().seq < flushed.seq);
            netLast = validated->info();
        }
        {
            // The replacement is a sound store that local startup resumes.
            Env env(*this, config("", Config::LOAD), nullptr, quiet);
            BEAST_EXPECT(env.closed()->info().hash == netLast.hash);
        }
        {
            // A sound store is not resumed by --net either.
            Env env(*this, config("", Config::NETWORK), nullptr, quiet);
            BEAST_EXPECT(env.closed()->info().seq < netLast.seq);
            BEAST_EXPECT(env.closed()->info().hash != netLast.hash);
        }

        // With nothing in the flat store, bare --load starts afresh instead
        // of loading relational database ledgers it has no state for.
        fs::remove_all(path);
        {
            Env env(*this, config("", Config::LOAD), nullptr, quiet);
            BEAST_EXPECT(env.closed()->info().seq < flushed.seq);
        }
        BEAST_EXPECT(fails("7", Config::LOAD));
    }

    void
    bulkLoad(
        FlatStateStore& s,
        std::uint32_t seq,
        std::uint64_t salt,
        int n,
        Model& model,
        std::mt19937_64& rng)
    {
        model.clear();
        s.beginBulk(seq);
        for (int i = 0; i < n; ++i)
        {
            auto b = randomBlob(rng, 20, 300);
            s.bulkPut(keyOf(i, salt), makeSlice(b));
            model[keyOf(i, salt)] = std::move(b);
        }
        auto const h = headerFor(seq);
        s.endBulk(makeSlice(h));
    }

    void
    commitOne(
        FlatStateStore& s,
        std::uint32_t seq,
        uint256 const& key,
        Model& model,
        std::mt19937_64& rng)
    {
        auto b = randomBlob(rng, 20, 300);
        auto const h = headerFor(seq);
        s.commit({{key, makeSlice(b), false}}, seq, makeSlice(h));
        model[key] = std::move(b);
    }

    void
    testStateBulkReplace()
    {
        testcase("flat state: bulk replacement keeps the old ledger");
        test::SuiteJournal journal("FlatState_test", *this);
        namespace fs = boost::filesystem;
        beast::temp_dir dir;
        FlatStateStore::Options o;
        o.path = dir.file("state");
        o.checkpointCommits = 4;
        auto const staged = o.path + ".bulk";
        auto const old = o.path + ".old";

        std::mt19937_64 rng(7);
        Model model;
        {
            FlatStateStore s(o, journal);
            s.open();
            bulkLoad(s, 5, 1, 200, model, rng);
            commitOne(s, 6, keyOf(1000, 1), model, rng);

            // A failed load is discarded and the store keeps working.
            s.beginBulk(10);
            auto b = randomBlob(rng, 20, 100);
            s.bulkPut(keyOf(1, 2), makeSlice(b));
            BEAST_EXPECT(fs::exists(staged));
            BEAST_EXPECT(s.committedSeq() == 6);
            s.abortBulk();
            BEAST_EXPECT(!fs::exists(staged));
            BEAST_EXPECT(s.committedSeq() == 6);
            BEAST_EXPECT(matches(s, model));
            commitOne(s, 7, keyOf(1001, 1), model, rng);

            // And a new load can start at once; a crash during it keeps
            // the committed ledger.
            s.beginBulk(10);
            s.bulkPut(keyOf(1, 2), makeSlice(b));
            s.abandon();
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 7);
            BEAST_EXPECT(matches(s, model));
            BEAST_EXPECT(!fs::exists(staged));

            bulkLoad(s, 10, 3, 150, model, rng);
            BEAST_EXPECT(s.committedSeq() == 10);
            BEAST_EXPECT(matches(s, model));
            BEAST_EXPECT(!fs::exists(staged) && !fs::exists(old));
            BEAST_EXPECT(s.stats().bulkLoads == 1);
            // The published store takes deltas.
            commitOne(s, 11, keyOf(2000, 3), model, rng);
            BEAST_EXPECT(matches(s, model));
            s.close();
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 11);
            BEAST_EXPECT(matches(s, model));
        }

        // A crash after the old store was moved aside, before the
        // replacement was complete: the old store comes back.
        fs::rename(o.path, old);
        fs::create_directories(staged);
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 11);
            BEAST_EXPECT(matches(s, model));
            BEAST_EXPECT(!fs::exists(staged) && !fs::exists(old));
        }

        // The same crash with a complete replacement: it is published.
        Model replacement;
        {
            auto so = o;
            so.path = staged;
            FlatStateStore s(so, journal);
            s.open();
            bulkLoad(s, 20, 4, 50, replacement, rng);
            s.close();
        }
        fs::rename(o.path, old);
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 20);
            BEAST_EXPECT(matches(s, replacement));
            BEAST_EXPECT(!fs::exists(staged) && !fs::exists(old));
        }
    }

    void
    testStateGuards()
    {
        testcase("flat state: oversized entries, closed clear, recover");
        test::SuiteJournal journal("FlatState_test", *this);
        namespace fs = boost::filesystem;
        beast::temp_dir dir;
        FlatStateStore::Options o;
        o.path = dir.file("state");
        o.checkpointCommits = 100;
        auto const wal = (fs::path(o.path) / "state.wal").string();

        std::mt19937_64 rng(9);
        Model model;
        {
            FlatStateStore s(o, journal);
            s.open();
            bulkLoad(s, 1, 1, 20, model, rng);

            // Too large for any slot once the slot header is counted: it
            // is refused before anything reaches the redo log.
            Blob big(
                FlatStateStore::sizeClasses().back() -
                FlatStateStore::slotHeaderSize + 1);
            auto const walBytes = s.stats().walBytesWritten;
            auto const h2 = headerFor(2);
            try
            {
                s.commit(
                    {{keyOf(900), makeSlice(big), false}}, 2, makeSlice(h2));
                fail("oversized entry accepted");
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
            BEAST_EXPECT(s.stats().walBytesWritten == walBytes);
            BEAST_EXPECT(!s.faulted());
            BEAST_EXPECT(s.committedSeq() == 1);

            // The largest entry that fits is accepted.
            big.pop_back();
            s.commit({{keyOf(900), makeSlice(big), false}}, 2, makeSlice(h2));
            Blob got;
            BEAST_EXPECT(s.fetch(keyOf(900), got) && got == big);
            model[keyOf(900)] = std::move(big);

            // recover() rebuilds from disk, replaying the redo log.
            commitOne(s, 3, keyOf(901), model, rng);
            s.recover();
            BEAST_EXPECT(!s.faulted());
            BEAST_EXPECT(s.committedSeq() == 3);
            BEAST_EXPECT(matches(s, model));
            commitOne(s, 4, keyOf(902), model, rng);

            // clear() after a crash also removes the redo log.
            commitOne(s, 5, keyOf(903), model, rng);
            BEAST_EXPECT(fs::file_size(wal) > 0);
            s.abandon();
            s.clear();
            BEAST_EXPECT(!fs::exists(wal));
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(!s.committedSeq());
            BEAST_EXPECT(s.size() == 0);
        }

        // An unreadable checkpoint fails the open and leaves every file;
        // the store needs recover() once it is repaired.
        {
            FlatStateStore s(o, journal);
            s.open();
            bulkLoad(s, 30, 5, 20, model, rng);
            s.close();
        }
        auto const meta = (fs::path(o.path) / "state.meta").string();
        auto const slabBytes = slabFileBytes(o.path);
        std::string good;
        {
            std::ifstream in(meta, std::ios::binary);
            good.assign(std::istreambuf_iterator<char>(in), {});
        }
        BEAST_EXPECT(good.size() > 8 && slabBytes > 0);
        {
            std::fstream f(
                meta, std::ios::in | std::ios::out | std::ios::binary);
            f.seekp(8);
            char const c = static_cast<char>(good[8] ^ 0x5a);
            f.write(&c, 1);
        }
        {
            FlatStateStore s(o, journal);
            try
            {
                s.open();
                fail("corrupt checkpoint accepted");
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
            BEAST_EXPECT(s.faulted());
            BEAST_EXPECT(fs::exists(meta));
            BEAST_EXPECT(slabFileBytes(o.path) == slabBytes);
            {
                std::ofstream out(meta, std::ios::binary | std::ios::trunc);
                out.write(good.data(), good.size());
            }
            s.recover();
            BEAST_EXPECT(!s.faulted());
            BEAST_EXPECT(s.committedSeq() == 30);
            BEAST_EXPECT(matches(s, model));

            // A published replacement survives abortBulk() and close().
            bulkLoad(s, 31, 6, 10, model, rng);
            s.abortBulk();
            s.close();
        }
        {
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 31);
            BEAST_EXPECT(matches(s, model));
        }
    }

    void
    testHistoryGuards()
    {
        testcase("history: newest copy, fixed width, bounded files, unlink");
        test::SuiteJournal journal("FlatState_test", *this);
        namespace fs = boost::filesystem;
        beast::temp_dir dir;
        HistorySegmentStore::Options o;
        o.path = dir.file("history");
        o.segmentLedgers = 100;
        o.maxOpenFiles = 4;

        std::mt19937_64 rng(11);
        auto const dup = keyOf(77, 7);
        auto const dupBlob = randomBlob(rng, 32, 64);
        std::map<uint256, Blob> model;
        auto allFound = [&](HistorySegmentStore const& h, std::uint32_t from) {
            bool ok = true;
            for (std::uint32_t seg = from; seg < 20; ++seg)
            {
                auto const obj = h.fetch(keyOf(seg, 1));
                ok = ok && obj && obj->getData() == model[keyOf(seg, 1)];
            }
            return ok;
        };
        {
            HistorySegmentStore h(o, journal);
            h.open();
            BEAST_EXPECT(
                h.append(hotTRANSACTION_NODE, dup, makeSlice(dupBlob), 90));
            BEAST_EXPECT(
                h.append(hotTRANSACTION_NODE, dup, makeSlice(dupBlob), 110));
            for (std::uint32_t seg = 0; seg < 20; ++seg)
            {
                auto b = randomBlob(rng, 32, 300);
                BEAST_EXPECT(h.append(
                    hotTRANSACTION_NODE,
                    keyOf(seg, 1),
                    makeSlice(b),
                    seg * 100 + 5));
                model[keyOf(seg, 1)] = std::move(b);
                if (seg % 3 == 0)
                    h.flush();
            }
            h.flush();
            BEAST_EXPECT(h.stats().openFiles <= o.maxOpenFiles);
            BEAST_EXPECT(allFound(h, 0));
            BEAST_EXPECT(h.stats().openFiles <= o.maxOpenFiles);
            h.close();
        }
        {
            // Whatever order the files are scanned in, the index points at
            // the newest copy, which outlives the older segment.
            HistorySegmentStore h(o, journal);
            h.open();
            BEAST_EXPECT(h.segments().size() == 20);
            BEAST_EXPECT(h.stats().openFiles <= o.maxOpenFiles);
            BEAST_EXPECT(h.expireBefore(100) == 1);
            auto const obj = h.fetch(dup);
            BEAST_EXPECT(obj && obj->getData() == dupBlob);
            BEAST_EXPECT(allFound(h, 1));
            BEAST_EXPECT(h.stats().openFiles <= o.maxOpenFiles);
        }

        // The width is fixed once history exists.
        auto const layout = (fs::path(o.path) / "segments.layout").string();
        BEAST_EXPECT(fs::exists(layout));
        auto expectRefused = [&](std::uint32_t width) {
            auto o2 = o;
            o2.segmentLedgers = width;
            HistorySegmentStore h(o2, journal);
            try
            {
                h.open();
                fail("segment_ledgers change accepted");
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
        };
        expectRefused(50);
        // History written before the width was recorded must at least
        // line up with it; the width is then recorded.
        fs::remove(layout);
        expectRefused(200);
        BEAST_EXPECT(!fs::exists(layout));
        {
            HistorySegmentStore h(o, journal);
            h.open();
            BEAST_EXPECT(fs::exists(layout));
        }

        // An unlink that fails keeps the segment, so expiry retries it.
        if (::geteuid() != 0)
        {
            HistorySegmentStore h(o, journal);
            h.open();
            ::chmod(o.path.c_str(), 0555);
            BEAST_EXPECT(h.expireBefore(500) == 0);
            BEAST_EXPECT(h.segments().size() == 19);
            BEAST_EXPECT(allFound(h, 1));
            ::chmod(o.path.c_str(), 0755);
            BEAST_EXPECT(h.expireBefore(500) == 4);
            BEAST_EXPECT(h.segments().size() == 15);
            BEAST_EXPECT(allFound(h, 5));
        }
    }

    void
    testRecoverySyncsLog()
    {
        testcase("flat state: recovery syncs the redo log before any slot");
        test::SuiteJournal journal("FlatState_test", *this);
        beast::temp_dir dir;
        FlatStateStore::Options o;
        o.path = dir.file("state");
        o.checkpointCommits = 1000;  // only the bulk load checkpoints

        std::mt19937_64 rng(23);
        Model model;
        {
            // A writer that never syncs leaves complete log records that
            // live only in the page cache: what a crash between a commit's
            // append and its sync leaves for the next process to read.
            auto w = o;
            w.syncMode = flat::SyncMode::none;
            FlatStateStore s(w, journal);
            s.open();
            bulkLoad(s, 1, 0, 60, model, rng);
            for (std::uint32_t seq = 2; seq <= 4; ++seq)
                commitOne(s, seq, keyOf(rng() % 90), model, rng);
            BEAST_EXPECT(s.stats().walSyncCalls == 0);
            s.abandon();
        }

        auto crashAt = [&](std::string const& point) {
            auto r = o;
            r.testHook = [point](char const* at) {
                if (point == at)
                    throw std::runtime_error("injected crash at " + point);
            };
            auto s = std::make_unique<FlatStateStore>(r, journal);
            try
            {
                s->open();
                fail("recovery was not interrupted at " + point);
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
            BEAST_EXPECT(s->faulted());
            return s;
        };

        {
            // Recovery stopped as soon as it may write: the log is already
            // durable and no slot has been touched.
            auto const s = crashAt("open.walSynced");
            auto const st = s->stats();
            BEAST_EXPECT(st.walSyncCalls == 1);
            BEAST_EXPECT(st.slabBytesWritten == 0);
            BEAST_EXPECT(st.walRecordsReplayed == 0);
        }
        {
            // Recovery stopped after replay rewrote slots, before the
            // checkpoint: the records that justify those slots are durable.
            auto const s = crashAt("open.replayed");
            auto const st = s->stats();
            BEAST_EXPECT(st.walSyncCalls == 1);
            BEAST_EXPECT(st.walRecordsReplayed == 3);
            BEAST_EXPECT(st.slabBytesWritten > 0);
            BEAST_EXPECT(st.checkpoints == 0);
        }
        {
            // The log survived both interruptions; recovery completes.
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.committedSeq() == 4);
            BEAST_EXPECT(s.committedHeader() == headerFor(4));
            BEAST_EXPECT(matches(s, model));
            auto const st = s.stats();
            BEAST_EXPECT(st.walRecordsReplayed == 3);
            BEAST_EXPECT(st.walSyncCalls == 1);
            BEAST_EXPECT(st.checkpoints == 1);
            s.close();
        }
        {
            // An empty log costs no sync.
            FlatStateStore s(o, journal);
            s.open();
            BEAST_EXPECT(s.stats().walSyncCalls == 0);
            BEAST_EXPECT(s.stats().walRecordsReplayed == 0);
            BEAST_EXPECT(matches(s, model));
        }
    }

    void
    testHistoryRescanSync()
    {
        testcase("history: records scanned after a crash are synced on reuse");
        test::SuiteJournal journal("FlatState_test", *this);
        beast::temp_dir dir;
        HistorySegmentStore::Options o;
        o.path = dir.file("history");
        o.segmentLedgers = 100;
        // Every append is written out at once, without a sync.
        o.maxPendingBytes = 1;

        std::mt19937_64 rng(31);
        std::map<uint256, Blob> model;
        std::vector<std::uint32_t> const seqs{10, 150, 250};
        {
            HistorySegmentStore h(o, journal);
            h.open();
            auto const opened = h.stats().syncCalls;
            for (auto const seq : seqs)
            {
                auto b = randomBlob(rng, 32, 200);
                BEAST_EXPECT(h.append(
                    hotTRANSACTION_NODE, keyOf(seq, 1), makeSlice(b), seq));
                model[keyOf(seq, 1)] = std::move(b);
            }
            BEAST_EXPECT(h.pendingBytes() == 0);
            // Written, never synced: a crash leaves it in the page cache.
            BEAST_EXPECT(h.stats().syncCalls == opened);
            h.abandon();
        }
        {
            HistorySegmentStore h(o, journal);
            h.open();
            BEAST_EXPECT(h.segments().size() == seqs.size());
            auto const opened = h.stats().syncCalls;
            // The scanned records count as stored...
            for (auto const seq : seqs)
            {
                BEAST_EXPECT(h.contains(keyOf(seq, 1), seq));
                BEAST_EXPECT(!h.append(
                    hotTRANSACTION_NODE,
                    keyOf(seq, 1),
                    makeSlice(model[keyOf(seq, 1)]),
                    seq));
            }
            // ...so the flush a state commit waits for must sync them, and
            // the directory holding their names, even with nothing new.
            h.flush();
            auto const flushed = h.stats().syncCalls;
            BEAST_EXPECT(flushed == opened + seqs.size() + 1);
            // Once.
            h.flush();
            BEAST_EXPECT(h.stats().syncCalls == flushed);
            for (auto const& [key, blob] : model)
            {
                auto const obj = h.fetch(key);
                BEAST_EXPECT(obj && obj->getData() == blob);
            }
        }
    }

    void
    testHistoryUnsequenced()
    {
        testcase("history: an object without a sequence outlives its ledger");
        test::SuiteJournal journal("FlatState_test", *this);
        beast::temp_dir dir;
        HistorySegmentStore::Options o;
        o.path = dir.file("history");
        o.segmentLedgers = 256;

        std::mt19937_64 rng(41);
        HistorySegmentStore h(o, journal);
        h.open();
        auto const header511 = randomBlob(rng, 32, 64);
        auto const tx512 = randomBlob(rng, 32, 64);
        auto const header512 = randomBlob(rng, 32, 64);
        BEAST_EXPECT(
            h.append(hotLEDGER, keyOf(511, 1), makeSlice(header511), 511));
        // Ledger 512's transaction tree, flushed before its header.
        BEAST_EXPECT(
            h.append(hotTRANSACTION_NODE, keyOf(512, 2), makeSlice(tx512), 0));
        BEAST_EXPECT(
            h.append(hotLEDGER, keyOf(512, 1), makeSlice(header512), 512));
        BEAST_EXPECT(h.stats().unsequenced == 1);
        BEAST_EXPECT((h.segments() == std::vector<std::uint32_t>{256, 512}));

        // Expiring everything before 512 keeps 512's header and its tree.
        BEAST_EXPECT(h.expireBefore(512) == 1);
        BEAST_EXPECT(!h.fetch(keyOf(511, 1)));
        BEAST_EXPECT(h.fetch(keyOf(512, 1)));
        auto const obj = h.fetch(keyOf(512, 2));
        BEAST_EXPECT(obj && obj->getData() == tx512);

        // The guess does not advance the newest history, on reopen either.
        h.close();
        HistorySegmentStore h2(o, journal);
        h2.open();
        BEAST_EXPECT(h2.fetch(keyOf(512, 2)));
        BEAST_EXPECT(
            h2.append(hotTRANSACTION_NODE, keyOf(513, 2), makeSlice(tx512), 0));
        BEAST_EXPECT((h2.segments() == std::vector<std::uint32_t>{512, 768}));
    }

    void
    testTxTreesOutliveExpiry()
    {
        testcase("type=flat: unflushed transaction trees outlive expiry");
        using namespace test::jtx;
        beast::temp_dir dir;
        auto cfg = flatConfig(envconfig(), dir.file("flatdb"));
        // Not a multiple of segment_ledgers (4): ledgers at segment
        // boundaries are often not flush targets.
        cfg->section(ConfigSection::nodeDatabase()).set("flush_ledgers", "5");
        Env env(*this, std::move(cfg));
        auto* flat = dynamic_cast<DatabaseFlatImp*>(&env.app().getNodeStore());
        if (!BEAST_EXPECT(flat))
            return;
        auto const& history = flat->historyStore();

        Account const alice{"alice"};
        Account const bob{"bob"};
        env.fund(XRP(10000), alice, bob);
        env.close();

        // Every ledger header still in history keeps its transaction tree.
        std::size_t checked = 0;
        std::vector<std::uint32_t> broken;
        for (int i = 0; i < 48; ++i)
        {
            env(pay(alice, bob, XRP(1)));
            env.close();
            env.app().getSHAMapStore().rendezvous();

            std::vector<LedgerInfo> headers;
            history.forEach([&](std::shared_ptr<NodeObject> o) {
                if (o->getType() == hotLEDGER)
                    headers.push_back(
                        deserializePrefixedHeader(makeSlice(o->getData())));
            });
            for (auto const& info : headers)
            {
                if (info.txHash.isZero())
                    continue;
                ++checked;
                if (!history.fetch(info.txHash))
                    broken.push_back(info.seq);
            }
        }
        BEAST_EXPECT(checked > 0);
        BEAST_EXPECTS(
            broken.empty(),
            "transaction tree of ledger " +
                std::to_string(broken.empty() ? 0 : broken.front()) +
                " expired before its header");
        auto const s = flat->stats();
        BEAST_EXPECT(s.history.segmentsUnlinked > 0);
        // Every producer passed the ledger's sequence.
        BEAST_EXPECT(s.history.unsequenced == 0);
    }

public:
    void
    run() override
    {
        testStateStore();
        testStateCrashRecovery();
        testRecoverySyncsLog();
        testStateBulkReplace();
        testStateGuards();
        testRebuild();
        testHistorySegments();
        testHistoryGuards();
        testHistoryRescanSync();
        testHistoryUnsequenced();
        testLedgerLifecycle();
        testTxTreesOutliveExpiry();
        testLoad();
    }
};

BEAST_DEFINE_TESTSUITE(FlatState, NodeStore, ripple);

}  // namespace NodeStore
}  // namespace ripple
