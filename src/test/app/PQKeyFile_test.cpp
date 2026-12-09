//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/Xahau/xahaud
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

#include <xrpld/app/misc/PQKeyFile.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/beast/utility/temp_dir.h>
#include <xrpl/protocol/digest.h>

#include <cstdio>
#include <fstream>
#include <thread>
#include <vector>

namespace ripple {

/** The file of recently used post-quantum keys: PQKeyFile. Its contract is
    that it only ever returns bytes with the fingerprint asked for, whatever
    has happened to the file. */
class PQKeyFile_test : public beast::unit_test::suite
{
    // A stand-in for a key: the size of a real one, with distinct content.
    static Blob
    makeKey(std::uint32_t n, std::size_t size = 46592)
    {
        Blob b(size);
        std::uint32_t x = n * 2654435761u + 12345u;
        for (auto& c : b)
        {
            x = x * 1664525u + 1013904223u;
            c = static_cast<std::uint8_t>(x >> 24);
        }
        b[0] = 0x01;
        return b;
    }

    static uint256
    fp(Blob const& key)
    {
        return sha512Half(makeSlice(key));
    }

    beast::Journal const j_{beast::Journal::getNullSink()};

public:
    void
    testBasics()
    {
        testcase("Put, get, miss");
        beast::temp_dir dir;
        std::string const path = dir.file("keys.cache");

        PQKeyFile f{path, 8, j_};
        BEAST_EXPECT(f.isOpen());
        BEAST_EXPECT(f.slots() == 8);
        BEAST_EXPECT(f.size() == 0);

        auto const a = makeKey(1);
        auto const b = makeKey(2);
        BEAST_EXPECT(!f.get(fp(a)));

        f.put(fp(a), makeSlice(a));
        f.put(fp(b), makeSlice(b));
        BEAST_EXPECT(f.size() == 2);

        auto const ra = f.get(fp(a));
        auto const rb = f.get(fp(b));
        BEAST_EXPECT(ra && *ra == a);
        BEAST_EXPECT(rb && *rb == b);
        BEAST_EXPECT(!f.get(fp(makeKey(3))));

        // again: nothing new is written
        auto const writes = f.stats().writes;
        f.put(fp(a), makeSlice(a));
        BEAST_EXPECT(f.stats().writes == writes);
        BEAST_EXPECT(f.size() == 2);

        // too large, or empty: ignored
        Blob const big(PQKeyFile::slotBytes + 1, 7);
        f.put(fp(big), makeSlice(big));
        f.put(uint256{1}, Slice{});
        BEAST_EXPECT(f.size() == 2);

        // a shorter key keeps its own length
        auto const small = makeKey(4, 1000);
        f.put(fp(small), makeSlice(small));
        auto const rs = f.get(fp(small));
        BEAST_EXPECT(rs && *rs == small);
    }

    void
    testPersistence()
    {
        testcase("Reopen");
        beast::temp_dir dir;
        std::string const path = dir.file("keys.cache");

        std::vector<Blob> keys;
        for (std::uint32_t i = 0; i < 5; ++i)
            keys.push_back(makeKey(100 + i));

        {
            PQKeyFile f{path, 8, j_};
            for (auto const& k : keys)
                f.put(fp(k), makeSlice(k));
        }
        {
            PQKeyFile f{path, 8, j_};
            BEAST_EXPECT(f.isOpen());
            BEAST_EXPECT(f.size() == 5);
            for (auto const& k : keys)
            {
                auto const r = f.get(fp(k));
                BEAST_EXPECT(r && *r == k);
            }
        }
        // another geometry: the file is replaced, not misread
        {
            PQKeyFile f{path, 16, j_};
            BEAST_EXPECT(f.isOpen());
            BEAST_EXPECT(f.size() == 0);
            BEAST_EXPECT(!f.get(fp(keys[0])));
            f.put(fp(keys[0]), makeSlice(keys[0]));
            BEAST_EXPECT(f.get(fp(keys[0])));
        }
        // not one of ours at all
        {
            {
                std::ofstream o(path, std::ios::binary | std::ios::trunc);
                o << "this is not a key file";
            }
            PQKeyFile f{path, 8, j_};
            BEAST_EXPECT(f.isOpen());
            BEAST_EXPECT(f.size() == 0);
        }
    }

