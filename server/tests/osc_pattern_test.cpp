// ============================================================================
// osc_pattern_test.cpp — standalone assertions for liveplay/osc/pattern.hpp.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned here: each OSC 1.0 wildcard rule, OSC 1.1's "//" at the start, middle
// and end, that nothing matches across '/', invalid patterns and addresses,
// the limits, and a pathological pattern that must finish quickly. Last, the
// matcher is compared with a brute-force reference, written separately from
// the rules in the header, on 300 000 random patterns and parts.
// ============================================================================
#include "liveplay/osc/pattern.hpp"

#include <chrono>
#include <cstdio>
#include <random>
#include <string>

using namespace liveplay::osc;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

struct Case { const char* pattern; const char* address; bool expected; };

static void table(const char* rule, std::initializer_list<Case> cases) {
    for (const auto& c : cases) {
        const bool got = match(c.pattern, c.address);
        const std::string what = std::string(rule) + ": " + c.pattern + (c.expected ? " matches " : " does not match ") + c.address;
        check(what.c_str(), got == c.expected);
    }
}

// The brute-force reference: plain recursion over the pattern text, one part,
// straight from the rules (exponential, so only for short inputs).
static bool ref_part(const std::string& p, std::size_t i, const std::string& s, std::size_t j, bool& invalid) {
    if (i == p.size()) return j == s.size();
    const char c = p[i];
    if (c == '*') {
        for (std::size_t k = j; k <= s.size(); ++k)
            if (ref_part(p, i + 1, s, k, invalid)) return true;
        return false;
    }
    if (c == '?') return j < s.size() && ref_part(p, i + 1, s, j + 1, invalid);
    if (c == '[') {
        const auto close = p.find(']', i + 1);
        if (close == std::string::npos) { invalid = true; return false; }
        std::string body = p.substr(i + 1, close - i - 1);
        bool negate = false;
        if (!body.empty() && body[0] == '!') { negate = true; body.erase(0, 1); }
        if (j >= s.size()) return false;
        const auto ch = static_cast<unsigned char>(s[j]);
        bool hit = false;
        for (std::size_t k = 0; k < body.size(); ++k) {
            if (k + 2 < body.size() && body[k + 1] == '-') {
                auto lo = static_cast<unsigned char>(body[k]), hi = static_cast<unsigned char>(body[k + 2]);
                if (hi < lo) std::swap(lo, hi);
                hit = hit || (ch >= lo && ch <= hi);
                k += 2;
            } else {
                hit = hit || ch == static_cast<unsigned char>(body[k]);
            }
        }
        return hit != negate && ref_part(p, close + 1, s, j + 1, invalid);
    }
    if (c == '{') {
        const auto close = p.find('}', i + 1);
        if (close == std::string::npos) { invalid = true; return false; }
        const std::string body = p.substr(i + 1, close - i - 1);
        std::size_t start = 0;
        while (true) {
            const auto comma = body.find(',', start);
            const std::string alt = body.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (s.compare(j, alt.size(), alt) == 0 && j + alt.size() <= s.size() && ref_part(p, close + 1, s, j + alt.size(), invalid))
                return true;
            if (comma == std::string::npos) return false;
            start = comma + 1;
        }
    }
    return j < s.size() && s[j] == c && ref_part(p, i + 1, s, j + 1, invalid);
}

static bool ref_match_part(const std::string& p, const std::string& s) {
    // An unclosed bracket anywhere makes the pattern invalid: nothing matches.
    bool invalid = false;
    for (std::size_t k = 0; k < p.size(); ++k) {
        if (p[k] == '[' || p[k] == '{') {
            const auto close = p.find(p[k] == '[' ? ']' : '}', k + 1);
            if (close == std::string::npos) return false;
            k = close;
        }
    }
    const bool r = ref_part(p, 0, s, 0, invalid);
    return r && !invalid;
}

