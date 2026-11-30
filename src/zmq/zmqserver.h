// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_ZMQ_ZMQSERVER_H
#define BITCOIN_ZMQ_ZMQSERVER_H

#include <netaddress.h>
#include <netbase.h>
#include <sync.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/sock.h>
#include <util/threadinterrupt.h>
#include <util/time.h>
#include <zmq/zmtp.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace zmq {

inline constexpr std::string_view ADDR_PREFIX_IPC{"ipc://"};
inline constexpr std::string_view ADDR_PREFIX_TCP{"tcp://"};
inline constexpr size_t MAX_ZMQ_CONNECTIONS{128};
inline constexpr size_t MAX_TOTAL_UNLIMITED_HWM_BYTES{256 * 1024 * 1024};
inline constexpr std::chrono::seconds HANDSHAKE_TIMEOUT{10};
inline constexpr std::chrono::milliseconds POLL_TIMEOUT{50};

struct ParsedEndpoint {
    std::variant<CService, fs::path> target;

    bool IsTcp() const { return std::holds_alternative<CService>(target); }
    const CService& TcpService() const { return std::get<CService>(target); }
    const fs::path& UnixPath() const { return std::get<fs::path>(target); }
};

/**
 * Parse a ZMQ bind address (`tcp://host:port`, `ipc://path`, or `unix:path`).
 */
util::Expected<ParsedEndpoint, std::string> ParseZmqEndpoint(std::string_view address, DNSLookupFn dns_lookup_function = g_dns_lookup);

/**
 * Lightweight ZMTP 3.x PUB server built on Bitcoin Core's Sock polling loop.
 */
class ZmqServer
{
public:
    using EndpointId = size_t;

    explicit ZmqServer(size_t max_connections = MAX_ZMQ_CONNECTIONS) : m_max_connections{max_connections} {}
    ~ZmqServer();

    ZmqServer(const ZmqServer&) = delete;
    ZmqServer& operator=(const ZmqServer&) = delete;

    /**
     * Bind and start listening on `address`.
     * Multiple callers binding the same canonical endpoint share a single listening socket.
     * Must be called before Start().
     */
    util::Expected<EndpointId, std::string> Bind(const std::string& address);

    /** Start the I/O thread if at least one endpoint is bound. */
    void Start();

    /** Interrupt the I/O thread, join it, close all sockets, and unlink bound UNIX sockets. */
    void Stop() EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);

    /**
     * Return true if at least one active subscriber on `endpoint` matches `topic`.
     */
    bool HasSubscriber(EndpointId endpoint, std::string_view topic) const
        EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);

    /**
     * Broadcast a 3-part notification message with per-topic outbound `hwm` to all matching
     * subscribers on `endpoint`.
     */
    void Publish(EndpointId endpoint, std::string_view topic, std::span<const std::byte> body, uint32_t sequence, size_t hwm)
        EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);

    size_t GetListeningSocketCount() const { return m_endpoints.size(); }
    size_t GetConnectionsCount() const { return m_connected_count.load(std::memory_order_acquire); }

private:
    struct TcpCanonicalKey {
        CService service;
        uint32_t scope_id{0};
        bool operator==(const TcpCanonicalKey&) const = default;
    };

    struct BoundUnixSocket {
        fs::path path;
        uint64_t dev{0};
        uint64_t ino{0};
        bool has_identity{false};
    };

    struct Endpoint {
        Endpoint(EndpointId id_in,
                 std::string address_in,
                 std::variant<TcpCanonicalKey, std::string> canonical_key_in,
                 bool is_tcp_in,
                 std::shared_ptr<Sock> listen_sock_in,
                 std::optional<BoundUnixSocket> unix_socket_in)
            : id{id_in},
              address{std::move(address_in)},
              canonical_key{std::move(canonical_key_in)},
              is_tcp{is_tcp_in},
              listen_sock{std::move(listen_sock_in)},
              unix_socket{std::move(unix_socket_in)}
        {
        }

        EndpointId id;
        std::string address;
        std::variant<TcpCanonicalKey, std::string> canonical_key;
        bool is_tcp;
        std::shared_ptr<Sock> listen_sock;
        std::optional<BoundUnixSocket> unix_socket;
        std::atomic<uint8_t> active_topics_mask{0};
    };

    struct Client {
        Client(EndpointId endpoint, std::unique_ptr<Sock> sock)
            : m_endpoint{endpoint},
              m_connected_at{MockableSteadyClock::now()},
              m_last_recv{m_connected_at},
              m_sock{std::move(sock)}
        {
        }

        const EndpointId m_endpoint;
        const MockableSteadyClock::time_point m_connected_at;

        mutable Mutex m_session_mutex;
        ZmtpSession m_session GUARDED_BY(m_session_mutex);
        MockableSteadyClock::time_point m_last_recv GUARDED_BY(m_session_mutex);

        const std::shared_ptr<Sock> m_sock;

        std::atomic<size_t> m_queued_bytes{0};
        std::atomic_bool m_disconnect{false};
    };

    void ThreadSocketHandler() EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);
    void AcceptConnections(const Sock::EventsPerSock& events_per_sock)
        EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);
    void ReceiveFromClient(Client& client) EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex, !client.m_session_mutex);
    bool FlushSend(Client& client) EXCLUSIVE_LOCKS_REQUIRED(!client.m_session_mutex);
    bool FlushSendLocked(Client& client) EXCLUSIVE_LOCKS_REQUIRED(client.m_session_mutex);
    void DisconnectClients() EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);
    void RefreshEndpointTopicMask(EndpointId endpoint) EXCLUSIVE_LOCKS_REQUIRED(!m_clients_mutex);
    void WakeIoThread();

    // Populated by Bind() before Start() and cleared by Stop() after m_io_thread joins; immutable while running.
    std::vector<std::unique_ptr<Endpoint>> m_endpoints;

    mutable Mutex m_clients_mutex;
    std::vector<std::shared_ptr<Client>> m_clients GUARDED_BY(m_clients_mutex);
    std::atomic<size_t> m_connected_count{0};
    const size_t m_max_connections{MAX_ZMQ_CONNECTIONS};
    bool m_logged_connection_limit{false};

    std::shared_ptr<Sock> m_wakeup_read;
    std::unique_ptr<Sock> m_wakeup_write;
    std::atomic_bool m_wakeup_pending{false};

    CThreadInterrupt m_interrupt;
    std::thread m_io_thread;
};

} // namespace zmq

#endif // BITCOIN_ZMQ_ZMQSERVER_H
