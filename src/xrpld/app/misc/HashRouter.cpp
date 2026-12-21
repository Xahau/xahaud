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

#include <xrpld/app/misc/HashRouter.h>

#include <algorithm>

namespace ripple {

namespace {
thread_local std::vector<uint256> const* tlEmittedOverlay = nullptr;
}  // namespace

HashRouter::ScopedEmittedOverlay::ScopedEmittedOverlay(
    std::vector<uint256> const& ids) noexcept
    : prev_(tlEmittedOverlay)
{
    tlEmittedOverlay = &ids;
}

HashRouter::ScopedEmittedOverlay::~ScopedEmittedOverlay()
{
    tlEmittedOverlay = prev_;
}

auto
HashRouter::emplace(Shard& shard, uint256 const& key) -> std::pair<Entry&, bool>
{
    auto iter = shard.suppressionMap.find(key);

    if (iter != shard.suppressionMap.end())
    {
        shard.suppressionMap.touch(iter);
        return std::make_pair(std::ref(iter->second), false);
    }

    // See if any suppressions need to be expired
    expire(shard.suppressionMap, holdTime_);

    return std::make_pair(
        std::ref(shard.suppressionMap.emplace(key, Entry()).first->second),
        true);
}

void
HashRouter::addSuppression(uint256 const& key)
{
    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    emplace(shard, key);
}

bool
HashRouter::addSuppressionPeer(uint256 const& key, PeerShortID peer)
{
    return addSuppressionPeerWithStatus(key, peer).first;
}

std::pair<bool, std::optional<Stopwatch::time_point>>
HashRouter::addSuppressionPeerWithStatus(const uint256& key, PeerShortID peer)
{
    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    auto result = emplace(shard, key);
    result.first.addPeer(peer);
    return {result.second, result.first.relayed()};
}

bool
HashRouter::addSuppressionPeer(uint256 const& key, PeerShortID peer, int& flags)
{
    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    auto [s, created] = emplace(shard, key);
    s.addPeer(peer);
    flags = s.getFlags();
    return created;
}

bool
HashRouter::shouldProcess(
    uint256 const& key,
    PeerShortID peer,
    int& flags,
    std::chrono::seconds tx_interval)
{
    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    auto result = emplace(shard, key);
    auto& s = result.first;
    s.addPeer(peer);
    flags = s.getFlags();
    return s.shouldProcess(shard.suppressionMap.clock().now(), tx_interval);
}

int
HashRouter::getFlags(uint256 const& key)
{
    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    int flags = emplace(shard, key).first.getFlags();
    if (auto const* overlay = tlEmittedOverlay; overlay &&
        !(flags & SF_EMITTED) &&
        std::find(overlay->begin(), overlay->end(), key) != overlay->end())
        flags |= SF_EMITTED;
    return flags;
}

bool
HashRouter::setFlags(uint256 const& key, int flags)
{
    XRPL_ASSERT(flags, "ripple::HashRouter::setFlags : valid input");

    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    auto& s = emplace(shard, key).first;

    if ((s.getFlags() & flags) == flags)
        return false;

    s.setFlags(flags);
    return true;
}

auto
HashRouter::shouldRelay(uint256 const& key)
    -> std::optional<std::set<PeerShortID>>
{
    auto& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);

    auto& s = emplace(shard, key).first;

    if (!s.shouldRelay(shard.suppressionMap.clock().now(), holdTime_))
        return std::nullopt;

    return s.releasePeerSet();
}

}  // namespace ripple
