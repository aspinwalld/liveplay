// server_config.cpp — see server_config.hpp.
#include "liveplay/core/server_config.hpp"

#include "liveplay/audio/types.hpp"
#include "liveplay/logger.hpp"
#include "liveplay/osc/pattern.hpp"
#include "liveplay/util/unicode_path.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <fstream>

#if !defined(_WIN32)
#  include <sys/stat.h>
#endif

namespace liveplay::core {

namespace fs = std::filesystem;

namespace {

using Field = ServerConfig::Field;
using Kind  = ServerConfig::Kind;

// "= 9999 is outside the supported range [1, 120]".
//
// The value and the range both belong in the reason, and S3's log lines are
// where that convention came from: an operator reading a console at load-in
// gets told what they typed AND what would have been accepted, which is the
// difference between a message they can act on and one they have to look up.
// The settings page shows the same string against the field.
std::string out_of_range(double v, double lo, double hi, bool whole) {
    const auto fmt = [whole](double d) {
        if (whole) return std::to_string(static_cast<long long>(d));
        std::string s = std::to_string(d);
        // Trim the trailing zeros std::to_string insists on, so a ceiling
        // reads as "-24.0" rather than "-24.000000".
        while (s.size() > 1 && s.back() == '0' && s[s.size() - 2] != '.') s.pop_back();
        return s;
    };
    return "= " + fmt(v) + " is outside the supported range [" +
           fmt(lo) + ", " + fmt(hi) + "]";
}

// A value quoted back in a reason, cut short so a 4 KB paste doesn't become
// a 4 KB log line.
std::string shown(std::string_view s) {
    if (s.size() <= 60) return "'" + std::string{s} + "'";
    std::size_t n = 57;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;   // not mid-character
    return "'" + std::string{s.substr(0, n)} + "...'";
}

bool all_digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// ---------------------------------------------------------------------------
// Addresses, for the OSC settings
// ---------------------------------------------------------------------------
// Parsed here rather than by the platform's inet_pton, whose answers differ
// ("010.0.0.1" is octal to some parsers and refused by others): a setting has
// to mean the same thing on every platform LivePlay ships on. So these are
// strict, and what is stored is the canonical text, which any parser the OSC
// plugin uses reads the same way.

using V4 = std::array<std::uint8_t, 4>;
using V6 = std::array<std::uint8_t, 16>;

// Four decimal parts, 0..255, with no leading zeros.
bool parse_ipv4(std::string_view s, V4& out) {
    std::size_t i = 0;
    for (std::size_t part = 0; part < 4; ++part) {
        if (part > 0) {
            if (i >= s.size() || s[i] != '.') return false;
            ++i;
        }
        const std::size_t start = i;
        unsigned v = 0;
        while (i < s.size() && i - start < 3 && s[i] >= '0' && s[i] <= '9')
            v = v * 10 + static_cast<unsigned>(s[i++] - '0');
        const std::size_t len = i - start;
        if (len == 0 || v > 255 || (len > 1 && s[start] == '0')) return false;
        out[part] = static_cast<std::uint8_t>(v);
    }
    return i == s.size();
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Groups of 1..4 hex digits separated by ':', "::" at most once for a run of
// zero groups, and a dotted IPv4 address allowed as the last 32 bits. No zone
// ("%eth0"): an allow-list entry or a bind address names no interface.
bool parse_ipv6(std::string_view s, V6& out) {
    constexpr auto npos = std::string_view::npos;
    if (s.size() < 2 || s.size() > 45) return false;
    const auto gap = s.find("::");
    if (gap != npos && s.find("::", gap + 1) != npos) return false;

    const auto groups = [](std::string_view part, bool v4_last, std::vector<std::uint16_t>& g) {
        if (part.empty()) return true;
        std::size_t pos = 0;
        for (;;) {
            const auto colon = part.find(':', pos);
            const auto tok   = part.substr(pos, colon == npos ? npos : colon - pos);
            if (colon == npos && v4_last && tok.find('.') != npos) {
                V4 v4{};
                if (!parse_ipv4(tok, v4)) return false;
                g.push_back(static_cast<std::uint16_t>(v4[0] << 8 | v4[1]));
                g.push_back(static_cast<std::uint16_t>(v4[2] << 8 | v4[3]));
                return true;
            }
            if (tok.empty() || tok.size() > 4) return false;
            unsigned v = 0;
            for (const char c : tok) {
                const int d = hex_digit(c);
                if (d < 0) return false;
                v = v * 16 + static_cast<unsigned>(d);
            }
            g.push_back(static_cast<std::uint16_t>(v));
            if (colon == npos) return true;
            pos = colon + 1;
        }
    };

    std::vector<std::uint16_t> head, tail;
    if (gap == npos) {
        if (!groups(s, true, head) || head.size() != 8) return false;
    } else {
        if (!groups(s.substr(0, gap), false, head) || !groups(s.substr(gap + 2), true, tail))
            return false;
        if (head.size() + tail.size() > 7) return false;
    }
    out.fill(0);
    for (std::size_t n = 0; n < head.size(); ++n) {
        out[2 * n]     = static_cast<std::uint8_t>(head[n] >> 8);
        out[2 * n + 1] = static_cast<std::uint8_t>(head[n] & 0xFF);
    }
    for (std::size_t n = 0; n < tail.size(); ++n) {
        const std::size_t at = 16 - 2 * (tail.size() - n);
        out[at]     = static_cast<std::uint8_t>(tail[n] >> 8);
        out[at + 1] = static_cast<std::uint8_t>(tail[n] & 0xFF);
    }
    return true;
}

std::string format_ipv4(const std::uint8_t* b) {
    return std::format("{}.{}.{}.{}", b[0], b[1], b[2], b[3]);
}

// RFC 5952: lowercase, no leading zeros, the longest run of two or more zero
// groups (the first, on a tie) written "::", and an IPv4-mapped address with
// its last 32 bits dotted.
std::string format_ipv6(const V6& a) {
    std::array<unsigned, 8> g{};
    for (std::size_t i = 0; i < 8; ++i) g[i] = static_cast<unsigned>(a[2 * i] << 8 | a[2 * i + 1]);
    if (g[0] == 0 && g[1] == 0 && g[2] == 0 && g[3] == 0 && g[4] == 0 && g[5] == 0xFFFF)
        return "::ffff:" + format_ipv4(a.data() + 12);

    std::size_t best = 8, best_len = 0;
    for (std::size_t i = 0; i < 8;) {
        if (g[i] != 0) { ++i; continue; }
        std::size_t j = i;
        while (j < 8 && g[j] == 0) ++j;
        if (j - i > best_len) { best = i; best_len = j - i; }
        i = j;
    }
    if (best_len < 2) best = 8;

    std::string out;
    for (std::size_t i = 0; i < 8; ++i) {
        if (i == best) {
            out += "::";
            i += best_len - 1;
            continue;
        }
        if (!out.empty() && out.back() != ':') out += ':';
        out += std::format("{:x}", g[i]);
    }
    return out;
}

// An IPv4 or IPv6 address in its canonical form, or nullopt.
std::optional<std::string> canonical_ip(std::string_view s) {
    if (V4 v4{}; parse_ipv4(s, v4)) return format_ipv4(v4.data());
    if (V6 v6{}; s.find(':') != std::string_view::npos && parse_ipv6(s, v6)) return format_ipv6(v6);
    return std::nullopt;
}

// "<address>/<prefix>", or an address alone (a /32 or /128). The address must
// be the network itself: 192.168.1.5/24 is refused, naming 192.168.1.0/24,
// because which of the two was meant is not something to guess at in an
// allow-list.
std::optional<std::string> canonical_cidr(std::string_view s, std::string& why) {
    const auto slash = s.find('/');
    const auto addr  = s.substr(0, slash);
    V6 bytes{};
    bool v6 = false;
    if (V4 v4{}; parse_ipv4(addr, v4)) {
        std::copy(v4.begin(), v4.end(), bytes.begin());
    } else if (addr.find(':') != std::string_view::npos && parse_ipv6(addr, bytes)) {
        v6 = true;
    } else {
        why = shown(s) + " is not an IPv4 or IPv6 network (192.168.1.0/24, 10.0.0.20, fd00::/8)";
        return std::nullopt;
    }
    const unsigned bits = v6 ? 128 : 32;
    unsigned prefix = bits;
    if (slash != std::string_view::npos) {
        const auto p = s.substr(slash + 1);
        if (!all_digits(p) || p.size() > 3 || (p.size() > 1 && p[0] == '0')) {
            why = shown(s) + " has no usable prefix length after the '/'";
            return std::nullopt;
        }
        prefix = static_cast<unsigned>(std::stoi(std::string{p}));
        if (prefix > bits) {
            why = std::format("{} has a /{} prefix; an {} network's is at most /{}",
                              shown(s), prefix, v6 ? "IPv6" : "IPv4", bits);
            return std::nullopt;
        }
    }

    V6 net = bytes;
    for (unsigned bit = prefix; bit < bits; ++bit)
        net[bit / 8] &= static_cast<std::uint8_t>(~(0x80u >> (bit % 8)));
    const auto text = [&](const V6& b) { return v6 ? format_ipv6(b) : format_ipv4(b.data()); };
    if (net != bytes) {
        why = std::format("{} has address bits set past its /{} prefix; the network is {}/{}",
                          shown(s), prefix, text(net), prefix);
        return std::nullopt;
    }
    return std::format("{}/{}", text(bytes), prefix);
}

// An IP address (IPv6 made canonical) or a DNS name, kept as written.
std::optional<std::string> canonical_host(std::string_view s, std::string& why) {
    constexpr auto npos = std::string_view::npos;
    if (s.empty()) {
        why = "must not be empty";
        return std::nullopt;
    }
    if (s.find(':') != npos) {
        if (V6 a{}; parse_ipv6(s, a)) return format_ipv6(a);
        why = shown(s) + " is not an IPv6 address";
        return std::nullopt;
    }
    // No top-level domain is all digits, so a name ending in one is meant as
    // an IPv4 address, and "192.168.1.300" is a typo rather than a host name.
    const auto dot = s.rfind('.');
    if (all_digits(s.substr(dot == npos ? 0 : dot + 1))) {
        if (V4 a{}; parse_ipv4(s, a)) return std::string{s};
        why = shown(s) + " is not an IPv4 address";
        return std::nullopt;
    }
    bool ok = s.size() <= 253;
    for (std::size_t pos = 0; ok && pos <= s.size();) {
        const auto end   = std::min(s.find('.', pos), s.size());
        const auto label = s.substr(pos, end - pos);
        ok = !label.empty() && label.size() <= 63 && label.front() != '-' && label.back() != '-' &&
             std::all_of(label.begin(), label.end(), [](char c) {
                 return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '-';
             });
        pos = end + 1;
    }
    if (!ok) {
        why = shown(s) + " is not an IP address or a host name";
        return std::nullopt;
    }
    return std::string{s};
}

// ---------------------------------------------------------------------------
// One value against its Field
// ---------------------------------------------------------------------------
// `path` names the value ("port", "osc.destinations[2].port"). On failure,
// `fault` names the part that failed, which may be deeper than `path`, and
// why. `notes` collects what was left out without failing: members a list
// entry has that this server doesn't know.
struct Fault {
    std::string path;
    std::string why;
};

const Field* member_of(const Field& f, std::string_view key) {
    if (!f.members) return nullptr;
    for (const auto& m : *f.members)
        if (m.key == key) return &m;
    return nullptr;
}

std::vector<std::string_view> words(std::string_view choices) {
    std::vector<std::string_view> out;
    for (std::size_t pos = 0; pos <= choices.size();) {
        const auto end = std::min(choices.find('|', pos), choices.size());
        out.push_back(choices.substr(pos, end - pos));
        pos = end + 1;
    }
    return out;
}

std::string entries_range(const Field& f) {
    return f.min > 0 ? std::format("{} to {} are allowed", f.min, f.max)
                     : std::format("at most {} are allowed", f.max);
}

// What "the same" means for a unique member: case aside, a name is a name.
std::string folded(const json& v) {
    std::string s = v.is_string() ? v.get<std::string>() : v.dump();
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::optional<json> check(const Field& f, const json& v, const std::string& path, Fault& fault,
                          std::vector<std::string>& notes) {
    const auto fail = [&](std::string why) -> std::optional<json> {
        fault = {path, std::move(why)};
        return std::nullopt;
    };

    switch (f.kind) {
    case Kind::Int: {
        if (!v.is_number() || v.is_number_float()) {
            // Deliberately strict rather than truncating. A port of 4480.7 is
            // a mistake somewhere upstream, and silently rounding it hides
            // whatever produced it.
            return fail("must be a whole number");
        }
        const double d = v.get<double>();
        if (d < f.min || d > f.max) return fail(out_of_range(d, f.min, f.max, true));
        return json(static_cast<std::int64_t>(d));
    }
    case Kind::Real: {
        if (!v.is_number()) return fail("must be a number");
        const double d = v.get<double>();
        if (d < f.min || d > f.max) return fail(out_of_range(d, f.min, f.max, false));
        return json(d);
    }
    case Kind::Text: {
        if (!v.is_string()) return fail("must be a string");
        const auto s = v.get<std::string>();
        if (f.max > 0) {
            // A member's text is a name a person reads in a list, so: no
            // control characters, no spaces at either end to tell two
            // otherwise equal names apart, and a length a row can show.
            if (s.empty()) return fail("must not be empty");
            if (s.front() == ' ' || s.back() == ' ') return fail("must not start or end with a space");
            std::size_t chars = 0;
            for (const char c : s) {
                const auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F) return fail("must not contain control characters");
                if ((u & 0xC0) != 0x80) ++chars;
            }
            if (static_cast<double>(chars) > f.max)
                return fail(std::format("is {} characters long; at most {} are allowed", chars, f.max));
            return json(s);
        }
        if (s.empty()) {
            // An empty string is not "unset" — clearing a key is done by
            // sending null, and conflating the two would make "" for
            // corsOrigin mean "allow nothing", which is not a posture anyone
            // can have asked for by accident.
            return fail("must not be empty — send null to unset it");
        }
        if (s.size() > 4096) return fail("unreasonably long");
        return json(s);
    }
    case Kind::Bool:
        if (!v.is_boolean()) return fail("must be true or false");
        return json(v);

    case Kind::PathList: {
        if (!v.is_array()) return fail("must be an array of paths");
        json out = json::array();
        for (const auto& e : v) {
            if (e.is_string() && !e.get<std::string>().empty()) out.push_back(e);
        }
        if (out.empty() && !v.empty()) {
            // Every entry was junk. Storing [] would read as "unrestricted",
            // which is the opposite of what someone editing fsRoots meant.
            return fail("named no usable path");
        }
        return out;
    }

    case Kind::Object:
        // Only a top-level key is an object, and validate() takes it apart
        // member by member; there is no object inside one.
        return fail("is not supported here");

    case Kind::List: {
        if (!v.is_array()) return fail("must be a list");
        if (const auto n = static_cast<double>(v.size()); n < f.min || n > f.max)
            return fail(std::format("has {} entries; {}", v.size(), entries_range(f)));
        json out = json::array();
        std::vector<std::string> unknown;
        for (std::size_t i = 0; i < v.size(); ++i) {
            const auto& e = v[i];
            const std::string at = std::format("{}[{}]", path, i);
            if (!e.is_object()) {
                fault = {at, "must be an object"};
                return std::nullopt;
            }
            json entry = json::object();
            for (const auto& m : *f.members) {
                const std::string key{m.key};
                const auto it = e.find(key);
                if (it == e.end() || it->is_null()) {
                    if (m.fallback.empty()) {
                        fault = {at + "." + key, "is required"};
                        return std::nullopt;
                    }
                    continue;   // stored sparse; effective() fills it in
                }
                auto mv = check(m, *it, at + "." + key, fault, notes);
                if (!mv) return std::nullopt;
                entry[key] = std::move(*mv);
            }
            for (const auto& [k, _] : e.items())
                if (!member_of(f, k)) unknown.push_back(at + "." + k + " (not a known setting)");
            out.push_back(std::move(entry));
        }
        for (const auto& m : *f.members) {
            if (!m.unique) continue;
            const std::string key{m.key};
            for (std::size_t i = 0; i < out.size(); ++i) {
                if (!out[i].contains(key)) continue;
                for (std::size_t j = 0; j < i; ++j) {
                    if (out[j].contains(key) && folded(out[j][key]) == folded(out[i][key])) {
                        const auto& text = out[i][key];
                        fault = {std::format("{}[{}].{}", path, i, key),
                                 std::format("{} is already used by {}[{}]",
                                             shown(text.is_string() ? text.get<std::string>() : text.dump()),
                                             path, j)};
                        return std::nullopt;
                    }
                }
            }
        }
        // Only for a list that is kept: what it left out is worth saying.
        notes.insert(notes.end(), unknown.begin(), unknown.end());
        return out;
    }

    case Kind::Choice: {
        std::string listed;
        for (const auto w : words(f.choices)) listed += (listed.empty() ? "" : ", ") + std::string{w};
        if (!v.is_string()) return fail("must be one of: " + listed);
        const auto s = v.get<std::string>();
        for (const auto w : words(f.choices))
            if (s == w) return json(s);
        return fail(shown(s) + " is not one of: " + listed);
    }

    case Kind::IpAddress: {
        if (!v.is_string()) return fail("must be an IP address, or \"\" for the server's own");
        const auto s = v.get<std::string>();
        if (s.empty()) return json(s);
        if (auto ip = canonical_ip(s)) return json(*ip);
        return fail(shown(s) + " is not an IPv4 or IPv6 address");
    }

    case Kind::Cidr: {
        if (!v.is_string()) return fail("must be a network, as text (192.168.1.0/24)");
        std::string why;
        if (auto c = canonical_cidr(v.get<std::string>(), why)) return json(*c);
        return fail(why);
    }

    case Kind::Host: {
        if (!v.is_string()) return fail("must be an IP address or a host name, as text");
        std::string why;
        if (auto h = canonical_host(v.get<std::string>(), why)) return json(*h);
        return fail(why);
    }

    case Kind::OscPatterns: {
        if (!v.is_array()) return fail("must be a list of OSC address patterns");
        if (const auto n = static_cast<double>(v.size()); n < f.min || n > f.max)
            return fail(std::format("has {} patterns; {}", v.size(), entries_range(f)));
        for (std::size_t i = 0; i < v.size(); ++i) {
            const std::string at = std::format("{}[{}]", path, i);
            if (!v[i].is_string()) {
                fault = {at, "must be an OSC address pattern, as text"};
                return std::nullopt;
            }
            const auto p = v[i].get<std::string>();
            std::string why;
            if (p.size() > 1024 || !osc::Pattern::compile(p, &why)) {
                fault = {at, shown(p) + " is not an OSC address pattern" +
                                 (why.empty() ? std::string{} : ": " + why)};
                return std::nullopt;
            }
        }
        return json(v);
    }
    }
    return fail("unhandled kind");
}

// ---------------------------------------------------------------------------
// The OSC interface's settings (docs/osc/OSC_DEV_GUIDE.md §7)
// ---------------------------------------------------------------------------
// Function-local statics, so the schema that points at them never sees them
// half-built, whatever the order static initialisation runs in.
const std::vector<Field>& osc_allow_members() {
    static const std::vector<Field> k = {
        {.key = "cidr", .kind = Kind::Cidr,
         .help = "The addresses admitted: a network (192.168.1.0/24, fd00::/8) or one address.",
         .unique = true},
        {.key = "role", .kind = Kind::Choice,
         .help = "control: anything an API token may do. read: reads, subscriptions and ping "
                 "only.",
         .choices = "control|read"},
    };
    return k;
}

const std::vector<Field>& osc_destination_members() {
    static const std::vector<Field> k = {
        {.key = "name", .kind = Kind::Text, .max = 64,
         .help = "A name to know it by, different from every other destination's.",
         .unique = true},
        {.key = "host", .kind = Kind::Host, .help = "Where to send: an IP address or a host name."},
        {.key = "port", .kind = Kind::Int, .min = 1, .max = 65535,
         .help = "The UDP port it listens on."},
        {.key = "enabled", .kind = Kind::Bool, .help = "Send to it.", .fallback = "true"},
        {.key = "patterns", .kind = Kind::OscPatterns, .min = 1, .max = 64,
         .help = "The addresses it is sent, as OSC patterns. \"//\" is every state and time "
                 "address; meters only go to a pattern that names /liveplay/meter/.",
         .fallback = R"(["//"])"},
        {.key = "timeHz", .kind = Kind::Int, .min = 1, .max = 120,
         .help = "How often times are sent, per second; never faster than the server's meterHz.",
         .fallback = "4"},
        {.key = "meterHz", .kind = Kind::Int, .min = 1, .max = 120,
         .help = "How often meters are sent, per second; never faster than the server's meterHz.",
         .fallback = "10"},
        {.key = "booleans", .kind = Kind::Choice,
         .help = "int: on and off as 1 and 0. tf: as OSC's T and F.",
         .fallback = R"("int")", .choices = "int|tf"},
        {.key = "bundles", .kind = Kind::Bool,
         .help = "Pack each flush into OSC bundles that fit a UDP packet.", .fallback = "false"},
    };
    return k;
}

const std::vector<Field>& osc_members() {
    static const std::vector<Field> k = {
        {.key = "enabled", .kind = Kind::Bool,
         .help = "Listen for OSC. Off, no OSC socket is open.", .fallback = "false"},
        {.key = "port", .kind = Kind::Int, .min = 1, .max = 65535,
         .help = "The UDP and TCP port OSC listens on.", .fallback = "4482"},
        {.key = "bind", .kind = Kind::IpAddress,
         .help = "The network address OSC listens on. Empty: the server's own (--bind).",
         .fallback = R"("")"},
        {.key = "udp", .kind = Kind::Bool, .help = "Accept OSC over UDP.", .fallback = "true"},
        {.key = "tcp", .kind = Kind::Bool,
         .help = "Accept OSC over TCP, SLIP or length-prefixed (told apart per connection).",
         .fallback = "true"},
        {.key = "allow", .kind = Kind::List, .min = 0, .max = 256,
         .help = "Who may send OSC: a network and a role in each entry. Empty: this computer "
                 "only.",
         .members = &osc_allow_members(), .fallback = "[]"},
        {.key = "leaseSeconds", .kind = Kind::Int, .min = 5, .max = 600,
         .help = "A UDP client is forgotten this many seconds after its last message.",
         .fallback = "30"},
        {.key = "maxClients", .kind = Kind::Int, .min = 1, .max = 256,
         .help = "The most OSC clients at once.", .fallback = "32"},
        {.key = "maxPatternsPerClient", .kind = Kind::Int, .min = 1, .max = 4096,
         .help = "The most subscription patterns one client may hold.", .fallback = "256"},
        {.key = "clientBytesPerSecond", .kind = Kind::Int, .min = 16384, .max = 67108864,
         .help = "The most bytes a second sent to one client or destination; the rest waits "
                 "for the next flush.",
         .fallback = "262144"},
        {.key = "destinations", .kind = Kind::List, .min = 0, .max = 64,
         .help = "Where LivePlay sends its state without being asked (broadcast-all).",
         .members = &osc_destination_members(), .fallback = "[]"},
    };
    return k;
}

} // namespace

std::string_view ServerConfig::to_string(Source s) {
    switch (s) {
        case Source::Default: return "default";
        case Source::File:    return "file";
        case Source::Env:     return "env";
        case Source::Cli:     return "cli";
    }
    return "default";
}

std::string_view ServerConfig::kind_name(Kind k) {
    switch (k) {
        case Kind::Int:         return "int";
        case Kind::Real:        return "real";
        case Kind::Text:        return "text";
        case Kind::Bool:        return "bool";
        case Kind::PathList:    return "pathList";
        case Kind::Object:      return "object";
        case Kind::List:        return "list";
        case Kind::Choice:      return "choice";
        case Kind::IpAddress:   return "ipAddress";
        case Kind::Cidr:        return "cidr";
        case Kind::Host:        return "host";
        case Kind::OscPatterns: return "oscPatterns";
    }
    return "unknown";
}

std::string_view ServerConfig::describe(Result r) {
    switch (r) {
        case Result::Ok:          return "ok";
        case Result::Locked:      return "server configuration is locked on this machine";
        case Result::NotAnObject: return "expected a JSON object";
        case Result::IoError:     return "the configuration file could not be written";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// The schema — the one list
// ---------------------------------------------------------------------------
// Ranges here must match what main.cpp's flag parser enforces, because a value
// that the file accepts and a flag rejects (or the reverse) is a value whose
// legality depends on which door it came in by.
const std::vector<ServerConfig::Field>& ServerConfig::schema() {
    static const std::vector<Field> kSchema = {
        {"port", "--port", Kind::Int, 1, 65535, Applies::Restart,
         "TCP port the server listens on."},
        {"bind", "--bind", Kind::Text, 0, 0, Applies::Restart,
         "Network address to listen on. 0.0.0.0 accepts connections from the "
         "network; 127.0.0.1 allows this computer only."},
        {"meterHz", "--meter-hz", Kind::Int, 1, 120, Applies::Restart,
         "How often meters update, in Hz. Each screen can choose a lower rate."},
        {"maxUploadMb", "--max-upload-mb", Kind::Int, 1, 8192, Applies::Restart,
         "Largest file that can be uploaded, in MiB."},

        {"mixSampleRate", "--mix-sample-rate", Kind::Int, 8000, 192000, Applies::Restart,
         "Sample rate the mixer runs at."},
        {"renderBlock", "--render-block", Kind::Int, 32, 8192, Applies::Restart,
         "Audio processing block size, in samples. Smaller blocks lower "
         "latency but use more CPU."},
        {"ringBlocks", "--ring-blocks", Kind::Int, 2, 512, Applies::Restart,
         "Output buffer, in processing blocks. Raise it only if the audio "
         "stutters: each block adds delay."},
        {"masterChannels", "--master-channels", Kind::Int,
         static_cast<double>(audio::kMinMasterChannels), 1024, Applies::Restart,
         "Number of internal mix channels. The last two carry the Preview bus."},
        {"maxBuses", "--max-buses", Kind::Int, 2, 512, Applies::Restart,
         "Maximum number of buses in the mixer."},
        {"masterCeilingDb", "--master-ceiling-db", Kind::Real, -24.0, 0.0, Applies::Restart,
         "Brickwall limiter ceiling used until a project is open. Each "
         "project's Output Target sets its own."},

        // The two that are policy rather than preference. The lock exists for
        // these, and the settings page marks them.
        {"fsRoots", "--fs-root (repeatable; an array here)", Kind::PathList, 0, 0,
         Applies::Restart,
         "Limit file browsing and file access to these folders. Leave empty "
         "for no limit.", true},
        {"corsOrigin", "--cors-origin", Kind::Text, 0, 0, Applies::Restart,
         "Web origin that browsers may connect from (CORS and WebSocket). "
         "\"*\" allows any origin.", true},

        {"verbose", "--verbose", Kind::Bool, 0, 0, Applies::Restart,
         "Write detailed debug messages to the log."},

        // Not policy in the fsRoots sense: an allow-list entry admits a device
        // to do what an API token may, never more, and the login still applies.
        {"osc", "(no flag: an object, set in Settings > OSC)", Kind::Object, 0, 0,
         Applies::Live,
         "The OSC control and feedback interface. Applies without a restart.", false,
         &osc_members()},
    };
    return kSchema;
}

const ServerConfig::Field* ServerConfig::find(std::string_view key) {
    for (const auto& f : schema()) if (f.key == key) return &f;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------
std::optional<json> ServerConfig::validate(std::string_view key, const json& v,
                                           std::string& why,
                                           std::vector<std::string>* dropped) {
    const Field* f = find(key);
    if (!f) {
        why = "not a known setting";
        return std::nullopt;
    }

    if (f->kind == Kind::Object) {
        if (!v.is_object()) {
            why = "must be an object — send null to unset it";
            return std::nullopt;
        }
        json out = json::object();
        for (const auto& [k, mv] : v.items()) {
            const std::string path = std::string{key} + "." + k;
            const Field* m = member_of(*f, k);
            if (!m) {
                if (dropped) dropped->push_back(path + " (not a known setting)");
                continue;
            }
            if (mv.is_null()) continue;   // unset: the default stands
            Fault fault;
            std::vector<std::string> notes;
            auto accepted = check(*m, mv, path, fault, notes);
            if (!accepted) {
                if (dropped) dropped->push_back(fault.path + " (" + fault.why + ")");
                continue;
            }
            if (dropped) dropped->insert(dropped->end(), notes.begin(), notes.end());
            out[k] = std::move(*accepted);
        }
        return out;
    }

    Fault fault;
    std::vector<std::string> notes;
    auto accepted = check(*f, v, std::string{key}, fault, notes);
    if (!accepted) why = fault.why;
    return accepted;
}

json ServerConfig::effective(std::string_view key, const json& stored) {
    const Field* f = find(key);
    if (!f || f->kind != Kind::Object) return stored;

    json out = json::object();
    for (const auto& m : *f->members)   // every member of an object has a default (see Field)
        if (!m.fallback.empty()) out[std::string{m.key}] = json::parse(std::string{m.fallback});
    if (stored.is_object()) {
        std::string why;
        if (const auto v = validate(key, stored, why))
            for (const auto& [k, mv] : v->items()) out[k] = mv;
    }
    for (const auto& m : *f->members) {
        if (m.kind != Kind::List) continue;
        for (auto& entry : out[std::string{m.key}]) {
            for (const auto& em : *m.members) {
                const std::string k{em.key};
                if (!em.fallback.empty() && !entry.contains(k))
                    entry[k] = json::parse(std::string{em.fallback});
            }
        }
    }
    return out;
}

json ServerConfig::describe_members(const Field& f) {
    json out = json::array();
    if (!f.members) return out;
    for (const auto& m : *f.members) {
        json d{{"key", std::string{m.key}}, {"type", std::string{kind_name(m.kind)}},
               {"help", std::string{m.help}}};
        switch (m.kind) {
            case Kind::Int: case Kind::Real: case Kind::List: case Kind::OscPatterns:
                d["min"] = m.min;
                d["max"] = m.max;
                break;
            case Kind::Text:
                if (m.max > 0) d["max"] = m.max;
                break;
            default: break;
        }
        if (m.fallback.empty()) d["required"] = true;
        else                    d["default"]  = json::parse(std::string{m.fallback});
        if (m.kind == Kind::Choice) {
            json c = json::array();
            for (const auto w : words(m.choices)) c.push_back(std::string{w});
            d["choices"] = std::move(c);
        }
        if (m.unique) d["unique"] = true;
        if (m.members) d["members"] = describe_members(m);
        out.push_back(std::move(d));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Disk
// ---------------------------------------------------------------------------
void ServerConfig::set_path(fs::path p) {
    std::lock_guard lock{mutex_};
    path_ = std::move(p);
}

fs::path ServerConfig::path() const {
    std::lock_guard lock{mutex_};
    return path_;
}

void ServerConfig::set_locked(bool locked) {
    std::lock_guard lock{mutex_};
    locked_ = locked;
}

bool ServerConfig::locked() const {
    std::lock_guard lock{mutex_};
    return locked_;
}

json ServerConfig::read() const {
    std::lock_guard lock{mutex_};
    if (path_.empty()) return json::object();
    std::error_code ec;
    if (!fs::exists(path_, ec)) return json::object();
    try {
        std::ifstream in{path_, std::ios::binary};
        if (!in) return json::object();
        json j = json::parse(in, nullptr, false);
        if (j.is_discarded() || !j.is_object()) return json::object();
        return j;
    } catch (...) {
        return json::object();
    }
}

ServerConfig::Result ServerConfig::patch(const json& p, json* out_file,
                                         std::vector<std::string>* dropped,
                                         std::vector<std::string>* written) {
    if (!p.is_object()) return Result::NotAnObject;

    {
        std::lock_guard lock{mutex_};
        if (locked_) return Result::Locked;
        if (path_.empty()) return Result::IoError;
    }

    json file = read();
    const auto drop = [&](const std::string& entry) {
        if (dropped) dropped->push_back(entry);
        Logger::warn("server config patch: dropped {}", entry);
    };

    for (const auto& [k, v] : p.items()) {
        // The lock is not a setting. Letting it through here would make it a
        // lock an administrator can pick over the network, which is not one.
        if (k == "lockServerConfig") {
            if (dropped) dropped->push_back(k + " (set at launch, not here)");
            Logger::warn("server config patch: refused '{}' — a lock that can be "
                         "turned off remotely is not a lock", k);
            continue;
        }
        if (k == "schema_version") continue;

        if (v.is_null()) {
            // Unset: back to whatever the built-in default is, which is the
            // sparse file's whole point.
            if (find(k)) {
                file.erase(k);
                if (written) written->push_back(k);
            } else if (dropped) {
                dropped->push_back(k + " (not a known setting)");
            }
            continue;
        }

        const Field* f = find(k);
        if (f && f->kind == Kind::Object && v.is_object()) {
            // Merged member by member, so a form that sends only what changed
            // leaves the rest as stored. A null member goes back to its
            // default; a bad one is dropped and the stored one stays.
            json merged = file.contains(k) && file[k].is_object() ? file[k] : json::object();
            json given  = json::object();
            for (const auto& [mk, mv] : v.items()) {
                if (!mv.is_null()) given[mk] = mv;
                else if (member_of(*f, mk)) merged.erase(mk);
                else drop(k + "." + mk + " (not a known setting)");
            }
            std::vector<std::string> parts;
            std::string why;
            const auto accepted = validate(k, given, why, &parts);   // an object, so never nullopt
            for (const auto& entry : parts) drop(entry);
            if (accepted)
                for (const auto& [mk, mv] : accepted->items()) merged[mk] = mv;
            if (merged.empty()) file.erase(k);   // sparse: nothing chosen, nothing stored
            else                file[k] = std::move(merged);
            if (written) written->push_back(k);
            continue;
        }

        std::string why;
        const auto accepted = validate(k, v, why);
        if (!accepted) {
            if (dropped) dropped->push_back(k + " (" + why + ")");
            Logger::warn("server config patch: dropped '{}' — {}", k, why);
            continue;
        }
        file[k] = *accepted;
        if (written) written->push_back(k);
    }

    file["schema_version"] = kConfigSchemaVersion;

    std::lock_guard lock{mutex_};
    if (!write_locked(file)) return Result::IoError;
    if (out_file) *out_file = file;
    return Result::Ok;
}

bool ServerConfig::write_locked(const json& doc) const {
    try {
        std::error_code ec;
        if (path_.has_parent_path()) fs::create_directories(path_.parent_path(), ec);

        const fs::path tmp = path_.string() + ".tmp";
        {
            std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
            if (!out) return false;
            out << doc.dump(2) << '\n';
            out.flush();
            if (!out) return false;
        }
#if !defined(_WIN32)
        // Readable by anyone, writable only by the owner. Unlike users.json
        // this holds no secrets — but it decides where the filesystem API may
        // reach, so a process that can rewrite it can widen that reach.
        ::chmod(tmp.string().c_str(), S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
#endif
        fs::rename(tmp, path_, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
        Logger::info("Server configuration written to '{}'",
                     util::path_to_utf8(path_));
        return true;
    } catch (const std::exception& e) {
        Logger::warn("ServerConfig: failed to write '{}': {}",
                     util::path_to_utf8(path_), e.what());
        return false;
    }
}

} // namespace liveplay::core
