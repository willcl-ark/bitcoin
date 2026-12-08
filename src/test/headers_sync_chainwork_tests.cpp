// Copyright (c) 2022-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <chain.h>
#include <chainparams.h>
#include <consensus/params.h>
#include <headerssync.h>
#include <net_processing.h>
#include <pow.h>
#include <test/util/common.h>
#include <test/util/setup_common.h>
#include <test/util/time.h>
#include <validation.h>

#include <cstddef>
#include <vector>

#include <boost/test/unit_test.hpp>

using State = HeadersSyncState::State;

// Standard set of checks common to all scenarios. Macro keeps failure lines at the call-site.
#define CHECK_RESULT(result_expression, hss, exp_state, exp_success, exp_request_more,                   \
                     exp_headers_size, exp_pow_validated_prev, exp_locator_hash)                         \
    do {                                                                                                 \
        const auto result{result_expression};                                                            \
        BOOST_REQUIRE_EQUAL(hss.GetState(), exp_state);                                                  \
        BOOST_CHECK_EQUAL(result.success, exp_success);                                                  \
        BOOST_CHECK_EQUAL(result.request_more, exp_request_more);                                        \
        BOOST_CHECK_EQUAL(result.pow_validated_headers.size(), exp_headers_size);                        \
        const std::optional<uint256> pow_validated_prev_opt{exp_pow_validated_prev};                     \
        if (pow_validated_prev_opt) {                                                                    \
            BOOST_CHECK_EQUAL(result.pow_validated_headers.at(0).hashPrevBlock, pow_validated_prev_opt); \
        } else {                                                                                         \
            BOOST_CHECK_EQUAL(exp_headers_size, 0);                                                      \
        }                                                                                                \
        const std::optional<uint256> locator_hash_opt{exp_locator_hash};                                 \
        if (locator_hash_opt) {                                                                          \
            BOOST_CHECK_EQUAL(hss.NextHeadersRequestLocator().vHave.at(0), locator_hash_opt);            \
        } else {                                                                                         \
            BOOST_CHECK_EQUAL(exp_state, State::FINAL);                                                  \
        }                                                                                                \
    } while (false)

