// =============================================================================
// plugins/osc/tunnel.cpp — /liveplay/api: the API, through OSC
// -----------------------------------------------------------------------------
//   /liveplay/api ,ss  <method> <path>
//   /liveplay/api ,sss <method> <path> <json body>
// answered on /liveplay/reply/api with {"address", "status", "data": {"http",
// "body"}} (§3.5). It reaches what an API token reaches, less what osc.json
// excludes (tunnel_refusal()). The request is the client's, with its token
// when it connected with one, like any other command.
// =============================================================================
#include "handlers.hpp"

#include "replies.hpp"

#include <algorithm>
#include <cctype>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

// Whether a catalog route's parts match a path's, as Crow routes them:
// <string> one non-empty part, <int> one whole number, <path> all the rest.
bool route_matches(const Route& r, const std::vector<std::string_view>& parts) {
    std::size_t k = 0;
    for (std::size_t i = 0; i < r.parts.size(); ++i, ++k) {
        const std::string& want = r.parts[i];
        if (want == "<path>") return k < parts.size();   // one part or more
        if (k >= parts.size()) return false;
        const std::string_view got = parts[k];
        if (want == "<string>") continue;   // split_address leaves no empty part
        if (want == "<int>") {
            const std::string_view digits = got.starts_with('-') ? got.substr(1) : got;
            if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
                return false;
            continue;
        }
        if (want != got) return false;
    }
    return k == parts.size();
}

std::string upper(std::string_view s) {
    std::string out{s};
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

std::string tunnel_refusal(const AddressMap& map, std::string_view method_sent, std::string_view path, Role role,
                           bool* denied) {
    if (denied) *denied = false;
    const std::string method = upper(method_sent);
    if (method != "GET" && method != "POST" && method != "PUT" && method != "PATCH" && method != "DELETE")
        return "the tunnel's method is GET, POST, PUT, PATCH or DELETE";
    if (!path.starts_with("/api/")) return "the tunnel reaches LivePlay's API: its path starts with /api/";
    if (std::any_of(path.begin(), path.end(), [](char c) {
            const auto u = static_cast<unsigned char>(c);
            return u <= 0x20 || u >= 0x7f || c == '#';
        }))
        return "the path has a space, a control character, a non-ASCII character or a '#': "
               "percent-encode the query, and leave the fragment off";
    const std::string_view route_path = path.substr(0, path.find('?'));
    // The control server matches path parts as sent: anything that could be
    // read two ways is refused rather than guessed at.
    if (route_path.find('%') != std::string_view::npos || route_path.find('\\') != std::string_view::npos)
        return "the path (before any '?') can't hold '%' or '\\'";
    std::vector<std::string_view> parts;
    if (!split_address(route_path, parts)) return "the path has an empty part ('//' or a '/' at the end)";
    if (std::any_of(parts.begin(), parts.end(), [](std::string_view p) { return p == "." || p == ".."; }))
        return "the path can't hold '.' or '..' parts";
    if (parts.size() >= 2 && parts[1] == "osc") return "the tunnel doesn't reach the OSC interface's own routes";

    std::vector<const Route*> matched;
    for (const auto& r : map.routes())
        if (r.method == method && route_matches(r, parts)) matched.push_back(&r);
    if (matched.empty()) return std::format("LivePlay's API has no route {} {}", method, route_path);
    // Two routes can fit one path (…/items/by-index/play); refused if either is.
    for (const Route* r : matched)
        if (r->status == "excluded" || r->status == "deferred")
            return std::format("{} isn't reachable over OSC: {}", r->key,
                               r->reason.empty() ? std::string{"osc.json excludes it"} : r->reason);
    if (role == Role::read) {
        const bool acts = method != "GET" || std::any_of(matched.begin(), matched.end(), [](const Route* r) { return r->acts; });
        if (acts) {
            if (denied) *denied = true;
            return std::format("this client may only read (the allow-list gives it the read role), and {} {} "
                               "changes something", method, route_path);
        }
    }
    return {};
}

void add_tunnel_handler(HandlerTable& t) {
    t["tunnel.api"] = [](const Call& c) {
        const auto& args = c.message.args;
        const auto text = [](const liveplay::osc::Arg& a) { return a.type == 's' || a.type == 'S'; };
        if (args.size() < 2 || args.size() > 3 || !std::all_of(args.begin(), args.end(), text))
            return Outcome::error("/liveplay/api takes a method, a path and, if the route takes one, "
                                  "its JSON body: ,ss or ,sss");
        const std::string method = upper(args[0].s);
        const std::string& path = args[1].s;
        bool denied = false;
        if (const auto why = tunnel_refusal(c.map, method, path, c.who.role, &denied); !why.empty())
            return denied ? Outcome::denied(why) : Outcome::error(why);
        json body;
        if (args.size() == 3) {
            body = json::parse(args[2].s, nullptr, /*allow_exceptions=*/false);
            if (body.is_discarded()) return Outcome::error("the third argument is the request's body, and isn't JSON");
        }
        const ApiResponse r = c.api.request(method, path, args.size() == 3 ? &body : nullptr, kSlowCall);
        if (r.status == 0) return from_api(r);
        // Every answer the API gave is the client's to read, refusals too:
        // sent whatever alwaysReply says, and outside the error budget.
        const std::string status = r.status >= 200 && r.status < 300  ? "ok"
                                   : r.status == 401 || r.status == 403 ? "denied"
                                                                        : "error";
        Outcome o = Outcome::ok();
        o.answer = reply_message(c.message.address, status, json{{"http", r.status}, {"body", r.body}});
        return o;
    };
}

} // namespace liveplay::plugins::osc
