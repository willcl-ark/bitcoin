// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <zmq/zmtp.h>

#include <crypto/common.h>
#include <util/check.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace zmq {

namespace {

constexpr std::byte FLAG_MORE{0x01};
constexpr std::byte FLAG_LONG{0x02};
constexpr std::byte FLAG_COMMAND{0x04};
constexpr std::byte FLAG_RESERVED_MASK{0xF8};

constexpr std::array<std::byte, 20> NULL_MECHANISM{
    std::byte{'N'}, std::byte{'U'}, std::byte{'L'}, std::byte{'L'},
};

std::string_view BytesToStringView(std::span<const std::byte> bytes)
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void AppendFrame(std::vector<std::byte>& out, std::span<const std::byte> payload, bool more, bool is_command)
{
    uint8_t flags{0};
    if (more) flags |= std::to_integer<uint8_t>(FLAG_MORE);
    if (is_command) flags |= std::to_integer<uint8_t>(FLAG_COMMAND);

    if (payload.size() <= 255) {
        out.push_back(std::byte{flags});
        out.push_back(static_cast<std::byte>(payload.size()));
    } else {
        flags |= std::to_integer<uint8_t>(FLAG_LONG);
        out.push_back(std::byte{flags});
        std::array<std::byte, 8> len_bytes{};
        WriteBE64(len_bytes.data(), static_cast<uint64_t>(payload.size()));
        out.insert(out.end(), len_bytes.begin(), len_bytes.end());
    }

    out.insert(out.end(), payload.begin(), payload.end());
}

std::vector<std::byte> MakeReadyCommand()
{
    // Short command frame: READY with Socket-Type = PUB (27 bytes total).
    static constexpr std::array<std::byte, 27> READY_BYTES{
        std::byte{0x04}, std::byte{0x19},
        std::byte{0x05}, std::byte{'R'}, std::byte{'E'}, std::byte{'A'}, std::byte{'D'}, std::byte{'Y'},
        std::byte{0x0B},
        std::byte{'S'}, std::byte{'o'}, std::byte{'c'}, std::byte{'k'}, std::byte{'e'}, std::byte{'t'},
        std::byte{'-'}, std::byte{'T'}, std::byte{'y'}, std::byte{'p'}, std::byte{'e'},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x03},
        std::byte{'P'}, std::byte{'U'}, std::byte{'B'},
    };
    return {READY_BYTES.begin(), READY_BYTES.end()};
}

struct Command {
    std::string_view name;
    std::span<const std::byte> body;
};

std::optional<Command> ParseCommandName(std::span<const std::byte> payload)
{
    if (payload.empty()) return std::nullopt;
    const size_t name_len{std::to_integer<uint8_t>(payload[0])};
    if (name_len == 0 || name_len > payload.size() - 1) return std::nullopt;
    return Command{
        .name = BytesToStringView(payload.subspan(1, name_len)),
        .body = payload.subspan(1 + name_len),
    };
}

} // namespace

std::array<std::byte, GREETING_SIZE> MakeServerGreeting()
{
    std::array<std::byte, GREETING_SIZE> greeting{};
    greeting[0] = std::byte{0xFF};
    greeting[9] = std::byte{0x7F};
    greeting[10] = std::byte{0x03}; // ZMTP major version 3
    greeting[11] = std::byte{0x01}; // ZMTP minor version 1
    std::copy(NULL_MECHANISM.begin(), NULL_MECHANISM.end(), greeting.begin() + 12);
    // Byte 32 (as-server) remains 0x00 for the NULL mechanism (RFC 23).
    return greeting;
}

SharedBytes EncodePublishMessage(std::string_view topic, std::span<const std::byte> body, uint32_t sequence)
{
    std::array<std::byte, sizeof(uint32_t)> seq_bytes{};
    WriteLE32(seq_bytes.data(), sequence);

    const size_t topic_hdr{topic.size() <= 255 ? size_t{2} : size_t{9}};
    const size_t body_hdr{body.size() <= 255 ? size_t{2} : size_t{9}};
    constexpr size_t SEQ_FRAME_SIZE{2 + sizeof(uint32_t)};

    auto out{std::make_shared<std::vector<std::byte>>()};
    out->reserve(topic_hdr + topic.size() + body_hdr + body.size() + SEQ_FRAME_SIZE);

    AppendFrame(*out, std::as_bytes(std::span{topic}), /*more=*/true, /*is_command=*/false);
    AppendFrame(*out, body, /*more=*/true, /*is_command=*/false);
    AppendFrame(*out, seq_bytes, /*more=*/false, /*is_command=*/false);

    return out;
}

