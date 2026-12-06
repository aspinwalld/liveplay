// ============================================================================
// service_registry_test.cpp — standalone assertions for the service-plugin
// registry (liveplay/plugins/registry.hpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// The promise to the server is that a plugin can never take it down: one that
// throws while being created, read, started, configured, asked for status or
// stopped is logged, and the others run on. The promise to plugins is order
// (start in list order, stop in reverse), exactly one stop() after any start(),
// and never two calls into one plugin at once. Each is pinned here with
// scripted plugins, plus the real test plugin, whose worker thread must be
// joined even when its start() fails.
// ============================================================================
#include "liveplay/logger.hpp"
#include "liveplay/plugins/registry.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace liveplay::plugins;
using json = nlohmann::json;
using namespace std::chrono_literals;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

// ---- the log -------------------------------------------------------------

static std::size_t log_mark() { return liveplay::Logger::dump_history().size(); }
static std::string log_since(std::size_t mark) {
    const std::string all = liveplay::Logger::dump_history();
    return mark <= all.size() ? all.substr(mark) : all;
}
// True when one line of `log` carries both the level tag and the text.
static bool logged(const std::string& log, const char* tag, const std::string& text) {
    std::size_t at = 0;
    while ((at = log.find(text, at)) != std::string::npos) {
        const std::size_t begin = log.rfind('\n', at);
        const std::string line  = log.substr(begin == std::string::npos ? 0 : begin + 1,
                                             log.find('\n', at) - (begin == std::string::npos ? 0 : begin + 1));
        if (line.find(std::string{"["} + tag + "]") != std::string::npos) return true;
        at += text.size();
    }
    return false;
}

// ---- scripted plugins ----------------------------------------------------
//
// Factories are plain function pointers, so each scripted plugin reads its
// script from a slot indexed by its factory, and everything any of them does
// goes into one journal as "<slot>:<event>".

enum class Fault { none, std_exception, other };

struct Script {
    std::string id = "a";
    Fault create = Fault::none, read_id = Fault::none, start = Fault::none,
          apply = Fault::none, status = Fault::none, stop = Fault::none;
    bool null_plugin = false;
    std::chrono::milliseconds start_time{0}, call_time{0};
};

static std::array<Script, 4> scripts;
static std::mutex journal_mutex;
static std::vector<std::string> journal;
static std::atomic<int> overlaps{0};
static const ApiClient* api_seen = nullptr;

static void note(int slot, const std::string& event) {
    std::lock_guard lk{journal_mutex};
    journal.push_back(std::to_string(slot) + ":" + event);
}
static std::vector<std::string> journal_copy() {
    std::lock_guard lk{journal_mutex};
    return journal;
}
static void reset(std::initializer_list<Script> list) {
    std::lock_guard lk{journal_mutex};
    journal.clear();
    overlaps = 0;
    api_seen = nullptr;
    std::size_t n = 0;
    for (const auto& s : list) scripts[n++] = s;
}
static void raise(Fault f, const std::string& what) {
    if (f == Fault::std_exception) throw std::runtime_error(what);
    if (f == Fault::other) throw 42;
}

class Scripted final : public ServicePlugin {
public:
    explicit Scripted(int slot) : slot_(slot) { note(slot_, "create"); }
    ~Scripted() override { note(slot_, "destroyed"); }

    std::string id() const override {
        raise(s().read_id, "id-" + std::to_string(slot_));
        return s().id;
    }
    void start(ApiClient& api, const json& config) override {
        Busy b{*this};
        api_seen = &api;
        note(slot_, "start " + config.dump());
        std::this_thread::sleep_for(s().start_time);
        raise(s().start, "start-" + std::to_string(slot_));
        note(slot_, "started");
    }
    void apply_config(const json& config) override {
        Busy b{*this};
        std::this_thread::sleep_for(s().call_time);
        raise(s().apply, "apply-" + std::to_string(slot_));
        note(slot_, "apply " + config.dump());
    }
    json status() const override {
        Busy b{*this};
        std::this_thread::sleep_for(s().call_time);
        raise(s().status, "status-" + std::to_string(slot_));
        return {{"slot", slot_}};
    }
    void stop() override {
        Busy b{*this};
        note(slot_, "stop");
        std::this_thread::sleep_for(s().call_time);
        raise(s().stop, "stop-" + std::to_string(slot_));
    }

private:
    // Counts a call that begins while another call into this plugin is still
    // inside: the registry promises that never happens.
    struct Busy {
        const Scripted& p;
        explicit Busy(const Scripted& p_) : p(p_) { if (p.inside_.fetch_add(1) != 0) ++overlaps; }
        ~Busy() { p.inside_.fetch_sub(1); }
    };
    const Script& s() const { return scripts[static_cast<std::size_t>(slot_)]; }
    int slot_;
    mutable std::atomic<int> inside_{0};
};

