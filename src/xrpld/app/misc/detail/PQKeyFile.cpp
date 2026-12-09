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
#include <xrpl/protocol/digest.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace ripple {

namespace {

constexpr char fileMagic[8] = {'X', 'P', 'Q', 'K', 'E', 'Y', 'S', '1'};
constexpr std::uint32_t fileVersion = 1;
constexpr std::size_t headerBytes = 64;
constexpr std::size_t indexEntryBytes = 40;  // fingerprint, length, reserved
constexpr std::uint64_t pageBytes = 4096;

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
dataStart(std::uint32_t slots)
{
    std::uint64_t const end =
        headerBytes + std::uint64_t{slots} * indexEntryBytes;
    return (end + pageBytes - 1) / pageBytes * pageBytes;
}

}  // namespace

PQKeyFile::PQKeyFile(
    std::string const& path,
    std::uint32_t slots,
    beast::Journal j)
    : path_(path), slotCount_(slots), j_(j)
{
    if (slotCount_ == 0 || path_.empty())
        return;

    fd_ = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0)
    {
        JLOG(j_.warn()) << "PQKeyFile: cannot open " << path_ << ": "
                        << std::strerror(errno);
        return;
    }

    slots_.resize(slotCount_);
    if (!load() && !create())
    {
        fail("cannot initialise");
        return;
    }

    JLOG(j_.info()) << "PQKeyFile: " << path_ << ", " << slotCount_
                    << " slots, " << index_.size() << " keys";
}

PQKeyFile::~PQKeyFile()
{
    if (fd_ >= 0)
        ::close(fd_);
}

bool
PQKeyFile::isOpen() const
{
    std::lock_guard lock(mutex_);
    return fd_ >= 0;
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

// Called with the lock held, or from the constructor.
void
PQKeyFile::fail(char const* what)
{
    JLOG(j_.warn()) << "PQKeyFile: " << what << " (" << path_
                    << "): " << std::strerror(errno)
                    << ". The key file is off; keys are read from the ledger.";
    if (fd_ >= 0)
        ::close(fd_);
    fd_ = -1;
    index_.clear();
}

std::uint64_t
PQKeyFile::dataOffset(std::uint32_t slot) const
{
    return dataStart(slotCount_) + std::uint64_t{slot} * slotBytes;
}

bool
PQKeyFile::create()
{
    for (auto& s : slots_)
        s = Slot{};
    index_.clear();
    hand_ = 0;

    // Start from nothing, so that the index reads as zeros (all empty), and
    // size the file without writing it: the slots are filled as they are
    // used.
    if (::ftruncate(fd_, 0) != 0)
        return false;
    std::uint64_t const total = dataOffset(slotCount_);
    if (::ftruncate(fd_, static_cast<off_t>(total)) != 0)
        return false;

    std::uint8_t header[headerBytes] = {};
    std::memcpy(header, fileMagic, sizeof(fileMagic));
    put32(header + 8, fileVersion);
    put32(header + 12, slotBytes);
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
        get32(header + 8) != fileVersion || get32(header + 12) != slotBytes ||
        get32(header + 16) != slotCount_)
        return false;

    struct stat st;
    if (::fstat(fd_, &st) != 0 ||
        static_cast<std::uint64_t>(st.st_size) < dataOffset(slotCount_))
        return false;

    std::vector<std::uint8_t> raw(std::size_t{slotCount_} * indexEntryBytes);
    if (!readAll(fd_, raw.data(), raw.size(), headerBytes))
        return false;

    index_.clear();
    for (std::uint32_t i = 0; i < slotCount_; ++i)
    {
        std::uint8_t const* e = raw.data() + std::size_t{i} * indexEntryBytes;
        std::uint32_t const length = get32(e + 32);
        Slot& s = slots_[i];
        s = Slot{};
        if (length == 0 || length > slotBytes)
            continue;
        s.hash = uint256::fromVoid(e);
        // An index can name one fingerprint twice only if it is damaged;
        // keep the first and let the other slot be reused.
        if (!index_.emplace(s.hash, i).second)
        {
            s = Slot{};
            continue;
        }
        s.length = length;
    }
    return true;
}

// Called with the lock held.
bool
PQKeyFile::writeIndexEntry(std::uint32_t slot)
{
    std::uint8_t e[indexEntryBytes] = {};
    Slot const& s = slots_[slot];
    std::memcpy(e, s.hash.data(), s.hash.size());
    put32(e + 32, s.length);
    return writeAll(
        fd_, e, sizeof(e), headerBytes + std::uint64_t{slot} * indexEntryBytes);
}

std::optional<Blob>
PQKeyFile::get(uint256 const& hash)
{
    std::uint32_t slot;
    std::uint32_t length;
    int fd;
    {
        std::lock_guard lock(mutex_);
        if (fd_ < 0)
            return std::nullopt;
        auto const it = index_.find(hash);
        if (it == index_.end())
        {
            ++stats_.misses;
            return std::nullopt;
        }
        slot = it->second;
        slots_[slot].referenced = true;
        length = slots_[slot].length;
        fd = fd_;
    }

    // Read without the lock. If the slot is being given to another key
    // meanwhile, the bytes read will not have this fingerprint, and that
    // is checked next.
    Blob key(length);
    bool const read = readAll(fd, key.data(), key.size(), dataOffset(slot));

    if (read && sha512Half(makeSlice(key)) == hash)
    {
        std::lock_guard lock(mutex_);
        ++stats_.hits;
        return key;
    }

    std::lock_guard lock(mutex_);
    ++stats_.misses;
    // Still this key's slot? Then what is in it is damaged: forget it.
    if (fd_ >= 0)
    {
        auto const it = index_.find(hash);
        if (it != index_.end() && it->second == slot)
        {
            ++stats_.rejected;
            index_.erase(it);
            slots_[slot] = Slot{};
            if (!writeIndexEntry(slot))
                fail("cannot write index");
        }
    }
    return std::nullopt;
}

void
PQKeyFile::put(uint256 const& hash, Slice const& key)
{
    if (key.empty() || key.size() > slotBytes)
        return;

    std::lock_guard lock(mutex_);
    if (fd_ < 0)
        return;

    if (auto const it = index_.find(hash); it != index_.end())
    {
        slots_[it->second].referenced = true;
        return;
    }

    // Clock: take the first slot that is empty or has not been read since
    // the hand last passed it. Two turns always find one.
    std::uint32_t victim = hand_;
    for (std::uint64_t n = 0; n < std::uint64_t{slotCount_} * 2; ++n)
    {
        Slot& s = slots_[hand_];
        victim = hand_;
        hand_ = (hand_ + 1) % slotCount_;
        if (s.length == 0)
            break;
        if (!s.referenced)
            break;
        s.referenced = false;
    }

    Slot& s = slots_[victim];
    if (s.length != 0)
    {
        index_.erase(s.hash);
        ++stats_.evictions;
    }

    // The data, then the index entry that names it. A crash in between
    // leaves an entry whose bytes do not match its fingerprint, which a
    // read discards.
    if (!writeAll(fd_, key.data(), key.size(), dataOffset(victim)))
    {
        s = Slot{};
        fail("cannot write key");
        return;
    }
    s.hash = hash;
    s.length = static_cast<std::uint32_t>(key.size());
    s.referenced = true;
    if (!writeIndexEntry(victim))
    {
        fail("cannot write index");
        return;
    }
    index_.emplace(hash, victim);
    ++stats_.writes;
}

}  // namespace ripple
