// =============================================================================
// plugins/osc/plugin.cpp — the OSC control interface, as a service plugin
// -----------------------------------------------------------------------------
// LivePlay's OSC door (docs/osc/OSC_OVERVIEW.md). Off by default: then it has
// no socket and no thread, and costs nothing. Turned on in Settings > OSC
// (liveplay.json's `osc`, applied live: D-20), it listens on UDP and TCP
// (net.hpp), runs each client's messages in order on a lane (dispatch.hpp),
// sends subscribers and destinations what changes (subs.hpp, watch.hpp), and
// reaches LivePlay only through the ApiClient it was given.
//
// The registry calls start, apply_config, status and stop one at a time, so
// the members here need no lock of their own; what the threads share is in
// Shared, under its one lock.
// =============================================================================
#include "dispatch.hpp"
#include "net.hpp"
#include "settings.hpp"
#include "shared.hpp"
#include "subs.hpp"
#include "watch.hpp"

#include "liveplay/logger.hpp"
#include "liveplay/plugins/registry.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <memory>
#include <string>

namespace liveplay::plugins {
namespace {

using namespace liveplay::plugins::osc;
using json = nlohmann::json;

// OSC while it is on: the shared state, the subscriptions, the state model
// (what LivePlay's frames say), the watcher, the lanes and the sockets.
struct Runtime {
    Runtime(ApiClient& api, const Settings& s, Counters& counters)
        : shared(s, counters), subs(AddressMap::embedded(), &counters), state(api),
          watch(api, &state, subs, shared),
          dispatch(
              api, shared, [this](ClientId id, std::string packet) { net.send(id, std::move(packet)); }, &state,
              &subs, [this] { watch.kick(); }),
          net(shared, [this](ClientId id, liveplay::osc::Message m) { dispatch.post(id, std::move(m)); }, &subs) {
        subs.set_limits(static_cast<std::size_t>(s.max_patterns_per_client), s.client_bytes_per_second);
        // Both run with the state model's lock held, and only queue.
        state.set_sink([this](const liveplay::osc::Message& m) { subs.event(m); });
        state.set_on_change([this](std::string_view what) { watch.changed(what); });
    }

    // The lanes first: a message being handled may still send its answer, or
    // read the state model. Then the sockets, the watcher, the state model.
    ~Runtime() {
        dispatch.stop();
        net.stop();
        watch.stop();
        state.stop();
        state.set_sink(nullptr);
        state.set_on_change(nullptr);
    }

    json status() const {
        std::lock_guard lk{shared.mutex};
        const auto now = Clock::now();
        json clients = json::array();
        for (const auto& [id, c] : shared.clients.all()) {
            const auto left = shared.clients.lease_left(c, now);
            const auto ms = [](Clock::duration d) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
            };
            clients.push_back({
                {"id", c.id},
                {"transport", c.transport == Transport::tcp ? "tcp" : "udp"},
                {"address", endpoint_text(c.ip, c.port)},
                {"replyTo", c.reply_to()},
                {"role", std::string{role_name(c.role)}},
                {"connected", !c.token.empty()},
                {"framing", c.framing.empty() ? json(nullptr) : json(c.framing)},
                {"ageMs", ms(now - c.admitted)},
                {"idleMs", ms(now - c.last_seen)},
                {"leaseLeftMs", left ? json(ms(*left)) : json(nullptr)},
                {"packetsIn", c.packets_in},
                {"packetsOut", c.packets_out},
                {"errorsSuppressed", c.errors_suppressed},
                {"subscriptions", subs.patterns_of(c.id)},
                {"bundles", c.bundles.value_or(false)},
                {"booleans", c.booleans_tf.value_or(false) ? "tf" : "int"},
            });
        }
        return {{"udp", shared.udp.to_json()}, {"tcp", shared.tcp.to_json()}, {"clients", std::move(clients)}};
    }

    Shared        shared;
    Subscriptions subs;
    State         state;
    Watch         watch;
    Dispatcher    dispatch;
    Net           net;
};

// "FOH iPad (192.168.1.40:9000; //)".
std::string destination_text(const DestinationSpec& d) {
    std::string patterns;
    for (const auto& p : d.patterns) patterns += (patterns.empty() ? "" : " ") + p;
    return std::format("'{}' ({}:{}; {})", d.name, d.host, d.port, patterns);
}

// Says which destinations start and stop being sent to.
void log_destinations(const std::vector<DestinationSpec>& before, const std::vector<DestinationSpec>& after) {
    const auto has = [](const std::vector<DestinationSpec>& list, const DestinationSpec& d) {
        return std::find(list.begin(), list.end(), d) != list.end();
    };
    for (const auto& d : before)
        if (d.enabled && !has(after, d)) Logger::info("OSC: no longer sending to {}.", destination_text(d));
    for (const auto& d : after)
        if (d.enabled && !has(before, d)) Logger::info("OSC: sending to {}.", destination_text(d));
}

// "this computer only", "192.168.1.0/24 (control), 10.0.0.20/32 (read)".
std::string allow_text(const std::vector<AllowEntry>& allow) {
    if (allow.empty()) return "this computer only";
    std::string out;
    for (const auto& e : allow) {
        if (!out.empty()) out += ", ";
        out += e.text + " (" + std::string{role_name(e.role)} + ")";
    }
    return out;
}

bool same_allow(const std::vector<AllowEntry>& a, const std::vector<AllowEntry>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t k = 0; k < a.size(); ++k)
        if (a[k].text != b[k].text || a[k].role != b[k].role) return false;
    return true;
}

class OscPlugin final : public ServicePlugin {
public:
    std::string id() const override { return "osc"; }

