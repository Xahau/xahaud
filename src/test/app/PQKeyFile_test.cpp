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
#include <xrpl/basics/Blob.h>
#include <xrpl/beast/unit_test.h>
#include <xrpl/beast/utility/temp_dir.h>
#include <xrpl/protocol/PQPublicKey.h>
#include <xrpl/protocol/Seed.h>
#include <xrpl/protocol/digest.h>

#include <atomic>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

namespace ripple {

/** The mapped file of expanded post-quantum keys: PQKeyFile. Its contract
    is that a pointer it hands out is to the bytes that were filed under
    that fingerprint, and stays so for as long as the pointer is held,
    whatever has happened to the file. */
class PQKeyFile_test : public beast::unit_test::suite
{
    // Most cases use small entries: the logic does not depend on the size,
    // and one case uses the real one.
    static constexpr std::uint32_t small = 5000;
    static constexpr std::uint32_t real = 321300;

    static Blob
    makeEntry(std::uint32_t n, std::uint32_t size = small)
    {
        Blob b(size);
        std::uint32_t x = n * 2654435761u + 12345u;
        for (auto& c : b)
        {
            x = x * 1664525u + 1013904223u;
            c = static_cast<std::uint8_t>(x >> 24);
        }
        return b;
    }

    static uint256
    fp(Blob const& entry)
    {
        return sha512Half(makeSlice(entry));
    }

    static bool
    same(PQKeyFile::Data const& d, Blob const& entry)
    {
        return d && std::memcmp(d.get(), entry.data(), entry.size()) == 0;
    }

    // Flip one byte of the file, the way damage on disk would.
    static void
    flip(std::string const& path, std::uint64_t offset)
    {
        std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
        io.seekg(static_cast<std::streamoff>(offset));
        char c = 0;
        io.read(&c, 1);
        c ^= 0x40;
        io.seekp(static_cast<std::streamoff>(offset));
        io.write(&c, 1);
    }

    beast::Journal const j_{beast::Journal::getNullSink()};

public:
    void
    testBasics()
    {
        testcase("Put, get, miss");
        beast::temp_dir dir;
        auto const f = PQKeyFile::open(dir.file("keys"), 8, small, j_);
        BEAST_EXPECT(f->isOpen());
        BEAST_EXPECT(f->slots() == 8);
        BEAST_EXPECT(f->entryBytes() == small);
        BEAST_EXPECT(f->size() == 0);

        auto const a = makeEntry(1);
        auto const b = makeEntry(2);
        BEAST_EXPECT(!f->get(fp(a)));

        // put hands back the file's copy
        BEAST_EXPECT(same(f->put(fp(a), a.data()), a));
        BEAST_EXPECT(same(f->put(fp(b), b.data()), b));
        BEAST_EXPECT(f->size() == 2);
        BEAST_EXPECT(same(f->get(fp(a)), a));
        BEAST_EXPECT(same(f->get(fp(b)), b));
        BEAST_EXPECT(!f->get(fp(makeEntry(3))));

        // again: nothing new is written, the same copy comes back
        auto const writes = f->stats().writes;
        auto const first = f->get(fp(a));
        auto const again = f->put(fp(a), a.data());
        BEAST_EXPECT(again && again.get() == first.get());
        BEAST_EXPECT(f->stats().writes == writes);
        BEAST_EXPECT(f->size() == 2);

        BEAST_EXPECT(!f->put(fp(a), nullptr));

        // A pointer outlives every other reference to the file.
        std::weak_ptr<PQKeyFile> const weak = f;
        auto held = f->get(fp(b));
        auto mutableF = f;
        mutableF.reset();
        BEAST_EXPECT(same(held, b));
    }

