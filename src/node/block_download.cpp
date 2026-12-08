// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/block_download.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace node {

namespace {
constexpr std::chrono::microseconds DEFAULT_RTT{std::chrono::milliseconds{100}};
constexpr std::chrono::microseconds MIN_RTT{std::chrono::milliseconds{1}};
constexpr double MIN_EST_BLOCK_BYTES{256.0};
constexpr double MAX_REASONABLE_BPS{2.0 * 1024.0 * 1024.0 * 1024.0}; // 2 GiB/s cap for zero-clock bursts
constexpr std::chrono::microseconds UNKNOWN_PEER_PROBE_HORIZON{std::chrono::seconds{2}};
constexpr std::chrono::microseconds TEMP_PEER_ROTATE_MIN_AGE{std::chrono::seconds{30}};
constexpr std::chrono::microseconds TEMP_PEER_SILENT_TIMEOUT{std::chrono::seconds{30}};
} // namespace

BlockDownloadConfig BlockDownloadConfig::ForNode(size_t block_cache_bytes, bool pruned)
{
    BlockDownloadConfig cfg;
    if (pruned) {
        cfg.window_blocks = 1024;
        cfg.max_ahead_bytes = 0; // window_blocks governs prune disk target
    } else {
        if (block_cache_bytes >= 512_MiB) {
            cfg.window_blocks = 4096;
        } else if (block_cache_bytes >= 256_MiB) {
            cfg.window_blocks = 2048;
        } else {
            cfg.window_blocks = 1024;
        }
        cfg.max_ahead_bytes = std::max<uint64_t>(256_MiB, static_cast<uint64_t>(block_cache_bytes) * 2);
    }

    const uint64_t cache_ref{block_cache_bytes == 0 ? uint64_t{64_MiB} : static_cast<uint64_t>(block_cache_bytes)};
    cfg.max_global_inflight_bytes = std::clamp<uint64_t>(cache_ref, 32_MiB, 512_MiB);
    cfg.max_peer_inflight_bytes = std::min<uint64_t>(64_MiB, cfg.max_global_inflight_bytes);
    return cfg;
}

BlockDownloadScheduler::BlockDownloadScheduler(BlockDownloadConfig config)
    : m_config(config)
{
    const size_t ring_size = std::bit_ceil(static_cast<size_t>(std::max(16, m_config.window_blocks)));
    m_ring.resize(ring_size);
    m_ring_mask = ring_size - 1;
}

void BlockDownloadScheduler::SetConfig(BlockDownloadConfig config)
{
    const int old_window = m_config.window_blocks;
    m_config = config;
    const size_t new_size = std::bit_ceil(static_cast<size_t>(std::max(16, m_config.window_blocks)));
    if (new_size == m_ring.size()) return;

    std::vector<Slot> new_ring(new_size);
    const size_t new_mask = new_size - 1;
    const int copy_end = m_tip_height + std::min(old_window, m_config.window_blocks);
    for (int h = m_tip_height + 1; h <= copy_end; ++h) {
        const Slot& old_slot = m_ring[static_cast<size_t>(h) & m_ring_mask];
        if (old_slot.height == h && old_slot.state != SlotState::EMPTY) {
            new_ring[static_cast<size_t>(h) & new_mask] = old_slot;
        }
    }
    // Release any wire accounting for slots dropped if window shrank.
    for (int h = copy_end + 1; h <= m_tip_height + old_window; ++h) {
        Slot& old_slot = m_ring[static_cast<size_t>(h) & m_ring_mask];
        if (old_slot.height == h) ClearSlot(old_slot);
    }
    m_ring = std::move(new_ring);
    m_ring_mask = new_mask;
}

BlockDownloadScheduler::Slot& BlockDownloadScheduler::SlotForHeight(int height)
{
    return m_ring[static_cast<size_t>(height) & m_ring_mask];
}

const BlockDownloadScheduler::Slot* BlockDownloadScheduler::FindSlot(int height) const
{
    if (height <= m_tip_height || height > m_tip_height + m_config.window_blocks) return nullptr;
    const Slot& slot = m_ring[static_cast<size_t>(height) & m_ring_mask];
    if (slot.height != height) return nullptr;
    return &slot;
}

BlockDownloadScheduler::Slot& BlockDownloadScheduler::EnsureSlot(int height)
{
    Slot& slot = SlotForHeight(height);
    if (slot.height != height) {
        if (slot.height != -1) ClearSlot(slot);
        slot.height = height;
        slot.state = SlotState::NEEDED;
        slot.est_bytes = 0;
        slot.num_owners = 0;
        slot.received_from = -1;
    }
    return slot;
}

