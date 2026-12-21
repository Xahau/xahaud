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

#ifndef RIPPLE_BASICS_TAGGEDCACHE_H_INCLUDED
#define RIPPLE_BASICS_TAGGEDCACHE_H_INCLUDED

#include <xrpl/basics/Log.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/clock/abstract_clock.h>
#include <xrpl/beast/insight/Insight.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ripple {

/** Map/cache combination.
    This class implements a cache and a map. The cache keeps objects alive
    in the map. The map allows multiple code paths that reference objects
    with the same tag to get the same actual object.

    So long as data is in the cache, it will stay in memory.
    If it stays in memory even after it is ejected from the cache,
    the map will track it.

    @note Callers must not modify data objects that are stored in the cache
          unless they hold their own lock over all cache operations.
*/
template <
    class Key,
    class T,
    bool IsKeyCache = false,
    class Hash = hardened_hash<>,
    class KeyEqual = std::equal_to<Key>,
    class Mutex = std::recursive_mutex>
class TaggedCache
{
public:
    using mutex_type = Mutex;
    using key_type = Key;
    using mapped_type = T;
    using clock_type = beast::abstract_clock<std::chrono::steady_clock>;

private:
    static constexpr std::size_t NumShards = 256;
    static_assert(
        (NumShards & (NumShards - 1)) == 0,
        "NumShards must be a power of two");

public:
    TaggedCache(
        std::string const& name,
        int size,
        clock_type::duration expiration,
        clock_type& clock,
        beast::Journal journal,
        beast::insight::Collector::ptr const& collector =
            beast::insight::NullCollector::New())
        : m_journal(journal)
        , m_clock(clock)
        , m_stats(
              name,
              std::bind(&TaggedCache::collect_metrics, this),
              collector)
        , m_name(name)
        , m_target_size(size)
        , m_target_age(expiration.count())
        , m_touch_granularity(computeTouchGranularity(expiration).count())
    {
    }

public:
    /** Return the clock associated with the cache. */
    clock_type&
    clock()
    {
        return m_clock;
    }

    /** Returns the number of items in the container. */
    std::size_t
    size() const
    {
        std::size_t total = 0;
        for (auto const& shard : m_shards)
            total += shard.track_count.load(std::memory_order_relaxed);
        return total;
    }

    void
    setTargetSize(int s)
    {
        m_target_size.store(s, std::memory_order_relaxed);

        if (s > 0)
        {
            for (auto& shard : m_shards)
            {
                std::lock_guard lock(shard.mutex);
                shard.map.rehash(static_cast<std::size_t>(
                    (s + (s >> 2)) / (shard.map.max_load_factor() * NumShards) +
                    1));
            }
        }

        JLOG(m_journal.debug()) << m_name << " target size set to " << s;
    }

    clock_type::duration
    getTargetAge() const
    {
        return clock_type::duration(
            m_target_age.load(std::memory_order_relaxed));
    }

    void
    setTargetAge(clock_type::duration s)
    {
        m_target_age.store(s.count(), std::memory_order_relaxed);
        m_touch_granularity.store(
            computeTouchGranularity(s).count(), std::memory_order_relaxed);
        JLOG(m_journal.debug()) << m_name << " target age set to " << s.count();
    }

    int
    getCacheSize() const
    {
        std::size_t total = 0;
        for (auto const& shard : m_shards)
            total += shard.cache_count.load(std::memory_order_relaxed);
        return static_cast<int>(total);
    }

    int
    getTrackSize() const
    {
        return static_cast<int>(size());
    }

    float
    getHitRate()
    {
        auto const [hits, misses] = totalHitsAndMisses();
        auto const total = static_cast<float>(hits + misses);
        return hits * (100.0f / std::max(1.0f, total));
    }

    void
    clear()
    {
        for (auto& shard : m_shards)
        {
            map_type toDestroy;
            {
                std::lock_guard lock(shard.mutex);
                toDestroy.swap(shard.map);
                shard.cache_count.store(0, std::memory_order_relaxed);
                shard.track_count.store(0, std::memory_order_relaxed);
            }
        }
    }

    void
    reset()
    {
        for (auto& shard : m_shards)
        {
            map_type toDestroy;
            {
                std::lock_guard lock(shard.mutex);
                toDestroy.swap(shard.map);
                shard.cache_count.store(0, std::memory_order_relaxed);
                shard.track_count.store(0, std::memory_order_relaxed);
                shard.hits.store(0, std::memory_order_relaxed);
                shard.misses.store(0, std::memory_order_relaxed);
            }
        }
    }

