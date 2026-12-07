#pragma once
// =============================================================================
// plugins/osc/address_map.hpp — LivePlay's OSC addresses, as the server reads them
// -----------------------------------------------------------------------------
// docs-site/public/api/osc.json is the one description of the OSC address space
// (docs/osc/OSC_DEV_GUIDE.md §5): the docs site serves it, check-osc-map.mjs
// holds it to the API catalog, and the server embeds it at build time and
// dispatches from it. So what a client may send, the handler that answers it
// and the API routes it stands for can't drift apart: the plugin refuses to
// start when a handler the map names isn't built, or one that is built isn't
// named (handlers.hpp).
//
// This file parses the map, expands its mirrored forms (/liveplay/cue_id/<uuid>/…
// beside /liveplay/cue/<cue>/…), finds the entry a literal address names, and
// says which entries a pattern could reach. Which concrete addresses exist
// right now (cue numbers, carts, buses) is the show's business (space.hpp).
// =============================================================================
#include <nlohmann/json.hpp>

#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace liveplay::plugins::osc {

enum class Kind { leaf, trigger, value, query, session, tunnel, out };
std::string_view kind_name(Kind k);

// Triggers and value addresses act; everything else reads, or is the session.
inline bool is_command(Kind k) { return k == Kind::trigger || k == Kind::value; }

// One part of an address template: literal text, or a placeholder ("<cue>").
struct Part {
    bool        placeholder = false;
    std::string text;
};

// One address of the map, after its mirrored forms are expanded.
struct Address {
    std::string address;     // "/liveplay/cue_id/<uuid>/play"
    std::string canonical;   // the entry it comes from: "/liveplay/cue/<cue>/play"
    std::vector<Part> parts; // "liveplay", "cue_id", "<uuid>", "play"
    Kind        kind = Kind::leaf;
    std::string handler;     // "cue.play"
    std::string args;        // value, session, tunnel, out: the type-tag signature ("f", "ss[s]")
    std::vector<std::pair<std::string, std::string>> params;   // keyed: name, "float" | "string"
    bool        single   = false;   // D-12: a pattern naming more than one target is refused
    bool        writable = false;   // leaves
    std::vector<std::string> covers;
    nlohmann::json entry;    // the entry as osc.json has it, for what later work needs

    // The last literal part: "play", "toggle". For messages.
    const std::string& verb() const;
    // Whether a placeholder appears in it.
    bool has(std::string_view placeholder) const;
};

// A show setting /liveplay/project/setting/<key> reaches: osc.json's settings
// table, which check-osc-map.mjs holds to the server's settings_registry().
struct Setting {
    std::string              key;
    std::string              type;       // bool enum int string object
    std::vector<std::string> values;     // enum
    bool                     nullable = false;
    bool                     writable = true;
};

// An HTTP key of the catalog, "GET /api/buses/<string>", for the tunnel.
struct Route {
    std::string key;
    std::string method;                 // "GET"
    std::vector<std::string> parts;     // "api", "buses", "<string>"; <string> <int> <path> are Crow's
    std::string status;                 // curated tunnel excluded internal deferred
    std::string reason;
    bool        acts = false;           // a trigger or value address covers it: it changes something
};

class AddressMap {
public:
    // Throws std::runtime_error saying what is wrong.
    static AddressMap parse(std::string_view json_text);
    // The map this build embeds (CMakeLists.txt generates it from osc.json),
    // parsed on first use. Throws as parse() does.
    static const AddressMap& embedded();

    struct Match {
        const Address* address = nullptr;
        std::vector<std::pair<std::string, std::string>> bound;   // "<cue>" → "2.35"
        // The part a placeholder stood for; "" when it doesn't appear.
        std::string value(std::string_view placeholder) const;
    };
    // The entry a literal address (no pattern syntax) names, or nullopt. The
    // map's check guarantees at most one entry matches any concrete address.
    std::optional<Match> find(std::string_view osc_address) const;

    // Whether `pattern` could match some concrete form of `a`: its literal
    // parts are tested, and a placeholder taken to match any one part. What
    // concrete addresses exist is for the show to say; this only narrows the
    // entries to ask about. Patterns follow liveplay/osc/pattern.hpp,
    // "//" included.
    static bool could_match(std::string_view pattern, const Address& a);

    // Whether one address part is a value the placeholder accepts.
    bool accepts(std::string_view placeholder, std::string_view part) const;

    const std::vector<Address>& addresses() const { return addresses_; }
    const std::vector<Route>&   routes() const { return routes_; }
    // The show settings, by key.
    const std::vector<Setting>& settings() const { return settings_; }
    const Setting*              setting(std::string_view key) const;
    // Every handler the map names, sorted, each once.
    std::vector<std::string> handlers() const;

private:
    struct Placeholder {
        std::string name;
        std::regex  re;
        bool        rest = false;   // spans the parts that are left (the last part only)
    };
    const Placeholder* placeholder(std::string_view name) const;
    bool matches(const Address& a, const std::vector<std::string_view>& parts, Match* out) const;

    std::vector<Placeholder> placeholders_;
    std::vector<Address>     addresses_;
    std::vector<Route>       routes_;
    std::vector<Setting>     settings_;
};

// An address split at '/', without its leading one. False for one that doesn't
// start with '/' or has an empty part.
bool split_address(std::string_view address, std::vector<std::string_view>& parts);

} // namespace liveplay::plugins::osc
