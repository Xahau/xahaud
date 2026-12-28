//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2026 Ripple Labs Inc.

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

#include <test/nodestore/TestBase.h>
#include <test/unit_test/SuiteJournal.h>
#include <xrpld/nodestore/DummyScheduler.h>
#include <xrpld/nodestore/Manager.h>
#include <xrpl/beast/utility/temp_dir.h>
#include <boost/filesystem.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <fstream>
#include <set>
#include <thread>

#if defined(__linux__) || defined(__APPLE__)

namespace ripple {
namespace NodeStore {

// Tests what is particular to the mmap backend: index growth, segment
// boundaries, lock-free readers, and what an unclean shutdown leaves behind.
// The generic Backend and Database suites cover the rest.
class MmapBackend_test : public TestBase
{
    // A tiny initial index and 1 MiB segments, so that a few thousand
    // objects go through many index rebuilds and segment boundaries.
    static Section
    makeParams(std::string const& path, int initialSlots = 1024)
    {
        Section params;
        params.set("type", "mmap");
        params.set("path", path);
        params.set("mmap_initial_slots", std::to_string(initialSlots));
        params.set("mmap_segment_mb", "1");
        return params;
    }

    static std::unique_ptr<Backend>
    makeBackend(Section const& params, Scheduler& scheduler, beast::Journal j)
    {
        auto backend = Manager::instance().make_Backend(
            params, megabytes(4), scheduler, j);
        backend->open();
        return backend;
    }

    static std::size_t
    countObjects(Backend& backend)
    {
        std::size_t n = 0;
        backend.for_each([&n](std::shared_ptr<NodeObject>) { ++n; });
        return n;
    }

    Status
    fetchOne(
        Backend& backend,
        std::shared_ptr<NodeObject> const& expected,
        bool check = true)
    {
        std::shared_ptr<NodeObject> object;
        auto const status =
            backend.fetch(expected->getHash().cbegin(), &object);
        if (check && status == ok)
            BEAST_EXPECT(object && isSame(object, expected));
        return status;
    }

    // Flip the first payload byte of an object's record in a data file.
    void
    damageRecord(
        std::string const& datPath,
        std::shared_ptr<NodeObject> const& object)
    {
        std::vector<char> bytes;
        {
            std::ifstream in(datPath, std::ios::binary);
            bytes.assign(
                std::istreambuf_iterator<char>(in),
                std::istreambuf_iterator<char>());
        }
        auto const& hash = object->getHash();
        auto const it = std::search(
            bytes.begin(),
            bytes.end(),
            reinterpret_cast<char const*>(hash.cbegin()),
            reinterpret_cast<char const*>(hash.cend()));
        if (!BEAST_EXPECT(it != bytes.end()))
            return;
        // key[32] size:u32 reserved:u32 check:u64, then the payload
        auto const pos = (it - bytes.begin()) + 48;
        if (!BEAST_EXPECT(pos < static_cast<std::ptrdiff_t>(bytes.size())))
            return;
        std::fstream out(
            datPath, std::ios::binary | std::ios::in | std::ios::out);
        out.seekp(pos);
        out.put(static_cast<char>(bytes[pos] ^ 0x5a));
    }

