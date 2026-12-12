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

#include <xrpld/shamap/LargeLeafStore.h>
#include <xrpld/shamap/SHAMapTreeNode.h>
#include <xrpl/basics/contract.h>

#include <boost/lexical_cast.hpp>

#include <cerrno>
#include <cstring>
#include <limits>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace ripple {

LargeLeafStore::Setup
LargeLeafStore::setup(
    Section const& nodeDb,
    std::string const& databasePath,
    bool nullBackend)
{
    Setup s;

    if (auto const v = nodeDb.get("hot_key_cache"))
    {
        std::size_t n = 0;
        try
        {
            // lexical_cast to an unsigned type accepts "-1"; refuse a sign.
            if (v->empty() ||
                v->find_first_not_of("0123456789") != std::string::npos)
                throw boost::bad_lexical_cast();
            n = boost::lexical_cast<std::size_t>(*v);
        }
        catch (boost::bad_lexical_cast const&)
        {
            Throw<std::runtime_error>(
                "Invalid [node_db] hot_key_cache: '" + *v +
                "' (expected a number of entries, 0 to turn it off)");
        }
        if (n > maxHotKeys)
            Throw<std::runtime_error>(
                "Invalid [node_db] hot_key_cache: " + std::to_string(n) +
                " is more than " + std::to_string(maxHotKeys));
        s.hotKeys = n;
    }

    if (nullBackend)
    {
        if (auto const p = nodeDb.get("large_leaf_spill_path");
            p && !p->empty())
            s.spillDir = *p;
        else if (auto const q = nodeDb.get("path"); q && !q->empty())
            s.spillDir = *q;
        else
            s.spillDir = databasePath;
    }

    return s;
}

LargeLeafStore::LargeLeafStore(Setup const& setup, beast::Journal j)
    : hotKeys_(setup.hotKeys), j_(j)
{
    if (!setup.spillDir.empty())
    {
        std::string const path = setup.spillDir + "/" + spillFileName;
        fd_ =
            ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd_ < 0)
        {
            JLOG(j_.warn())
                << "LargeLeafStore: cannot open " << path << ": "
                << std::strerror(errno) << ". Large leaves stay in memory.";
        }
        else
        {
            // Lives only as long as the process, like the rwdb node store.
            ::unlink(path.c_str());
            JLOG(j_.info())
                << "LargeLeafStore: spill file in " << setup.spillDir;
        }
    }
    JLOG(j_.info()) << "LargeLeafStore: hot-key cache of " << hotKeys_
                    << " entries";
}

LargeLeafStore::~LargeLeafStore()
{
    if (fd_ >= 0)
        ::close(fd_);
}

std::shared_ptr<SHAMapTreeNode>
LargeLeafStore::hot(uint256 const& hash)
{
    if (hotKeys_ == 0)
        return {};
    std::lock_guard lock(hotMutex_);
    auto const it = hotIndex_.find(hash);
    if (it == hotIndex_.end())
    {
        ++stats_.hotMisses;
        return {};
    }
    ++stats_.hotHits;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->second;
}

void
LargeLeafStore::remember(
    uint256 const& hash,
    std::shared_ptr<SHAMapTreeNode> node)
{
    if (hotKeys_ == 0 || !node)
        return;

    // Nodes dropped here are destroyed after the lock is released.
    std::vector<std::shared_ptr<SHAMapTreeNode>> released;
    std::lock_guard lock(hotMutex_);
    if (auto const it = hotIndex_.find(hash); it != hotIndex_.end())
    {
        lru_.splice(lru_.begin(), lru_, it->second);
        released.push_back(std::move(it->second->second));
        it->second->second = std::move(node);
        return;
    }
    lru_.emplace_front(hash, std::move(node));
    hotIndex_.emplace(hash, lru_.begin());
    while (lru_.size() > hotKeys_)
    {
        released.push_back(std::move(lru_.back().second));
        hotIndex_.erase(lru_.back().first);
        lru_.pop_back();
        ++stats_.hotEvictions;
    }
}

std::size_t
LargeLeafStore::hotSize() const
{
    std::lock_guard lock(hotMutex_);
    return lru_.size();
}

bool
LargeLeafStore::spilled(uint256 const& hash) const
{
    if (fd_ < 0)
        return false;
    std::lock_guard lock(spillMutex_);
    return spillIndex_.count(hash) != 0;
}

bool
LargeLeafStore::spill(uint256 const& hash, Slice data)
{
    if (fd_ < 0 || data.empty() ||
        data.size() > std::numeric_limits<std::uint32_t>::max())
        return false;

    std::uint64_t offset;
    {
        std::lock_guard lock(spillMutex_);
        if (spillIndex_.count(hash))
            return true;
        offset = end_;
        end_ += data.size();
    }

    // Write without the lock. The range is ours alone; readers cannot find
    // it until it is in the index below.
    std::size_t done = 0;
    while (done < data.size())
    {
        auto const n = ::pwrite(
            fd_,
            data.data() + done,
            data.size() - done,
            static_cast<off_t>(offset + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            JLOG(j_.warn()) << "LargeLeafStore: cannot write to the spill "
                            << "file: " << std::strerror(errno)
                            << ". The leaf stays in memory.";
            return false;
        }
        done += static_cast<std::size_t>(n);
    }

    std::lock_guard lock(spillMutex_);
    // Someone else may have written the same hash meanwhile; theirs stays.
    if (spillIndex_
            .emplace(
                hash, Extent{offset, static_cast<std::uint32_t>(data.size())})
            .second)
    {
        ++stats_.spillWrites;
        stats_.spillBytes += data.size();
    }
    return true;
}

std::optional<Blob>
LargeLeafStore::readSpill(uint256 const& hash) const
{
    if (fd_ < 0)
        return std::nullopt;

    Extent e;
    {
        std::lock_guard lock(spillMutex_);
        auto const it = spillIndex_.find(hash);
        if (it == spillIndex_.end())
            return std::nullopt;
        e = it->second;
        ++stats_.spillReads;
    }

    // Written extents never change, so this needs no lock.
    Blob data(e.size);
    std::size_t done = 0;
    while (done < data.size())
    {
        auto const n = ::pread(
            fd_,
            data.data() + done,
            data.size() - done,
            static_cast<off_t>(e.offset + done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            JLOG(j_.error()) << "LargeLeafStore: cannot read the spill file: "
                             << std::strerror(errno);
            return std::nullopt;
        }
        done += static_cast<std::size_t>(n);
    }
    return data;
}

LargeLeafStore::Stats
LargeLeafStore::stats() const
{
    Stats s;
    {
        std::lock_guard lock(hotMutex_);
        s.hotHits = stats_.hotHits;
        s.hotMisses = stats_.hotMisses;
        s.hotEvictions = stats_.hotEvictions;
    }
    std::lock_guard lock(spillMutex_);
    s.spillWrites = stats_.spillWrites;
    s.spillReads = stats_.spillReads;
    s.spillBytes = stats_.spillBytes;
    return s;
}

}  // namespace ripple