void BlockDownloadScheduler::ClearSlot(Slot& slot)
{
    for (uint8_t i = 0; i < slot.num_owners; ++i) {
        const auto& owner = slot.owners[i];
        if (owner.on_wire) {
            if (auto it = m_peers.find(owner.peer_id); it != m_peers.end()) {
                it->second.on_wire_blocks = std::max(0, it->second.on_wire_blocks - 1);
                it->second.on_wire_bytes = (it->second.on_wire_bytes >= owner.est_bytes) ? (it->second.on_wire_bytes - owner.est_bytes) : 0;
            }
            m_global_inflight_bytes = (m_global_inflight_bytes >= owner.est_bytes) ? (m_global_inflight_bytes - owner.est_bytes) : 0;
        }
    }
    slot = Slot{};
}

void BlockDownloadScheduler::RemoveOwnerFromSlot(Slot& slot, PeerId id, bool decrement_wire)
{
    for (uint8_t i = 0; i < slot.num_owners; ++i) {
        if (slot.owners[i].peer_id == id) {
            if (decrement_wire && slot.owners[i].on_wire) {
                const uint32_t bytes = slot.owners[i].est_bytes;
                if (auto it = m_peers.find(id); it != m_peers.end()) {
                    it->second.on_wire_blocks = std::max(0, it->second.on_wire_blocks - 1);
                    it->second.on_wire_bytes = (it->second.on_wire_bytes >= bytes) ? (it->second.on_wire_bytes - bytes) : 0;
                }
                m_global_inflight_bytes = (m_global_inflight_bytes >= bytes) ? (m_global_inflight_bytes - bytes) : 0;
            }
            if (i + 1 < slot.num_owners) {
                slot.owners[i] = slot.owners[slot.num_owners - 1];
            }
            --slot.num_owners;
            return;
        }
    }
}

void BlockDownloadScheduler::AddPeer(PeerId id, bool is_temp_ibd_helper, std::chrono::microseconds connected_at)
{
    PeerState state;
    state.id = id;
    state.is_temp_ibd_helper = is_temp_ibd_helper;
    state.connected_at = connected_at;
    state.rtt = DEFAULT_RTT;
    m_peers.insert_or_assign(id, state);
}

void BlockDownloadScheduler::RemovePeer(PeerId id)
{
    const auto it = m_peers.find(id);
    if (it == m_peers.end()) return;

    const int end_h = m_tip_height + m_config.window_blocks;
    for (int h = m_tip_height + 1; h <= end_h; ++h) {
        Slot& slot = SlotForHeight(h);
        if (slot.height != h) continue;
        if (slot.state == SlotState::IN_FLIGHT) {
            RemoveOwnerFromSlot(slot, id, /*decrement_wire=*/true);
            if (slot.num_owners == 0) {
                slot.state = SlotState::NEEDED;
            }
        } else if (slot.state == SlotState::RECEIVED) {
            RemoveOwnerFromSlot(slot, id, /*decrement_wire=*/true);
            if (slot.received_from == id) {
                slot.received_from = -1;
                if (slot.num_owners == 0) {
                    slot.state = SlotState::NEEDED;
                } else {
                    slot.state = SlotState::IN_FLIGHT;
                }
            }
        }
    }
    m_peers.erase(it);
}

void BlockDownloadScheduler::UpdatePeerRtt(PeerId id, std::chrono::microseconds min_ping)
{
    auto it = m_peers.find(id);
    if (it == m_peers.end()) return;
    if (min_ping <= std::chrono::microseconds{0} || min_ping == std::chrono::microseconds::max()) return;
    it->second.rtt = std::max(min_ping, MIN_RTT);
    it->second.has_rtt = true;
}

void BlockDownloadScheduler::UpdatePeerChain(PeerId id, int best_height, bool can_serve_blocks, int min_available_height)
{
    auto it = m_peers.find(id);
    if (it == m_peers.end()) return;
    it->second.best_height = best_height;
    it->second.can_serve_blocks = can_serve_blocks;
    it->second.min_available_height = std::max(0, min_available_height);
}

void BlockDownloadScheduler::SetPeerPausedUntil(PeerId id, std::chrono::microseconds paused_until)
{
    auto it = m_peers.find(id);
    if (it == m_peers.end()) return;
    it->second.paused_until = paused_until;
}

void BlockDownloadScheduler::SetPeerStalling(PeerId id, bool stalling)
{
    auto it = m_peers.find(id);
    if (it == m_peers.end()) return;
    it->second.is_stalling = stalling;
}

