// ============================================================================
// server_config_test.cpp - liveplay.json's `osc` object (OSC WP4).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed. ServerConfig's one structured setting must keep the
// rules the flat keys keep, one level down:
//   * every member has a range or a vocabulary, and its default passes it;
//   * a bad member is dropped and named by its path, and the good ones land;
//   * a list is refused whole, naming the entry and member that failed;
//   * addresses are parsed strictly and stored in one canonical spelling;
//   * a PATCH merges member by member, null puts a member back to its
//     default, and nothing nobody chose is written;
//   * the lock refuses it like any other key.
// The flat keys' own messages are checked too, since their validator moved.
// ============================================================================
#include "liveplay/core/server_config.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using liveplay::core::ServerConfig;
using json = nlohmann::json;

static int failures = 0;
static void check(const std::string& what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(),
                detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static std::string joined(const std::vector<std::string>& v) {
    std::string s;
    for (const auto& e : v) s += (s.empty() ? "" : " | ") + e;
    return s.empty() ? "(none)" : s;
}

// validate("osc", {<member>: v}): what was kept, and what was dropped.
struct Outcome {
    json kept;
    std::vector<std::string> dropped;
    bool has(const std::string& member) const { return kept.contains(member); }
    bool dropped_with(const std::string& prefix, const std::string& part = {}) const {
        for (const auto& d : dropped)
            if (d.rfind(prefix + " (", 0) == 0 && d.find(part) != std::string::npos) return true;
        return false;
    }
};
static Outcome osc(const json& members) {
    Outcome o;
    std::string why;
    const auto v = ServerConfig::validate("osc", members, why, &o.dropped);
    o.kept = v ? *v : json(nullptr);
    return o;
}
static Outcome member(const std::string& key, const json& value) { return osc(json{{key, value}}); }

// One allow-list entry's CIDR: what it is stored as, or "" when refused (and why).
static std::string cidr(const std::string& text, std::string* why = nullptr) {
    const auto o = member("allow", json::array({{{"cidr", text}, {"role", "read"}}}));
    if (!o.has("allow")) {
        if (why) *why = joined(o.dropped);
        return {};
    }
    return o.kept["allow"][0]["cidr"].get<std::string>();
}

static json destination(json extra = json::object()) {
    json d{{"name", "FOH iPad"}, {"host", "192.168.1.40"}, {"port", 9000}};
    for (auto& [k, v] : extra.items()) d[k] = v;
    return d;
}
static Outcome destinations(const json& list) { return member("destinations", list); }

int main() {
    // ---- The schema --------------------------------------------------------
    const auto* f = ServerConfig::find("osc");
    check("osc is in the schema", f != nullptr);
    if (!f) return 1;
    check("...as an object", f->kind == ServerConfig::Kind::Object,
          std::string{ServerConfig::kind_name(f->kind)});
    check("...that applies live", f->applies == ServerConfig::Applies::Live);
    check("...and is not one of the two policy keys", !f->policy);
    check("the flat keys still apply on restart",
          ServerConfig::find("port")->applies == ServerConfig::Applies::Restart &&
          ServerConfig::find("meterHz")->applies == ServerConfig::Applies::Restart);

    const json members = ServerConfig::describe_members(*f);
    std::vector<std::string> names;
    for (const auto& m : members) names.push_back(m["key"].get<std::string>());
    check("its members are the guide's §7, in order",
          names == std::vector<std::string>{"enabled", "port", "bind", "udp", "tcp", "allow",
                                            "leaseSeconds", "maxClients", "maxPatternsPerClient",
                                            "clientBytesPerSecond", "destinations"},
          joined(names));
    const auto described = [&](const json& list, const std::string& key) {
        for (const auto& m : list) if (m["key"] == key) return m;
        return json(nullptr);
    };
    const json port_d = described(members, "port");
    check("a member is described with its type, range and default",
          port_d["type"] == "int" && port_d["min"] == 1 && port_d["max"] == 65535 &&
          port_d["default"] == 4482 && port_d["help"].is_string(), port_d.dump());
    const json allow_d = described(members, "allow");
    const json cidr_d  = described(allow_d["members"], "cidr");
    const json role_d  = described(allow_d["members"], "role");
    check("a list is described with its entries' members",
          allow_d["type"] == "list" && allow_d["max"] == 256 && allow_d["default"] == json::array() &&
          cidr_d["type"] == "cidr" && cidr_d["required"] == true && cidr_d["unique"] == true,
          allow_d.dump());
    check("a choice lists its words", role_d["choices"] == json::array({"control", "read"}) &&
          role_d["required"] == true, role_d.dump());
    const json dest_d = described(members, "destinations");
    check("a destination's name is unique and at most 64 characters",
          described(dest_d["members"], "name")["unique"] == true &&
          described(dest_d["members"], "name")["max"] == 64);
    check("a destination's patterns default to //",
          described(dest_d["members"], "patterns")["default"] == json::array({"//"}));
    check("a flat key has no members", ServerConfig::describe_members(*ServerConfig::find("port")).empty());

    // Every default must pass its own member's check: a default the validator
    // refuses would be a setting nobody can store and nobody can clear.
    {
        const json defaults = ServerConfig::effective("osc", nullptr);
        const auto o = osc(defaults);
        check("every default passes its own member's check", o.dropped.empty() && o.kept == defaults,
              joined(o.dropped));
        const json dest_defaults = ServerConfig::effective(
            "osc", json{{"destinations", json::array({destination()})}})["destinations"][0];
        const auto od = destinations(json::array({dest_defaults}));
        check("...and so does every destination default", od.dropped.empty(), joined(od.dropped));
    }

    // ---- effective() ---------------------------------------------------------
    {
        const json e = ServerConfig::effective("osc", nullptr);
        check("with nothing stored, every member has its default",
              e == json{{"enabled", false}, {"port", 4482}, {"bind", ""}, {"udp", true},
                        {"tcp", true}, {"allow", json::array()}, {"leaseSeconds", 30},
                        {"maxClients", 32}, {"maxPatternsPerClient", 256},
                        {"clientBytesPerSecond", 262144}, {"destinations", json::array()}},
              e.dump());
        const json s = ServerConfig::effective(
            "osc", json{{"port", 9000}, {"destinations", json::array({destination()})}});
        check("a stored member is in force", s["port"] == 9000 && s["enabled"] == false);
        check("a stored destination gets its members' defaults",
              s["destinations"][0] == json{{"name", "FOH iPad"}, {"host", "192.168.1.40"},
                                           {"port", 9000}, {"enabled", true},
                                           {"patterns", json::array({"//"})}, {"timeHz", 4},
                                           {"meterHz", 10}, {"booleans", "int"}, {"bundles", false}},
              s["destinations"][0].dump());
        const json bad = ServerConfig::effective("osc", json{{"port", 0}, {"udp", false}});
        check("a bad stored member (a hand-edited file) gives way to its default",
              bad["port"] == 4482 && bad["udp"] == false, bad.dump());
        check("a stored value that is not an object gives the defaults",
              ServerConfig::effective("osc", 5) == ServerConfig::effective("osc", nullptr));
        check("a flat key's stored value is returned as it is",
              ServerConfig::effective("port", 5000) == 5000);
    }

    // ---- Members, one by one ---------------------------------------------------
    {
        std::string why;
        check("osc must be an object", !ServerConfig::validate("osc", 5, why) &&
              why.find("object") != std::string::npos, why);
    }
    check("a port in range is kept", member("port", 4483).kept == json{{"port", 4483}});
    check("port 0 is dropped with the field and the range named",
          member("port", 0).dropped_with("osc.port", "= 0 is outside the supported range [1, 65535]"),
          joined(member("port", 0).dropped));
    check("port 65536 is dropped", member("port", 65536).dropped_with("osc.port"));
    check("a fractional port is dropped", member("port", 4482.5).dropped_with("osc.port", "whole number"));
    check("a port as text is dropped", member("port", "4482").dropped_with("osc.port"));
    check("leaseSeconds below 5 is dropped", member("leaseSeconds", 4).dropped_with("osc.leaseSeconds", "[5, 600]"));
    check("leaseSeconds above 600 is dropped", member("leaseSeconds", 601).dropped_with("osc.leaseSeconds"));
    check("maxClients 0 and 257 are dropped",
          member("maxClients", 0).dropped_with("osc.maxClients") &&
          member("maxClients", 257).dropped_with("osc.maxClients"));
    check("maxPatternsPerClient 4097 is dropped", member("maxPatternsPerClient", 4097).dropped_with("osc.maxPatternsPerClient"));
    check("a byte budget under 16 KiB/s is dropped",
          member("clientBytesPerSecond", 16383).dropped_with("osc.clientBytesPerSecond"));
    check("enabled must be true or false", member("enabled", "yes").dropped_with("osc.enabled", "true or false"));
    check("udp and tcp take booleans",
          member("udp", false).kept == json{{"udp", false}} && member("tcp", 1).dropped_with("osc.tcp"));
    {
        const auto o = osc(json{{"enabled", true}, {"nope", 1}, {"port", 0}});
        check("an unknown member is dropped and named, the good ones kept",
              o.dropped_with("osc.nope", "not a known setting") && o.dropped_with("osc.port") &&
              o.kept == json{{"enabled", true}}, joined(o.dropped) + " kept " + o.kept.dump());
        const auto n = osc(json{{"enabled", nullptr}, {"port", 4500}});
        check("a null member is skipped, not dropped", n.dropped.empty() && n.kept == json{{"port", 4500}});
    }

    // ---- bind: an address of this machine, or "" ------------------------------
    check("bind \"\" is the server's own address", member("bind", "").kept == json{{"bind", ""}});
    check("bind 0.0.0.0 is kept", member("bind", "0.0.0.0").kept == json{{"bind", "0.0.0.0"}});
    check("bind :: is kept", member("bind", "::").kept == json{{"bind", "::"}});
    check("an IPv6 bind is stored in its canonical form",
          member("bind", "2001:DB8:0:0:0:0:0:1").kept == json{{"bind", "2001:db8::1"}},
          member("bind", "2001:DB8:0:0:0:0:0:1").kept.dump());
    check("bind 192.168.1.300 is dropped", member("bind", "192.168.1.300").dropped_with("osc.bind"));
    check("bind takes no host name", member("bind", "localhost").dropped_with("osc.bind", "not an IPv4 or IPv6"));
    check("bind takes no zone", member("bind", "fe80::1%3").dropped_with("osc.bind"));
    check("bind takes no leading zeros (octal to some parsers)",
          member("bind", "010.0.0.1").dropped_with("osc.bind"));

    // ---- CIDRs ------------------------------------------------------------------
    check("a network is kept as written", cidr("192.168.1.0/24") == "192.168.1.0/24");
    check("a lone IPv4 address is one host", cidr("10.0.0.20") == "10.0.0.20/32", cidr("10.0.0.20"));
    check("0.0.0.0/0 (everyone) is a network like any other", cidr("0.0.0.0/0") == "0.0.0.0/0");
    check("an IPv6 network is canonical", cidr("FD00:0:0:0::/16") == "fd00::/16", cidr("FD00:0:0:0::/16"));
    check("a lone IPv6 address is one host", cidr("::1") == "::1/128", cidr("::1"));
    check("an IPv4-mapped address keeps its dotted form",
          cidr("::FFFF:192.168.1.1") == "::ffff:192.168.1.1/128", cidr("::FFFF:192.168.1.1"));
    check("RFC 5952: the longest zero run is the one compressed",
          cidr("2001:db8:0:0:1:0:0:0/128") == "2001:db8:0:0:1::/128", cidr("2001:db8:0:0:1:0:0:0/128"));
    check("RFC 5952: a single zero group is not compressed",
          cidr("2001:db8:0:1:1:1:1:1") == "2001:db8:0:1:1:1:1:1/128", cidr("2001:db8:0:1:1:1:1:1"));
    {
        std::string why;
        check("host bits past the prefix are refused", cidr("192.168.1.5/24", &why).empty(), why);
        check("...naming the network that was probably meant",
              why.find("192.168.1.0/24") != std::string::npos, why);
        why.clear();
        check("...for IPv6 too", cidr("fd00::1/8", &why).empty() &&
              why.find("fd00::/8") != std::string::npos, why);
    }
    for (const char* bad : {"10.0.0.0/33", "::/129", "10.0.0.0/", "10.0.0.0/08", "10.0.0.0/-1",
                            "010.0.0.0/8", "1.2.3", "1.2.3.4.5", "1.2.3.256", "1:2:3:4:5:6:7:8:9",
                            "1::2::3", ":::", "12345::", "g::", ":1::", "1::2:", "fe80::1%eth0",
                            "", "everyone", "10.0.0.0 /8"}) {
        check(std::string{"a CIDR of '"} + bad + "' is refused", cidr(bad).empty());
    }

    // ---- The allow-list ----------------------------------------------------------
    {
        const json two = json::array({{{"cidr", "192.168.1.0/24"}, {"role", "control"}},
                                      {{"cidr", "10.0.0.20"}, {"role", "read"}}});
        check("an allow-list is kept, canonical",
              member("allow", two).kept["allow"] ==
                  json::array({{{"cidr", "192.168.1.0/24"}, {"role", "control"}},
                               {{"cidr", "10.0.0.20/32"}, {"role", "read"}}}),
              member("allow", two).kept.dump());
        check("an empty allow-list is a value (this computer only)",
              member("allow", json::array()).kept == json{{"allow", json::array()}});
        const auto dup = member("allow", json::array({{{"cidr", "10.0.0.20/32"}, {"role", "read"}},
                                                     {{"cidr", "10.0.0.20"}, {"role", "control"}}}));
        check("the same network twice is refused (which role would win?)",
              !dup.has("allow") && dup.dropped_with("osc.allow[1].cidr", "already used by osc.allow[0]"),
              joined(dup.dropped));
        const auto role = member("allow", json::array({{{"cidr", "10.0.0.0/8"}}}));
        check("an entry without a role is refused: there is no safe default",
              role.dropped_with("osc.allow[0].role", "is required"), joined(role.dropped));
        const auto admin = member("allow", json::array({{{"cidr", "10.0.0.0/8"}, {"role", "admin"}}}));
        check("a role outside the vocabulary is refused, naming it",
              admin.dropped_with("osc.allow[0].role", "is not one of: control, read"), joined(admin.dropped));
        const auto bad2 = member("allow", json::array({{{"cidr", "10.0.0.0/8"}, {"role", "read"}},
                                                      {{"cidr", "10.0.0.300"}, {"role", "read"}}}));
        check("one bad entry refuses the whole list, naming the entry",
              !bad2.has("allow") && bad2.dropped_with("osc.allow[1].cidr"), joined(bad2.dropped));
        check("an entry must be an object", member("allow", json::array({"10.0.0.0/8"})).dropped_with("osc.allow[0]", "object"));
        check("the list must be a list", member("allow", "10.0.0.0/8").dropped_with("osc.allow", "must be a list"));
        json many = json::array();
        for (int i = 0; i < 257; ++i)
            many.push_back({{"cidr", "10." + std::to_string(i / 256) + "." + std::to_string(i % 256) + ".0/24"},
                            {"role", "read"}});
        check("257 entries are refused", member("allow", many).dropped_with("osc.allow", "has 257 entries"),
              joined(member("allow", many).dropped));
        many.erase(many.end() - 1);
        check("256 are kept", member("allow", many).has("allow"));
        const auto extra = member("allow", json::array({{{"cidr", "10.0.0.0/8"}, {"role", "read"},
                                                        {"comment", "the band"}}}));
        check("an unknown member of an entry is left out and named, the entry kept",
              extra.has("allow") && !extra.kept["allow"][0].contains("comment") &&
              extra.dropped_with("osc.allow[0].comment", "not a known setting"),
              joined(extra.dropped));
    }

    // ---- Destinations --------------------------------------------------------------
    {
        const auto ok = destinations(json::array({destination()}));
        check("a destination with just name, host and port is kept, sparse",
              ok.kept["destinations"] == json::array({destination()}), ok.kept.dump());
        const auto same = destinations(json::array({destination(), destination({{"name", "foh ipad"}})}));
        check("two destinations may not share a name, case aside",
              !same.has("destinations") &&
              same.dropped_with("osc.destinations[1].name", "'foh ipad' is already used by osc.destinations[0]"),
              joined(same.dropped));
        const auto req = destinations(json::array({json{{"name", "x"}, {"host", "10.0.0.1"}}}));
        check("a destination needs a port", req.dropped_with("osc.destinations[0].port", "is required"),
              joined(req.dropped));
        check("a name may not be empty", destinations(json::array({destination({{"name", ""}})}))
                                             .dropped_with("osc.destinations[0].name", "empty"));
        check("a name may not start with a space", destinations(json::array({destination({{"name", " FOH"}})}))
                                                       .dropped_with("osc.destinations[0].name", "space"));
        check("a name may not hold a control character",
              destinations(json::array({destination({{"name", "a\tb"}})})).dropped_with("osc.destinations[0].name", "control"));
        check("a name of 65 characters is refused",
              destinations(json::array({destination({{"name", std::string(65, 'x')}})}))
                  .dropped_with("osc.destinations[0].name", "65 characters"));
        std::string accents;
        for (int i = 0; i < 64; ++i) accents += "\xC3\xA9";   // é: 128 bytes, 64 characters
        check("64 accented characters are 64, not 128",
              destinations(json::array({destination({{"name", accents}})})).has("destinations"));

        const auto host = [&](const json& h) { return destinations(json::array({destination({{"host", h}})})); };
        check("a host name is kept", host("foh-ipad.local").has("destinations"));
        check("an IPv6 host is canonical",
              host("FD00::0040").kept["destinations"][0]["host"] == "fd00::40",
              host("FD00::0040").kept.dump());
        check("a subnet broadcast address is a host like any other", host("192.168.1.255").has("destinations"));
        check("192.168.1.300 is a typo, not a host name",
              host("192.168.1.300").dropped_with("osc.destinations[0].host", "not an IPv4 address"),
              joined(host("192.168.1.300").dropped));
        for (const char* bad : {"", "-foh.local", "foh-.local", "a..b", "foh_ipad", "foh.local.", "fd00::g"})
            check(std::string{"a host of '"} + bad + "' is refused", !host(bad).has("destinations"));
        check("a host name past 253 characters is refused", !host(std::string(254, 'a')).has("destinations"));

        const auto pat = [&](const json& p) { return destinations(json::array({destination({{"patterns", p}})})); };
        check("a pattern list is kept", pat(json::array({"/liveplay/cue/*/name", "//"})).has("destinations"));
        check("no patterns at all is refused", pat(json::array()).dropped_with("osc.destinations[0].patterns", "has 0 patterns"),
              joined(pat(json::array()).dropped));
        check("a pattern without its leading '/' is refused, naming it",
              pat(json::array({"//", "liveplay"})).dropped_with("osc.destinations[0].patterns[1]", "not an OSC address pattern"),
              joined(pat(json::array({"//", "liveplay"})).dropped));
        check("an unclosed '[' is refused", !pat(json::array({"/liveplay/[ab"})).has("destinations"));
        check("a pattern must be text", !pat(json::array({5})).has("destinations"));
        json sixty_five = json::array();
        for (int i = 0; i < 65; ++i) sixty_five.push_back("//");
        check("65 patterns are refused", !pat(sixty_five).has("destinations"));

        const auto opt = [&](const char* k, const json& v) { return destinations(json::array({destination({{k, v}})})); };
        check("timeHz 0 and 121 are refused, 120 kept",
              !opt("timeHz", 0).has("destinations") && !opt("timeHz", 121).has("destinations") &&
              opt("timeHz", 120).has("destinations"));
        check("meterHz 0 is refused, naming it", opt("meterHz", 0).dropped_with("osc.destinations[0].meterHz"));
        check("booleans: int and tf are the words",
              opt("booleans", "tf").has("destinations") &&
              opt("booleans", "bool").dropped_with("osc.destinations[0].booleans", "int, tf"));
        check("bundles takes a boolean", !opt("bundles", "no").has("destinations"));
        check("enabled takes a boolean", opt("enabled", false).has("destinations"));
    }

    // ---- The flat keys, whose validator moved ---------------------------------------
    {
        std::string why;
        check("a flat port of 4482.5 is still 'must be a whole number'",
              !ServerConfig::validate("port", 4482.5, why) && why == "must be a whole number", why);
        check("meterHz 9999 still names the range",
              !ServerConfig::validate("meterHz", 9999, why) &&
              why == "= 9999 is outside the supported range [1, 120]", why);
        check("an empty corsOrigin still says to send null",
              !ServerConfig::validate("corsOrigin", "", why) && why.find("send null") != std::string::npos, why);
        check("fsRoots of junk still names no usable path",
              !ServerConfig::validate("fsRoots", json::array({""}), why) && why == "named no usable path", why);
        check("a long corsOrigin is still accepted up to 4096",
              ServerConfig::validate("corsOrigin", std::string(4096, 'a'), why).has_value());
        check("an unknown key is still not a known setting",
              !ServerConfig::validate("nope", 1, why) && why == "not a known setting", why);
    }

    // ---- patch(): merged member by member, sparse, locked ----------------------------
    std::mt19937_64 rng{std::random_device{}()};
    const fs::path dir = fs::temp_directory_path() / ("liveplay-server-config-test-" + std::to_string(rng()));
    fs::create_directories(dir);
    {
        ServerConfig cfg;
        cfg.set_path(dir / "liveplay.json");
        json file;
        std::vector<std::string> dropped, written;
        const auto run = [&](const json& p) {
            dropped.clear();
            written.clear();
            return cfg.patch(p, &file, &dropped, &written);
        };
        const auto stored = [&] { return cfg.read().value("osc", json(nullptr)); };

        check("a patch of one member succeeds", run(json{{"osc", {{"enabled", true}}}}) == ServerConfig::Result::Ok);
        check("...stores only that member", stored() == json{{"enabled", true}}, stored().dump());
        check("...and says osc was written", written == std::vector<std::string>{"osc"}, joined(written));

        run(json{{"osc", {{"port", 9000}}}});
        check("a second patch merges into the first", stored() == json{{"enabled", true}, {"port", 9000}},
              stored().dump());

        run(json{{"osc", {{"port", 0}, {"udp", false}}}});
        check("a bad member leaves the stored one, the good one lands",
              stored() == json{{"enabled", true}, {"port", 9000}, {"udp", false}}, stored().dump());
        check("...and the bad one is named with its path",
              dropped.size() == 1 && dropped[0].rfind("osc.port (= 0 is outside", 0) == 0, joined(dropped));

        run(json{{"osc", {{"enabled", nullptr}}}});
        check("a null member goes back to its default (unstored)",
              stored() == json{{"port", 9000}, {"udp", false}}, stored().dump());

        run(json{{"osc", {{"allow", json::array({{{"cidr", "10.0.0.0/8"}, {"role", "read"}}})}}}});
        run(json{{"osc", {{"allow", json::array({{{"cidr", "10.0.0.1/8"}, {"role", "read"}}})}}}});
        check("a refused list leaves the stored list whole",
              stored()["allow"] == json::array({{{"cidr", "10.0.0.0/8"}, {"role", "read"}}}), stored().dump());
        check("...and says which entry", !dropped.empty() && dropped[0].rfind("osc.allow[0].cidr (", 0) == 0,
              joined(dropped));

        run(json{{"osc", {{"destinations", json::array({destination()})}}}});
        check("a destination is stored as given, not padded with defaults",
              stored()["destinations"] == json::array({destination()}), stored().dump());

        run(json{{"osc", {{"nope", 1}}}});
        check("an unknown member is named and not stored",
              dropped.size() == 1 && dropped[0] == "osc.nope (not a known setting)" && !stored().contains("nope"),
              joined(dropped));

        run(json{{"osc", 5}});
        check("osc that is not an object is dropped, and nothing is written",
              dropped.size() == 1 && dropped[0].rfind("osc (must be an object", 0) == 0 && written.empty(),
              joined(dropped) + " / written " + joined(written));

        run(json{{"osc", nullptr}});
        check("osc: null clears the whole object", !cfg.read().contains("osc") &&
              written == std::vector<std::string>{"osc"}, cfg.read().dump());

        run(json{{"osc", {{"port", nullptr}}}});
        check("nulling a member of nothing stores nothing (sparse)", !cfg.read().contains("osc"), cfg.read().dump());
        run(json{{"osc", {{"nope", 1}}}});
        check("an object of unknown members stores nothing either", !cfg.read().contains("osc"),
              cfg.read().dump());

        run(json{{"meterHz", 15}, {"osc", {{"maxClients", 8}}}});
        check("flat keys and osc patch side by side",
              cfg.read()["meterHz"] == 15 && stored() == json{{"maxClients", 8}} && written.size() == 2,
              cfg.read().dump());
        run(json{{"meterHz", 9999}});
        check("a dropped flat key is not written", written.empty() && cfg.read()["meterHz"] == 15,
              joined(written));

        cfg.set_locked(true);
        const std::string before = cfg.read().dump();
        check("locked, an osc patch is refused", run(json{{"osc", {{"enabled", true}}}}) == ServerConfig::Result::Locked);
        check("...and the file is untouched", cfg.read().dump() == before, cfg.read().dump());
        cfg.set_locked(false);
    }
    std::error_code ec;
    fs::remove_all(dir, ec);

    std::printf("\n%s (%d failure%s)\n", failures == 0 ? "ALL PASS" : "FAILURES", failures,
                failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
