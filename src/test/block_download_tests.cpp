// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/block_download.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <queue>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using node::BlockDownloadConfig;
using node::BlockDownloadScheduler;
using node::PeerId;

BOOST_AUTO_TEST_SUITE(block_download_tests)

BOOST_AUTO_TEST_CASE(config_for_node)
{
    const auto pruned = BlockDownloadConfig::ForNode(512_MiB, /*pruned=*/true);
    BOOST_CHECK_EQUAL(pruned.window_blocks, 1024);
    BOOST_CHECK_EQUAL(pruned.max_ahead_bytes, 0U);
    BOOST_CHECK_EQUAL(pruned.max_global_inflight_bytes, 512_MiB);
    BOOST_CHECK_EQUAL(pruned.max_peer_inflight_bytes, 64_MiB);

    const auto low_ram = BlockDownloadConfig::ForNode(32_MiB, /*pruned=*/false);
    BOOST_CHECK_EQUAL(low_ram.window_blocks, 1024);
    BOOST_CHECK_EQUAL(low_ram.max_global_inflight_bytes, 32_MiB);
    BOOST_CHECK_EQUAL(low_ram.max_peer_inflight_bytes, 32_MiB);

    const auto def_node = BlockDownloadConfig::ForNode(128_MiB, /*pruned=*/false);
    BOOST_CHECK_EQUAL(def_node.window_blocks, 1024);
    BOOST_CHECK_EQUAL(def_node.max_ahead_bytes, 256_MiB);
    BOOST_CHECK_EQUAL(def_node.max_global_inflight_bytes, 128_MiB);
    BOOST_CHECK_EQUAL(def_node.max_peer_inflight_bytes, 64_MiB);

    const auto mid_node = BlockDownloadConfig::ForNode(256_MiB, /*pruned=*/false);
    BOOST_CHECK_EQUAL(mid_node.window_blocks, 2048);
    BOOST_CHECK_EQUAL(mid_node.max_ahead_bytes, 512_MiB);

    const auto high_node = BlockDownloadConfig::ForNode(1024_MiB, /*pruned=*/false);
    BOOST_CHECK_EQUAL(high_node.window_blocks, 4096);
    BOOST_CHECK_EQUAL(high_node.max_ahead_bytes, 2048_MiB);
    BOOST_CHECK_EQUAL(high_node.max_global_inflight_bytes, 512_MiB);
}

BOOST_AUTO_TEST_CASE(ramp_up_and_slow_down)
{
    BlockDownloadScheduler sched{BlockDownloadConfig::ForNode(128_MiB, /*pruned=*/false)};
    sched.AddPeer(1);
    sched.UpdatePeerRtt(1, 20ms);
    sched.UpdatePeerChain(1, 500);

    std::chrono::microseconds now{100s};
    // Unknown peer starts with a 1-block probe.
    auto sel = sched.SelectBlocksForPeer(1, 500, 128, now);
    BOOST_REQUIRE_EQUAL(sel.heights.size(), 1U);
    BOOST_CHECK_EQUAL(sel.heights[0], 1);

    // Peer taking 4s per block stays at 1 block at a time.
    for (int i = 0; i < 3; ++i) {
        now += 4s;
        sched.OnBlockReceived(1, sel.heights[0], 500, now, /*stored=*/true);
        sched.AdvanceTip(sel.heights[0], 500, now);
        sel = sched.SelectBlocksForPeer(1, 500, 128, now);
        BOOST_REQUIRE_EQUAL(sel.heights.size(), 1U);
    }

    // Peer switches to instant delivery: budget grows smoothly and monotonically past 16.
    std::vector<size_t> counts;
    while (counts.empty() || counts.back() < 16) {
        for (int h : sel.heights) {
            sched.OnBlockReceived(1, h, 500, now, /*stored=*/true);
            sched.AdvanceTip(h, 500, now);
        }
        sel = sched.SelectBlocksForPeer(1, 500, 128, now);
        counts.push_back(sel.heights.size());
        BOOST_REQUIRE_LT(counts.size(), 20U);
    }
    BOOST_CHECK_EQUAL(counts.front(), 1U);
    for (size_t i = 1; i < counts.size(); ++i) {
        BOOST_CHECK_LE(counts[i - 1], counts[i]);
    }

    // Peer slows down to 4s per block again: budget drops back to 1.
    for (int h : sel.heights) {
        now += 4s;
        sched.OnBlockReceived(1, h, 500, now, /*stored=*/true);
        sched.AdvanceTip(h, 500, now);
    }
    sel = sched.SelectBlocksForPeer(1, 500, 128, now);
    BOOST_CHECK_EQUAL(sel.heights.size(), 1U);
}

