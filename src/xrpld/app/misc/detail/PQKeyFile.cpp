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
#include <xrpl/basics/Log.h>

#include <xxhash.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace ripple {

namespace {

// Version 3: an entry's checksum covers its fingerprint (checksumOf).
constexpr char fileMagic[8] = {'X', 'P', 'Q', 'K', 'E', 'Y', 'S', '3'};
constexpr std::uint32_t fileVersion = 3;
constexpr std::size_t headerBytes = 64;
// fingerprint (32), used (4), reserved (4), checksum (8)
constexpr std::size_t indexEntryBytes = 48;
// The data is mapped from an offset that must be a multiple of the page
// size, which is 4 KiB on x86-64 and 16 KiB on Apple silicon. 64 KiB is a
// multiple of both.
constexpr std::uint64_t dataAlignment = 65536;
constexpr std::uint64_t slotAlignment = 4096;

void
put32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

std::uint32_t
get32(std::uint8_t const* p)
{
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
        (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}

void
put64(std::uint8_t* p, std::uint64_t v)
{
    put32(p, static_cast<std::uint32_t>(v >> 32));
    put32(p + 4, static_cast<std::uint32_t>(v));
}

std::uint64_t
get64(std::uint8_t const* p)
{
    return (std::uint64_t{get32(p)} << 32) | get32(p + 4);
}

// pread / pwrite until done. false on error or short file.
bool
readAll(int fd, std::uint8_t* buf, std::size_t n, std::uint64_t off)
{
    while (n > 0)
    {
        ssize_t const r = ::pread(fd, buf, n, static_cast<off_t>(off));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        buf += r;
        n -= static_cast<std::size_t>(r);
        off += static_cast<std::uint64_t>(r);
    }
    return true;
}

bool
writeAll(int fd, std::uint8_t const* buf, std::size_t n, std::uint64_t off)
{
    while (n > 0)
    {
        ssize_t const r = ::pwrite(fd, buf, n, static_cast<off_t>(off));
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return false;
        buf += r;
        n -= static_cast<std::size_t>(r);
        off += static_cast<std::uint64_t>(r);
    }
    return true;
}

std::uint64_t
roundUp(std::uint64_t n, std::uint64_t to)
{
    return (n + to - 1) / to * to;
}

// The checksum of an entry: of its bytes, under its fingerprint.
//
// An expanded key cannot be checked against the fingerprint it is filed
// under (the fingerprint is of the compressed key), so the index entry is
// all that ties the two together, and nothing here is synced. A checksum of
// the bytes alone would leave that tie unchecked: an index entry that lies
// across two pages can come back from a crash with the fingerprint of the
// slot's previous key and the checksum of its new one, and the new key's
// bytes would then pass as the old key. Every signature of the old key
// would fail on this node alone, and intact() would confirm the bytes.
// With the fingerprint in the checksum such an entry does not pass, and is
// discarded like any other damage.
std::uint64_t
checksumOf(uint256 const& hash, std::uint8_t const* data, std::size_t n)
{
    return XXH3_64bits_withSeed(
        data, n, XXH3_64bits(hash.data(), hash.size()));
}

}  // namespace

std::uint64_t
PQKeyFile::slotStride(std::uint32_t entryBytes)
{
    return roundUp(entryBytes, slotAlignment);
}

std::uint64_t
PQKeyFile::dataStart() const
{
    return roundUp(
        headerBytes + std::uint64_t{slotCount_} * indexEntryBytes,
        dataAlignment);
}

std::shared_ptr<PQKeyFile>
PQKeyFile::open(
    std::string const& path,
    std::uint32_t slots,
    std::uint32_t entryBytes,
    beast::Journal j)
{
    std::shared_ptr<PQKeyFile> file(new PQKeyFile(path, slots, entryBytes));
    file->init(j);
    return file;
}

PQKeyFile::PQKeyFile(
    std::string const& path,
    std::uint32_t slots,
    std::uint32_t entryBytes)
    : path_(path), slotCount_(slots), entryBytes_(entryBytes)
{
}

void
PQKeyFile::init(beast::Journal j)
{
    if (slotCount_ == 0 || entryBytes_ == 0 || path_.empty())
        return;

    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0)
    {
        JLOG(j.warn()) << "PQKeyFile: cannot open " << path_ << ": "
                       << std::strerror(errno);
        return;
    }

    // One user at a time. The index is in memory: a second process (or a
    // second object in this one) would replace entries this one has
    // already checked, and a signature would then be verified against
    // another key's bytes under the first key's fingerprint. The lock goes
    // with the descriptor, which is closed in the destructor.
    if (::flock(fd_, LOCK_EX | LOCK_NB) != 0)
    {
        JLOG(j.warn()) << "PQKeyFile: " << path_
                       << " is in use by another server ("
                       << std::strerror(errno)
                       << "). The key file is off; keys are expanded from "
                          "the ledger.";
        ::close(fd_);
        fd_ = -1;
        return;
    }

