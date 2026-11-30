// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <bitcoin-build-config.h>

#include <compat/compat.h>
#include <crypto/common.h>
#include <netaddress.h>
#include <netbase.h>
#include <test/util/net.h>
#include <test/util/setup_common.h>
#include <test/util/time.h>
#include <util/fs.h>
#include <util/sock.h>
#include <util/string.h>
#include <zmq/zmqserver.h>
#include <zmq/zmtp.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifdef HAVE_SOCKADDR_UN
#include <cstdlib>
#include <sys/un.h>
#endif

namespace {

using namespace std::literals;

std::vector<std::byte> BytesOf(std::string_view s)
{
    const auto sp{std::as_bytes(std::span{s})};
    return {sp.begin(), sp.end()};
}

void AppendBytes(std::vector<std::byte>& dst, std::string_view s)
{
    const auto sp{std::as_bytes(std::span{s})};
    dst.insert(dst.end(), sp.begin(), sp.end());
}

std::vector<std::byte> DrainSessionSend(zmq::ZmtpSession& session)
{
    std::vector<std::byte> out;
    while (session.HasSendData()) {
        const auto chunk{session.PeekSendData()};
        out.insert(out.end(), chunk.begin(), chunk.end());
        session.ConsumeSentData(chunk.size());
    }
    return out;
}

std::vector<std::byte> MakeClientGreeting(uint8_t minor = 1, std::string_view mech = "NULL", uint8_t as_server = 0, uint8_t major = 3)
{
    std::vector<std::byte> g(zmq::GREETING_SIZE, std::byte{0});
    g[0] = std::byte{0xFF};
    g[9] = std::byte{0x7F};
    g[10] = std::byte{major};
    g[11] = std::byte{minor};
    for (size_t i{0}; i < std::min<size_t>(mech.size(), 20); ++i) {
        g[12 + i] = static_cast<std::byte>(mech[i]);
    }
    g[32] = std::byte{as_server};
    return g;
}

std::vector<std::byte> MakeFrame(uint8_t flags, std::span<const std::byte> payload)
{
    std::vector<std::byte> out;
    if (payload.size() <= 255) {
        out.push_back(std::byte{flags});
        out.push_back(static_cast<std::byte>(payload.size()));
    } else {
        out.push_back(std::byte{static_cast<uint8_t>(flags | 0x02)});
        std::array<std::byte, 8> len_buf{};
        WriteBE64(len_buf.data(), static_cast<uint64_t>(payload.size()));
        out.insert(out.end(), len_buf.begin(), len_buf.end());
    }
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<std::byte> MakeCommand(std::string_view name, std::span<const std::byte> body = {}, uint8_t flags = 0x04)
{
    std::vector<std::byte> payload;
    payload.push_back(static_cast<std::byte>(name.size()));
    AppendBytes(payload, name);
    payload.insert(payload.end(), body.begin(), body.end());
    return MakeFrame(flags, payload);
}

std::vector<std::byte> MakeReady(std::string_view socket_type = "SUB", std::string_view key = "Socket-Type", bool include_extra = false)
{
    std::vector<std::byte> body;
    if (include_extra) {
        const std::string_view extra_k{"Identity"};
        const std::string_view extra_v{"client1"};
        body.push_back(static_cast<std::byte>(extra_k.size()));
        AppendBytes(body, extra_k);
        std::array<std::byte, 4> len_buf{};
        WriteBE32(len_buf.data(), static_cast<uint32_t>(extra_v.size()));
        body.insert(body.end(), len_buf.begin(), len_buf.end());
        AppendBytes(body, extra_v);
    }
    body.push_back(static_cast<std::byte>(key.size()));
    AppendBytes(body, key);
    std::array<std::byte, 4> len_buf{};
    WriteBE32(len_buf.data(), static_cast<uint32_t>(socket_type.size()));
    body.insert(body.end(), len_buf.begin(), len_buf.end());
    AppendBytes(body, socket_type);
    return MakeCommand("READY", body);
}

std::vector<std::byte> MakeZmtp30Sub(uint8_t kind, std::string_view prefix, uint8_t flags = 0x00)
{
    std::vector<std::byte> payload;
    payload.push_back(std::byte{kind});
    AppendBytes(payload, prefix);
    return MakeFrame(flags, payload);
}

#ifdef HAVE_SOCKADDR_UN
// Provides a short temporary directory when the test fixture path exceeds sockaddr_un::sun_path.
struct ShortUnixSocketDir {
    fs::path dir;
    bool owned{false};

    explicit ShortUnixSocketDir(const fs::path& preferred_dir, std::string_view suffix_example)
    {
        if (fs::PathToString(preferred_dir).size() + suffix_example.size() < sizeof(sockaddr_un::sun_path)) {
            dir = preferred_dir;
            return;
        }
        std::string tmpl{"/tmp/btczmqXXXXXX"};
        if (mkdtemp(tmpl.data()) != nullptr) {
            dir = fs::PathFromString(tmpl);
            owned = true;
        }
    }

    ~ShortUnixSocketDir()
    {
        if (owned) {
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(dir, ec)) {
                fs::remove(entry.path(), ec);
            }
            fs::remove(dir, ec);
        }
    }
};
#endif

} // namespace

BOOST_FIXTURE_TEST_SUITE(zmq_tests, SocketTestingSetup)

