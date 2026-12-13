// =============================================================================
// plugins/osc/net.cpp — see net.hpp
// =============================================================================
#include "net.hpp"

#include "replies.hpp"

#include "liveplay/logger.hpp"

#include <algorithm>
#include <exception>
#include <format>
#include <future>
#include <utility>

namespace liveplay::plugins::osc {

namespace {

constexpr auto kSweepEvery = std::chrono::milliseconds{500};
constexpr auto kRetryEvery = std::chrono::seconds{5};

// A receive error that says nothing is wrong with the socket. Windows reports
// an ICMP "port unreachable", earned by an earlier send to a client that has
// gone, as an error on the next receive.
bool harmless_receive_error(const asio::error_code& ec) {
    return ec == asio::error::connection_reset || ec == asio::error::connection_refused ||
           ec == asio::error::message_size;
}

} // namespace

struct Net::Session {
    Session(asio::ip::tcp::socket s, ClientId c) : socket(std::move(s)), id(c) {}
    asio::ip::tcp::socket        socket;
    const ClientId               id;
    std::string                  label;          // for the log, once the table has let it go
    liveplay::osc::StreamDecoder decoder;
    std::array<char, 16384>      buf{};
    std::deque<std::string>      out;            // framed packets waiting to be written
    std::size_t                  queued = 0;     // their bytes
    Clock::time_point            since{};        // its socket last took something, or something began to wait
    std::size_t                  dropped_seen = 0;
    bool                         writing = false;
    bool                         closed = false;
    bool                         framing_known = false;
};

Net::Net(Shared& shared, Sink sink, Subscriptions* subs) : shared_(shared), sink_(std::move(sink)), subs_(subs) {}

Net::~Net() { stop(); }

void Net::start() {
    if (started_) return;
    started_ = true;
    // Before the I/O thread exists, so the first attempt's result is in the
    // status when this returns.
    open_udp();
    open_tcp();
    schedule_sweep();
    if (subs_) schedule_flush();
    work_.emplace(asio::make_work_guard(io_));
    thread_ = std::thread([this] {
        for (;;) {
            try {
                io_.run();
                return;
            } catch (const std::exception& e) {
                Logger::error("OSC: the network thread caught an error, and carries on: {}", e.what());
            } catch (...) {
                Logger::error("OSC: the network thread caught an error that is not a std::exception, "
                              "and carries on.");
            }
        }
    });
}

void Net::stop() {
    if (!started_) return;
    started_ = false;
    asio::post(io_, [this] {
        sweep_.cancel();
        retry_.cancel();
        accept_pause_.cancel();
        flush_.cancel();
        resolver_.cancel();
        ++udp_gen_;
        ++tcp_gen_;
        asio::error_code ignored;
        udp_.close(ignored);
        out_v4_.close(ignored);
        out_v6_.close(ignored);
        acceptor_.close(ignored);
        std::vector<ClientId> ids;
        for (const auto& [id, s] : sessions_) ids.push_back(id);
        for (const ClientId id : ids) close_session(id, "OSC was turned off");
        // Whatever is still pending (a handler a bug left waiting) must not
        // hold the join below: turning OSC off, or quitting, can't hang on it.
        io_.stop();
    });
    work_.reset();
    if (thread_.joinable()) thread_.join();
}

void Net::reconfigure(bool reopen_udp, bool reopen_tcp, std::vector<Client> removed) {
    auto done = std::make_shared<std::promise<void>>();
    auto finished = done->get_future();
    asio::post(io_, [this, reopen_udp, reopen_tcp, removed = std::move(removed), done] {
        try {
            for (const auto& c : removed) {
                if (c.transport == Transport::tcp)
                    close_session(c.id, "the allow-list (osc.allow) no longer admits it");
                else
                    Logger::info("OSC: forgot {}: the allow-list (osc.allow) no longer admits it.", c.label());
            }
            if (reopen_udp) {
                close_udp();
                open_udp();
            }
            if (reopen_tcp) {
                Settings s;
                {
                    std::lock_guard lk{shared_.mutex};
                    s = shared_.settings;
                }
                close_tcp(s.enabled && s.tcp ? "OSC moved to another address or port" : "TCP was turned off (osc.tcp)");
                open_tcp();
            }
        } catch (const std::exception& e) {
            Logger::error("OSC: applying the new settings failed: {}", e.what());
        }
        done->set_value();
    });
    finished.wait_for(std::chrono::seconds{2});
}

void Net::send(ClientId id, std::string packet) {
    asio::post(io_, [this, id, p = std::move(packet)]() mutable { send_now(id, std::move(p)); });
}

// ---- UDP -------------------------------------------------------------------

void Net::open_udp() {
    Settings s;
    {
        std::lock_guard lk{shared_.mutex};
        s = shared_.settings;
    }
    TransportState st;
    if (s.enabled && s.udp) {
        asio::error_code ec;
        const auto addr = asio::ip::make_address(s.bind, ec);
        if (ec) {
            st.error = "UDP can't listen: '" + s.bind + "' is not an IP address";
        } else {
            st.address = endpoint_text(addr, s.port);
            const asio::ip::udp::endpoint ep{addr, s.port};
            udp_.open(ep.protocol(), ec);
            if (!ec && addr.is_v6() && addr.to_v6().is_unspecified()) {
                asio::error_code ignored;   // dual stack where the system allows it
                udp_.set_option(asio::ip::v6_only(false), ignored);
            }
            if (!ec) udp_.bind(ep, ec);
            if (ec) {
                asio::error_code ignored;
                udp_.close(ignored);
                st.error = "UDP could not listen on " + st.address + ": " + ec.message();
            } else {
                st.listening = true;
                // Room for a burst (the system may give less: the status says
                // what it gave), and leave to send to a broadcast address.
                asio::error_code ignored;
                udp_.set_option(asio::socket_base::receive_buffer_size(kUdpBuffer), ignored);
                udp_.set_option(asio::socket_base::send_buffer_size(kUdpBuffer), ignored);
                udp_.set_option(asio::socket_base::broadcast(true), ignored);
                asio::socket_base::receive_buffer_size got;
                udp_.get_option(got, ignored);
                if (!ignored) st.receive_buffer = got.value();
            }
        }
    }
    {
        std::lock_guard lk{shared_.mutex};
        shared_.udp = st;
    }
    if (st.listening) {
        udp_error_logged_.clear();
        Logger::info("OSC: listening for UDP on {}.", st.address);
        ++udp_gen_;
        arm_udp();
    } else if (!st.error.empty()) {
        if (st.error != udp_error_logged_) Logger::warn("OSC: {}. Trying again every 5 s.", st.error);
        udp_error_logged_ = st.error;
        schedule_retry();
    }
}

void Net::close_udp() {
    ++udp_gen_;
    const bool was_open = udp_.is_open();
    asio::error_code ignored;
    udp_.close(ignored);
    std::string address;
    std::vector<Client> forgotten;
    {
        std::lock_guard lk{shared_.mutex};
        address = shared_.udp.address;
        shared_.udp = {};
        // Moving keeps the UDP clients (their replies leave from the new
        // socket); turning UDP off forgets them.
        if (!(shared_.settings.enabled && shared_.settings.udp))
            forgotten = shared_.clients.remove_all(Transport::udp);
    }
    if (was_open) Logger::info("OSC: stopped listening for UDP on {}.", address);
    for (const auto& c : forgotten) Logger::info("OSC: forgot {}: UDP is off.", c.label());
    udp_error_logged_.clear();
}

void Net::arm_udp() {
    const unsigned gen = udp_gen_;
    udp_.async_receive_from(asio::buffer(udp_buf_), udp_from_,
        [this, gen](const asio::error_code& ec, std::size_t n) {
            if (gen != udp_gen_ || ec == asio::error::operation_aborted) return;
            if (!ec) {
                try {
                    on_datagram(n);
                } catch (const std::exception& e) {
                    Logger::error("OSC: a UDP packet could not be handled: {}", e.what());
                }
            } else if (!harmless_receive_error(ec)) {
                // A socket that keeps failing is closed and tried again later,
                // rather than spun on.
                Logger::warn("OSC: receiving UDP failed: {}.", ec.message());
                const std::string address = [&] {
                    std::lock_guard lk{shared_.mutex};
                    return shared_.udp.address;
                }();
                ++udp_gen_;
                asio::error_code ignored;
                udp_.close(ignored);
                {
                    std::lock_guard lk{shared_.mutex};
                    shared_.udp.listening = false;
                    shared_.udp.error = "UDP stopped receiving on " + address + ": " + ec.message();
                }
                schedule_retry();
                return;
            }
            arm_udp();
        });
}

void Net::on_datagram(std::size_t size) {
    const auto ip   = unmapped(udp_from_.address());
    const auto port = udp_from_.port();
    const auto now  = Clock::now();
    ClientId id = 0;
    std::optional<Role> role;
    {
        std::lock_guard lk{shared_.mutex};
        if (Client* c = shared_.clients.find_udp(ip, port)) {
            // Any packet renews the lease, even one that turns out not to be OSC.
            shared_.clients.touch(*c, now);
            ++c->packets_in;
            id = c->id;
        } else {
            role = shared_.clients.admits(ip);
        }
    }
    if (!id && !role) {
        ++shared_.counters.refused;
        if (worth_logging("refused udp " + ip.to_string()))
            Logger::warn("OSC: ignoring UDP from {}: the allow-list (osc.allow) doesn't admit it.",
                         ip.to_string());
        return;
    }
    ++shared_.counters.packets_in;
    const std::string who = endpoint_text(ip, port);
    std::string why;
    const auto packet = liveplay::osc::decode(udp_buf_.data(), size, &why);
    if (!packet) {
        ++shared_.counters.malformed;
        if (worth_logging("malformed " + who))
            Logger::warn("OSC: dropped a packet from udp {} that isn't OSC: {}.", who, why);
        return;
    }
    if (!id) {
        // Admitted only once it has sent OSC: garbage makes no client.
        std::string label;
        {
            std::lock_guard lk{shared_.mutex};
            if (Client* c = shared_.clients.add(Transport::udp, ip, port, *role, now)) {
                ++c->packets_in;
                id    = c->id;
                label = c->label();
            }
        }
        if (!id) {
            ++shared_.counters.over_capacity;
            std::string first;
            liveplay::osc::for_each_message(*packet, [&](const liveplay::osc::Message& m) {
                if (first.empty()) first = m.address;
            });
            notify_full(udp_from_, first);
            return;
        }
        ++shared_.counters.admitted;
        Logger::info("OSC: admitted {} ({}).", label, role_name(*role));
    }
    liveplay::osc::for_each_message(*packet, [&](const liveplay::osc::Message& m) {
        ++shared_.counters.messages_in;
        sink_(id, m);
    });
}

void Net::notify_full(const asio::ip::udp::endpoint& to, const std::string& sent) {
    const std::string who = endpoint_text(unmapped(to.address()), to.port());
    int max = 0;
    {
        std::lock_guard lk{shared_.mutex};
        max = shared_.clients.max_clients();
    }
    if (worth_logging("full udp " + who))
        Logger::warn("OSC: turned away udp {}: {} clients already (osc.maxClients).", who, max);
    // It is admitted by the allow-list, so it may be told why; once a second.
    if (!due("full reply " + who, std::chrono::seconds{1})) return;
    const auto reply = error_message(sent, "error",
        std::format("LivePlay is already talking to {} OSC clients (osc.maxClients); try again once one "
                    "has gone", max));
    auto data = std::make_shared<std::string>(liveplay::osc::encode(reply));
    udp_.async_send_to(asio::buffer(*data), to, [this, data](const asio::error_code& ec, std::size_t n) {
        if (ec) {
            ++shared_.counters.send_failures;
        } else {
            ++shared_.counters.packets_out;
            shared_.counters.bytes_out += n;
        }
    });
}

// ---- TCP -------------------------------------------------------------------

void Net::open_tcp() {
    Settings s;
    {
        std::lock_guard lk{shared_.mutex};
        s = shared_.settings;
    }
    TransportState st;
    if (s.enabled && s.tcp) {
        asio::error_code ec;
        const auto addr = asio::ip::make_address(s.bind, ec);
        if (ec) {
            st.error = "TCP can't listen: '" + s.bind + "' is not an IP address";
        } else {
            st.address = endpoint_text(addr, s.port);
            const asio::ip::tcp::endpoint ep{addr, s.port};
            acceptor_.open(ep.protocol(), ec);
            if (!ec && addr.is_v6() && addr.to_v6().is_unspecified()) {
                asio::error_code ignored;
                acceptor_.set_option(asio::ip::v6_only(false), ignored);
            }
#if !defined(_WIN32)
            // Lets a rebind take a port whose old connections are still in
            // TIME_WAIT. Not on Windows, where SO_REUSEADDR instead lets a
            // socket share a port another one is listening on, LivePlay's own
            // HTTP port included: there the bind must fail.
            if (!ec) acceptor_.set_option(asio::socket_base::reuse_address(true), ec);
#endif
            if (!ec) acceptor_.bind(ep, ec);
            if (!ec) acceptor_.listen(asio::socket_base::max_listen_connections, ec);
            if (ec) {
                asio::error_code ignored;
                acceptor_.close(ignored);
                st.error = "TCP could not listen on " + st.address + ": " + ec.message();
            } else {
                st.listening = true;
            }
        }
    }
    {
        std::lock_guard lk{shared_.mutex};
        shared_.tcp = st;
    }
    if (st.listening) {
        tcp_error_logged_.clear();
        Logger::info("OSC: listening for TCP on {}.", st.address);
        ++tcp_gen_;
        arm_accept();
    } else if (!st.error.empty()) {
        if (st.error != tcp_error_logged_) Logger::warn("OSC: {}. Trying again every 5 s.", st.error);
        tcp_error_logged_ = st.error;
        schedule_retry();
    }
}

void Net::close_tcp(const std::string& why) {
    ++tcp_gen_;
    accept_pause_.cancel();
    const bool was_open = acceptor_.is_open();
    asio::error_code ignored;
    acceptor_.close(ignored);
    std::string address;
    {
        std::lock_guard lk{shared_.mutex};
        address = shared_.tcp.address;
        shared_.tcp = {};
    }
    if (was_open) Logger::info("OSC: stopped listening for TCP on {}.", address);
    std::vector<ClientId> ids;
    for (const auto& [id, s] : sessions_) ids.push_back(id);
    for (const ClientId id : ids) close_session(id, why);
    tcp_error_logged_.clear();
}

void Net::arm_accept() {
    const unsigned gen = tcp_gen_;
    acceptor_.async_accept([this, gen](const asio::error_code& ec, asio::ip::tcp::socket socket) {
        if (gen != tcp_gen_ || ec == asio::error::operation_aborted) return;
        if (ec) {
            // Out of file handles, say: wait a moment rather than spin.
            if (worth_logging("accept " + ec.message()))
                Logger::warn("OSC: a TCP connection could not be accepted: {}.", ec.message());
            accept_pause_.expires_after(std::chrono::milliseconds{200});
            accept_pause_.async_wait([this, gen](const asio::error_code& e) {
                if (!e && gen == tcp_gen_) arm_accept();
            });
            return;
        }
        try {
            on_accept(std::move(socket));
        } catch (const std::exception& e) {
            Logger::error("OSC: a TCP connection could not be set up: {}", e.what());
        }
        arm_accept();
    });
}

void Net::on_accept(asio::ip::tcp::socket socket) {
    asio::error_code ec;
    const auto remote = socket.remote_endpoint(ec);
    if (ec) return;   // gone already
    const auto ip   = unmapped(remote.address());
    const auto port = remote.port();
    std::optional<Role> role;
    ClientId id = 0;
    std::string label;
    int max = 0;
    {
        std::lock_guard lk{shared_.mutex};
        role = shared_.clients.admits(ip);
        if (role) {
            if (Client* c = shared_.clients.add(Transport::tcp, ip, port, *role, Clock::now())) {
                id    = c->id;
                label = c->label();
            } else {
                max = shared_.clients.max_clients();
            }
        }
    }
    asio::error_code ignored;
    if (!role) {
        ++shared_.counters.refused;
        if (worth_logging("refused tcp " + ip.to_string()))
            Logger::warn("OSC: closed a TCP connection from {}: the allow-list (osc.allow) doesn't admit it.",
                         ip.to_string());
        socket.close(ignored);
        return;
    }
    if (!id) {
        ++shared_.counters.over_capacity;
        if (worth_logging("full tcp " + ip.to_string()))
            Logger::warn("OSC: closed a TCP connection from {}: {} clients already (osc.maxClients).",
                         endpoint_text(ip, port), max);
        socket.close(ignored);
        return;
    }
    ++shared_.counters.admitted;
    Logger::info("OSC: admitted {} ({}).", label, role_name(*role));
    socket.set_option(asio::ip::tcp::no_delay(true), ignored);
    socket.set_option(asio::socket_base::keep_alive(true), ignored);
    auto s = std::make_shared<Session>(std::move(socket), id);
    s->label = label;
    sessions_[id] = s;
    read(s);
}

void Net::read(const std::shared_ptr<Session>& s) {
    s->socket.async_read_some(asio::buffer(s->buf), [this, s](const asio::error_code& ec, std::size_t n) {
        if (s->closed) return;
        if (ec) {
            close_session(s->id, ec == asio::error::eof ? "it closed the connection"
                                                        : "the connection failed: " + ec.message());
            return;
        }
        const bool ok = s->decoder.feed(s->buf.data(), n, [&](std::string_view packet) {
            deliver(s->id, packet);
        });
        if (const auto dropped = s->decoder.dropped(); dropped > s->dropped_seen) {
            shared_.counters.malformed += dropped - s->dropped_seen;
            s->dropped_seen = dropped;
        }
        if (!s->framing_known && s->decoder.framing() != liveplay::osc::Framing::unknown) {
            s->framing_known = true;
            std::lock_guard lk{shared_.mutex};
            if (Client* c = shared_.clients.find(s->id))
                c->framing = s->decoder.framing() == liveplay::osc::Framing::slip ? "slip" : "lengthPrefix";
        }
        if (!ok) {
            ++shared_.counters.malformed;
            close_session(s->id, s->decoder.framing() == liveplay::osc::Framing::unknown
                                     ? "what it sent is not OSC (neither SLIP nor a length prefix)"
                                     : "it sent an impossible packet length");
            return;
        }
        if (!s->closed) read(s);
    });
}

void Net::write(const std::shared_ptr<Session>& s) {
    if (s->closed || s->out.empty()) {
        s->writing = false;
        return;
    }
    s->writing = true;
    asio::async_write(s->socket, asio::buffer(s->out.front()),
        [this, s](const asio::error_code& ec, std::size_t n) {
            if (s->closed) return;
            if (ec) {
                close_session(s->id, "the connection failed: " + ec.message());
                return;
            }
            ++shared_.counters.packets_out;
            shared_.counters.bytes_out += n;
            s->queued -= s->out.front().size();
            s->out.pop_front();
            s->since = Clock::now();
            write(s);
        });
}

void Net::close_session(ClientId id, const std::string& why) {
    const auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    const auto s = it->second;
    sessions_.erase(it);
    s->closed = true;
    asio::error_code ignored;
    s->socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
    s->socket.close(ignored);
    std::optional<Client> c;
    {
        std::lock_guard lk{shared_.mutex};
        c = shared_.clients.remove(id);
    }
    ++shared_.counters.closed;
    // The allow-list may have taken it from the table already (reconfigure).
    Logger::info("OSC: closed {}: {}.", c ? c->label() : s->label, why);
}

// ---- Both ------------------------------------------------------------------

void Net::deliver(ClientId id, std::string_view bytes) {
    const auto now = Clock::now();
    std::string label;
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(id);
        if (!c) return;
        shared_.clients.touch(*c, now);
        ++c->packets_in;
        label = c->label();
    }
    ++shared_.counters.packets_in;
    std::string why;
    const auto packet = liveplay::osc::decode(bytes.data(), bytes.size(), &why);
    if (!packet) {
        ++shared_.counters.malformed;
        if (worth_logging("malformed " + label))
            Logger::warn("OSC: dropped a packet from {} that isn't OSC: {}.", label, why);
        return;
    }
    liveplay::osc::for_each_message(*packet, [&](const liveplay::osc::Message& m) {
        ++shared_.counters.messages_in;
        sink_(id, m);
    });
}