template <int Slot>
static std::unique_ptr<ServicePlugin> make_scripted() {
    raise(scripts[Slot].create, "create-" + std::to_string(Slot));
    if (scripts[Slot].null_plugin) return nullptr;
    return std::make_unique<Scripted>(Slot);
}

class FakeApi final : public ApiClient {
public:
    ApiResponse request(std::string_view, std::string_view, const json*, std::string_view,
                        std::optional<std::chrono::milliseconds>) override { return {}; }
    ApiResponse command(const json&, std::string_view) override { return {}; }
    FrameSubscription on_frame(std::function<void(std::string)>) override { return {nullptr, [](void*) {}}; }
    bool auth_required() override { return false; }
    std::optional<bool> token_is_api(std::string_view) override { return std::nullopt; }
};

static json config_for(std::string_view id) { return {{"for", std::string{id}}}; }

static std::string joined(const std::vector<std::string>& v) {
    std::string out;
    for (const auto& s : v) out += (out.empty() ? "" : " | ") + s;
    return out;
}
static bool has(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}
static long count_of(const std::vector<std::string>& v, const std::string& s) {
    return static_cast<long>(std::count(v.begin(), v.end(), s));
}
static const ServiceRegistry::Info* info(const std::vector<ServiceRegistry::Info>& list, const std::string& id) {
    for (const auto& i : list) if (i.id == id) return &i;
    return nullptr;
}
static bool state_is(const ServiceRegistry& r, const std::string& id, ServiceRegistry::State s) {
    const auto l = r.list();
    const auto* i = info(l, id);
    return i && i->state == s;
}

static void set_test_service_mode(const char* mode) {
#if defined(_WIN32)
    _putenv_s("LIVEPLAY_TEST_SERVICE", mode);   // "" removes it
#else
    if (*mode) setenv("LIVEPLAY_TEST_SERVICE", mode, 1);
    else unsetenv("LIVEPLAY_TEST_SERVICE");
#endif
}

