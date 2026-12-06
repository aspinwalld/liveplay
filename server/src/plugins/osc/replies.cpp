// =============================================================================
// plugins/osc/replies.cpp — see replies.hpp
// =============================================================================
#include "replies.hpp"

namespace liveplay::plugins::osc {

std::string reply_address(std::string_view sent) {
    constexpr std::string_view root = "/liveplay/";
    if (sent.starts_with(root)) return "/liveplay/reply" + std::string{sent.substr(root.size() - 1)};
    // Outside the root (a typo, or another device's address): the whole of it.
    return "/liveplay/reply" + (sent.starts_with('/') ? std::string{sent} : "/" + std::string{sent});
}

liveplay::osc::Message reply_message(std::string_view sent, std::string_view status,
                                     const nlohmann::json& data) {
    const nlohmann::json body{{"address", std::string{sent}}, {"status", std::string{status}}, {"data", data}};
    // The address came off the network: anything that isn't UTF-8 is replaced
    // rather than refused, so the client still learns what went wrong.
    return {reply_address(sent),
            {liveplay::osc::Arg::string(body.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace))}};
}

liveplay::osc::Message error_message(std::string_view sent, std::string_view status,
                                     std::string_view message, int http) {
    nlohmann::json data{{"message", std::string{message}}};
    if (http > 0) data["http"] = http;
    return reply_message(sent, status, data);
}

} // namespace liveplay::plugins::osc
