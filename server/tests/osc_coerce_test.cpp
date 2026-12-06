// ============================================================================
// osc_coerce_test.cpp — standalone assertions for what an OSC message's
// arguments mean (server/src/plugins/osc/args.hpp).
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned (docs/osc/OSC_DEV_GUIDE.md §3.2; D-22):
//   * a trigger fires on nothing, I, T, a non-zero number or a non-empty
//     string, and ignores a lone 0, F, N or empty string (a button's release);
//   * NaN and infinity are refused everywhere a number is taken;
//   * two or more arguments to a trigger are keyed pairs, held to the keys
//     and types the map declares: unknown, repeated, unpaired or mistyped
//     keys are refused, by name;
//   * a value address takes its value first (0 is a value, not a release),
//     "i" only a whole number an int holds, then the same keyed pairs;
//   * numbers: i, h, f and d stand for each other; booleans: T F, numbers,
//     true false on off yes no 1 0 in any case.
// ============================================================================
#include "args.hpp"

#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

using namespace liveplay::plugins::osc;
using liveplay::osc::Arg;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static bool fires(std::vector<Arg> args) {
    const auto r = parse_trigger(args, {});
    return r.ok() && r.parsed.fire;
}
static bool releases(std::vector<Arg> args) {
    const auto r = parse_trigger(args, {});
    return r.ok() && !r.parsed.fire;
}
static bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

