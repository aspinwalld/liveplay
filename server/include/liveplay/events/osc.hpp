#pragma once
// =============================================================================
// liveplay/events/osc.hpp — OSC messages, for plugins that speak OSC
// -----------------------------------------------------------------------------
// Encoding and decoding only; the transport (UDP, usually) is the plugin's.
// Used by the `osc` and `xair` plugins. See docs/EVENT_PLUGINS.md, "Helpers".
//
// A thin forward to liveplay/osc/codec.hpp, LivePlay's one OSC codec, which the
// OSC control interface shares (docs/osc/). The names and behaviour plugins
// rely on are unchanged; decode() now also accepts the OSC 1.1 argument types
// (h t d S c r m I) that it used to refuse.
// =============================================================================
#include "liveplay/osc/codec.hpp"

#include <cstddef>
#include <optional>
#include <string>

namespace liveplay::events::osc {

using ::liveplay::osc::Arg;
using ::liveplay::osc::Message;

// One message as an OSC packet. An empty `args` still carries the "," type
// tag, which is how a "get" (the address alone) is written for most devices.
inline std::string encode(const Message& m) { return ::liveplay::osc::encode(m); }

// A packet back into a message. Bundles and malformed packets give nullopt.
inline std::optional<Message> decode(const void* data, std::size_t size) {
    return ::liveplay::osc::decode_message(data, size);
}

} // namespace liveplay::events::osc
