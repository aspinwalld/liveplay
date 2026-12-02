// =============================================================================
// osc/framing.cpp — SLIP and length-prefix stream framing (see framing.hpp)
// =============================================================================
#include "liveplay/osc/framing.hpp"

#include <algorithm>
#include <cstdint>

namespace liveplay::osc {
namespace {

// RFC 1055.
constexpr unsigned char kEnd = 0xC0;
constexpr unsigned char kEsc = 0xDB;
constexpr unsigned char kEscEnd = 0xDC;
constexpr unsigned char kEscEsc = 0xDD;

} // namespace

Framing detect_framing(unsigned char first_byte) {
    switch (first_byte) {
        case 0x00: return Framing::length_prefix;
        case kEnd: case '/': case '#': return Framing::slip;
        default: return Framing::unknown;
    }
}

std::string slip_frame(std::string_view packet) {
    std::string out;
    out.reserve(packet.size() + packet.size() / 8 + 2);
    out.push_back(static_cast<char>(kEnd));
    for (const char ch : packet) {
        const auto b = static_cast<unsigned char>(ch);
        if (b == kEnd) {
            out.push_back(static_cast<char>(kEsc));
            out.push_back(static_cast<char>(kEscEnd));
        } else if (b == kEsc) {
            out.push_back(static_cast<char>(kEsc));
            out.push_back(static_cast<char>(kEscEsc));
        } else {
            out.push_back(ch);
        }
    }
    out.push_back(static_cast<char>(kEnd));
    return out;
}

std::string length_prefix_frame(std::string_view packet) {
    const auto n = static_cast<std::uint32_t>(packet.size());
    std::string out;
    out.reserve(packet.size() + 4);
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>((n >> shift) & 0xff));
    out.append(packet.data(), packet.size());
    return out;
}

void SlipDecoder::feed(const void* data, std::size_t size, const PacketSink& sink) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t k = 0; k < size; ++k) {
        unsigned char b = p[k];
        if (b == kEnd) {
            // END closes a frame. Back-to-back ENDs (double-END framing) make
            // empty frames, which are nothing, not errors.
            if (bad_ || escaped_) {
                ++dropped_;
            } else if (!frame_.empty()) {
                sink(std::string_view(frame_));
            }
            frame_.clear();
            bad_ = false;
            escaped_ = false;
            continue;
        }
        if (bad_) continue;   // discarding up to the next END
        if (escaped_) {
            escaped_ = false;
            if (b == kEscEnd) b = kEnd;
            else if (b == kEscEsc) b = kEsc;
            else {
                bad_ = true;   // ESC followed by anything else: the frame is damaged
                continue;
            }
        } else if (b == kEsc) {
            escaped_ = true;
            continue;
        }
        if (frame_.size() >= max_) {
            bad_ = true;   // too long: stop keeping its bytes
            frame_.clear();
            continue;
        }
        frame_.push_back(static_cast<char>(b));
    }
}

bool LengthPrefixDecoder::feed(const void* data, std::size_t size, const PacketSink& sink) {
    if (failed_) return false;
    const auto* p = static_cast<const unsigned char*>(data);
    std::size_t k = 0;
    while (k < size) {
        if (!have_size_) {
            const std::size_t take = std::min<std::size_t>(4 - buf_.size(), size - k);
            buf_.append(reinterpret_cast<const char*>(p + k), take);
            k += take;
            if (buf_.size() < 4) break;
            const auto* s = reinterpret_cast<const unsigned char*>(buf_.data());
            const std::uint32_t n = (std::uint32_t{s[0]} << 24) | (std::uint32_t{s[1]} << 16) |
                                    (std::uint32_t{s[2]} << 8) | std::uint32_t{s[3]};
            buf_.clear();
            if (n > max_) {   // over the limit, or negative as an int32: the stream is lost
                failed_ = true;
                return false;
            }
            if (n == 0) {
                ++dropped_;
                continue;
            }
            want_ = n;
            have_size_ = true;
            buf_.reserve(want_);
        }
        const std::size_t take = std::min(want_ - buf_.size(), size - k);
        buf_.append(reinterpret_cast<const char*>(p + k), take);
        k += take;
        if (buf_.size() == want_) {
            sink(std::string_view(buf_));
            buf_.clear();
            have_size_ = false;
            want_ = 0;
        }
    }
    return true;
}

bool StreamDecoder::feed(const void* data, std::size_t size, const PacketSink& sink) {
    if (failed_) return false;
    if (size == 0) return true;
    if (framing_ == Framing::unknown) {
        framing_ = detect_framing(*static_cast<const unsigned char*>(data));
        if (framing_ == Framing::unknown) {
            failed_ = true;
            return false;
        }
    }
    if (framing_ == Framing::slip) {
        slip_.feed(data, size, sink);
        return true;
    }
    if (!length_.feed(data, size, sink)) {
        failed_ = true;
        return false;
    }
    return true;
}

std::string StreamDecoder::frame(std::string_view packet) const {
    return framing_ == Framing::length_prefix ? length_prefix_frame(packet) : slip_frame(packet);
}

} // namespace liveplay::osc
