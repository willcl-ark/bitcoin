// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_ZMQ_ZMTP_H
#define BITCOIN_ZMQ_ZMTP_H

#include <attributes.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace zmq {

inline constexpr size_t GREETING_SIZE{64};
inline constexpr size_t MAX_INBOUND_FRAME_SIZE{4096};
inline constexpr size_t MAX_RECV_BUFFER_SIZE{8192};
inline constexpr size_t MAX_SUBSCRIPTION_LENGTH{256};
inline constexpr size_t MAX_SUBSCRIPTIONS_PER_CLIENT{256};
inline constexpr size_t MAX_READY_PROPERTIES{64};
inline constexpr size_t MAX_PING_CONTEXT_SIZE{16};
inline constexpr size_t MAX_PENDING_PONGS{8};
inline constexpr size_t MAX_UNLIMITED_HWM_QUEUE{100'000};
inline constexpr size_t MAX_UNLIMITED_HWM_BYTES{128 * 1024 * 1024};

using SharedBytes = std::shared_ptr<const std::vector<std::byte>>;

/** Build the 64-byte ZMTP 3.1 NULL-mechanism server greeting. */
std::array<std::byte, GREETING_SIZE> MakeServerGreeting();

/** Encode a 3-part multipart PUB message (topic, body, 4-byte LE sequence). */
SharedBytes EncodePublishMessage(std::string_view topic, std::span<const std::byte> body, uint32_t sequence);

namespace detail {
using TopicCountMap = std::map<std::string, size_t, std::less<>>;

struct QueuedData {
    SharedBytes bytes;
    TopicCountMap::iterator topic_it;
};
} // namespace detail

/**
 * Pure ZMTP 3.x NULL-security PUB session state machine.
 *
 * Parses the 64-byte greeting, READY command, ZMTP 3.1 SUBSCRIBE/CANCEL/PING
 * commands, and ZMTP 3.0 message-framed subscriptions, while maintaining a
 * bounded outbound send queue.
 */
class ZmtpSession
{
public:
    enum class State {
        AwaitingGreeting,
        AwaitingReady,
        Active,
        Error,
    };

    ZmtpSession();
    ZmtpSession(const ZmtpSession&) = delete;
    ZmtpSession& operator=(const ZmtpSession&) = delete;
    ZmtpSession(ZmtpSession&&) = default;
    ZmtpSession& operator=(ZmtpSession&&) = default;

    /**
     * Feed incoming bytes from the peer into the session state machine.
     * @return false if the session entered or was already in State::Error.
     */
    bool Feed(std::span<const std::byte> input);

    /** Return true if the session is Active and subscribed to a prefix of `topic`. */
    bool Matches(std::string_view topic) const;

    /**
     * Queue a pre-encoded 3-part message if `topic` matches and the outbound
     * queue is below `hwm` for `topic` (0 uses MAX_UNLIMITED_HWM_QUEUE as a
     * total safety cap).
     * @return true if the message was queued, false if unmatched or dropped.
     */
    bool EnqueuePublish(std::string_view topic, const SharedBytes& wire_msg, size_t hwm);

    /** Return the contiguous un-sent prefix of the front outbound chunk. */
    std::span<const std::byte> PeekSendData() const LIFETIMEBOUND;

    /** Advance the front outbound chunk by `bytes_sent` and pop when complete. */
    void ConsumeSentData(size_t bytes_sent);

    /** Return the active PING heartbeat TTL (> 0), or std::nullopt if none is active. */
    std::optional<std::chrono::milliseconds> HeartbeatTtl() const { return m_heartbeat_ttl; }

    bool HasSendData() const;
    State GetState() const { return m_state; }
    size_t SubscriptionCount() const { return m_subscriptions.size(); }
    const std::set<std::string>& Subscriptions() const LIFETIMEBOUND { return m_subscriptions; }
    size_t QueuedDataMessages() const;
    size_t QueuedDataMessages(std::string_view topic) const;
    size_t QueuedDataBytes() const { return m_queued_data_bytes; }
    size_t PendingControlFrames() const;
    size_t RecvBufferSize() const { return m_recv_buffer.size() - m_recv_offset; }

private:
    struct Frame {
        bool is_command{false};
        bool has_more{false};
        std::span<const std::byte> payload;
        size_t frame_len{0};
    };

    bool Fail();
    bool ProcessBuffer();
    bool ParseGreeting();
    std::optional<Frame> TryParseFrame();
    bool HandleReady(std::span<const std::byte> payload);
    bool HandleActiveCommand(std::span<const std::byte> payload);
    bool HandleActiveMessage(bool has_more, std::span<const std::byte> payload);
    bool AddSubscription(std::span<const std::byte> prefix);
    bool RemoveSubscription(std::span<const std::byte> prefix);
    void EnqueueControl(std::vector<std::byte> frame);
    void PromoteNextInFlight();
    void EnqueuePong(std::span<const std::byte> context);

    State m_state{State::AwaitingGreeting};
    bool m_ignoring_multipart{false};
    std::vector<std::byte> m_recv_buffer;
    size_t m_recv_offset{0};
    std::set<std::string> m_subscriptions;
    std::variant<std::monostate, std::vector<std::byte>, detail::QueuedData> m_in_flight;
    std::deque<std::vector<std::byte>> m_control_queue;
    std::deque<detail::QueuedData> m_data_queue;
    detail::TopicCountMap m_topic_counts;
    size_t m_send_offset{0};
    size_t m_queued_data_bytes{0};
    std::optional<std::chrono::milliseconds> m_heartbeat_ttl;
};

} // namespace zmq

#endif // BITCOIN_ZMQ_ZMTP_H