BOOST_AUTO_TEST_CASE(zmtp_handshake_tests)
{
    // Server greeting format and immediate queueing.
    {
        zmq::ZmtpSession s;
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::AwaitingGreeting);
        const auto greeting{DrainSessionSend(s)};
        BOOST_REQUIRE_EQUAL(greeting.size(), zmq::GREETING_SIZE);
        BOOST_CHECK(greeting[0] == std::byte{0xFF});
        BOOST_CHECK(greeting[9] == std::byte{0x7F});
        BOOST_CHECK(greeting[10] == std::byte{0x03});
        BOOST_CHECK(greeting[11] == std::byte{0x01});
        BOOST_CHECK(greeting[12] == std::byte{'N'});
        BOOST_CHECK(greeting[13] == std::byte{'U'});
        BOOST_CHECK(greeting[14] == std::byte{'L'});
        BOOST_CHECK(greeting[15] == std::byte{'L'});
        BOOST_CHECK(greeting[32] == std::byte{0x00});
    }

    // Valid ZMTP 3.1 SUB handshake fed 1 byte at a time.
    {
        zmq::ZmtpSession s;
        (void)DrainSessionSend(s);

        std::vector<std::byte> stream{MakeClientGreeting(1, "NULL", 0, 3)};
        const auto ready{MakeReady("SUB", "socket-type", /*include_extra=*/true)};
        stream.insert(stream.end(), ready.begin(), ready.end());

        for (size_t i{0}; i < stream.size(); ++i) {
            BOOST_REQUIRE(s.Feed(std::span{stream}.subspan(i, 1)));
            if (i + 1 == zmq::GREETING_SIZE) {
                BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::AwaitingReady);
                const auto srv_ready{DrainSessionSend(s)};
                BOOST_CHECK_EQUAL(srv_ready.size(), 27U);
            }
        }
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Active);
    }

    // Valid ZMTP 3.0 XSUB handshake in one shot.
    {
        zmq::ZmtpSession s;
        (void)DrainSessionSend(s);
        std::vector<std::byte> stream{MakeClientGreeting(0, "NULL", 0, 3)};
        const auto ready{MakeReady("XSUB")};
        stream.insert(stream.end(), ready.begin(), ready.end());
        BOOST_CHECK(s.Feed(stream));
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Active);
    }

    // Rejected greetings: bad signature, version < 3, non-NULL mechanism, as-server != 0.
    for (const auto& bad_greeting : {
             [] { auto g{MakeClientGreeting()}; g[0] = std::byte{0x00}; return g; }(),
             [] { auto g{MakeClientGreeting()}; g[9] = std::byte{0x00}; return g; }(),
             MakeClientGreeting(0, "NULL", 0, 2),
             MakeClientGreeting(1, "PLAIN", 0, 3),
             MakeClientGreeting(1, "NULL", 1, 3),
         }) {
        zmq::ZmtpSession s;
        BOOST_CHECK(!s.Feed(bad_greeting));
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Error);
        BOOST_CHECK(!s.Feed(MakeClientGreeting()));
    }

    // Rejected READY variants.
    const auto expect_ready_fail = [](std::span<const std::byte> frame) {
        zmq::ZmtpSession s;
        BOOST_REQUIRE(s.Feed(MakeClientGreeting()));
        BOOST_CHECK(!s.Feed(frame));
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Error);
    };

    expect_ready_fail(MakeCommand("HELLO"));
    expect_ready_fail(MakeCommand("READY")); // missing Socket-Type
    expect_ready_fail(MakeReady("PUB"));
    expect_ready_fail(MakeReady("REQ"));
    expect_ready_fail(MakeFrame(0x00, BytesOf("\x05READY"))); // not a command
    expect_ready_fail(MakeFrame(0x05, BytesOf("\x05READY"))); // COMMAND | MORE
    expect_ready_fail(MakeFrame(0x08, BytesOf("\x05READY"))); // reserved flag bit

    // Duplicate Socket-Type rejected.
    {
        auto r1{MakeReady("SUB")};
        std::vector<std::byte> dup_payload(r1.begin() + 2, r1.end());
        const auto k{BytesOf("Socket-Type")};
        dup_payload.push_back(static_cast<std::byte>(k.size()));
        dup_payload.insert(dup_payload.end(), k.begin(), k.end());
        std::array<std::byte, 4> len_buf{};
        WriteBE32(len_buf.data(), 3);
        dup_payload.insert(dup_payload.end(), len_buf.begin(), len_buf.end());
        AppendBytes(dup_payload, "SUB");
        expect_ready_fail(MakeFrame(0x04, dup_payload));
    }

    // Oversized long frame header rejected immediately without waiting for body.
    {
        zmq::ZmtpSession s;
        BOOST_REQUIRE(s.Feed(MakeClientGreeting()));
        std::array<std::byte, 9> hdr{};
        hdr[0] = std::byte{0x06}; // COMMAND | LONG
        WriteBE64(hdr.data() + 1, zmq::MAX_INBOUND_FRAME_SIZE + 1);
        BOOST_CHECK(!s.Feed(hdr));
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Error);
    }
}