    void
    testRealSize()
    {
        testcase("Entries the size of an expanded key");
        beast::temp_dir dir;
        std::string const path = dir.file("keys");
        std::vector<Blob> entries;
        for (std::uint32_t i = 0; i < 3; ++i)
            entries.push_back(makeEntry(50 + i, real));
        {
            auto const f = PQKeyFile::open(path, 4, real, j_);
            BEAST_EXPECT(PQKeyFile::slotStride(real) == 323584);
            for (auto const& e : entries)
                BEAST_EXPECT(same(f->put(fp(e), e.data()), e));
        }
        auto const f = PQKeyFile::open(path, 4, real, j_);
        BEAST_EXPECT(f->size() == 3);
        for (auto const& e : entries)
            BEAST_EXPECT(same(f->get(fp(e)), e));
    }

    void
    testPersistence()
    {
        testcase("Reopen");
        beast::temp_dir dir;
        std::string const path = dir.file("keys");

        std::vector<Blob> entries;
        for (std::uint32_t i = 0; i < 5; ++i)
            entries.push_back(makeEntry(100 + i));

        {
            auto const f = PQKeyFile::open(path, 8, small, j_);
            for (auto const& e : entries)
                f->put(fp(e), e.data());
        }
        {
            auto const f = PQKeyFile::open(path, 8, small, j_);
            BEAST_EXPECT(f->isOpen());
            BEAST_EXPECT(f->size() == 5);
            for (auto const& e : entries)
                BEAST_EXPECT(same(f->get(fp(e)), e));
        }
        // another geometry: the file is replaced, not misread
        {
            auto const f = PQKeyFile::open(path, 16, small, j_);
            BEAST_EXPECT(f->isOpen());
            BEAST_EXPECT(f->size() == 0);
            BEAST_EXPECT(!f->get(fp(entries[0])));
            BEAST_EXPECT(
                same(f->put(fp(entries[0]), entries[0].data()), entries[0]));
        }
        {
            auto const f = PQKeyFile::open(path, 16, small + 1, j_);
            BEAST_EXPECT(f->isOpen());
            BEAST_EXPECT(f->size() == 0);
        }
        // not one of ours at all
        {
            {
                std::ofstream o(path, std::ios::binary | std::ios::trunc);
                o << "this is not a key file";
            }
            auto const f = PQKeyFile::open(path, 8, small, j_);
            BEAST_EXPECT(f->isOpen());
            BEAST_EXPECT(f->size() == 0);
        }
    }

    void
    testOneUser()
    {
        testcase("One user at a time");
        beast::temp_dir dir;
        std::string const path = dir.file("keys");
        auto const a = makeEntry(7);

        auto first = PQKeyFile::open(path, 4, small, j_);
        BEAST_EXPECT(first->isOpen());
        auto held = first->put(fp(a), a.data());
        BEAST_EXPECT(same(held, a));

        // A second opener gets a file that is off, and the first is left
        // alone.
        {
            auto const second = PQKeyFile::open(path, 4, small, j_);
            BEAST_EXPECT(!second->isOpen());
            BEAST_EXPECT(!second->get(fp(a)));
            BEAST_EXPECT(!second->put(fp(a), a.data()));
        }
        BEAST_EXPECT(same(first->get(fp(a)), a));

        // The file stays taken for as long as anything points into it...
        first.reset();
        BEAST_EXPECT(!PQKeyFile::open(path, 4, small, j_)->isOpen());
        BEAST_EXPECT(same(held, a));

        // ...and no longer.
        held.reset();
        auto const third = PQKeyFile::open(path, 4, small, j_);
        BEAST_EXPECT(third->isOpen());
        BEAST_EXPECT(same(third->get(fp(a)), a));
    }

