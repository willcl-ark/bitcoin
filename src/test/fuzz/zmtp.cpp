// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <crypto/common.h>
#include <netaddress.h>
#include <netbase.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>
#include <util/check.h>
#include <zmq/zmqserver.h>
#include <zmq/zmtp.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::vector<std::byte> DrainOutbound(zmq::ZmtpSession& session)
{
    std::vector<std::byte> out;
    while (session.HasSendData()) {
        const auto chunk{session.PeekSendData()};
        out.insert(out.end(), chunk.begin(), chunk.end());
        session.ConsumeSentData(chunk.size());
    }
    return out;
}

bool ParseWireFrame(std::span<const std::byte> stream, size_t& offset, bool& is_command, bool& has_more, std::span<const std::byte>& payload)
{
    if (stream.size() - offset < 2) return false;
    const uint8_t flags{std::to_integer<uint8_t>(stream[offset])};
    if ((flags & 0xF8U) != 0) return false;
    has_more = (flags & 0x01U) != 0;
    const bool is_long{(flags & 0x02U) != 0};
    is_command = (flags & 0x04U) != 0;
    if (is_command && has_more) return false;

    const size_t hdr_len{is_long ? size_t{9} : size_t{2}};
    if (stream.size() - offset < hdr_len) return false;

    const uint64_t len{is_long ? ReadBE64(stream.data() + offset + 1)
                               : uint64_t{std::to_integer<uint8_t>(stream[offset + 1])}};
    if (len > stream.size() - offset - hdr_len) return false;

    payload = stream.subspan(offset + hdr_len, static_cast<size_t>(len));
    offset += hdr_len + static_cast<size_t>(len);
    return true;
}

void VerifyOutboundWireStream(std::span<const std::byte> stream)
{
    assert(stream.size() >= zmq::GREETING_SIZE);
    const auto expected_greeting{zmq::MakeServerGreeting()};
    assert(std::equal(expected_greeting.begin(), expected_greeting.end(), stream.begin()));

    size_t offset{zmq::GREETING_SIZE};
    if (offset == stream.size()) return;

    // First frame after greeting is always READY with Socket-Type = PUB.
    bool is_cmd{false};
    bool has_more{false};
    std::span<const std::byte> payload;
    Assert(ParseWireFrame(stream, offset, is_cmd, has_more, payload));
    assert(is_cmd && !has_more);
    assert(payload.size() >= 6);
    assert(std::to_integer<uint8_t>(payload[0]) == 5);
    const std::string_view ready_name{reinterpret_cast<const char*>(payload.data() + 1), 5};
    assert(ready_name == "READY");

    while (offset < stream.size()) {
        Assert(ParseWireFrame(stream, offset, is_cmd, has_more, payload));
        if (is_cmd) {
            assert(!has_more);
            assert(payload.size() >= 5);
            assert(std::to_integer<uint8_t>(payload[0]) == 4);
            const std::string_view cmd_name{reinterpret_cast<const char*>(payload.data() + 1), 4};
            assert(cmd_name == "PONG");
            assert(payload.size() - 5 <= zmq::MAX_PING_CONTEXT_SIZE);
        } else {
            // Data messages are strictly 3-part: topic (MORE), body (MORE), 4-byte LE sequence (!MORE).
            assert(has_more);
            Assert(ParseWireFrame(stream, offset, is_cmd, has_more, payload));
            assert(!is_cmd && has_more);
            Assert(ParseWireFrame(stream, offset, is_cmd, has_more, payload));
            assert(!is_cmd && !has_more && payload.size() == sizeof(uint32_t));
        }
    }
    assert(offset == stream.size());
}

void AppendFuzzFrame(std::vector<std::byte>& out, std::span<const std::byte> payload, bool more, bool is_command, bool force_long)
{
    uint8_t flags{0};
    if (more) flags |= 0x01U;
    if (is_command) flags |= 0x04U;
    if (force_long || payload.size() > 255) {
        flags |= 0x02U;
        out.push_back(std::byte{flags});
        std::array<std::byte, 8> len_bytes{};
        WriteBE64(len_bytes.data(), static_cast<uint64_t>(payload.size()));
        out.insert(out.end(), len_bytes.begin(), len_bytes.end());
    } else {
        out.push_back(std::byte{flags});
        out.push_back(static_cast<std::byte>(payload.size()));
    }
    out.insert(out.end(), payload.begin(), payload.end());
}