ZmtpSession::ZmtpSession()
{
    const auto greeting{MakeServerGreeting()};
    EnqueueControl({greeting.begin(), greeting.end()});
}

bool ZmtpSession::Fail()
{
    m_state = State::Error;
    m_ignoring_multipart = false;
    m_heartbeat_ttl.reset();
    m_recv_buffer.clear();
    m_recv_offset = 0;
    return false;
}

bool ZmtpSession::Feed(std::span<const std::byte> input)
{
    if (m_state == State::Error) return false;

    while (!input.empty()) {
        const size_t room{MAX_RECV_BUFFER_SIZE - m_recv_buffer.size()};
        if (room == 0) return Fail();

        const size_t take{std::min(room, input.size())};
        m_recv_buffer.insert(m_recv_buffer.end(), input.begin(), input.begin() + take);
        input = input.subspan(take);

        if (!ProcessBuffer()) return false;
    }

    return m_state != State::Error;
}

bool ZmtpSession::ProcessBuffer()
{
    while (m_state != State::Error) {
        if (m_state == State::AwaitingGreeting) {
            if (m_recv_buffer.size() - m_recv_offset < GREETING_SIZE) break;
            if (!ParseGreeting()) return false;
            continue;
        }

        const auto frame{TryParseFrame()};
        if (!frame) {
            if (m_state == State::Error) return false;
            break;
        }

        bool ok{false};
        switch (m_state) {
        case State::AwaitingReady:
            ok = frame->is_command && !frame->has_more && HandleReady(frame->payload);
            break;
        case State::Active:
            ok = frame->is_command ? HandleActiveCommand(frame->payload)
                                   : HandleActiveMessage(frame->has_more, frame->payload);
            break;
        case State::AwaitingGreeting:
        case State::Error:
            Assume(false);
            return Fail();
        }

        if (!ok) return Fail();
        m_recv_offset += frame->frame_len;
    }

    if (m_recv_offset > 0) {
        if (m_recv_offset == m_recv_buffer.size()) {
            m_recv_buffer.clear();
        } else {
            m_recv_buffer.erase(m_recv_buffer.begin(), m_recv_buffer.begin() + m_recv_offset);
        }
        m_recv_offset = 0;
    }

    return m_state != State::Error;
}

bool ZmtpSession::ParseGreeting()
{
    const std::span<const std::byte> buf{std::span{m_recv_buffer}.subspan(m_recv_offset)};
    if (buf[0] != std::byte{0xFF} || buf[9] != std::byte{0x7F}) {
        return Fail();
    }
    // Only ZMTP 3.x is supported (major version == 3).
    if (buf[10] != std::byte{0x03}) {
        return Fail();
    }
    // Only the NULL security mechanism is supported.
    if (!std::equal(NULL_MECHANISM.begin(), NULL_MECHANISM.end(), buf.begin() + 12)) {
        return Fail();
    }
    // RFC 23 requires as-server == 0 for NULL.
    if (buf[32] != std::byte{0x00}) {
        return Fail();
    }

    m_recv_offset += GREETING_SIZE;
    m_state = State::AwaitingReady;
    EnqueueControl(MakeReadyCommand());
    return true;
}

std::optional<ZmtpSession::Frame> ZmtpSession::TryParseFrame()
{
    const std::span<const std::byte> buf{std::span{m_recv_buffer}.subspan(m_recv_offset)};
    if (buf.size() < 2) return std::nullopt;

    const std::byte flags{buf[0]};
    if ((flags & FLAG_RESERVED_MASK) != std::byte{0}) {
        Fail();
        return std::nullopt;
    }

    const bool has_more{(flags & FLAG_MORE) != std::byte{0}};
    const bool is_long{(flags & FLAG_LONG) != std::byte{0}};
    const bool is_command{(flags & FLAG_COMMAND) != std::byte{0}};

    // Commands cannot span multiple frames (RFC 23).
    if (is_command && has_more) {
        Fail();
        return std::nullopt;
    }

    const size_t header_len{is_long ? size_t{9} : size_t{2}};
    if (buf.size() < header_len) return std::nullopt;

    const uint64_t payload_len{is_long ? ReadBE64(buf.data() + 1)
                                       : uint64_t{std::to_integer<uint8_t>(buf[1])}};
    if (payload_len > MAX_INBOUND_FRAME_SIZE) {
        Fail();
        return std::nullopt;
    }

    const size_t frame_len{header_len + static_cast<size_t>(payload_len)};
    if (buf.size() < frame_len) return std::nullopt;

    return Frame{
        .is_command = is_command,
        .has_more = has_more,
        .payload = buf.subspan(header_len, static_cast<size_t>(payload_len)),
        .frame_len = frame_len,
    };
}

