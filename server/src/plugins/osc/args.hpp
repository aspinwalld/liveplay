#pragma once
// =============================================================================
// plugins/osc/args.hpp — what an OSC message's arguments mean
// -----------------------------------------------------------------------------
// The argument rules (docs/osc/OSC_DEV_GUIDE.md §3.2), kept apart from any
// socket or API so they are tested on their own (tests/osc_coerce_test.cpp):
//
//   * A trigger fires on no argument, I, T, a non-zero number or a non-empty
//     string; a lone 0, F or N (or an empty string) is a button's release and
//     is ignored (D-22). More than one argument is keyed pairs:
//     ,sf fade 2.5 means "fade 2.5 s".
//   * A value address takes its value first (0 is a value), then the same
//     keyed pairs.
//   * Numbers: i, h, f and d stand for each other; NaN and infinity are
//     refused. Booleans: T and F, a number (0 is false), or one of the strings
//     true false on off yes no 1 0.
// Errors are sentences an operator can act on; the reply carries the address.
// =============================================================================
#include "liveplay/osc/codec.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace liveplay::plugins::osc {

// A trigger's or value address's keyed parameters, as the map declares them:
// name, then "float" or "string".
using ParamSpec = std::vector<std::pair<std::string, std::string>>;

struct Param {
    std::string name;
    double      number = 0;   // "float"
    std::string text;         // "string"
};

struct Parsed {
    bool               fire = true;   // a trigger: false for a release, which is ignored
    double             number = 0;    // a value address taking f or i
    std::string        text;          // a value address taking s
    std::vector<Param> params;

    const Param* param(std::string_view name) const;
};

struct ParseResult {
    Parsed      parsed;
    std::string error;   // empty when the arguments are good
    bool ok() const { return error.empty(); }
};

// §3.2's trigger rule, with `spec` naming the keys this trigger takes.
ParseResult parse_trigger(const std::vector<liveplay::osc::Arg>& args, const ParamSpec& spec);

// A value address: `signature` is the map's args: "f" (a number), "i" (a
// whole number) or "s" (a string).
ParseResult parse_value(const std::vector<liveplay::osc::Arg>& args, std::string_view signature,
                        const ParamSpec& spec);

// One argument as a number, a boolean or text; nullopt when it isn't one.
std::optional<double>      as_number(const liveplay::osc::Arg& a);
std::optional<bool>        as_bool(const liveplay::osc::Arg& a);
std::optional<std::string> as_text(const liveplay::osc::Arg& a);

// "an int", "a string", "T": what the client sent, for an error.
std::string describe(const liveplay::osc::Arg& a);

} // namespace liveplay::plugins::osc