    slots_.resize(slotCount_);
    if (!load() && !create())
    {
        fail("cannot initialise", j);
        return;
    }

    // Map the data, read-only. Writes go through the descriptor.
    mapBytes_ = std::uint64_t{slotCount_} * slotStride(entryBytes_);
    void* const m = ::mmap(
        nullptr,
        mapBytes_,
        PROT_READ,
        MAP_SHARED,
        fd_,
        static_cast<off_t>(dataStart()));
    if (m == MAP_FAILED)
    {
        mapBytes_ = 0;
        fail("cannot map", j);
        return;
    }
    map_ = static_cast<std::uint8_t const*>(m);
    usable_ = true;

    JLOG(j.info()) << "PQKeyFile: " << path_ << ", " << slotCount_
                   << " slots of " << entryBytes_ << " bytes, " << index_.size()
                   << " keys";
}

PQKeyFile::~PQKeyFile()
{
    // Nothing can still point into the mapping: every Data holds a
    // reference to this object.
    if (map_)
        ::munmap(const_cast<std::uint8_t*>(map_), mapBytes_);
    if (fd_ >= 0)
        ::close(fd_);
}

bool
PQKeyFile::isOpen() const
{
    std::lock_guard lock(mutex_);
    return usable_;
}

std::uint32_t
PQKeyFile::size() const
{
    std::lock_guard lock(mutex_);
    return static_cast<std::uint32_t>(index_.size());
}

PQKeyFile::Stats
PQKeyFile::stats() const
{
    std::lock_guard lock(mutex_);
    return stats_;
}

// Called with the lock held, or from init(). The mapping and the
// descriptor stay until the destructor: there may be pointers into the
// mapping, and they remain valid.
void
PQKeyFile::fail(char const* what, beast::Journal j)
{
    JLOG(j.warn()) << "PQKeyFile: " << what << " (" << path_
                   << "): " << std::strerror(errno)
                   << ". The key file is off; keys are expanded from the "
                      "ledger.";
    usable_ = false;
    index_.clear();
    for (auto& s : slots_)
        s.used = false;
}

// After init() the journal the file was opened with may be gone: the file
// is shared by the process and can outlive the Application that opened it.
void
PQKeyFile::fail(char const* what)
{
    fail(what, debugLog());
}

std::uint8_t const*
PQKeyFile::slotData(std::uint32_t slot) const
{
    return map_ + std::uint64_t{slot} * slotStride(entryBytes_);
}

bool
PQKeyFile::create()
{
    for (auto& s : slots_)
        s = Slot{};
    index_.clear();
    hand_ = 0;

    // Start from nothing, so that the index reads as zeros (all unused),
    // and size the file without writing it: slots take up disk as they are
    // filled.
    if (::ftruncate(fd_, 0) != 0)
        return false;
    std::uint64_t const total =
        dataStart() + std::uint64_t{slotCount_} * slotStride(entryBytes_);
    if (::ftruncate(fd_, static_cast<off_t>(total)) != 0)
        return false;

    std::uint8_t header[headerBytes] = {};
    std::memcpy(header, fileMagic, sizeof(fileMagic));
    put32(header + 8, fileVersion);
    put32(header + 12, entryBytes_);
    put32(header + 16, slotCount_);
    return writeAll(fd_, header, sizeof(header), 0);
}

bool
PQKeyFile::load()
{
    std::uint8_t header[headerBytes];
    if (!readAll(fd_, header, sizeof(header), 0))
        return false;
    if (std::memcmp(header, fileMagic, sizeof(fileMagic)) != 0 ||
        get32(header + 8) != fileVersion || get32(header + 12) != entryBytes_ ||
        get32(header + 16) != slotCount_)
        return false;

    struct stat st;
    if (::fstat(fd_, &st) != 0 ||
        static_cast<std::uint64_t>(st.st_size) <
            dataStart() + std::uint64_t{slotCount_} * slotStride(entryBytes_))
        return false;

    std::vector<std::uint8_t> raw(std::size_t{slotCount_} * indexEntryBytes);
    if (!readAll(fd_, raw.data(), raw.size(), headerBytes))
        return false;

    index_.clear();
    for (std::uint32_t i = 0; i < slotCount_; ++i)
    {
        std::uint8_t const* e = raw.data() + std::size_t{i} * indexEntryBytes;
        Slot& s = slots_[i];
        s = Slot{};
        if (get32(e + 32) != 1)
            continue;
        s.hash = uint256::fromVoid(e);
        // An index can name one fingerprint twice only if it is damaged;
        // keep the first and let the other slot be reused.
        if (!index_.emplace(s.hash, i).second)
        {
            s = Slot{};
            continue;
        }
        s.checksum = get64(e + 40);
        s.used = true;
        // verified stays false: the data is checked when it is first used.
    }
    return true;
}