bool ZmtpSession::HandleReady(std::span<const std::byte> payload)
{
    const auto cmd{ParseCommandName(payload)};
    if (!cmd || cmd->name != "READY") {
        return false;
    }
    const std::span<const std::byte> body{cmd->body};

    bool saw_socket_type{false};
    size_t prop_count{0};
    size_t offset{0};

    while (offset < body.size()) {
        if (++prop_count > MAX_READY_PROPERTIES) return false;

        const size_t key_len{std::to_integer<uint8_t>(body[offset])};
        ++offset;
        if (key_len == 0 || key_len > body.size() - offset) return false;
        const std::string_view key{BytesToStringView(body.subspan(offset, key_len))};
        offset += key_len;

        if (body.size() - offset < sizeof(uint32_t)) return false;
        const uint32_t val_len{ReadBE32(body.data() + offset)};
        offset += sizeof(uint32_t);
        if (val_len > body.size() - offset) return false;
        const std::string_view val{BytesToStringView(body.subspan(offset, val_len))};
        offset += val_len;

        if (CaseInsensitiveEqual(key, "Socket-Type")) {
            if (saw_socket_type) return false;
            if (val != "SUB" && val != "XSUB") return false;
            saw_socket_type = true;
        }
    }

    if (!saw_socket_type) return false;

    m_state = State::Active;
    return true;
}

bool ZmtpSession::HandleActiveCommand(std::span<const std::byte> payload)
{
    const auto cmd{ParseCommandName(payload)};
    if (!cmd) return false;

    if (cmd->name == "SUBSCRIBE") {
        return AddSubscription(cmd->body);
    }
    if (cmd->name == "CANCEL") {
        return RemoveSubscription(cmd->body);
    }
    if (cmd->name == "PING") {
        if (cmd->body.size() < 2 || cmd->body.size() > 2 + MAX_PING_CONTEXT_SIZE) {
            return false;
        }
        const uint16_t ttl_ds{ReadBE16(cmd->body.data())};
        if (ttl_ds > 0) {
            m_heartbeat_ttl = std::chrono::milliseconds{uint64_t{ttl_ds} * 100};
        } else {
            m_heartbeat_ttl.reset();
        }
        EnqueuePong(cmd->body.subspan(2));
        return true;
    }
    if (cmd->name == "PONG") {
        return cmd->body.size() <= MAX_PING_CONTEXT_SIZE;
    }

    // ERROR or unknown command
    return false;
}

bool ZmtpSession::HandleActiveMessage(bool has_more, std::span<const std::byte> payload)
{
    if (m_ignoring_multipart) {
        m_ignoring_multipart = has_more;
        return true;
    }
    if (has_more) {
        m_ignoring_multipart = true;
        return true;
    }
    if (payload.empty()) return true;

    const uint8_t kind{std::to_integer<uint8_t>(payload[0])};
    const auto prefix{payload.subspan(1)};

    if (kind == 0x01) return AddSubscription(prefix);
    if (kind == 0x00) return RemoveSubscription(prefix);
    return true;
}

bool ZmtpSession::AddSubscription(std::span<const std::byte> prefix)
{
    if (prefix.size() > MAX_SUBSCRIPTION_LENGTH) return false;

    std::string key{BytesToStringView(prefix)};
    if (m_subscriptions.contains(key)) return true;

    if (m_subscriptions.size() >= MAX_SUBSCRIPTIONS_PER_CLIENT) return false;
    m_subscriptions.insert(std::move(key));
    return true;
}

bool ZmtpSession::RemoveSubscription(std::span<const std::byte> prefix)
{
    if (prefix.size() > MAX_SUBSCRIPTION_LENGTH) return false;

    m_subscriptions.erase(std::string{BytesToStringView(prefix)});
    return true;
}

void ZmtpSession::EnqueueControl(std::vector<std::byte> frame)
{
    if (std::holds_alternative<std::monostate>(m_in_flight)) {
        m_in_flight = std::move(frame);
    } else {
        m_control_queue.push_back(std::move(frame));
    }
}

void ZmtpSession::PromoteNextInFlight()
{
    if (!std::holds_alternative<std::monostate>(m_in_flight)) return;

    if (!m_control_queue.empty()) {
        m_in_flight = std::move(m_control_queue.front());
        m_control_queue.pop_front();
    } else if (!m_data_queue.empty()) {
        m_in_flight = std::move(m_data_queue.front());
        m_data_queue.pop_front();
    }
}

