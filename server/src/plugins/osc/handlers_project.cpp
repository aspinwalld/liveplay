// =============================================================================
// plugins/osc/handlers_project.cpp — load, close, save
// -----------------------------------------------------------------------------
// Paths are the server's, and the API holds them to its file-system roots as
// it does for any client.
//
// The project's leaves: its name, whether one is open and whether its audio
// is loading (the state summary's), its version (the show's header), how far
// the load has come (loaded / total from GET /api/project/progress; 1 when
// nothing is loading), and its settings by key: those osc.json's settings
// table names, read as the header has them (N when the show doesn't set one,
// so LivePlay's default applies) and written as their type there. A write
// that LivePlay didn't store (a value the setting doesn't take) is an error;
// a number it clamped answers what it stored.
// =============================================================================
#include "handlers.hpp"

#include <algorithm>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome post(const Call& c, std::string_view path, const json& body,
             std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    return from_api(c.api.request("POST", path, &body, timeout));
}

std::string last_part(const Address& a) { return a.parts.empty() ? std::string{} : a.parts.back().text; }

Value read_project(const Call& c) {
    std::string why;
    const std::string leaf = last_part(c.address);
    if (leaf == "version") {
        const Document* doc = c.show.document(why);
        if (!doc) return Value::fail(why);
        const auto v = doc->header.find("version");
        if (v == doc->header.end() || v->is_null()) return text_value("");
        return text_value(v->is_string() ? v->get<std::string>() : v->dump());
    }
    const json* s = c.show.summary(why);
    if (!s) return Value::fail(why);
    const auto p = s->find("project");
    const json project = p != s->end() && p->is_object() ? *p : json::object();
    if (leaf == "name") return text_value(text_of(project, "name"));
    if (leaf == "open") return bool_value(project.value("hasOpenProject", false));
    return bool_value(project.value("audioLoading", false));   // loading
}

Value read_progress(const Call& c) {
    std::string why;
    const json* r = c.show.get("/api/project/progress", "the load's progress", why);
    if (!r) return Value::fail(why);
    const double total  = r->value("total", 0.0);
    const double loaded = r->value("loaded", 0.0);
    if (total > 0) return real_value(std::clamp(loaded / total, 0.0, 1.0));
    return real_value(r->value("loading", false) ? 0.0 : 1.0);
}

const Setting* setting_of(const Call& c, std::string& why) {
    const std::string key = c.target.value("<key>");
    const Setting* s = c.map.setting(key);
    if (!s) why = std::format("OSC doesn't reach a show setting called {}: osc.json's settings table names the "
                              "ones it does", key);
    return s;
}

Value read_setting(const Call& c) {
    std::string why;
    const Setting* s = setting_of(c, why);
    if (!s) return Value::fail(why);
    const Document* doc = c.show.document(why);
    if (!doc) return Value::fail(why);
    const auto settings = doc->header.find("settings");
    if (settings == doc->header.end() || !settings->is_object()) return json_value(nullptr, s->type);
    const auto v = settings->find(s->key);
    return json_value(v == settings->end() ? json(nullptr) : *v, s->type);
}

Outcome write_setting(const Call& c, const json&) {
    std::string why;
    const Setting* s = setting_of(c, why);
    if (!s) return Outcome::error(why);
    if (!s->writable) return Outcome::error(std::format("{} is worked out by LivePlay: it is read-only", s->key));
    const auto v = coerce(s->type, s->values, s->nullable, c.message.args.front(), why);
    if (!v) return Outcome::error(std::format("{}: {}", s->key, why));
    const json body{{s->key, *v}};
    const ApiResponse r = c.api.request("PATCH", "/api/project/settings", &body);
    Outcome o = from_api(r);
    if (!o.good()) return o;
    // The route answers the settings it now has; a value it didn't take isn't there.
    const auto stored = r.body.is_object() ? r.body.find(s->key) : r.body.end();
    // A number may be clamped, and an object tidied; the rest is stored as sent.
    const bool kept = s->type == "int"    ? stored != r.body.end() && stored->is_number()
                      : s->type == "object" ? stored != r.body.end() && stored->is_object()
                      : v->is_null()        ? stored == r.body.end() || stored->is_null()
                                            : stored != r.body.end() && *stored == *v;
    if (!kept)
        return Outcome::error(std::format("LivePlay didn't store {}: {} isn't a value it takes", s->key,
                                          v->dump(-1, ' ', false, json::error_handler_t::replace)));
    return o;
}

Outcome needs_path(std::string_view what) {
    return Outcome::error(std::string{what} + " takes the show file's path on the LivePlay server");
}

} // namespace

void add_project_handlers(HandlerTable& t) {
    // A big show takes a while to load.
    t["project.load"] = [](const Call& c) {
        if (c.args.text.empty()) return needs_path("/liveplay/project/load");
        return post(c, "/api/project/load", json{{"path", c.args.text}}, kSlowCall);
    };
    t["project.close"] = [](const Call& c) { return post(c, "/api/project/close", json::object()); };
    t["project.save"]  = [](const Call& c) { return post(c, "/api/project/save", json::object()); };
    t["project.save_as"] = [](const Call& c) {
        if (c.args.text.empty()) return needs_path("/liveplay/project/save_as");
        return post(c, "/api/project/save", json{{"path", c.args.text}});
    };

    t["project.read"]     = leaf(read_project);
    t["project.progress"] = leaf(read_progress);
    t["project.setting"]  = leaf(read_setting, write_setting);
}

} // namespace liveplay::plugins::osc
