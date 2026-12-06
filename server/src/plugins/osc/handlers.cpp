// =============================================================================
// plugins/osc/handlers.cpp — see handlers.hpp
// =============================================================================
#include "handlers.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <set>

namespace liveplay::plugins::osc {

namespace {

// The API's own words for a refusal: REST answers {"error": …}, a WebSocket
// command {"type": "error", "message": …}.
std::string api_words(const ApiResponse& r) {
    if (r.body.is_object())
        for (const char* key : {"error", "message"})
            if (const auto it = r.body.find(key); it != r.body.end() && it->is_string() && !it->get<std::string>().empty())
                return it->get<std::string>();
    return {};
}

} // namespace

Outcome Outcome::ok(nlohmann::json data) {
    Outcome o;
    o.data = std::move(data);
    return o;
}

Outcome Outcome::error(std::string message, int http) {
    Outcome o;
    o.status  = Status::error;
    o.message = std::move(message);
    o.http    = http;
    return o;
}

Outcome Outcome::denied(std::string message) {
    Outcome o;
    o.status  = Status::denied;
    o.message = std::move(message);
    return o;
}

Outcome from_api(const ApiResponse& r) {
    if (r.status >= 200 && r.status < 300) return Outcome::ok(r.body);
    if (r.status == 0)
        // Never retried (it may have run): the operator decides.
        return Outcome::error("LivePlay didn't answer, so this may or may not have happened: " + r.error);
    std::string words = api_words(r);
    if (r.status == 401 || r.status == 403) {
        Outcome o = Outcome::denied(words.empty() ? std::format("LivePlay refused it (HTTP {})", r.status)
                                                  : std::move(words));
        o.http = r.status;
        return o;
    }
    return Outcome::error(words.empty() ? std::format("LivePlay answered HTTP {}", r.status) : std::move(words),
                          r.status);
}

std::string labelled(std::string_view label, std::string_view message) {
    if (label.empty() || message.starts_with(label)) return std::string{message};
    return std::format("{}: {}", label, message);
}

std::optional<nlohmann::json> fade_body(const Parsed& args, bool cut, std::string& why) {
    if (cut) return nlohmann::json{{"fade_ms", 0}};
    const Param* fade = args.param("fade");
    if (!fade) return nlohmann::json::object();
    if (fade->number < 0) {
        why = "fade is in seconds, 0 or more";
        return std::nullopt;
    }
    // Seconds to the API's whole milliseconds; a fade longer than an int
    // holds is as good as forever.
    const double ms = std::min(std::round(fade->number * 1000.0),
                               static_cast<double>(std::numeric_limits<std::int32_t>::max()));
    return nlohmann::json{{"fade_ms", static_cast<long long>(ms)}};
}

bool path_safe(std::string_view uuid) {
    if (uuid.empty()) return false;
    return std::all_of(uuid.begin(), uuid.end(), [](char c) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return true;
        // RFC 3986 pchar, less '%': unreserved, the sub-delims, ':' and '@'.
        return std::string_view{"-._~!$&'()+;=:@*,"}.find(c) != std::string_view::npos;
    });
}

std::optional<std::string> cue_of(const Call& c, std::string& why) {
    const Target& t = c.target;
    if (!t.item_uuid.empty()) return t.item_uuid;
    if (const auto u = t.value("<uuid>"); !u.empty()) return u;
    if (const auto n = t.value("<cue>"); !n.empty()) return c.show.cue_uuid(n, why);
    if (t.slot || !t.value("<slot>").empty() || !t.value("<p.c>").empty() || !t.value("<p>").empty()) {
        const auto slot = c.show.cart_slot(t, why);
        if (!slot) return std::nullopt;
        return c.show.cart_item(*slot, t.label, why);
    }
    why = "this address names no cue";
    return std::nullopt;
}

HandlerTable handler_table() {
    HandlerTable t;
    add_transport_handlers(t);
    add_cue_handlers(t);
    add_cart_handlers(t);
    add_master_handlers(t);
    add_bus_handlers(t);
    add_project_handlers(t);
    add_tunnel_handler(t);
    add_later_handlers(t);
    return t;
}

std::string handler_disagreement(const AddressMap& map, const HandlerTable& table,
                                 const std::vector<std::string_view>& own) {
    std::set<std::string, std::less<>> built;
    for (const auto& [name, fn] : table) built.insert(name);
    for (const auto name : own) built.insert(std::string{name});
    const auto named = map.handlers();
    std::string missing, unused;
    for (const auto& n : named)
        if (!built.contains(n)) missing += (missing.empty() ? "" : ", ") + n;
    for (const auto& n : built)
        if (!std::binary_search(named.begin(), named.end(), n)) unused += (unused.empty() ? "" : ", ") + n;
    std::string out;
    if (!missing.empty()) out = "osc.json names handlers this build lacks: " + missing;
    if (!unused.empty()) out += (out.empty() ? "" : "; ") + std::string{"this build has handlers osc.json doesn't name: "} + unused;
    return out;
}

} // namespace liveplay::plugins::osc
