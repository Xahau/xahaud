#pragma once

#include <xrpl/basics/chrono.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>

namespace ripple {

/**
 * Requests sent to one peer whose replies are still awaited.
 *
 * Each request asks the peer for something identified by a `Key`, and a reply
 * holding that thing consumes one request. So asking twice for the same thing
 * allows two replies. Requests for the same thing expire together, a timeout
 * after the latest was sent, since replies to the earlier ones arrive first.
 * An expired request is kept for one more timeout, so a reply that arrives in
 * that time is known to be late rather than unrequested.
 *
 * Safe to use from any thread. Each call costs time linear in the requests
 * kept.
 *
 * @tparam Key What a request asks for. Must be ordered by `operator<`.
 */
template <class Key>
class PeerRequests
{
public:
    /**
     * How long a request is awaited, unless it is given another timeout.
     */
    static constexpr std::chrono::seconds timeout{30};

    /**
     * What a reply holding a key answers.
     */
    enum class Answer : std::uint8_t {
        Awaited,  ///< A request whose reply is awaited.
        Late,     ///< A request whose timeout ran out within the last timeout.
        Unrequested,  ///< No request kept for it.
    };

    /**
     * @param clock The clock requests are timed with.
     */
    explicit PeerRequests(Stopwatch& clock) : clock_(clock)
    {
    }

    /**
     * Records that the peer was asked for `key`. Asking again for something
     * still kept allows one more reply and restarts the wait.
     *
     * @param key What was asked for.
     * @param wait How long the reply is awaited.
     */
    void
    add(Key const& key, std::chrono::seconds wait = timeout)
    {
        std::lock_guard lock(mutex_);
        auto const now{clock_.now()};
        dropForgotten(now);

        auto& replies{requests_[key]};
        ++replies.count;
        replies.expires = now + wait;
        replies.forgotten = replies.expires + wait;
    }

    /**
     * @return How many replies are still allowed, counting those to requests
     *         whose timeout ran out.
     */
    [[nodiscard]] std::size_t
    pendingReplies() const
    {
        return pendingReplies([](Key const&) { return true; });
    }

    /**
     * @param matches Which requests to count, called with each request's key.
     * @return How many replies are still allowed to the requests `matches`
     *         selects, counting those whose timeout ran out.
     */
    template <class Predicate>
    [[nodiscard]] std::size_t
    pendingReplies(Predicate const& matches) const
    {
        std::lock_guard lock(mutex_);
        auto const now{clock_.now()};
        auto pending = std::size_t{};
        for (auto const& [key, replies] : requests_)
        {
            if (now <= replies.forgotten && matches(key))
                pending += replies.count;
        }
        return pending;
    }

    /**
     * Consumes one request for `key`, if the peer was asked for it.
     *
     * @param key What the reply holds.
     * @return What the reply answers.
     */
    Answer
    take(Key const& key)
    {
        std::lock_guard lock(mutex_);
        auto const now{clock_.now()};
        dropForgotten(now);

        auto const replies{requests_.find(key)};
        if (replies == requests_.end())
            return Answer::Unrequested;

        auto const answer{
            now > replies->second.expires ? Answer::Late : Answer::Awaited};
        if (--replies->second.count == 0)
            requests_.erase(replies);
        return answer;
    }

private:
    /**
     * Requests for one thing whose replies have not arrived.
     */
    struct Kept
    {
        /** Replies still allowed, one for each request. */
        std::uint32_t count{};

        /** When the latest request's timeout runs out. */
        Stopwatch::time_point expires;

        /** When the requests stop being kept, one timeout after they expire.
         */
        Stopwatch::time_point forgotten;
    };

    /**
     * Drops the requests no longer kept.
     *
     * @param now The time now.
     */
    void
    dropForgotten(Stopwatch::time_point now)
    {
        std::erase_if(requests_, [&now](auto const& request) {
            return now > request.second.forgotten;
        });
    }

    Stopwatch& clock_;
    std::mutex mutable mutex_;
    std::map<Key, Kept> requests_;
};

}  // namespace ripple