BOOST_AUTO_TEST_CASE(zmtp_subscription_and_encoding_tests)
{
    auto make_active_session = [] {
        zmq::ZmtpSession s;
        BOOST_REQUIRE(s.Feed(MakeClientGreeting()));
        BOOST_REQUIRE(s.Feed(MakeReady("XSUB")));
        (void)DrainSessionSend(s);
        return s;
    };

    // Prefix matching, refcounted XSUB subscriptions, and ZMTP 3.0 + 3.1 frames.
    {
        auto s{make_active_session()};
        BOOST_CHECK(!s.Matches("hashblock"));

        // Subscribe to prefix "hash" via ZMTP 3.1 SUBSCRIBE command.
        BOOST_CHECK(s.Feed(MakeCommand("SUBSCRIBE", BytesOf("hash"))));
        BOOST_CHECK(s.Matches("hashblock"));
        BOOST_CHECK(s.Matches("hashtx"));
        BOOST_CHECK(!s.Matches("rawblock"));

        // Duplicate subscribe stays idempotent (matching libzmq PUB pipe membership);
        // a single CANCEL removes it immediately.
        BOOST_CHECK(s.Feed(MakeZmtp30Sub(0x01, "hash")));
        BOOST_CHECK_EQUAL(s.SubscriptionCount(), 1U);
        BOOST_CHECK(s.Feed(MakeCommand("CANCEL", BytesOf("hash"))));
        BOOST_CHECK(!s.Matches("hashblock"));
        BOOST_CHECK_EQUAL(s.SubscriptionCount(), 0U);
        BOOST_CHECK(s.Feed(MakeZmtp30Sub(0x00, "hash")));
        BOOST_CHECK_EQUAL(s.SubscriptionCount(), 0U);

        // Empty prefix matches everything.
        BOOST_CHECK(s.Feed(MakeCommand("SUBSCRIBE", {})));
        BOOST_CHECK(s.Matches(""));
        BOOST_CHECK(s.Matches("sequence"));
    }

    // Non-subscription data messages (empty, unknown prefix, multipart) are ignored in Active state.
    {
        auto s{make_active_session()};
        BOOST_CHECK(s.Feed(MakeFrame(0x00, {})));
        BOOST_CHECK(s.Feed(MakeFrame(0x00, BytesOf("\x02ignored"))));
        BOOST_CHECK(s.Feed(MakeFrame(0x01, BytesOf("part1")))); // MORE -> begins ignored multipart
        BOOST_CHECK(s.Feed(MakeFrame(0x00, BytesOf("\x01sneaky")))); // final frame of ignored multipart
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Active);
        BOOST_CHECK_EQUAL(s.SubscriptionCount(), 0U);
        BOOST_CHECK(!s.Matches("sneaky"));

        BOOST_CHECK(s.Feed(MakeZmtp30Sub(0x01, "hashblock")));
        BOOST_CHECK(s.Matches("hashblock"));
    }

    // Subscription length and count limits.
    {
        auto s{make_active_session()};
        for (size_t i{0}; i < zmq::MAX_SUBSCRIPTIONS_PER_CLIENT; ++i) {
            const std::string topic{"t" + util::ToString(i)};
            BOOST_REQUIRE(s.Feed(MakeCommand("SUBSCRIBE", BytesOf(topic))));
        }
        BOOST_CHECK_EQUAL(s.SubscriptionCount(), zmq::MAX_SUBSCRIPTIONS_PER_CLIENT);
        BOOST_CHECK(!s.Feed(MakeCommand("SUBSCRIBE", BytesOf("overflow"))));
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Error);
    }
    {
        auto s{make_active_session()};
        const std::string max_len(zmq::MAX_SUBSCRIPTION_LENGTH, 'a');
        BOOST_CHECK(s.Feed(MakeZmtp30Sub(0x01, max_len)));
        const std::string too_long(zmq::MAX_SUBSCRIPTION_LENGTH + 1, 'a');
        BOOST_CHECK(!s.Feed(MakeZmtp30Sub(0x01, too_long)));
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Error);
    }

    // PING -> PONG, persistent TTL tracking, and drop-at-cap FIFO control queuing.
    {
        auto s{make_active_session()};
        BOOST_CHECK(!s.HeartbeatTtl().has_value());
        const auto ping_body{BytesOf("\x00\x0a" "ctx1"sv)};
        BOOST_CHECK(s.Feed(MakeCommand("PING", ping_body)));
        BOOST_REQUIRE(s.HeartbeatTtl().has_value());
        BOOST_CHECK(*s.HeartbeatTtl() == std::chrono::milliseconds{1000});
        BOOST_CHECK_EQUAL(s.PendingControlFrames(), 1U);
        const auto pong{DrainSessionSend(s)};
        BOOST_CHECK_EQUAL(s.PendingControlFrames(), 0U);
        const auto expected{MakeCommand("PONG", BytesOf("ctx1"))};
        BOOST_CHECK(pong == expected);

        // Subsequent non-PING frames keep the persistent heartbeat TTL active.
        BOOST_CHECK(s.Feed(MakeCommand("SUBSCRIBE", BytesOf("hash"))));
        BOOST_REQUIRE(s.HeartbeatTtl().has_value());
        BOOST_CHECK(*s.HeartbeatTtl() == std::chrono::milliseconds{1000});
        BOOST_CHECK(s.Feed(MakeCommand("CANCEL", BytesOf("hash"))));

        // A PING with TTL == 0 clears the heartbeat TTL.
        BOOST_CHECK(s.Feed(MakeCommand("PING", BytesOf("\x00\x00"sv))));
        BOOST_CHECK(!s.HeartbeatTtl().has_value());
        (void)DrainSessionSend(s);

        // Flooding past MAX_PENDING_PONGS drops excess PONGs while preserving the first 8 in FIFO order.
        for (size_t i{0}; i < zmq::MAX_PENDING_PONGS + 4; ++i) {
            const std::string ping_ctx{std::string{"\x00\x00p", 3} + util::ToString(i)};
            BOOST_REQUIRE(s.Feed(MakeCommand("PING", BytesOf(ping_ctx))));
        }
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Active);
        BOOST_CHECK_EQUAL(s.PendingControlFrames(), zmq::MAX_PENDING_PONGS);
        std::vector<std::byte> expected_pongs;
        for (size_t i{0}; i < zmq::MAX_PENDING_PONGS; ++i) {
            const auto p{MakeCommand("PONG", BytesOf("p" + util::ToString(i)))};
            expected_pongs.insert(expected_pongs.end(), p.begin(), p.end());
        }
        BOOST_CHECK(DrainSessionSend(s) == expected_pongs);
        BOOST_CHECK_EQUAL(s.PendingControlFrames(), 0U);

        // Dropping excess PONGs while a data chunk is partially sent preserves the in-flight chunk.
        BOOST_REQUIRE(s.Feed(MakeCommand("SUBSCRIBE", BytesOf("hashblock"))));
        const auto data_msg{zmq::EncodePublishMessage("hashblock", BytesOf("0123456789abcdef0123456789abcdef"), 9)};
        BOOST_REQUIRE(s.EnqueuePublish("hashblock", data_msg, /*hwm=*/10));
        const auto partial{s.PeekSendData().first(3)};
        std::vector<std::byte> partial_received(partial.begin(), partial.end());
        s.ConsumeSentData(3);
        for (size_t i{0}; i < zmq::MAX_PENDING_PONGS + 2; ++i) {
            const std::string ping_ctx{std::string{"\x00\x00q", 3} + util::ToString(i)};
            BOOST_REQUIRE(s.Feed(MakeCommand("PING", BytesOf(ping_ctx))));
        }
        BOOST_CHECK(s.GetState() == zmq::ZmtpSession::State::Active);
        BOOST_CHECK_EQUAL(s.PendingControlFrames(), zmq::MAX_PENDING_PONGS);
        const auto tail{DrainSessionSend(s)};
        partial_received.insert(partial_received.end(), tail.begin(), tail.end());
        std::vector<std::byte> expected_partial(data_msg->begin(), data_msg->end());
        for (size_t i{0}; i < zmq::MAX_PENDING_PONGS; ++i) {
            const auto p{MakeCommand("PONG", BytesOf("q" + util::ToString(i)))};
            expected_partial.insert(expected_partial.end(), p.begin(), p.end());
        }
        BOOST_CHECK(partial_received == expected_partial);
    }

    // EncodePublishMessage short and long payloads.
    {
        const auto body{BytesOf("abc")};
        const auto wire{zmq::EncodePublishMessage("hashtx", body, 0x01020304U)};
        // Frame 1: 0x01 0x06 "hashtx" (8)
        // Frame 2: 0x01 0x03 "abc" (5)
        // Frame 3: 0x00 0x04 04 03 02 01 (6)
        BOOST_REQUIRE_EQUAL(wire->size(), 19U);
        BOOST_CHECK((*wire)[0] == std::byte{0x01});
        BOOST_CHECK((*wire)[1] == std::byte{6});
        BOOST_CHECK((*wire)[8] == std::byte{0x01});
        BOOST_CHECK((*wire)[9] == std::byte{3});
        BOOST_CHECK((*wire)[13] == std::byte{0x00});
        BOOST_CHECK((*wire)[14] == std::byte{4});
        BOOST_CHECK_EQUAL(ReadLE32(wire->data() + 15), 0x01020304U);
    }
    {
        const std::vector<std::byte> big_body(300, std::byte{0xAA});
        const auto wire{zmq::EncodePublishMessage("rawblock", big_body, 7U)};
        // Frame 1: 0x01 0x08 "rawblock" (10)
        // Frame 2: 0x03 <8-byte BE 300> <300 bytes> (309)
        // Frame 3: 0x00 0x04 <4-byte LE 7> (6)
        BOOST_REQUIRE_EQUAL(wire->size(), 10U + 309U + 6U);
        BOOST_CHECK((*wire)[10] == std::byte{0x03});
        BOOST_CHECK_EQUAL(ReadBE64(wire->data() + 11), 300ULL);
        BOOST_CHECK_EQUAL(ReadLE32(wire->data() + 10 + 309 + 2), 7U);
    }
}