// Called with the lock held.
bool
PQKeyFile::writeIndexEntry(std::uint32_t slot)
{
    std::uint8_t e[indexEntryBytes] = {};
    Slot const& s = slots_[slot];
    if (s.used)
    {
        std::memcpy(e, s.hash.data(), s.hash.size());
        put32(e + 32, 1);
        put64(e + 40, s.checksum);
    }
    return writeAll(
        fd_, e, sizeof(e), headerBytes + std::uint64_t{slot} * indexEntryBytes);
}

// Called with the lock held, by a caller that has already pinned the slot.
PQKeyFile::Data
PQKeyFile::lease(std::uint32_t slot)
{
    return Data(
        slotData(slot), [self = shared_from_this(), slot](std::uint8_t const*) {
            self->unpin(slot);
        });
}

void
PQKeyFile::unpin(std::uint32_t slot)
{
    bool idle = false;
    {
        std::lock_guard lock(mutex_);
        if (slots_[slot].pins > 0)
            idle = (--slots_[slot].pins == 0);
    }
    // Without the lock: a reader that pins the slot meanwhile just faults
    // the pages back in, and a writer given the slot writes through the
    // descriptor, not the mapping.
    if (idle)
        release(slot);
}

void
PQKeyFile::release(std::uint32_t slot) const
{
    if (!map_)
        return;

    // Only whole pages inside the entry: a slot is 4 KiB aligned, which is
    // the page size on Linux but not everywhere.
    static std::uint64_t const page = [] {
        long const n = ::sysconf(_SC_PAGESIZE);
        return n > 0 ? static_cast<std::uint64_t>(n) : std::uint64_t{4096};
    }();
    auto const begin = reinterpret_cast<std::uintptr_t>(slotData(slot));
    auto const first = (begin + page - 1) / page * page;
    auto const last = (begin + entryBytes_) / page * page;
    if (last > first)
        ::madvise(
            reinterpret_cast<void*>(first),
            static_cast<std::size_t>(last - first),
            MADV_DONTNEED);

    // The page cache is left alone: a key used again soon (a hot signer
    // whose expanded key left the memory cache) faults back in from memory,
    // not from disk. The kernel reclaims those clean pages under pressure.
}

void
PQKeyFile::dropCached(std::uint64_t offset, std::uint64_t bytes) const
{
#if defined(POSIX_FADV_DONTNEED)
    if (fd_ >= 0)
        ::posix_fadvise(
            fd_,
            static_cast<off_t>(offset),
            static_cast<off_t>(bytes),
            POSIX_FADV_DONTNEED);
#else
    (void)offset;
    (void)bytes;
#endif
}

// Called with the lock held. Forget the entry in `slot` if it is still the
// one filed under `hash`.
void
PQKeyFile::discard(std::uint32_t slot, uint256 const& hash)
{
    auto const it = index_.find(hash);
    if (it == index_.end() || it->second != slot)
        return;
    ++stats_.rejected;
    index_.erase(it);
    slots_[slot].used = false;
    slots_[slot].verified = false;
    if (usable_ && !writeIndexEntry(slot))
        fail("cannot write index");
}

PQKeyFile::Data
PQKeyFile::get(uint256 const& hash)
{
    std::uint32_t slot;
    std::uint64_t checksum;
    {
        std::lock_guard lock(mutex_);
        if (!usable_)
            return nullptr;
        auto const it = index_.find(hash);
        if (it == index_.end())
        {
            ++stats_.misses;
            return nullptr;
        }
        slot = it->second;
        Slot& s = slots_[slot];
        s.referenced = true;
        ++s.pins;
        if (s.verified)
        {
            ++stats_.hits;
            return lease(slot);
        }
        checksum = s.checksum;
    }

    // First use since the file was opened: check that what is in the slot
    // is what was stored. The slot is pinned, so it cannot change, and the
    // lock is not held while its pages are read in.
    bool const good =
        checksumOf(hash, slotData(slot), entryBytes_) == checksum;

    std::lock_guard lock(mutex_);
    if (!good)
    {
        --slots_[slot].pins;
        ++stats_.misses;
        discard(slot, hash);
        return nullptr;
    }
    slots_[slot].verified = true;
    ++stats_.hits;
    return lease(slot);
}

