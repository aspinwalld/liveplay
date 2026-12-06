// =============================================================================
// plugins/test_service.cpp — a service plugin for the framework's own tests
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
//   throw-apply   apply_config() refuses every change
//
// LIVEPLAY_TEST_SERVICE_ID gives it another id than "test". As "osc" it stands
// in for the OSC plugin, so a suite can see the `osc` settings reach a plugin
// at start and on every change, and GET /api/osc/status report it
// (server/tests/e2e/server-config-e2e.js). status() answers what it was last
// given and how many changes it took.
//
// LIVEPLAY_TEST_SERVICE_DIR names a folder through which a test drives the
// plugin's ApiClient from outside (server/tests/e2e/osc-apiclient-e2e.js):
//   frames.jsonl  every frame its virtual session receives, one per line, in
//                 order, appended about every 100 ms
//   requests/     a test drops <name>.json here (written under another name
//                 and renamed, so it is never read half-written):
//                   {"kind": "request", "method", "path", "body"?, "bearer"?,
//                    "timeoutMs"?}
//                   {"kind": "command", "message", "bearer"?}
//                   {"kind": "token_is_api", "bearer"}
//                   {"kind": "auth_required"}
//   responses/    the answer appears as <name>.json, and the request is
//                 deleted: {"status", "body", "error"} or {"value"}
// The frame callback does what a real plugin's must: it only enqueues.
// =============================================================================
#include "liveplay/plugins/registry.hpp"

#include "liveplay/logger.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace liveplay::plugins {
namespace {

namespace fs = std::filesystem;
using json   = nlohmann::json;

class TestService final : public ServicePlugin {
public:
    TestService(std::string mode, fs::path dir, std::string id)
        : mode_(std::move(mode)), dir_(std::move(dir)), id_(std::move(id)) {}

    // The registry always calls stop(); this only keeps a misuse from ending
    // the process with a joinable thread.
    ~TestService() override {
        frames_sub_.reset();
        join_worker();
    }

    std::string id() const override { return id_; }

    void start(ApiClient& api, const nlohmann::json& config) override {
        {
            std::lock_guard lk{mutex_};
            config_ = config;
        }
        api_ = &api;
        if (!dir_.empty()) {
            fs::create_directories(dir_ / "requests");
            fs::create_directories(dir_ / "responses");
            frames_sub_ = api.on_frame([this](std::string frame) {
                std::lock_guard lk{frames_mutex_};
                frames_.push_back(std::move(frame));
            });
        }
        worker_ = std::thread([this] { run(); });
        Logger::info("Test service: worker thread running.");
        if (mode_ == "throw-start")
            throw std::runtime_error("the test service failed to start on purpose "
                                     "(LIVEPLAY_TEST_SERVICE=throw-start)");
    }

    void apply_config(const nlohmann::json& config) override {
        if (mode_ == "throw-apply")
            throw std::runtime_error("the test service refused its settings on purpose "
                                     "(LIVEPLAY_TEST_SERVICE=throw-apply)");
        std::lock_guard lk{mutex_};
        config_ = config;
        ++applied_;
    }

    nlohmann::json status() const override {
        std::lock_guard lk{mutex_};
        return {{"ticks", ticks_}, {"applied", applied_}, {"config", config_}};
    }

