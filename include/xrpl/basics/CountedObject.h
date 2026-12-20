//------------------------------------------------------------------------------
/*
    This file is part of xahaud: https://github.com/xahau/xahaud
    Copyright (c) 2026, the Xahaud developers.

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

#ifndef RIPPLE_BASICS_COUNTEDOBJECT_H_INCLUDED
#define RIPPLE_BASICS_COUNTEDOBJECT_H_INCLUDED

#include <xrpl/beast/type_name.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace ripple {

class CountedObjects
{
public:
    class Counter
    {
    public:
        Counter(std::string name) noexcept;

        void
        increment() noexcept
        {
            stripes_[threadStripe()].count.fetch_add(
                1, std::memory_order_relaxed);
        }

        void
        decrement() noexcept
        {
            stripes_[threadStripe()].count.fetch_sub(
                1, std::memory_order_relaxed);
        }

        int
        count() const noexcept
        {
            std::int64_t total = 0;
            for (auto const& stripe : stripes_)
                total += stripe.count.load(std::memory_order_relaxed);
            auto const cur = total > 0 ? static_cast<std::uint32_t>(total) : 0u;
            auto prevMax = maxCount_.load(std::memory_order_relaxed);
            while (cur > prevMax &&
                   !maxCount_.compare_exchange_weak(
                       prevMax, cur, std::memory_order_relaxed))
            {
            }
            return static_cast<int>(cur);
        }

        /** Poll-sampled high-water mark (updated when count() or max() is
            queried; intentionally not updated on increment() to avoid global
            atomic contention across threads).
        */
        int
        max() const noexcept
        {
            auto const cur = static_cast<std::uint32_t>(count());
            return static_cast<int>(
                std::max(cur, maxCount_.load(std::memory_order_relaxed)));
        }

        std::string const&
        name() const noexcept
        {
            return name_;
        }

    private:
        friend class CountedObjects;

        static constexpr std::size_t kNumStripes = 64;

        struct alignas(64) Stripe
        {
            std::atomic<std::int64_t> count{0};
        };

        static std::size_t
        threadStripe() noexcept
        {
            static std::atomic<std::size_t> nextStripe{0};
            thread_local std::size_t const id =
                nextStripe.fetch_add(1, std::memory_order_relaxed) &
                (kNumStripes - 1);
            return id;
        }

        Counter* next_;
        std::array<Stripe, kNumStripes> stripes_{};
        mutable std::atomic<std::uint32_t> maxCount_{0};
        std::string const name_;
    };

    class Iterator
    {
    public:
        using value_type = Counter const;
        using reference = value_type&;
        using pointer = value_type*;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;

        explicit Iterator(Counter* c = nullptr) noexcept : current_(c)
        {
        }

        reference
        operator*() const noexcept
        {
            return *current_;
        }
        pointer
        operator->() const noexcept
        {
            return current_;
        }

        Iterator&
        operator++() noexcept
        {
            current_ = current_->next_;
            return *this;
        }

        Iterator
        operator++(int) noexcept
        {
            auto tmp = *this;
            ++*this;
            return tmp;
        }

        bool
        operator==(Iterator const&) const noexcept = default;

    private:
        Counter* current_;
    };

    using List = std::vector<std::pair<std::string, int>>;

    constexpr CountedObjects() noexcept = default;

    static CountedObjects&
    getInstance() noexcept;

    /** Returns the name and count of every counter with at least
        `minimumThreshold` live instances. */
    List
    getCounts(int minimumThreshold) const
    {
        List ret;

        for (auto c = head_.load(); c != nullptr; c = c->next_)
            if (c->count() >= minimumThreshold)
                ret.emplace_back(c->name(), c->count());

        return ret;
    }

    auto
    begin() const noexcept
    {
        return Iterator{head_.load()};
    }
    auto
    end() const noexcept
    {
        return Iterator{};
    }

private:
    friend class Counter;

    std::atomic<Counter*> head_ = nullptr;
};

inline constinit CountedObjects countedObjects;

inline CountedObjects&
CountedObjects::getInstance() noexcept
{
    return countedObjects;
}

inline CountedObjects::Counter::Counter(std::string name) noexcept
    : name_(std::move(name))
{
    do
        next_ = countedObjects.head_.load();
    while (!countedObjects.head_.compare_exchange_weak(next_, this));
}

//------------------------------------------------------------------------------

template <class Object>
class CountedObject
{
    static CountedObjects::Counter counter_;

public:
    CountedObject() noexcept
    {
        counter_.increment();
    }
    CountedObject(CountedObject const&) noexcept
    {
        counter_.increment();
    }
    CountedObject&
    operator=(CountedObject const&) noexcept = default;
    ~CountedObject() noexcept
    {
        counter_.decrement();
    }
};

// Instantiation of the static CountedObject<T>::counter_
template <class Object>
CountedObjects::Counter CountedObject<Object>::counter_{
    beast::type_name<Object>()};

}  // namespace ripple

#endif