constexpr size_t TARGET_BLOCKS{15'000};
constexpr arith_uint256 CHAIN_WORK{TARGET_BLOCKS * 2};

// Subtract MAX_HEADERS_RESULTS (2000 headers/message) + an arbitrary smaller
// value (123) so our redownload buffer is well below the number of blocks
// required to reach the CHAIN_WORK threshold, to behave similarly to mainnet.
constexpr size_t REDOWNLOAD_BUFFER_SIZE{TARGET_BLOCKS - (MAX_HEADERS_RESULTS + 123)};
constexpr size_t COMMITMENT_PERIOD{600}; // Somewhat close to mainnet.

struct HeadersGeneratorSetup : public RegTestingSetup {
    const CBlock& genesis{Params().GenesisBlock()};
    CBlockIndex& chain_start{WITH_LOCK(::cs_main, return *Assert(m_node.chainman->m_blockman.LookupBlockIndex(genesis.GetHash())))};

    // Generate headers for two different chains (using differing merkle roots
    // to ensure the headers are different).
    const std::vector<CBlockHeader>& FirstChain()
    {
        // Block header hash target is half of max uint256 (2**256 / 2), expressible
        // roughly as the coefficient 0x7fffff with the exponent 0x20 (32 bytes).
        // This implies around every 2nd hash attempt should succeed, which
        // is why CHAIN_WORK == TARGET_BLOCKS * 2.
        assert(genesis.nBits == 0x207fffff);

        // Subtract 1 since the genesis block also contributes work so we reach
        // the CHAIN_WORK target.
        static const auto first_chain{GenerateHeaders(/*count=*/TARGET_BLOCKS - 1, genesis.GetHash(),
                genesis.nVersion, genesis.nTime, /*merkle_root=*/uint256::ZERO, genesis.nBits)};
        return first_chain;
    }
    const std::vector<CBlockHeader>& SecondChain()
    {
        // Subtract 2 to keep total work below the target.
        static const auto second_chain{GenerateHeaders(/*count=*/TARGET_BLOCKS - 2, genesis.GetHash(),
                genesis.nVersion, genesis.nTime, /*merkle_root=*/uint256::ONE, genesis.nBits)};
        return second_chain;
    }

    HeadersSyncState CreateState()
    {
        return {/*id=*/0,
                Params().GetConsensus(),
                HeadersSyncParams{
                    .commitment_period = COMMITMENT_PERIOD,
                    .redownload_buffer_size = REDOWNLOAD_BUFFER_SIZE,
                },
                chain_start,
                /*minimum_required_work=*/CHAIN_WORK};
    }

private:
    /** Search for a nonce to meet (regtest) proof of work */
    void FindProofOfWork(CBlockHeader& starting_header);
    /**
     * Generate headers in a chain that build off a given starting hash, using
     * the given nVersion, advancing time by 1 second from the starting
     * prev_time, and with a fixed merkle root hash.
     */
    std::vector<CBlockHeader> GenerateHeaders(size_t count,
            uint256 prev_hash, int32_t nVersion, uint32_t prev_time,
            const uint256& merkle_root, uint32_t nBits);
};

void HeadersGeneratorSetup::FindProofOfWork(CBlockHeader& starting_header)
{
    while (!CheckProofOfWork(starting_header.GetHash(), starting_header.nBits, Params().GetConsensus())) {
        ++starting_header.nNonce;
    }
}

std::vector<CBlockHeader> HeadersGeneratorSetup::GenerateHeaders(
        const size_t count, uint256 prev_hash, const int32_t nVersion,
        uint32_t prev_time, const uint256& merkle_root, const uint32_t nBits)
{
    std::vector<CBlockHeader> headers(count);
    for (auto& next_header : headers) {
        next_header.nVersion = nVersion;
        next_header.hashPrevBlock = prev_hash;
        next_header.hashMerkleRoot = merkle_root;
        next_header.nTime = ++prev_time;
        next_header.nBits = nBits;

        FindProofOfWork(next_header);
        prev_hash = next_header.GetHash();
    }
    return headers;
}

// In this test, we construct two sets of headers from genesis, one with
// sufficient proof of work and one without.
// 1. We deliver the first set of headers and verify that the headers sync state
//    updates to the REDOWNLOAD phase successfully.
//    Then we deliver the second set of headers and verify that they fail
//    processing (presumably due to commitments not matching).
// 2. Verify that repeating with the first set of headers in both phases is
//    successful.
// 3. Repeat the second set of headers in both phases to demonstrate behavior
//    when the chain a peer provides has too little work.
BOOST_FIXTURE_TEST_SUITE(headers_sync_chainwork_tests, HeadersGeneratorSetup)

BOOST_AUTO_TEST_CASE(sneaky_redownload)
{
    const auto& first_chain{FirstChain()};
    const auto& second_chain{SecondChain()};

    // Feed the first chain to HeadersSyncState, by delivering 1 header
    // initially and then the rest.
    HeadersSyncState hss{CreateState()};

    // Just feed one header and check state.
    // Pretend the message is still "full", so we don't abort.
    CHECK_RESULT(hss.ProcessNextHeaders({{first_chain.front()}}, /*full_headers_message=*/true),
        hss, /*exp_state=*/State::PRESYNC,
        /*exp_success=*/true, /*exp_request_more=*/true,
        /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
        /*exp_locator_hash=*/first_chain.front().GetHash());

    // This chain should look valid, and we should have met the proof-of-work
    // requirement during PRESYNC and transitioned to REDOWNLOAD.
    CHECK_RESULT(hss.ProcessNextHeaders(std::span{first_chain}.subspan(1), true),
        hss, /*exp_state=*/State::REDOWNLOAD,
        /*exp_success=*/true, /*exp_request_more=*/true,
        /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
        /*exp_locator_hash=*/genesis.GetHash());

    // Below is the number of commitment bits that must randomly match between
    // the two chains for this test to spuriously fail. 1 / 2^25 =
    // 1 in 33'554'432 (somewhat less due to HeadersSyncState::m_commit_offset).
    static_assert(TARGET_BLOCKS / COMMITMENT_PERIOD == 25);

    // Try to sneakily feed back the second chain during REDOWNLOAD.
    CHECK_RESULT(hss.ProcessNextHeaders(second_chain, true),
        hss, /*exp_state=*/State::FINAL,
        /*exp_success=*/false, // Foiled! We detected mismatching headers.
        /*exp_request_more=*/false,
        /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
        /*exp_locator_hash=*/std::nullopt);
}

BOOST_AUTO_TEST_CASE(happy_path)
{
    const auto& first_chain{FirstChain()};

    // Headers message that moves us to the next state doesn't need to be full.
    for (const bool full_headers_message : {false, true}) {
        // This time we feed the first chain twice.
        HeadersSyncState hss{CreateState()};

        // Sufficient work transitions us from PRESYNC to REDOWNLOAD:
        const auto genesis_hash{genesis.GetHash()};
        CHECK_RESULT(hss.ProcessNextHeaders(first_chain, full_headers_message),
            hss, /*exp_state=*/State::REDOWNLOAD,
            /*exp_success=*/true, /*exp_request_more=*/true,
            /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
            /*exp_locator_hash=*/genesis_hash);

        // Process only so that the internal threshold isn't exceeded, meaning
        // validated headers shouldn't be returned yet:
        CHECK_RESULT(hss.ProcessNextHeaders({first_chain.begin(), REDOWNLOAD_BUFFER_SIZE}, true),
            hss, /*exp_state=*/State::REDOWNLOAD,
            /*exp_success=*/true, /*exp_request_more=*/true,
            /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
            /*exp_locator_hash=*/first_chain[REDOWNLOAD_BUFFER_SIZE - 1].GetHash());

        // We start receiving headers for permanent storage before completing:
        CHECK_RESULT(hss.ProcessNextHeaders({{first_chain[REDOWNLOAD_BUFFER_SIZE]}}, true),
            hss, /*exp_state=*/State::REDOWNLOAD,
            /*exp_success=*/true, /*exp_request_more=*/true,
            /*exp_headers_size=*/1, /*exp_pow_validated_prev=*/genesis_hash,
            /*exp_locator_hash=*/first_chain[REDOWNLOAD_BUFFER_SIZE].GetHash());

        // Feed in remaining headers, meeting the work threshold again and
        // completing the REDOWNLOAD phase:
        CHECK_RESULT(hss.ProcessNextHeaders({first_chain.begin() + REDOWNLOAD_BUFFER_SIZE + 1, first_chain.end()}, full_headers_message),
            hss, /*exp_state=*/State::FINAL,
            /*exp_success=*/true, /*exp_request_more=*/false,
            // All headers except the one already returned above:
            /*exp_headers_size=*/first_chain.size() - 1, /*exp_pow_validated_prev=*/first_chain.front().GetHash(),
            /*exp_locator_hash=*/std::nullopt);
    }
}

BOOST_AUTO_TEST_CASE(too_little_work)
{
    const auto& second_chain{SecondChain()};

    // Verify that just trying to process the second chain would not succeed
    // (too little work).
    HeadersSyncState hss{CreateState()};
    BOOST_REQUIRE_EQUAL(hss.GetState(), State::PRESYNC);

    // Pretend just the first message is "full", so we don't abort.
    CHECK_RESULT(hss.ProcessNextHeaders({{second_chain.front()}}, true),
        hss, /*exp_state=*/State::PRESYNC,
        /*exp_success=*/true, /*exp_request_more=*/true,
        /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
        /*exp_locator_hash=*/second_chain.front().GetHash());

    // Tell the sync logic that the headers message was not full, implying no
    // more headers can be requested. For a low-work-chain, this should cause
    // the sync to end with no headers for acceptance.
    CHECK_RESULT(hss.ProcessNextHeaders(std::span{second_chain}.subspan(1), false),
        hss, /*exp_state=*/State::FINAL,
        // Nevertheless, no validation errors should have been detected with the
        // chain:
        /*exp_success=*/true,
        /*exp_request_more=*/false,
        /*exp_headers_size=*/0, /*exp_pow_validated_prev=*/std::nullopt,
        /*exp_locator_hash=*/std::nullopt);
}

BOOST_AUTO_TEST_CASE(system_clock_lagging_behind_chain_start)
{
    FakeNodeClock clock{(chain_start.GetBlockTime() - MAX_FUTURE_BLOCK_TIME) * 1s};
    BOOST_CHECK_NO_THROW(CreateState());

    clock -= 1s;
    BOOST_CHECK_THROW(CreateState(), HeadersSyncState::SystemClockError);
}

BOOST_AUTO_TEST_CASE(presync_anchors_and_parallel_redownload)
{
    const auto& chain{FirstChain()};
    HeadersSyncState hss{CreateState()};
    BOOST_REQUIRE_EQUAL(hss.GetState(), State::PRESYNC);

    for (size_t offset = 0; offset < chain.size(); offset += MAX_HEADERS_RESULTS) {
        const size_t len{std::min<size_t>(MAX_HEADERS_RESULTS, chain.size() - offset)};
        auto res{hss.ProcessNextHeaders(std::span{chain}.subspan(offset, len), len == MAX_HEADERS_RESULTS)};
        BOOST_REQUIRE(res.success);
    }
    BOOST_REQUIRE_EQUAL(hss.GetState(), State::REDOWNLOAD);

    const auto& anchors{hss.GetPresyncAnchors()};
    BOOST_REQUIRE_EQUAL(hss.GetAnchorStride(), HeadersSyncState::INITIAL_ANCHOR_STRIDE);
    // Anchors: genesis (0), 2000, 4000, ..., 14000, and final target (14999).
    BOOST_REQUIRE_EQUAL(anchors.size(), 9U);
    BOOST_CHECK_EQUAL(anchors.front().height, 0);
    BOOST_CHECK_EQUAL(anchors.front().hash, genesis.GetHash());
    BOOST_CHECK_EQUAL(anchors.back().height, static_cast<int64_t>(chain.size()));
    BOOST_CHECK_EQUAL(anchors.back().hash, chain.back().GetHash());

    const auto& consensus{Params().GetConsensus()};
    // Valid anchored segment verifies cleanly.
    BOOST_CHECK(HeadersSyncState::VerifyAnchoredSegment(
        std::span{chain}.subspan(0, 2000), anchors[0], anchors[1], consensus));
    // Truncated segment fails.
    BOOST_CHECK(!HeadersSyncState::VerifyAnchoredSegment(
        std::span{chain}.subspan(0, 1999), anchors[0], anchors[1], consensus));
    // Tampered header fails.
    std::vector<CBlockHeader> tampered(chain.begin(), chain.begin() + 2000);
    tampered[1000].nNonce ^= 1;
    BOOST_CHECK(!HeadersSyncState::VerifyAnchoredSegment(tampered, anchors[0], anchors[1], consensus));

    // Drive ParallelHeadersRedownload across multiple peers with out-of-order completion,
    // corrupted submission rejection, fork-peer failover, timeout reclamation, and disconnect.
    SteadyClock::time_point now{1000s};
    ParallelHeadersRedownload par{anchors, consensus, /*trigger_peer=*/2, now};
    BOOST_REQUIRE_EQUAL(par.NumSegments(), 8U);
    BOOST_CHECK(!par.Complete());

    auto seg0{par.AssignSegment(/*peer_id=*/1, now)};
    auto seg1{par.AssignSegment(/*peer_id=*/2, now)};
    auto seg2{par.AssignSegment(/*peer_id=*/3, now)};
    BOOST_REQUIRE(seg0 && seg1 && seg2);
    BOOST_CHECK_EQUAL(seg0->index, 0U);
    BOOST_CHECK_EQUAL(seg1->index, 1U);
    BOOST_CHECK_EQUAL(seg2->index, 2U);
    // Same peer cannot hold two segments concurrently.
    BOOST_CHECK(!par.AssignSegment(/*peer_id=*/1, now));

    // Peer 2 delivers segment 1 BEFORE peer 1 delivers segment 0: verified & buffered, not released yet.
    auto r1{par.SubmitHeaders(2, std::span{chain}.subspan(2000, 2000), now)};
    BOOST_CHECK(r1.matched);
    BOOST_CHECK(r1.valid);
    BOOST_CHECK(r1.ready_headers.empty());
    BOOST_CHECK(!r1.complete);

    // Peer 1 sends tampered segment 0: matched, rejected, returned to PENDING, and peer 1 excluded.
    auto r0_bad{par.SubmitHeaders(1, tampered, now)};
    BOOST_CHECK(r0_bad.matched);
    BOOST_CHECK(!r0_bad.valid);
    BOOST_CHECK(r0_bad.released);
    BOOST_CHECK(r0_bad.ready_headers.empty());
    BOOST_CHECK(!par.AssignSegment(/*peer_id=*/1, now));

    // Peer 2 picks up segment 0 and delivers valid headers -> coalesces segments 0 and 1!
    auto seg0_retry{par.AssignSegment(2, now)};
    BOOST_REQUIRE(seg0_retry);
    BOOST_CHECK_EQUAL(seg0_retry->index, 0U);
    auto r0_ok{par.SubmitHeaders(2, std::span{chain}.subspan(0, 2000), now)};
    BOOST_CHECK(r0_ok.matched);
    BOOST_CHECK(r0_ok.valid);
    BOOST_REQUIRE_EQUAL(r0_ok.ready_headers.size(), 4000U);
    BOOST_CHECK_EQUAL(r0_ok.ready_headers.front().GetHash(), chain[0].GetHash());
    BOOST_CHECK_EQUAL(r0_ok.ready_headers.back().GetHash(), chain[3999].GetHash());

    // Peer 3 replies to segment 2 with headers from another fork (genesis fallback):
    // segment is immediately released back to PENDING and peer 3 is excluded.
    auto r2_fork{par.SubmitHeaders(3, std::span{chain}.subspan(0, 2000), now)};
    BOOST_CHECK(!r2_fork.matched);
    BOOST_CHECK(r2_fork.released);
    BOOST_CHECK(!par.AssignSegment(/*peer_id=*/3, now));

    // Peer 4 picks up segment 2, then returns empty headers -> excluded and released.
    auto seg2_reassigned{par.AssignSegment(4, now)};
    BOOST_REQUIRE(seg2_reassigned);
    BOOST_CHECK_EQUAL(seg2_reassigned->index, 2U);
    BOOST_CHECK(par.ReleasePeer(4, /*exclude_peer=*/true));
    BOOST_CHECK(!par.AssignSegment(/*peer_id=*/4, now));

    // Peer 6 picks up segment 2, then stalls past SEGMENT_TIMEOUT -> reclaimed for peer 5.
    auto seg2_stalled{par.AssignSegment(6, now)};
    BOOST_REQUIRE(seg2_stalled);
    BOOST_CHECK_EQUAL(seg2_stalled->index, 2U);
    now += ParallelHeadersRedownload::SEGMENT_TIMEOUT;
    auto seg2_timeout{par.AssignSegment(5, now)};
    BOOST_REQUIRE(seg2_timeout);
    BOOST_CHECK_EQUAL(seg2_timeout->index, 2U);

    // Finish all remaining segments (2..7) and verify every header arrives in exact chain order.
    size_t accepted_count{r0_ok.ready_headers.size()};
    auto r2{par.SubmitHeaders(5, std::span{chain}.subspan(4000, 2000), now)};
    BOOST_REQUIRE(r2.matched && r2.valid);
    accepted_count += r2.ready_headers.size();

    for (size_t idx = 3; idx < par.NumSegments(); ++idx) {
        auto seg{par.AssignSegment(10 + static_cast<NodeId>(idx), now)};
        BOOST_REQUIRE(seg);
        BOOST_CHECK_EQUAL(seg->index, idx);
        const size_t start_off{static_cast<size_t>(seg->start.height)};
        const size_t seg_len{static_cast<size_t>(seg->end.height - seg->start.height)};
        auto res{par.SubmitHeaders(10 + static_cast<NodeId>(idx), std::span{chain}.subspan(start_off, seg_len), now)};
        BOOST_REQUIRE(res.matched && res.valid);
        accepted_count += res.ready_headers.size();
        BOOST_CHECK_EQUAL(res.complete, idx + 1 == par.NumSegments());
    }
    BOOST_CHECK(par.Complete());
    BOOST_CHECK_EQUAL(accepted_count, chain.size());
}

BOOST_AUTO_TEST_SUITE_END()