void Net::send_now(ClientId id, std::string packet) {
    Transport t = Transport::udp;
    asio::ip::address ip;
    std::uint16_t port = 0;
    {
        std::lock_guard lk{shared_.mutex};
        Client* c = shared_.clients.find(id);
        if (!c) return;
        t    = c->transport;
        ip   = c->ip;
        port = t == Transport::udp && c->reply_port ? c->reply_port : c->port;
        ++c->packets_out;
    }
    if (t == Transport::udp) {
        if (!udp_.is_open()) {
            ++shared_.counters.send_failures;
            return;
        }
        asio::error_code ec;
        const auto local = udp_.local_endpoint(ec);
        // A dual-stack socket reaches an IPv4 client at its mapped address.
        const asio::ip::address to = !ec && local.address().is_v6() && ip.is_v4()
            ? asio::ip::address{asio::ip::make_address_v6(asio::ip::v4_mapped, ip.to_v4())}
            : ip;
        auto data = std::make_shared<std::string>(std::move(packet));
        udp_.async_send_to(asio::buffer(*data), asio::ip::udp::endpoint{to, port},
            [this, data](const asio::error_code& e, std::size_t n) {
                if (e) {
                    ++shared_.counters.send_failures;
                } else {
                    ++shared_.counters.packets_out;
                    shared_.counters.bytes_out += n;
                }
            });
        return;
    }
    const auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    const auto s = it->second;
    std::string framed = s->decoder.frame(packet);
    if (s->queued + framed.size() > kMaxTcpQueued) {
        close_session(id, "it isn't reading what LivePlay sends it (over 1 MiB waiting)");
        return;
    }
    if (s->out.empty()) s->since = Clock::now();
    s->queued += framed.size();
    s->out.push_back(std::move(framed));
    if (!s->writing) write(s);
}