void BlockDownloadScheduler::AdvanceTip(int new_tip_height, uint64_t connected_bytes, std::chrono::microseconds now)
{
    if (new_tip_height <= m_tip_height) return;

    const int delta_blocks = new_tip_height - m_tip_height;
    const int clear_end = std::min(new_tip_height, m_tip_height + m_config.window_blocks);
    uint64_t bytes = connected_bytes;
    if (bytes == 0) {
        const uint64_t fallback = static_cast<uint64_t>(std::max(m_avg_block_bytes, MIN_EST_BLOCK_BYTES));
        for (int h = m_tip_height + 1; h <= clear_end; ++h) {
            const Slot& slot = SlotForHeight(h);
            bytes += (slot.height == h && slot.est_bytes > 0) ? uint64_t{slot.est_bytes} : fallback;
        }
        if (new_tip_height > clear_end) {
            bytes += static_cast<uint64_t>(new_tip_height - clear_end) * fallback;
        }
    }

    if (m_last_tip_advance_at != std::chrono::microseconds{0} && now > m_last_tip_advance_at) {
        const double dt_s = static_cast<double>((now - m_last_tip_advance_at).count()) / 1'000'000.0;
        const double inst_bps = std::min(static_cast<double>(bytes) / dt_s, MAX_REASONABLE_BPS);
        const double inst_blocks_ps = static_cast<double>(delta_blocks) / dt_s;
        if (m_connect_blocks_ps <= 0.0) {
            m_connect_bps = inst_bps;
            m_connect_blocks_ps = inst_blocks_ps;
        } else {
            m_connect_bps = 0.75 * m_connect_bps + 0.25 * inst_bps;
            m_connect_blocks_ps = 0.75 * m_connect_blocks_ps + 0.25 * inst_blocks_ps;
        }
    }
    m_last_tip_advance_at = now;

    for (int h = m_tip_height + 1; h <= clear_end; ++h) {
        Slot& slot = SlotForHeight(h);
        if (slot.height == h) ClearSlot(slot);
    }
    m_tip_height = new_tip_height;
}

void BlockDownloadScheduler::ResetTip(int new_tip_height)
{
    for (Slot& slot : m_ring) {
        if (slot.height != -1) ClearSlot(slot);
    }
    m_tip_height = new_tip_height;
    m_last_tip_advance_at = std::chrono::microseconds{0};
}

void BlockDownloadScheduler::MarkBlockStored(int height, uint64_t block_bytes)
{
    if (height <= m_tip_height || height > m_tip_height + m_config.window_blocks) return;
    Slot& slot = EnsureSlot(height);
    for (uint8_t i = 0; i < slot.num_owners; ++i) {
        const auto& owner = slot.owners[i];
        if (owner.on_wire) {
            if (auto it = m_peers.find(owner.peer_id); it != m_peers.end()) {
                it->second.on_wire_blocks = std::max(0, it->second.on_wire_blocks - 1);
                it->second.on_wire_bytes = (it->second.on_wire_bytes >= owner.est_bytes) ? (it->second.on_wire_bytes - owner.est_bytes) : 0;
            }
            m_global_inflight_bytes = (m_global_inflight_bytes >= owner.est_bytes) ? (m_global_inflight_bytes - owner.est_bytes) : 0;
        }
    }
    slot.num_owners = 0;
    slot.received_from = -1;
    slot.state = SlotState::STORED;
    if (block_bytes > 0) {
        slot.est_bytes = static_cast<uint32_t>(std::min<uint64_t>(block_bytes, std::numeric_limits<uint32_t>::max()));
    }
}

void BlockDownloadScheduler::RecordBlockRequested(PeerId id, int height, std::chrono::microseconds now, uint32_t est_bytes, bool hedged)
{
    auto peer_it = m_peers.find(id);
    if (peer_it == m_peers.end()) return;
    PeerState& peer = peer_it->second;

    if (height <= m_tip_height || height > m_tip_height + m_config.window_blocks) return;

    Slot& slot = EnsureSlot(height);
    if (slot.state == SlotState::STORED) return;

    for (uint8_t i = 0; i < slot.num_owners; ++i) {
        if (slot.owners[i].peer_id == id) return;
    }

    const uint32_t bytes = est_bytes > 0
        ? est_bytes
        : static_cast<uint32_t>(std::clamp<double>(m_avg_block_bytes, MIN_EST_BLOCK_BYTES, static_cast<double>(std::numeric_limits<uint32_t>::max())));

    if (slot.num_owners < slot.owners.size()) {
        if (peer.on_wire_blocks == 0) {
            peer.active_since = now;
            peer.delivery_from_request = true;
        }
        slot.owners[slot.num_owners++] = InFlightOwner{
            .peer_id = id,
            .requested_at = now,
            .est_bytes = bytes,
            .hedged = hedged,
            .on_wire = true,
        };
        slot.est_bytes = bytes;
        if (slot.state == SlotState::NEEDED) {
            slot.state = SlotState::IN_FLIGHT;
        }
        ++peer.on_wire_blocks;
        peer.on_wire_bytes += bytes;
        m_global_inflight_bytes += bytes;
        if (hedged) {
            m_total_hedged_bytes += bytes;
        }
    }
}