void ZmtpSession::EnqueuePong(std::span<const std::byte> context)
{
    if (PendingControlFrames() >= MAX_PENDING_PONGS) return;

    static constexpr std::array<std::byte, 5> PONG_CMD{
        std::byte{0x04}, std::byte{'P'}, std::byte{'O'}, std::byte{'N'}, std::byte{'G'},
    };

    std::vector<std::byte> frame;
    frame.reserve(2 + PONG_CMD.size() + context.size());
    frame.push_back(FLAG_COMMAND);
    frame.push_back(static_cast<std::byte>(PONG_CMD.size() + context.size()));
    frame.insert(frame.end(), PONG_CMD.begin(), PONG_CMD.end());
    frame.insert(frame.end(), context.begin(), context.end());
    EnqueueControl(std::move(frame));
}

bool ZmtpSession::Matches(std::string_view topic) const
{
    if (m_state != State::Active) return false;
    for (const auto& prefix : m_subscriptions) {
        if (topic.starts_with(prefix)) return true;
    }
    return false;
}

size_t ZmtpSession::QueuedDataMessages() const
{
    return m_data_queue.size() + (std::holds_alternative<detail::QueuedData>(m_in_flight) ? 1U : 0U);
}

size_t ZmtpSession::QueuedDataMessages(std::string_view topic) const
{
    const auto it{m_topic_counts.find(topic)};
    return it != m_topic_counts.end() ? it->second : 0U;
}

bool ZmtpSession::EnqueuePublish(std::string_view topic, const SharedBytes& wire_msg, size_t hwm)
{
    if (!Matches(topic)) return false;

    auto it{m_topic_counts.find(topic)};
    const size_t topic_queued{it != m_topic_counts.end() ? it->second : 0U};

    if (hwm == 0) {
        if (QueuedDataMessages() >= MAX_UNLIMITED_HWM_QUEUE ||
            wire_msg->size() > MAX_UNLIMITED_HWM_BYTES ||
            m_queued_data_bytes > MAX_UNLIMITED_HWM_BYTES - wire_msg->size()) {
            return false;
        }
    } else if (topic_queued >= hwm) {
        return false;
    }

    if (it == m_topic_counts.end()) {
        it = m_topic_counts.emplace(std::string{topic}, 0U).first;
    }
    ++it->second;

    detail::QueuedData item{.bytes = wire_msg, .topic_it = it};
    if (std::holds_alternative<std::monostate>(m_in_flight)) {
        m_in_flight = std::move(item);
    } else {
        m_data_queue.push_back(std::move(item));
    }
    m_queued_data_bytes += wire_msg->size();
    return true;
}

std::span<const std::byte> ZmtpSession::PeekSendData() const
{
    if (const auto* ctrl{std::get_if<std::vector<std::byte>>(&m_in_flight)}) {
        return std::span{*ctrl}.subspan(m_send_offset);
    }
    if (const auto* data{std::get_if<detail::QueuedData>(&m_in_flight)}) {
        return std::span{*data->bytes}.subspan(m_send_offset);
    }
    return {};
}

bool ZmtpSession::HasSendData() const
{
    return !std::holds_alternative<std::monostate>(m_in_flight);
}

size_t ZmtpSession::PendingControlFrames() const
{
    return m_control_queue.size() + (std::holds_alternative<std::vector<std::byte>>(m_in_flight) ? 1U : 0U);
}

void ZmtpSession::ConsumeSentData(size_t bytes_sent)
{
    if (bytes_sent == 0) return;

    size_t chunk_size{0};
    if (const auto* ctrl{std::get_if<std::vector<std::byte>>(&m_in_flight)}) {
        chunk_size = ctrl->size();
        if (!Assume(bytes_sent <= chunk_size - m_send_offset)) {
            Fail();
            return;
        }
        m_send_offset += bytes_sent;
    } else if (const auto* data{std::get_if<detail::QueuedData>(&m_in_flight)}) {
        chunk_size = data->bytes->size();
        if (!Assume(bytes_sent <= chunk_size - m_send_offset)) {
            Fail();
            return;
        }
        m_send_offset += bytes_sent;
        if (m_send_offset == chunk_size) {
            if (!Assume(m_queued_data_bytes >= chunk_size) || !Assume(data->topic_it->second > 0)) {
                Fail();
                return;
            }
            m_queued_data_bytes -= chunk_size;
            if (--data->topic_it->second == 0) {
                m_topic_counts.erase(data->topic_it);
            }
        }
    } else {
        Assume(false);
        Fail();
        return;
    }

    if (m_send_offset == chunk_size) {
        m_in_flight = std::monostate{};
        m_send_offset = 0;
        PromoteNextInFlight();
    }
}

} // namespace zmq