    void start(ApiClient& api, const json& config) override {
        // OSC on or off: the embedded osc.json and this build must agree on
        // every handler (OSC_DEV_GUIDE §5.2). A throw is logged by the
        // registry, which leaves the plugin off.
        if (const std::string why = Dispatcher::check_handlers(); !why.empty())
            throw std::runtime_error("OSC can't start: " + why);
        api_      = &api;
        settings_ = Settings::from_json(config);
        if (settings_.enabled) turn_on();
        else Logger::info("OSC: off. Settings > OSC turns it on.");
    }

    void apply_config(const json& config) override {
        const Settings next = Settings::from_json(config);   // a throw is a refusal
        if (!next.enabled) {
            if (runtime_) {
                runtime_.reset();
                Logger::info("OSC: off.");
            }
            settings_ = next;
            return;
        }
        if (!runtime_) {
            settings_ = next;
            turn_on();
            return;
        }
        // A save of unchanged settings still retries a transport that
        // couldn't listen (OSC_DEV_GUIDE §4).
        bool udp_down = false, tcp_down = false;
        std::vector<Client> removed;
        {
            std::lock_guard lk{runtime_->shared.mutex};
            udp_down = next.udp && !runtime_->shared.udp.listening;
            tcp_down = next.tcp && !runtime_->shared.tcp.listening;
            runtime_->shared.settings = next;
            removed = runtime_->shared.clients.set_rules(next.allow, next.max_clients,
                                                         std::chrono::seconds{next.lease_seconds});
        }
        const bool reopen_udp = !Settings::same_udp(settings_, next) || udp_down;
        const bool reopen_tcp = !Settings::same_tcp(settings_, next) || tcp_down;
        if (!same_allow(settings_.allow, next.allow))
            Logger::info("OSC: now admitting {}.", allow_text(next.allow));
        if (settings_.lease_seconds != next.lease_seconds || settings_.max_clients != next.max_clients)
            Logger::info("OSC: at most {} clients; a UDP client is forgotten {} s after its last message.",
                         next.max_clients, next.lease_seconds);
        runtime_->net.reconfigure(reopen_udp, reopen_tcp, std::move(removed));
        runtime_->subs.set_limits(static_cast<std::size_t>(next.max_patterns_per_client),
                                  next.client_bytes_per_second);
        apply_destinations(destinations_from(settings_.destinations), destinations_from(next.destinations));
        settings_ = next;
    }

    json status() const override {
        json out = runtime_ ? runtime_->status()
                            : json{{"udp", TransportState{}.to_json()},
                                   {"tcp", TransportState{}.to_json()},
                                   {"clients", json::array()}};
        out["destinations"] = destinations_status();
        if (runtime_) {
            const auto w = runtime_->watch.stats();
            out["watch"] = {{"watched", w.watched},
                            {"passes", w.passes},
                            {"timePasses", w.time_passes},
                            {"lastPassMs", std::round(w.last_ms * 10.0) / 10.0},
                            {"known", runtime_->subs.known()}};
        } else {
            out["watch"] = nullptr;
        }
        out["counters"] = counters_.to_json();
        return out;
    }

    void stop() override {
        if (runtime_) {
            runtime_.reset();
            Logger::info("OSC: stopped.");
        }
    }

private:
    void turn_on() {
        Logger::info("OSC: on, admitting {}.", allow_text(settings_.allow));
        const auto destinations = destinations_from(settings_.destinations);   // a throw: OSC stays off
        runtime_ = std::make_unique<Runtime>(*api_, settings_, counters_);
        runtime_->state.start();
        runtime_->watch.start();
        runtime_->net.start();
        apply_destinations({}, destinations);
    }

    // The table's destinations, then the network layer's, then a pass so a
    // new one is sent everything it reaches within a flush or so.
    void apply_destinations(const std::vector<DestinationSpec>& before, const std::vector<DestinationSpec>& after) {
        auto in_force = runtime_->subs.set_destinations(after);
        runtime_->net.set_destinations(std::move(in_force));
        runtime_->watch.kick();
        log_destinations(before, after);
    }

    // Every destination in the settings, and how it is going.
    json destinations_status() const {
        json out = json::array();
        std::vector<DestinationSpec> list;
        try {
            list = destinations_from(settings_.destinations);
        } catch (const std::exception&) {
            return out;
        }
        std::vector<DestinationState> found;
        if (runtime_) {
            std::lock_guard lk{runtime_->shared.mutex};
            found = runtime_->shared.destinations;
        }
        for (const auto& d : list) {
            json e{{"name", d.name},       {"host", d.host},    {"port", d.port}, {"enabled", d.enabled},
                   {"address", nullptr},  {"error", nullptr}, {"pushed", 0},    {"waiting", 0},
                   {"mergedWith", nullptr}};
            const auto f = std::find_if(found.begin(), found.end(), [&](const DestinationState& s) { return s.name == d.name; });
            if (d.enabled && f != found.end()) {
                if (!f->address.empty()) e["address"] = f->address;
                if (!f->error.empty()) e["error"] = f->error;
                if (const auto st = runtime_->subs.status(f->sink)) {
                    e["pushed"]  = st->pushed;
                    e["waiting"] = st->waiting;
                    if (st->merged_into) e["mergedWith"] = st->merged_into;
                }
            }
            out.push_back(std::move(e));
        }
        return out;
    }

    ApiClient*               api_ = nullptr;
    Settings                 settings_;
    Counters                 counters_;   // before runtime_, which refers to them
    std::unique_ptr<Runtime> runtime_;
};

} // namespace

std::unique_ptr<ServicePlugin> make_osc_service_plugin() { return std::make_unique<OscPlugin>(); }

} // namespace liveplay::plugins