BOOST_AUTO_TEST_CASE(byte_budget_caps_large_blocks)
{
    BlockDownloadConfig cfg = BlockDownloadConfig::ForNode(128_MiB, /*pruned=*/false);
    cfg.max_peer_inflight_bytes = 16_MiB;
    cfg.max_peer_inflight_blocks = 128;
    BlockDownloadScheduler sched{cfg};

    sched.AddPeer(1);
    sched.UpdatePeerRtt(1, 10ms);
    sched.UpdatePeerChain(1, 500);

    std::chrono::microseconds now{10s};
    // Prime with 2 MiB blocks delivered at 20 ms each (100 MB/s).
    for (int h = 1; h <= 8; ++h) {
        auto sel = sched.SelectBlocksForPeer(1, 500, 1, now);
        BOOST_REQUIRE_EQUAL(sel.heights.size(), 1U);
        now += 20ms;
        sched.OnBlockReceived(1, sel.heights[0], 2_MiB, now, /*stored=*/true);
        sched.AdvanceTip(sel.heights[0], 2_MiB, now);
    }

    // With 16 MiB peer byte budget and ~2 MiB blocks, peer gets ~8 blocks, not 128.
    auto sel = sched.SelectBlocksForPeer(1, 500, 128, now);
    BOOST_CHECK_GE(sel.heights.size(), 6U);
    BOOST_CHECK_LE(sel.heights.size(), 10U);
}

BOOST_AUTO_TEST_CASE(eta_critical_path_placement_and_slow_peer_protection)
{
    BlockDownloadConfig cfg = BlockDownloadConfig::ForNode(256_MiB, /*pruned=*/false);
    cfg.enable_hedging = false;
    BlockDownloadScheduler sched{cfg};

    // Fast peers 1 and 2 (20 MB/s each, 20 ms RTT), medium peer 3 (2 MB/s, 100 ms RTT),
    // glacial permanent peer 4 (40 KB/s, 300 ms RTT).
    std::chrono::microseconds now{100s};
    for (PeerId id : {1, 2, 3, 4}) {
        sched.AddPeer(id, /*is_temp_ibd_helper=*/false, now);
        sched.UpdatePeerChain(id, 5000);
    }
    sched.UpdatePeerRtt(1, 20ms);
    sched.UpdatePeerRtt(2, 20ms);
    sched.UpdatePeerRtt(3, 100ms);
    sched.UpdatePeerRtt(4, 300ms);

    // Seed each peer with 2 MiB block deliveries matching their link speed.
    auto seed_peer = [&](PeerId id, int start_h, std::chrono::microseconds block_time) {
        for (int i = 0; i < 4; ++i) {
            sched.RecordBlockRequested(id, start_h + i, now, 2_MiB);
            now += block_time;
            sched.OnBlockReceived(id, start_h + i, 2_MiB, now, /*stored=*/true);
        }
    };
    seed_peer(1, 1, 100ms);  // 20 MB/s
    seed_peer(2, 5, 100ms);  // 20 MB/s
    seed_peer(3, 9, 1s);     // 2 MB/s
    seed_peer(4, 13, 50s);   // 40 KB/s
    sched.AdvanceTip(16, 16 * 2_MiB, now);

    // Medium peer (ETA ~1.1s vs aggregate drain 42 MB/s -> ~21 blocks/s) must be placed off
    // the immediate frontier (height > tip + 15) where T_need >= ETA.
    auto sel_med = sched.SelectBlocksForPeer(3, 5000, 16, now);
    BOOST_REQUIRE(!sel_med.heights.empty());
    BOOST_CHECK_GT(sel_med.heights.front(), 16 + 15);

    // Glacial permanent peer (ETA ~50s > entire 512 MiB window drain ~12s) gets 0 blocks right after
    // its last delivery and must NOT falsely trigger a staller verdict on unassigned heights.
    auto sel_glacial = sched.SelectBlocksForPeer(4, 5000, 16, now);
    BOOST_CHECK(sel_glacial.heights.empty());
    BOOST_CHECK_EQUAL(sel_glacial.staller, -1);

    // After tail_probe_interval (30s) of idleness, glacial peer gets a single safe tail probe near
    // the far end of the window to detect link recovery.
    now += 31s;
    auto sel_probe = sched.SelectBlocksForPeer(4, 5000, 16, now);
    BOOST_REQUIRE_EQUAL(sel_probe.heights.size(), 1U);
    BOOST_CHECK_GT(sel_probe.heights.front(), 16 + 100);

    // A newly connected unknown peer mid-IBD gets its 1-block probe safely away from tip + 1.
    sched.AddPeer(5, /*is_temp_ibd_helper=*/false, now);
    sched.UpdatePeerChain(5, 5000);
    auto sel_new = sched.SelectBlocksForPeer(5, 5000, 16, now);
    BOOST_REQUIRE_EQUAL(sel_new.heights.size(), 1U);
    BOOST_CHECK_GT(sel_new.heights.front(), 16 + 20);
}