void BlockDownloadScheduler::OnBlockReceived(PeerId id, int height, uint64_t block_bytes, std::chrono::microseconds now, bool stored)
{
    const double clamped_bytes = std::max(static_cast<double>(block_bytes), MIN_EST_BLOCK_BYTES);
    if (!m_have_block_size_sample) {
        m_avg_block_bytes = clamped_bytes;
        m_have_block_size_sample = true;
    } else {
        m_avg_block_bytes = 0.875 * m_avg_block_bytes + 0.125 * clamped_bytes;
    }
    m_total_delivered_bytes += block_bytes;

    if (auto peer_it = m_peers.find(id); peer_it != m_peers.end()) {
        PeerState& peer = peer_it->second;
        if (peer.active_since != std::chrono::microseconds{0} && now >= peer.active_since) {
            auto took = now - peer.active_since;
            if (peer.delivery_from_request && peer.has_rtt) {
                took -= std::min(took, peer.rtt);
            }
            took = std::max(took, std::chrono::microseconds{1});
            peer.ewma_delivery_time = (peer.samples == 0)
                ? took
                : (3 * peer.ewma_delivery_time + took) / 4;
        } else if (peer.samples == 0) {
            peer.ewma_delivery_time = std::chrono::microseconds{1};
        }
        peer.ewma_block_bytes = (peer.samples == 0)
            ? clamped_bytes
            : (3.0 * peer.ewma_block_bytes + clamped_bytes) / 4.0;
        ++peer.samples;
        peer.bytes_delivered += block_bytes;
        peer.last_delivery_at = now;
        peer.active_since = now;
        peer.delivery_from_request = false;
        peer.is_stalling = false;
    }

    if (height <= m_tip_height || height > m_tip_height + m_config.window_blocks) return;

    if (stored) {
        MarkBlockStored(height, block_bytes);
        return;
    }

    Slot& slot = EnsureSlot(height);
    if (slot.state == SlotState::STORED) return;

    for (uint8_t i = 0; i < slot.num_owners; ++i) {
        if (slot.owners[i].peer_id == id && slot.owners[i].on_wire) {
            const uint32_t est = slot.owners[i].est_bytes;
            slot.owners[i].on_wire = false;
            if (auto peer_it = m_peers.find(id); peer_it != m_peers.end()) {
                peer_it->second.on_wire_blocks = std::max(0, peer_it->second.on_wire_blocks - 1);
                peer_it->second.on_wire_bytes = (peer_it->second.on_wire_bytes >= est) ? (peer_it->second.on_wire_bytes - est) : 0;
            }
            m_global_inflight_bytes = (m_global_inflight_bytes >= est) ? (m_global_inflight_bytes - est) : 0;
            break;
        }
    }
    slot.est_bytes = static_cast<uint32_t>(std::min<uint64_t>(block_bytes, std::numeric_limits<uint32_t>::max()));
    slot.state = SlotState::RECEIVED;
    slot.received_from = id;
}

void BlockDownloadScheduler::OnBlockRequestCancelled(PeerId id, int height)
{
    if (height <= m_tip_height || height > m_tip_height + m_config.window_blocks) return;
    Slot& slot = SlotForHeight(height);
    if (slot.height != height || slot.state == SlotState::STORED || slot.state == SlotState::EMPTY) return;

    RemoveOwnerFromSlot(slot, id, /*decrement_wire=*/true);
    if (slot.state == SlotState::RECEIVED && slot.received_from == id) {
        slot.received_from = -1;
    }
    if (slot.received_from != -1) {
        slot.state = SlotState::RECEIVED;
    } else if (slot.num_owners > 0) {
        slot.state = SlotState::IN_FLIGHT;
    } else {
        slot.state = SlotState::NEEDED;
    }
}

