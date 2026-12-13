//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2015 Ripple Labs Inc.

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

#include <test/unit_test/SuiteJournal.h>
#include <xrpld/shamap/LargeLeafStore.h>
#include <xrpld/shamap/SHAMapAccountStateLeafNode.h>
#include <xrpld/shamap/SHAMapItem.h>
#include <xrpl/basics/BasicConfig.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/beast/utility/temp_dir.h>

#include <boost/filesystem.hpp>

#include <atomic>
#include <thread>
#include <vector>

namespace ripple {
namespace tests {

class LargeLeafStore_test : public beast::unit_test::suite
{
    static uint256
    key(std::uint32_t i)
    {
        uint256 k;
        k = i;
        return k;
    }

    static std::shared_ptr<SHAMapTreeNode>
    leaf(std::uint32_t i, std::size_t size = 64)
    {
        Blob data(size, static_cast<std::uint8_t>(i));
        return std::make_shared<SHAMapAccountStateLeafNode>(
            make_shamapitem(key(i), makeSlice(data)), 0);
    }

    static Blob
    bytes(std::size_t size, std::uint32_t seed)
    {
        Blob b(size);
        for (std::size_t i = 0; i < size; ++i)
            b[i] = static_cast<std::uint8_t>((i * 131 + seed * 7) & 0xff);
        return b;
    }

    void
    testSetup()
    {
        testcase("setup reads [node_db]");
        using S = LargeLeafStore;

        {
            Section none("node_db");
            auto const s = S::setup(none, "/db", false);
            BEAST_EXPECT(s.hotKeys == S::defaultHotKeys);
            BEAST_EXPECT(s.hotKeys == 10000);
            // Not a null backend: no spill file.
            BEAST_EXPECT(s.spillDir.empty());
        }
        {
            Section sec("node_db");
            sec.set("hot_key_cache", "250");
            sec.set("path", "/var/node");
            sec.set("large_leaf_spill_path", "/spill");
            auto const s = S::setup(sec, "/db", false);
            BEAST_EXPECT(s.hotKeys == 250);
            BEAST_EXPECT(s.spillDir.empty());
        }
        {
            Section sec("node_db");
            sec.set("hot_key_cache", "0");
            BEAST_EXPECT(S::setup(sec, "", true).hotKeys == 0);
        }
        {
            Section sec("node_db");
            sec.set("hot_key_cache", std::to_string(S::maxHotKeys));
            BEAST_EXPECT(S::setup(sec, "", false).hotKeys == S::maxHotKeys);
        }
        for (auto const bad :
             {"abc",
              "-1",
              "",
              "12x",
              "1.5",
              " 5",
              "10000001",
              "99999999999999999999999"})
        {
            Section sec("node_db");
            sec.set("hot_key_cache", bad);
            bool threw = false;
            try
            {
                (void)S::setup(sec, "", false);
            }
            catch (std::runtime_error const& e)
            {
                threw = std::string(e.what()).find("hot_key_cache") !=
                    std::string::npos;
            }
            BEAST_EXPECTS(threw, bad);
        }

        // Spill directory, null backend only: large_leaf_spill_path, then
        // [node_db] path, then [database_path].
        {
            Section sec("node_db");
            sec.set("path", "/var/node");
            sec.set("large_leaf_spill_path", "/spill");
            BEAST_EXPECT(S::setup(sec, "/db", true).spillDir == "/spill");
        }
        {
            Section sec("node_db");
            sec.set("path", "/var/node");
            BEAST_EXPECT(S::setup(sec, "/db", true).spillDir == "/var/node");
        }
        {
            Section sec("node_db");
            BEAST_EXPECT(S::setup(sec, "/db", true).spillDir == "/db");
            BEAST_EXPECT(S::setup(sec, "", true).spillDir.empty());
        }
    }