bool
PQKeyFile::intact(uint256 const& hash)
{
    std::uint32_t slot;
    std::uint64_t checksum;
    {
        std::lock_guard lock(mutex_);
        if (!usable_)
            return true;
        auto const it = index_.find(hash);
        if (it == index_.end())
            return true;
        slot = it->second;
        ++slots_[slot].pins;
        checksum = slots_[slot].checksum;
    }

    bool const good =
        checksumOf(hash, slotData(slot), entryBytes_) == checksum;

    std::lock_guard lock(mutex_);
    --slots_[slot].pins;
    if (!good)
        discard(slot, hash);
    return good;
}

bool
PQKeyFile::intact(uint256 const& hash, std::uint8_t const* data)
{
    // map_, mapBytes_ and the geometry are fixed once init() has run.
    if (!map_ || !data)
        return true;

    auto const at = reinterpret_cast<std::uintptr_t>(data);
    auto const base = reinterpret_cast<std::uintptr_t>(map_);
    std::uint64_t const stride = slotStride(entryBytes_);
    if (at < base || at - base >= mapBytes_ || (at - base) % stride != 0)
        // Not one of this file's entries.
        return true;

    auto const slot = static_cast<std::uint32_t>((at - base) / stride);

    std::uint64_t checksum;
    {
        std::lock_guard lock(mutex_);
        // The caller holds the slot, so it has not been given to another
        // key since, and still says what it was filed as: discard() and
        // fail() take an entry out of use without clearing that. A slot
        // that says anything else was not leased under this fingerprint,
        // and there is nothing to vouch for the bytes with.
        if (slots_[slot].pins == 0 || slots_[slot].hash != hash)
            return false;
        checksum = slots_[slot].checksum;
    }

    // Without the lock: it is 321 KB, and the caller's hold keeps the slot
    // as it is.
    bool const good = checksumOf(hash, data, entryBytes_) == checksum;
    if (!good)
    {
        std::lock_guard lock(mutex_);
        discard(slot, hash);
    }
    return good;
}

PQKeyFile::Data
PQKeyFile::put(uint256 const& hash, std::uint8_t const* data)
{
    if (!data)
        return nullptr;

    // Already filed? Then that copy is the answer, if it is sound. get()
    // discards it if it is not, and the code below files it again.
    if (auto existing = get(hash))
        return existing;

    std::uint32_t victim = 0;
    {
        std::lock_guard lock(mutex_);
        if (!usable_)
            return nullptr;
        if (index_.count(hash))
            // Someone filed it between the two looks.
            return nullptr;

        // Clock: take the first slot nobody holds that is unused or has
        // not been read since the hand last passed it. Two turns find one
        // unless every slot is held.
        bool found = false;
        for (std::uint64_t n = 0; n < std::uint64_t{slotCount_} * 2; ++n)
        {
            Slot& s = slots_[hand_];
            std::uint32_t const here = hand_;
            hand_ = (hand_ + 1) % slotCount_;
            if (s.pins != 0)
                continue;
            if (s.used && s.referenced)
            {
                s.referenced = false;
                continue;
            }
            victim = here;
            found = true;
            break;
        }
        if (!found)
            return nullptr;

        Slot& s = slots_[victim];
        if (s.used)
        {
            index_.erase(s.hash);
            ++stats_.evictions;
        }
        // Take the slot out of use and hold it while it is written, so
        // that nobody reads it and nobody else is given it.
        s = Slot{};
        s.pins = 1;
        if (!writeIndexEntry(victim))
        {
            s.pins = 0;
            fail("cannot write index");
            return nullptr;
        }
    }

    // Write without the lock: it is 321 KB.
    std::uint64_t const checksum = checksumOf(hash, data, entryBytes_);
    bool const written = writeAll(
        fd_,
        data,
        entryBytes_,
        dataStart() + std::uint64_t{victim} * slotStride(entryBytes_));

    // Start writing the entry back now rather than leaving 321 KB of dirty
    // cache per new key. Its pages stay cached while dirty, so the reader
    // this returns to does not go to disk.
    if (written)
        dropCached(
            dataStart() + std::uint64_t{victim} * slotStride(entryBytes_),
            entryBytes_);

    std::lock_guard lock(mutex_);
    Slot& s = slots_[victim];
    if (!written)
    {
        s.pins = 0;
        fail("cannot write key");
        return nullptr;
    }
    if (!usable_ || index_.count(hash))
    {
        // Turned off meanwhile, or someone else filed the same key in
        // another slot. Leave this one empty.
        s.pins = 0;
        return nullptr;
    }

    // The data is in place; now the index entry that names it. A crash
    // between the two leaves an unused slot.
    s.hash = hash;
    s.checksum = checksum;
    s.used = true;
    s.referenced = true;
    s.verified = true;
    if (!writeIndexEntry(victim))
    {
        s.pins = 0;
        fail("cannot write index");
        return nullptr;
    }
    index_.emplace(hash, victim);
    ++stats_.writes;
    return lease(victim);  // takes over the pin
}

}  // namespace ripple
