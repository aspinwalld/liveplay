// =============================================================================
// osc/codec.cpp — OSC 1.0 / 1.1 encoding and decoding (see codec.hpp)
// =============================================================================
#include "liveplay/osc/codec.hpp"

#include <cstring>

namespace liveplay::osc {
namespace {

// Strings are NUL-terminated and padded with NULs to a multiple of 4 (a string
// always gets at least one terminator). Blobs are padded the same way.
void put_padded(std::string& out, const std::string& s) {
    out += s;
    out.push_back('\0');
    while (out.size() % 4) out.push_back('\0');
}

void put_be32(std::string& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>((v >> shift) & 0xff));
}

void put_be64(std::string& out, std::uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(static_cast<char>((v >> shift) & 0xff));
}

std::uint32_t get_be32(const unsigned char* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}

std::uint64_t get_be64(const unsigned char* p) {
    return (std::uint64_t{get_be32(p)} << 32) | std::uint64_t{get_be32(p + 4)};
}

void encode_message(std::string& out, const Message& m) {
    std::string tags = ",";
    std::string payload;
    for (const auto& a : m.args) {
        tags += a.type;
        switch (a.type) {
            case 'i': case 'c': case 'r': case 'm':
                put_be32(payload, static_cast<std::uint32_t>(a.i));
                break;
            case 'f': {
                std::uint32_t bits;
                std::memcpy(&bits, &a.f, sizeof bits);
                put_be32(payload, bits);
                break;
            }
            case 'h': put_be64(payload, static_cast<std::uint64_t>(a.h)); break;
            case 't': put_be64(payload, a.t); break;
            case 'd': {
                std::uint64_t bits;
                std::memcpy(&bits, &a.d, sizeof bits);
                put_be64(payload, bits);
                break;
            }
            case 's': case 'S': put_padded(payload, a.s); break;
            case 'b':
                put_be32(payload, static_cast<std::uint32_t>(a.s.size()));
                payload += a.s;
                while (payload.size() % 4) payload.push_back('\0');
                break;
            default: break;   // T F N I: the tag is the value
        }
    }
    put_padded(out, m.address);
    put_padded(out, tags);
    out += payload;
}

void encode_packet(std::string& out, const Packet& p) {
    if (!p.is_bundle) {
        encode_message(out, p.message);
        return;
    }
    out.append("#bundle", 8);   // the literal and its terminating NUL: 8 bytes
    put_be64(out, p.time);
    for (const auto& e : p.elements) {
        std::string element;
        encode_packet(element, e);
        put_be32(out, static_cast<std::uint32_t>(element.size()));
        out += element;
    }
}

// Reads within [p, p + size). Every read checks the remaining length first:
// `size - off` would wrap if `off` ever ran past the end, so it never may.
class Reader {
public:
    Reader(const unsigned char* p, std::size_t size) : p_(p), size_(size) {}

    std::size_t offset() const { return off_; }
    bool at_end() const { return off_ >= size_; }