BOOST_AUTO_TEST_CASE(zmtp_hwm_and_partial_send_tests)
{
    zmq::ZmtpSession s;
    BOOST_REQUIRE(s.Feed(MakeClientGreeting()));
    BOOST_REQUIRE(s.Feed(MakeReady("SUB")));
    BOOST_REQUIRE(s.Feed(MakeCommand("SUBSCRIBE", BytesOf("hashblock"))));
    (void)DrainSessionSend(s);

    const auto payload{BytesOf("0123456789abcdef0123456789abcdef")};
    const auto msg1{zmq::EncodePublishMessage("hashblock", payload, 1)};
    const auto msg2{zmq::EncodePublishMessage("hashblock", payload, 2)};
    const auto msg3{zmq::EncodePublishMessage("hashblock", payload, 3)};
    const auto msg4{zmq::EncodePublishMessage("hashblock", payload, 4)};

    BOOST_CHECK(s.EnqueuePublish("hashblock", msg1, /*hwm=*/2));
    BOOST_CHECK(s.EnqueuePublish("hashblock", msg2, /*hwm=*/2));
    BOOST_CHECK(!s.EnqueuePublish("hashblock", msg3, /*hwm=*/2));
    BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 2U);

    // Partially consume msg1, then inject a PING -> PONG must follow msg1 cleanly.
    const auto first_part{s.PeekSendData().first(5)};
    std::vector<std::byte> received(first_part.begin(), first_part.end());
    s.ConsumeSentData(5);
    BOOST_CHECK(s.Feed(MakeCommand("PING", BytesOf("\x00\x05" "hi"sv))));

    const auto rest{DrainSessionSend(s)};
    received.insert(received.end(), rest.begin(), rest.end());

    const auto pong{MakeCommand("PONG", BytesOf("hi"))};
    std::vector<std::byte> expected;
    expected.insert(expected.end(), msg1->begin(), msg1->end());
    expected.insert(expected.end(), pong.begin(), pong.end());
    expected.insert(expected.end(), msg2->begin(), msg2->end());
    BOOST_CHECK(received == expected);
    BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 0U);

    // PeekSendData() before a PING stays bound to the in-flight chunk even at offset 0.
    {
        const auto msg_before_ping{zmq::EncodePublishMessage("hashblock", payload, 5)};
        BOOST_REQUIRE(s.EnqueuePublish("hashblock", msg_before_ping, /*hwm=*/10));
        const auto peeked{s.PeekSendData()};
        BOOST_REQUIRE_EQUAL(peeked.size(), msg_before_ping->size());
        BOOST_CHECK(s.Feed(MakeCommand("PING", BytesOf("\x00\x05" "p0"sv))));
        const size_t split{4};
        std::vector<std::byte> recv_in_flight(peeked.begin(), peeked.begin() + split);
        s.ConsumeSentData(split);
        const auto rest_in_flight{DrainSessionSend(s)};
        recv_in_flight.insert(recv_in_flight.end(), rest_in_flight.begin(), rest_in_flight.end());
        const auto pong_p0{MakeCommand("PONG", BytesOf("p0"))};
        std::vector<std::byte> exp_in_flight(msg_before_ping->begin(), msg_before_ping->end());
        exp_in_flight.insert(exp_in_flight.end(), pong_p0.begin(), pong_p0.end());
        BOOST_CHECK(recv_in_flight == exp_in_flight);
    }

    // Per-topic HWM counts independently even on a shared session.
    {
        BOOST_REQUIRE(s.Feed(MakeCommand("SUBSCRIBE", BytesOf(""))));
        const auto rawtx_msg{zmq::EncodePublishMessage("rawtx", payload, 1)};
        for (int i{0}; i < 3; ++i) {
            BOOST_CHECK(s.EnqueuePublish("rawtx", rawtx_msg, /*hwm=*/3));
        }
        BOOST_CHECK(!s.EnqueuePublish("rawtx", rawtx_msg, /*hwm=*/3));
        BOOST_CHECK_EQUAL(s.QueuedDataMessages("rawtx"), 3U);
        BOOST_CHECK_EQUAL(s.QueuedDataMessages("hashblock"), 0U);
        BOOST_CHECK(s.EnqueuePublish("hashblock", msg1, /*hwm=*/1));
        BOOST_CHECK(!s.EnqueuePublish("hashblock", msg2, /*hwm=*/1));
        BOOST_CHECK_EQUAL(s.QueuedDataMessages("hashblock"), 1U);
        BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 4U);
        (void)DrainSessionSend(s);
        BOOST_CHECK_EQUAL(s.QueuedDataMessages("rawtx"), 0U);
        BOOST_CHECK_EQUAL(s.QueuedDataMessages("hashblock"), 0U);
        BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 0U);
    }

    // Unlimited HWM (0) allows more than default 1000 messages.
    for (uint32_t i{0}; i < 1500; ++i) {
        BOOST_REQUIRE(s.EnqueuePublish("hashblock", msg4, /*hwm=*/0));
    }
    BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 1500U);
    BOOST_CHECK_EQUAL(s.QueuedDataBytes(), 1500U * msg4->size());
    (void)DrainSessionSend(s);
    BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 0U);
    BOOST_CHECK_EQUAL(s.QueuedDataBytes(), 0U);

    // Unlimited HWM (0) still enforces MAX_UNLIMITED_HWM_BYTES.
    const std::vector<std::byte> large_payload(32U * 1024U * 1024U, std::byte{0x42});
    const auto large_msg{zmq::EncodePublishMessage("hashblock", large_payload, 1)};
    for (int i{0}; i < 3; ++i) {
        BOOST_REQUIRE(s.EnqueuePublish("hashblock", large_msg, /*hwm=*/0));
    }
    BOOST_CHECK_EQUAL(s.QueuedDataBytes(), 3U * large_msg->size());
    BOOST_CHECK(!s.EnqueuePublish("hashblock", large_msg, /*hwm=*/0));
    BOOST_CHECK_EQUAL(s.QueuedDataMessages(), 3U);
    BOOST_CHECK_EQUAL(s.QueuedDataBytes(), 3U * large_msg->size());
}

