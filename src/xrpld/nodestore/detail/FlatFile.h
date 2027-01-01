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

#ifndef RIPPLE_NODESTORE_FLATFILE_H_INCLUDED
#define RIPPLE_NODESTORE_FLATFILE_H_INCLUDED

#include <xrpl/basics/contract.h>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ripple {
namespace NodeStore {
namespace flat {

/** How hard a flush pushes data towards stable storage.

    none  Never sync. The kernel writes back on its own schedule. Survives
          a process crash; a power loss may leave the store inconsistent
          and in need of a rebuild.
    data  fsync (fdatasync on Linux). Survives a process crash and, on
          Linux, a power loss.
    full  As data, but uses F_FULLFSYNC on macOS so the drive cache is
          flushed too. Much slower; only meaningful on Apple platforms.
*/
enum class SyncMode { none, data, full };

inline SyncMode
parseSyncMode(std::string const& s)
{
    if (s.empty() || boost::iequals(s, "data") || boost::iequals(s, "fsync"))
        return SyncMode::data;
    if (boost::iequals(s, "none") || boost::iequals(s, "off"))
        return SyncMode::none;
    if (boost::iequals(s, "full"))
        return SyncMode::full;
    Throw<std::runtime_error>(
        "Invalid sync_mode '" + s + "': must be none, data or full");
}

inline char const*
to_string(SyncMode m)
{
    switch (m)
    {
        case SyncMode::none:
            return "none";
        case SyncMode::data:
            return "data";
        case SyncMode::full:
            return "full";
    }
    return "unknown";
}

// Unaligned access to the native (little-endian) integers in file records.
// Shared here because a unity build may compile both stores together.

inline void
put32(std::uint8_t* p, std::uint32_t v)
{
    std::memcpy(p, &v, 4);
}

inline void
put64(std::uint8_t* p, std::uint64_t v)
{
    std::memcpy(p, &v, 8);
}

inline std::uint32_t
get32(std::uint8_t const* p)
{
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline std::uint64_t
get64(std::uint8_t const* p)
{
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

/** Write accounting for one class of file. */
struct IoCounters
{
    std::atomic<std::uint64_t> bytesWritten{0};
    std::atomic<std::uint64_t> writeCalls{0};
    std::atomic<std::uint64_t> syncCalls{0};
};

[[noreturn]] inline void
throwErrno(char const* what, std::string const& path)
{
    Throw<std::runtime_error>(
        std::string(what) + " " + path + ": " + std::strerror(errno));
}

inline void
syncFd(int fd, SyncMode mode, std::string const& path, IoCounters& io)
{
    if (mode == SyncMode::none)
        return;
    ++io.syncCalls;
#if defined(F_FULLFSYNC)
    if (mode == SyncMode::full)
    {
        // Plain fsync does not flush the drive cache on macOS, so falling
        // back to it would not give what sync_mode=full promises.
        while (::fcntl(fd, F_FULLFSYNC) != 0)
        {
            if (errno != EINTR)
                throwErrno("F_FULLFSYNC", path);
        }
        return;
    }
#endif
#if defined(__linux__)
    while (::fdatasync(fd) != 0)
#else
    while (::fsync(fd) != 0)
#endif
    {
        if (errno != EINTR)
            throwErrno("sync", path);
    }
}

/** A file read and written with positional I/O. */
class File
{
public:
    File() = default;
    File(File const&) = delete;
    File&
    operator=(File const&) = delete;

    File(File&& other) noexcept : fd_(other.fd_), path_(std::move(other.path_))
    {
        other.fd_ = -1;
    }

    File&
    operator=(File&& other) noexcept
    {
        if (this != &other)
        {
            close();
            fd_ = other.fd_;
            path_ = std::move(other.path_);
            other.fd_ = -1;
        }
        return *this;
    }

    ~File()
    {
        close();
    }

    void
    open(std::string const& path)
    {
        close();
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ < 0)
            throwErrno("open", path);
        path_ = path;
    }

    bool
    isOpen() const
    {
        return fd_ >= 0;
    }

    void
    close()
    {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = -1;
    }

    std::string const&
    path() const
    {
        return path_;
    }

    std::uint64_t
    size() const
    {
        struct stat st;
        if (::fstat(fd_, &st) != 0)
            throwErrno("fstat", path_);
        return static_cast<std::uint64_t>(st.st_size);
    }

    /** Bytes the filesystem has actually allocated for this file. */
    std::uint64_t
    allocatedBytes() const
    {
        struct stat st;
        if (::fstat(fd_, &st) != 0)
            throwErrno("fstat", path_);
        return static_cast<std::uint64_t>(st.st_blocks) * 512;
    }

    void
    write(
        void const* data,
        std::size_t size,
        std::uint64_t offset,
        IoCounters& io)
    {
        auto p = static_cast<char const*>(data);
        std::size_t left = size;
        while (left)
        {
            auto const n = ::pwrite(fd_, p, left, static_cast<off_t>(offset));
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                throwErrno("pwrite", path_);
            }
            p += n;
            left -= static_cast<std::size_t>(n);
            offset += static_cast<std::uint64_t>(n);
        }
        io.bytesWritten += size;
        ++io.writeCalls;
    }

    /** Read up to size bytes. Returns fewer only at end of file. */
    std::size_t
    read(void* data, std::size_t size, std::uint64_t offset) const
    {
        auto p = static_cast<char*>(data);
        std::size_t done = 0;
        while (done < size)
        {
            auto const n = ::pread(
                fd_, p + done, size - done, static_cast<off_t>(offset + done));
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                throwErrno("pread", path_);
            }
            if (n == 0)
                break;
            done += static_cast<std::size_t>(n);
        }
        return done;
    }