    bool string(std::string& out) {
        if (off_ >= size_) return false;
        const auto* start = p_ + off_;
        const auto* nul = static_cast<const unsigned char*>(std::memchr(start, 0, size_ - off_));
        if (!nul) return false;   // no terminator before the end
        const auto len = static_cast<std::size_t>(nul - start);
        const std::size_t padded = (len + 4) & ~std::size_t{3};
        if (padded > size_ - off_) return false;   // padding missing
        out.assign(reinterpret_cast<const char*>(start), len);
        off_ += padded;
        return true;
    }
    bool be32(std::uint32_t& v) {
        if (size_ - off_ < 4) return false;
        v = get_be32(p_ + off_);
        off_ += 4;
        return true;
    }
    bool be64(std::uint64_t& v) {
        if (size_ - off_ < 8) return false;
        v = get_be64(p_ + off_);
        off_ += 8;
        return true;
    }
    bool blob(std::string& out) {
        std::uint32_t n;
        if (!be32(n)) return false;
        if (n > size_ - off_) return false;   // size past the end
        const std::size_t padded = (std::size_t{n} + 3) & ~std::size_t{3};
        if (padded > size_ - off_) return false;   // padding missing
        out.assign(reinterpret_cast<const char*>(p_ + off_), n);
        off_ += padded;
        return true;
    }

private:
    const unsigned char* p_;
    std::size_t size_;
    std::size_t off_ = 0;
};

bool fail(std::string* why, const char* reason) {
    if (why) *why = reason;
    return false;
}

bool decode_message_at(const unsigned char* p, std::size_t size, Message& m, std::string* why) {
    Reader r(p, size);
    if (!r.string(m.address)) return fail(why, "address is not a terminated, padded string");
    if (r.at_end()) return true;   // no type-tag string: an OSC 1.0 message with no arguments
    std::string tags;
    if (!r.string(tags)) return fail(why, "type tags are not a terminated, padded string");
    if (tags.empty() || tags[0] != ',') return fail(why, "type tags do not start with ','");

    m.args.reserve(tags.size() - 1);
    for (std::size_t k = 1; k < tags.size(); ++k) {
        Arg a;
        a.type = tags[k];
        bool ok = true;
        switch (a.type) {
            case 'i': case 'c': case 'r': case 'm': {
                std::uint32_t v;
                ok = r.be32(v);
                a.i = static_cast<std::int32_t>(v);
                break;
            }
            case 'f': {
                std::uint32_t bits;
                ok = r.be32(bits);
                std::memcpy(&a.f, &bits, sizeof a.f);
                break;
            }
            case 'h': {
                std::uint64_t v;
                ok = r.be64(v);
                a.h = static_cast<std::int64_t>(v);
                break;
            }
            case 't': ok = r.be64(a.t); break;
            case 'd': {
                std::uint64_t bits;
                ok = r.be64(bits);
                std::memcpy(&a.d, &bits, sizeof a.d);
                break;
            }
            case 's': case 'S':
                if (!r.string(a.s)) return fail(why, "a string argument is not terminated and padded");
                break;
            case 'b':
                if (!r.blob(a.s)) return fail(why, "a blob's size runs past the end of the packet");
                break;
            case 'T': case 'F': case 'N': case 'I': break;
            default:
                // Arrays ('[' ']') and private types can't be skipped safely
                // without knowing their size, so the message is refused.
                return fail(why, "unknown type tag");
        }
        if (!ok) return fail(why, "an argument is cut short by the end of the packet");
        m.args.push_back(std::move(a));
    }
    return true;   // bytes after the last argument are ignored, as OSC 1.0 implementations do
}

bool decode_at(const unsigned char* p, std::size_t size, int depth, Packet& out, std::string* why) {
    if (size == 0) return fail(why, "empty packet");
    if (p[0] == '/') {
        out.is_bundle = false;
        return decode_message_at(p, size, out.message, why);
    }
    if (size < 16 || std::memcmp(p, "#bundle", 8) != 0)
        return fail(why, "neither a message (starts with '/') nor a bundle (#bundle)");
    if (depth >= kMaxBundleDepth) return fail(why, "bundles nested too deeply");

    out.is_bundle = true;
    out.time = get_be64(p + 8);
    std::size_t off = 16;
    while (off < size) {
        if (size - off < 4) return fail(why, "a bundle element's size is cut short");
        const std::size_t n = get_be32(p + off);
        off += 4;
        if (n == 0 || n % 4 != 0) return fail(why, "a bundle element's size is zero or not a multiple of 4");
        if (n > size - off) return fail(why, "a bundle element runs past the end of the packet");
        Packet element;
        if (!decode_at(p + off, n, depth + 1, element, why)) return false;
        out.elements.push_back(std::move(element));
        off += n;
    }
    return true;
}

} // namespace

double Arg::number() const {
    switch (type) {
        case 'i': case 'c': return i;
        case 'h': return static_cast<double>(h);
        case 'f': return f;
        case 'd': return d;
        case 'T': case 'I': return 1.0;
        case 's': case 'S': try { return std::stod(s); } catch (...) { return 0.0; }
        default: return 0.0;
    }
}

std::string Arg::text() const {
    switch (type) {
        case 's': case 'S': case 'b': return s;
        case 'i': return std::to_string(i);
        case 'h': return std::to_string(h);
        case 'f': return std::to_string(f);
        case 'd': return std::to_string(d);
        case 'c': return std::string(1, static_cast<char>(i));
        case 'T': return "true";
        case 'F': return "false";
        default: return {};
    }
}

std::string encode(const Message& m) {
    std::string out;
    encode_message(out, m);
    return out;
}

std::string encode(const Packet& p) {
    std::string out;
    encode_packet(out, p);
    return out;
}

std::optional<Packet> decode(const void* data, std::size_t size, std::string* why) {
    if (!data && size) {
        fail(why, "no data");
        return std::nullopt;
    }
    Packet p;
    if (!decode_at(static_cast<const unsigned char*>(data), size, 0, p, why)) return std::nullopt;
    return p;
}

std::optional<Message> decode_message(const void* data, std::size_t size, std::string* why) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    if (size == 0 || !bytes || bytes[0] != '/') {
        fail(why, size == 0 ? "empty packet" : "not a message (does not start with '/')");
        return std::nullopt;
    }
    Message m;
    if (!decode_message_at(bytes, size, m, why)) return std::nullopt;
    return m;
}

} // namespace liveplay::osc
