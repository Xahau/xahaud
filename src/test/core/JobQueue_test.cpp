//------------------------------------------------------------------------------
/*
    This file is part of rippled: https://github.com/ripple/rippled
    Copyright (c) 2017 Ripple Labs Inc.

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

#include <test/jtx/Env.h>
#include <xrpld/core/JobQueue.h>
#include <xrpl/beast/unit_test.h>

#include <chrono>
#include <future>
#include <mutex>
#include <string>
#include <vector>

namespace ripple {
namespace test {

//------------------------------------------------------------------------------

class JobQueue_test : public beast::unit_test::suite
{
    void
    testAddJob()
    {
        jtx::Env env{*this};

        JobQueue& jQueue = env.app().getJobQueue();
        {
            // addJob() should run the Job (and return true).
            std::atomic<bool> jobRan{false};
            BEAST_EXPECT(jQueue.addJob(jtCLIENT, "JobAddTest1", [&jobRan]() {
                jobRan = true;
            }) == true);

            // Wait for the Job to run.
            while (jobRan == false)
                ;
        }

        // If the JobQueue is stopped or in the process of stopping, attempting
        // to schedule a coroutine should fail.
        jQueue.stop();
        BEAST_EXPECT(jQueue.isStopping());

        auto const coro = jQueue.postCoro(
            jtCLIENT,
            "JobAddTest2",
            [](std::shared_ptr<JobQueue::Coro> const&) {
                LogicError("Unscheduled coroutine improperly invoked!");
            });
        BEAST_EXPECT(coro == nullptr);
    }

    void
    testPostCoro()
    {
        jtx::Env env{*this};

        JobQueue& jQueue = env.app().getJobQueue();
        {
            // Test repeated post()s until the Coro completes.
            std::atomic<int> yieldCount{0};
            auto const coro = jQueue.postCoro(
                jtCLIENT,
                "PostCoroTest1",
                [&yieldCount](std::shared_ptr<JobQueue::Coro> const& coroCopy) {
                    while (++yieldCount < 4)
                        coroCopy->yield();
                });
            BEAST_EXPECT(coro != nullptr);

            // Wait for the Job to run and yield.
            while (yieldCount == 0)
                ;

            // Now re-post until the Coro says it is done.
            int old = yieldCount;
            while (coro->runnable())
            {
                BEAST_EXPECT(coro->post());
                while (old == yieldCount)
                {
                }
                coro->join();
                BEAST_EXPECT(++old == yieldCount);
            }
            BEAST_EXPECT(yieldCount == 4);
        }
        {
            // Test repeated resume()s until the Coro completes.
            int yieldCount{0};
            auto const coro = jQueue.postCoro(
                jtCLIENT,
                "PostCoroTest2",
                [&yieldCount](std::shared_ptr<JobQueue::Coro> const& coroCopy) {
                    while (++yieldCount < 4)
                        coroCopy->yield();
                });
            if (!coro)
            {
                // There's no good reason we should not get a Coro, but we
                // can't continue without one.
                BEAST_EXPECT(false);
                return;
            }

            // Wait for the Job to run and yield.
            coro->join();

            // Now resume until the Coro says it is done.
            int old = yieldCount;
            while (coro->runnable())
            {
                coro->resume();  // Resume runs synchronously on this thread.
                BEAST_EXPECT(++old == yieldCount);
            }
            BEAST_EXPECT(yieldCount == 4);
        }

        // If the JobQueue is stopped or in the process of stopping, attempting
        // to schedule a coroutine should fail.
        jQueue.stop();
        BEAST_EXPECT(jQueue.isStopping());

        auto const coro = jQueue.postCoro(
            jtCLIENT,
            "PostCoroTest3",
            [](std::shared_ptr<JobQueue::Coro> const&) {
                LogicError("Unscheduled coroutine improperly invoked!");
            });
        BEAST_EXPECT(coro == nullptr);
    }

    void
    testPriority()
    {
        testcase("priority order");

        jtx::Env env{*this};
        JobQueue& jQueue = env.app().getJobQueue();

        // A standalone Env runs the JobQueue on a single worker, which makes
        // dispatch order deterministic.
        if (!BEAST_EXPECT(jQueue.thread_count() == 1))
            return;

        std::promise<void> started;
        auto startedFuture = started.get_future();
        std::promise<void> release;
        std::shared_future<void> const releaseFuture =
            release.get_future().share();

        // Occupy the only worker so the jobs below queue up behind it.
        BEAST_EXPECT(
            jQueue.addJob(jtCLIENT, "blocker", [&started, releaseFuture]() {
                started.set_value();
                releaseFuture.wait();
            }));
        startedFuture.wait();

        std::mutex m;
        std::vector<std::string> order;
        auto record = [&](std::string tag) {
            return [&m, &order, tag]() {
                std::lock_guard lock(m);
                order.push_back(tag);
            };
        };

        BEAST_EXPECT(jQueue.addJob(jtCLIENT, "low1", record("low1")));
        BEAST_EXPECT(jQueue.addJob(jtPUBLEDGER, "high", record("high")));
        BEAST_EXPECT(jQueue.addJob(jtCLIENT, "low2", record("low2")));
        BEAST_EXPECT(jQueue.addJob(jtADMIN, "highest", record("highest")));

        release.set_value();
        jQueue.rendezvous();

        // Higher job types run first; equal types run in FIFO order.
        std::vector<std::string> const expected{
            "highest", "high", "low1", "low2"};
        std::lock_guard lock(m);
        BEAST_EXPECT(order == expected);
    }

    void
    testOverloadedWithBacklog()
    {
        testcase("overloaded with backlog");

        using namespace std::chrono_literals;

        jtx::Env env{*this};
        JobQueue& jQueue = env.app().getJobQueue();

        // The checks below rely on a single worker to control what is running.
        if (!BEAST_EXPECT(jQueue.thread_count() == 1))
            return;

        // Runs `check` while a job of the given type occupies the only worker.
        auto whileRunning = [&](JobType type, auto const& check) {
            std::promise<void> started;
            std::promise<void> release;
            auto releaseFuture = release.get_future();

            bool const added = jQueue.addJob(type, "blocker", [&]() {
                started.set_value();
                releaseFuture.wait();
            });
            if (!BEAST_EXPECT(added))
                return;
            started.get_future().wait();

            check();

            release.set_value();
            jQueue.rendezvous();
        };

        jQueue.rendezvous();

        // Push the average latency far over target. The elapsed time is the
        // total for all samples; using many samples keeps the average from
        // decaying to zero during the test.
        jQueue.addLoadEvents(jtCLIENT, 100, 10'000s);

        // High latency, but nothing outstanding.
        BEAST_EXPECT(jQueue.isOverloaded());
        BEAST_EXPECT(!jQueue.isOverloadedWithBacklog());

        // Work of a type that is not itself overloaded doesn't count, but a
        // waiting job of the overloaded type does.
        whileRunning(jtADMIN, [&]() {
            BEAST_EXPECT(!jQueue.isOverloadedWithBacklog());
            BEAST_EXPECT(jQueue.addJob(jtCLIENT, "waiting", []() {}));
            BEAST_EXPECT(jQueue.getJobCount(jtCLIENT) == 1);
            BEAST_EXPECT(jQueue.isOverloadedWithBacklog());
        });

        // So does a running job, with none waiting.
        whileRunning(jtCLIENT, [&]() {
            BEAST_EXPECT(jQueue.getJobCount(jtCLIENT) == 0);
            BEAST_EXPECT(jQueue.isOverloadedWithBacklog());
        });

        // Once the work drains, only the decaying latency remains.
        BEAST_EXPECT(jQueue.isOverloaded());
        BEAST_EXPECT(!jQueue.isOverloadedWithBacklog());

        // jtPEER is never queued, so high latency alone is enough.
        jQueue.addLoadEvents(jtPEER, 100, 10'000s);
        BEAST_EXPECT(jQueue.isOverloadedWithBacklog());
    }

public:
    void
    run() override
    {
        testPriority();
        testOverloadedWithBacklog();
        testAddJob();
        testPostCoro();
    }
};

BEAST_DEFINE_TESTSUITE(JobQueue, core, ripple);

}  // namespace test
}  // namespace ripple
