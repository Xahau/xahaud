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

#include <test/unit_test/SuiteJournal.h>
#include <xrpl/basics/TaggedCache.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/clock/manual_clock.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/protocol/Protocol.h>
#include <atomic>
#include <thread>
#include <vector>

namespace ripple {

/*
I guess you can put some items in, make sure they're still there. Let some
time pass, make sure they're gone. Keep a strong pointer to one of them, make
sure you can still find it even after time passes. Create two objects with
the same key, canonicalize them both and make sure you get the same object.
Put an object in but keep a strong pointer to it, advance the clock a lot,
then canonicalize a new object with the same key, make sure you get the
original object.
*/

class TaggedCache_test : public beast::unit_test::suite
{
public:
    void
    testBasic()
    {
        using namespace std::chrono_literals;
        using namespace beast::severities;
        test::SuiteJournal journal("TaggedCache_test", *this);

        TestStopwatch clock;
        clock.set(0);

        using Key = LedgerIndex;
        using Value = std::string;
        using Cache = TaggedCache<Key, Value>;

        Cache c("test", 1, 1s, clock, journal);

        // Insert an item, retrieve it, and age it so it gets purged.
        {
            BEAST_EXPECT(c.getCacheSize() == 0);
            BEAST_EXPECT(c.getTrackSize() == 0);
            BEAST_EXPECT(!c.insert(1, "one"));
            BEAST_EXPECT(c.getCacheSize() == 1);
            BEAST_EXPECT(c.getTrackSize() == 1);

            {
                std::string s;
                BEAST_EXPECT(c.retrieve(1, s));
                BEAST_EXPECT(s == "one");
            }

            ++clock;
            c.sweep();
            BEAST_EXPECT(c.getCacheSize() == 0);
            BEAST_EXPECT(c.getTrackSize() == 0);
        }

        // Insert an item, maintain a strong pointer, age it, and
        // verify that the entry still exists.
        {
            BEAST_EXPECT(!c.insert(2, "two"));
            BEAST_EXPECT(c.getCacheSize() == 1);
            BEAST_EXPECT(c.getTrackSize() == 1);

            {
                auto p = c.fetch(2);
                BEAST_EXPECT(p != nullptr);
                ++clock;
                c.sweep();
                BEAST_EXPECT(c.getCacheSize() == 0);
                BEAST_EXPECT(c.getTrackSize() == 1);
            }

            // Make sure its gone now that our reference is gone
            ++clock;
            c.sweep();
            BEAST_EXPECT(c.getCacheSize() == 0);
            BEAST_EXPECT(c.getTrackSize() == 0);
        }

        // Insert the same key/value pair and make sure we get the same result
        {
            BEAST_EXPECT(!c.insert(3, "three"));

            {
                auto const p1 = c.fetch(3);
                auto p2 = std::make_shared<Value>("three");
                c.canonicalize_replace_client(3, p2);
                BEAST_EXPECT(p1.get() == p2.get());
            }
            ++clock;
            c.sweep();
            BEAST_EXPECT(c.getCacheSize() == 0);
            BEAST_EXPECT(c.getTrackSize() == 0);
        }

        // Put an object in but keep a strong pointer to it, advance the clock a
        // lot, then canonicalize a new object with the same key, make sure you
        // get the original object.
        {
            // Put an object in
            BEAST_EXPECT(!c.insert(4, "four"));
            BEAST_EXPECT(c.getCacheSize() == 1);
            BEAST_EXPECT(c.getTrackSize() == 1);

            {
                // Keep a strong pointer to it
                auto const p1 = c.fetch(4);
                BEAST_EXPECT(p1 != nullptr);
                BEAST_EXPECT(c.getCacheSize() == 1);
                BEAST_EXPECT(c.getTrackSize() == 1);
                // Advance the clock a lot
                ++clock;
                c.sweep();
                BEAST_EXPECT(c.getCacheSize() == 0);
                BEAST_EXPECT(c.getTrackSize() == 1);
                // Canonicalize a new object with the same key
                auto p2 = std::make_shared<std::string>("four");
                BEAST_EXPECT(c.canonicalize_replace_client(4, p2));
                BEAST_EXPECT(c.getCacheSize() == 1);
                BEAST_EXPECT(c.getTrackSize() == 1);
                // Make sure we get the original object
                BEAST_EXPECT(p1.get() == p2.get());
            }

            ++clock;
            c.sweep();
            BEAST_EXPECT(c.getCacheSize() == 0);
            BEAST_EXPECT(c.getTrackSize() == 0);
        }
    }