    void
    testEviction()
    {
        testcase("Eviction");
        beast::temp_dir dir;
        PQKeyFile f{dir.file("keys.cache"), 4, j_};

        std::vector<Blob> keys;
        for (std::uint32_t i = 0; i < 6; ++i)
            keys.push_back(makeKey(200 + i));

        for (std::uint32_t i = 0; i < 4; ++i)
            f.put(fp(keys[i]), makeSlice(keys[i]));
        BEAST_EXPECT(f.size() == 4);

        // The file is full. Every entry was marked on arrival, so the
        // first turn of the hand clears the marks and the second finds
        // slot 0.
        f.put(fp(keys[4]), makeSlice(keys[4]));
        BEAST_EXPECT(f.size() == 4);
        BEAST_EXPECT(f.stats().evictions == 1);
        BEAST_EXPECT(!f.get(fp(keys[0])));
        BEAST_EXPECT(f.get(fp(keys[4])));

        // Keys 1, 2 and 3 are now unmarked. Read 1: it is spared, and the
        // next arrival takes the place of 2.
        BEAST_EXPECT(f.get(fp(keys[1])));
        f.put(fp(keys[5]), makeSlice(keys[5]));
        BEAST_EXPECT(f.get(fp(keys[1])));
        BEAST_EXPECT(!f.get(fp(keys[2])));
        BEAST_EXPECT(f.get(fp(keys[3])));
        BEAST_EXPECT(f.get(fp(keys[5])));
        BEAST_EXPECT(f.size() == 4);

        // Whatever is returned always has the fingerprint asked for.
        for (auto const& k : keys)
            if (auto const r = f.get(fp(k)))
                BEAST_EXPECT(*r == k);
    }

    void
    testDamage()
    {
        testcase("A damaged file is a miss");
        beast::temp_dir dir;
        std::string const path = dir.file("keys.cache");

        auto const a = makeKey(300);
        auto const b = makeKey(301);
        {
            PQKeyFile f{path, 4, j_};
            f.put(fp(a), makeSlice(a));
            f.put(fp(b), makeSlice(b));
        }

        // Flip one byte inside the first key's data (the data begins on
        // the first page boundary after the header and the index).
        {
            std::fstream io(
                path, std::ios::binary | std::ios::in | std::ios::out);
            io.seekg(4096 + 1000);
            char c = 0;
            io.read(&c, 1);
            c ^= 0x40;
            io.seekp(4096 + 1000);
            io.write(&c, 1);
        }

        PQKeyFile f{path, 4, j_};
        BEAST_EXPECT(f.size() == 2);
        BEAST_EXPECT(!f.get(fp(a)));  // refused, and forgotten
        BEAST_EXPECT(f.stats().rejected == 1);
        BEAST_EXPECT(f.size() == 1);
        auto const rb = f.get(fp(b));
        BEAST_EXPECT(rb && *rb == b);

        // A key filed under a fingerprint that is not its own is never
        // handed out under it.
        f.put(fp(a), makeSlice(b));
        BEAST_EXPECT(!f.get(fp(a)));

        // and the slot is usable again
        f.put(fp(a), makeSlice(a));
        auto const ra = f.get(fp(a));
        BEAST_EXPECT(ra && *ra == a);
    }

    void
    testUnusable()
    {
        testcase("No file");
        {
            PQKeyFile f{"/nonexistent-dir-for-test/keys.cache", 4, j_};
            BEAST_EXPECT(!f.isOpen());
            auto const a = makeKey(400);
            f.put(fp(a), makeSlice(a));
            BEAST_EXPECT(!f.get(fp(a)));
        }
        {
            PQKeyFile f{"", 4, j_};
            BEAST_EXPECT(!f.isOpen());
        }
        {
            beast::temp_dir dir;
            PQKeyFile f{dir.file("keys.cache"), 0, j_};
            BEAST_EXPECT(!f.isOpen());
        }
    }

    void
    testThreads()
    {
        testcase("Concurrent use");
        beast::temp_dir dir;
        PQKeyFile f{dir.file("keys.cache"), 8, j_};

        // More keys than slots, from several threads at once: slots are
        // reassigned under readers. No read may return the wrong bytes.
        std::vector<Blob> keys;
        for (std::uint32_t i = 0; i < 24; ++i)
            keys.push_back(makeKey(500 + i));

        std::atomic<int> wrong{0};
        std::atomic<int> found{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 6; ++t)
            threads.emplace_back([&, t] {
                for (int round = 0; round < 60; ++round)
                {
                    auto const& k = keys[(t * 7 + round * 5) % keys.size()];
                    if (auto const r = f.get(fp(k)))
                    {
                        ++found;
                        if (*r != k)
                            ++wrong;
                    }
                    else
                        f.put(fp(k), makeSlice(k));
                }
            });
        for (auto& th : threads)
            th.join();

        BEAST_EXPECT(wrong == 0);
        BEAST_EXPECT(found > 0);
        BEAST_EXPECT(f.isOpen());
        BEAST_EXPECT(f.size() <= 8);
    }

    void
    run() override
    {
        testBasics();
        testPersistence();
        testEviction();
        testDamage();
        testUnusable();
        testThreads();
    }
};

BEAST_DEFINE_TESTSUITE(PQKeyFile, app, ripple);

}  // namespace ripple
