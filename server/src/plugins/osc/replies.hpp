#pragma once
// =============================================================================
// plugins/osc/replies.hpp — the shape of what the OSC interface answers
// -----------------------------------------------------------------------------
// A leaf answers on its own address (D-07). Everything else answers on
//   /liveplay/reply/<address> ,s {"address": <as sent>, "status": …, "data": …}
// where <address> is the address sent with its /liveplay root taken off:
// /liveplay/connect is answered on /liveplay/reply/connect, a refused
// /liveplay/cue/*/play on /liveplay/reply/cue/*/play (D-36). `status` is
// "ok", "error" (data.message says why) or "denied" (the login or the
// client's role refused it; data.message says which).
// =============================================================================
#include "liveplay/osc/codec.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <string_view>

namespace liveplay::plugins::osc {

// The largest packet sent to a UDP client. A bigger answer is refused with an
// error that says to ask over TCP (§3.4): 8 KiB arrives whole on any LAN, and
// fragments of a bigger datagram are lost together.
inline constexpr std::size_t kMaxUdpReply = 8192;

std::string reply_address(std::string_view sent);

liveplay::osc::Message reply_message(std::string_view sent, std::string_view status,
                                     const nlohmann::json& data);

// An error reply: data is {"message": message}, plus {"http": n} when the
// API answered with status n (§3.4).
liveplay::osc::Message error_message(std::string_view sent, std::string_view status,
                                     std::string_view message, int http = 0);

} // namespace liveplay::plugins::osc