// ---- Subscriptions and destinations ----------------------------------------

void Net::set_destinations(std::vector<std::pair<SinkId, DestinationSpec>> list) {
    asio::post(io_, [this, list = std::move(list)]() mutable {
        std::vector<Destination> next;
        for (auto& [id, spec] : list) {
            // One whose sink is unchanged keeps what was found of its host.
            const auto old = std::find_if(destinations_.begin(), destinations_.end(),
                                          [&](const Destination& d) { return d.id == id; });
            if (old != destinations_.end()) {
                next.push_back(std::move(*old));
                continue;
            }
            Destination d;
            d.id   = id;
            d.spec = std::move(spec);
            asio::error_code ec;
            const auto ip = asio::ip::make_address(d.spec.host, ec);
            if (!ec) {
                d.literal  = true;
                d.endpoint = asio::ip::udp::endpoint{unmapped(ip), d.spec.port};
            }
            next.push_back(std::move(d));
        }
        destinations_ = std::move(next);
        for (auto& d : destinations_)
            if (!d.literal && !d.resolving && d.resolved == Clock::time_point{}) resolve(d);
        publish_destinations();
    });
}

void Net::resolve(Destination& d) {
    d.resolving = true;
    const SinkId id = d.id;
    const std::string host = d.spec.host;
    resolver_.async_resolve(host, std::to_string(d.spec.port),
        [this, id, host](const asio::error_code& ec, const asio::ip::udp::resolver::results_type& results) {
            if (ec == asio::error::operation_aborted) return;
            const auto it = std::find_if(destinations_.begin(), destinations_.end(),
                                         [&](const Destination& x) { return x.id == id; });
            if (it == destinations_.end()) return;   // gone from the settings meanwhile
            Destination& d = *it;
            d.resolving = false;
            d.resolved  = Clock::now();
            std::optional<asio::ip::udp::endpoint> found;
            for (const auto& r : results) {
                // IPv4 first: a name with both most often means a LAN device.
                const auto ep = asio::ip::udp::endpoint{unmapped(r.endpoint().address()), r.endpoint().port()};
                if (!found || (ep.address().is_v4() && !found->address().is_v4())) found = ep;
            }
            std::string error;
            if (ec || !found) {
                error = std::format("its host '{}' can't be found{}", host, ec ? ": " + ec.message() : "");
                if (d.endpoint) error += std::format("; still sending to {}", endpoint_text(d.endpoint->address(), d.endpoint->port()));
            } else {
                d.endpoint = found;
            }
            if (!error.empty() && error != d.error)
                Logger::warn("OSC: destination '{}': {}. Trying again every {} s.", d.spec.name, error,
                             kRetryResolve.count());
            d.error = error;
            publish_destinations();
        });
}

