// ============================================================================
// osc_framing_test.cpp — standalone assertions for liveplay/osc/framing.hpp.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// TCP hands over bytes in whatever pieces the network chose, so every decoder
// here is fed the same streams whole, a byte at a time, and split at every
// possible point, and must produce the same packets each time. Also pinned:
// SLIP escapes, garbage and damaged frames (dropped, decoding carries on),
// impossible length prefixes (the connection must close), and framing
// detection from a connection's first byte.
// ============================================================================
#include "liveplay/osc/codec.hpp"
#include "liveplay/osc/framing.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace liveplay::osc;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static std::string bytes(std::initializer_list<int> list) {
    std::string s;
    for (int b : list) s.push_back(static_cast<char>(b));
    return s;
}

using Packets = std::vector<std::string>;

static Packets slip_all(const std::string& stream, std::size_t chunk, std::size_t* dropped = nullptr) {
    SlipDecoder d;
    Packets out;
    for (std::size_t k = 0; k < stream.size(); k += chunk)
        d.feed(stream.data() + k, std::min(chunk, stream.size() - k), [&](std::string_view p) { out.emplace_back(p); });
    if (dropped) *dropped = d.dropped();
    return out;
}

static bool length_all(const std::string& stream, std::size_t chunk, Packets& out, std::size_t* dropped = nullptr) {
    LengthPrefixDecoder d;
    bool ok = true;
    for (std::size_t k = 0; k < stream.size() && ok; k += chunk)
        ok = d.feed(stream.data() + k, std::min(chunk, stream.size() - k), [&](std::string_view p) { out.emplace_back(p); });
    if (dropped) *dropped = d.dropped();
    return ok;
}

// Every split of `stream` into two reads gives `expected`.
template <class Decode>
static bool every_split(const std::string& stream, const Packets& expected, Decode decode) {
    for (std::size_t cut = 0; cut <= stream.size(); ++cut)
        if (decode(stream.substr(0, cut), stream.substr(cut)) != expected) return false;
    return true;
}

