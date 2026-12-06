// =============================================================================
// plugins/osc/handlers_project.cpp — load, close, save
// -----------------------------------------------------------------------------
// Paths are the server's, and the API holds them to its file-system roots as
// it does for any client.
// =============================================================================
#include "handlers.hpp"

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

Outcome post(const Call& c, std::string_view path, const json& body,
             std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    return from_api(c.api.request("POST", path, &body, timeout));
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
}

} // namespace liveplay::plugins::osc