void Net::publish_destinations() {
    std::vector<DestinationState> out;
    for (const auto& d : destinations_)
        out.push_back({d.id, d.spec.name, d.endpoint ? endpoint_text(d.endpoint->address(), d.endpoint->port()) : "",
                       d.error});
    std::lock_guard lk{shared_.mutex};
    shared_.destinations = std::move(out);
}

void Net::send_datagram(const asio::ip::udp::endpoint& to, std::string packet) {
    // From the OSC socket where it can reach `to` (a device then sees LivePlay's
    // port), else from a socket of the destination's family.
    asio::ip::udp::socket* sock = nullptr;
    asio::ip::udp::endpoint target = to;
    if (udp_.is_open()) {
        asio::error_code ec;
        const auto local = udp_.local_endpoint(ec);
        if (!ec) {
            const auto la = local.address();
            const bool unspecified = la.is_unspecified();
            if (la.is_v4() && to.address().is_v4() && (!la.is_loopback() || to.address().is_loopback())) {
                sock = &udp_;
            } else if (la.is_v6() && unspecified && to.address().is_v4()) {
                sock   = &udp_;   // dual stack: the IPv4 address, mapped
                target = asio::ip::udp::endpoint{asio::ip::make_address_v6(asio::ip::v4_mapped, to.address().to_v4()),
                                                 to.port()};
            } else if (la.is_v6() && to.address().is_v6() && (!la.is_loopback() || to.address().is_loopback())) {
                sock = &udp_;
            }
        }
    }
    if (!sock) {
        auto& own = to.address().is_v4() ? out_v4_ : out_v6_;
        if (!own.is_open()) {
            asio::error_code ec;
            own.open(to.address().is_v4() ? asio::ip::udp::v4() : asio::ip::udp::v6(), ec);
            if (!ec) {
                asio::error_code ignored;
                own.set_option(asio::socket_base::broadcast(true), ignored);
                own.set_option(asio::socket_base::send_buffer_size(kUdpBuffer), ignored);
            }
            if (ec) {
                ++shared_.counters.send_failures;
                return;
            }
        }
        sock = &own;
    }
    auto data = std::make_shared<std::string>(std::move(packet));
    sock->async_send_to(asio::buffer(*data), target, [this, data](const asio::error_code& e, std::size_t n) {
        if (e) {
            ++shared_.counters.send_failures;
        } else {
            ++shared_.counters.packets_out;
            shared_.counters.bytes_out += n;
        }
    });
}