    void
    truncate(std::uint64_t size)
    {
        if (::ftruncate(fd_, static_cast<off_t>(size)) != 0)
            throwErrno("ftruncate", path_);
    }

    void
    sync(SyncMode mode, IoCounters& io)
    {
        syncFd(fd_, mode, path_, io);
    }

private:
    int fd_ = -1;
    std::string path_;
};

/** Make a rename or unlink in this directory durable. */
inline void
syncDirectory(std::string const& dir, SyncMode mode, IoCounters& io)
{
    if (mode == SyncMode::none)
        return;
    int const fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        throwErrno("open", dir);
    try
    {
        syncFd(fd, SyncMode::data, dir, io);
    }
    catch (...)
    {
        ::close(fd);
        throw;
    }
    ::close(fd);
}

/** Create dir and any missing parents, making their names durable.

    Syncing a directory does not make its own entry in its parent durable,
    so the parent of every directory created here is synced too, and in a
    durable mode the parent of dir is synced on every call: an earlier
    call may have created it and failed before its barrier.
*/
inline void
createDirectories(
    boost::filesystem::path const& dir,
    SyncMode mode,
    IoCounters& io)
{
    namespace fs = boost::filesystem;
    auto const target = fs::absolute(dir);
    std::vector<fs::path> missing;
    for (auto p = target; !p.empty() && !fs::exists(p); p = p.parent_path())
        missing.push_back(p);
    if (!missing.empty())
        fs::create_directories(target);
    if (mode == SyncMode::none)
        return;
    if (missing.empty())
        missing.push_back(target);
    for (auto it = missing.rbegin(); it != missing.rend(); ++it)
    {
        auto const parent = it->parent_path();
        if (!parent.empty())
            syncDirectory(parent.string(), mode, io);
    }
}

/** Sum of the blocks allocated to every regular file under dir. */
inline std::uint64_t
allocatedBytes(boost::filesystem::path const& dir)
{
    namespace fs = boost::filesystem;
    std::uint64_t total = 0;
    boost::system::error_code ec;
    if (!fs::exists(dir, ec))
        return 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec))
    {
        struct stat st;
        if (::lstat(it->path().c_str(), &st) == 0 && S_ISREG(st.st_mode))
            total += static_cast<std::uint64_t>(st.st_blocks) * 512;
    }
    return total;
}

}  // namespace flat
}  // namespace NodeStore
}  // namespace ripple

#endif