    void stop() override {
        // No frame arrives after this, and none is being delivered.
        frames_sub_.reset();
        const long ticks = join_worker();
        write_frames();   // what came in since the worker's last pass
        Logger::info("Test service: worker thread joined after {} tick(s).", ticks);
        if (mode_ == "throw-stop")
            throw std::runtime_error("the test service failed to stop on purpose "
                                     "(LIVEPLAY_TEST_SERVICE=throw-stop)");
    }

private:
    void run() {
        for (;;) {
            {
                std::unique_lock lk{mutex_};
                if (quit_) break;
                wake_.wait_for(lk, std::chrono::milliseconds(100));
                ++ticks_;
                if (quit_) break;
            }
            // Outside the lock, as a real plugin's API calls must be.
            if (!dir_.empty()) {
                write_frames();
                serve_requests();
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

    // One writer at a time: the worker, or stop() once the worker is joined.
    void write_frames() {
        if (dir_.empty()) return;
        std::deque<std::string> batch;
        {
            std::lock_guard lk{frames_mutex_};
            batch.swap(frames_);
        }
        if (batch.empty()) return;
        std::ofstream out{dir_ / "frames.jsonl", std::ios::app | std::ios::binary};
        for (const auto& f : batch) out << f << '\n';
    }

    void serve_requests() {
        std::error_code ec;
        std::vector<fs::path> files;
        for (const auto& e : fs::directory_iterator(dir_ / "requests", ec))
            if (e.path().extension() == ".json") files.push_back(e.path());
        std::sort(files.begin(), files.end());
        for (const auto& f : files) {
            json answer;
            try {
                std::ifstream in{f, std::ios::binary};
                std::stringstream text;
                text << in.rdbuf();
                in.close();
                answer = run_request(json::parse(text.str()));
            } catch (const std::exception& e) {
                answer = {{"error", std::string{"the test service could not run it: "} + e.what()}};
            }
            const fs::path done = dir_ / "responses" / f.filename();
            fs::path part = done;
            part += ".part";
            {
                std::ofstream out{part, std::ios::binary | std::ios::trunc};
                out << answer.dump(-1, ' ', false, json::error_handler_t::replace);
            }
            fs::rename(part, done, ec);
            fs::remove(f, ec);
        }
    }

    json run_request(const json& r) {
        const std::string kind   = r.value("kind", std::string{});
        const std::string bearer = r.value("bearer", std::string{});
        const auto answer = [](const ApiResponse& a) {
            return json{{"status", a.status}, {"body", a.body}, {"error", a.error}};
        };
        if (kind == "request") {
            const json* body = r.contains("body") ? &r["body"] : nullptr;
            std::optional<std::chrono::milliseconds> timeout;
            if (r.contains("timeoutMs") && r["timeoutMs"].is_number_integer())
                timeout = std::chrono::milliseconds{r["timeoutMs"].get<long long>()};
            return answer(api_->request(r.value("method", std::string{"GET"}),
                                        r.value("path", std::string{}), body, bearer, timeout));
        }
        if (kind == "command") return answer(api_->command(r.at("message"), bearer));
        if (kind == "token_is_api") {
            const auto v = api_->token_is_api(bearer);
            return {{"value", v ? json(*v) : json(nullptr)}};
        }
        if (kind == "auth_required") return {{"value", api_->auth_required()}};
        return {{"error", "unknown kind '" + kind + "'"}};
    }

    const std::string       mode_;
    const fs::path          dir_;
    const std::string       id_;
    ApiClient*              api_ = nullptr;   // set by start(), before the worker exists
    mutable std::mutex      mutex_;
    std::condition_variable wake_;
    std::thread             worker_;
    nlohmann::json          config_ = nlohmann::json::object();
    long                    ticks_   = 0;
    long                    applied_ = 0;
    bool                    quit_    = false;

    // The frame queue and its lock: the only lock the frame callback takes.
    std::mutex              frames_mutex_;
    std::deque<std::string> frames_;
    // Last, so it is destroyed first: no callback outlives the queue.
    FrameSubscription       frames_sub_{nullptr, [](void*) {}};
};

} // namespace

std::unique_ptr<ServicePlugin> make_test_service_plugin() {
    const char* v = std::getenv("LIVEPLAY_TEST_SERVICE");
    std::string mode = v ? v : "";
    if (mode == "throw-create")
        throw std::runtime_error("the test service could not be created on purpose "
                                 "(LIVEPLAY_TEST_SERVICE=throw-create)");
    const char* dir = std::getenv("LIVEPLAY_TEST_SERVICE_DIR");
    const char* id  = std::getenv("LIVEPLAY_TEST_SERVICE_ID");
    return std::make_unique<TestService>(std::move(mode), dir && *dir ? fs::path{dir} : fs::path{},
                                         id && *id ? std::string{id} : std::string{"test"});
}

} // namespace liveplay::plugins