void AppendCommand(std::vector<std::byte>& out, std::string_view name, std::span<const std::byte> body, bool force_long)
{
    std::vector<std::byte> payload;
    payload.reserve(1 + name.size() + body.size());
    payload.push_back(static_cast<std::byte>(name.size()));
    const auto name_bytes{std::as_bytes(std::span{name})};
    payload.insert(payload.end(), name_bytes.begin(), name_bytes.end());
    payload.insert(payload.end(), body.begin(), body.end());
    AppendFuzzFrame(out, payload, /*more=*/false, /*is_command=*/true, force_long);
}

void AppendValidReady(std::vector<std::byte>& out, std::string_view socket_type)
{
    std::vector<std::byte> body;
    constexpr std::string_view KEY{"Socket-Type"};
    body.push_back(static_cast<std::byte>(KEY.size()));
    const auto key_bytes{std::as_bytes(std::span{KEY})};
    body.insert(body.end(), key_bytes.begin(), key_bytes.end());
    std::array<std::byte, 4> val_len{};
    WriteBE32(val_len.data(), static_cast<uint32_t>(socket_type.size()));
    body.insert(body.end(), val_len.begin(), val_len.end());
    const auto type_bytes{std::as_bytes(std::span{socket_type})};
    body.insert(body.end(), type_bytes.begin(), type_bytes.end());
    AppendCommand(out, "READY", body, /*force_long=*/false);
}

std::vector<std::byte> BuildWireInput(FuzzedDataProvider& provider)
{
    switch (provider.ConsumeIntegralInRange<int>(0, 2)) {
    case 0: {
        const auto bytes{provider.ConsumeBytes<uint8_t>(2 * zmq::MAX_RECV_BUFFER_SIZE)};
        return {reinterpret_cast<const std::byte*>(bytes.data()),
                reinterpret_cast<const std::byte*>(bytes.data()) + bytes.size()};
    }
    case 1: {
        const auto greeting{zmq::MakeServerGreeting()};
        std::vector<std::byte> out(greeting.begin(), greeting.end());
        const auto tail{provider.ConsumeBytes<uint8_t>(2 * zmq::MAX_RECV_BUFFER_SIZE)};
        const auto tail_bytes{std::as_bytes(std::span{tail})};
        out.insert(out.end(), tail_bytes.begin(), tail_bytes.end());
        return out;
    }
    default: {
        const auto greeting{zmq::MakeServerGreeting()};
        std::vector<std::byte> out(greeting.begin(), greeting.end());
        AppendValidReady(out, provider.ConsumeBool() ? "SUB" : "XSUB");

        LIMITED_WHILE(provider.remaining_bytes() > 0 && out.size() < 2 * zmq::MAX_RECV_BUFFER_SIZE, 32)
        {
            const bool force_long{provider.ConsumeBool()};
            switch (provider.ConsumeIntegralInRange<int>(0, 4)) {
            case 0: {
                const std::string topic{provider.ConsumeRandomLengthString(zmq::MAX_SUBSCRIPTION_LENGTH + 8)};
                AppendCommand(out, "SUBSCRIBE", std::as_bytes(std::span{topic}), force_long);
                break;
            }
            case 1: {
                const std::string topic{provider.ConsumeRandomLengthString(zmq::MAX_SUBSCRIPTION_LENGTH + 8)};
                AppendCommand(out, "CANCEL", std::as_bytes(std::span{topic}), force_long);
                break;
            }
            case 2: {
                const auto body{provider.ConsumeBytes<uint8_t>(zmq::MAX_PING_CONTEXT_SIZE + 8)};
                AppendCommand(out, "PING", std::as_bytes(std::span{body}), force_long);
                break;
            }
            case 3: {
                std::vector<std::byte> msg;
                msg.push_back(provider.ConsumeBool() ? std::byte{0x01} : std::byte{0x00});
                const std::string topic{provider.ConsumeRandomLengthString(zmq::MAX_SUBSCRIPTION_LENGTH + 8)};
                const auto topic_bytes{std::as_bytes(std::span{topic})};
                msg.insert(msg.end(), topic_bytes.begin(), topic_bytes.end());
                AppendFuzzFrame(out, msg, /*more=*/false, /*is_command=*/false, force_long);
                break;
            }
            case 4: {
                const std::string name{provider.ConsumeRandomLengthString(16)};
                const auto body{provider.ConsumeBytes<uint8_t>(64)};
                AppendCommand(out, name, std::as_bytes(std::span{body}), force_long);
                break;
            }
            }
        }
        return out;
    }
    }
}