    /** Refresh the last access time on a key if present.
        @return `true` If the key was found.
    */
    template <class KeyComparable>
    bool
    touch_if_exists(KeyComparable const& key)
    {
        if constexpr (std::is_same_v<std::decay_t<KeyComparable>, key_type>)
        {
            return touchIfExistsImpl(key);
        }
        else
        {
            return touchIfExistsImpl(key_type(key));
        }
    }

    using SweptPointersVector = std::pair<
        std::vector<std::shared_ptr<mapped_type>>,
        std::vector<std::weak_ptr<mapped_type>>>;

    void
    sweep()
    {
        clock_type::time_point const now(m_clock.now());
        clock_type::time_point when_expire;

        auto const start = std::chrono::steady_clock::now();

        int const targetSize = m_target_size.load(std::memory_order_relaxed);
        clock_type::duration const targetAge = getTargetAge();
        std::size_t const totalSize = size();

        if (targetSize == 0 || (static_cast<int>(totalSize) <= targetSize))
        {
            when_expire = now - targetAge;
        }
        else
        {
            when_expire = now - targetAge * targetSize / totalSize;

            clock_type::duration const minimumAge(std::chrono::seconds(1));
            if (when_expire > (now - minimumAge))
                when_expire = now - minimumAge;

            JLOG(m_journal.trace())
                << m_name << " is growing fast " << totalSize << " of "
                << targetSize << " aging at " << (now - when_expire).count()
                << " of " << targetAge.count();
        }

        for (auto& shard : m_shards)
            sweepShard(shard, when_expire, now);

        JLOG(m_journal.debug())
            << m_name << " TaggedCache sweep lock duration "
            << std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - start)
                   .count()
            << "ms";
    }

    bool
    del(const key_type& key, bool valid)
    {
        // Remove from cache, if !valid, remove from map too. Returns true if
        // removed from cache
        auto& shard = m_shards[shardIndex(key)];
        std::shared_ptr<mapped_type> oldPtr;
        bool ret = false;

        {
            std::lock_guard lock(shard.mutex);

            auto cit = shard.map.find(key);

            if (cit == shard.map.end())
                return false;

            Entry& entry = cit->second;

            if (entry.isCached())
            {
                decAtomic(shard.cache_count);
                oldPtr = std::move(entry.ptr);
                ret = true;
            }

            if (!valid || entry.isExpired())
            {
                shard.map.erase(cit);
                decAtomic(shard.track_count);
            }
        }

        return ret;
    }

    /** Replace aliased objects with originals.

        Due to concurrency it is possible for two separate objects with
        the same content and referring to the same unique "thing" to exist.
        This routine eliminates the duplicate and performs a replacement
        on the callers shared pointer if needed.

        @param key The key corresponding to the object
        @param data A shared pointer to the data corresponding to the object.
        @param replace Function that decides if cache should be replaced

        @return `true` If the key already existed.
    */