    void
    testHotCache(beast::Journal j)
    {
        testcase("hot-key cache");

        LargeLeafStore store({3, ""}, j);
        BEAST_EXPECT(store.hotCapacity() == 3);
        BEAST_EXPECT(!store.canSpill());

        BEAST_EXPECT(!store.hot(key(1)));
        BEAST_EXPECT(store.stats().hotMisses == 1);

        auto const n1 = leaf(1);
        store.remember(key(1), n1);
        store.remember(key(2), leaf(2));
        store.remember(key(3), leaf(3));
        BEAST_EXPECT(store.hotSize() == 3);

        // A hit returns the same node and makes it most recent.
        BEAST_EXPECT(store.hot(key(1)) == n1);
        BEAST_EXPECT(store.stats().hotHits == 1);

        // At the cap, the least recently used (2) goes.
        store.remember(key(4), leaf(4));
        BEAST_EXPECT(store.hotSize() == 3);
        BEAST_EXPECT(store.stats().hotEvictions == 1);
        BEAST_EXPECT(!store.hot(key(2)));
        BEAST_EXPECT(store.hot(key(1)));
        BEAST_EXPECT(store.hot(key(3)));
        BEAST_EXPECT(store.hot(key(4)));

        // Remembering a key again replaces its node, without growing.
        auto const n1b = leaf(1, 99);
        store.remember(key(1), n1b);
        BEAST_EXPECT(store.hotSize() == 3);
        BEAST_EXPECT(store.hot(key(1)) == n1b);

        // An evicted node is not kept alive by the cache.
        std::weak_ptr<SHAMapTreeNode> weak;
        {
            auto n5 = leaf(5);
            weak = n5;
            store.remember(key(5), std::move(n5));
        }
        BEAST_EXPECT(!weak.expired());
        for (std::uint32_t i = 10; i < 13; ++i)
            store.remember(key(i), leaf(i));
        BEAST_EXPECT(weak.expired());
        BEAST_EXPECT(store.hotSize() == 3);

        // Null nodes are ignored.
        store.remember(key(20), nullptr);
        BEAST_EXPECT(!store.hot(key(20)));
    }

    void
    testHotCacheOff(beast::Journal j)
    {
        testcase("hot-key cache of 0 is off");

        LargeLeafStore store({0, ""}, j);
        BEAST_EXPECT(store.hotCapacity() == 0);
        auto const n = leaf(1);
        store.remember(key(1), n);
        BEAST_EXPECT(store.hotSize() == 0);
        BEAST_EXPECT(!store.hot(key(1)));
        BEAST_EXPECT(n.use_count() == 1);
        auto const s = store.stats();
        BEAST_EXPECT(s.hotHits == 0 && s.hotEvictions == 0);
    }

    void
    testHotCacheThreads(beast::Journal j)
    {
        testcase("hot-key cache from many threads");

        constexpr std::size_t cap = 64;
        constexpr int threads = 8;
        constexpr int rounds = 4000;
        LargeLeafStore store({cap, ""}, j);
        std::vector<std::shared_ptr<SHAMapTreeNode>> nodes;
        for (std::uint32_t i = 0; i < 256; ++i)
            nodes.push_back(leaf(i));

        std::atomic<int> wrong{0};
        std::atomic<std::uint64_t> lookups{0};
        std::vector<std::thread> pool;
        for (int t = 0; t < threads; ++t)
        {
            pool.emplace_back([&, t] {
                std::uint32_t x = 2654435761u * (t + 1);
                for (int r = 0; r < rounds; ++r)
                {
                    x = x * 1664525u + 1013904223u;
                    auto const i = (x >> 8) % nodes.size();
                    if (r % 2)
                    {
                        store.remember(key(i), nodes[i]);
                    }
                    else
                    {
                        ++lookups;
                        if (auto const n = store.hot(key(i));
                            n && n != nodes[i])
                            ++wrong;
                    }
                    if (store.hotSize() > cap)
                        ++wrong;
                }
            });
        }
        for (auto& th : pool)
            th.join();

        auto const s = store.stats();
        BEAST_EXPECT(wrong == 0);
        BEAST_EXPECT(store.hotSize() <= cap);
        BEAST_EXPECT(s.hotHits + s.hotMisses == lookups);
        BEAST_EXPECT(s.hotHits > 0 && s.hotEvictions > 0);
    }

