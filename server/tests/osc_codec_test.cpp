// ============================================================================
// osc_codec_test.cpp — standalone assertions for liveplay/osc/codec.hpp.
// ----------------------------------------------------------------------------
// No test framework: each check prints PASS/FAIL and the binary exits non-zero
// if anything failed.
//
// Pinned here: the OSC 1.0 specification's own byte-level examples; a round
// trip for every OSC 1.0/1.1 type, at the padding boundaries; bundles, nested
// and in order; a corpus of malformed packets, each refused for its own
// reason; and the event plugins' view through liveplay/events/osc.hpp, which
// must behave exactly as the codec it replaced did.
// ============================================================================
#include "liveplay/events/osc.hpp"
#include "liveplay/osc/codec.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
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

static std::string hex(const std::string& s) {
    std::string out;
    char buf[4];
    for (unsigned char c : s) {
        std::snprintf(buf, sizeof buf, "%02x ", c);
        out += buf;
    }
    return out;
}

// Same value, compared by type; floats by their bits, so NaN and -0 round trip too.
static bool same(const Arg& a, const Arg& b) {
    if (a.type != b.type) return false;
    switch (a.type) {
        case 'i': case 'c': case 'r': case 'm': return a.i == b.i;
        case 'h': return a.h == b.h;
        case 't': return a.t == b.t;
        case 'f': return std::memcmp(&a.f, &b.f, sizeof a.f) == 0;
        case 'd': return std::memcmp(&a.d, &b.d, sizeof a.d) == 0;
        case 's': case 'S': case 'b': return a.s == b.s;
        default: return true;
    }
}
static bool same(const Message& a, const Message& b) {
    if (a.address != b.address || a.args.size() != b.args.size()) return false;
    for (std::size_t k = 0; k < a.args.size(); ++k)
        if (!same(a.args[k], b.args[k])) return false;
    return true;
}

static std::optional<Message> round_trip(const Message& m) {
    const std::string wire = encode(m);
    return decode_message(wire.data(), wire.size());
}

static void refused(const char* what, const std::string& wire, const char* reason_fragment) {
    std::string why;
    const auto p = decode(wire.data(), wire.size(), &why);
    check(what, !p && why.find(reason_fragment) != std::string::npos, "why: " + why);
}