double BlockDownloadScheduler::PeerBandwidthBps(const PeerState& peer) const
{
    if (peer.samples == 0 || peer.ewma_delivery_time.count() <= 0) return 0.0;
    const double bps = (peer.ewma_block_bytes * 1'000'000.0) / static_cast<double>(peer.ewma_delivery_time.count());
    return std::clamp(bps, 1.0, MAX_REASONABLE_BPS);
}

std::chrono::microseconds BlockDownloadScheduler::SingleBlockEta(const PeerState& peer, uint64_t est_bytes) const
{
    if (peer.samples == 0) {
        return peer.rtt + std::chrono::milliseconds{500};
    }
    const double bps = PeerBandwidthBps(peer);
    const double wire_us = (static_cast<double>(est_bytes) * 1'000'000.0) / bps;
    const double block_us = static_cast<double>(std::max<int64_t>(peer.ewma_delivery_time.count(), 1));
    // Take the maximum of byte-scaled delivery time and smoothed per-block time so
    // tiny blocks do not produce unrealistically tiny ETAs when per-block RTT/overhead dominates.
    const int64_t delivery_us = static_cast<int64_t>(std::max(wire_us, block_us));
    return peer.rtt + std::chrono::microseconds{std::max<int64_t>(delivery_us, 1)};
}

std::chrono::microseconds BlockDownloadScheduler::BatchBlockEta(const PeerState& peer, int extra_blocks, uint64_t extra_bytes) const
{
    if (peer.samples == 0) {
        return peer.rtt + std::chrono::milliseconds{500} * std::max(1, extra_blocks);
    }
    const double bps = PeerBandwidthBps(peer);
    const uint64_t total_bytes = peer.on_wire_bytes + extra_bytes;
    const int total_blocks = peer.on_wire_blocks + extra_blocks;
    const double wire_us = (static_cast<double>(total_bytes) * 1'000'000.0) / bps;
    const double block_us = static_cast<double>(total_blocks) * static_cast<double>(std::max<int64_t>(peer.ewma_delivery_time.count(), 1));
    return peer.rtt + std::chrono::microseconds{static_cast<int64_t>(std::max(wire_us, block_us))};
}

int BlockDownloadScheduler::ComputePeerBlockBudget(PeerId id) const
{
    const auto it = m_peers.find(id);
    if (it == m_peers.end()) return 0;
    const PeerState& peer = it->second;
    if (peer.samples == 0) return 1;

    const auto pipeline = std::max(m_config.target_pipeline_time, peer.rtt * 2);
    const int64_t per_block_us = std::max<int64_t>(peer.ewma_delivery_time.count(), 1);
    const int64_t count = 1 + (pipeline.count() / per_block_us);
    return static_cast<int>(std::clamp<int64_t>(count, 1, m_config.max_peer_inflight_blocks));
}

uint64_t BlockDownloadScheduler::ComputePeerByteBudget(PeerId id) const
{
    const auto it = m_peers.find(id);
    if (it == m_peers.end()) return 0;
    const PeerState& peer = it->second;
    const uint64_t est_block = static_cast<uint64_t>(std::max(m_avg_block_bytes, MIN_EST_BLOCK_BYTES));
    if (peer.samples == 0) return std::max(est_block, m_config.max_peer_inflight_bytes);

    const auto pipeline = std::max(m_config.target_pipeline_time, peer.rtt * 2);
    const double bps = PeerBandwidthBps(peer);
    const double target_bytes = bps * (static_cast<double>(pipeline.count()) / 1'000'000.0) + static_cast<double>(est_block);
    const uint64_t clamped = static_cast<uint64_t>(std::min<double>(target_bytes, static_cast<double>(m_config.max_peer_inflight_bytes)));
    return std::clamp<uint64_t>(clamped, est_block, m_config.max_peer_inflight_bytes);
}

void BlockDownloadScheduler::ComputeDrainRates(double& drain_bps, double& drain_blocks_ps, std::chrono::microseconds& best_peer_eta, int& known_fast_peers) const
{
    const uint64_t est_block = static_cast<uint64_t>(std::max(m_avg_block_bytes, MIN_EST_BLOCK_BYTES));
    double sum_bps = 0.0;
    double sum_blocks_ps = 0.0;
    best_peer_eta = std::chrono::microseconds::max();
    known_fast_peers = 0;

    for (const auto& [peer_id, p] : m_peers) {
        if (!p.can_serve_blocks || p.best_height <= m_tip_height || p.samples == 0) continue;
        const auto eta = SingleBlockEta(p, est_block);
        if (eta < best_peer_eta) best_peer_eta = eta;
        sum_bps += PeerBandwidthBps(p);
        sum_blocks_ps += 1'000'000.0 / static_cast<double>(std::max<int64_t>(p.ewma_delivery_time.count(), 1));
    }

    if (best_peer_eta != std::chrono::microseconds::max()) {
        for (const auto& [peer_id, p] : m_peers) {
            if (!p.can_serve_blocks || p.best_height <= m_tip_height || p.samples == 0) continue;
            if (SingleBlockEta(p, est_block) <= best_peer_eta * 2) {
                ++known_fast_peers;
            }
        }
    }

    drain_bps = std::max(m_connect_bps, sum_bps);
    drain_blocks_ps = std::max(m_connect_blocks_ps, sum_blocks_ps);
}