    void
    testEviction()
    {
        testcase("Eviction and held slots");
        beast::temp_dir dir;
        auto const f = PQKeyFile::open(dir.file("keys"), 4, small, j_);

        std::vector<Blob> e;
        for (std::uint32_t i = 0; i < 12; ++i)
            e.push_back(makeEntry(200 + i));

        for (std::uint32_t i = 0; i < 4; ++i)
            f->put(fp(e[i]), e[i].data());
        BEAST_EXPECT(f->size() == 4);

        // The file is full. Every entry was marked on arrival, so the
        // first turn of the hand clears the marks and the second finds
        // slot 0.
        f->put(fp(e[4]), e[4].data());
        BEAST_EXPECT(f->size() == 4);
        BEAST_EXPECT(f->stats().evictions == 1);
        BEAST_EXPECT(!f->get(fp(e[0])));
        BEAST_EXPECT(same(f->get(fp(e[4])), e[4]));

        // Entries 1, 2 and 3 are now unmarked. Read 1: it is spared, and
        // the next arrival takes the place of 2.
        BEAST_EXPECT(f->get(fp(e[1])));
        f->put(fp(e[5]), e[5].data());
        BEAST_EXPECT(f->get(fp(e[1])));
        BEAST_EXPECT(!f->get(fp(e[2])));
        BEAST_EXPECT(f->get(fp(e[3])));
        BEAST_EXPECT(f->get(fp(e[5])));

        // A slot someone holds is never given away, however many keys
        // arrive, and what they hold does not change.
        auto const held = f->get(fp(e[3]));
        BEAST_EXPECT(same(held, e[3]));
        for (std::uint32_t i = 6; i < 12; ++i)
            f->put(fp(e[i]), e[i].data());
        BEAST_EXPECT(same(held, e[3]));
        BEAST_EXPECT(same(f->get(fp(e[3])), e[3]));
        BEAST_EXPECT(f->size() == 4);

        // With every slot held there is nowhere to put a new key.
        std::vector<PQKeyFile::Data> all;
        for (auto const& x : e)
            if (auto d = f->get(fp(x)))
                all.push_back(d);
        BEAST_EXPECT(all.size() == 4);
        auto const extra = makeEntry(299);
        BEAST_EXPECT(!f->put(fp(extra), extra.data()));
        BEAST_EXPECT(!f->get(fp(extra)));
        all.clear();
        BEAST_EXPECT(same(f->put(fp(extra), extra.data()), extra));
    }

