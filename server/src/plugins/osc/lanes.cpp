// =============================================================================
// plugins/osc/lanes.cpp — see lanes.hpp
// =============================================================================
#include "lanes.hpp"

#include "liveplay/logger.hpp"

#include <exception>
#include <utility>

namespace liveplay::plugins::osc {

LanePool::LanePool(std::size_t threads, std::size_t max_per_lane) : max_per_lane_(max_per_lane) {
    if (threads == 0) threads = 1;
    threads_.reserve(threads);
    for (std::size_t k = 0; k < threads; ++k) threads_.emplace_back([this] { run(); });
}

LanePool::~LanePool() { stop(); }

bool LanePool::post(std::uint64_t key, Job job) {
    std::lock_guard lk{mutex_};
    if (stopping_) return false;
    auto [it, made] = lanes_.try_emplace(key);
    Lane& lane = it->second;
    if (lane.jobs.size() >= max_per_lane_) {
        ++dropped_;
        return false;
    }
    lane.jobs.push_back(std::move(job));
    // A new lane is waiting for a thread; an existing one is already queued
    // or running, and its thread re-queues it when the job in hand is done.
    if (made) {
        ready_.push_back(key);
        wake_.notify_one();
    }
    return true;
}

void LanePool::run() {
    std::unique_lock lk{mutex_};
    for (;;) {
        wake_.wait(lk, [this] { return stopping_ || !ready_.empty(); });
        if (stopping_) return;
        const std::uint64_t key = ready_.front();
        ready_.pop_front();
        const auto it = lanes_.find(key);
        if (it == lanes_.end() || it->second.jobs.empty()) continue;
        Job job = std::move(it->second.jobs.front());
        it->second.jobs.pop_front();
        lk.unlock();
        try {
            job();
        } catch (const std::exception& e) {
            Logger::error("OSC: a message handler failed: {}", e.what());
        } catch (...) {
            Logger::error("OSC: a message handler failed with an exception that is not a std::exception.");
        }
        job = nullptr;   // whatever it holds goes outside the lock
        lk.lock();
        const auto after = lanes_.find(key);
        if (after == lanes_.end()) continue;   // stop() cleared it
        if (after->second.jobs.empty()) {
            lanes_.erase(after);
        } else {
            ready_.push_back(key);
            wake_.notify_one();
        }
    }
}

void LanePool::stop() {
    {
        std::lock_guard lk{mutex_};
        if (stopping_ && threads_.empty()) return;
        stopping_ = true;
        ready_.clear();
        lanes_.clear();
    }
    wake_.notify_all();
    for (auto& t : threads_)
        if (t.joinable()) t.join();
    threads_.clear();
}

std::uint64_t LanePool::dropped() const {
    std::lock_guard lk{mutex_};
    return dropped_;
}

} // namespace liveplay::plugins::osc