void CheckSegmentationIndependence(std::span<const std::byte> input, FuzzedDataProvider& provider)
{
    zmq::ZmtpSession one_shot;
    const bool ok_one{one_shot.Feed(input)};
    assert(one_shot.RecvBufferSize() <= zmq::MAX_RECV_BUFFER_SIZE);
    const auto out_one{DrainOutbound(one_shot)};
    VerifyOutboundWireStream(out_one);

    zmq::ZmtpSession chunked;
    bool ok_chunked{true};
    std::span<const std::byte> remaining{input};
    while (!remaining.empty()) {
        const size_t n{provider.ConsumeIntegralInRange<size_t>(1, remaining.size())};
        ok_chunked = chunked.Feed(remaining.subspan(0, n));
        assert(chunked.RecvBufferSize() <= zmq::MAX_RECV_BUFFER_SIZE);
        remaining = remaining.subspan(n);
        if (!ok_chunked) break;
    }
    const auto out_chunked{DrainOutbound(chunked)};
    VerifyOutboundWireStream(out_chunked);

    assert(ok_one == ok_chunked);
    assert(one_shot.GetState() == chunked.GetState());
    assert(one_shot.Subscriptions() == chunked.Subscriptions());
    assert(one_shot.HeartbeatTtl() == chunked.HeartbeatTtl());
    assert(out_one == out_chunked);
}

void FuzzInterleavedSession(std::span<const std::byte> input, FuzzedDataProvider& provider)
{
    zmq::ZmtpSession session;
    std::vector<std::byte> outbound_stream;
    size_t offset{0};
    const size_t hwm{provider.ConsumeIntegralInRange<size_t>(0, 16)};

    LIMITED_WHILE(provider.remaining_bytes() > 0, 128)
    {
        switch (provider.ConsumeIntegralInRange<int>(0, 2)) {
        case 0: {
            if (offset >= input.size()) break;
            const size_t n{provider.ConsumeIntegralInRange<size_t>(1, input.size() - offset)};
            (void)session.Feed(input.subspan(offset, n));
            offset += n;
            assert(session.RecvBufferSize() <= zmq::MAX_RECV_BUFFER_SIZE);
            assert(session.SubscriptionCount() <= zmq::MAX_SUBSCRIPTIONS_PER_CLIENT);
            assert(session.PendingControlFrames() <= zmq::MAX_PENDING_PONGS);
            break;
        }
        case 1: {
            const std::string topic{provider.ConsumeRandomLengthString(32)};
            const std::string body_str{provider.ConsumeRandomLengthString(512)};
            const uint32_t seq{provider.ConsumeIntegral<uint32_t>()};
            const auto wire{zmq::EncodePublishMessage(topic, std::as_bytes(std::span{body_str}), seq)};
            (void)session.EnqueuePublish(topic, wire, hwm);
            if (hwm == 0) {
                assert(session.QueuedDataMessages() <= zmq::MAX_UNLIMITED_HWM_QUEUE);
                assert(session.QueuedDataBytes() <= zmq::MAX_UNLIMITED_HWM_BYTES);
            } else {
                assert(session.QueuedDataMessages(topic) <= hwm);
            }
            break;
        }
        case 2: {
            if (session.HasSendData()) {
                const auto avail{session.PeekSendData()};
                const size_t consume{provider.ConsumeIntegralInRange<size_t>(0, avail.size())};
                outbound_stream.insert(outbound_stream.end(), avail.begin(), avail.begin() + consume);
                session.ConsumeSentData(consume);
            }
            break;
        }
        }
    }

    const auto tail{DrainOutbound(session)};
    outbound_stream.insert(outbound_stream.end(), tail.begin(), tail.end());
    assert(session.QueuedDataMessages() == 0);
    assert(session.QueuedDataBytes() == 0);
    VerifyOutboundWireStream(outbound_stream);
}

} // namespace

FUZZ_TARGET(zmtp)
{
    FuzzedDataProvider provider{buffer.data(), buffer.size()};

    // Fuzz endpoint parsing without performing live DNS queries.
    const std::string addr{provider.ConsumeRandomLengthString(320)};
    auto no_dns = [](const std::string& name, bool allow_lookup) -> std::vector<CNetAddr> {
        if (allow_lookup) return {};
        return WrappedGetAddrInfo(name, /*allow_lookup=*/false);
    };
    (void)zmq::ParseZmqEndpoint(addr, no_dns);

    const auto wire_bytes{BuildWireInput(provider)};

    CheckSegmentationIndependence(wire_bytes, provider);
    FuzzInterleavedSession(wire_bytes, provider);
}
