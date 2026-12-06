// =============================================================================
// plugins/osc/args.cpp — see args.hpp
// =============================================================================
#include "args.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <limits>

namespace liveplay::plugins::osc {

namespace {

using liveplay::osc::Arg;

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string names(const ParamSpec& spec) {
    std::string out;
    for (const auto& [name, type] : spec) {
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out;
}

// Keyed pairs from args[start..]: name (a string), then its value.
std::string parse_pairs(const std::vector<Arg>& args, std::size_t start, const ParamSpec& spec,
                        std::vector<Param>& out) {
    if (start >= args.size()) return {};
    if (spec.empty())
        return std::format("this address takes no keyed parameters; it was sent {} argument(s)", args.size());
    if ((args.size() - start) % 2 != 0)
        return std::format("keyed parameters come in pairs, a name then its value (,sf {} 2.5)",
                           spec.front().first);
    for (std::size_t k = start; k < args.size(); k += 2) {
        const auto key = as_text(args[k]);
        if (!key)
            return std::format("a parameter's name comes first, as a string (,sf {} 2.5); found {}",
                               spec.front().first, describe(args[k]));
        const auto it = std::find_if(spec.begin(), spec.end(), [&](const auto& p) { return p.first == *key; });
        if (it == spec.end())
            return std::format("there is no parameter \"{}\" here; this address takes {}", *key, names(spec));
        if (std::any_of(out.begin(), out.end(), [&](const Param& p) { return p.name == *key; }))
            return std::format("the parameter \"{}\" is given twice", *key);
        Param p;
        p.name = *key;
        if (it->second == "float") {
            const auto n = as_number(args[k + 1]);
            if (!n) return std::format("\"{}\" takes a number; found {}", *key, describe(args[k + 1]));
            p.number = *n;
        } else {
            const auto t = as_text(args[k + 1]);
            if (!t) return std::format("\"{}\" takes a string; found {}", *key, describe(args[k + 1]));
            p.text = *t;
        }
        out.push_back(std::move(p));
    }
    return {};
}

} // namespace

const Param* Parsed::param(std::string_view name) const {
    for (const auto& p : params)
        if (p.name == name) return &p;
    return nullptr;
}

std::optional<double> as_number(const Arg& a) {
    double v = 0;
    switch (a.type) {
        case 'i': v = a.i; break;
        case 'h': v = static_cast<double>(a.h); break;
        case 'f': v = a.f; break;
        case 'd': v = a.d; break;
        default: return std::nullopt;
    }
    if (!std::isfinite(v)) return std::nullopt;
    return v;
}

std::optional<bool> as_bool(const Arg& a) {
    if (a.type == 'T') return true;
    if (a.type == 'F') return false;
    if (const auto n = as_number(a)) return *n != 0;
    if (a.type == 's' || a.type == 'S') {
        const std::string s = lower(a.s);
        if (s == "true" || s == "on" || s == "yes" || s == "1") return true;
        if (s == "false" || s == "off" || s == "no" || s == "0") return false;
    }
    return std::nullopt;
}

std::optional<std::string> as_text(const Arg& a) {
    if (a.type == 's' || a.type == 'S') return a.s;
    return std::nullopt;
}

std::string describe(const Arg& a) {
    switch (a.type) {
        case 'i': return std::format("the int {}", a.i);
        case 'h': return std::format("the int64 {}", a.h);
        case 'f': return std::isfinite(a.f) ? std::format("the float {}", a.f) : std::string{"a float that is not a number"};
        case 'd': return std::isfinite(a.d) ? std::format("the double {}", a.d) : std::string{"a double that is not a number"};
        case 's': return "a string";
        case 'S': return "a symbol";
        case 'b': return "a blob";
        case 't': return "a timetag";
        case 'c': return "a char";
        case 'r': return "a colour";
        case 'm': return "a MIDI message";
        case 'T': return "T";
        case 'F': return "F";
        case 'N': return "N";
        case 'I': return "I";
        default: return std::format("type '{}'", a.type);
    }
}

ParseResult parse_trigger(const std::vector<Arg>& args, const ParamSpec& spec) {
    ParseResult r;
    if (args.empty()) return r;
    if (args.size() == 1) {
        const Arg& a = args[0];
        switch (a.type) {
            case 'T':
            case 'I': return r;
            case 'F':
            case 'N': r.parsed.fire = false; return r;
            case 's':
            case 'S': r.parsed.fire = !a.s.empty(); return r;
            case 'i':
            case 'h':
            case 'f':
            case 'd': {
                const auto n = as_number(a);
                if (!n) {
                    r.error = "a trigger's number must be a number (not NaN or infinity)";
                    return r;
                }
                r.parsed.fire = *n != 0;
                return r;
            }
            default:
                r.error = std::format("a trigger takes nothing, a number (0 is a button's release), T, F, I, N "
                                      "or a string; found {}", describe(a));
                return r;
        }
    }
    r.error = parse_pairs(args, 0, spec, r.parsed.params);
    return r;
}

ParseResult parse_value(const std::vector<Arg>& args, std::string_view signature, const ParamSpec& spec) {
    ParseResult r;
    const char type = signature.empty() ? 'f' : signature[0];
    const char* wanted = type == 's' ? "a string" : type == 'i' ? "a whole number" : "a number";
    if (args.empty()) {
        r.error = std::format("this address takes {} (0 is a value, not a release)", wanted);
        return r;
    }
    const Arg& a = args[0];
    if (type == 's') {
        const auto t = as_text(a);
        if (!t) {
            r.error = std::format("this address takes a string; found {}", describe(a));
            return r;
        }
        r.parsed.text = *t;
    } else {
        const auto n = as_number(a);
        if (!n) {
            r.error = std::format("this address takes {}; found {}", wanted, describe(a));
            return r;
        }
        if (type == 'i' && (*n != std::floor(*n) || *n < std::numeric_limits<int>::min() ||
                            *n > std::numeric_limits<int>::max())) {
            r.error = std::format("this address takes a whole number; found {}", describe(a));
            return r;
        }
        r.parsed.number = *n;
    }
    r.error = parse_pairs(args, 1, spec, r.parsed.params);
    return r;
}

} // namespace liveplay::plugins::osc
