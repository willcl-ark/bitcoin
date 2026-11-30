// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <bitcoin-build-config.h>

#include <zmq/zmqserver.h>

#include <compat/compat.h>
#include <netaddress.h>
#include <netbase.h>
#include <sync.h>
#include <tinyformat.h>
#include <util/check.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/sock.h>
#include <util/strencodings.h>
#include <util/string.h>
#include <util/thread.h>
#include <util/time.h>
#include <zmq/zmtp.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <typeinfo>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#ifdef HAVE_SOCKADDR_UN
#include <sys/stat.h>
#include <sys/un.h>
#endif

namespace zmq {

namespace {

constexpr int SOCKET_OPTION_TRUE{1};

std::pair<std::shared_ptr<Sock>, std::unique_ptr<Sock>> CreateWakeupPair()
{
#ifndef WIN32
    int fds[2]{-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        LogDebug(BCLog::ZMQ, "Cannot create ZMQ wakeup socketpair: %s\n", NetworkErrorString(WSAGetLastError()));
        return {};
    }
    auto reader{std::make_shared<Sock>(fds[0])};
    auto writer{std::make_unique<Sock>(fds[1])};
    if (!reader->IsSelectable() || !reader->SetNonBlocking() || !writer->SetNonBlocking()) {
        return {};
    }
    (void)reader->SetCloseOnExec();
    (void)writer->SetCloseOnExec();
    return {std::move(reader), std::move(writer)};
#else
    // Windows has no AF_UNIX socketpair; connect a verified loopback TCP pair.
    SOCKET listen_fd{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    if (listen_fd == INVALID_SOCKET) return {};
    Sock listener{listen_fd};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (listener.Bind(reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listener.Listen(1) == SOCKET_ERROR) {
        return {};
    }
    socklen_t addr_len{sizeof(addr)};
    if (listener.GetSockName(reinterpret_cast<sockaddr*>(&addr), &addr_len) == SOCKET_ERROR) {
        return {};
    }
    SOCKET client_fd{socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    if (client_fd == INVALID_SOCKET) return {};
    auto writer{std::make_unique<Sock>(client_fd)};
    if (writer->Connect(reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        return {};
    }
    sockaddr_in client_addr{};
    socklen_t client_len{sizeof(client_addr)};
    if (writer->GetSockName(reinterpret_cast<sockaddr*>(&client_addr), &client_len) == SOCKET_ERROR) {
        return {};
    }
    sockaddr_in peer_addr{};
    socklen_t peer_len{sizeof(peer_addr)};
    auto reader_uptr{listener.Accept(reinterpret_cast<sockaddr*>(&peer_addr), &peer_len)};
    if (!reader_uptr || peer_addr.sin_addr.s_addr != client_addr.sin_addr.s_addr ||
        peer_addr.sin_port != client_addr.sin_port) {
        return {};
    }
    std::shared_ptr<Sock> reader{std::move(reader_uptr)};
    if (!reader->IsSelectable() || !reader->SetNonBlocking() || !writer->SetNonBlocking()) {
        return {};
    }
    return {std::move(reader), std::move(writer)};
#endif
}

bool IsExplicitWildcardLiteral(const std::string& host)
{
    in_addr in4{};
    if (inet_pton(AF_INET, host.c_str(), &in4) == 1) {
        return in4.s_addr == htonl(INADDR_ANY);
    }
    in6_addr in6{};
    if (inet_pton(AF_INET6, host.c_str(), &in6) == 1) {
        return IN6_IS_ADDR_UNSPECIFIED(&in6);
    }
    return false;
}

uint32_t ExtractScopeId(const CService& service)
{
    if (!service.IsIPv6()) return 0;
    sockaddr_storage storage{};
    socklen_t len{sizeof(storage)};
    if (service.GetSockAddr(reinterpret_cast<sockaddr*>(&storage), &len) &&
        storage.ss_family == AF_INET6) {
        return reinterpret_cast<const sockaddr_in6*>(&storage)->sin6_scope_id;
    }
    return 0;
}

util::Expected<std::unique_ptr<Sock>, std::string> CreateTcpListenSock(const CService& service, std::string_view address)
{
    sockaddr_storage storage{};
    auto* sa{reinterpret_cast<sockaddr*>(&storage)};
    socklen_t len{sizeof(storage)};
    if (!service.GetSockAddr(sa, &len)) {
        return util::Unexpected{strprintf("Unsupported address family for %s", address)};
    }

    std::unique_ptr<Sock> sock{CreateSock(service.GetSAFamily(), SOCK_STREAM, IPPROTO_TCP)};
    if (!sock) {
        return util::Unexpected{strprintf("Cannot create socket for %s: %s", address, NetworkErrorString(WSAGetLastError()))};
    }
    (void)sock->SetCloseOnExec();

#ifdef WIN32
    if (sock->SetSockOpt(SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) {
        return util::Unexpected{strprintf("Cannot set SO_EXCLUSIVEADDRUSE on %s: %s", address, NetworkErrorString(WSAGetLastError()))};
    }
#else
    if (sock->SetSockOpt(SOL_SOCKET, SO_REUSEADDR, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) {
        LogDebug(BCLog::ZMQ, "Cannot set SO_REUSEADDR on %s: %s, continuing anyway\n", address, NetworkErrorString(WSAGetLastError()));
    }
#endif

    if (service.IsIPv6()) {
#ifdef IPV6_V6ONLY
        const int v6only{service.IsBindAny() ? 0 : 1};
        if (sock->SetSockOpt(IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only)) == SOCKET_ERROR) {
            LogDebug(BCLog::ZMQ, "Cannot set IPV6_V6ONLY=%d on %s: %s, continuing anyway\n", v6only, address, NetworkErrorString(WSAGetLastError()));
        }
#endif
#ifdef WIN32
        int prot_level{PROTECTION_LEVEL_UNRESTRICTED};
        if (sock->SetSockOpt(IPPROTO_IPV6, IPV6_PROTECTION_LEVEL, &prot_level, sizeof(prot_level)) == SOCKET_ERROR) {
            LogDebug(BCLog::ZMQ, "Cannot set IPV6_PROTECTION_LEVEL on %s: %s, continuing anyway\n", address, NetworkErrorString(WSAGetLastError()));
        }
#endif
    }

    if (sock->Bind(sa, len) == SOCKET_ERROR) {
        return util::Unexpected{strprintf("Unable to bind %s: %s", address, NetworkErrorString(WSAGetLastError()))};
    }

    if (sock->Listen(SOMAXCONN) == SOCKET_ERROR) {
        return util::Unexpected{strprintf("Unable to listen on %s: %s", address, NetworkErrorString(WSAGetLastError()))};
    }

    return sock;
}

constexpr std::array<std::string_view, 5> TRACKED_TOPICS{
    "hashblock",
    "hashtx",
    "rawblock",
    "rawtx",
    "sequence",
};

uint8_t TrackedTopicBit(std::string_view topic)
{
    for (size_t i{0}; i < TRACKED_TOPICS.size(); ++i) {
        if (TRACKED_TOPICS[i] == topic) return static_cast<uint8_t>(1U << i);
    }
    return 0;
}

uint8_t ComputeSessionTopicMask(const ZmtpSession& session)
{
    uint8_t mask{0};
    for (size_t i{0}; i < TRACKED_TOPICS.size(); ++i) {
        if (session.Matches(TRACKED_TOPICS[i])) {
            mask |= static_cast<uint8_t>(1U << i);
        }
    }
    return mask;
}

#ifdef HAVE_SOCKADDR_UN
bool IsAbstractUnixPath(std::string_view path_str)
{
#ifdef __linux__
    return path_str.starts_with('@');
#else
    (void)path_str;
    return false;
#endif
}

bool IsValidUnixPath(std::string_view path_str)
{
    return IsAbstractUnixPath(path_str)
        ? (path_str.size() >= 2 && path_str.size() <= sizeof(sockaddr_un::sun_path))
        : (!path_str.empty() && path_str.size() < sizeof(sockaddr_un::sun_path));
}

bool IsUnixSocketFile(const fs::path& path)
{
    std::error_code ec;
    const auto status{fs::symlink_status(path, ec)};
    return !ec && status.type() == fs::file_type::socket;
}

void RemoveStaleUnixSocket(const fs::path& path)
{
    if (IsUnixSocketFile(path)) {
        std::error_code ec;
        fs::remove(path, ec);
    }
}

util::Expected<std::unique_ptr<Sock>, std::string> CreateUnixListenSock(const fs::path& path, std::string_view address)
{
    const std::string path_str{fs::PathToString(path)};
    if (!IsValidUnixPath(path_str)) {
        return util::Unexpected{strprintf("UNIX socket path too long or empty: %s", address)};
    }
    const bool is_abstract{IsAbstractUnixPath(path_str)};

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    socklen_t addr_len{sizeof(addr)};
    if (is_abstract) {
        addr.sun_path[0] = '\0';
        std::memcpy(addr.sun_path + 1, path_str.data() + 1, path_str.size() - 1);
        addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path_str.size());
    } else {
        std::memcpy(addr.sun_path, path_str.data(), path_str.size());
        addr.sun_path[path_str.size()] = '\0';
    }

    std::unique_ptr<Sock> sock{CreateSock(AF_UNIX, SOCK_STREAM, 0)};
    if (!sock) {
        return util::Unexpected{strprintf("Cannot create UNIX socket for %s: %s", address, NetworkErrorString(WSAGetLastError()))};
    }
    (void)sock->SetCloseOnExec();

    bool bound{sock->Bind(reinterpret_cast<const sockaddr*>(&addr), addr_len) != SOCKET_ERROR};
    if (!bound) {
        const int bind_err{WSAGetLastError()};
        // Only remove an existing non-abstract socket file if probing shows no listener is active.
        if (!is_abstract && bind_err == WSAEADDRINUSE && IsUnixSocketFile(path)) {
            std::unique_ptr<Sock> probe{CreateSock(AF_UNIX, SOCK_STREAM, 0)};
            if (probe && probe->Connect(reinterpret_cast<const sockaddr*>(&addr), addr_len) == SOCKET_ERROR &&
                WSAGetLastError() == ECONNREFUSED) {
                probe.reset();
                RemoveStaleUnixSocket(path);
                bound = (sock->Bind(reinterpret_cast<const sockaddr*>(&addr), addr_len) != SOCKET_ERROR);
                if (!bound) {
                    return util::Unexpected{strprintf("Unable to bind UNIX socket %s: %s", address, NetworkErrorString(WSAGetLastError()))};
                }
            }
        }
        if (!bound) {
            return util::Unexpected{strprintf("Unable to bind UNIX socket %s: %s", address, NetworkErrorString(bind_err))};
        }
    }

    if (sock->Listen(SOMAXCONN) == SOCKET_ERROR) {
        if (!is_abstract) {
            RemoveStaleUnixSocket(path);
        }
        return util::Unexpected{strprintf("Unable to listen on UNIX socket %s: %s", address, NetworkErrorString(WSAGetLastError()))};
    }

    return sock;
}
#endif

} // namespace

util::Expected<ParsedEndpoint, std::string> ParseZmqEndpoint(std::string_view address, DNSLookupFn dns_lookup_function)
{
    if (address.empty() || util::ContainsNUL(address)) {
        return util::Unexpected{std::string{"Empty or invalid ZMQ address"}};
    }

    if (address.starts_with(ADDR_PREFIX_TCP)) {
        const std::string_view hostport{address.substr(ADDR_PREFIX_TCP.size())};
        uint16_t port{0};
        std::string host;
        if (!SplitHostPort(hostport, port, host) || port == 0 || host.empty()) {
            return util::Unexpected{strprintf("Invalid TCP ZMQ address: %s", address)};
        }

        std::optional<CNetAddr> addr;
        if (host == "*") {
            in_addr any_addr{};
            any_addr.s_addr = htonl(INADDR_ANY);
            addr = CNetAddr{any_addr};
        } else if (ToLower(host) == "localhost") {
            in_addr loopback_addr{};
            loopback_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr = CNetAddr{loopback_addr};
        } else {
            addr = LookupHost(host, /*fAllowLookup=*/false, dns_lookup_function);
            if (!addr && fNameLookup) {
                for (const auto& candidate : LookupHost(host, /*nMaxSolutions=*/0, /*fAllowLookup=*/true, dns_lookup_function)) {
                    if (candidate.IsBindAny()) continue;
                    if (candidate.IsIPv4()) {
                        addr = candidate;
                        break;
                    }
                    if (!addr && candidate.IsIPv6()) {
                        addr = candidate;
                    }
                }
            }
            // Reject implicit wildcard binds such as legacy Tor-v2 IPv6 prefixes that
            // CNetAddr::SetLegacyIPv6() collapses to all-zero IPv6 (::).
            if (addr && addr->IsBindAny() && !IsExplicitWildcardLiteral(host)) {
                return util::Unexpected{strprintf("Refusing implicit wildcard ZMQ bind for %s", address)};
            }
        }

        if (!addr || (!addr->IsIPv4() && !addr->IsIPv6())) {
            return util::Unexpected{strprintf("Unable to resolve TCP ZMQ host: %s", address)};
        }

        return ParsedEndpoint{.target = CService{*addr, port}};
    }

    std::string_view unix_path;
    if (address.starts_with(ADDR_PREFIX_IPC)) {
        unix_path = address.substr(ADDR_PREFIX_IPC.size());
    } else if (address.starts_with(ADDR_PREFIX_UNIX)) {
        unix_path = address.substr(ADDR_PREFIX_UNIX.size());
    } else {
        return util::Unexpected{strprintf("Unsupported ZMQ address scheme: %s", address)};
    }

#ifdef HAVE_SOCKADDR_UN
    if (!IsValidUnixPath(unix_path)) {
        return util::Unexpected{strprintf("Invalid UNIX socket path in ZMQ address: %s", address)};
    }
    return ParsedEndpoint{.target = fs::PathFromString(std::string{unix_path})};
#else
    (void)unix_path;
    return util::Unexpected{strprintf("UNIX domain sockets are not supported on this platform: %s", address)};
#endif
}

ZmqServer::~ZmqServer()
{
    Stop();
}

util::Expected<ZmqServer::EndpointId, std::string> ZmqServer::Bind(const std::string& address)
{
    Assert(!m_io_thread.joinable());

    auto parsed{ParseZmqEndpoint(address)};
    if (!parsed) {
        return util::Unexpected{parsed.error()};
    }

    std::variant<TcpCanonicalKey, std::string> canonical_key = [&]() -> std::variant<TcpCanonicalKey, std::string> {
        if (parsed->IsTcp()) {
            return TcpCanonicalKey{
                .service = parsed->TcpService(),
                .scope_id = ExtractScopeId(parsed->TcpService()),
            };
        }
#ifdef HAVE_SOCKADDR_UN
        std::string path_str{fs::PathToString(parsed->UnixPath())};
        if (IsAbstractUnixPath(path_str)) {
            return path_str;
        }
        std::error_code ec;
        fs::path canonical{fs::weakly_canonical(parsed->UnixPath(), ec)};
        if (ec) {
            canonical = parsed->UnixPath().lexically_normal();
        }
        return fs::PathToString(canonical);
#else
        AssertUnreachable();
#endif
    }();

    for (const auto& ep : m_endpoints) {
        if (ep->canonical_key == canonical_key) {
            LogDebug(BCLog::ZMQ, "Reusing socket for address %s\n", address);
            return ep->id;
        }
    }

    std::shared_ptr<Sock> listen_sock;
    std::optional<BoundUnixSocket> unix_socket;
    if (parsed->IsTcp()) {
        auto sock{CreateTcpListenSock(parsed->TcpService(), address)};
        if (!sock) return util::Unexpected{sock.error()};
        listen_sock = std::move(*sock);
    } else {
#ifdef HAVE_SOCKADDR_UN
        auto sock{CreateUnixListenSock(parsed->UnixPath(), address)};
        if (!sock) return util::Unexpected{sock.error()};
        listen_sock = std::move(*sock);
        const std::string path_str{fs::PathToString(parsed->UnixPath())};
        if (!IsAbstractUnixPath(path_str)) {
            BoundUnixSocket bound{.path = parsed->UnixPath()};
            struct stat st{};
            if (lstat(path_str.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
                bound.dev = static_cast<uint64_t>(st.st_dev);
                bound.ino = static_cast<uint64_t>(st.st_ino);
                bound.has_identity = true;
            }
            unix_socket = std::move(bound);
        }
#else
        AssertUnreachable();
#endif
    }

    const EndpointId id{m_endpoints.size()};
    m_endpoints.push_back(std::make_unique<Endpoint>(
        id,
        address,
        std::move(canonical_key),
        parsed->IsTcp(),
        std::move(listen_sock),
        std::move(unix_socket)));
    return id;
}

void ZmqServer::WakeIoThread()
{
    if (!m_wakeup_write) return;
    if (!m_wakeup_pending.exchange(true, std::memory_order_seq_cst)) {
        constexpr std::byte byte{1};
        (void)m_wakeup_write->Send(&byte, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    }
}

void ZmqServer::Start()
{
    if (m_endpoints.empty() || m_io_thread.joinable()) return;
    m_interrupt.reset();
    m_wakeup_pending.store(false, std::memory_order_release);
    // Only install a real OS wakeup socketpair when polling real OS sockets (not mock Sock tests).
    const Sock& first_sock{*m_endpoints[0]->listen_sock};
    if (typeid(first_sock) == typeid(Sock)) {
        std::tie(m_wakeup_read, m_wakeup_write) = CreateWakeupPair();
    }
    m_io_thread = std::thread(&util::TraceThread, "zmq", [this] { ThreadSocketHandler(); });
}

void ZmqServer::Stop()
{
    m_interrupt();
    WakeIoThread();
    if (m_io_thread.joinable()) {
        m_io_thread.join();
    }

    m_wakeup_write.reset();
    m_wakeup_read.reset();
    m_wakeup_pending.store(false, std::memory_order_release);

#ifdef HAVE_SOCKADDR_UN
    // Unlink owned UNIX socket files while the listeners are still open so another process
    // cannot rebind the path between close() and unlink(), and verify inode ownership first.
    for (const auto& endpoint : m_endpoints) {
        const auto bound{std::exchange(endpoint->unix_socket, std::nullopt)};
        if (!bound || !bound->has_identity) continue;
        struct stat st{};
        const std::string path_str{fs::PathToString(bound->path)};
        if (lstat(path_str.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) &&
            static_cast<uint64_t>(st.st_dev) == bound->dev &&
            static_cast<uint64_t>(st.st_ino) == bound->ino) {
            std::error_code ec;
            fs::remove(bound->path, ec);
        }
    }
#endif
    m_endpoints.clear();

    {
        LOCK(m_clients_mutex);
        m_clients.clear();
        m_connected_count.store(0, std::memory_order_release);
    }
}

void ZmqServer::RefreshEndpointTopicMask(EndpointId endpoint)
{
    Assert(endpoint < m_endpoints.size());
    std::vector<std::shared_ptr<Client>> targets;
    {
        LOCK(m_clients_mutex);
        targets.reserve(m_clients.size());
        for (const auto& client : m_clients) {
            if (client->m_endpoint == endpoint && !client->m_disconnect.load(std::memory_order_relaxed)) {
                targets.push_back(client);
            }
        }
    }

    uint8_t mask{0};
    for (const auto& client : targets) {
        LOCK(client->m_session_mutex);
        if (!client->m_disconnect.load(std::memory_order_relaxed)) {
            mask |= ComputeSessionTopicMask(client->m_session);
        }
    }
    m_endpoints[endpoint]->active_topics_mask.store(mask, std::memory_order_release);
}

bool ZmqServer::HasSubscriber(EndpointId endpoint, std::string_view topic) const
{
    Assert(endpoint < m_endpoints.size());
    if (const uint8_t bit{TrackedTopicBit(topic)}; bit != 0) {
        return (m_endpoints[endpoint]->active_topics_mask.load(std::memory_order_acquire) & bit) != 0;
    }

    if (m_connected_count.load(std::memory_order_acquire) == 0) return false;

    std::vector<std::shared_ptr<Client>> targets;
    {
        LOCK(m_clients_mutex);
        targets.reserve(m_clients.size());
        for (const auto& client : m_clients) {
            if (client->m_endpoint == endpoint) {
                targets.push_back(client);
            }
        }
    }

    for (const auto& client : targets) {
        LOCK(client->m_session_mutex);
        if (!client->m_disconnect.load(std::memory_order_relaxed) && client->m_session.Matches(topic)) {
            return true;
        }
    }
    return false;
}

void ZmqServer::Publish(EndpointId endpoint, std::string_view topic, std::span<const std::byte> body, uint32_t sequence, size_t hwm)
{
    Assert(endpoint < m_endpoints.size());
    if (!HasSubscriber(endpoint, topic)) return;

    const Endpoint& ep{*m_endpoints[endpoint]};
    std::vector<std::shared_ptr<Client>> targets;
    size_t total_queued_bytes{0};
    {
        LOCK(m_clients_mutex);
        targets.reserve(m_clients.size());
        for (const auto& client : m_clients) {
            if (hwm == 0) {
                total_queued_bytes += client->m_queued_bytes.load(std::memory_order_relaxed);
            }
            if (client->m_endpoint == endpoint) {
                targets.push_back(client);
            }
        }
    }

    SharedBytes wire_msg;
    bool need_wakeup{false};
    for (const auto& client : targets) {
        LOCK(client->m_session_mutex);
        if (client->m_disconnect.load(std::memory_order_relaxed)) continue;
        if (!client->m_session.Matches(topic)) continue;

        if (!wire_msg) {
            wire_msg = EncodePublishMessage(topic, body, sequence);
        }

        size_t tracked_queued{client->m_session.QueuedDataBytes()};
        const auto adjust_total = [&](size_t new_bytes) {
            client->m_queued_bytes.store(new_bytes, std::memory_order_relaxed);
            if (hwm == 0) {
                if (new_bytes >= tracked_queued) {
                    total_queued_bytes += (new_bytes - tracked_queued);
                } else {
                    const size_t drained{tracked_queued - new_bytes};
                    total_queued_bytes = total_queued_bytes > drained ? total_queued_bytes - drained : 0;
                }
            }
            tracked_queued = new_bytes;
        };

        auto over_global_cap = [&]() {
            return hwm == 0 && (wire_msg->size() > MAX_TOTAL_UNLIMITED_HWM_BYTES ||
                                total_queued_bytes > MAX_TOTAL_UNLIMITED_HWM_BYTES - wire_msg->size());
        };

        bool enqueued{false};
        if (!over_global_cap()) {
            enqueued = client->m_session.EnqueuePublish(topic, wire_msg, hwm);
        }
        if (!enqueued) {
            // Try draining buffered data before dropping on HWM or global safety cap
            // so bursts do not drop while an active subscriber is reading.
            const bool flush_ok{FlushSendLocked(*client)};
            adjust_total(client->m_session.QueuedDataBytes());
            if (!flush_ok || over_global_cap() || !client->m_session.EnqueuePublish(topic, wire_msg, hwm)) {
                if (hwm == 0) {
                    LogDebug(BCLog::ZMQ, "Dropping ZMQ message on topic %s due to safety cap at %s\n",
                             topic, ep.address);
                } else {
                    LogDebug(BCLog::ZMQ, "Dropping ZMQ message on topic %s due to HWM (%zu) at %s\n",
                             topic, hwm, ep.address);
                }
                if (client->m_session.HasSendData()) need_wakeup = true;
                continue;
            }
        }

        (void)FlushSendLocked(*client);
        adjust_total(client->m_session.QueuedDataBytes());
        if (client->m_session.HasSendData()) {
            need_wakeup = true;
        }
    }

    if (need_wakeup) {
        WakeIoThread();
    }
}

void ZmqServer::ThreadSocketHandler()
{
    while (!m_interrupt) {
        // Clear pending wakeup flag before scanning HasSendData() so any Publish()
        // racing after this point is guaranteed to write a wakeup byte.
        m_wakeup_pending.store(false, std::memory_order_seq_cst);

        std::vector<std::shared_ptr<Client>> clients_snapshot{WITH_LOCK(m_clients_mutex, return m_clients;)};

        Sock::EventsPerSock events_per_sock;
        std::unordered_map<Sock::EventsPerSock::key_type,
                           std::shared_ptr<Client>,
                           Sock::HashSharedPtrSock,
                           Sock::EqualSharedPtrSock>
            clients_per_sock;

        if (m_wakeup_read) {
            events_per_sock.emplace(m_wakeup_read, Sock::Events{Sock::RecvEvent});
        }

        if (clients_snapshot.size() < m_max_connections) {
            if (clients_snapshot.size() < m_max_connections / 2 || (m_max_connections <= 1 && clients_snapshot.empty())) {
                m_logged_connection_limit = false;
            }
            for (const auto& ep : m_endpoints) {
                events_per_sock.emplace(ep->listen_sock, Sock::Events{Sock::RecvEvent});
            }
        } else if (!m_logged_connection_limit) {
            LogWarning("ZMQ connection limit (%u) reached; new connections will wait until a slot frees\n", m_max_connections);
            m_logged_connection_limit = true;
        }

        for (const auto& client : clients_snapshot) {
            if (client->m_disconnect.load(std::memory_order_relaxed)) continue;

            const bool want_send{WITH_LOCK(client->m_session_mutex, return client->m_session.HasSendData();)};
            Sock::Event requested{Sock::RecvEvent};
            if (want_send) {
                requested |= Sock::SendEvent;
            }
            events_per_sock.emplace(client->m_sock, Sock::Events{requested});
            clients_per_sock.emplace(client->m_sock, client);
        }

        if (events_per_sock.empty() ||
            !events_per_sock.begin()->first->WaitMany(POLL_TIMEOUT, events_per_sock)) {
            m_interrupt.sleep_for(POLL_TIMEOUT);
            DisconnectClients();
            continue;
        }

        if (m_wakeup_read) {
            const auto wakeup_it{events_per_sock.find(m_wakeup_read)};
            if (wakeup_it != events_per_sock.end() && (wakeup_it->second.occurred & Sock::RecvEvent) != 0) {
                std::array<std::byte, 64> drain_buf;
                while (m_wakeup_read->Recv(drain_buf.data(), drain_buf.size(), MSG_DONTWAIT) > 0) {}
            }
        }

        for (const auto& [sock, events] : events_per_sock) {
            if (m_interrupt) return;

            const auto it{clients_per_sock.find(sock)};
            if (it == clients_per_sock.end()) continue;

            const std::shared_ptr<Client>& client{it->second};
            const bool recv_ready{(events.occurred & Sock::RecvEvent) != 0};
            const bool send_ready{(events.occurred & Sock::SendEvent) != 0};
            const bool err_ready{(events.occurred & Sock::ErrorEvent) != 0};

            if (send_ready && !FlushSend(*client)) {
                continue;
            }
            if (recv_ready || err_ready) {
                ReceiveFromClient(*client);
            }
        }

        AcceptConnections(events_per_sock);
        DisconnectClients();
    }
}

void ZmqServer::AcceptConnections(const Sock::EventsPerSock& events_per_sock)
{
    for (const auto& endpoint : m_endpoints) {
        if (m_interrupt) return;

        const auto it{events_per_sock.find(endpoint->listen_sock)};
        if (it == events_per_sock.end() || (it->second.occurred & Sock::RecvEvent) == 0) {
            continue;
        }

        while (GetConnectionsCount() < m_max_connections) {
            sockaddr_storage storage{};
            socklen_t len{sizeof(storage)};
            std::unique_ptr<Sock> sock{endpoint->listen_sock->Accept(reinterpret_cast<sockaddr*>(&storage), &len)};
            if (!sock) {
                const int err{WSAGetLastError()};
                if (err != WSAEWOULDBLOCK) {
                    LogDebug(BCLog::ZMQ, "Cannot accept ZMQ connection on %s: %s\n",
                             endpoint->address, NetworkErrorString(err));
                    if (err != WSAEINTR) {
                        m_interrupt.sleep_for(POLL_TIMEOUT);
                    }
                }
                break;
            }

            if (!sock->IsSelectable()) {
                LogDebug(BCLog::ZMQ, "Dropping ZMQ connection on %s: non-selectable socket\n", endpoint->address);
                continue;
            }
            (void)sock->SetCloseOnExec();

            if (!sock->SetNonBlocking()) {
                LogDebug(BCLog::ZMQ, "Dropping ZMQ connection on %s: failed to set non-blocking\n", endpoint->address);
                continue;
            }

#ifdef SO_NOSIGPIPE
            if (sock->SetSockOpt(SOL_SOCKET, SO_NOSIGPIPE, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) {
                LogDebug(BCLog::ZMQ, "Unable to set SO_NOSIGPIPE on ZMQ client, continuing anyway\n");
            }
#endif

            if (endpoint->is_tcp) {
                if (sock->SetSockOpt(IPPROTO_TCP, TCP_NODELAY, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) {
                    LogDebug(BCLog::ZMQ, "Unable to set TCP_NODELAY on ZMQ client, continuing anyway\n");
                }
                if (sock->SetSockOpt(SOL_SOCKET, SO_KEEPALIVE, &SOCKET_OPTION_TRUE, sizeof(SOCKET_OPTION_TRUE)) == SOCKET_ERROR) {
                    LogDebug(BCLog::ZMQ, "Unable to set SO_KEEPALIVE on ZMQ client, continuing anyway\n");
                }
            }

            auto client{std::make_shared<Client>(endpoint->id, std::move(sock))};
            bool accepted{false};
            {
                LOCK(m_clients_mutex);
                if (m_clients.size() < m_max_connections) {
                    m_clients.push_back(client);
                    m_connected_count.store(m_clients.size(), std::memory_order_release);
                    accepted = true;
                }
            }
            if (!accepted) break;

            // Send the 64-byte server greeting immediately.
            (void)FlushSend(*client);
        }
    }
}

void ZmqServer::ReceiveFromClient(Client& client)
{
    std::array<std::byte, 4096> buf;
    const ssize_t nrecv{client.m_sock->Recv(buf.data(), buf.size(), MSG_DONTWAIT)};

    if (nrecv < 0) {
        const int err{WSAGetLastError()};
        if (IOErrorIsPermanent(err)) {
            LogDebug(BCLog::ZMQ, "Permanent read error from ZMQ client: %s\n", NetworkErrorString(err));
            client.m_disconnect = true;
        }
        return;
    }

    if (nrecv == 0) {
        LogDebug(BCLog::ZMQ, "ZMQ client disconnected (EOF)\n");
        client.m_disconnect = true;
        return;
    }

    bool mask_changed{false};
    bool need_flush{false};
    bool failed{false};
    {
        LOCK(client.m_session_mutex);
        const uint8_t before_mask{ComputeSessionTopicMask(client.m_session)};
        client.m_last_recv = MockableSteadyClock::now();
        if (!client.m_session.Feed(std::span{buf}.first(static_cast<size_t>(nrecv)))) {
            failed = true;
            client.m_disconnect = true;
            client.m_queued_bytes.store(client.m_session.QueuedDataBytes(), std::memory_order_relaxed);
            mask_changed = (before_mask != 0);
        } else {
            const uint8_t after_mask{ComputeSessionTopicMask(client.m_session)};
            mask_changed = (before_mask != after_mask);
            need_flush = client.m_session.HasSendData();
        }
    }

    // Refresh the atomic topic mask before sending any queued PONG so callers syncing on PONG observe it.
    if (mask_changed) {
        RefreshEndpointTopicMask(client.m_endpoint);
    }

    if (failed) {
        LogDebug(BCLog::ZMQ, "ZMQ protocol error from client, disconnecting\n");
        return;
    }

    if (need_flush) {
        (void)FlushSend(client);
    }
}

bool ZmqServer::FlushSend(Client& client)
{
    LOCK(client.m_session_mutex);
    return FlushSendLocked(client);
}

bool ZmqServer::FlushSendLocked(Client& client)
{
    while (client.m_session.HasSendData()) {
        const std::span<const std::byte> data{client.m_session.PeekSendData()};
        const ssize_t sent{client.m_sock->Send(data.data(), data.size(), MSG_NOSIGNAL | MSG_DONTWAIT)};

        if (sent > 0) {
            client.m_session.ConsumeSentData(static_cast<size_t>(sent));
            client.m_queued_bytes.store(client.m_session.QueuedDataBytes(), std::memory_order_relaxed);
            if (client.m_session.GetState() == ZmtpSession::State::Error) {
                client.m_disconnect = true;
                return false;
            }
            if (static_cast<size_t>(sent) < data.size()) {
                return true;
            }
            continue;
        }

        if (sent < 0) {
            const int err{WSAGetLastError()};
            if (!IOErrorIsPermanent(err)) {
                return true;
            }
            LogDebug(BCLog::ZMQ, "Error sending ZMQ data to client: %s\n", NetworkErrorString(err));
            client.m_disconnect = true;
            return false;
        }

        return true;
    }

    return true;
}

void ZmqServer::DisconnectClients()
{
    const auto now{MockableSteadyClock::now()};
    std::vector<std::shared_ptr<Client>> clients_snapshot;
    {
        LOCK(m_clients_mutex);
        clients_snapshot = m_clients;
    }

    for (const auto& client : clients_snapshot) {
        if (client->m_disconnect.load(std::memory_order_relaxed)) continue;
        LOCK(client->m_session_mutex);
        if (client->m_session.GetState() != ZmtpSession::State::Active &&
            now - client->m_connected_at > HANDSHAKE_TIMEOUT) {
            LogDebug(BCLog::ZMQ, "ZMQ client handshake timeout, disconnecting\n");
            client->m_disconnect = true;
        } else if (const auto ttl{client->m_session.HeartbeatTtl()};
                   ttl && now - client->m_last_recv > *ttl) {
            LogDebug(BCLog::ZMQ, "ZMQ client PING TTL expired, disconnecting\n");
            client->m_disconnect = true;
        }
    }

    std::vector<bool> affected(m_endpoints.size(), false);
    {
        LOCK(m_clients_mutex);
        std::erase_if(m_clients, [&affected](const std::shared_ptr<Client>& client) {
            if (!client->m_disconnect.load(std::memory_order_relaxed)) return false;
            affected[client->m_endpoint] = true;
            return true;
        });
        m_connected_count.store(m_clients.size(), std::memory_order_release);
    }

    for (EndpointId ep_id{0}; ep_id < affected.size(); ++ep_id) {
        if (affected[ep_id]) {
            RefreshEndpointTopicMask(ep_id);
        }
    }
}

} // namespace zmq