int main() {
    // --- OSC 1.0, one rule at a time -----------------------------------------
    table("literal", {{"/a/b", "/a/b", true}, {"/a/b", "/a/bc", false}, {"/a/b", "/a", false}, {"/a", "/a/b", false}});
    table("?", {{"/a?", "/ab", true}, {"/a?", "/a", false}, {"/a?", "/abc", false}, {"/?/b", "/x/b", true}});
    table("*", {{"/a*", "/a", true}, {"/a*", "/abc", true}, {"/*c", "/abc", true}, {"/*c", "/abd", false},
                {"/a*b*c", "/aXbYc", true}, {"/a*b*c", "/aXbY", false}, {"/*", "/abc", true}});
    table("* never crosses '/'", {{"/a/*", "/a/b/c", false}, {"/*", "/a/b", false}, {"/a*", "/a/b", false}});
    table("* crosses '.' (dotted cue numbers)", {{"/liveplay/cue/*/play", "/liveplay/cue/2.35/play", true},
                                                 {"/liveplay/cue/*/play", "/liveplay/cue/2/play", true},
                                                 {"/liveplay/cue/2.*/play", "/liveplay/cue/2.3.1/play", true},
                                                 {"/liveplay/cue/*/play", "/liveplay/cue/2/3/play", false}});
    table("[abc]", {{"/[abc]", "/a", true}, {"/[abc]", "/c", true}, {"/[abc]", "/d", false}, {"/[abc]", "/ab", false}});
    table("[a-c]", {{"/x[a-c]y", "/xby", true}, {"/x[a-c]y", "/xdy", false}, {"/[0-9][0-9]", "/42", true}, {"/[c-a]", "/b", true}});
    table("[!a-c]", {{"/[!a-c]", "/d", true}, {"/[!a-c]", "/a", false}, {"/[!abc]x", "/zx", true}, {"/[!abc]", "/", false}});
    table("'-' first or last is literal", {{"/[-a]", "/-", true}, {"/[-a]", "/a", true}, {"/[a-]", "/-", true}, {"/[a-]", "/b", false}});
    table("{foo,bar}", {{"/{foo,bar}/x", "/foo/x", true}, {"/{foo,bar}/x", "/bar/x", true}, {"/{foo,bar}/x", "/baz/x", false},
                        {"/a{,b}", "/a", true}, {"/a{,b}", "/ab", true}, {"/{gain,fader}", "/gain", true},
                        {"/{a*,b}", "/a*", true}, {"/{a*,b}", "/ax", false}});
    table("combined", {{"/liveplay/bus/[1-3]/{gain,mute}", "/liveplay/bus/2/mute", true},
                       {"/liveplay/bus/[1-3]/{gain,mute}", "/liveplay/bus/4/mute", false},
                       {"/liveplay/cart/page/2/*/stop", "/liveplay/cart/page/2/16/stop", true},
                       {"/liveplay/cart/page/2/*/stop", "/liveplay/cart/page/3/1/stop", false}});

    // --- OSC 1.1 "//" -----------------------------------------------------------
    table("// at the start", {{"//play", "/play", true}, {"//play", "/a/play", true}, {"//play", "/a/b/play", true},
                              {"//play", "/a/play/x", false}, {"//remaining/text", "/liveplay/cue/1/remaining/text", true}});
    table("// in the middle", {{"/a//b", "/a/b", true}, {"/a//b", "/a/x/b", true}, {"/a//b", "/a/x/y/b", true},
                               {"/a//b", "/b", false}, {"/a//b", "/a/b/c", false}, {"/liveplay//gain", "/liveplay/bus/3/gain", true}});
    table("// at the end", {{"/a//", "/a", true}, {"/a//", "/a/b/c", true}, {"/a//", "/b", false}});
    table("// alone matches everything", {{"//", "/a", true}, {"//", "/a/b/c/d", true}});
    table("// with wildcards", {{"//b*/gain", "/liveplay/bus/gain", true}, {"/liveplay//[0-9]/mute", "/liveplay/bus/3/mute", true}});

    // --- Invalid patterns and addresses --------------------------------------
    for (const char* bad : {"", "a", "/", "/a/", "/[ab", "/{a,b", "/a//b/"})
        check((std::string("invalid pattern refused: '") + bad + "'").c_str(), !Pattern::compile(bad).has_value());
    for (const char* bad : {"", "a", "/a/", "/a//b"})
        check((std::string("not an address, never matches: '") + bad + "'").c_str(), !match("//", bad) && !match("/a", bad));
    {
        std::string why;
        Pattern::compile("/a/[bc", &why);
        check("compile says why", why.find("never closed") != std::string::npos, why);
    }

    // --- Helpers ----------------------------------------------------------------
    check("is_pattern: a plain address is not", !is_pattern("/liveplay/cue/2.35/play"));
    for (const char* p : {"/a?", "/a*", "/[a]", "/{a}", "//a", "/a//b", "/a]", "/a}"})
        check((std::string("is_pattern: ") + p).c_str(), is_pattern(p));
    check("literal(): a plain address", Pattern::compile("/a/b")->literal());
    check("literal(): not with a wildcard", !Pattern::compile("/a/*")->literal());
    check("literal(): not with //", !Pattern::compile("//a")->literal());
    check("match_part", match_part("b*", "bus") && !match_part("b*", "cue") && !match_part("*", "a/b"));

    // --- Limits -----------------------------------------------------------------
    {
        const std::string long_part(300, 'x');
        check("a long literal part still matches", match("/" + long_part, "/" + long_part));
        check("a wildcard part over the limit is refused", !Pattern::compile("/" + long_part + "*").has_value());
        check("an address part over the limit never matches a wildcard", !match("/x*", "/" + long_part));
        std::string deep;
        for (int k = 0; k < 70; ++k) deep += "/a";
        check("an address with too many parts never matches", !match("//a", deep));
    }
    {
        // Exponential for a backtracking matcher; one table here.
        std::string p = "/";
        for (int k = 0; k < 120; ++k) p += "*a";
        p += "b";
        const std::string s = "/" + std::string(250, 'a');
        const auto t0 = std::chrono::steady_clock::now();
        bool any = false;
        for (int k = 0; k < 20; ++k) any = any || match(p, s);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        check("pathological pattern: correct and fast (20 runs)", !any && ms < 2000.0, std::to_string(ms) + " ms");
    }

    // --- Against the brute-force reference ---------------------------------------
    {
        std::mt19937 rng(20261201);
        const std::string pattern_chars = "ab.c?*[]!-{},";
        const std::string part_chars = "abc.-";
        int mismatches = 0;
        std::string first;
        int matched = 0;
        const int N = 300000;
        for (int n = 0; n < N; ++n) {
            std::string p, s;
            const auto plen = rng() % 9, slen = rng() % 8;
            for (unsigned k = 0; k < plen; ++k) p += pattern_chars[rng() % pattern_chars.size()];
            for (unsigned k = 0; k < slen; ++k) s += part_chars[rng() % part_chars.size()];
            if (p.empty() || s.empty()) continue;   // parts are never empty
            const bool want = ref_match_part(p, s);
            const bool got = match("/x/" + p, "/x/" + s);
            if (want) ++matched;
            if (want != got && mismatches++ == 0) first = "pattern '" + p + "' part '" + s + "' reference " + (want ? "true" : "false");
        }
        check("300 000 random cases agree with the brute-force reference", mismatches == 0,
              mismatches ? std::to_string(mismatches) + " mismatches; first: " + first : std::to_string(matched) + " matched");
        check("and the random cases were not all trivial", matched > 1000, std::to_string(matched));
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
