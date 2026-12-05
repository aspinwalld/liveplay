// ============================================================================
// osc_lanes_test.cpp — standalone assertions for the OSC plugin's lanes
// (server/src/plugins/osc/lanes.hpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned (docs/osc/OSC_DEV_GUIDE.md §8): one client's messages run in the
// order sent, one at a time; different clients run in parallel, so a slow
// one holds up only itself; a busy client can't starve another; a full lane
// refuses more, counted; a handler that throws is contained; stop() drops
// what is queued, lets the running job finish, and refuses later posts.
// ============================================================================
#include "lanes.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace liveplay::plugins::osc;
using namespace std::chrono_literals;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

// A one-shot flag a job can wait on, with a timeout.
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    void release() {
        { std::lock_guard lk{m}; open = true; }
        cv.notify_all();
    }
    bool wait(std::chrono::milliseconds limit) {
        std::unique_lock lk{m};
        return cv.wait_for(lk, limit, [this] { return open; });
    }
};

// Waits until `done` returns true, at most `limit`.
template <class F>
static bool eventually(F done, std::chrono::milliseconds limit = 5000ms) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// In each block the pool is declared last, so it is destroyed first: its
// threads are joined before anything their jobs touch goes away. (TSan caught
// a Gate destroyed while a lane thread was still inside its release().)
int main() {
    {
        std::mutex m;
        std::vector<int> order;
        LanePool pool{4, 5000};
        for (int k = 0; k < 2000; ++k)
            pool.post(1, [&, k] { std::lock_guard lk{m}; order.push_back(k); });
        const bool all = eventually([&] { std::lock_guard lk{m}; return order.size() == 2000; });
        bool in_order = all;
        for (int k = 0; all && k < 2000; ++k) in_order = in_order && order[k] == k;
        check("one lane runs its jobs in the order posted", in_order);
    }
    {
        std::atomic<int> running{0}, most{0}, done{0};
        LanePool pool{4, 1000};
        for (int k = 0; k < 40; ++k)
            pool.post(7, [&] {
                const int now = ++running;
                int seen = most.load();
                while (now > seen && !most.compare_exchange_weak(seen, now)) {}
                std::this_thread::sleep_for(1ms);
                --running;
                ++done;
            });
        eventually([&] { return done == 40; });
        check("one lane runs one job at a time, on four threads", done == 40 && most == 1,
              "at most " + std::to_string(most.load()) + " at once");
    }
    {
        Gate b_ran;
        std::atomic<bool> a_saw{false};
        LanePool pool{4, 1000};
        pool.post(1, [&] { a_saw = b_ran.wait(2000ms); });
        pool.post(2, [&] { b_ran.release(); });
        check("two lanes run in parallel: one waits for the other", eventually([&] { return a_saw.load(); }, 3000ms));
    }
    {
        Gate slow_done;
        std::atomic<int> quick{0};
        LanePool pool{4, 1000};
        pool.post(1, [&] { std::this_thread::sleep_for(400ms); slow_done.release(); });
        std::this_thread::sleep_for(20ms);
        const auto t = std::chrono::steady_clock::now();
        for (int k = 0; k < 10; ++k) pool.post(2, [&] { ++quick; });
        const bool fast = eventually([&] { return quick == 10; }, 300ms);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
        check("a slow client holds up only itself", fast && !slow_done.wait(0ms), std::to_string(ms) + " ms");
        slow_done.wait(2000ms);
    }
    {
        // One thread, so the order the lanes take turns in is visible.
        Gate go;
        std::mutex m;
        std::vector<std::string> order;
        LanePool pool{1, 1000};
        pool.post(9, [&] { go.wait(2000ms); });   // holds the only thread while the others queue
        for (int k = 0; k < 50; ++k) pool.post(1, [&, k] { std::lock_guard lk{m}; order.push_back("a" + std::to_string(k)); });
        pool.post(2, [&] { std::lock_guard lk{m}; order.push_back("b"); });
        go.release();
        eventually([&] { std::lock_guard lk{m}; return order.size() == 51; });
        std::size_t at = 0;
        while (at < order.size() && order[at] != "b") ++at;
        check("a busy lane takes turns: another client's message isn't left behind all of it",
              order.size() == 51 && at <= 2, "b ran at position " + std::to_string(at + 1));
    }
    {
        Gate go;
        std::atomic<int> ran{0};
        LanePool pool{1, 3};
        pool.post(9, [&] { go.wait(2000ms); });
        std::this_thread::sleep_for(20ms);   // the only thread is now held
        int accepted = 0;
        for (int k = 0; k < 5; ++k) accepted += pool.post(1, [&] { ++ran; }) ? 1 : 0;
        check("a full lane refuses more, and counts them", accepted == 3 && pool.dropped() == 2,
              std::to_string(accepted) + " accepted, " + std::to_string(pool.dropped()) + " dropped");
        go.release();
        check("...and runs what it took", eventually([&] { return ran == 3; }));
        check("...and takes more once it has room", pool.post(1, [&] { ++ran; }) && eventually([&] { return ran == 4; }));
    }
    {
        std::atomic<bool> after{false};
        LanePool pool{2, 100};
        pool.post(3, [] { throw std::runtime_error("a handler failing on purpose (osc_lanes_test)"); });
        pool.post(3, [&] { after = true; });
        check("a job that throws is contained; its lane carries on", eventually([&] { return after.load(); }));
    }
    {
        Gate go;
        std::atomic<bool> first_done{false};
        std::atomic<int> later{0};
        auto pool = std::make_unique<LanePool>(1, 100);
        pool->post(1, [&] { go.wait(300ms); first_done = true; });
        std::this_thread::sleep_for(20ms);
        for (int k = 0; k < 5; ++k) pool->post(2, [&] { ++later; });
        std::thread releaser([&] { std::this_thread::sleep_for(50ms); go.release(); });
        pool->stop();
        releaser.join();
        check("stop() lets the running job finish", first_done.load());
        check("...and drops what was queued", later == 0, std::to_string(later.load()));
        check("...and refuses what comes after", !pool->post(1, [] {}));
        pool->stop();
        pool.reset();
        check("...and stopping twice, then destroying, is fine", true);
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