void Net::flush() {
    const auto now = Clock::now();
    struct View {
        ClientId          id;
        Transport         transport;
        asio::ip::address ip;
        std::uint16_t     port;   // where its replies go
        SinkOptions       options;
    };
    std::vector<View>   views;
    std::vector<SinkId> ids;
    {
        std::lock_guard lk{shared_.mutex};
        for (const auto& [id, c] : shared_.clients.all()) {
            views.push_back({id, c.transport, c.ip,
                             c.transport == Transport::udp && c.reply_port ? c.reply_port : c.port,
                             SinkOptions{c.booleans_tf, c.bundles, c.transport == Transport::udp}});
            ids.push_back(id);
        }
    }
    subs_->retain(ids);

    // A destination at a UDP client's reply address is merged into it.
    std::map<SinkId, SinkId> merges;
    for (const auto& d : destinations_) {
        if (!d.endpoint) continue;
        for (const auto& v : views)
            if (v.transport == Transport::udp && v.ip == d.endpoint->address() && v.port == d.endpoint->port()) {
                merges[d.id] = v.id;
                break;
            }
    }
    subs_->set_merges(merges);

    for (const SinkId sink : subs_->sinks()) {
        if (is_destination(sink)) {
            const auto d = std::find_if(destinations_.begin(), destinations_.end(),
                                        [&](const Destination& x) { return x.id == sink; });
            if (d == destinations_.end() || !d->endpoint) continue;   // its host isn't found yet: it waits
            const auto to = *d->endpoint;
            for (auto& p : subs_->take(sink, now, SinkOptions{})) send_datagram(to, std::move(p));
            continue;
        }
        const auto v = std::find_if(views.begin(), views.end(), [&](const View& x) { return x.id == sink; });
        if (v == views.end()) continue;
        if (v->transport == Transport::tcp) {
            const auto it = sessions_.find(sink);
            // Its socket is behind: the newest values wait in the table.
            if (it == sessions_.end() || it->second->queued >= kTcpPushWindow) continue;
        }
        for (auto& p : subs_->take(sink, now, v->options)) send_now(sink, std::move(p));
    }

    // A connection whose socket has taken nothing for kTcpStall while
    // something waited isn't reading: closed, not queued for without end.
    std::vector<ClientId> stalled;
    for (const auto& [id, sess] : sessions_)
        if (!sess->out.empty() && now - sess->since > kTcpStall) stalled.push_back(id);
    for (const ClientId id : stalled)
        close_session(id, std::format("it isn't reading what LivePlay sends it (nothing taken for {} s)",
                                      std::chrono::duration_cast<std::chrono::seconds>(kTcpStall).count()));

    // A host name is looked up again now and then, sooner while it fails.
    for (auto& d : destinations_)
        if (!d.literal && !d.resolving && now - d.resolved >= (d.error.empty() ? kResolveEvery : kRetryResolve))
            resolve(d);
}