public:
    bool
    canonicalize(
        const key_type& key,
        std::shared_ptr<T>& data,
        std::function<bool(std::shared_ptr<T> const&)>&& replace)
    {
        return canonicalizeImpl(key, data, replace);
    }

    bool
    canonicalize_replace_cache(
        const key_type& key,
        std::shared_ptr<T> const& data)
    {
        return canonicalizeImpl(
            key,
            const_cast<std::shared_ptr<T>&>(data),
            [](std::shared_ptr<T> const&) { return true; });
    }

    bool
    canonicalize_replace_client(const key_type& key, std::shared_ptr<T>& data)
    {
        return canonicalizeImpl(
            key, data, [](std::shared_ptr<T> const&) { return false; });
    }

    std::shared_ptr<T>
    fetch(const key_type& key)
    {
        auto const now = m_clock.now();
        auto const granularity = touchGranularity();
        auto& shard = m_shards[shardIndex(key)];
        std::lock_guard lock(shard.mutex);
        auto ret = initialFetch(key, shard, now, granularity);
        if (!ret)
            incAtomic(shard.misses);
        return ret;
    }

    /** Insert the element into the container.
        If the key already exists, nothing happens.
        @return `true` If the element was inserted
    */
    template <class ReturnType = bool>
    auto
    insert(key_type const& key, T const& value)
        -> std::enable_if_t<!IsKeyCache, ReturnType>
    {
        auto p = std::make_shared<T>(std::cref(value));
        return canonicalize_replace_client(key, p);
    }

    template <class ReturnType = bool>
    auto
    insert(key_type const& key) -> std::enable_if_t<IsKeyCache, ReturnType>
    {
        auto& shard = m_shards[shardIndex(key)];
        std::lock_guard lock(shard.mutex);
        clock_type::time_point const now(m_clock.now());
        auto [it, inserted] = shard.map.emplace(
            std::piecewise_construct,
            std::forward_as_tuple(key),
            std::forward_as_tuple(now));
        if (inserted)
        {
            incAtomic(shard.track_count);
        }
        else
        {
            it->second.touch(now, touchGranularity());
        }
        return inserted;
    }

    // VFALCO NOTE It looks like this returns a copy of the data in
    //             the output parameter 'data'. This could be expensive.
    //             Perhaps it should work like standard containers, which
    //             simply return an iterator.
    //
    bool
    retrieve(const key_type& key, T& data)
    {
        // retrieve the value of the stored data
        auto entry = fetch(key);

        if (!entry)
            return false;

        data = *entry;
        return true;
    }

    mutex_type&
    peekMutex()
    {
        return m_mutex;
    }

    std::vector<key_type>
    getKeys() const
    {
        std::vector<key_type> v;
        v.reserve(size());

        for (auto const& shard : m_shards)
        {
            std::lock_guard lock(shard.mutex);
            for (auto const& item : shard.map)
                v.push_back(item.first);
        }

        return v;
    }

    // CachedSLEs functions.
    /** Returns the fraction of cache hits. */
    double
    rate() const
    {
        auto const [hits, misses] = totalHitsAndMisses();
        auto const tot = hits + misses;
        if (tot == 0)
            return 0;
        return double(hits) / tot;
    }

    /** Fetch an item from the cache.
        If the digest was not found, Handler
        will be called with this signature:
            std::shared_ptr<SLE const>(void)
    */
    template <class Handler>
    std::shared_ptr<T>
    fetch(key_type const& digest, Handler const& h)
    {
        auto const now = m_clock.now();
        auto const granularity = touchGranularity();
        auto& shard = m_shards[shardIndex(digest)];
        {
            std::lock_guard lock(shard.mutex);
            if (auto ret = initialFetch(digest, shard, now, granularity))
                return ret;
        }

        auto sle = h();
        if (!sle)
            return {};

        std::lock_guard lock(shard.mutex);
        incAtomic(shard.misses);
        clock_type::time_point const insertNow(m_clock.now());
        auto const [it, inserted] = shard.map.emplace(
            std::piecewise_construct,
            std::forward_as_tuple(digest),
            std::forward_as_tuple(insertNow, sle));
        if (inserted)
        {
            incAtomic(shard.cache_count);
            incAtomic(shard.track_count);
            return it->second.ptr;
        }

        Entry& entry = it->second;
        entry.touch(insertNow, granularity);
        if (entry.isCached())
            return entry.ptr;

        auto cachedData = entry.lock();
        if (cachedData)
        {
            entry.ptr = cachedData;
            incAtomic(shard.cache_count);
            return cachedData;
        }

        entry.ptr = std::move(sle);
        entry.weak_ptr = entry.ptr;
        incAtomic(shard.cache_count);
        return entry.ptr;
    }
    // End CachedSLEs functions.