    // Put a reference that is nowhere near the data file in the first empty
    // slot of the first index table.
    void
    plantWildReference(std::string const& idxPath)
    {
        std::fstream idx(
            idxPath, std::ios::binary | std::ios::in | std::ios::out);
        // The table starts at 1 MiB; a slot is tag:u64 ref:u64
        std::streamoff pos = 1024 * 1024;
        std::uint64_t slot[2];
        for (;; pos += sizeof(slot))
        {
            idx.seekg(pos);
            idx.read(reinterpret_cast<char*>(slot), sizeof(slot));
            if (!BEAST_EXPECT(idx.good()))
                return;
            if (slot[1] == 0)
                break;
        }
        // 8-byte aligned, and wraps around when a header size is added
        slot[1] = ~std::uint64_t{7};
        idx.seekp(pos);
        idx.write(reinterpret_cast<char const*>(slot), sizeof(slot));
        idx.close();
        BEAST_EXPECT(!idx.fail());
    }

public:
    void
    testGrowth()
    {
        testcase("index growth, segments and reopen");

        DummyScheduler scheduler;
        test::SuiteJournal journal("MmapBackend_test", *this);
        beast::temp_dir dir;
        auto const params = makeParams(dir.path());

        // ~20 MB of payload: twenty segments and six doublings of the index.
        auto batch = createPredictableBatch(20000, 1);
        auto const absent = createPredictableBatch(500, 2);

        {
            auto backend = makeBackend(params, scheduler, journal);
            storeBatch(*backend, batch);

            Batch copy;
            fetchCopyOfBatch(*backend, &copy, batch);
            BEAST_EXPECT(areBatchesEqual(batch, copy));
            fetchMissing(*backend, absent);

            // Storing the same objects again must not add anything.
            backend->storeBatch(batch);
            BEAST_EXPECT(countObjects(*backend) == batch.size());

            // An object that cannot fit in a segment is refused, and the
            // store keeps working afterwards.
            {
                Blob big(900 * 1024);
                beast::xor_shift_engine rng(3);
                beast::rngfill(big.data(), big.size(), rng);
                uint256 hash;
                beast::rngfill(hash.begin(), hash.size(), rng);
                try
                {
                    backend->store(NodeObject::createObject(
                        hotACCOUNT_NODE, std::move(big), hash));
                    fail("oversized object should be refused");
                }
                catch (std::runtime_error const&)
                {
                    pass();
                }
                BEAST_EXPECT(fetchOne(*backend, batch.front()) == ok);
            }
        }

        {
            auto backend = makeBackend(params, scheduler, journal);
            Batch copy;
            fetchCopyOfBatch(*backend, &copy, batch);
            BEAST_EXPECT(areBatchesEqual(batch, copy));
            fetchMissing(*backend, absent);
            BEAST_EXPECT(countObjects(*backend) == batch.size());

            // And it still takes writes after a reopen.
            storeBatch(*backend, absent);
            copy.clear();
            fetchCopyOfBatch(*backend, &copy, absent);
            BEAST_EXPECT(areBatchesEqual(absent, copy));
        }
    }

    void
    testGrowthDuringForEach()
    {
        testcase("index growth during for_each");

        DummyScheduler scheduler;
        test::SuiteJournal journal("MmapBackend_test", *this);
        beast::temp_dir dir;
        auto backend = makeBackend(makeParams(dir.path()), scheduler, journal);

        // Few enough objects that the initial index has not grown yet.
        auto const before = createPredictableBatch(400, 21);
        auto const during = createPredictableBatch(4000, 22);
        storeBatch(*backend, before);

        // The maintenance thread can replace the index during a walk, for
        // example to catch up on growth right after open(). Force that from
        // the callback: these stores only return once the index has grown,
        // and the commit then disposes of the tables that were replaced.
        std::set<uint256> seen;
        backend->for_each([&](std::shared_ptr<NodeObject> object) {
            if (seen.empty())
            {
                storeBatch(*backend, during);
                BEAST_EXPECT(backend->syncDurable());
            }
            seen.insert(object->getHash());
        });
        for (auto const& object : before)
            BEAST_EXPECT(seen.count(object->getHash()) == 1);

        BEAST_EXPECT(backend->syncDurable());
        BEAST_EXPECT(countObjects(*backend) == before.size() + during.size());
    }

