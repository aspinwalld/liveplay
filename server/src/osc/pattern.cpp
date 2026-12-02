// =============================================================================
// osc/pattern.cpp — OSC address pattern matching (see pattern.hpp)
// =============================================================================
#include "liveplay/osc/pattern.hpp"

#include <algorithm>

namespace liveplay::osc {
namespace {

using Token = Pattern::Token;
using Segment = Pattern::Segment;

bool is_wild(char c) { return c == '?' || c == '*' || c == '[' || c == '{'; }

bool fail(std::string* why, const char* reason) {
    if (why) *why = reason;
    return false;
}

// One pattern part into tokens. False when a '[' or '{' is never closed.
bool tokenize(std::string_view part, std::vector<Token>& out, std::string* why) {
    for (std::size_t k = 0; k < part.size();) {
        const char c = part[k];
        Token t;
        if (c == '?') {
            t.kind = Token::AnyChar;
            ++k;
        } else if (c == '*') {
            t.kind = Token::Star;
            ++k;
            if (!out.empty() && out.back().kind == Token::Star) continue;   // ** is *
        } else if (c == '[') {
            const auto close = part.find(']', k + 1);
            if (close == std::string_view::npos) return fail(why, "'[' is never closed");
            std::string_view body = part.substr(k + 1, close - k - 1);
            t.kind = Token::Set;
            if (!body.empty() && body[0] == '!') {
                t.negate = true;
                body.remove_prefix(1);
            }
            for (std::size_t j = 0; j < body.size(); ++j) {
                auto lo = static_cast<unsigned char>(body[j]);
                // a-z is a range; a '-' first or last is itself
                if (j + 2 < body.size() && body[j + 1] == '-') {
                    auto hi = static_cast<unsigned char>(body[j + 2]);
                    if (hi < lo) std::swap(lo, hi);
                    t.ranges.emplace_back(lo, hi);
                    j += 2;
                } else {
                    t.ranges.emplace_back(lo, lo);
                }
            }
            k = close + 1;
        } else if (c == '{') {
            const auto close = part.find('}', k + 1);
            if (close == std::string_view::npos) return fail(why, "'{' is never closed");
            const std::string_view body = part.substr(k + 1, close - k - 1);
            t.kind = Token::Alternatives;
            std::size_t start = 0;
            while (true) {
                const auto comma = body.find(',', start);
                t.alternatives.emplace_back(body.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
                if (comma == std::string_view::npos) break;
                start = comma + 1;
            }
            k = close + 1;
        } else {
            t.kind = Token::Char;
            t.c = c;
            ++k;
        }
        out.push_back(std::move(t));
    }
    return true;
}

bool in_set(const Token& t, unsigned char ch) {
    bool hit = false;
    for (const auto& [lo, hi] : t.ranges) {
        if (ch >= lo && ch <= hi) {
            hit = true;
            break;
        }
    }
    return hit != t.negate;
}

// Bottom-up: ok[i][j] says tokens[i..] match s[j..]. (T+1)(S+1) cells, each
// visited once; no recursion, so no pattern can make this exponential.
bool match_tokens(const std::vector<Token>& tokens, std::string_view s) {
    if (s.size() > kMaxPartLength) return false;
    const std::size_t T = tokens.size();
    const std::size_t S = s.size();
    const std::size_t W = S + 1;
    std::vector<char> ok((T + 1) * W, 0);
    ok[T * W + S] = 1;   // nothing left of either
    for (std::size_t i = T; i-- > 0;) {
        const Token& t = tokens[i];
        for (std::size_t j = S + 1; j-- > 0;) {
            bool v = false;
            switch (t.kind) {
                case Token::Char:
                    v = j < S && s[j] == t.c && ok[(i + 1) * W + j + 1];
                    break;
                case Token::AnyChar:
                    v = j < S && ok[(i + 1) * W + j + 1];
                    break;
                case Token::Set:
                    v = j < S && in_set(t, static_cast<unsigned char>(s[j])) && ok[(i + 1) * W + j + 1];
                    break;
                case Token::Star:
                    v = ok[(i + 1) * W + j] || (j < S && ok[i * W + j + 1]);
                    break;
                case Token::Alternatives:
                    for (const auto& alt : t.alternatives) {
                        if (alt.size() <= S - j && s.compare(j, alt.size(), alt) == 0 && ok[(i + 1) * W + j + alt.size()]) {
                            v = true;
                            break;
                        }
                    }
                    break;
            }
            ok[i * W + j] = v ? 1 : 0;
        }
    }
    return ok[0] != 0;
}

bool match_segment(const Segment& seg, std::string_view part) {
    return seg.literal ? seg.text == part : match_tokens(seg.tokens, part);
}

// An address split into parts. False for anything that isn't an address:
// no leading '/', an empty part, or too many parts.
bool split_address(std::string_view address, std::vector<std::string_view>& parts) {
    if (address.empty() || address[0] != '/') return false;
    std::size_t start = 1;
    while (true) {
        const auto slash = address.find('/', start);
        const auto part = address.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (part.empty()) return false;
        parts.push_back(part);
        if (parts.size() > kMaxPatternParts) return false;
        if (slash == std::string_view::npos) return true;
        start = slash + 1;
    }
}

} // namespace

bool is_pattern(std::string_view address) {
    if (address.find("//") != std::string_view::npos) return true;
    return address.find_first_of("?*[]{}") != std::string_view::npos;
}

std::optional<Pattern> Pattern::compile(std::string_view pattern, std::string* why) {
    if (pattern.empty() || pattern[0] != '/') {
        fail(why, "a pattern starts with '/'");
        return std::nullopt;
    }
    Pattern p;
    p.text_ = std::string(pattern);
    std::size_t k = 0;
    while (k < pattern.size()) {
        // At a '/'. Two or more in a row are "//": any number of parts.
        if (k + 1 < pattern.size() && pattern[k + 1] == '/') {
            if (p.segments_.empty() || !p.segments_.back().any_levels) {
                Segment any;
                any.any_levels = true;
                p.segments_.push_back(std::move(any));
            }
            p.any_levels_ = true;
            p.literal_ = false;
            k += 1;   // leave k on the second '/', which starts the next part
            while (k + 1 < pattern.size() && pattern[k + 1] == '/') ++k;
            if (k + 1 == pattern.size()) break;   // "//" at the end: everything below
            continue;
        }
        const auto next = pattern.find('/', k + 1);
        const auto text = pattern.substr(k + 1, next == std::string_view::npos ? std::string_view::npos : next - k - 1);
        if (text.empty()) {
            fail(why, "a pattern has an empty part");
            return std::nullopt;
        }
        Segment seg;
        seg.text = std::string(text);
        seg.literal = std::none_of(text.begin(), text.end(), is_wild);
        if (!seg.literal) {
            if (text.size() > kMaxPartLength) {
                fail(why, "a wildcard part is too long");
                return std::nullopt;
            }
            if (!tokenize(text, seg.tokens, why)) return std::nullopt;
            p.literal_ = false;
        }
        p.segments_.push_back(std::move(seg));
        if (p.segments_.size() > kMaxPatternParts) {
            fail(why, "a pattern has too many parts");
            return std::nullopt;
        }
        if (next == std::string_view::npos) break;
        k = next;
    }
    return p;
}

bool Pattern::matches(std::string_view address) const {
    std::vector<std::string_view> parts;
    if (!split_address(address, parts)) return false;

    if (!any_levels_) {
        if (parts.size() != segments_.size()) return false;
        for (std::size_t k = 0; k < parts.size(); ++k)
            if (!match_segment(segments_[k], parts[k])) return false;
        return true;
    }
    // With "//": ok[i][j] says segments[i..] match parts[j..], bottom-up as for
    // characters. Both counts are at most kMaxPatternParts.
    const std::size_t G = segments_.size();
    const std::size_t P = parts.size();
    const std::size_t W = P + 1;
    std::vector<char> ok((G + 1) * W, 0);
    ok[G * W + P] = 1;
    for (std::size_t i = G; i-- > 0;) {
        const Segment& seg = segments_[i];
        for (std::size_t j = P + 1; j-- > 0;) {
            bool v;
            if (seg.any_levels) v = ok[(i + 1) * W + j] || (j < P && ok[i * W + j + 1]);
            else v = j < P && ok[(i + 1) * W + j + 1] && match_segment(seg, parts[j]);
            ok[i * W + j] = v ? 1 : 0;
        }
    }
    return ok[0] != 0;
}

bool match(std::string_view pattern, std::string_view address) {
    const auto p = Pattern::compile(pattern);
    return p && p->matches(address);
}

bool match_part(std::string_view pattern_part, std::string_view part) {
    if (pattern_part.find('/') != std::string_view::npos || part.find('/') != std::string_view::npos) return false;
    if (std::none_of(pattern_part.begin(), pattern_part.end(), is_wild)) return pattern_part == part;
    if (pattern_part.size() > kMaxPartLength) return false;
    std::vector<Token> tokens;
    return tokenize(pattern_part, tokens, nullptr) && match_tokens(tokens, part);
}

} // namespace liveplay::osc