    void
    testDamage()
    {
        testcase("Damage is found, not used");
        beast::temp_dir dir;
        std::string const path = dir.file("keys");

        auto const a = makeEntry(300);
        auto const b = makeEntry(301);
        std::uint64_t dataStart = 0;
        {
            auto const f = PQKeyFile::open(path, 4, small, j_);
            f->put(fp(a), a.data());
            f->put(fp(b), b.data());
            dataStart = f->dataStart();
        }

        // Damage while the server is down: found on first use.
        flip(path, dataStart + 1000);
        {
            auto const f = PQKeyFile::open(path, 4, small, j_);
            BEAST_EXPECT(f->size() == 2);
            BEAST_EXPECT(!f->get(fp(a)));
            BEAST_EXPECT(f->stats().rejected == 1);
            BEAST_EXPECT(f->size() == 1);
            BEAST_EXPECT(same(f->get(fp(b)), b));

            // and the key can be filed again
            BEAST_EXPECT(same(f->put(fp(a), a.data()), a));
            BEAST_EXPECT(same(f->get(fp(a)), a));
        }

        // Damage under a running server, after the entry has been used
        // and so is trusted: get() still returns it, and intact() is what
        // a failed verification asks.
        {
            auto const f = PQKeyFile::open(path, 4, small, j_);
            BEAST_EXPECT(same(f->get(fp(b)), b));
            BEAST_EXPECT(f->intact(fp(b)));
            BEAST_EXPECT(f->intact(fp(makeEntry(399))));  // not filed

            // b is in slot 1
            flip(path, dataStart + PQKeyFile::slotStride(small) + 77);
            BEAST_EXPECT(!f->intact(fp(b)));
            BEAST_EXPECT(!f->get(fp(b)));
            BEAST_EXPECT(f->intact(fp(b)));  // gone, so nothing is wrong
            BEAST_EXPECT(same(f->put(fp(b), b.data()), b));
            BEAST_EXPECT(f->intact(fp(b)));
        }

        // An index entry that names another slot's key. Nothing is synced,
        // so an entry that lies across two pages can come back from a crash
        // with the fingerprint of the slot's previous key and the checksum
        // of its new one. An expanded key cannot be checked against a
        // fingerprint, so the checksum covers the fingerprint too: one
        // key's bytes are never handed out under another's.
        std::string const path2 = dir.file("keys2");
        {
            auto const f = PQKeyFile::open(path2, 4, small, j_);
            BEAST_EXPECT(same(f->put(fp(a), a.data()), a));  // slot 0
            BEAST_EXPECT(same(f->put(fp(b), b.data()), b));  // slot 1
        }
        {
            // A 64-byte header, then one entry per slot: fingerprint (32),
            // used (4), reserved (4), checksum (8). Swap the fingerprints
            // of slots 0 and 1.
            std::fstream io(
                path2, std::ios::binary | std::ios::in | std::ios::out);
            char first[32] = {};
            char second[32] = {};
            io.seekg(64);
            io.read(first, sizeof(first));
            io.seekg(64 + 48);
            io.read(second, sizeof(second));
            BEAST_EXPECT(
                io.good() && std::memcmp(first, fp(a).data(), 32) == 0 &&
                std::memcmp(second, fp(b).data(), 32) == 0);
            io.seekp(64);
            io.write(second, sizeof(second));
            io.seekp(64 + 48);
            io.write(first, sizeof(first));
        }
        {
            auto const f = PQKeyFile::open(path2, 4, small, j_);
            BEAST_EXPECT(f->size() == 2);
            BEAST_EXPECT(!f->get(fp(a)));
            BEAST_EXPECT(!f->get(fp(b)));
            BEAST_EXPECT(f->stats().rejected == 2);
            BEAST_EXPECT(f->size() == 0);

            // and both can be filed again
            BEAST_EXPECT(same(f->put(fp(a), a.data()), a));
            BEAST_EXPECT(same(f->put(fp(b), b.data()), b));
            BEAST_EXPECT(same(f->get(fp(a)), a));
            BEAST_EXPECT(same(f->get(fp(b)), b));
        }

        // What a failed verification asks is about the bytes it used, which
        // it still holds, and not about whatever is filed under the
        // fingerprint by then. Two users of one damaged entry: the first to
        // notice discards it and files the key again, and the second must
        // still be told that what it verified with was damaged.
        {
            auto const x = makeEntry(302);
            auto const f = PQKeyFile::open(dir.file("keys3"), 4, small, j_);
            auto const held = f->put(fp(x), x.data());  // slot 0
            BEAST_EXPECT(same(held, x));
            BEAST_EXPECT(f->intact(fp(x), held.get()));

            // Bytes that are not in the file are not the file's to judge.
            BEAST_EXPECT(f->intact(fp(x), x.data()));
            BEAST_EXPECT(f->intact(fp(x), nullptr));

            flip(dir.file("keys3"), f->dataStart() + 99);
            BEAST_EXPECT(!same(held, x));

            // The first user: found, discarded, filed again. The slot that
            // is still held is not the one the new copy goes to.
            BEAST_EXPECT(!f->intact(fp(x)));
            auto const again = f->put(fp(x), x.data());
            BEAST_EXPECT(same(again, x));
            BEAST_EXPECT(again && again.get() != held.get());

            // By fingerprint all is well again...
            BEAST_EXPECT(f->intact(fp(x)));
            auto const rejected = f->stats().rejected;

            // ...and the second user's bytes are still not what was stored.
            BEAST_EXPECT(!f->intact(fp(x), held.get()));

            // The sound copy is left alone by that.
            BEAST_EXPECT(f->stats().rejected == rejected);
            BEAST_EXPECT(f->intact(fp(x), again.get()));
            BEAST_EXPECT(same(f->get(fp(x)), x));

            // A pointer leased under one fingerprint is not vouched for
            // under another.
            BEAST_EXPECT(!f->intact(fp(makeEntry(303)), again.get()));
        }

        // The same when the first user's discovery left the key out of the
        // file altogether: no entry under the fingerprint, and the held
        // bytes are damaged all the same.
        {
            auto const x = makeEntry(304);
            auto const f = PQKeyFile::open(dir.file("keys4"), 4, small, j_);
            auto const held = f->put(fp(x), x.data());  // slot 0
            BEAST_EXPECT(same(held, x));
            flip(dir.file("keys4"), f->dataStart() + 2000);
            BEAST_EXPECT(!f->intact(fp(x)));
            BEAST_EXPECT(f->intact(fp(x)));  // gone: nothing filed is wrong
            BEAST_EXPECT(!f->intact(fp(x), held.get()));
        }
    }

