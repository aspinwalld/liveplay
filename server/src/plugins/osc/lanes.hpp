#pragma once
// =============================================================================
// plugins/osc/lanes.hpp — one ordered lane per OSC client, on a few threads
// -----------------------------------------------------------------------------
// What a client sends runs in the order it was sent, one message at a time;
// different clients run in parallel (docs/osc/OSC_DEV_GUIDE.md §8: four
// threads, one lane per client). A message that waits on the API (a play
// waiting for a decode, a 2 s timeout) holds up only its own client.
//
// A lane exists only while it has work, so there is nothing to clean up when
// a client goes. A lane that keeps receiving work goes to the back of the
// queue after each job, so one busy client can't starve the others. A lane
// holds at most `max_per_lane` jobs; past that, posts are refused and
// counted, as a full UDP socket buffer would drop them.
// =============================================================================
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace liveplay::plugins::osc {

class LanePool {
public:
    using Job = std::function<void()>;

    explicit LanePool(std::size_t threads = 4, std::size_t max_per_lane = 1024);
    ~LanePool();   // stop()

    LanePool(const LanePool&)            = delete;
    LanePool& operator=(const LanePool&) = delete;

    // Queues `job` on lane `key`. False (the job is dropped) when the lane is
    // full or the pool is stopping. A job that throws is logged; its lane
    // carries on with the next.
    bool post(std::uint64_t key, Job job);

    // Drops every queued job and joins the threads; a job already running
    // finishes first. Idempotent.
    void stop();

    std::uint64_t dropped() const;

private:
    struct Lane {
        std::deque<Job> jobs;
    };
    void run();

    const std::size_t max_per_lane_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::unordered_map<std::uint64_t, Lane> lanes_;   // a lane with work, running or waiting
    std::deque<std::uint64_t> ready_;                 // lanes waiting for a thread
    std::uint64_t dropped_ = 0;
    bool stopping_ = false;
    std::vector<std::thread> threads_;
};

} // namespace liveplay::plugins::osc