BOOST_AUTO_TEST_CASE(speculative_hedging_and_duplicate_budget)
{
    BlockDownloadConfig cfg = BlockDownloadConfig::ForNode(128_MiB, /*pruned=*/false);
    cfg.hedge_min_elapsed = 4s;
    cfg.hedge_eta_ratio = 2.0;
    cfg.hedge_burst_bytes = 2_MiB;
    cfg.hedge_max_dup_fraction = 0.05;
    BlockDownloadScheduler sched{cfg};

    std::chrono::microseconds now{100s};
    sched.AddPeer(1);
    sched.AddPeer(2);
    sched.UpdatePeerRtt(1, 20ms);
    sched.UpdatePeerRtt(2, 20ms);
    sched.UpdatePeerChain(1, 500);
    sched.UpdatePeerChain(2, 500);

    // Prime peer 2 as fast (20 MB/s on 1 MiB blocks -> 50 ms/block).
    for (int h = 1; h <= 4; ++h) {
        sched.RecordBlockRequested(2, h, now, 1_MiB);
        now += 50ms;
        sched.OnBlockReceived(2, h, 1_MiB, now, /*stored=*/true);
        sched.AdvanceTip(h, 1_MiB, now);
    }

    // Peer 1 holds frontier block 5 and goes silent.
    sched.RecordBlockRequested(1, 5, now, 1_MiB);

    // Immediately (elapsed == 0): must NOT hedge.
    auto sel0 = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_CHECK(sel0.hedged_heights.empty());
    BOOST_REQUIRE_EQUAL(sel0.heights.size(), 1U);
    BOOST_CHECK_EQUAL(sel0.heights[0], 6);
    sched.OnBlockReceived(2, 6, 1_MiB, now + 50ms, /*stored=*/true);

    // At elapsed = 3s (< hedge_min_elapsed = 4s): still must NOT hedge.
    now += 3s;
    auto sel3 = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_CHECK(sel3.hedged_heights.empty());
    BOOST_REQUIRE_EQUAL(sel3.heights.size(), 1U);
    sched.OnBlockReceived(2, sel3.heights[0], 1_MiB, now + 50ms, /*stored=*/true);

    // If owner is already marked stalling, must NOT hedge (stalling disconnect handles it).
    now += 2s; // elapsed = 5s >= 4s
    sched.SetPeerStalling(1, true);
    auto sel_stall = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_CHECK(sel_stall.hedged_heights.empty());
    sched.SetPeerStalling(1, false);

    // With owner not stalling and elapsed >= 4s, fast peer 2 hedges block 5.
    auto sel_hedge = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_REQUIRE_EQUAL(sel_hedge.hedged_heights.size(), 1U);
    BOOST_CHECK_EQUAL(sel_hedge.hedged_heights[0], 5);
    BOOST_CHECK_GT(sched.TotalHedgedBytes(), 0U);

    // Fast peer 2 delivers block 5: both owners are cleared cleanly and global in-flight drops to 0.
    sched.OnBlockReceived(2, 5, 1_MiB, now + 50ms, /*stored=*/true);
    for (int h : sel_stall.heights) sched.OnBlockRequestCancelled(2, h);
    sched.AdvanceTip(9, 5 * 1_MiB, now + 50ms);
    BOOST_CHECK_EQUAL(sched.GlobalInFlightBytes(), 0U);

    // Exhaust the burst budget on frontier heights 10 and 11, and verify hedging stops once exhausted.
    sched.RecordBlockRequested(1, 10, now, 1_MiB);
    sched.RecordBlockRequested(1, 11, now, 1_MiB);
    now += 5s;
    auto sel_b1 = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_CHECK_EQUAL(sel_b1.hedged_heights.size(), 1U); // uses 2nd MiB of 2 MiB burst
    auto sel_b2 = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_CHECK(sel_b2.hedged_heights.empty()); // budget exhausted
}

