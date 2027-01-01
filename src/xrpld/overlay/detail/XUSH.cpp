//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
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

#include <xrpld/overlay/detail/XUSH.h>

#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/address_v6.hpp>

#include <algorithm>
#include <cstring>
#include <iterator>

namespace ripple {
namespace xush {

namespace {

char const peersTag[tagSize] = {'X', 'U', 'S', 'H', 'P', 'E', 'E', 'R'};
char const txnTag[tagSize] = {'X', 'U', 'S', 'H', 'T', 'X', 'N', 'F'};

void
putU32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

std::uint32_t
getU32(std::uint8_t const* p)
{
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
        (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}

}  // namespace

MessageType
classify(Slice datagram)
{
    if (datagram.size() < tagSize)
        return MessageType::unknown;

    if (std::memcmp(datagram.data(), peersTag, tagSize) == 0)
        return MessageType::peers;

    if (std::memcmp(datagram.data(), txnTag, tagSize) == 0)
        return MessageType::txn;

    return MessageType::unknown;
}

Buffer
encodePeers(std::vector<beast::IP::Endpoint> const& endpoints)
{
    std::vector<beast::IP::Endpoint const*> v4;
    std::vector<beast::IP::Endpoint const*> v6;

    for (auto const& ep : endpoints)
    {
        if (v4.size() + v6.size() == maxAdvertisedPeers)
            break;

        if (ep.address().is_v4())
            v4.push_back(&ep);
        else
            v6.push_back(&ep);
    }

    Buffer datagram(tagSize + 2 + v4.size() * 8 + v6.size() * 20);
    auto p = datagram.data();

    std::memcpy(p, peersTag, tagSize);
    p += tagSize;
    *p++ = static_cast<std::uint8_t>(v4.size());
    *p++ = static_cast<std::uint8_t>(v6.size());

    for (auto const ep : v4)
    {
        auto const bytes = ep->address().to_v4().to_bytes();
        std::memcpy(p, bytes.data(), bytes.size());
        putU32(p + 4, ep->port());
        p += 8;
    }

    for (auto const ep : v6)
    {
        auto const bytes = ep->address().to_v6().to_bytes();
        std::memcpy(p, bytes.data(), bytes.size());
        putU32(p + 16, ep->port());
        p += 20;
    }

    return datagram;
}

std::optional<std::vector<beast::IP::Endpoint>>
decodePeers(Slice datagram)
{
    if (classify(datagram) != MessageType::peers ||
        datagram.size() < tagSize + 2)
        return std::nullopt;

    auto p = datagram.data() + tagSize;
    std::size_t const n4 = p[0];
    std::size_t const n6 = p[1];
    p += 2;

    if (n4 + n6 > maxAdvertisedPeers ||
        datagram.size() != tagSize + 2 + n4 * 8 + n6 * 20)
        return std::nullopt;

    std::vector<beast::IP::Endpoint> endpoints;
    endpoints.reserve(n4 + n6);

    for (std::size_t i = 0; i < n4; ++i, p += 8)
    {
        auto const port = getU32(p + 4);
        if (port > 0xFFFF)
            return std::nullopt;

        boost::asio::ip::address_v4::bytes_type bytes;
        std::memcpy(bytes.data(), p, bytes.size());
        endpoints.emplace_back(
            boost::asio::ip::address_v4(bytes),
            static_cast<std::uint16_t>(port));
    }

    for (std::size_t i = 0; i < n6; ++i, p += 20)
    {
        auto const port = getU32(p + 16);
        if (port > 0xFFFF)
            return std::nullopt;

        boost::asio::ip::address_v6::bytes_type bytes;
        std::memcpy(bytes.data(), p, bytes.size());
        endpoints.emplace_back(
            boost::asio::ip::address_v6(bytes),
            static_cast<std::uint16_t>(port));
    }

    return endpoints;
}

std::vector<Buffer>
encodeTxn(Slice txn, uint256 const& txid, std::size_t maxPayload)
{
    if (txn.empty() || txn.size() > maxTxnSize || maxPayload == 0)
        return {};

    std::size_t const count = (txn.size() + maxPayload - 1) / maxPayload;
    if (count > maxFragments)
        return {};

    std::vector<Buffer> datagrams;
    datagrams.reserve(count);

    for (std::size_t i = 0; i < count; ++i)
    {
        auto const offset = i * maxPayload;
        auto const size = std::min(maxPayload, txn.size() - offset);

        auto& datagram = datagrams.emplace_back(txnHeaderSize + size);
        auto const p = datagram.data();

        std::memcpy(p, txnTag, tagSize);
        std::memcpy(p + tagSize, txid.data(), txid.size());
        putU32(p + 40, static_cast<std::uint32_t>(txn.size()));
        putU32(p + 44, static_cast<std::uint32_t>(count));
        putU32(p + 48, static_cast<std::uint32_t>(i));
        std::memcpy(p + txnHeaderSize, txn.data() + offset, size);
    }

    return datagrams;
}

std::optional<TxnFragment>
decodeTxnFragment(Slice datagram)
{
    if (classify(datagram) != MessageType::txn ||
        datagram.size() <= txnHeaderSize)
        return std::nullopt;

    auto const p = datagram.data();

    TxnFragment fragment;
    fragment.txid = uint256::fromVoid(p + tagSize);
    fragment.totalSize = getU32(p + 40);
    fragment.count = getU32(p + 44);
    fragment.index = getU32(p + 48);
    fragment.payload =
        Slice(p + txnHeaderSize, datagram.size() - txnHeaderSize);

    if (fragment.totalSize == 0 || fragment.totalSize > maxTxnSize ||
        fragment.count == 0 || fragment.count > maxFragments ||
        fragment.count > fragment.totalSize ||
        fragment.index >= fragment.count ||
        fragment.payload.size() > fragment.totalSize)
        return std::nullopt;

    return fragment;
}

//------------------------------------------------------------------------------

Reassembler::Reassembler(
    std::size_t maxPending,
    std::size_t maxBytes,
    std::chrono::seconds timeout,
    std::size_t maxPerSubnet)
    : maxPending_(maxPending)
    , maxBytes_(maxBytes)
    , timeout_(timeout)
    , maxPerSubnet_(maxPerSubnet)
{
}

beast::IP::Address
Reassembler::subnet(beast::IP::Address const& address)
{
    if (address.is_v6())
    {
        auto const v6 = address.to_v6();
        if (!v6.is_v4_mapped())
        {
            auto bytes = v6.to_bytes();
            std::fill(bytes.begin() + 6, bytes.end(), 0);
            return boost::asio::ip::address_v6(bytes);
        }
        return subnet(
            boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, v6));
    }