int main() {
    // --- The OSC 1.0 specification's examples, byte for byte -----------------
    {
        const Message m{"/oscillator/4/frequency", {Arg::real(440.0f)}};
        const std::string expected = bytes({
            0x2f, 0x6f, 0x73, 0x63, 0x69, 0x6c, 0x6c, 0x61, 0x74, 0x6f, 0x72, 0x2f, 0x34, 0x2f, 0x66, 0x72,
            0x65, 0x71, 0x75, 0x65, 0x6e, 0x63, 0x79, 0x00, 0x2c, 0x66, 0x00, 0x00, 0x43, 0xdc, 0x00, 0x00});
        check("spec: /oscillator/4/frequency ,f 440.0 encodes to the spec's bytes", encode(m) == expected, hex(encode(m)));
        const auto back = decode_message(expected.data(), expected.size());
        check("spec: and decodes back", back && same(*back, m));
    }
    {
        const Message m{"/foo", {Arg::integer(1000), Arg::integer(-1), Arg::string("hello"), Arg::real(1.234f), Arg::real(5.678f)}};
        const std::string expected = bytes({
            0x2f, 0x66, 0x6f, 0x6f, 0x00, 0x00, 0x00, 0x00, 0x2c, 0x69, 0x69, 0x73, 0x66, 0x66, 0x00, 0x00,
            0x00, 0x00, 0x03, 0xe8, 0xff, 0xff, 0xff, 0xff, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x00, 0x00, 0x00,
            0x3f, 0x9d, 0xf3, 0xb6, 0x40, 0xb5, 0xb2, 0x2d});
        check("spec: /foo ,iisff encodes to the spec's bytes", encode(m) == expected, hex(encode(m)));
        const auto back = decode_message(expected.data(), expected.size());
        check("spec: and decodes back", back && same(*back, m));
    }

    // --- Every type round-trips ---------------------------------------------
    const float fnan = std::numeric_limits<float>::quiet_NaN();
    const double dnan = std::numeric_limits<double>::quiet_NaN();
    const std::vector<std::pair<const char*, Arg>> one = {
        {"i 0", Arg::integer(0)},
        {"i min", Arg::integer(std::numeric_limits<std::int32_t>::min())},
        {"i max", Arg::integer(std::numeric_limits<std::int32_t>::max())},
        {"f -0.0", Arg::real(-0.0f)},
        {"f inf", Arg::real(std::numeric_limits<float>::infinity())},
        {"f NaN", Arg::real(fnan)},
        {"s empty", Arg::string("")},
        {"s 3 chars (pads to 4)", Arg::string("abc")},
        {"s 4 chars (pads to 8)", Arg::string("abcd")},
        {"s UTF-8", Arg::string("Caf\xc3\xa9 \xe2\x80\x93 2,35")},
        {"b empty", Arg::blob("")},
        {"b 1 byte", Arg::blob("x")},
        {"b 4 bytes", Arg::blob("wxyz")},
        {"b 5 bytes with NULs", Arg::blob(std::string("a\0b\0c", 5))},
        {"h min", Arg::int64(std::numeric_limits<std::int64_t>::min())},
        {"h max", Arg::int64(std::numeric_limits<std::int64_t>::max())},
        {"t immediately", Arg::timetag(kImmediately)},
        {"t a date", Arg::timetag(0xE8A1B2C3D4E5F607ull)},
        {"d pi", Arg::float64(3.141592653589793)},
        {"d NaN", Arg::float64(dnan)},
        {"S symbol", Arg::symbol("sym")},
        {"c char", Arg::character('A')},
        {"c high char", Arg::character(static_cast<char>(0xE9))},
        {"r colour", Arg::rgba(0xFF8000C0u)},
        {"m MIDI", Arg::midi(0x00903C7Fu)},
        {"T", Arg::boolean(true)},
        {"F", Arg::boolean(false)},
        {"N", Arg::nil()},
        {"I", Arg::impulse()},
    };
    std::vector<Arg> all;
    for (const auto& [name, arg] : one) {
        const Message m{"/t", {arg}};
        const auto back = round_trip(m);
        check((std::string("round trip ") + name).c_str(), back && same(*back, m));
        all.push_back(arg);
    }
    {
        const Message m{"/every/type", all};
        const std::string wire = encode(m);
        const auto back = decode_message(wire.data(), wire.size());
        check("round trip: one message with every type", back && same(*back, m));
        check("every encoded message is a multiple of 4 bytes", wire.size() % 4 == 0, std::to_string(wire.size()));
    }
    check("a 3-character string takes 4 bytes", encode(Message{"/a", {Arg::string("abc")}}).size() == 4 + 4 + 4);
    check("a 4-character string takes 8 bytes", encode(Message{"/a", {Arg::string("abcd")}}).size() == 4 + 4 + 8);
    check("a 5-byte blob takes its size plus 8 bytes", encode(Message{"/a", {Arg::blob("12345")}}).size() == 4 + 4 + 4 + 8);
    check("no arguments still writes the ',' tag", encode(Message{"/a", {}}) == bytes({'/', 'a', 0, 0, ',', 0, 0, 0}));
    {
        const std::string wire = encode(Message{"/n", {Arg::integer(7)}});
        check("i is big-endian on the wire", wire.substr(8) == bytes({0, 0, 0, 7}), hex(wire));
        const std::string h = encode(Message{"/n", {Arg::int64(0x0102030405060708)}});
        check("h is big-endian on the wire", h.substr(8) == bytes({1, 2, 3, 4, 5, 6, 7, 8}), hex(h));
    }

    // --- Lenient where OSC 1.0 says to be ------------------------------------
    {
        const std::string wire = bytes({'/', 'a', 'b', 'c', 0, 0, 0, 0});
        const auto m = decode_message(wire.data(), wire.size());
        check("no type-tag string: accepted as a message with no arguments", m && m->address == "/abc" && m->args.empty());
    }
    {
        std::string wire = encode(Message{"/a", {Arg::integer(1)}});
        wire += bytes({9, 9, 9, 9});
        const auto m = decode_message(wire.data(), wire.size());
        check("bytes after the last argument are ignored", m && m->args.size() == 1 && m->args[0].i == 1);
    }

    // --- Bundles --------------------------------------------------------------
    {
        const Packet empty = Packet::bundle({}, 42);
        const std::string wire = encode(empty);
        const auto back = decode(wire.data(), wire.size());
        check("an empty bundle round-trips with its timetag", back && back->is_bundle && back->time == 42 && back->elements.empty());
        check("an empty bundle is 16 bytes", wire.size() == 16);
    }
    {
        Packet inner = Packet::bundle({Packet::of({"/b", {Arg::integer(2)}}), Packet::of({"/c", {}})}, 7);
        Packet deepest = Packet::bundle({Packet::of({"/e", {Arg::string("deep")}})});
        inner.elements.push_back(deepest);
        const Packet outer = Packet::bundle({Packet::of({"/a", {Arg::integer(1)}}), inner, Packet::of({"/d", {}})});
        const std::string wire = encode(outer);
        const auto back = decode(wire.data(), wire.size());
        std::vector<std::string> order;
        if (back) for_each_message(*back, [&](const Message& m) { order.push_back(m.address); });
        const std::vector<std::string> expected = {"/a", "/b", "/c", "/e", "/d"};
        check("nested bundles decode, every message in the order sent", order == expected);
        check("a nested bundle keeps its own timetag", back && back->elements.size() == 3 && back->elements[1].is_bundle && back->elements[1].time == 7);
        check("decode_message refuses a bundle", !decode_message(wire.data(), wire.size()));
    }
    {
        Packet p = Packet::of({"/x", {}});
        for (int k = 0; k < kMaxBundleDepth; ++k) p = Packet::bundle({p});
        const std::string ok = encode(p);
        check("bundles nested to the limit decode", decode(ok.data(), ok.size()).has_value());
        const std::string deep = encode(Packet::bundle({p}));
        refused("one level deeper is refused", deep, "nested too deeply");
    }

    // --- Malformed packets: each refused, for its own reason ------------------
    refused("empty packet", "", "empty");
    refused("neither '/' nor '#bundle'", bytes({'x', 0, 0, 0}), "neither");
    refused("address with no terminator", "/abc", "address");
    refused("address with its padding missing", bytes({'/', 'a', 'b', 'c', 0}), "address");
    refused("type tags not starting with ','", bytes({'/', 'a', 0, 0, 'i', 0, 0, 0, 0, 0, 0, 1}), "','");
    refused("type tags with no terminator", bytes({'/', 'a', 0, 0, ',', 'i', 'i', 'i'}), "type tags");
    refused("an int cut short", bytes({'/', 'a', 0, 0, ',', 'i', 0, 0, 0, 0, 1}), "cut short");
    refused("a double cut short", bytes({'/', 'a', 0, 0, ',', 'd', 0, 0, 0, 0, 0, 0}), "cut short");
    refused("a truncated string argument", bytes({'/', 'a', 0, 0, ',', 's', 0, 0, 'h', 'i'}), "string argument");
    refused("a string argument missing its padding", bytes({'/', 'a', 0, 0, ',', 's', 0, 0, 'h', 'i', 'y', 'a', 0}), "string argument");
    refused("a blob whose size runs past the end", bytes({'/', 'a', 0, 0, ',', 'b', 0, 0, 0, 0, 0, 9, 'x', 'y', 0, 0}), "blob");
    refused("a blob whose size is huge", bytes({'/', 'a', 0, 0, ',', 'b', 0, 0, 0xff, 0xff, 0xff, 0xff}), "blob");
    refused("a blob missing its padding", bytes({'/', 'a', 0, 0, ',', 'b', 0, 0, 0, 0, 0, 3, 'x', 'y', 'z'}), "blob");
    refused("an unknown type tag", bytes({'/', 'a', 0, 0, ',', 'x', 0, 0}), "unknown type tag");
    refused("an array tag (not supported)", bytes({'/', 'a', 0, 0, ',', '[', 'i', ']', 0, 0, 0, 0, 0, 0, 0, 1}), "unknown type tag");
    refused("'#bundle' shorter than its header", bytes({'#', 'b', 'u', 'n', 'd', 'l', 'e', 0}), "neither");
    refused("'#bundlx' is not a bundle", bytes({'#', 'b', 'u', 'n', 'd', 'l', 'x', 0, 0, 0, 0, 0, 0, 0, 0, 1}), "neither");
    {
        std::string head = encode(Packet::bundle({}));
        refused("a bundle element whose size runs past the end", head + bytes({0, 0, 0, 8, '/', 'a', 0, 0}), "past the end");
        refused("a bundle element of size 0", head + bytes({0, 0, 0, 0}), "zero");
        refused("a bundle element size not a multiple of 4", head + bytes({0, 0, 0, 5, '/', 'a', 0, 0, 0}), "multiple of 4");
        refused("a bundle element's size cut short", head + bytes({0, 0}), "cut short");
        refused("a bundle element that is not a packet", head + bytes({0, 0, 0, 4, 'z', 0, 0, 0}), "neither");
        refused("a bad message inside a bundle refuses the whole bundle",
                head + bytes({0, 0, 0, 8, '/', 'a', 0, 0, ',', 0, 0, 0}) + bytes({0, 0, 0, 8, '/', 'b', 0, 0, ',', 'x', 0, 0}),
                "unknown type tag");
    }

    // --- The event plugins' view (liveplay/events/osc.hpp) --------------------
    {
        namespace ev = liveplay::events::osc;
        // Every type the osc and xair plugins send, byte for byte as the old
        // codec wrote them.
        ev::Arg tag_t; tag_t.type = 'T';
        ev::Arg tag_f; tag_f.type = 'F';
        ev::Arg tag_n; tag_n.type = 'N';
        ev::Arg blob; blob.type = 'b'; blob.s = "abc";
        const ev::Message m{"/x", {tag_t, tag_f, tag_n, blob}};
        const std::string expected = bytes({'/', 'x', 0, 0, ',', 'T', 'F', 'N', 'b', 0, 0, 0, 0, 0, 0, 3, 'a', 'b', 'c', 0});
        check("events: T F N b encode as before", ev::encode(m) == expected, hex(ev::encode(m)));
        const auto back = ev::decode(expected.data(), expected.size());
        check("events: and decode as before", back && back->args.size() == 4 && back->args[3].s == "abc");
        const std::string get = ev::encode({"/-stat/tape/state", {}});
        check("events: a get (address alone) still carries ','", get.size() == 24 && get[20] == ',');
        const std::string bundle = encode(Packet::bundle({Packet::of({"/a", {}})}));
        check("events: decode still refuses a bundle", !ev::decode(bundle.data(), bundle.size()));
        check("events: decode still refuses an unknown type", !ev::decode("/a\0\0,x\0\0", 8));
        check("events: number() of i f T F N s as before",
              ev::Arg::integer(-3).number() == -3 && ev::Arg::real(0.5f).number() == 0.5 && ev::Arg::boolean(true).number() == 1.0 &&
              ev::Arg::boolean(false).number() == 0.0 && ev::Arg{}.number() == 0.0 && ev::Arg::string("2.5").number() == 2.5 &&
              ev::Arg::string("level").number() == 0.0);
        check("events: text() of i f s T F N as before",
              ev::Arg::integer(42).text() == "42" && ev::Arg::real(0.5f).text() == "0.500000" && ev::Arg::string("hi").text() == "hi" &&
              ev::Arg::boolean(true).text() == "true" && ev::Arg::boolean(false).text() == "false" && ev::Arg{}.text().empty());
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "OK", failures);
    return failures ? 1 : 0;
}