int main() {
    const float nan_f = std::numeric_limits<float>::quiet_NaN();
    const float inf_f = std::numeric_limits<float>::infinity();
    const ParamSpec fade{{"fade", "float"}};
    const ParamSpec scope{{"scope", "string"}};

    // ---- The trigger rule -------------------------------------------------------
    check("a trigger with no argument fires", fires({}));
    check("I fires", fires({Arg::impulse()}));
    check("T fires", fires({Arg::boolean(true)}));
    check("1 fires, as an int, a float, an int64 and a double",
          fires({Arg::integer(1)}) && fires({Arg::real(1.0f)}) && fires({Arg::int64(1)}) && fires({Arg::float64(1.0)}));
    check("a negative number fires (only 0 is a release)", fires({Arg::integer(-1)}) && fires({Arg::real(-0.5f)}));
    check("a non-empty string fires", fires({Arg::string("go")}) && fires({Arg::symbol("go")}));
    check("0 is a release, whatever its type",
          releases({Arg::integer(0)}) && releases({Arg::real(0.0f)}) && releases({Arg::int64(0)}) &&
              releases({Arg::float64(0.0)}) && releases({Arg::real(-0.0f)}));
    check("F and N are releases", releases({Arg::boolean(false)}) && releases({Arg::nil()}));
    check("an empty string is a release", releases({Arg::string("")}));
    {
        const auto r = parse_trigger({Arg::real(nan_f)}, {});
        check("NaN is refused, not taken for a press", !r.ok() && has(r.error, "NaN"), r.error);
        const auto i = parse_trigger({Arg::float64(-std::numeric_limits<double>::infinity())}, {});
        check("infinity is refused", !i.ok());
    }
    {
        const auto r = parse_trigger({Arg::blob("xy")}, {});
        check("a blob is refused, saying what was sent", !r.ok() && has(r.error, "a blob"), r.error);
    }

    // ---- Keyed pairs --------------------------------------------------------------
    {
        const auto r = parse_trigger({Arg::string("fade"), Arg::real(2.5f)}, fade);
        const Param* p = r.parsed.param("fade");
        check(",sf fade 2.5 fires with a 2.5 s fade", r.ok() && r.parsed.fire && p && p->number == 2.5, r.error);
    }
    {
        const auto r = parse_trigger({Arg::string("fade"), Arg::integer(0)}, fade);
        const Param* p = r.parsed.param("fade");
        check("a keyed 0 is a value, not a release", r.ok() && r.parsed.fire && p && p->number == 0.0, r.error);
    }
    {
        const auto r = parse_trigger({Arg::string("fade"), Arg::float64(1.0), Arg::string("fade"), Arg::real(2.0f)}, fade);
        check("a key given twice is refused", !r.ok() && has(r.error, "twice"), r.error);
    }
    {
        const auto r = parse_trigger({Arg::string("fadee"), Arg::real(2.0f)}, fade);
        check("an unknown key is refused, naming the ones there are",
              !r.ok() && has(r.error, "fadee") && has(r.error, "fade"), r.error);
    }
    {
        const auto r = parse_trigger({Arg::string("fade"), Arg::real(2.0f), Arg::string("fade")}, fade);
        check("an unpaired key is refused", !r.ok() && has(r.error, "pairs"), r.error);
    }
    {
        const auto r = parse_trigger({Arg::real(2.0f), Arg::string("fade")}, fade);
        check("a key must be a string", !r.ok() && has(r.error, "name comes first"), r.error);
    }
    {
        const auto r = parse_trigger({Arg::string("fade"), Arg::string("long")}, fade);
        check("a float key's value must be a number", !r.ok() && has(r.error, "takes a number"), r.error);
        const auto n = parse_trigger({Arg::string("fade"), Arg::real(nan_f)}, fade);
        check("...and not NaN", !n.ok(), n.error);
        const auto s = parse_trigger({Arg::string("scope"), Arg::integer(1)}, scope);
        check("a string key's value must be a string", !s.ok() && has(s.error, "takes a string"), s.error);
    }
    {
        const auto r = parse_trigger({Arg::string("fade"), Arg::real(2.0f)}, {});
        check("a trigger without keys refuses pairs", !r.ok() && has(r.error, "no keyed parameters"), r.error);
    }
    {
        const auto r = parse_trigger({Arg::symbol("scope"), Arg::symbol("show")}, scope);
        const Param* p = r.parsed.param("scope");
        check("symbols stand for strings, as key and value", r.ok() && p && p->text == "show", r.error);
    }

    // ---- Value addresses --------------------------------------------------------------
    {
        const auto r = parse_value({Arg::real(0.0f)}, "f", {});
        // ...and it runs: seek 0 is the start of the cue, not a button let go.
        check("a value address takes 0 as a value", r.ok() && r.parsed.number == 0.0 && r.parsed.fire, r.error);
    }
    {
        const auto r = parse_value({}, "f", {});
        check("a value address needs its value", !r.ok() && has(r.error, "takes a number"), r.error);
    }
    {
        const auto r = parse_value({Arg::integer(-6)}, "f", {});
        check("an int is a number", r.ok() && r.parsed.number == -6.0, r.error);
    }
    {
        const auto r = parse_value({Arg::real(inf_f)}, "f", {});
        check("infinity is refused as a value", !r.ok(), r.error);
    }
    {
        const auto r = parse_value({Arg::real(2.0f)}, "i", {});
        check("a whole float is a whole number", r.ok() && r.parsed.number == 2.0, r.error);
        const auto h = parse_value({Arg::real(2.5f)}, "i", {});
        check("2.5 is not", !h.ok() && has(h.error, "whole number"), h.error);
        const auto big = parse_value({Arg::int64(std::int64_t{1} << 40)}, "i", {});
        check("an int64 past an int's range is refused", !big.ok(), big.error);
        const auto neg = parse_value({Arg::integer(-3)}, "i", {});
        check("a negative whole number is fine", neg.ok() && neg.parsed.number == -3.0, neg.error);
    }
    {
        const auto r = parse_value({Arg::string("/shows/a.liveplay")}, "s", {});
        check("a string value", r.ok() && r.parsed.text == "/shows/a.liveplay", r.error);
        const auto n = parse_value({Arg::integer(3)}, "s", {});
        check("a number isn't a string value", !n.ok() && has(n.error, "the int 3"), n.error);
    }
    {
        const auto r = parse_value({Arg::integer(2), Arg::string("scope"), Arg::string("show")}, "i", scope);
        const Param* p = r.parsed.param("scope");
        check("a value, then keyed pairs", r.ok() && r.parsed.number == 2.0 && p && p->text == "show", r.error);
        const auto extra = parse_value({Arg::real(1.0f), Arg::real(2.0f)}, "f", {});
        check("a value address without keys refuses a second argument",
              !extra.ok() && has(extra.error, "no keyed parameters"), extra.error);
    }

    // ---- Coercion ----------------------------------------------------------------------
    {
        bool numbers = as_number(Arg::integer(3)) == 3.0 && as_number(Arg::int64(-4)) == -4.0 &&
                       as_number(Arg::real(0.5f)) == 0.5 && as_number(Arg::float64(0.25)) == 0.25;
        check("i, h, f and d are numbers", numbers);
        check("NaN, infinity, strings and T are not",
              !as_number(Arg::real(nan_f)) && !as_number(Arg::float64(std::numeric_limits<double>::infinity())) &&
                  !as_number(Arg::string("3")) && !as_number(Arg::boolean(true)));
    }
    {
        bool truths = true;
        for (const char* s : {"true", "TRUE", "On", "yes", "1"}) truths = truths && as_bool(Arg::string(s)) == true;
        bool falsehoods = true;
        for (const char* s : {"false", "Off", "NO", "0"}) falsehoods = falsehoods && as_bool(Arg::string(s)) == false;
        check("booleans from strings, in any case", truths && falsehoods);
        check("booleans from T, F and numbers",
              as_bool(Arg::boolean(true)) == true && as_bool(Arg::boolean(false)) == false &&
                  as_bool(Arg::integer(2)) == true && as_bool(Arg::real(0.0f)) == false);
        check("anything else is not a boolean",
              !as_bool(Arg::string("maybe")) && !as_bool(Arg::string("")) && !as_bool(Arg::nil()) &&
                  !as_bool(Arg::real(nan_f)));
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