    void
    testSpill(beast::Journal j)
    {
        testcase("spill file");

        beast::temp_dir td;
        LargeLeafStore store({0, td.path()}, j);
        BEAST_EXPECT(store.canSpill());
        // Unlinked as soon as it is open: nothing is left behind.
        BEAST_EXPECT(
            !boost::filesystem::exists(td.file(LargeLeafStore::spillFileName)));

        auto const a = bytes(46733, 1);
        auto const b = bytes(4097, 2);
        BEAST_EXPECT(!store.spilled(key(1)));
        BEAST_EXPECT(!store.readSpill(key(1)));
        BEAST_EXPECT(store.spill(key(1), makeSlice(a)));
        BEAST_EXPECT(store.spill(key(2), makeSlice(b)));
        BEAST_EXPECT(store.spilled(key(1)) && store.spilled(key(2)));
        BEAST_EXPECT(store.readSpill(key(1)) == a);
        BEAST_EXPECT(store.readSpill(key(2)) == b);

        // The same hash again keeps the first copy (same hash, same bytes).
        auto const other = bytes(5000, 3);
        BEAST_EXPECT(store.spill(key(1), makeSlice(other)));
        BEAST_EXPECT(store.readSpill(key(1)) == a);
        auto const s = store.stats();
        BEAST_EXPECT(s.spillWrites == 2);
        BEAST_EXPECT(s.spillBytes == a.size() + b.size());
        BEAST_EXPECT(s.spillReads == 3);

        BEAST_EXPECT(!store.spill(key(3), Slice{}));
        BEAST_EXPECT(!store.spilled(key(3)));
    }

    void
    testSpillThreads(beast::Journal j)
    {
        testcase("spill file from many threads");

        beast::temp_dir td;
        LargeLeafStore store({0, td.path()}, j);
        constexpr int threads = 6;
        constexpr int perThread = 60;
        auto sizeOf = [](std::uint32_t i) { return 4097 + (i * 977) % 50000; };

        std::atomic<int> failed{0};
        std::vector<std::thread> pool;
        for (int t = 0; t < threads; ++t)
        {
            pool.emplace_back([&, t] {
                for (int n = 0; n < perThread; ++n)
                {
                    // Every thread writes key n of its own range and a
                    // shared key everyone races for.
                    std::uint32_t const own = 1000 + t * perThread + n;
                    std::uint32_t const shared = n;
                    if (!store.spill(
                            key(own), makeSlice(bytes(sizeOf(own), own))))
                        ++failed;
                    if (!store.spill(
                            key(shared),
                            makeSlice(bytes(sizeOf(shared), shared))))
                        ++failed;
                    auto const back = store.readSpill(key(own));
                    if (!back || *back != bytes(sizeOf(own), own))
                        ++failed;
                }
            });
        }
        for (auto& th : pool)
            th.join();

        BEAST_EXPECT(failed == 0);
        int bad = 0;
        for (int t = 0; t < threads; ++t)
            for (int n = 0; n < perThread; ++n)
            {
                std::uint32_t const own = 1000 + t * perThread + n;
                if (store.readSpill(key(own)) != bytes(sizeOf(own), own))
                    ++bad;
            }
        for (std::uint32_t n = 0; n < perThread; ++n)
            if (store.readSpill(key(n)) != bytes(sizeOf(n), n))
                ++bad;
        BEAST_EXPECT(bad == 0);
        BEAST_EXPECT(
            store.stats().spillWrites ==
            static_cast<std::uint64_t>(threads * perThread + perThread));
    }

    void
    testNoSpill(beast::Journal j)
    {
        testcase("no spill file");

        {
            LargeLeafStore store({0, ""}, j);
            BEAST_EXPECT(!store.canSpill());
            auto const a = bytes(5000, 1);
            BEAST_EXPECT(!store.spill(key(1), makeSlice(a)));
            BEAST_EXPECT(!store.spilled(key(1)));
            BEAST_EXPECT(!store.readSpill(key(1)));
        }
        {
            beast::temp_dir td;
            // A directory that does not exist: logged, and large leaves stay
            // in memory.
            LargeLeafStore store({0, td.path() + "/missing/dir"}, j);
            BEAST_EXPECT(!store.canSpill());
            auto const a = bytes(5000, 1);
            BEAST_EXPECT(!store.spill(key(1), makeSlice(a)));
        }
    }

public:
    void
    run() override
    {
        test::SuiteJournal journal("LargeLeafStore_test", *this);
        testSetup();
        testHotCache(journal);
        testHotCacheOff(journal);
        testHotCacheThreads(journal);
        testSpill(journal);
        testSpillThreads(journal);
        testNoSpill(journal);
    }
};

BEAST_DEFINE_TESTSUITE(LargeLeafStore, shamap, ripple);

}  // namespace tests
}  // namespace ripple