    void
    testUnusable()
    {
        testcase("No file");
        auto const a = makeEntry(400);
        {
            auto const f =
                PQKeyFile::open("/nonexistent-dir-for-test/keys", 4, small, j_);
            BEAST_EXPECT(!f->isOpen());
            BEAST_EXPECT(!f->put(fp(a), a.data()));
            BEAST_EXPECT(!f->get(fp(a)));
            BEAST_EXPECT(f->intact(fp(a)));
        }
        BEAST_EXPECT(!PQKeyFile::open("", 4, small, j_)->isOpen());
        beast::temp_dir dir;
        BEAST_EXPECT(!PQKeyFile::open(dir.file("k"), 0, small, j_)->isOpen());
        BEAST_EXPECT(!PQKeyFile::open(dir.file("k"), 4, 0, j_)->isOpen());
    }

    void
    testThreads()
    {
        testcase("Concurrent use");
        beast::temp_dir dir;
        auto const f = PQKeyFile::open(dir.file("keys"), 8, small, j_);

        // More keys than slots, from several threads at once, each holding
        // what it got for a while: slots are reassigned around readers. No
        // pointer may ever show the wrong bytes, at the start or the end
        // of the time it is held.
        std::vector<Blob> entries;
        for (std::uint32_t i = 0; i < 24; ++i)
            entries.push_back(makeEntry(500 + i));

        std::atomic<int> wrong{0};
        std::atomic<int> found{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 6; ++t)
            threads.emplace_back([&, t] {
                for (int round = 0; round < 200; ++round)
                {
                    auto const& e =
                        entries[(t * 7 + round * 5) % entries.size()];
                    auto d = f->get(fp(e));
                    if (!d)
                        d = f->put(fp(e), e.data());
                    if (d)
                    {
                        ++found;
                        if (!same(d, e))
                            ++wrong;
                        std::this_thread::yield();
                        if (!same(d, e))
                            ++wrong;
                    }
                }
            });
        for (auto& th : threads)
            th.join();

        BEAST_EXPECT(wrong == 0);
        BEAST_EXPECT(found > 0);
        BEAST_EXPECT(f->isOpen());
        BEAST_EXPECT(f->size() <= 8);
        BEAST_EXPECT(f->stats().evictions > 0);
    }