BOOST_AUTO_TEST_CASE(staller_detection_and_ring_wrap)
{
    BlockDownloadConfig cfg = BlockDownloadConfig::ForNode(128_MiB, /*pruned=*/false);
    cfg.window_blocks = 64;
    cfg.enable_hedging = false;
    BlockDownloadScheduler sched{cfg};

    std::chrono::microseconds now{10s};
    sched.AddPeer(1);
    sched.AddPeer(2);
    sched.UpdatePeerChain(1, 500);
    sched.UpdatePeerChain(2, 500);

    // Peer 1 holds block 1; blocks 2..64 are stored.
    sched.RecordBlockRequested(1, 1, now, 1000);
    for (int h = 2; h <= 64; ++h) {
        sched.MarkBlockStored(h, 1000);
    }

    // With best_height == 64 (window exact fit): no staller yet.
    auto sel_fit = sched.SelectBlocksForPeer(2, 64, 16, now);
    BOOST_CHECK(sel_fit.heights.empty());
    BOOST_CHECK_EQUAL(sel_fit.staller, -1);

    // With best_height == 65 (beyond window): peer 1 is identified as the staller.
    auto sel_stall = sched.SelectBlocksForPeer(2, 65, 16, now);
    BOOST_CHECK(sel_stall.heights.empty());
    BOOST_CHECK_EQUAL(sel_stall.staller, 1);

    // Removing peer 1 releases block 1 and lets peer 2 advance across multiple ring wraps (> 256 blocks).
    sched.RemovePeer(1);
    BOOST_CHECK_EQUAL(sched.GlobalInFlightBytes(), 0U);
    BOOST_CHECK(sched.GetSlotState(1) == BlockDownloadScheduler::SlotState::NEEDED);

    for (int h = 1; h <= 200; ++h) {
        sched.MarkBlockStored(h, 1000);
        sched.AdvanceTip(h, 1000, now += 10ms);
    }
    BOOST_CHECK_EQUAL(sched.TipHeight(), 200);
    auto sel_after = sched.SelectBlocksForPeer(2, 500, 1, now);
    BOOST_REQUIRE_EQUAL(sel_after.heights.size(), 1U);
    BOOST_CHECK_EQUAL(sel_after.heights[0], 201);
}

BOOST_AUTO_TEST_CASE(select_slow_temp_peer_to_rotate)
{
    BlockDownloadScheduler sched{BlockDownloadConfig::ForNode(128_MiB, /*pruned=*/false)};
    std::chrono::microseconds now{100s};

    // Peer 1: permanent fast. Peer 2: permanent glacial. Peer 3: temp slow. Peer 4: temp silent.
    sched.AddPeer(1, /*is_temp_ibd_helper=*/false, now);
    sched.AddPeer(2, /*is_temp_ibd_helper=*/false, now);
    sched.AddPeer(3, /*is_temp_ibd_helper=*/true, now);
    sched.AddPeer(4, /*is_temp_ibd_helper=*/true, now);
    for (PeerId id : {1, 2, 3, 4}) sched.UpdatePeerChain(id, 5000);

    // Peer 1 fast (50 ms/block), peer 2 glacial (20 s/block), peer 3 slow (5 s/block), peer 4 silent.
    sched.RecordBlockRequested(1, 1, now, 1_MiB);
    sched.OnBlockReceived(1, 1, 1_MiB, now + 50ms, true);
    sched.RecordBlockRequested(2, 2, now, 1_MiB);
    sched.OnBlockReceived(2, 2, 1_MiB, now + 20s, true);
    sched.RecordBlockRequested(3, 3, now, 1_MiB);
    sched.OnBlockReceived(3, 3, 1_MiB, now + 5s, true);

    // Before min age (30s): nobody rotated.
    const std::vector<PeerId> all_ids{1, 2, 3, 4};
    BOOST_CHECK(!sched.SelectSlowTempPeerToRotate(all_ids, now + 25s).has_value());

    // Passing permanent peer 2 alone must NEVER select it for rotation.
    const std::vector<PeerId> perm_only{1, 2};
    BOOST_CHECK(!sched.SelectSlowTempPeerToRotate(perm_only, now + 60s).has_value());

    // Past min age: silent temp peer 4 is selected; if only temp peer 3 is checked, 3 is selected.
    BOOST_CHECK_EQUAL(sched.SelectSlowTempPeerToRotate(all_ids, now + 40s).value_or(-1), 4);
    const std::vector<PeerId> temp3_only{3};
    BOOST_CHECK_EQUAL(sched.SelectSlowTempPeerToRotate(temp3_only, now + 40s).value_or(-1), 3);
}