bool BlockDownloadScheduler::CanHedgeBytes(uint64_t est_bytes) const
{
    const uint64_t allowed = static_cast<uint64_t>(static_cast<double>(m_total_delivered_bytes) * m_config.hedge_max_dup_fraction) + m_config.hedge_burst_bytes;
    return m_total_hedged_bytes + est_bytes <= allowed;
}

BlockDownloadScheduler::SelectionResult BlockDownloadScheduler::SelectBlocksForPeer(
    PeerId id,
    int peer_best_height,
    int max_count,
    std::chrono::microseconds now,
    const std::function<bool(int height)>& is_stored_on_disk,
    const std::function<bool(int height)>& peer_cannot_serve)
{
    SelectionResult result;
    if (max_count <= 0 || peer_best_height <= m_tip_height) return result;

    auto peer_it = m_peers.find(id);
    if (peer_it == m_peers.end()) return result;
    PeerState& peer = peer_it->second;

    if (!peer.can_serve_blocks || now < peer.paused_until) return result;
    peer.best_height = std::max(peer.best_height, peer_best_height);

    const int block_budget = ComputePeerBlockBudget(id);
    const uint64_t byte_budget = ComputePeerByteBudget(id);
    int avail_blocks = std::min(max_count, std::max(0, block_budget - peer.on_wire_blocks));
    if (avail_blocks <= 0) return result;
    if (peer.on_wire_blocks > 0 && peer.on_wire_bytes >= byte_budget) return result;
    if (m_global_inflight_bytes >= m_config.max_global_inflight_bytes && m_global_inflight_bytes > 0) return result;

    const uint64_t est_block = static_cast<uint64_t>(std::max(m_avg_block_bytes, MIN_EST_BLOCK_BYTES));
    double drain_bps = 0.0;
    double drain_blocks_ps = 0.0;
    std::chrono::microseconds best_peer_eta{std::chrono::microseconds::max()};
    int known_fast_peers = 0;
    ComputeDrainRates(drain_bps, drain_blocks_ps, best_peer_eta, known_fast_peers);

    const bool is_unknown = (peer.samples == 0);
    const auto peer_single_eta = SingleBlockEta(peer, est_block);
    const bool is_fast_tier = (!is_unknown && (known_fast_peers == 0 || peer_single_eta <= best_peer_eta * 2));

    const int window_end = std::min(peer_best_height, m_tip_height + m_config.window_blocks);
    int effective_window_end = window_end;

    uint64_t ahead_bytes = 0;
    int selected_blocks = 0;
    PeerId first_inflight_owner = -1;
    int first_inflight_height = -1;
    bool any_needed_in_window = false;
    int fallback_probe_height = -1;
    int fallback_tail_probe_height = -1;

    auto can_add_more = [&]() {
        if (selected_blocks >= avail_blocks) return false;
        if (peer.on_wire_blocks > 0 && peer.on_wire_bytes >= byte_budget) return false;
        if (m_global_inflight_bytes >= m_config.max_global_inflight_bytes && m_global_inflight_bytes > 0) return false;
        return true;
    };

    for (int h = m_tip_height + 1; h <= window_end; ++h) {
        if (m_config.max_ahead_bytes > 0 && ahead_bytes >= m_config.max_ahead_bytes) {
            effective_window_end = h - 1;
            break;
        }

        Slot& slot = EnsureSlot(h);
        if (slot.state == SlotState::NEEDED && is_stored_on_disk && is_stored_on_disk(h)) {
            slot.state = SlotState::STORED;
            slot.est_bytes = static_cast<uint32_t>(std::min<uint64_t>(est_block, std::numeric_limits<uint32_t>::max()));
        }

        const uint64_t slot_bytes = slot.est_bytes > 0 ? uint64_t{slot.est_bytes} : est_block;
        const int blocks_ahead = h - m_tip_height - 1;

        if (slot.state == SlotState::STORED || slot.state == SlotState::RECEIVED) {
            ahead_bytes += slot_bytes;
            continue;
        }

        if (slot.state == SlotState::IN_FLIGHT) {
            if (first_inflight_owner == -1 && slot.num_owners > 0) {
                first_inflight_owner = slot.owners[0].peer_id;
                first_inflight_height = h;
            }

            const auto head_owner_it = (first_inflight_owner != -1) ? m_peers.find(first_inflight_owner) : m_peers.end();
            const bool head_stalling = (head_owner_it != m_peers.end() && head_owner_it->second.is_stalling);

            if (m_config.enable_hedging && is_fast_tier && can_add_more() &&
                !(head_stalling && h > first_inflight_height) &&
                slot.num_owners == 1 && slot.owners[0].peer_id != id &&
                h >= peer.min_available_height && !(peer_cannot_serve && peer_cannot_serve(h)) &&
                CanHedgeBytes(slot_bytes)) {
                const auto owner_it = m_peers.find(slot.owners[0].peer_id);
                const bool owner_stalling = (owner_it != m_peers.end() && owner_it->second.is_stalling);
                if (!owner_stalling) {
                    const auto elapsed = (now >= slot.owners[0].requested_at)
                        ? (now - slot.owners[0].requested_at)
                        : std::chrono::microseconds{0};
                    const auto our_eta = BatchBlockEta(peer, 1, slot_bytes);
                    const double need_s = (drain_bps > 0.0 && drain_blocks_ps > 0.0)
                        ? std::max(static_cast<double>(ahead_bytes) / drain_bps, static_cast<double>(blocks_ahead) / drain_blocks_ps)
                        : 0.0;
                    const auto t_need = std::chrono::microseconds{static_cast<int64_t>(need_s * 1'000'000.0)};

                    const bool is_urgent = (h == first_inflight_height) || (t_need <= our_eta * 4);
                    bool owner_too_slow = false;
                    if (elapsed >= m_config.hedge_min_elapsed) {
                        if (static_cast<double>(elapsed.count()) >= m_config.hedge_eta_ratio * static_cast<double>(our_eta.count())) {
                            owner_too_slow = true;
                        } else if (owner_it != m_peers.end() && owner_it->second.samples > 0) {
                            const auto owner_total_eta = SingleBlockEta(owner_it->second, slot_bytes);
                            const auto owner_rem = (owner_total_eta > elapsed) ? (owner_total_eta - elapsed) : std::chrono::microseconds{0};
                            if (static_cast<double>(owner_rem.count()) > m_config.hedge_eta_ratio * static_cast<double>(our_eta.count())) {
                                owner_too_slow = true;
                            }
                        }
                    }

                    if (is_urgent && owner_too_slow) {
                        RecordBlockRequested(id, h, now, static_cast<uint32_t>(std::min<uint64_t>(slot_bytes, std::numeric_limits<uint32_t>::max())), /*hedged=*/true);
                        result.hedged_heights.push_back(h);
                        ++selected_blocks;
                        if (!can_add_more()) break;
                    }
                }
            }

            ahead_bytes += slot_bytes;
            continue;
        }

        // SlotState::NEEDED
        if (h < peer.min_available_height || (peer_cannot_serve && peer_cannot_serve(h))) {
            ahead_bytes += slot_bytes;
            continue;
        }
        any_needed_in_window = true;

        const double need_s = (drain_bps > 0.0 && drain_blocks_ps > 0.0)
            ? std::max(static_cast<double>(ahead_bytes) / drain_bps, static_cast<double>(blocks_ahead) / drain_blocks_ps)
            : 0.0;
        const auto t_need = std::chrono::microseconds{static_cast<int64_t>(need_s * 1'000'000.0)};

        bool eligible = false;
        if (is_fast_tier || known_fast_peers == 0) {
            eligible = true;
        } else if (is_unknown) {
            if (t_need >= UNKNOWN_PEER_PROBE_HORIZON) {
                eligible = true;
            } else {
                fallback_probe_height = h;
            }
        } else {
            const auto eta = BatchBlockEta(peer, 1, slot_bytes);
            if (static_cast<double>(eta.count()) <= m_config.placement_safety * static_cast<double>(t_need.count())) {
                eligible = true;
            } else {
                fallback_tail_probe_height = h;
            }
        }

        if (eligible) {
            RecordBlockRequested(id, h, now, static_cast<uint32_t>(std::min<uint64_t>(slot_bytes, std::numeric_limits<uint32_t>::max())), /*hedged=*/false);
            result.heights.push_back(h);
            ++selected_blocks;
            if (!can_add_more()) break;
        }

        ahead_bytes += slot_bytes;
    }

    if (result.heights.empty() && result.hedged_heights.empty()) {
        if (is_unknown && fallback_probe_height != -1) {
            RecordBlockRequested(id, fallback_probe_height, now, static_cast<uint32_t>(std::min<uint64_t>(est_block, std::numeric_limits<uint32_t>::max())), /*hedged=*/false);
            result.heights.push_back(fallback_probe_height);
        } else if (!is_fast_tier && !is_unknown && peer.on_wire_blocks == 0 && fallback_tail_probe_height != -1) {
            const auto last_activity = std::max(peer.last_delivery_at, peer.last_tail_probe_at);
            if (now >= last_activity + m_config.tail_probe_interval) {
                RecordBlockRequested(id, fallback_tail_probe_height, now, static_cast<uint32_t>(std::min<uint64_t>(est_block, std::numeric_limits<uint32_t>::max())), /*hedged=*/false);
                peer.last_tail_probe_at = now;
                result.heights.push_back(fallback_tail_probe_height);
            }
        }
    }

    // Staller detection: this peer has capacity for more blocks and could not be assigned any
    // new block because the entire window is already stored or in flight, yet more blocks exist
    // beyond the window and another peer owns the lowest unstored block. Report the staller
    // even if this peer already holds a higher-height in-flight or hedged block.
    if (!any_needed_in_window && result.heights.empty() &&
        first_inflight_owner != -1 && first_inflight_owner != id &&
        peer_best_height > effective_window_end) {
        const int next_h = effective_window_end + 1;
        const bool next_already_stored = (is_stored_on_disk && is_stored_on_disk(next_h));
        const bool next_unservable = (next_h < peer.min_available_height) || (peer_cannot_serve && peer_cannot_serve(next_h));
        if (!next_already_stored && !next_unservable) {
            result.staller = first_inflight_owner;
        }
    }

    return result;
}

