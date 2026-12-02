#pragma once
// =============================================================================
// liveplay/osc/framing.hpp — OSC packets over a byte stream (TCP)
// -----------------------------------------------------------------------------
// A stream has no packet boundaries, so OSC adds them. OSC 1.0 sends each
// packet after a big-endian int32 length. OSC 1.1 uses SLIP (RFC 1055), sent
// "double-END": an END before and after each packet, so a receiver resyncs
// after line noise. LivePlay's TCP port takes either, decided by the first byte
// a client sends, and answers in the same framing (docs/osc/OSC_OVERVIEW.md,
// D-04). Eos defaults to the length prefix; QLab and OSC 1.1 tools use SLIP.
//
// The decoders take reads of any size, split anywhere, and hold at most one
// packet's worth of bytes.
// =============================================================================
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace liveplay::osc {

// The largest packet accepted on a stream (and the reassembly buffer's bound).
inline constexpr std::size_t kMaxPacketSize = 64 * 1024;

enum class Framing { unknown, slip, length_prefix };

// Decides a connection's framing from the first byte it sends:
//   0x00      a length prefix (any size up to 64 KiB starts with a zero byte)
//   0xC0      SLIP END: double-END SLIP
//   '/', '#'  SLIP from a sender that only ends packets with END (RFC 1055's
//             original form); a length prefix can never start with these
//   other     not OSC; the caller closes the connection
Framing detect_framing(unsigned char first_byte);

// One packet framed for a stream.
std::string slip_frame(std::string_view packet);            // END, escaped bytes, END
std::string length_prefix_frame(std::string_view packet);   // int32 size, then the bytes

// Receives each whole packet, in order. The view is valid only during the call.
using PacketSink = std::function<void(std::string_view packet)>;

// SLIP never needs to close a connection: a frame with a bad escape, or one
// longer than the limit, is dropped (and counted) and decoding carries on from
// the next END. Bytes past the limit are not kept.
class SlipDecoder {
public:
    explicit SlipDecoder(std::size_t max_packet = kMaxPacketSize) : max_(max_packet) {}
    void feed(const void* data, std::size_t size, const PacketSink& sink);
    std::size_t dropped() const { return dropped_; }

private:
    std::string frame_;
    std::size_t max_;
    std::size_t dropped_ = 0;
    bool escaped_ = false;   // the previous byte was ESC (it may have ended the last read)
    bool bad_ = false;       // this frame is being discarded up to its END
};

// A length prefix can't be resynchronised: once a size is impossible (over the
// limit, or negative as an int32) nothing after it can be trusted, so feed()
// returns false and the caller closes the connection. A zero size is an empty
// frame: skipped and counted.
class LengthPrefixDecoder {
public:
    explicit LengthPrefixDecoder(std::size_t max_packet = kMaxPacketSize) : max_(max_packet) {}
    bool feed(const void* data, std::size_t size, const PacketSink& sink);
    std::size_t dropped() const { return dropped_; }

private:
    std::string buf_;          // the size bytes, then the packet
    std::size_t want_ = 0;     // the packet's size once the 4 size bytes are in
    bool have_size_ = false;
    bool failed_ = false;
    std::size_t max_;
    std::size_t dropped_ = 0;
};

// One TCP connection: detects the framing from the first byte, then decodes.
// feed() returns false when the connection should close: the first byte isn't
// OSC, or a length prefix is impossible. After that it ignores everything.
class StreamDecoder {
public:
    explicit StreamDecoder(std::size_t max_packet = kMaxPacketSize) : slip_(max_packet), length_(max_packet) {}
    bool feed(const void* data, std::size_t size, const PacketSink& sink);
    Framing framing() const { return framing_; }
    // A reply in the connection's framing (SLIP until the client has spoken).
    std::string frame(std::string_view packet) const;
    std::size_t dropped() const { return slip_.dropped() + length_.dropped(); }

private:
    Framing framing_ = Framing::unknown;
    bool failed_ = false;
    SlipDecoder slip_;
    LengthPrefixDecoder length_;
};

} // namespace liveplay::osc