BOOST_AUTO_TEST_CASE(zmq_endpoint_parse_tests)
{
    {
        const auto ep{zmq::ParseZmqEndpoint("tcp://127.0.0.1:28332")};
        BOOST_REQUIRE(ep);
        BOOST_REQUIRE(ep->IsTcp());
        BOOST_CHECK_EQUAL(ep->TcpService().ToStringAddrPort(), "127.0.0.1:28332");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("tcp://*:28332")};
        BOOST_REQUIRE(ep);
        BOOST_REQUIRE(ep->IsTcp());
        BOOST_CHECK_EQUAL(ep->TcpService().ToStringAddrPort(), "0.0.0.0:28332");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("tcp://0.0.0.0:28332")};
        BOOST_REQUIRE(ep);
        BOOST_REQUIRE(ep->IsTcp());
        BOOST_CHECK_EQUAL(ep->TcpService().ToStringAddrPort(), "0.0.0.0:28332");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("tcp://[::1]:28333")};
        BOOST_REQUIRE(ep);
        BOOST_REQUIRE(ep->IsTcp());
        BOOST_CHECK_EQUAL(ep->TcpService().ToStringAddrPort(), "[::1]:28333");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("tcp://[::]:28333")};
        BOOST_REQUIRE(ep);
        BOOST_REQUIRE(ep->IsTcp());
        BOOST_CHECK_EQUAL(ep->TcpService().ToStringAddrPort(), "[::]:28333");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("tcp://[0:0::0]:28333")};
        BOOST_REQUIRE(ep);
        BOOST_REQUIRE(ep->IsTcp());
        BOOST_CHECK_EQUAL(ep->TcpService().ToStringAddrPort(), "[::]:28333");
    }

    for (const std::string_view bad : {
             std::string_view{""},
             std::string_view{"foo"},
             std::string_view{"inproc://pipe"},
             std::string_view{"pgm://eth0;239.192.1.1:5555"},
             std::string_view{"tcp://127.0.0.1"},
             std::string_view{"tcp://127.0.0.1:0"},
             std::string_view{"tcp://:28332"},
             std::string_view{"tcp://127.0.0.1:28332\0extra", 27},
             // Legacy Tor-v2 IPv6 prefix must not collapse into an implicit [::] wildcard.
             std::string_view{"tcp://[fd87:d87e:eb43::1]:28332"},
         }) {
        BOOST_CHECK(!zmq::ParseZmqEndpoint(bad));
    }

#ifdef HAVE_SOCKADDR_UN
    {
        const auto ep{zmq::ParseZmqEndpoint("ipc:///tmp/bitcoin_zmq.sock")};
        BOOST_REQUIRE(ep);
        BOOST_CHECK(!ep->IsTcp());
        BOOST_CHECK_EQUAL(fs::PathToString(ep->UnixPath()), "/tmp/bitcoin_zmq.sock");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("unix:/tmp/bitcoin_zmq.sock")};
        BOOST_REQUIRE(ep);
        BOOST_CHECK(!ep->IsTcp());
        BOOST_CHECK_EQUAL(fs::PathToString(ep->UnixPath()), "/tmp/bitcoin_zmq.sock");
    }
    BOOST_CHECK(!zmq::ParseZmqEndpoint("ipc://"));
    BOOST_CHECK(!zmq::ParseZmqEndpoint("ipc://" + std::string(300, 'a')));
#ifdef __linux__
    {
        const auto ep{zmq::ParseZmqEndpoint("ipc://@bitcoin_test")};
        BOOST_REQUIRE(ep);
        BOOST_CHECK(!ep->IsTcp());
        BOOST_CHECK_EQUAL(fs::PathToString(ep->UnixPath()), "@bitcoin_test");
    }
    {
        const auto ep{zmq::ParseZmqEndpoint("unix:@bitcoin_test")};
        BOOST_REQUIRE(ep);
        BOOST_CHECK(!ep->IsTcp());
        BOOST_CHECK_EQUAL(fs::PathToString(ep->UnixPath()), "@bitcoin_test");
    }
    BOOST_CHECK(!zmq::ParseZmqEndpoint("ipc://@"));
    BOOST_CHECK(!zmq::ParseZmqEndpoint("ipc://@" + std::string(108, 'a')));
#endif
#endif

    // Hostname resolution prefers IPv4 over IPv6, falls back to IPv6, respects fNameLookup,
    // and resolves localhost/* directly without DNS.
    {
        bool dns_called{false};
        bool lookup_allowed_seen{false};
        const auto mock_dns = [&dns_called, &lookup_allowed_seen](const std::string& name, bool allow_lookup) -> std::vector<CNetAddr> {
            dns_called = true;
            if (!allow_lookup) return {};
            lookup_allowed_seen = true;
            if (name == "dualstack.example") {
                return {LookupHost("::1", /*fAllowLookup=*/false).value(),
                        LookupHost("127.0.0.1", /*fAllowLookup=*/false).value()};
            }
            if (name == "v6only.example") {
                return {LookupHost("::1", /*fAllowLookup=*/false).value()};
            }
            if (name == "torv2.example") {
                return {LookupHost("fd87:d87e:eb43::1", /*fAllowLookup=*/false).value()};
            }
            if (name == "anyv4.example") {
                return {LookupHost("0.0.0.0", /*fAllowLookup=*/false).value()};
            }
            if (name == "anyv6.example") {
                return {LookupHost("::", /*fAllowLookup=*/false).value()};
            }
            return {};
        };

        const bool saved_name_lookup{fNameLookup};
        fNameLookup = true;
        const auto ep_v4{zmq::ParseZmqEndpoint("tcp://dualstack.example:28332", mock_dns)};
        const auto ep_v6{zmq::ParseZmqEndpoint("tcp://v6only.example:28332", mock_dns)};
        const auto ep_torv2{zmq::ParseZmqEndpoint("tcp://torv2.example:28332", mock_dns)};
        const auto ep_anyv4{zmq::ParseZmqEndpoint("tcp://anyv4.example:28332", mock_dns)};
        const auto ep_anyv6{zmq::ParseZmqEndpoint("tcp://anyv6.example:28332", mock_dns)};
        fNameLookup = saved_name_lookup;

        BOOST_REQUIRE(ep_v4);
        BOOST_REQUIRE(ep_v4->IsTcp());
        BOOST_CHECK_EQUAL(ep_v4->TcpService().ToStringAddrPort(), "127.0.0.1:28332");
        BOOST_CHECK(lookup_allowed_seen);

        BOOST_REQUIRE(ep_v6);
        BOOST_REQUIRE(ep_v6->IsTcp());
        BOOST_CHECK_EQUAL(ep_v6->TcpService().ToStringAddrPort(), "[::1]:28332");

        BOOST_CHECK(!ep_torv2);
        BOOST_CHECK(!ep_anyv4);
        BOOST_CHECK(!ep_anyv6);

        lookup_allowed_seen = false;
        fNameLookup = false;
        const auto ep_disabled{zmq::ParseZmqEndpoint("tcp://dualstack.example:28332", mock_dns)};
        dns_called = false;
        const auto ep_localhost{zmq::ParseZmqEndpoint("tcp://localhost:28332", mock_dns)};
        const auto ep_localhost_upper{zmq::ParseZmqEndpoint("tcp://LOCALHOST:28332", mock_dns)};
        const auto ep_wildcard{zmq::ParseZmqEndpoint("tcp://*:28332", mock_dns)};
        fNameLookup = saved_name_lookup;

        BOOST_CHECK(!ep_disabled);
        BOOST_CHECK(!lookup_allowed_seen);
        BOOST_CHECK(!dns_called);

        BOOST_REQUIRE(ep_localhost);
        BOOST_REQUIRE(ep_localhost->IsTcp());
        BOOST_CHECK_EQUAL(ep_localhost->TcpService().ToStringAddrPort(), "127.0.0.1:28332");

        BOOST_REQUIRE(ep_localhost_upper);
        BOOST_REQUIRE(ep_localhost_upper->IsTcp());
        BOOST_CHECK_EQUAL(ep_localhost_upper->TcpService().ToStringAddrPort(), "127.0.0.1:28332");

        BOOST_REQUIRE(ep_wildcard);
        BOOST_REQUIRE(ep_wildcard->IsTcp());
        BOOST_CHECK_EQUAL(ep_wildcard->TcpService().ToStringAddrPort(), "0.0.0.0:28332");
    }
}