private:
    struct Stats
    {
        template <class Handler>
        Stats(
            std::string const& prefix,
            Handler const& handler,
            beast::insight::Collector::ptr const& collector)
            : hook(collector->make_hook(handler))
            , size(collector->make_gauge(prefix, "size"))
            , hit_rate(collector->make_gauge(prefix, "hit_rate"))
            , hits(0)
            , misses(0)
        {
        }

        beast::insight::Hook hook;
        beast::insight::Gauge size;
        beast::insight::Gauge hit_rate;

        std::atomic<std::size_t> hits;
        std::atomic<std::size_t> misses;
    };

    class KeyOnlyEntry
    {
    public:
        clock_type::time_point last_access;

        explicit KeyOnlyEntry(clock_type::time_point const& last_access_)
            : last_access(last_access_)
        {
        }

        void
        touch(
            clock_type::time_point const& now,
            clock_type::duration const& granularity) noexcept
        {
            if (now > last_access && (now - last_access) >= granularity)
                last_access = now;
        }
    };

    class ValueEntry
    {
    public:
        std::shared_ptr<mapped_type> ptr;
        std::weak_ptr<mapped_type> weak_ptr;
        clock_type::time_point last_access;

        ValueEntry(
            clock_type::time_point const& last_access_,
            std::shared_ptr<mapped_type> const& ptr_)
            : ptr(ptr_), weak_ptr(ptr_), last_access(last_access_)
        {
        }

        bool
        isWeak() const
        {
            return ptr == nullptr;
        }
        bool
        isCached() const
        {
            return ptr != nullptr;
        }
        bool
        isExpired() const
        {
            return weak_ptr.expired();
        }
        std::shared_ptr<mapped_type>
        lock()
        {
            return weak_ptr.lock();
        }
        void
        touch(
            clock_type::time_point const& now,
            clock_type::duration const& granularity) noexcept
        {
            if (now > last_access && (now - last_access) >= granularity)
                last_access = now;
        }
    };

    using Entry =
        typename std::conditional<IsKeyCache, KeyOnlyEntry, ValueEntry>::type;

    using map_type = std::unordered_map<key_type, Entry, Hash, KeyEqual>;

    struct alignas(128) Shard
    {
        mutable std::mutex mutex;
        map_type map;
        std::atomic<std::size_t> cache_count{0};
        std::atomic<std::size_t> track_count{0};
        std::atomic<std::uint64_t> hits{0};
        std::atomic<std::uint64_t> misses{0};
    };

    static clock_type::duration
    computeTouchGranularity(clock_type::duration age) noexcept
    {
        if (age <= clock_type::duration::zero())
            return clock_type::duration::zero();
        auto const quarter = age / 4;
        auto const oneSec = std::chrono::duration_cast<clock_type::duration>(
            std::chrono::seconds(1));
        return std::min(quarter, oneSec);
    }

    clock_type::duration
    touchGranularity() const noexcept
    {
        return clock_type::duration(
            m_touch_granularity.load(std::memory_order_relaxed));
    }

    std::size_t
    shardIndex(key_type const& key) const
    {
        return extract(key) & (NumShards - 1);
    }

    template <class Int>
    static void
    incAtomic(std::atomic<Int>& v) noexcept
    {
        v.store(
            v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    template <class Int>
    static void
    decAtomic(std::atomic<Int>& v) noexcept
    {
        v.store(
            v.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
    }

    template <class Int>
    static void
    subAtomic(std::atomic<Int>& v, Int delta) noexcept
    {
        v.store(
            v.load(std::memory_order_relaxed) - delta,
            std::memory_order_relaxed);
    }

    std::pair<std::uint64_t, std::uint64_t>
    totalHitsAndMisses() const noexcept
    {
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        for (auto const& shard : m_shards)
        {
            hits += shard.hits.load(std::memory_order_relaxed);
            misses += shard.misses.load(std::memory_order_relaxed);
        }
        return {hits, misses};
    }

    bool
    touchIfExistsImpl(key_type const& key)
    {
        auto const now = m_clock.now();
        auto const granularity = touchGranularity();
        auto& shard = m_shards[shardIndex(key)];
        std::lock_guard lock(shard.mutex);
        auto const iter = shard.map.find(key);
        if (iter == shard.map.end())
        {
            m_stats.misses.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        iter->second.touch(now, granularity);
        m_stats.hits.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    template <class ReplaceFn>
    bool
    canonicalizeImpl(
        key_type const& key,
        std::shared_ptr<T>& data,
        ReplaceFn&& replace)
    {
        // Return canonical value, store if needed, refresh in cache
        // Return values: true=we had the data already
        auto const now = m_clock.now();
        auto const granularity = touchGranularity();
        auto& shard = m_shards[shardIndex(key)];
        std::shared_ptr<mapped_type> oldPtr;

        {
            std::lock_guard lock(shard.mutex);

            auto cit = shard.map.find(key);

            if (cit == shard.map.end())
            {
                shard.map.emplace(
                    std::piecewise_construct,
                    std::forward_as_tuple(key),
                    std::forward_as_tuple(now, data));
                incAtomic(shard.cache_count);
                incAtomic(shard.track_count);
                return false;
            }

            Entry& entry = cit->second;
            entry.touch(now, granularity);

            if (entry.isCached())
            {
                if (replace(entry.ptr))
                {
                    oldPtr = std::move(entry.ptr);
                    entry.ptr = data;
                    entry.weak_ptr = data;
                }
                else
                {
                    data = entry.ptr;
                }

                return true;
            }

            auto cachedData = entry.lock();

            if (cachedData)
            {
                if (replace(cachedData))
                {
                    oldPtr = std::move(cachedData);
                    entry.ptr = data;
                    entry.weak_ptr = data;
                }
                else
                {
                    entry.ptr = cachedData;
                    data = cachedData;
                }

                incAtomic(shard.cache_count);
                return true;
            }

            entry.ptr = data;
            entry.weak_ptr = data;
            incAtomic(shard.cache_count);

            return false;
        }
    }

    std::shared_ptr<T>
    initialFetch(
        key_type const& key,
        Shard& shard,
        clock_type::time_point const& now,
        clock_type::duration const& granularity)
    {
        auto cit = shard.map.find(key);
        if (cit == shard.map.end())
            return {};

        Entry& entry = cit->second;
        if (entry.isCached())
        {
            incAtomic(shard.hits);
            entry.touch(now, granularity);
            return entry.ptr;
        }

        entry.ptr = entry.lock();
        if (entry.isCached())
        {
            // independent of cache size, so not counted as a hit
            incAtomic(shard.cache_count);
            entry.touch(now, granularity);
            return entry.ptr;
        }

        shard.map.erase(cit);
        decAtomic(shard.track_count);
        return {};
    }

    void
    sweepShard(
        Shard& shard,
        clock_type::time_point const& when_expire,
        clock_type::time_point const& now)
    {
        if constexpr (!IsKeyCache)
        {
            SweptPointersVector stuffToSweep;
            std::size_t cacheRemovals = 0;
            std::size_t mapRemovals = 0;
            std::size_t remaining = 0;

            {
                std::lock_guard lock(shard.mutex);

                auto cit = shard.map.begin();
                while (cit != shard.map.end())
                {
                    if (cit->second.isWeak())
                    {
                        if (cit->second.isExpired())
                        {
                            stuffToSweep.second.push_back(
                                std::move(cit->second.weak_ptr));
                            ++mapRemovals;
                            cit = shard.map.erase(cit);
                        }
                        else
                        {
                            ++cit;
                        }
                    }
                    else if (cit->second.last_access <= when_expire)
                    {
                        ++cacheRemovals;
                        if (cit->second.ptr.use_count() == 1)
                        {
                            stuffToSweep.first.push_back(
                                std::move(cit->second.ptr));
                            ++mapRemovals;
                            cit = shard.map.erase(cit);
                        }
                        else
                        {
                            // remains weakly cached
                            cit->second.ptr.reset();
                            ++cit;
                        }
                    }
                    else
                    {
                        ++cit;
                    }
                }

                if (cacheRemovals)
                    subAtomic(shard.cache_count, cacheRemovals);
                if (mapRemovals)
                    subAtomic(shard.track_count, mapRemovals);
                remaining = shard.map.size();
            }

            if (mapRemovals || cacheRemovals)
            {
                JLOG(m_journal.debug())
                    << "TaggedCache partition sweep " << m_name
                    << ": cache = " << remaining << "-" << cacheRemovals
                    << ", map-=" << mapRemovals;
            }
        }
        else
        {
            std::size_t mapRemovals = 0;
            std::size_t remaining = 0;

            {
                std::lock_guard lock(shard.mutex);

                auto cit = shard.map.begin();
                while (cit != shard.map.end())
                {
                    if (cit->second.last_access > now)
                    {
                        cit->second.last_access = now;
                        ++cit;
                    }
                    else if (cit->second.last_access <= when_expire)
                    {
                        ++mapRemovals;
                        cit = shard.map.erase(cit);
                    }
                    else
                    {
                        ++cit;
                    }
                }

                if (mapRemovals)
                    subAtomic(shard.track_count, mapRemovals);
                remaining = shard.map.size();
            }

            if (mapRemovals)
            {
                JLOG(m_journal.debug())
                    << "TaggedCache partition sweep " << m_name
                    << ": cache = " << remaining << "-0"
                    << ", map-=" << mapRemovals;
            }
        }
    }

    void
    collect_metrics()
    {
        m_stats.size.set(getCacheSize());

        beast::insight::Gauge::value_type hit_rate(0);
        auto const [hits, misses] = totalHitsAndMisses();
        auto const total = hits + misses;
        if (total != 0)
            hit_rate = (hits * 100) / total;
        m_stats.hit_rate.set(hit_rate);
    }

    beast::Journal m_journal;
    clock_type& m_clock;
    Stats m_stats;

    // Kept for external callers (e.g. LedgerHistory) that borrow peekMutex()
    mutex_type mutable m_mutex;

    // Used for logging
    std::string m_name;

    // Desired number of cache entries (0 = ignore)
    std::atomic<int> m_target_size;

    // Desired maximum cache age (stored as clock_type::duration::rep)
    std::atomic<clock_type::rep> m_target_age;

    // Minimum elapsed time before a hit updates entry.last_access
    std::atomic<clock_type::rep> m_touch_granularity;

    // Cache-line-aligned sharded maps with per-shard locks and counters
    std::array<Shard, NumShards> m_shards;
};

}  // namespace ripple

#endif
