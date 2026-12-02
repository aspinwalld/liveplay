#pragma once
// =============================================================================
// liveplay/osc/pattern.hpp — OSC address pattern matching
// -----------------------------------------------------------------------------
// OSC 1.0 wildcards, matched one address part at a time:
//   ?        any one character
//   *        any run of characters, empty included
//   [abc]    one of the listed characters; [a-z] a range; [!abc] none of them
//            (a '-' first or last is literal; the set ends at the first ']')
//   {foo,bar} one of the listed strings, taken literally
// plus OSC 1.1's "//", which matches any number of whole parts, zero included:
// "//name" is every address ending in /name, "/a//" is /a and everything below.
//
// A part never matches across '/'. '*' does match '.', so
// /liveplay/cue/*/play reaches every depth of LivePlay's dotted cue numbers
// (docs/osc/OSC_DEV_GUIDE.md §3.3); the single-target rule (D-12) is the
// dispatcher's job, not this file's.
//
// Patterns come off the network, so matching is bounded: each part is matched
// with a table of (pattern tokens × characters), never by backtracking, and
// parts and part counts have limits. Past a limit, nothing matches.
// =============================================================================
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace liveplay::osc {

inline constexpr std::size_t kMaxPatternParts = 64;   // parts in a pattern or an address
inline constexpr std::size_t kMaxPartLength = 256;    // characters in a wildcard part

// True when `address` uses any pattern syntax (? * [ ] { } or "//"). A plain
// address names exactly one thing.
bool is_pattern(std::string_view address);

class Pattern {
public:
    // nullopt for a pattern that can't match anything: no leading '/', an empty
    // part ("/a/"), an unclosed '[' or '{', or over the limits. `why` says which.
    static std::optional<Pattern> compile(std::string_view pattern, std::string* why = nullptr);

    bool matches(std::string_view address) const;
    // No wildcard anywhere: the pattern is one address.
    bool literal() const { return literal_; }
    const std::string& text() const { return text_; }

    struct Token {
        enum Kind { Char, AnyChar, Star, Set, Alternatives } kind = Char;
        char c = 0;
        bool negate = false;
        std::vector<std::pair<unsigned char, unsigned char>> ranges;   // Set: inclusive ranges
        std::vector<std::string> alternatives;                         // Alternatives
    };
    struct Segment {
        bool any_levels = false;      // "//": zero or more whole parts
        bool literal = true;          // no wildcard in this part: compare text
        std::string text;             // the part as written
        std::vector<Token> tokens;    // when !literal
    };

private:
    std::string text_;
    std::vector<Segment> segments_;
    bool literal_ = true;
    bool any_levels_ = false;
};

// Compiles and matches; an invalid pattern matches nothing. For matching one
// pattern against many addresses, compile once and use Pattern::matches.
bool match(std::string_view pattern, std::string_view address);

// One part (no '/') against one pattern part.
bool match_part(std::string_view pattern_part, std::string_view part);

} // namespace liveplay::osc