    void
    testVerifyFromMapping()
    {
        testcase("Verifying from the mapping");
        using namespace pq;

        // Real keys and signatures, through the same steps the node's
        // loader takes (pqkey::loadKey): the file if it has the key,
        // otherwise expand the ledger's copy and file it.
        beast::temp_dir dir;
        std::string const path = dir.file("keys");
        auto const entry =
            static_cast<std::uint32_t>(expandedKeyBytes(pq::KeyType::uovIp));
        auto file = PQKeyFile::open(path, 4, entry, j_);
        BEAST_EXPECT(file->isOpen());

        struct Party
        {
            SecretSeed secret;
            Blob key;
            uint256 hash;

            explicit Party(char const* name)
                : secret(deriveSecretSeed(
                      generateSeed(name),
                      pq::KeyType::uovIp,
                      ripple::KeyType::secp256k1))
                , key(*derivePublicKey(pq::KeyType::uovIp, secret))
                , hash(keyHash(makeSlice(key)))
            {
            }

            Blob
            sign(Blob const& msg) const
            {
                auto sig = pq::sign(pq::KeyType::uovIp, secret, makeSlice(msg));
                if (!sig)
                    Throw<std::runtime_error>("pq::sign failed");
                return std::move(*sig);
            }
        };
        Party const alice{"pqkeyfile-alice"};
        Party const other{"pqkeyfile-other"};

        auto message = [](std::uint8_t n) { return Blob(40, n); };

        int ledgerReads = 0;
        auto load = [&]() -> ExpandedKey {
            if (auto k = file->get(alice.hash))
                return k;
            ++ledgerReads;
            auto expanded = expand(makeSlice(alice.key));
            if (auto filed = file->put(alice.hash, expanded.get()))
                return filed;
            return expanded;
        };
        // About the bytes that were used, as the node's loader asks.
        auto intact = [&](ExpandedKey const& used) {
            return file->intact(alice.hash, used.get());
        };
        auto check = [&](Blob const& msg, Blob const& sig) {
            return verifyByHash(
                alice.hash, makeSlice(msg), makeSlice(sig), load, intact);
        };
        // Only one key is held in memory, so verifying with another one
        // lets go of Alice's.
        setExpandedCacheEntries(1);
        std::uint8_t otherRound = 100;
        auto forget = [&] {
            auto const m = message(otherRound++);
            BEAST_EXPECT(pq::verify(
                makeSlice(other.key), makeSlice(m), makeSlice(other.sign(m))));
            BEAST_EXPECT(!findExpanded(alice.hash));
        };

        // First use: expanded once, filed, and what is held in memory is
        // the file's copy, not a second one.
        auto const m1 = message(1);
        BEAST_EXPECT(check(m1, alice.sign(m1)) == Verdict::good);
        BEAST_EXPECT(ledgerReads == 1);
        BEAST_EXPECT(file->size() == 1);
        {
            auto const inMemory = findExpanded(alice.hash);
            auto const inFile = file->get(alice.hash);
            BEAST_EXPECT(inMemory && inMemory.get() == inFile.get());
        }

        // Let go of it. The next signature finds it in the file: no
        // ledger read, no expansion.
        forget();
        auto const m2 = message(2);
        BEAST_EXPECT(check(m2, alice.sign(m2)) == Verdict::good);
        BEAST_EXPECT(ledgerReads == 1);

        // A restart: the file is reopened, its entry checked on first use.
        forget();
        file.reset();
        file = PQKeyFile::open(path, 4, entry, j_);
        BEAST_EXPECT(file->size() == 1);
        auto const m3 = message(3);
        BEAST_EXPECT(check(m3, alice.sign(m3)) == Verdict::good);
        BEAST_EXPECT(ledgerReads == 1);

        // A bad signature against a sound key: refused, and the key is
        // neither discarded nor loaded again.
        {
            auto const m = message(4);
            Blob sig = alice.sign(m);
            sig[10] ^= 0x01;
            BEAST_EXPECT(check(m, sig) == Verdict::bad);
            BEAST_EXPECT(ledgerReads == 1);
            BEAST_EXPECT(file->stats().rejected == 0);
        }

        // Now damage the entry under the running process, while it is in
        // use. A good signature must still verify: the failure makes the
        // loader check its copy, discard it, and expand the key again.
        for (int i = 0; i < 64; ++i)
            flip(path, file->dataStart() + 1000 + i * 4096);
        auto const m5 = message(5);
        BEAST_EXPECT(check(m5, alice.sign(m5)) == Verdict::good);
        BEAST_EXPECT(ledgerReads == 2);
        BEAST_EXPECT(file->stats().rejected == 1);

        // and the file is sound again
        forget();
        auto const m6 = message(6);
        BEAST_EXPECT(check(m6, alice.sign(m6)) == Verdict::good);
        BEAST_EXPECT(ledgerReads == 2);

        setExpandedCacheEntries(128);
    }

    void
    run() override
    {
        testBasics();
        testRealSize();
        testPersistence();
        testOneUser();
        testEviction();
        testDamage();
        testUnusable();
        testThreads();
        testVerifyFromMapping();
    }
};

BEAST_DEFINE_TESTSUITE(PQKeyFile, app, ripple);

}  // namespace ripple
