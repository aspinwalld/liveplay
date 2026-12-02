#pragma once
// =============================================================================
// liveplay/osc/codec.hpp — OSC 1.0 / 1.1 packets: messages and bundles
// -----------------------------------------------------------------------------
// The one OSC codec in LivePlay. The event plugins (`osc`, `xair`) reach it
// through liveplay/events/osc.hpp; the OSC control interface (docs/osc/) uses it
// directly. It depends on nothing but the standard library, so it builds into
// the server and into its tests alone (docs/osc/OSC_DEV_GUIDE.md §2).
//
// Decoding takes untrusted bytes off the network. Every read is checked against
// the size given, and a packet that is wrong anywhere is refused whole: a bundle
// with one bad element is not half-run. Timetags are parsed and kept, but
// LivePlay runs every bundle immediately, in order (timetag scheduling is
// deferred work in docs/osc/OSC_OVERVIEW.md).
// =============================================================================
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace liveplay::osc {

// The timetag meaning "immediately": 63 zero bits, then a one (OSC 1.0).
inline constexpr std::uint64_t kImmediately = 1;

// Bundles nested deeper than this are refused. Each level costs 20 bytes, so a
// 64 KiB packet could otherwise ask for thousands of recursive calls.
inline constexpr int kMaxBundleDepth = 16;

struct Arg {
    // OSC 1.0 required:            i int32, f float32, s string, b blob.
    // OSC 1.0 optional, 1.1 required: h int64, t timetag, d float64, S symbol,
    //   c char, r RGBA colour, m MIDI message, T true, F false, N nil, I impulse.
    // Encoding an Arg whose type is none of these writes its tag and no data, as
    // the event plugins always did; decoders (this one included) refuse it.
    char          type = 'N';
    std::int32_t  i = 0;     // i; also c (the character), r (0xRRGGBBAA), m (port, status, data1, data2)
    std::int64_t  h = 0;     // h
    std::uint64_t t = 0;     // t
    float         f = 0.0f;  // f
    double        d = 0.0;   // d
    std::string   s;         // s and S; b (the blob's bytes)

    static Arg integer(std::int32_t v)  { Arg a; a.type = 'i'; a.i = v; return a; }
    static Arg real(float v)            { Arg a; a.type = 'f'; a.f = v; return a; }
    static Arg string(std::string v)    { Arg a; a.type = 's'; a.s = std::move(v); return a; }
    static Arg boolean(bool v)          { Arg a; a.type = v ? 'T' : 'F'; return a; }
    static Arg blob(std::string bytes)  { Arg a; a.type = 'b'; a.s = std::move(bytes); return a; }
    static Arg int64(std::int64_t v)    { Arg a; a.type = 'h'; a.h = v; return a; }
    static Arg float64(double v)        { Arg a; a.type = 'd'; a.d = v; return a; }
    static Arg symbol(std::string v)    { Arg a; a.type = 'S'; a.s = std::move(v); return a; }
    static Arg character(char v)        { Arg a; a.type = 'c'; a.i = static_cast<unsigned char>(v); return a; }
    static Arg rgba(std::uint32_t v)    { Arg a; a.type = 'r'; a.i = static_cast<std::int32_t>(v); return a; }
    static Arg midi(std::uint32_t v)    { Arg a; a.type = 'm'; a.i = static_cast<std::int32_t>(v); return a; }
    static Arg timetag(std::uint64_t v) { Arg a; a.type = 't'; a.t = v; return a; }
    static Arg nil()                    { Arg a; a.type = 'N'; return a; }
    static Arg impulse()                { Arg a; a.type = 'I'; return a; }

    // The value as a number: i h f d as themselves, c its character code, T and
    // I 1, a string parsed (0 if it isn't a number), anything else 0.
    double number() const;
    // The value as text: strings and blobs as they are, numbers in decimal,
    // T/F as true/false, c as its character, anything else empty.
    std::string text() const;
};

struct Message {
    std::string      address;
    std::vector<Arg> args;
};

// A decoded packet: one message, or a bundle of packets in the order sent.
struct Packet {
    bool                is_bundle = false;
    Message             message;              // when !is_bundle
    std::uint64_t       time = kImmediately;  // when is_bundle
    std::vector<Packet> elements;             // when is_bundle

    static Packet of(Message m) {
        Packet p;
        p.message = std::move(m);
        return p;
    }
    static Packet bundle(std::vector<Packet> elements, std::uint64_t time = kImmediately) {
        Packet p;
        p.is_bundle = true;
        p.time = time;
        p.elements = std::move(elements);
        return p;
    }
};

// One message as an OSC packet. An empty `args` still carries the "," type
// tag, which is how a "get" (the address alone) is written for most devices.
std::string encode(const Message& m);
// A message or a bundle (with its timetag and every element, nested ones too).
std::string encode(const Packet& p);

// A packet from untrusted bytes. nullopt when anything is wrong; `why`, if
// given, says what (for a log line: the bytes themselves can't be trusted).
// Lenient where OSC 1.0 asks for leniency: a message with no type-tag string is
// a message with no arguments, and bytes after the last argument are ignored.
std::optional<Packet> decode(const void* data, std::size_t size, std::string* why = nullptr);

// A packet that must be one message. A bundle is refused like a malformed packet.
std::optional<Message> decode_message(const void* data, std::size_t size, std::string* why = nullptr);

// Every message in a packet, depth first, in the order sent.
template <class F>
void for_each_message(const Packet& p, F&& f) {
    if (!p.is_bundle) {
        f(p.message);
        return;
    }
    for (const auto& e : p.elements) for_each_message(e, f);
}

} // namespace liveplay::osc