std::optional<PeerId> BlockDownloadScheduler::SelectSlowTempPeerToRotate(std::span<const PeerId> temp_peers, std::chrono::microseconds now) const
{
    double drain_bps = 0.0;
    double drain_blocks_ps = 0.0;
    std::chrono::microseconds best_peer_eta{std::chrono::microseconds::max()};
    int known_fast_peers = 0;
    ComputeDrainRates(drain_bps, drain_blocks_ps, best_peer_eta, known_fast_peers);

    if (known_fast_peers == 0) return std::nullopt;

    const uint64_t est_block = static_cast<uint64_t>(std::max(m_avg_block_bytes, MIN_EST_BLOCK_BYTES));
    PeerId worst_id = -1;
    std::chrono::microseconds worst_eta{0};

    for (PeerId id : temp_peers) {
        const auto it = m_peers.find(id);
        if (it == m_peers.end()) continue;
        const PeerState& peer = it->second;
        if (!peer.is_temp_ibd_helper) continue;
        if (peer.on_wire_blocks > 0) continue;
        if (now < peer.connected_at + TEMP_PEER_ROTATE_MIN_AGE) continue;

        // Rotate a temporary helper that has never delivered a block despite being connected
        // past the silent threshold, or whose single-block ETA is >= 10x the fast tier.
        if (peer.samples == 0) {
            if (now >= peer.connected_at + TEMP_PEER_SILENT_TIMEOUT) {
                return id;
            }
            continue;
        }

        const auto eta = SingleBlockEta(peer, est_block);
        if (eta >= best_peer_eta * 10 && eta > worst_eta) {
            worst_eta = eta;
            worst_id = id;
        }
    }

    if (worst_id != -1) return worst_id;
    return std::nullopt;
}

std::optional<BlockDownloadScheduler::PeerStats> BlockDownloadScheduler::GetPeerStats(PeerId id) const
{
    const auto it = m_peers.find(id);
    if (it == m_peers.end()) return std::nullopt;
    const PeerState& p = it->second;
    return PeerStats{
        .rtt = p.rtt,
        .ewma_delivery_time = p.ewma_delivery_time,
        .ewma_block_bytes = p.ewma_block_bytes,
        .samples = p.samples,
        .bytes_delivered = p.bytes_delivered,
        .on_wire_blocks = p.on_wire_blocks,
        .on_wire_bytes = p.on_wire_bytes,
        .bandwidth_bps = PeerBandwidthBps(p),
    };
}

BlockDownloadScheduler::SlotState BlockDownloadScheduler::GetSlotState(int height) const
{
    const Slot* slot = FindSlot(height);
    return slot ? slot->state : SlotState::EMPTY;
}

} // namespace node