BOOST_AUTO_TEST_CASE(heterogeneous_ibd_simulation)
{
    constexpr int TARGET_HEIGHT = 400;
    constexpr uint64_t BLOCK_SIZE = 1_MiB;

    BlockDownloadConfig cfg = BlockDownloadConfig::ForNode(256_MiB, /*pruned=*/false);
    BlockDownloadScheduler sched{cfg};

    struct SimPeer {
        PeerId id;
        double bps;
        std::chrono::microseconds rtt;
        std::chrono::microseconds wire_free_at{0};
        bool stall_once{false};
    };

    std::vector<SimPeer> peers{
        {1, 25.0 * 1024 * 1024, 20ms},
        {2, 25.0 * 1024 * 1024, 25ms},
        {3, 25.0 * 1024 * 1024, 30ms},
        {4,  4.0 * 1024 * 1024, 80ms},
        {5,  4.0 * 1024 * 1024, 90ms},
        {6,  0.1 * 1024 * 1024, 250ms}, // glacial permanent peer
        {7,  0.1 * 1024 * 1024, 300ms}, // glacial permanent peer
        {8,  0.2 * 1024 * 1024, 200ms, 0us, /*stall_once=*/true},
    };

    std::chrono::microseconds now{1000s};
    const auto start_time = now;
    for (const auto& p : peers) {
        sched.AddPeer(p.id, /*is_temp_ibd_helper=*/false, now);
        sched.UpdatePeerRtt(p.id, p.rtt);
        sched.UpdatePeerChain(p.id, TARGET_HEIGHT);
    }

    struct DeliveryEvent {
        std::chrono::microseconds deliver_at;
        PeerId peer_id;
        int height;
        bool operator>(const DeliveryEvent& o) const { return deliver_at > o.deliver_at; }
    };
    std::priority_queue<DeliveryEvent, std::vector<DeliveryEvent>, std::greater<DeliveryEvent>> events;
    std::vector<bool> stored(TARGET_HEIGHT + 1, false);
    stored[0] = true;
    int tip = 0;

    auto schedule_all = [&]() {
        for (auto& p : peers) {
            auto sel = sched.SelectBlocksForPeer(p.id, TARGET_HEIGHT, 128, now);
            auto enqueue_height = [&](int h) {
                const auto xfer = std::chrono::microseconds{static_cast<int64_t>((static_cast<double>(BLOCK_SIZE) * 1'000'000.0) / p.bps)};
                const auto start = std::max(now + p.rtt, p.wire_free_at);
                auto finish = start + xfer;
                if (p.stall_once && h >= 50) {
                    p.stall_once = false;
                    finish += 20s; // simulate severe 20s stall on one block
                }
                p.wire_free_at = finish;
                events.push(DeliveryEvent{finish, p.id, h});
            };
            for (int h : sel.hedged_heights) enqueue_height(h);
            for (int h : sel.heights) enqueue_height(h);
        }
    };

    schedule_all();
    while (tip < TARGET_HEIGHT && !events.empty()) {
        const auto ev = events.top();
        events.pop();
        now = std::max(now, ev.deliver_at);
        if (!stored[ev.height]) {
            stored[ev.height] = true;
            sched.OnBlockReceived(ev.peer_id, ev.height, BLOCK_SIZE, now, /*stored=*/true);
            uint64_t connected_bytes = 0;
            while (tip < TARGET_HEIGHT && stored[tip + 1]) {
                ++tip;
                connected_bytes += BLOCK_SIZE;
            }
            if (connected_bytes > 0) {
                sched.AdvanceTip(tip, connected_bytes, now);
            }
        }
        schedule_all();
    }

    BOOST_REQUIRE_EQUAL(tip, TARGET_HEIGHT);
    const double elapsed_s = static_cast<double>((now - start_time).count()) / 1'000'000.0;
    const double agg_mbps = (static_cast<double>(TARGET_HEIGHT) * static_cast<double>(BLOCK_SIZE)) / (1024.0 * 1024.0 * elapsed_s);
    // 3x 25 MB/s + 2x 4 MB/s = 83 MB/s theoretical max; even with 3 glacial peers + 1 20s stall,
    // aggregate throughput should stay well above 45 MB/s (no slow-peer head-of-line collapse).
    BOOST_CHECK_GT(agg_mbps, 45.0);

    // Duplicate bytes stayed within budget (5% + 8 MiB burst).
    const uint64_t dup_cap = static_cast<uint64_t>(static_cast<double>(sched.TotalDeliveredBytes()) * cfg.hedge_max_dup_fraction) + cfg.hedge_burst_bytes;
    BOOST_CHECK_LE(sched.TotalHedgedBytes(), dup_cap);

    // Zero leaked in-flight bytes after tip catches up.
    BOOST_CHECK_EQUAL(sched.GlobalInFlightBytes(), 0U);
}

BOOST_AUTO_TEST_SUITE_END()