    void
    testConcurrency()
    {
        testcase("concurrent readers and writers");

        DummyScheduler scheduler;
        test::SuiteJournal journal("MmapBackend_test", *this);
        beast::temp_dir dir;
        auto backend = makeBackend(makeParams(dir.path()), scheduler, journal);

        constexpr int writers = 4;
        constexpr int readers = 4;
        constexpr int perWriter = 4000;

        // Each writer has its own objects, and all of them also store one
        // shared set, so the same key arrives from several threads at once.
        std::vector<Batch> own;
        for (int w = 0; w < writers; ++w)
            own.push_back(createPredictableBatch(perWriter, 100 + w));
        auto const shared = createPredictableBatch(perWriter, 99);

        std::vector<std::atomic<int>> stored(writers);
        std::atomic<bool> done{false};
        std::atomic<std::uint64_t> reads{0};
        std::atomic<std::uint64_t> bad{0};

        std::vector<std::thread> threads;
        for (int w = 0; w < writers; ++w)
        {
            threads.emplace_back([&, w] {
                try
                {
                    for (int i = 0; i < perWriter; ++i)
                    {
                        backend->store(own[w][i]);
                        stored[w].store(i + 1, std::memory_order_release);
                        backend->store(shared[i]);
                    }
                }
                catch (std::exception const&)
                {
                    ++bad;
                }
            });
        }
        for (int r = 0; r < readers; ++r)
        {
            threads.emplace_back([&, r] {
                beast::xor_shift_engine rng(1000 + r);
                while (!done.load(std::memory_order_acquire))
                {
                    auto const w = rand_int(rng, writers - 1);
                    auto const n = stored[w].load(std::memory_order_acquire);
                    if (n == 0)
                        continue;
                    // Anything a writer has finished storing must be
                    // there, whatever the index is doing underneath.
                    auto const& expected =
                        own[w][n > 1 ? rand_int(rng, n - 1) : 0];
                    std::shared_ptr<NodeObject> object;
                    if (backend->fetch(expected->getHash().cbegin(), &object) !=
                            ok ||
                        !object || !isSame(object, expected))
                        ++bad;
                    ++reads;
                }
            });
        }
        for (int w = 0; w < writers; ++w)
            threads[w].join();
        done = true;
        for (int r = 0; r < readers; ++r)
            threads[writers + r].join();

        BEAST_EXPECT(bad == 0);
        BEAST_EXPECT(reads > 0);

        for (auto const& batch : own)
        {
            Batch copy;
            fetchCopyOfBatch(*backend, &copy, batch);
            BEAST_EXPECT(areBatchesEqual(batch, copy));
        }
        Batch copy;
        fetchCopyOfBatch(*backend, &copy, shared);
        BEAST_EXPECT(areBatchesEqual(shared, copy));
        BEAST_EXPECT(countObjects(*backend) == (writers + 1) * perWriter);
    }

    void
    testRecovery()
    {
        testcase("unclean shutdown and damaged records");

        using namespace boost::filesystem;
        DummyScheduler scheduler;
        test::SuiteJournal journal("MmapBackend_test", *this);
        beast::temp_dir live;
        beast::temp_dir crashed;

        auto const committed = createPredictableBatch(500, 7);
        auto const uncommitted = createPredictableBatch(500, 8);

        {
            // The only commit is the explicit barrier: no periodic ones,
            // and an index big enough that it never grows (growing commits).
            auto params = makeParams(live.path(), 4096);
            params.set("mmap_sync_interval_ms", "0");
            auto backend = makeBackend(params, scheduler, journal);
            storeBatch(*backend, committed);
            BEAST_EXPECT(backend->syncDurable());
            storeBatch(*backend, uncommitted);

            // What the disk would hold if the machine died here and every
            // page happened to have been written out: all the data, but a
            // superblock that only vouches for the first batch.
            for (auto const name : {"mmap.dat", "mmap.idx"})
                copy_file(live.file(name), crashed.file(name));
        }

        // Tear some of the unvouched records, as a real crash would, and
        // damage one record that had been committed.
        auto const datPath = crashed.file("mmap.dat");
        for (int i = 0; i < 10; ++i)
            damageRecord(datPath, uncommitted[i]);
        damageRecord(datPath, committed[0]);
        // And leave a slot of garbage in the index.
        plantWildReference(crashed.file("mmap.idx"));

        auto const params = makeParams(crashed.path());
        auto const checkRecovered = [&](Backend& backend) {
            // Committed data survives; damage to it is reported as such.
            BEAST_EXPECT(fetchOne(backend, committed[0]) == dataCorrupt);
            for (std::size_t i = 1; i < committed.size(); ++i)
                BEAST_EXPECT(fetchOne(backend, committed[i]) == ok);

            // Torn records from the crash window were simply never stored;
            // whole ones are kept even though no commit vouched for them.
            for (std::size_t i = 0; i < uncommitted.size(); ++i)
                BEAST_EXPECT(
                    fetchOne(backend, uncommitted[i]) ==
                    (i < 10 ? notFound : ok));
            BEAST_EXPECT(
                countObjects(backend) ==
                committed.size() + uncommitted.size() - 11);
        };
        {
            // Recovery runs here.
            auto backend = makeBackend(params, scheduler, journal);
            checkRecovered(*backend);
        }
        // What recovery decided was itself written down.
        BEAST_EXPECT(
            file_size(crashed.file("mmap.dat")) <
            file_size(live.file("mmap.dat")) + 1024 * 1024);
        {
            auto backend = makeBackend(params, scheduler, journal);
            checkRecovered(*backend);

            // Storing them again heals both kinds.
            storeBatch(*backend, committed);
            storeBatch(*backend, uncommitted);
            for (auto const& batch : {committed, uncommitted})
            {
                Batch copy;
                fetchCopyOfBatch(*backend, &copy, batch);
                BEAST_EXPECT(areBatchesEqual(batch, copy));
            }
            BEAST_EXPECT(
                countObjects(*backend) ==
                committed.size() + uncommitted.size());
        }
        {
            auto backend = makeBackend(params, scheduler, journal);
            for (auto const& batch : {committed, uncommitted})
            {
                Batch copy;
                fetchCopyOfBatch(*backend, &copy, batch);
                BEAST_EXPECT(areBatchesEqual(batch, copy));
            }
            BEAST_EXPECT(
                countObjects(*backend) ==
                committed.size() + uncommitted.size());
        }
    }

