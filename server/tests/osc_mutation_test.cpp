// ============================================================================
// osc_mutation_test.cpp — 100 000 damaged packets through the OSC codec.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Packets come off the network from anyone the allow-list admits, so decoding
// must refuse damage cleanly and never read past what it was given. Valid
// packets are mutated (bytes flipped or set to the values a parser trips on,
// truncated, extended, sizes overwritten, slices repeated) and decoded from a
// heap block of exactly their size: run under AddressSanitizer, a read one
// byte past the end stops the test. Whatever decodes must re-encode to a
// packet that decodes to the same thing. The same bytes also go through the
// stream decoders in random-sized reads.
// ============================================================================
#include "liveplay/osc/codec.hpp"
#include "liveplay/osc/framing.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace liveplay::osc;

static int failures = 0;
static void check(const char* what, bool ok, const std::string& detail = {}) {
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : "   ", detail.c_str());
    if (!ok) ++failures;
}

static std::vector<std::string> corpus() {
    std::vector<std::string> c;
    c.push_back(encode(Message{"/liveplay/cue/2.35/play", {}}));
    c.push_back(encode(Message{"/liveplay/bus/3/gain", {Arg::real(-6.0f)}}));
    c.push_back(encode(Message{"/liveplay/stop_all", {Arg::string("fade"), Arg::real(2.5f)}}));
    c.push_back(encode(Message{"/liveplay/api", {Arg::string("PATCH"), Arg::string("/api/buses/x"), Arg::string("{\"gainDb\":-3}")}}));
    c.push_back(encode(Message{"/b", {Arg::blob(std::string("\x00\x01\xC0\xDB\xff", 5)), Arg::blob("")}}));
    c.push_back(encode(Message{"/every", {Arg::integer(-1), Arg::real(1.5f), Arg::string("s"), Arg::blob("bl"),
                                          Arg::int64(-2), Arg::timetag(kImmediately), Arg::float64(0.25), Arg::symbol("S"),
                                          Arg::character('c'), Arg::rgba(0x11223344u), Arg::midi(0x00903C7Fu),
                                          Arg::boolean(true), Arg::boolean(false), Arg::nil(), Arg::impulse()}}));
    c.push_back(std::string("/old\0\0\0\0", 8));   // no type tags
    c.push_back(encode(Packet::bundle({Packet::of({"/a", {Arg::integer(1)}}), Packet::of({"/b", {Arg::string("two")}})}, 99)));
    Packet nested = Packet::of({"/deep", {Arg::float64(1.0)}});
    for (int k = 0; k < 4; ++k) nested = Packet::bundle({nested, Packet::of({"/side" + std::to_string(k), {}})});
    c.push_back(encode(nested));
    c.push_back(encode(Packet::bundle({})));
    return c;
}

static void mutate(std::string& s, std::mt19937& rng) {
    static const unsigned char special[] = {0x00, 0xff, 0x80, 0x7f, ',', '/', '#', 0xC0, 0xDB, 'b', 's', 'i', 'h', 'd', '['};
    const int edits = 1 + static_cast<int>(rng() % 4);
    for (int e = 0; e < edits; ++e) {
        const auto pos = [&] { return s.empty() ? std::size_t{0} : static_cast<std::size_t>(rng() % s.size()); };
        switch (rng() % 7) {
            case 0: if (!s.empty()) s[pos()] ^= static_cast<char>(1u << (rng() % 8)); break;
            case 1: if (!s.empty()) s[pos()] = static_cast<char>(special[rng() % sizeof special]); break;
            case 2: s.resize(pos()); break;                                       // truncate
            case 3: for (int k = static_cast<int>(rng() % 9); k-- > 0;) s.push_back(static_cast<char>(rng())); break;   // extend
            case 4: {                                                             // overwrite 4 bytes with a size-like value
                if (s.size() < 4) break;
                const std::size_t at = (rng() % (s.size() / 4)) * 4;
                const std::uint32_t values[] = {0, 1, 3, 4, 0x7fffffffu, 0x80000000u, 0xffffffffu,
                                                static_cast<std::uint32_t>(s.size()), static_cast<std::uint32_t>(rng())};
                const std::uint32_t v = values[rng() % (sizeof values / sizeof values[0])];
                for (int k = 0; k < 4; ++k) s[at + static_cast<std::size_t>(k)] = static_cast<char>((v >> (24 - 8 * k)) & 0xff);
                break;
            }
            case 5: if (!s.empty()) { const auto a = pos(); s.insert(a, s.substr(a, rng() % 12)); } break;   // repeat a slice
            case 6: if (!s.empty()) s.erase(pos(), 1 + rng() % 4); break;          // delete a few bytes
        }
    }
}

int main() {
    const auto seeds = corpus();
    bool seeds_ok = true;
    for (const auto& s : seeds) seeds_ok = seeds_ok && decode(s.data(), s.size()).has_value();
    check("every unmutated packet in the corpus decodes", seeds_ok);

    std::mt19937 rng(20261201);
    const int N = 100000;
    int accepted = 0, refused = 0, unstable = 0, stream_frames = 0;
    std::string first_unstable;
    for (int n = 0; n < N; ++n) {
        std::string s = seeds[rng() % seeds.size()];
        mutate(s, rng);

        // Exactly s.size() bytes on the heap: one byte more read is an ASan error.
        std::unique_ptr<unsigned char[]> exact(new unsigned char[s.size() ? s.size() : 1]);
        if (!s.empty()) std::memcpy(exact.get(), s.data(), s.size());
        std::string why;
        const auto p = decode(exact.get(), s.size(), &why);
        (void)decode_message(exact.get(), s.size());
        if (!p) {
            ++refused;
            if (why.empty()) ++unstable;   // a refusal must say why
            continue;
        }
        ++accepted;
        // What decoded must survive a round trip unchanged.
        const std::string again = encode(*p);
        const auto p2 = decode(again.data(), again.size());
        if (!p2 || encode(*p2) != again) {
            if (unstable++ == 0) first_unstable = "packet " + std::to_string(n);
        }
    }
    // The same mutations through the stream decoders, in random-sized reads.
    for (int n = 0; n < N / 10; ++n) {
        std::string s = seeds[rng() % seeds.size()];
        std::string stream = (n % 2) ? slip_frame(s) + slip_frame(seeds[0]) : length_prefix_frame(s) + length_prefix_frame(seeds[0]);
        mutate(stream, rng);
        StreamDecoder d;
        for (std::size_t k = 0; k < stream.size();) {
            const std::size_t len = std::min<std::size_t>(1 + rng() % 64, stream.size() - k);
            std::unique_ptr<unsigned char[]> chunk(new unsigned char[len]);
            std::memcpy(chunk.get(), stream.data() + k, len);
            const bool open = d.feed(chunk.get(), len, [&](std::string_view f) {
                ++stream_frames;
                std::unique_ptr<unsigned char[]> exact(new unsigned char[f.size() ? f.size() : 1]);
                if (!f.empty()) std::memcpy(exact.get(), f.data(), f.size());
                (void)decode(exact.get(), f.size());
            });
            if (!open) break;
            k += len;
        }
    }

    check("100 000 mutated packets decoded or refused without crashing", true,
          std::to_string(accepted) + " accepted, " + std::to_string(refused) + " refused");
    check("the mutations reached both outcomes", accepted > 1000 && refused > 1000);
    check("every refusal said why, and everything accepted round-trips", unstable == 0, first_unstable);
    check("the stream decoders took 10 000 mutated streams", stream_frames > 0, std::to_string(stream_frames) + " frames delivered");

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