BOOST_AUTO_TEST_CASE(zmq_server_socket_tests)
{
    // Canonical endpoint deduplication in Bind().
    {
        zmq::ZmqServer dedup_server;
        const auto d1{dedup_server.Bind("tcp://localhost:28332")};
        BOOST_REQUIRE(d1);
        const auto d2{dedup_server.Bind("tcp://127.0.0.1:28332")};
        BOOST_REQUIRE(d2);
        BOOST_CHECK_EQUAL(*d1, *d2);

        const auto w1{dedup_server.Bind("tcp://*:28333")};
        BOOST_REQUIRE(w1);
        const auto w2{dedup_server.Bind("tcp://0.0.0.0:28333")};
        BOOST_REQUIRE(w2);
        BOOST_CHECK_EQUAL(*w1, *w2);

        size_t expected_listeners{2U};

        // Equal IPv6 address bytes and port with distinct scope IDs must not share a listener.
        if (zmq::ParseZmqEndpoint("tcp://[fe80::1%1]:28334") && zmq::ParseZmqEndpoint("tcp://[fe80::1%2]:28334")) {
            const auto s1{dedup_server.Bind("tcp://[fe80::1%1]:28334")};
            const auto s2{dedup_server.Bind("tcp://[fe80::1%2]:28334")};
            BOOST_REQUIRE(s1);
            BOOST_REQUIRE(s2);
            BOOST_CHECK_NE(*s1, *s2);
            expected_listeners += 2U;
        }

#ifdef HAVE_SOCKADDR_UN
        ShortUnixSocketDir unix_dir{m_path_root, "//z.sock"};
        BOOST_REQUIRE(!unix_dir.dir.empty());
        const std::string base_dir{fs::PathToString(unix_dir.dir)};
        const std::string u1_path{base_dir + "/z.sock"};
        const std::string u2_path{base_dir + "//z.sock"};
        BOOST_REQUIRE_LT(u2_path.size(), sizeof(sockaddr_un::sun_path));
        const auto u1{dedup_server.Bind("ipc://" + u1_path)};
        BOOST_REQUIRE(u1);
        const auto u2{dedup_server.Bind("ipc://" + u2_path)};
        BOOST_REQUIRE(u2);
        BOOST_CHECK_EQUAL(*u1, *u2);
        ++expected_listeners;
#endif
        BOOST_CHECK_EQUAL(dedup_server.GetListeningSocketCount(), expected_listeners);
        dedup_server.Stop();
    }

    zmq::ZmqServer server;
    const auto ep1{server.Bind("tcp://127.0.0.1:28332")};
    BOOST_REQUIRE(ep1);
    const auto ep2{server.Bind("tcp://127.0.0.1:28332")};
    BOOST_REQUIRE(ep2);
    BOOST_CHECK_EQUAL(*ep1, *ep2);
    BOOST_CHECK_EQUAL(server.GetListeningSocketCount(), 1U);

    server.Start();
    BOOST_CHECK(!server.HasSubscriber(*ep1, "hashblock"));

    // Build client handshake + subscription + PING sync marker.
    std::vector<std::byte> client_bytes{MakeClientGreeting()};
    const auto ready{MakeReady("SUB")};
    client_bytes.insert(client_bytes.end(), ready.begin(), ready.end());
    const auto sub{MakeCommand("SUBSCRIBE", BytesOf("hashblock"))};
    client_bytes.insert(client_bytes.end(), sub.begin(), sub.end());
    const auto ping{MakeCommand("PING", BytesOf("\x00\x00" "sync"sv))};
    client_bytes.insert(client_bytes.end(), ping.begin(), ping.end());

    const auto pong{MakeCommand("PONG", BytesOf("sync"))};
    size_t reply_bytes_seen{zmq::GREETING_SIZE + 27U + pong.size()};

    auto pipes{ConnectClient(client_bytes)};

    // Wait for server greeting + READY + PONG so we know subscription is active.
    std::vector<std::byte> received;
    auto read_until_size = [&](size_t target_size) {
        std::array<std::byte, 4096> buf;
        int attempts{500};
        while (received.size() < target_size && --attempts > 0) {
            const ssize_t n{pipes->send.GetBytes(buf.data(), buf.size(), 0)};
            if (n > 0) {
                received.insert(received.end(), buf.begin(), buf.begin() + n);
            } else {
                std::this_thread::sleep_for(10ms);
            }
        }
        BOOST_REQUIRE_GE(received.size(), target_size);
    };

    read_until_size(reply_bytes_seen);
    BOOST_CHECK_EQUAL(server.GetConnectionsCount(), 1U);
    BOOST_CHECK(server.HasSubscriber(*ep1, "hashblock"));
    BOOST_CHECK(!server.HasSubscriber(*ep1, "rawtx"));
    BOOST_CHECK(!server.HasSubscriber(*ep1, "custom"));

    // Test lock-free topic mask transitions and untracked-topic fallback via SUBSCRIBE / CANCEL.
    {
        std::vector<std::byte> sub_more;
        const auto s_custom{MakeCommand("SUBSCRIBE", BytesOf("custom"))};
        const auto s_rawtx{MakeCommand("SUBSCRIBE", BytesOf("rawtx"))};
        const auto p2{MakeCommand("PING", BytesOf("\x00\x00" "s2"sv))};
        const auto pong2{MakeCommand("PONG", BytesOf("s2"))};
        sub_more.insert(sub_more.end(), s_custom.begin(), s_custom.end());
        sub_more.insert(sub_more.end(), s_rawtx.begin(), s_rawtx.end());
        sub_more.insert(sub_more.end(), p2.begin(), p2.end());
        pipes->recv.PushBytes(sub_more.data(), sub_more.size());
        reply_bytes_seen += pong2.size();
        read_until_size(reply_bytes_seen);
        BOOST_CHECK(server.HasSubscriber(*ep1, "custom"));
        BOOST_CHECK(server.HasSubscriber(*ep1, "rawtx"));

        std::vector<std::byte> cancel_more;
        const auto c_custom{MakeCommand("CANCEL", BytesOf("custom"))};
        const auto c_rawtx{MakeCommand("CANCEL", BytesOf("rawtx"))};
        const auto p3{MakeCommand("PING", BytesOf("\x00\x00" "s3"sv))};
        const auto pong3{MakeCommand("PONG", BytesOf("s3"))};
        cancel_more.insert(cancel_more.end(), c_custom.begin(), c_custom.end());
        cancel_more.insert(cancel_more.end(), c_rawtx.begin(), c_rawtx.end());
        cancel_more.insert(cancel_more.end(), p3.begin(), p3.end());
        pipes->recv.PushBytes(cancel_more.data(), cancel_more.size());
        reply_bytes_seen += pong3.size();
        read_until_size(reply_bytes_seen);
        BOOST_CHECK(!server.HasSubscriber(*ep1, "custom"));
        BOOST_CHECK(!server.HasSubscriber(*ep1, "rawtx"));
        BOOST_CHECK(server.HasSubscriber(*ep1, "hashblock"));
    }

    // Publish an unmatched topic (ignored) and a matched topic.
    const auto raw_body{BytesOf("ignored")};
    server.Publish(*ep1, "rawtx", raw_body, 0, /*hwm=*/1);

    const auto hash_body{BytesOf("0123456789abcdef0123456789abcdef")};
    server.Publish(*ep1, "hashblock", hash_body, 42, /*hwm=*/10);

    const auto expected_msg{zmq::EncodePublishMessage("hashblock", hash_body, 42)};
    read_until_size(reply_bytes_seen + expected_msg->size());
    BOOST_CHECK(std::equal(expected_msg->begin(), expected_msg->end(),
                           received.begin() + reply_bytes_seen));
    reply_bytes_seen += expected_msg->size();

    // Silent client should be disconnected after HANDSHAKE_TIMEOUT.
    {
        FakeSteadyClock clock;
        (void)ConnectClient({});
        int attempts{500};
        while (server.GetConnectionsCount() < 2U && --attempts > 0) {
            std::this_thread::sleep_for(10ms);
        }
        BOOST_REQUIRE_EQUAL(server.GetConnectionsCount(), 2U);

        clock += zmq::HANDSHAKE_TIMEOUT + 1s;
        attempts = 500;
        while (server.GetConnectionsCount() > 1U && --attempts > 0) {
            std::this_thread::sleep_for(10ms);
        }
        BOOST_CHECK_EQUAL(server.GetConnectionsCount(), 1U);
    }

    // Active client honoring persistent PING TTL: refreshed by inbound traffic, cleared by TTL=0, disconnected on expiry.
    {
        FakeSteadyClock clock;
        std::vector<std::byte> c2_bytes{MakeClientGreeting()};
        const auto c2_ready{MakeReady("SUB")};
        c2_bytes.insert(c2_bytes.end(), c2_ready.begin(), c2_ready.end());
        const auto c2_ping1{MakeCommand("PING", BytesOf("\x00\x32" "t1"sv))}; // 50 ds = 5s
        c2_bytes.insert(c2_bytes.end(), c2_ping1.begin(), c2_ping1.end());
        auto pipes2{ConnectClient(c2_bytes)};

        std::vector<std::byte> c2_recv;
        auto read_c2_until = [&](size_t target_size) {
            std::array<std::byte, 4096> buf;
            int attempts{500};
            while (c2_recv.size() < target_size && --attempts > 0) {
                const ssize_t n{pipes2->send.GetBytes(buf.data(), buf.size(), 0)};
                if (n > 0) {
                    c2_recv.insert(c2_recv.end(), buf.begin(), buf.begin() + n);
                } else {
                    std::this_thread::sleep_for(10ms);
                }
            }
            BOOST_REQUIRE_GE(c2_recv.size(), target_size);
        };

        const auto pong1{MakeCommand("PONG", BytesOf("t1"))};
        size_t c2_expected_size{zmq::GREETING_SIZE + 27U + pong1.size()};
        read_c2_until(c2_expected_size);
        BOOST_REQUIRE_EQUAL(server.GetConnectionsCount(), 2U);

        // Helper to sync with the I/O thread via client 1 so DisconnectClients() has run at least once.
        auto sync_io_thread = [&](std::string_view marker) {
            const auto p{MakeCommand("PING", BytesOf(std::string{"\x00\x00", 2} + std::string{marker}))};
            const auto po{MakeCommand("PONG", BytesOf(marker))};
            pipes->recv.PushBytes(p.data(), p.size());
            reply_bytes_seen += po.size();
            read_until_size(reply_bytes_seen);
        };

        // Refresh m_last_recv with SUBSCRIBE at t+3s, then advance to t+6s (past first 5s deadline, within 5s of SUBSCRIBE).
        clock += 3s;
        const auto c2_sub{MakeCommand("SUBSCRIBE", BytesOf("hashtx"))};
        pipes2->recv.PushBytes(c2_sub.data(), c2_sub.size());
        int sub_attempts{500};
        while (!server.HasSubscriber(*ep1, "hashtx") && --sub_attempts > 0) {
            std::this_thread::sleep_for(10ms);
        }
        BOOST_REQUIRE(server.HasSubscriber(*ep1, "hashtx"));
        clock += 3s;
        sync_io_thread("c1a");
        sync_io_thread("c1b");
        BOOST_CHECK_EQUAL(server.GetConnectionsCount(), 2U);

        // Clear heartbeat TTL with PING(0) and confirm client stays connected past 10s.
        const auto c2_ping2{MakeCommand("PING", BytesOf("\x00\x00" "t2"sv))};
        const auto pong2{MakeCommand("PONG", BytesOf("t2"))};
        pipes2->recv.PushBytes(c2_ping2.data(), c2_ping2.size());
        c2_expected_size += pong2.size();
        read_c2_until(c2_expected_size);
        clock += 10s;
        sync_io_thread("c1c");
        sync_io_thread("c1d");
        BOOST_CHECK_EQUAL(server.GetConnectionsCount(), 2U);

        // Arm a 2s PING TTL, wait for its PONG, then advance past expiry.
        const auto c2_ping3{MakeCommand("PING", BytesOf("\x00\x14" "t3"sv))};
        const auto pong3{MakeCommand("PONG", BytesOf("t3"))};
        pipes2->recv.PushBytes(c2_ping3.data(), c2_ping3.size());
        c2_expected_size += pong3.size();
        read_c2_until(c2_expected_size);

        clock += 3s;
        int attempts{500};
        while (server.GetConnectionsCount() > 1U && --attempts > 0) {
            std::this_thread::sleep_for(10ms);
        }
        BOOST_CHECK_EQUAL(server.GetConnectionsCount(), 1U);
    }

    server.Stop();
    BOOST_CHECK_EQUAL(server.GetConnectionsCount(), 0U);
    BOOST_CHECK_EQUAL(server.GetListeningSocketCount(), 0U);

    // Deterministic connection-cap saturation and recovery with a small injected limit.
    {
        zmq::ZmqServer capped_server(/*max_connections=*/2);
        BOOST_REQUIRE(capped_server.Bind("tcp://127.0.0.1:28335"));
        capped_server.Start();

        std::vector<std::byte> handshake{MakeClientGreeting()};
        const auto rdy{MakeReady("SUB")};
        handshake.insert(handshake.end(), rdy.begin(), rdy.end());

        auto c1{ConnectClient(handshake)};
        auto c2{ConnectClient(handshake)};
        int attempts{500};
        while (capped_server.GetConnectionsCount() < 2U && --attempts > 0) {
            std::this_thread::sleep_for(10ms);
        }
        BOOST_REQUIRE_EQUAL(capped_server.GetConnectionsCount(), 2U);

        // Third connection waits while the 2-slot cap is saturated; sync via c2 PING/PONG to ensure
        // the I/O thread ran at least one full loop without accepting c3.
        auto c3{ConnectClient(handshake)};
        const auto cap_ping{MakeCommand("PING", BytesOf("\x00\x00" "cap"sv))};
        const auto cap_pong{MakeCommand("PONG", BytesOf("cap"))};
        c2->recv.PushBytes(cap_ping.data(), cap_ping.size());
        std::vector<std::byte> c2_cap_recv;
        std::array<std::byte, 64> probe_buf{};
        attempts = 500;
        const size_t c2_cap_target{zmq::GREETING_SIZE + 27U + cap_pong.size()};
        while (c2_cap_recv.size() < c2_cap_target && --attempts > 0) {
            const ssize_t n{c2->send.GetBytes(probe_buf.data(), probe_buf.size(), 0)};
            if (n > 0) {
                c2_cap_recv.insert(c2_cap_recv.end(), probe_buf.begin(), probe_buf.begin() + n);
            } else {
                std::this_thread::sleep_for(10ms);
            }
        }
        BOOST_REQUIRE_GE(c2_cap_recv.size(), c2_cap_target);
        BOOST_CHECK_EQUAL(capped_server.GetConnectionsCount(), 2U);
        BOOST_CHECK_LE(c3->send.GetBytes(probe_buf.data(), probe_buf.size(), 0), 0);

        // Disconnect c1 via a protocol error; c3 should then be accepted and receive a greeting.
        const std::vector<std::byte> bad_frame{MakeFrame(0x08, BytesOf("x"))};
        c1->recv.PushBytes(bad_frame.data(), bad_frame.size());

        std::vector<std::byte> c3_recv;
        attempts = 500;
        while (c3_recv.size() < zmq::GREETING_SIZE && --attempts > 0) {
            const ssize_t n{c3->send.GetBytes(probe_buf.data(), probe_buf.size(), 0)};
            if (n > 0) {
                c3_recv.insert(c3_recv.end(), probe_buf.begin(), probe_buf.begin() + n);
            } else {
                std::this_thread::sleep_for(10ms);
            }
        }
        BOOST_REQUIRE_GE(c3_recv.size(), zmq::GREETING_SIZE);
        BOOST_CHECK_EQUAL(capped_server.GetConnectionsCount(), 2U);

        capped_server.Stop();
    }
}