int main() {
    using State = ServiceRegistry::State;
    FakeApi api;

    // ---- zero plugins ------------------------------------------------------
    {
        ServiceRegistry r{{}};
        r.start_all(api, config_for);
        check("zero: nothing listed", r.list().empty());
        const std::string why = r.apply_config("osc", json::object());
        check("zero: settings for an unknown plugin are refused by name",
              why.find("no service plugin 'osc'") != std::string::npos, why);
        check("zero: no status for an unknown plugin", !r.status("osc").has_value());
        r.stop_all();
        r.stop_all();
        check("zero: stopping twice is harmless", r.list().empty());
    }

    // ---- one plugin, the whole lifecycle ----------------------------------
    {
        reset({Script{"a"}});
        const auto mark = log_mark();
        ServiceRegistry r{{make_scripted<0>}};
        r.start_all(api, config_for);
        auto j = journal_copy();
        check("one: created, then started with its own settings",
              j == std::vector<std::string>{"0:create", "0:start {\"for\":\"a\"}", "0:started"}, joined(j));
        check("one: start() is given the registry's ApiClient", api_seen == &api);
        check("one: listed as running", state_is(r, "a", State::running));
        check("one: start is logged", logged(log_since(mark), "INFO", "Service plugin 'a' started."));

        const std::string why = r.apply_config("a", json{{"x", 1}});
        check("one: settings reach a running plugin", why.empty() && has(journal_copy(), "0:apply {\"x\":1}"), why);
        const auto st = r.status("a");
        check("one: status is the plugin's own", st && *st == json{{"slot", 0}});

        r.stop_all();
        j = journal_copy();
        check("one: stopped, then destroyed", j.size() >= 2 && j[j.size() - 2] == "0:stop" && j.back() == "0:destroyed", joined(j));
        check("one: listed as stopped", state_is(r, "a", State::stopped));
        check("one: stop is logged", logged(log_since(mark), "INFO", "Service plugin 'a' stopped."));
        const std::string after = r.apply_config("a", json::object());
        check("one: settings after the stop are refused", after.find("is not running") != std::string::npos, after);
        check("one: no status after the stop", !r.status("a").has_value());
        r.stop_all();
        check("one: a second stop_all stops nothing again", count_of(journal_copy(), "0:stop") == 1);
        r.start_all(api, config_for);
        check("one: start_all after stop_all starts nothing", count_of(journal_copy(), "0:create") == 1);
    }

    // ---- start order, reverse stop order ----------------------------------
    {
        reset({Script{"a"}, Script{"b"}, Script{"c"}});
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>, make_scripted<2>}};
        r.start_all(api, config_for);
        r.stop_all();
        std::vector<std::string> order;
        for (const auto& e : journal_copy())
            if (e.find(":started") != std::string::npos || e.find(":stop") != std::string::npos) order.push_back(e);
        check("order: started a, b, c and stopped c, b, a",
              order == std::vector<std::string>{"0:started", "1:started", "2:started", "2:stop", "1:stop", "0:stop"},
              joined(order));
        const auto l = r.list();
        check("order: listed in start order", l.size() == 3 && l[0].id == "a" && l[1].id == "b" && l[2].id == "c");
    }

    // ---- start() throws: disabled, cleaned up, the others run on -----------
    for (const Fault f : {Fault::std_exception, Fault::other}) {
        const bool is_std = f == Fault::std_exception;
        Script b{"b"};
        b.start = f;
        reset({Script{"a"}, b, Script{"c"}});
        const auto mark = log_mark();
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>, make_scripted<2>}};
        r.start_all(api, config_for);
        const auto j = journal_copy();
        const auto l = r.list();
        const auto* bi = info(l, "b");
        const std::string expect = is_std ? "start-1" : "an exception that is not a std::exception";
        const std::string tag = is_std ? "start throws std::exception: " : "start throws something else: ";
        check((tag + "the plugin is disabled with the reason").c_str(),
              bi && bi->state == State::failed && bi->error == expect, bi ? bi->error : "missing");
        check((tag + "its stop() runs once to clean up, then it is destroyed").c_str(),
              count_of(j, "1:stop") == 1 && has(j, "1:destroyed") && !has(j, "1:started"), joined(j));
        check((tag + "the plugins before and after it still start").c_str(),
              state_is(r, "a", State::running) && state_is(r, "c", State::running));
        check((tag + "logged as an error naming the plugin").c_str(),
              logged(log_since(mark), "ERROR", "Service plugin 'b' failed to start and is disabled: " + expect));
        check((tag + "no status, and settings are refused").c_str(),
              !r.status("b") && r.apply_config("b", json::object()).find("not running") != std::string::npos);
        r.stop_all();
        check((tag + "stop_all does not stop it a second time").c_str(), count_of(journal_copy(), "1:stop") == 1);
    }

    // ---- failures before start(): created, named, read settings ------------
    {
        Script b{"b"};
        b.create = Fault::std_exception;
        reset({Script{"a"}, b, Script{"c"}});
        const auto mark = log_mark();
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>, make_scripted<2>}};
        r.start_all(api, config_for);
        const auto l = r.list();
        const auto* bi = info(l, "#2");
        check("factory throws: listed by position as failed, with the reason",
              bi && bi->state == State::failed && bi->error == "create-1", bi ? bi->error : "missing");
        check("factory throws: the others still start",
              state_is(r, "a", State::running) && state_is(r, "c", State::running));
        check("factory throws: logged as an error", logged(log_since(mark), "ERROR", "Service plugin #2 is disabled: create-1"));
    }
    {
        Script a{"a"};
        a.null_plugin = true;
        reset({a, Script{"b"}});
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>}};
        r.start_all(api, config_for);
        const auto l = r.list();
        const auto* ai = info(l, "#1");
        check("factory returns nothing: failed, and the next one starts",
              ai && ai->state == State::failed && ai->error.find("no plugin") != std::string::npos &&
              state_is(r, "b", State::running));
    }
    {
        Script a{"a"};
        a.read_id = Fault::std_exception;
        reset({a});
        ServiceRegistry r{{make_scripted<0>}};
        r.start_all(api, config_for);
        const auto j = journal_copy();
        check("id() throws: failed, destroyed without start or stop",
              state_is(r, "#1", State::failed) && has(j, "0:destroyed") && !has(j, "0:stop") &&
              std::none_of(j.begin(), j.end(), [](const std::string& e) { return e.rfind("0:start", 0) == 0; }),
              joined(j));
    }
    for (const char* bad : {"", "OSC", "1osc", "o sc", "osc/", "abcdefghijklmnopqrstuvwxyz0123456"}) {
        reset({Script{bad}});
        ServiceRegistry r{{make_scripted<0>}};
        r.start_all(api, config_for);
        const auto l = r.list();
        check((std::string{"unusable id '"} + bad + "' is refused").c_str(),
              l.size() == 1 && l[0].state == State::failed && l[0].error.find("not a usable id") != std::string::npos &&
              !has(journal_copy(), "0:stop"),
              l.empty() ? "" : l[0].error);
    }
    for (const char* good : {"osc", "a-1", "abcdefghijklmnopqrstuvwxyz012345"}) {
        reset({Script{good}});
        ServiceRegistry r{{make_scripted<0>}};
        r.start_all(api, config_for);
        check((std::string{"usable id '"} + good + "' starts").c_str(), state_is(r, good, State::running));
    }
    {
        reset({Script{"a"}, Script{"a"}});
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>}};
        r.start_all(api, config_for);
        const auto l = r.list();
        check("duplicate id: the second is refused, the first runs",
              l.size() == 2 && l[0].state == State::running && l[1].state == State::failed &&
              l[1].error.find("already uses the id 'a'") != std::string::npos);
        r.apply_config("a", json{{"to", "first"}});
        const auto j = journal_copy();
        check("duplicate id: settings go to the first", has(j, "0:apply {\"to\":\"first\"}") &&
              !has(j, "1:apply {\"to\":\"first\"}") && !has(j, "1:stop"), joined(j));
    }
    {
        reset({Script{"a"}, Script{"b"}});
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>}};
        r.start_all(api, [](std::string_view id) -> json {
            if (id == "a") throw std::runtime_error("bad settings file");
            return json::object();
        });
        const auto l = r.list();
        const auto* ai = info(l, "a");
        const auto j = journal_copy();
        check("settings unreadable: failed without start or stop, the next one starts",
              ai && ai->state == State::failed && ai->error.find("bad settings file") != std::string::npos &&
              !has(j, "0:stop") && has(j, "0:destroyed") && state_is(r, "b", State::running),
              joined(j));
    }

    // ---- running plugins that throw ----------------------------------------
    {
        Script a{"a"};
        a.apply = Fault::std_exception;
        a.status = Fault::std_exception;
        reset({a});
        const auto mark = log_mark();
        ServiceRegistry r{{make_scripted<0>}};
        r.start_all(api, config_for);
        const std::string why = r.apply_config("a", json::object());
        check("apply_config throws: refused with its reason", why == "apply-0", why);
        check("apply_config throws: logged as a warning", logged(log_since(mark), "WARNING", "Service plugin 'a' refused its new settings: apply-0"));
        check("apply_config throws: the plugin keeps running", state_is(r, "a", State::running));
        const auto st = r.status("a");
        check("status throws: {\"error\": reason}", st && *st == json{{"error", "status-0"}});
    }
    {
        Script b{"b"};
        b.stop = Fault::other;
        reset({Script{"a"}, b, Script{"c"}});
        const auto mark = log_mark();
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>, make_scripted<2>}};
        r.start_all(api, config_for);
        r.stop_all();
        const auto j = journal_copy();
        std::vector<std::string> stops;
        for (const auto& e : j) if (e.find(":stop") != std::string::npos) stops.push_back(e);
        check("stop throws: every plugin is still stopped, in order",
              stops == std::vector<std::string>{"2:stop", "1:stop", "0:stop"}, joined(stops));
        check("stop throws: it is destroyed anyway", has(j, "1:destroyed"));
        const auto l = r.list();
        const auto* bi = info(l, "b");
        check("stop throws: listed as stopped, with the reason",
              bi && bi->state == State::stopped && bi->error == "an exception that is not a std::exception");
        check("stop throws: logged as an error",
              logged(log_since(mark), "ERROR", "Service plugin 'b' failed while stopping"));
    }

    // ---- the destructor stops what is running ------------------------------
    {
        reset({Script{"a"}});
        {
            ServiceRegistry r{{make_scripted<0>}};
            r.start_all(api, config_for);
        }
        const auto j = journal_copy();
        check("destructor: a running plugin is stopped and destroyed",
              j.size() >= 2 && j[j.size() - 2] == "0:stop" && j.back() == "0:destroyed", joined(j));
    }

    // ---- never two calls into one plugin at once ---------------------------
    {
        // Settings sent while the plugin is starting wait for start() to return.
        Script a{"a"};
        a.start_time = 300ms;
        reset({a});
        ServiceRegistry r{{make_scripted<0>}};
        std::string why = "not called";
        std::thread t([&] {
            std::this_thread::sleep_for(100ms);
            const bool listed_as_starting = state_is(r, "a", State::starting);
            why = r.apply_config("a", json{{"late", true}});
            if (!listed_as_starting) why += " (it was not listed as starting)";
        });
        r.start_all(api, config_for);
        t.join();
        const auto j = journal_copy();
        const auto started = std::find(j.begin(), j.end(), "0:started");
        const auto applied = std::find(j.begin(), j.end(), "0:apply {\"late\":true}");
        check("while starting: settings wait for start() and are applied after it",
              why.empty() && started != j.end() && applied != j.end() && started < applied,
              why + " / " + joined(j));
        check("while starting: no overlapping calls", overlaps == 0);
    }
    {
        // Four threads hammer status() and apply_config() while it starts and stops.
        Script a{"a"};
        a.start_time = 50ms;
        a.call_time  = 1ms;
        reset({a});
        ServiceRegistry r{{make_scripted<0>}};
        std::atomic<bool> done{false};
        std::atomic<long> calls{0}, answered{0};
        std::vector<std::thread> pool;
        for (int k = 0; k < 4; ++k)
            pool.emplace_back([&, k] {
                while (!done) {
                    if (k % 2) { if (r.status("a")) ++answered; }
                    else if (r.apply_config("a", json{{"k", k}}).empty()) ++answered;
                    ++calls;
                }
            });
        r.start_all(api, config_for);
        std::this_thread::sleep_for(200ms);
        const auto stop_began = std::chrono::steady_clock::now();
        r.stop_all();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_began).count();
        std::this_thread::sleep_for(50ms);
        done = true;
        for (auto& t : pool) t.join();
        check("hammered: no two calls into the plugin overlapped", overlaps == 0,
              std::to_string(calls.load()) + " calls, " + std::to_string(answered.load()) + " answered");
        check("hammered: calls were answered while it ran, and it stopped once",
              answered > 0 && count_of(journal_copy(), "0:stop") == 1);
        // Windows' std::mutex is unfair: before callers were turned away once
        // stopping, this took anywhere from 1 s to a minute.
        check("hammered: the callers can't hold stop_all off", stop_ms < 1000, std::to_string(stop_ms) + " ms");
    }
    {
        // Once stopping has begun, settings and status are answered at once,
        // not after the plugin's stop() (300 ms here) lets go of its lock.
        Script a{"a"};
        a.call_time = 300ms;
        reset({a});
        ServiceRegistry r{{make_scripted<0>}};
        r.start_all(api, config_for);
        std::thread t([&] { r.stop_all(); });
        for (int i = 0; i < 200 && !has(journal_copy(), "0:stop"); ++i) std::this_thread::sleep_for(1ms);
        const auto asked = std::chrono::steady_clock::now();
        const std::string why = r.apply_config("a", json{{"late", true}});
        const auto st = r.status("a");
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - asked).count();
        t.join();
        check("while stopping: settings and status are answered at once",
              has(journal_copy(), "0:stop") && ms < 100 && !st.has_value(), std::to_string(ms) + " ms");
        check("while stopping: settings are refused as stopping, and never delivered",
              why.find("stopping") != std::string::npos && !has(journal_copy(), "0:apply {\"late\":true}"), why);
    }
    {
        // stop_all while a plugin is starting: it is stopped once start()
        // returns, and nothing after it starts.
        Script a{"a"};
        a.start_time = 300ms;
        reset({a, Script{"b"}});
        ServiceRegistry r{{make_scripted<0>, make_scripted<1>}};
        std::thread t([&] {
            std::this_thread::sleep_for(100ms);
            r.stop_all();
        });
        r.start_all(api, config_for);
        t.join();
        const auto j = journal_copy();
        const auto l = r.list();
        const auto* bi = info(l, "b");
        check("stopping while starting: the starting plugin is stopped after its start",
              state_is(r, "a", State::stopped) && count_of(j, "0:stop") == 1, joined(j));
        check("stopping while starting: the next plugin is not started",
              !has(j, "1:started") && bi && bi->state == State::stopped &&
              bi->error == "not started: the server is stopping", joined(j));
    }

    // ---- the test plugin itself ---------------------------------------------
    {
        set_test_service_mode("");
        const auto mark = log_mark();
        ServiceRegistry r{{make_test_service_plugin}};
        r.start_all(api, [](std::string_view) { return json{{"n", 1}}; });
        std::this_thread::sleep_for(250ms);
        const auto st = r.status("test");
        check("test plugin: runs with its worker ticking", st && st->value("ticks", 0) >= 1, st ? st->dump() : "none");
        check("test plugin: settings arrive",
              r.apply_config("test", json{{"n", 2}}).empty() && r.status("test")->value("applied", 0) == 1 &&
              r.status("test")->at("config") == json{{"n", 2}});
        r.stop_all();
        const std::string log = log_since(mark);
        const auto finished_at = log.find("Test service: worker thread finished.");
        const auto joined_at   = log.find("Test service: worker thread joined after");
        const auto stopped_at  = log.find("Service plugin 'test' stopped.");
        check("test plugin: its worker has finished before stop() returns, and before the registry reports it stopped",
              finished_at != std::string::npos && joined_at != std::string::npos && stopped_at != std::string::npos &&
              finished_at < joined_at && joined_at < stopped_at);
    }
    {
        set_test_service_mode("throw-start");
        const auto mark = log_mark();
        ServiceRegistry r{{make_test_service_plugin}};
        r.start_all(api, [](std::string_view) { return json::object(); });
        const std::string log = log_since(mark);
        const auto finished_at = log.find("Test service: worker thread finished.");
        const auto joined_at   = log.find("Test service: worker thread joined after");
        check("test plugin, throw-start: disabled, and the thread it had started is joined",
              state_is(r, "test", State::failed) && finished_at != std::string::npos &&
              joined_at != std::string::npos && finished_at < joined_at);
    }
    {
        set_test_service_mode("throw-stop");
        const auto mark = log_mark();
        ServiceRegistry r{{make_test_service_plugin}};
        r.start_all(api, [](std::string_view) { return json::object(); });
        r.stop_all();
        check("test plugin, throw-stop: logged, and listed as stopped",
              state_is(r, "test", State::stopped) &&
              logged(log_since(mark), "ERROR", "Service plugin 'test' failed while stopping"));
    }
    {
        set_test_service_mode("throw-create");
        ServiceRegistry r{{make_test_service_plugin}};
        r.start_all(api, [](std::string_view) { return json::object(); });
        check("test plugin, throw-create: disabled", state_is(r, "#1", State::failed));
        set_test_service_mode("");
    }

    // ---- what a build without the flag ships ---------------------------------
    {
        const auto& list = builtin_service_plugins();
        check("the test plugin is not in a build without LIVEPLAY_TEST_SERVICE_PLUGIN",
              std::find(list.begin(), list.end(), &make_test_service_plugin) == list.end());
        check("...and the OSC plugin is, alone (OSC WP5)",
              list.size() == 1 && list[0] == &make_osc_service_plugin);
        const auto osc = make_osc_service_plugin();
        check("...with the id its settings and status route are under", osc && osc->id() == "osc");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