int main() {
    const std::string a = encode(Message{"/a", {Arg::integer(1)}});
    // A packet with SLIP's END (0xC0) and ESC (0xDB) inside it, in a blob.
    const std::string tricky = encode(Message{"/b", {Arg::blob(bytes({0xC0, 0xDB, 0xC0, 0xDB, 0xDC, 0xDD}))}});
    const std::string c = encode(Packet::bundle({Packet::of({"/c", {Arg::string("x")}})}));

    // --- Detection ------------------------------------------------------------
    check("first byte 0x00: length prefix", detect_framing(0x00) == Framing::length_prefix);
    check("first byte END: SLIP", detect_framing(0xC0) == Framing::slip);
    check("first byte '/': SLIP without a leading END", detect_framing('/') == Framing::slip);
    check("first byte '#': SLIP without a leading END", detect_framing('#') == Framing::slip);
    check("first byte 'G' (an HTTP request): not OSC", detect_framing('G') == Framing::unknown);
    check("first byte 0x16 (a TLS hello): not OSC", detect_framing(0x16) == Framing::unknown);

    // --- SLIP -----------------------------------------------------------------
    {
        const std::string framed = slip_frame(tricky);
        const std::string body = framed.substr(1, framed.size() - 2);
        check("SLIP: double-END framing", framed.front() == '\xC0' && framed.back() == '\xC0');
        check("SLIP: no END inside the frame", body.find('\xC0') == std::string::npos);
        check("SLIP: END escapes to ESC ESC_END, ESC to ESC ESC_ESC",
              framed.find(bytes({0xDB, 0xDC, 0xDB, 0xDD, 0xDB, 0xDC, 0xDB, 0xDD, 0xDC, 0xDD})) != std::string::npos);
    }
    {
        const std::string stream = slip_frame(a) + slip_frame(tricky) + slip_frame(c);
        const Packets expected = {a, tricky, c};
        check("SLIP: three packets in one read", slip_all(stream, stream.size()) == expected);
        check("SLIP: one byte per read", slip_all(stream, 1) == expected);
        check("SLIP: split at every point", every_split(stream, expected, [](const std::string& x, const std::string& y) {
                  SlipDecoder d;
                  Packets out;
                  auto sink = [&](std::string_view p) { out.emplace_back(p); };
                  d.feed(x.data(), x.size(), sink);
                  d.feed(y.data(), y.size(), sink);
                  return out;
              }));
        // single-END senders: no END before each packet
        std::string single;
        for (const auto& p : expected) single += slip_frame(p).substr(1);
        check("SLIP: single-END framing too", slip_all(single, 3) == expected);
    }
    {
        std::size_t dropped = 0;
        const std::string stream = bytes({0xC0, 0xC0, 0xC0}) + slip_frame(a) + bytes({0xC0, 0xC0});
        check("SLIP: empty frames are nothing", slip_all(stream, 2, &dropped) == Packets{a} && dropped == 0);
    }
    {
        // Line noise between frames is a frame of its own: SLIP hands it over
        // and the codec refuses it. The packets around it are unharmed.
        const std::string noise = "HELLO?";
        const std::string stream = slip_frame(a) + noise + bytes({0xC0}) + slip_frame(c);
        const Packets got = slip_all(stream, 5);
        check("SLIP: garbage between frames does not disturb the frames around it",
              got.size() == 3 && got[0] == a && got[1] == noise && got[2] == c);
        check("SLIP: and the codec refuses the garbage", !decode(got[1].data(), got[1].size()));
    }
    {
        std::size_t dropped = 0;
        const std::string stream = bytes({0xC0, '/', 'x', 0xDB, 'Q', 0, 0xC0}) + slip_frame(a);
        check("SLIP: a bad escape drops that frame only", slip_all(stream, 4, &dropped) == Packets{a} && dropped == 1);
    }
    {
        std::size_t dropped = 0;
        const std::string stream = bytes({0xC0, '/', 'x', 0xDB, 0xC0}) + slip_frame(a);
        check("SLIP: ESC right before END drops that frame only", slip_all(stream, 1, &dropped) == Packets{a} && dropped == 1);
    }
    {
        SlipDecoder d(64);
        Packets out;
        std::string big(200, 'x');
        big[0] = '/';
        const std::string stream = slip_frame(big) + slip_frame(a);
        d.feed(stream.data(), stream.size(), [&](std::string_view p) { out.emplace_back(p); });
        check("SLIP: a frame over the limit is dropped, the next one decodes", out == Packets{a} && d.dropped() == 1);
    }

    // --- Length prefix --------------------------------------------------------
    {
        const std::string stream = length_prefix_frame(a) + length_prefix_frame(tricky) + length_prefix_frame(c);
        const Packets expected = {a, tricky, c};
        Packets whole, single;
        check("length: three packets in one read", length_all(stream, stream.size(), whole) && whole == expected);
        check("length: one byte per read", length_all(stream, 1, single) && single == expected);
        check("length: split at every point, the size bytes included",
              every_split(stream, expected, [](const std::string& x, const std::string& y) {
                  LengthPrefixDecoder d;
                  Packets out;
                  auto sink = [&](std::string_view p) { out.emplace_back(p); };
                  d.feed(x.data(), x.size(), sink);
                  d.feed(y.data(), y.size(), sink);
                  return out;
              }));
        check("length: the prefix is a big-endian int32", length_prefix_frame(a).substr(0, 4) == bytes({0, 0, 0, static_cast<int>(a.size())}));
    }
    {
        Packets out;
        std::size_t dropped = 0;
        const std::string stream = bytes({0, 0, 0, 0}) + length_prefix_frame(a);
        check("length: a zero size is skipped and counted", length_all(stream, 3, out, &dropped) && out == Packets{a} && dropped == 1);
    }
    {
        LengthPrefixDecoder d;
        Packets out;
        auto sink = [&](std::string_view p) { out.emplace_back(p); };
        const std::string over = bytes({0, 1, 0, 1});   // 64 KiB + 1
        const bool first = d.feed(over.data(), over.size(), sink);
        const bool after = d.feed(a.data(), a.size(), sink);
        check("length: a size over 64 KiB closes the connection", !first && !after && out.empty());
    }
    {
        LengthPrefixDecoder d;
        const std::string negative = bytes({0xff, 0xff, 0xff, 0xfc});
        check("length: a negative size closes the connection", !d.feed(negative.data(), negative.size(), [](std::string_view) {}));
    }
    {
        std::string big(kMaxPacketSize, 'x');
        big[0] = '/';
        Packets out;
        check("length: exactly 64 KiB is accepted", length_all(length_prefix_frame(big), 1000, out) && out.size() == 1 && out[0] == big);
    }

    // --- One connection, detection included ----------------------------------
    {
        StreamDecoder d;
        Packets out;
        const std::string stream = length_prefix_frame(a) + length_prefix_frame(c);
        const bool ok = d.feed(stream.data(), stream.size(), [&](std::string_view p) { out.emplace_back(p); });
        check("stream: a length-prefixed client is detected", ok && d.framing() == Framing::length_prefix && out == Packets{a, c});
        check("stream: and answered with a length prefix", d.frame(a) == length_prefix_frame(a));
    }
    {
        StreamDecoder d;
        Packets out;
        const std::string stream = slip_frame(a) + slip_frame(c);
        const bool ok = d.feed(stream.data(), stream.size(), [&](std::string_view p) { out.emplace_back(p); });
        check("stream: a SLIP client is detected", ok && d.framing() == Framing::slip && out == Packets{a, c});
        check("stream: and answered in SLIP", d.frame(a) == slip_frame(a));
    }
    {
        StreamDecoder d;
        const std::string http = "GET / HTTP/1.1\r\n\r\n";
        const bool first = d.feed(http.data(), http.size(), [](std::string_view) {});
        const bool after = d.feed(a.data(), a.size(), [](std::string_view) {});
        check("stream: a client that isn't OSC is closed", !first && !after && d.framing() == Framing::unknown);
    }
    {
        // A long stream in random-sized reads, both framings.
        std::mt19937 rng(20261201);
        Packets sent;
        for (int k = 0; k < 500; ++k)
            sent.push_back(encode(Message{"/r/" + std::to_string(k), {Arg::integer(k), Arg::blob(std::string(static_cast<std::size_t>(k % 37), static_cast<char>(0xC0 + k % 32)))}}));
        for (const bool slip : {true, false}) {
            std::string stream;
            for (const auto& p : sent) stream += slip ? slip_frame(p) : length_prefix_frame(p);
            StreamDecoder d;
            Packets got;
            bool ok = true;
            for (std::size_t k = 0; k < stream.size() && ok;) {
                const std::size_t n = std::min<std::size_t>(1 + rng() % 300, stream.size() - k);
                ok = d.feed(stream.data() + k, n, [&](std::string_view p) { got.emplace_back(p); });
                k += n;
            }
            check(slip ? "stream: 500 SLIP packets in random reads, all in order" : "stream: 500 length-prefixed packets in random reads, all in order",
                  ok && got == sent);
        }
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
