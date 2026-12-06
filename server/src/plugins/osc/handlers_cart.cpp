// =============================================================================
// plugins/osc/handlers_cart.cpp — the cart wall: play, stop, bind, clear
// -----------------------------------------------------------------------------
// A cart is /liveplay/cart/<p>.<c>/…, /liveplay/cart/page/<p>/<c>/… (1-based,
// as the wall shows them) or /liveplay/cart/slot/<slot>/… (the API's raw slot)
// (D-24). Play and stop go to the API's cart routes, which take the same two
// forms, so a literal address needs no read of the show. The cue verbs carts
// also take are handlers_cue.cpp's.
// =============================================================================
#include "handlers.hpp"

#include <algorithm>
#include <charconv>
#include <format>

namespace liveplay::plugins::osc {

namespace {

using json = nlohmann::json;

std::optional<int> whole(std::string_view s) {
    if (s.empty() || !std::all_of(s.begin(), s.end(), [](char ch) { return ch >= '0' && ch <= '9'; }))
        return std::nullopt;
    int v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

// The API's cart route for a target, without its verb:
// /api/transport/cart/<page>/<cart> (zero-based) or /api/transport/cart/<slot>.
std::optional<std::string> cart_route(const Call& c, std::string& why) {
    const Target& t = c.target;
    if (t.slot) return std::format("/api/transport/cart/{}", *t.slot);
    if (const auto s = t.value("<slot>"); !s.empty()) {
        const auto v = whole(s);
        if (!v) {
            why = std::format("there is no cart slot {}", s);
            return std::nullopt;
        }
        return std::format("/api/transport/cart/{}", *v);
    }
    std::string p = t.value("<p>"), n = t.value("<c>");
    if (const auto pc = t.value("<p.c>"); !pc.empty()) {
        const auto dot = pc.find('.');
        p = pc.substr(0, dot);
        n = dot == std::string::npos ? std::string{} : pc.substr(dot + 1);
    }
    const auto pv = whole(p), nv = whole(n);
    if (!pv || !nv || *pv < 1 || *nv < 1) {
        why = std::format("there is no cart {}.{}", p, n);
        return std::nullopt;
    }
    return std::format("/api/transport/cart/{}/{}", *pv - 1, *nv - 1);
}

// The cue a bind names: a cue number or shortcut word as the playlist reads
// it, or a uuid the show has.
std::optional<std::string> bind_cue(const Call& c, std::string& why) {
    const std::string& v = c.args.text;
    if (v.empty()) {
        why = "bind takes the cue to put on the cart: its number, selected, next, current or its uuid";
        return std::nullopt;
    }
    if (c.map.accepts("<cue>", v)) return c.show.cue_uuid(v, why);
    const auto* list = c.show.cues(why);
    if (!list) return std::nullopt;
    if (std::none_of(list->begin(), list->end(), [&](const CueInfo& ci) { return ci.uuid == v; })) {
        why = std::format("there is no cue {}", v);
        return std::nullopt;
    }
    return v;
}

Outcome stop(const Call& c, bool cut) {
    std::string why;
    // The cart routes stop with the cue's own fade. A fade named here, or a
    // cut, is the cue's stop route with that fade.
    if (!cut && !c.args.param("fade")) {
        const auto route = cart_route(c, why);
        if (!route) return Outcome::error(why);
        const json body = json::object();
        return from_api(c.api.request("POST", *route + "/stop", &body));
    }
    const auto body = fade_body(c.args, cut, why);
    if (!body) return Outcome::error(why);
    const auto uuid = cue_of(c, why);
    if (!uuid) return Outcome::error(why);
    if (!path_safe(*uuid))
        return Outcome::error(std::format("cue {} has a character LivePlay can't send in a request path", *uuid));
    return from_api(c.api.request("POST", std::format("/api/project/items/{}/stop", *uuid), &*body));
}

} // namespace

void add_cart_handlers(HandlerTable& t) {
    // A play may wait for a cue still decoding.
    t["cart.play"] = [](const Call& c) {
        std::string why;
        const auto route = cart_route(c, why);
        if (!route) return Outcome::error(why);
        const json body = json::object();
        return from_api(c.api.request("POST", *route + "/play", &body, kSlowCall));
    };

    t["cart.stop"]     = [](const Call& c) { return stop(c, false); };
    t["cart.stop_cut"] = [](const Call& c) { return stop(c, true); };

    t["cart.bind"] = [](const Call& c) {
        std::string why;
        const auto slot = c.show.cart_slot(c.target, why);
        if (!slot) return Outcome::error(why);
        const auto uuid = bind_cue(c, why);
        if (!uuid) return Outcome::error(why);
        const json body{{"slot", *slot}, {"itemUuid", *uuid}};
        return from_api(c.api.request("POST", "/api/project/cart", &body));
    };

    t["cart.clear"] = [](const Call& c) {
        std::string why;
        const auto slot = c.show.cart_slot(c.target, why);
        if (!slot) return Outcome::error(why);
        return from_api(c.api.request("DELETE", std::format("/api/project/cart/{}", *slot)));
    };
}

} // namespace liveplay::plugins::osc
