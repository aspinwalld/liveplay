// =============================================================================
// plugins/registry.cpp — the built-in service plugins, and what runs them
// -----------------------------------------------------------------------------
// Adding a plugin? Append its factory to builtin_service_plugins() (see
// liveplay/plugins/registry.hpp). The order is the start order; they stop in
// reverse.
//
// Nothing a plugin does may take the server down with it: every call into a
// plugin is wrapped, a failure is logged, and the plugin is disabled (when it
// fails to start) or keeps running (when it refuses a setting).
// =============================================================================
#include "liveplay/plugins/registry.hpp"

#include "liveplay/logger.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <format>
#include <string_view>
#include <utility>

namespace liveplay::plugins {

const std::vector<ServicePluginFactory>& builtin_service_plugins() {
    static const std::vector<ServicePluginFactory> list = [] {
        std::vector<ServicePluginFactory> l;
#if defined(LIVEPLAY_TEST_SERVICE_PLUGIN)
        // The test plugin standing in for the OSC plugin takes its id, so the
        // real one stays out of that run (server-config-e2e.js).
        const char* as = std::getenv("LIVEPLAY_TEST_SERVICE_ID");
        if (!as || std::string_view{as} != "osc") l.push_back(make_osc_service_plugin);
        l.push_back(make_test_service_plugin);
#else
        l.push_back(make_osc_service_plugin);
#endif
        return l;
    }();
    return list;
}

struct ServiceRegistry::Entry {
    // Held for every call into the plugin, so the registry never makes two
    // at once (service.hpp promises plugins that).
    mutable std::mutex             lifecycle;
    std::string                    id;       // set before the entry is listed; constant after
    std::unique_ptr<ServicePlugin> plugin;   // under `lifecycle`; set only while running
    State                          state = State::starting;   // under the registry's mutex_
    std::string                    error;                     // under the registry's mutex_
};

namespace {

// What the exception being handled says, whatever was thrown. Call it only
// inside a catch block.
std::string current_exception_text() {
    try {
        throw;
    } catch (const std::exception& e) {
        const std::string what = e.what();
        return what.empty() ? std::string{"an exception with no message"} : what;
    } catch (...) {
        return "an exception that is not a std::exception";
    }
}

// The id names the plugin in the log, in the server settings (a JSON key) and
// in its status route, so: lowercase letters, digits and '-', starting with a
// letter, at most 32 characters.
bool usable_id(std::string_view id) {
    if (id.empty() || id.size() > 32 || id.front() < 'a' || id.front() > 'z') return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

} // namespace

ServiceRegistry::ServiceRegistry(std::vector<ServicePluginFactory> factories)
    : factories_(std::move(factories)) {}

ServiceRegistry::~ServiceRegistry() { stop_all(); }

ServiceRegistry::Entry* ServiceRegistry::find_locked(std::string_view id) const {
    for (const auto& e : entries_)
        if (e->id == id) return e.get();
    return nullptr;
}

void ServiceRegistry::set_state(Entry& e, State s, std::string error) {
    std::lock_guard lk{mutex_};
    e.state = s;
    e.error = std::move(error);
}

void ServiceRegistry::start_all(ApiClient& api, const ConfigSource& config_for) {
    {
        std::lock_guard lk{mutex_};
        if (started_ || stopping_) {
            Logger::warn("Service plugins were already started; not starting them again.");
            return;
        }
        started_ = true;
    }
    if (factories_.empty()) {
        Logger::debug("This build has no service plugins.");
        return;
    }

    for (std::size_t n = 0; n < factories_.size(); ++n) {
        auto entry = std::make_unique<Entry>();
        Entry& e = *entry;
        // Held from before the entry is listed until start() has returned, so
        // apply_config(), status() and stop_all() wait for the start.
        std::unique_lock life{e.lifecycle};

        std::unique_ptr<ServicePlugin> plugin;
        std::string id;
        std::string why;
        try {
            plugin = factories_[n]();
            if (plugin) id = plugin->id();
            else why = "its factory returned no plugin";
        } catch (...) {
            why = current_exception_text();
        }
        if (why.empty() && !usable_id(id))
            why = std::format("'{}' is not a usable id (lowercase letters, digits and '-', "
                              "starting with a letter, at most 32 characters)", id);

        const std::string name  = why.empty() ? id : std::format("#{}", n + 1);
        const std::string label = why.empty() ? std::format("'{}'", id) : name;
        bool stopping = false;
        {
            std::lock_guard lk{mutex_};
            if (why.empty() && find_locked(id))
                why = std::format("another service plugin already uses the id '{}'", id);
            stopping = stopping_;
            e.id = name;
            entries_.push_back(std::move(entry));
        }
        if (why.empty() && stopping) {
            // Not a fault: the server was asked to quit while it was starting.
            Logger::info("Service plugin {} was not started: the server is stopping.", label);
            set_state(e, State::stopped, "not started: the server is stopping");
            continue;
        }
        if (!why.empty()) {
            Logger::error("Service plugin {} is disabled: {}", label, why);
            set_state(e, State::failed, why);
            continue;   // `plugin`, if any, is destroyed unstarted
        }

        // The settings are read only now, under the entry's lock: see
        // ConfigSource in registry.hpp.
        nlohmann::json config;
        try {
            config = config_for ? config_for(id) : nlohmann::json::object();
        } catch (...) {
            why = "its settings could not be read: " + current_exception_text();
            Logger::error("Service plugin {} is disabled: {}", label, why);
            set_state(e, State::failed, why);
            continue;
        }

        try {
            plugin->start(api, config);
        } catch (...) {
            why = current_exception_text();
        }
        if (why.empty()) {
            e.plugin = std::move(plugin);
            set_state(e, State::running, {});
            Logger::info("Service plugin {} started.", label);
            continue;
        }

        Logger::error("Service plugin {} failed to start and is disabled: {}", label, why);
        // Let it release whatever it had started (a thread, a socket) before
        // it is destroyed: a joinable std::thread destroyed would end the
        // process.
        try {
            plugin->stop();
        } catch (...) {
            Logger::warn("Service plugin {} also failed to clean up after itself: {}", label,
                         current_exception_text());
        }
        plugin.reset();
        set_state(e, State::failed, why);
    }
}

// Once stop_all() has begun, apply_config() and status() answer at once rather
// than queue for the plugin's lock. Callers that kept queueing (an HTTP client
// polling status during shutdown) could otherwise hold stop_all() off for as
// long as they kept coming: std::mutex promises no fairness, and on Windows a
// waiter can lose to the same few threads for a minute (seen in the hammer test).
std::string ServiceRegistry::apply_config(std::string_view id, const nlohmann::json& config) {
    Entry* e = nullptr;
    {
        std::lock_guard lk{mutex_};
        e = find_locked(id);
        if (e && stopping_)
            return e->state == State::running || e->state == State::starting
                       ? std::format("service plugin '{}' is stopping with the server", id)
                       : std::format("service plugin '{}' is not running", id);
    }
    if (!e) return std::format("there is no service plugin '{}'", id);

    std::lock_guard life{e->lifecycle};
    if (!e->plugin) return std::format("service plugin '{}' is not running", id);
    try {
        e->plugin->apply_config(config);
        return {};
    } catch (...) {
        std::string why = current_exception_text();
        Logger::warn("Service plugin '{}' refused its new settings: {}", id, why);
        return why;
    }
}

std::optional<nlohmann::json> ServiceRegistry::status(std::string_view id) const {
    Entry* e = nullptr;
    {
        std::lock_guard lk{mutex_};
        e = find_locked(id);
        if (stopping_) return std::nullopt;   // see apply_config
    }
    if (!e) return std::nullopt;

    std::lock_guard life{e->lifecycle};
    if (!e->plugin) return std::nullopt;
    try {
        return e->plugin->status();
    } catch (...) {
        return nlohmann::json{{"error", current_exception_text()}};
    }
}

std::vector<ServiceRegistry::Info> ServiceRegistry::list() const {
    std::lock_guard lk{mutex_};
    std::vector<Info> out;
    out.reserve(entries_.size());
    for (const auto& e : entries_) out.push_back(Info{e->id, e->state, e->error});
    return out;
}

void ServiceRegistry::stop_all() {
    std::vector<Entry*> order;
    {
        std::lock_guard lk{mutex_};
        stopping_ = true;
        for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) order.push_back(it->get());
    }
    for (Entry* e : order) {
        std::lock_guard life{e->lifecycle};
        if (!e->plugin) continue;

        const auto began = std::chrono::steady_clock::now();
        std::string why;
        try {
            e->plugin->stop();
        } catch (...) {
            why = current_exception_text();
        }
        e->plugin.reset();
        set_state(*e, State::stopped, why);

        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - began).count();
        if (!why.empty())
            Logger::error("Service plugin '{}' failed while stopping: {}", e->id, why);
        else if (ms >= 1000)
            Logger::warn("Service plugin '{}' stopped, but took {} ms.", e->id, ms);
        else
            Logger::info("Service plugin '{}' stopped.", e->id);
    }
}

std::string_view ServiceRegistry::state_name(State s) {
    switch (s) {
        case State::starting: return "starting";
        case State::running:  return "running";
        case State::failed:   return "failed";
        case State::stopped:  return "stopped";
    }
    return "unknown";
}

} // namespace liveplay::plugins