    auto bytes = address.to_v4().to_bytes();
    bytes[3] = 0;
    return boost::asio::ip::address_v4(bytes);
}

template <class Predicate>
bool
Reassembler::evictOldest(Predicate&& pred)
{
    auto oldest = partials_.end();
    for (auto it = partials_.begin(); it != partials_.end(); ++it)
    {
        if (pred(*it) &&
            (oldest == partials_.end() ||
             it->second.started < oldest->second.started))
            oldest = it;
    }
    if (oldest == partials_.end())
        return false;
    erase(oldest);
    return true;
}

Reassembler::Result
Reassembler::add(
    beast::IP::Endpoint const& source,
    TxnFragment const& fragment,
    clock_type::time_point now)
{
    // Most transactions fit in a single datagram and need no state.
    if (fragment.count == 1)
    {
        if (fragment.payload.size() != fragment.totalSize)
            return {Status::invalid, {}};

        return {Status::complete, Buffer(fragment.payload)};
    }

    expire(now);

    Key const key{fragment.txid, source};
    auto it = partials_.find(key);

    if (it == partials_.end())
    {
        auto const net = subnet(source.address());

        // A subnet holds at most maxPerSubnet_ partial transactions: past
        // that its own oldest gives way.
        if (auto const n = perSubnet_.find(net);
            n != perSubnet_.end() && n->second >= maxPerSubnet_)
            evictOldest([&](Map::value_type const& p) {
                return subnet(p.first.second.address()) == net;
            });

        // When the table is full the oldest partial transaction gives way, so
        // first fragments from forged senders can't hold it: to keep a new
        // transaction out they would have to start maxPending_ others, start
        // maxPerSubnet_ others from its sender's own subnet, or fill the byte
        // limit, before its last fragment arrives.
        if (partials_.size() >= maxPending_)
            evictOldest([](Map::value_type const&) { return true; });

        if (partials_.size() >= maxPending_ || maxPerSubnet_ == 0)
            return {Status::overloaded, {}};

        Partial partial;
        partial.started = now;
        partial.totalSize = fragment.totalSize;
        partial.count = fragment.count;
        it = partials_.emplace(key, std::move(partial)).first;
        ++perSubnet_[net];
    }
    else if (
        it->second.totalSize != fragment.totalSize ||
        it->second.count != fragment.count)
    {
        erase(it);
        return {Status::invalid, {}};
    }

    auto& partial = it->second;

    // Repeated fragments are ignored
    if (partial.fragments.count(fragment.index) != 0)
        return {Status::pending, {}};

    if (partial.received + fragment.payload.size() > partial.totalSize)
    {
        erase(it);
        return {Status::invalid, {}};
    }

    // A transaction that would pass the byte limit on its own is refused
    // without discarding any others for it.
    auto const cost = fragment.payload.size() + fragmentOverhead;
    if (partial.cost + cost > maxBytes_)
    {
        if (partial.fragments.empty())
            erase(it);
        return {Status::overloaded, {}};
    }

    // The oldest other partial transactions give way to a fragment that would
    // pass the byte limit.
    while (
        bytes_ + cost > maxBytes_ &&
        evictOldest([&](Map::value_type const& p) { return p.first != key; }))
    {
    }

    partial.fragments.emplace(fragment.index, Buffer(fragment.payload));
    partial.received += fragment.payload.size();
    partial.cost += cost;
    bytes_ += cost;

    if (partial.fragments.size() < partial.count)
        return {Status::pending, {}};

    if (partial.received != partial.totalSize)
    {
        erase(it);
        return {Status::invalid, {}};
    }

    // All fragments are present and std::map keeps them in index order
    Buffer txn(partial.totalSize);
    auto p = txn.data();
    for (auto const& [index, payload] : partial.fragments)
    {
        std::memcpy(p, payload.data(), payload.size());
        p += payload.size();
    }

    erase(it);
    return {Status::complete, std::move(txn)};
}

void
Reassembler::expire(clock_type::time_point now)
{
    for (auto it = partials_.begin(); it != partials_.end();)
    {
        if (now - it->second.started > timeout_)
            erase(it++);
        else
            ++it;
    }
}

void
Reassembler::erase(Map::iterator it)
{
    bytes_ -= it->second.cost;
    auto const n = perSubnet_.find(subnet(it->first.second.address()));
    if (n != perSubnet_.end() && --n->second == 0)
        perSubnet_.erase(n);
    partials_.erase(it);
}

//------------------------------------------------------------------------------

SourceLimiter::SourceLimiter(double rate, double burst, std::size_t maxSources)
    : rate_(rate), burst_(burst), maxSources_(maxSources)
{
}

beast::IP::Address
SourceLimiter::key(beast::IP::Address const& address)
{
    if (!address.is_v6())
        return address;

    auto const v6 = address.to_v6();
    if (v6.is_v4_mapped())
        return boost::asio::ip::make_address_v4(boost::asio::ip::v4_mapped, v6);

    // One /64 is one source: a host is usually given a whole /64.
    auto bytes = v6.to_bytes();
    std::fill(bytes.begin() + 8, bytes.end(), 0);
    return boost::asio::ip::address_v6(bytes);
}

void
SourceLimiter::refill(Bucket& bucket, clock_type::time_point now) const
{
    if (now > bucket.last)
    {
        std::chrono::duration<double> const elapsed = now - bucket.last;
        bucket.tokens =
            std::min(burst_, bucket.tokens + elapsed.count() * rate_);
        bucket.last = now;
    }
}

SourceLimiter::Map::iterator
SourceLimiter::find(
    beast::IP::Address const& address,
    clock_type::time_point now)
{
    auto const k = key(address);
    if (auto it = buckets_.find(k); it != buckets_.end())
    {
        refill(it->second, now);
        return it;
    }

    // A sweep visits every source, so a full table is swept at most once per
    // sweepInterval rather than for each datagram from a new source.
    if (buckets_.size() >= maxSources_ && now >= nextSweep_)
    {
        nextSweep_ = now + sweepInterval;
        for (auto it = buckets_.begin(); it != buckets_.end();)
        {
            refill(it->second, now);
            if (it->second.tokens >= burst_)
                it = buckets_.erase(it);
            else
                ++it;
        }
    }

    if (buckets_.size() >= maxSources_)
        return buckets_.end();

    return buckets_.emplace(k, Bucket{burst_, now}).first;
}

bool
SourceLimiter::admit(
    beast::IP::Address const& source,
    clock_type::time_point now)
{
    std::lock_guard lock(mutex_);
    auto const it = find(source, now);
    if (it == buckets_.end() || it->second.tokens < 1.0)
        return false;
    it->second.tokens -= 1.0;
    return true;
}

void
SourceLimiter::penalize(
    beast::IP::Address const& source,
    int cost,
    clock_type::time_point now)
{
    if (cost <= 0)
        return;
    std::lock_guard lock(mutex_);
    auto const it = find(source, now);
    if (it == buckets_.end())
        return;
    it->second.tokens = std::max(defaultFloor, it->second.tokens - cost);
    it->second.penalties += static_cast<std::uint64_t>(cost);
}

std::uint64_t
SourceLimiter::penalties(beast::IP::Address const& source) const
{
    std::lock_guard lock(mutex_);
    auto const it = buckets_.find(key(source));
    return it == buckets_.end() ? 0 : it->second.penalties;
}

std::size_t
SourceLimiter::size() const
{
    std::lock_guard lock(mutex_);
    return buckets_.size();
}

}  // namespace xush
}  // namespace ripple