#ifdef HAVE_SOCKADDR_UN
BOOST_FIXTURE_TEST_CASE(zmq_unix_live_socket_tests, BasicTestingSetup)
{
    ShortUnixSocketDir unix_dir{m_path_root, "/zmq_live.sock"};
    BOOST_REQUIRE(!unix_dir.dir.empty());
    const fs::path sock_path{unix_dir.dir / "zmq_live.sock"};
    const std::string sock_str{fs::PathToString(sock_path)};
    BOOST_REQUIRE_LT(sock_str.size(), sizeof(sockaddr_un::sun_path));

    const std::string endpoint{"ipc://" + sock_str};
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_str.data(), sock_str.size());
    addr.sun_path[sock_str.size()] = '\0';

    // Binding over a live listener fails without unlinking its socket file.
    {
        zmq::ZmqServer server1;
        BOOST_REQUIRE(server1.Bind(endpoint));
        server1.Start();

        zmq::ZmqServer server2;
        BOOST_CHECK(!server2.Bind(endpoint));

        std::error_code ec;
        BOOST_CHECK(fs::symlink_status(sock_path, ec).type() == fs::file_type::socket);

        std::unique_ptr<Sock> probe{CreateSock(AF_UNIX, SOCK_STREAM, 0)};
        BOOST_REQUIRE(probe);
        if (probe->Connect(reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            const int err{WSAGetLastError()};
            BOOST_CHECK(err == WSAEINPROGRESS || err == WSAEAGAIN || err == WSAEWOULDBLOCK);
        }

        server1.Stop();
        BOOST_CHECK(!fs::exists(sock_path));
    }

    // Binding over a stale leftover socket file probes, unlinks, and succeeds.
    {
        std::unique_ptr<Sock> stale{CreateSock(AF_UNIX, SOCK_STREAM, 0)};
        BOOST_REQUIRE(stale);
        BOOST_REQUIRE_EQUAL(stale->Bind(reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
        BOOST_REQUIRE_EQUAL(stale->Listen(1), 0);
        stale.reset(); // closes descriptor without unlinking sock_path

        std::error_code ec;
        BOOST_REQUIRE(fs::symlink_status(sock_path, ec).type() == fs::file_type::socket);

        zmq::ZmqServer server3;
        BOOST_REQUIRE(server3.Bind(endpoint));
        server3.Stop();
        BOOST_CHECK(!fs::exists(sock_path));
    }

    // Stop() must not unlink a UNIX socket path whose inode was replaced by another listener.
    {
        zmq::ZmqServer server_old;
        BOOST_REQUIRE(server_old.Bind(endpoint));

        std::error_code ec;
        BOOST_REQUIRE(fs::remove(sock_path, ec));

        std::unique_ptr<Sock> replacement{CreateSock(AF_UNIX, SOCK_STREAM, 0)};
        BOOST_REQUIRE(replacement);
        BOOST_REQUIRE_EQUAL(replacement->Bind(reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
        BOOST_REQUIRE_EQUAL(replacement->Listen(1), 0);

        server_old.Stop();
        BOOST_CHECK(fs::symlink_status(sock_path, ec).type() == fs::file_type::socket);

        replacement.reset();
        fs::remove(sock_path, ec);
    }
}
#endif

BOOST_AUTO_TEST_SUITE_END()
