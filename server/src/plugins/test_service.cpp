// =============================================================================
// plugins/test_service.cpp — a service plugin that only has a lifecycle
// -----------------------------------------------------------------------------
// Built in only with -DLIVEPLAY_TEST_SERVICE_PLUGIN=ON; never shipped. It runs
// one worker thread from start() to stop(), the shape every real service
// plugin has, so the framework's suites can see a plugin's thread start with
// the server and be joined before the server exits
// (server/tests/e2e/service-plugins-e2e.js, server/tests/service_registry_test.cpp).
//
// LIVEPLAY_TEST_SERVICE in the environment makes it fail on purpose:
//   throw-create  the factory throws
//   throw-start   start() throws once its thread is running, so the stop()
//                 that follows has a thread to join
//   throw-stop    stop() throws after joining its thread
// =============================================================================
#include "liveplay/plugins/registry.hpp"

#include "liveplay/logger.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace liveplay::plugins {
namespace {

class TestService final : public ServicePlugin {
public:
    explicit TestService(std::string mode) : mode_(std::move(mode)) {}

    // The registry always calls stop(); this only keeps a misuse from ending
    // the process with a joinable thread.
    ~TestService() override { join_worker(); }

    std::string id() const override { return "test"; }

    void start(ApiClient& /*api*/, const nlohmann::json& config) override {
        {
            std::lock_guard lk{mutex_};
            config_ = config;
        }
        worker_ = std::thread([this] { run(); });
        Logger::info("Test service: worker thread running.");
        if (mode_ == "throw-start")
            throw std::runtime_error("the test service failed to start on purpose "
                                     "(LIVEPLAY_TEST_SERVICE=throw-start)");
    }

    void apply_config(const nlohmann::json& config) override {
        std::lock_guard lk{mutex_};
        config_ = config;
        ++applied_;
    }

    nlohmann::json status() const override {
        std::lock_guard lk{mutex_};
        return {{"ticks", ticks_}, {"applied", applied_}, {"config", config_}};
    }

    void stop() override {
        const long ticks = join_worker();
        Logger::info("Test service: worker thread joined after {} tick(s).", ticks);
        if (mode_ == "throw-stop")
            throw std::runtime_error("the test service failed to stop on purpose "
                                     "(LIVEPLAY_TEST_SERVICE=throw-stop)");
    }

private:
    void run() {
        {
            std::unique_lock lk{mutex_};
            while (!quit_) {
                wake_.wait_for(lk, std::chrono::milliseconds(100));
                ++ticks_;
            }
        }
        // Wind down the way a real plugin's thread does (closing its sockets),
        // so a stop() that returned without waiting for this thread shows in
        // the log: "finished" would come after "joined".
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Logger::info("Test service: worker thread finished.");
    }

    long join_worker() {
        {
            std::lock_guard lk{mutex_};
            quit_ = true;
        }
        wake_.notify_all();
        if (worker_.joinable()) worker_.join();
        std::lock_guard lk{mutex_};
        return ticks_;
    }

    const std::string       mode_;
    mutable std::mutex      mutex_;
    std::condition_variable wake_;
    std::thread             worker_;
    nlohmann::json          config_ = nlohmann::json::object();
    long                    ticks_   = 0;
    long                    applied_ = 0;
    bool                    quit_    = false;
};

} // namespace

std::unique_ptr<ServicePlugin> make_test_service_plugin() {
    const char* v = std::getenv("LIVEPLAY_TEST_SERVICE");
    std::string mode = v ? v : "";
    if (mode == "throw-create")
        throw std::runtime_error("the test service could not be created on purpose "
                                 "(LIVEPLAY_TEST_SERVICE=throw-create)");
    return std::make_unique<TestService>(std::move(mode));
}

} // namespace liveplay::plugins
