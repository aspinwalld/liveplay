#pragma once
// =============================================================================
// plugins/osc/net.hpp — the OSC interface's sockets
// -----------------------------------------------------------------------------
// One UDP socket and one TCP listener on the configured address and port, both
// run by one I/O thread (docs/osc/OSC_DEV_GUIDE.md §8), which never calls the
// API: it admits, decodes and hands each message on (the Sink queues it on its
// client's lane), and sends what the lanes give it back.
//
//   UDP   a client is its source ip:port; replies go back there, or to the
//         port it named with /liveplay/replyPort. A source the allow-list
//         doesn't admit is never answered (no reflection off a spoofed
//         address). The lease (osc.leaseSeconds) is checked twice a second.
//   TCP   a client is its connection: the framing is told from its first
//         byte (SLIP or a length prefix, liveplay/osc/framing.hpp) and its
//         replies go back in the same framing. Not admitted, or over
//         maxClients: the connection is closed at once.
//
// A port that can't be had (in use, an address this machine doesn't have) is
// reported in the status and tried again every 5 s and on every save of the
// settings; the plugin keeps running (OSC_DEV_GUIDE §4).
//
// Subscriptions and destinations (subs.hpp, OSC_DEV_GUIDE §3.7): every
// kFlushEvery the flush takes what each sink is due and sends it, a client's
// to where its replies go, a destination's to its host:port over UDP (from
// the OSC socket, or from one of its own when that can't reach it). A
// destination named by a host name is looked up off this thread, again every
// kResolveEvery, and every kRetryResolve while it fails (the last address
// found is kept). A destination at the same ip:port as a UDP client is
// merged into it, so each value goes there once.
//
// A TCP client is handed pushes only while less than kTcpPushWindow waits
// for its socket; what it can't take yet waits in the table, newest value
// only. One whose socket has taken nothing for kTcpStall while something
// waited is closed with a log line, as is one with over kMaxTcpQueued waiting.
//
// The UDP socket asks the system for kUdpBuffer bytes of receive and send
// buffer, so a burst isn't lost before it is read (the status shows what the
// system gave).
// =============================================================================
#include "clients.hpp"
#include "shared.hpp"
#include "subs.hpp"

#include "liveplay/osc/codec.hpp"
#include "liveplay/osc/framing.hpp"

#include <asio.hpp>

#include <array>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace liveplay::plugins::osc {

inline constexpr std::size_t kMaxTcpQueued  = 1024 * 1024;
inline constexpr std::size_t kTcpPushWindow = 64 * 1024;
inline constexpr auto        kTcpStall      = std::chrono::seconds{2};
inline constexpr int         kUdpBuffer     = 1024 * 1024;
inline constexpr auto        kResolveEvery  = std::chrono::seconds{60};
inline constexpr auto        kRetryResolve  = std::chrono::seconds{5};

class Net {
public:
    // A message from an admitted client. Runs on the I/O thread: it must only
    // queue the message, never wait.
    using Sink = std::function<void(ClientId, liveplay::osc::Message)>;

    // `subs` (null in tests): what the flush sends.
    Net(Shared& shared, Sink sink, Subscriptions* subs = nullptr);
    ~Net();   // stop()

    Net(const Net&)            = delete;
    Net& operator=(const Net&) = delete;

    // Opens what shared.settings asks for, then starts the I/O thread. When
    // it returns, the status says whether each transport is listening.
    void start();

    // shared.settings (and the client table's rules) have changed. Reopens
    // the UDP socket and the TCP listener where asked (their address changed,
    // or they were turned on or off, or a save is retrying a failed bind),
    // and closes the connections of `removed` (clients the allow-list no
    // longer admits, already out of the table). Waits for the I/O thread to
    // do it, at most 2 s, so the status is current when this returns.
    void reconfigure(bool reopen_udp, bool reopen_tcp, std::vector<Client> removed);

    // One OSC packet to a client, in its framing. Any thread; never blocks.
    // Dropped (and counted) when the client has gone or can't be reached.
    void send(ClientId id, std::string packet);

    // The destinations in force (Subscriptions::set_destinations). Any
    // thread; returns at once, their hosts found on the way.
    void set_destinations(std::vector<std::pair<SinkId, DestinationSpec>> list);

    // Closes everything and joins the I/O thread. Idempotent.
    void stop();

private:
    struct Session;   // one TCP connection

    void open_udp();
    void close_udp();
    void arm_udp();
    void on_datagram(std::size_t size);
    void notify_full(const asio::ip::udp::endpoint& to, const std::string& sent);

    void open_tcp();
    void close_tcp(const std::string& why);
    void arm_accept();
    void on_accept(asio::ip::tcp::socket socket);
    void read(const std::shared_ptr<Session>& s);
    void write(const std::shared_ptr<Session>& s);
    // `label` names it in the log when it is no longer in the client table.
    void close_session(ClientId id, const std::string& why);

    // A packet from an admitted client: decoded and handed on, message by
    // message (a bundle's in order, run at once: timetags are not scheduled).
    void deliver(ClientId id, std::string_view packet);
    void send_now(ClientId id, std::string packet);

    void sweep();          // leases
    void schedule_sweep();
    void schedule_retry(); // a transport that couldn't listen

    // ---- Subscriptions and destinations
    struct Destination {
        SinkId                                 id = 0;
        DestinationSpec                        spec;
        std::optional<asio::ip::udp::endpoint> endpoint;
        std::string                            error;
        bool                                   literal = false;   // the host is an IP address
        bool                                   resolving = false;
        Clock::time_point                      resolved{};
    };
    void flush();
    void schedule_flush();
    void resolve(Destination& d);
    void publish_destinations();
    void send_datagram(const asio::ip::udp::endpoint& to, std::string packet);

    // True the first time `key` is seen in a minute: what the log is told.
    bool worth_logging(const std::string& key);
    // True the first time `key` is seen in `every`. I/O thread only.
    bool due(const std::string& key, Clock::duration every);

    Shared&          shared_;
    Sink             sink_;
    asio::io_context io_;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work_;
    std::thread      thread_;
    bool             started_ = false;

    asio::ip::udp::socket   udp_{io_};
    asio::ip::udp::endpoint udp_from_;
    std::vector<char>       udp_buf_ = std::vector<char>(65536);
    unsigned                udp_gen_ = 0;   // a handler from a closed socket ignores itself
    std::string             udp_error_logged_;

    asio::ip::tcp::acceptor acceptor_{io_};
    unsigned                tcp_gen_ = 0;
    std::string             tcp_error_logged_;
    asio::steady_timer      accept_pause_{io_};
    std::map<ClientId, std::shared_ptr<Session>> sessions_;

    asio::steady_timer sweep_{io_};
    asio::steady_timer retry_{io_};
    bool               retry_armed_ = false;

    Subscriptions*           subs_;
    asio::steady_timer       flush_{io_};
    std::vector<Destination> destinations_;
    asio::ip::udp::resolver  resolver_{io_};
    asio::ip::udp::socket    out_v4_{io_};   // a destination the OSC socket can't reach
    asio::ip::udp::socket    out_v6_{io_};

    std::map<std::string, Clock::time_point> logged_;   // worth_logging()
};

} // namespace liveplay::plugins::osc