    void
    testFetchHandlerAndLifecycle()
    {
        using namespace std::chrono_literals;
        test::SuiteJournal journal("TaggedCache_test", *this);

        TestStopwatch clock;
        clock.set(0);

        using Key = LedgerIndex;
        using Value = std::string;
        using Cache = TaggedCache<Key, Value>;

        Cache c("lifecycle", 16, 2s, clock, journal);

        // CachedSLEs-style fetch with handler
        int handlerCalls = 0;
        auto p1 = c.fetch(10, [&]() {
            ++handlerCalls;
            return std::make_shared<Value>("ten");
        });
        BEAST_EXPECT(p1 && *p1 == "ten");
        BEAST_EXPECT(handlerCalls == 1);
        BEAST_EXPECT(c.getCacheSize() == 1);
        BEAST_EXPECT(c.getTrackSize() == 1);

        // Second fetch hits cache without calling handler
        auto p2 = c.fetch(10, [&]() {
            ++handlerCalls;
            return std::make_shared<Value>("other");
        });
        BEAST_EXPECT(p2.get() == p1.get());
        BEAST_EXPECT(handlerCalls == 1);
        BEAST_EXPECT(c.getHitRate() > 0.0f);
        BEAST_EXPECT(c.rate() > 0.0);

        // Null handler result does not insert
        auto pNull = c.fetch(11, []() -> std::shared_ptr<Value> { return {}; });
        BEAST_EXPECT(pNull == nullptr);
        BEAST_EXPECT(c.getTrackSize() == 1);

        // Touch refreshes access time so entry survives sweep
        ++clock;
        BEAST_EXPECT(c.fetch(10).get() == p1.get());
        ++clock;
        c.sweep();
        BEAST_EXPECT(c.getCacheSize() == 1);
        BEAST_EXPECT(c.getTrackSize() == 1);

        // del(key, true) drops from cache while preserving weak tracking
        BEAST_EXPECT(c.del(10, true));
        BEAST_EXPECT(c.getCacheSize() == 0);
        BEAST_EXPECT(c.getTrackSize() == 1);
        // Fetching promotes weak entry back to cache
        BEAST_EXPECT(c.fetch(10).get() == p1.get());
        BEAST_EXPECT(c.getCacheSize() == 1);

        // del(key, false) removes from both cache and map
        BEAST_EXPECT(c.del(10, false));
        BEAST_EXPECT(c.getCacheSize() == 0);
        BEAST_EXPECT(c.getTrackSize() == 0);

        // setTargetSize, setTargetAge, getKeys, clear, reset
        c.setTargetSize(1024);
        c.setTargetAge(10s);
        BEAST_EXPECT(c.getTargetAge() == 10s);
        BEAST_EXPECT(!c.insert(100, "a"));
        BEAST_EXPECT(!c.insert(200, "b"));
        BEAST_EXPECT(c.getKeys().size() == 2);
        c.clear();
        BEAST_EXPECT(c.getCacheSize() == 0);
        BEAST_EXPECT(c.getTrackSize() == 0);
        c.reset();
        BEAST_EXPECT(c.rate() == 0.0);
    }

    void
    testConcurrentAccess()
    {
        using namespace std::chrono_literals;
        test::SuiteJournal journal("TaggedCache_test", *this);

        struct SteadyClock : beast::abstract_clock<std::chrono::steady_clock>
        {
            time_point
            now() const override
            {
                return std::chrono::steady_clock::now();
            }
        };

        SteadyClock clock;
        using Cache = TaggedCache<LedgerIndex, std::uint64_t>;
        Cache c("concurrent", 2048, 60s, clock, journal);

        constexpr LedgerIndex NumKeys = 1024;
        for (LedgerIndex k = 0; k < NumKeys; ++k)
            c.insert(k, std::uint64_t{k});

        constexpr int NumThreads = 8;
        constexpr int Iters = 10000;
        std::atomic<bool> start{false};
        std::atomic<int> mismatches{0};
        std::vector<std::thread> threads;
        threads.reserve(NumThreads);

        for (int t = 0; t < NumThreads; ++t)
        {
            threads.emplace_back([&, t]() {
                while (!start.load(std::memory_order_acquire))
                {
                }
                std::uint64_t rng =
                    static_cast<std::uint64_t>(t + 1) * 2654435761ULL;
                for (int i = 0; i < Iters; ++i)
                {
                    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                    LedgerIndex const key =
                        static_cast<LedgerIndex>((rng >> 32) % NumKeys);
                    unsigned const op = static_cast<unsigned>((rng >> 16) % 20);
                    if (op < 14)
                    {
                        if (auto p = c.fetch(key))
                        {
                            if (*p != key)
                                mismatches.fetch_add(
                                    1, std::memory_order_relaxed);
                        }
                    }
                    else if (op < 17)
                    {
                        auto p = std::make_shared<std::uint64_t>(key);
                        c.canonicalize_replace_client(key, p);
                        if (*p != key)
                            mismatches.fetch_add(1, std::memory_order_relaxed);
                    }
                    else if (op == 17)
                    {
                        auto p = c.fetch(key, [key]() {
                            return std::make_shared<std::uint64_t>(key);
                        });
                        if (!p || *p != key)
                            mismatches.fetch_add(1, std::memory_order_relaxed);
                    }
                    else if (op == 18)
                    {
                        c.del(key, true);
                    }
                    else if (i % 500 == 0)
                    {
                        c.sweep();
                    }
                }
            });
        }

        start.store(true, std::memory_order_release);
        for (auto& th : threads)
            th.join();

        BEAST_EXPECT(mismatches.load() == 0);
        BEAST_EXPECT(c.getCacheSize() >= 0);
        BEAST_EXPECT(c.getTrackSize() >= c.getCacheSize());
        BEAST_EXPECT(
            c.getKeys().size() == static_cast<std::size_t>(c.getTrackSize()));
        BEAST_EXPECT(c.getHitRate() > 0.0f);
    }

    void
    run() override
    {
        testBasic();
        testFetchHandlerAndLifecycle();
        testConcurrentAccess();
    }
};

BEAST_DEFINE_TESTSUITE(TaggedCache, common, ripple);

}  // namespace ripple