void Net::schedule_flush() {
    flush_.expires_after(kFlushEvery);
    flush_.async_wait([this](const asio::error_code& ec) {
        if (ec) return;
        try {
            flush();
        } catch (const std::exception& e) {
            if (worth_logging(std::string{"flush "} + e.what()))
                Logger::error("OSC: sending to subscribers failed: {}", e.what());
        }
        schedule_flush();
    });
}

void Net::sweep() {
    std::vector<Client> gone;
    int lease = 0;
    {
        std::lock_guard lk{shared_.mutex};
        gone  = shared_.clients.expire(Clock::now());
        lease = static_cast<int>(shared_.clients.lease().count());
    }
    for (const auto& c : gone) {
        ++shared_.counters.expired;
        Logger::info("OSC: forgot {}: nothing from it for {} s (osc.leaseSeconds).", c.label(), lease);
    }
}

void Net::schedule_sweep() {
    sweep_.expires_after(kSweepEvery);
    sweep_.async_wait([this](const asio::error_code& ec) {
        if (ec) return;
        sweep();
        schedule_sweep();
    });
}

void Net::schedule_retry() {
    if (retry_armed_) return;
    retry_armed_ = true;
    retry_.expires_after(kRetryEvery);
    retry_.async_wait([this](const asio::error_code& ec) {
        retry_armed_ = false;
        if (ec) return;
        bool udp = false, tcp = false;
        {
            std::lock_guard lk{shared_.mutex};
            udp = shared_.settings.enabled && shared_.settings.udp;
            tcp = shared_.settings.enabled && shared_.settings.tcp;
        }
        if (udp && !udp_.is_open()) open_udp();
        if (tcp && !acceptor_.is_open()) open_tcp();
    });
}

bool Net::worth_logging(const std::string& key) { return due(key, std::chrono::minutes{1}); }

bool Net::due(const std::string& key, Clock::duration every) {
    const auto now = Clock::now();
    if (logged_.size() > 4096) logged_.clear();   // a spoofed flood can't grow it without bound
    const auto [it, made] = logged_.try_emplace(key, now);
    if (made) return true;
    if (now - it->second < every) return false;
    it->second = now;
    return true;
}

} // namespace liveplay::plugins::osc