    void
    testLifecycle()
    {
        testcase("lifecycle and configuration");

        using namespace boost::filesystem;
        DummyScheduler scheduler;
        test::SuiteJournal journal("MmapBackend_test", *this);
        beast::temp_dir dir;
        auto const batch = createPredictableBatch(100, 11);

        // setDeletePath only marks: a rotated-out backend is still read by
        // other threads until its last reference goes away.
        {
            auto const sub = dir.file("deleted");
            auto backend = makeBackend(makeParams(sub), scheduler, journal);
            storeBatch(*backend, batch);
            backend->setDeletePath();
            BEAST_EXPECT(backend->isOpen());
            BEAST_EXPECT(fetchOne(*backend, batch.front()) == ok);
            backend.reset();
            BEAST_EXPECT(!exists(sub));
        }

        // close() leaves an object that answers but holds nothing.
        {
            auto backend =
                makeBackend(makeParams(dir.file("closed")), scheduler, journal);
            storeBatch(*backend, batch);
            backend->close();
            BEAST_EXPECT(!backend->isOpen());
            BEAST_EXPECT(fetchOne(*backend, batch.front()) == notFound);
            BEAST_EXPECT(countObjects(*backend) == 0);
            BEAST_EXPECT(!backend->syncDurable());
            backend->open();
            BEAST_EXPECT(fetchOne(*backend, batch.front()) == ok);
        }

        // Opening without permission to create.
        try
        {
            auto backend = Manager::instance().make_Backend(
                makeParams(dir.file("missing")),
                megabytes(4),
                scheduler,
                journal);
            backend->open(false);
            fail("open of a missing database should throw");
        }
        catch (std::runtime_error const&)
        {
            pass();
        }

        // A data file without its index is never silently replaced.
        {
            auto const sub = dir.file("orphan");
            {
                auto backend = makeBackend(makeParams(sub), scheduler, journal);
                storeBatch(*backend, batch);
            }
            remove(path(sub) / "mmap.idx");
            try
            {
                makeBackend(makeParams(sub), scheduler, journal);
                fail("open without mmap.idx should throw");
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
        }

        for (auto const& [key, value] :
             {std::pair{"mmap_segment_mb", "3"},
              std::pair{"mmap_initial_slots", "5"},
              std::pair{"mmap_sync_interval_ms", "-1"}})
        {
            auto params = makeParams(dir.file("badconfig"));
            params.set(key, value);
            try
            {
                Manager::instance().make_Backend(
                    params, megabytes(4), scheduler, journal);
                fail(std::string("invalid ") + key + " should throw");
            }
            catch (std::runtime_error const&)
            {
                pass();
            }
        }
    }

    void
    run() override
    {
        testGrowth();
        testGrowthDuringForEach();
        testConcurrency();
        testRecovery();
        testLifecycle();
    }
};

BEAST_DEFINE_TESTSUITE(MmapBackend, NodeStore, ripple);

}  // namespace NodeStore
}  // namespace ripple

#endif  // defined(__linux__) || defined(__APPLE__)
