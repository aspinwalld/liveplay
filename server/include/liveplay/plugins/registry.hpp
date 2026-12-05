#pragma once
// =============================================================================
// liveplay/plugins/registry.hpp — runs the service plugins
// -----------------------------------------------------------------------------
// main.cpp starts every built-in service plugin once the control server is
// listening and stops them, last first, before it stops. A plugin that cannot
// be created or started is logged and left off; the server keeps running
// without it, so a broken plugin never costs the show.
//
// Adding a plugin: declare its factory below, append it to
// builtin_service_plugins() in src/plugins/registry.cpp, and add its sources
// to server/CMakeLists.txt.
// =============================================================================
#include "liveplay/plugins/service.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace liveplay::plugins {

using ServicePluginFactory = std::unique_ptr<ServicePlugin> (*)();

// The plugins this build ships, in start order.
const std::vector<ServicePluginFactory>& builtin_service_plugins();

// The OSC control interface (src/plugins/osc/, docs/osc/). Every build has
// it; it is off until an administrator turns it on.
std::unique_ptr<ServicePlugin> make_osc_service_plugin();

// Built only with -DLIVEPLAY_TEST_SERVICE_PLUGIN=ON (src/plugins/test_service.cpp):
// a plugin with a worker thread and nothing else, for the suites that check
// this framework. LIVEPLAY_TEST_SERVICE in the environment makes it fail on
// purpose: "throw-create", "throw-start", "throw-stop" or "throw-apply".
// LIVEPLAY_TEST_SERVICE_ID gives it another id than "test". As "osc" it
// stands in for the OSC plugin, which that build then leaves out (two
// plugins can't share an id).
std::unique_ptr<ServicePlugin> make_test_service_plugin();

class ServiceRegistry {
public:
    enum class State {
        starting,  // start() has not returned yet
        running,   // started, not yet stopped
        failed,    // could not be created or started; disabled
        stopped,   // stopped and destroyed
    };
    struct Info {
        std::string id;
        State       state = State::failed;
        std::string error;   // why it failed ("" otherwise)
    };
    // The settings a plugin starts with, by id. Called under that plugin's
    // lock just before start(), so a change that apply_config() delivers
    // while the plugin is starting waits for start() and is not lost.
    using ConfigSource = std::function<nlohmann::json(std::string_view id)>;

    explicit ServiceRegistry(std::vector<ServicePluginFactory> factories = builtin_service_plugins());
    ~ServiceRegistry();   // stop_all()

    ServiceRegistry(const ServiceRegistry&)            = delete;
    ServiceRegistry& operator=(const ServiceRegistry&) = delete;

    // Create and start every plugin, in order. Once only; later calls are
    // ignored, and so is a call after stop_all(). `api` must outlive the
    // registry.
    void start_all(ApiClient& api, const ConfigSource& config_for);

    // Deliver a changed configuration to a running plugin. Returns "" once
    // applied, or why not: no such plugin, not running, stopping (answered at
    // once from the moment stop_all() begins, so callers can't hold it off),
    // or its own refusal.
    std::string apply_config(std::string_view id, const nlohmann::json& config);

    // The plugin's own status() while it runs; nullopt when there is no such
    // plugin, it is not running, or stop_all() has begun (answered at once, as
    // above). A status() that throws gives {"error": "<why>"}.
    std::optional<nlohmann::json> status(std::string_view id) const;

    // Every plugin this registry tried to start, in start order.
    std::vector<Info> list() const;

    // Stop the running plugins, last started first, and destroy them. A
    // plugin still starting is stopped once its start() returns, and none is
    // started after this. Idempotent; the destructor calls it too.
    void stop_all();

    static std::string_view state_name(State s);

private:
    struct Entry;
    // The first entry with that id; mutex_ must be held. Entries are never
    // removed, so the pointer stays valid for the registry's lifetime.
    Entry* find_locked(std::string_view id) const;
    void   set_state(Entry& e, State s, std::string error);

    // Lock order: an entry's own lock, then mutex_; never the other way.
    std::vector<ServicePluginFactory>   factories_;
    mutable std::mutex                  mutex_;   // entries_, the flags, each entry's state and error
    std::vector<std::unique_ptr<Entry>> entries_;
    bool                                started_  = false;
    bool                                stopping_ = false;
};

} // namespace liveplay::plugins
