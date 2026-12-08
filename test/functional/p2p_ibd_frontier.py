#!/usr/bin/env python3
# Copyright (c) 2026-present The Bitcoin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Test frontier-aware IBD block assignment and proactive frontier hedging."""

import time

from test_framework.blocktools import (
    TIME_GENESIS_BLOCK,
    create_block,
    create_coinbase,
)
from test_framework.messages import (
    CBlockHeader,
    MSG_BLOCK,
    MSG_TYPE_MASK,
    msg_block,
    msg_headers,
    msg_pong,
)
from test_framework.p2p import (
    P2PInterface,
    p2p_lock,
)
from test_framework.test_framework import BitcoinTestFramework
from test_framework.util import (
    assert_equal,
    assert_greater_than,
)

IBD_FRONTIER_WINDOW = 256
NUM_BLOCKS = 350


class ControlledPeer(P2PInterface):
    def __init__(self):
        super().__init__()
        self.requested = []
        self.delivered = 0

    def on_getdata(self, message):
        for inv in message.inv:
            if (inv.type & MSG_TYPE_MASK) == MSG_BLOCK:
                self.requested.append(inv.hash)

    def outstanding(self):
        with p2p_lock:
            return list(self.requested[self.delivered:])

    def deliver_one(self, blocks):
        with p2p_lock:
            h = self.requested[self.delivered]
            self.delivered += 1
        self.send_without_ping(msg_block(blocks[h]))
        return h


class DelayedPongPeer(P2PInterface):
    def __init__(self, delay_pong=False):
        super().__init__()
        self.delay_pong = delay_pong
        self.pending_ping_nonces = []
        self.getheaders_count = 0

    def on_ping(self, message):
        if self.delay_pong:
            self.pending_ping_nonces.append(message.nonce)
        else:
            super().on_ping(message)

    def on_getheaders(self, message):
        self.getheaders_count += 1

    def flush_pongs(self):
        with p2p_lock:
            nonces = list(self.pending_ping_nonces)
            self.pending_ping_nonces.clear()
        for nonce in nonces:
            self.send_without_ping(msg_pong(nonce))


class IBDFrontierTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def run_test(self):
        self.test_latency_aware_headers_sync()
        self.test_frontier_assignment()
        self.test_frontier_hedging()
        self.test_hedge_disconnect_cleanup()
        self.test_slow_peer_pause()
        self.test_rotate_slow_extra_block_relay()

    def test_latency_aware_headers_sync(self):
        self.log.info("Test latency-aware initial headers sync starts on a much lower-RTT peer")
        node = self.nodes[0]
        self.mocktime = int(time.time())
        node.setmocktime(self.mocktime)

        # First outbound peer starts initial headers sync and measures 1s ping (> 60ms).
        slow_sync = node.add_outbound_p2p_connection(DelayedPongPeer(delay_pong=True), p2p_idx=0, connection_type="outbound-full-relay")
        self.wait_until(lambda: slow_sync.getheaders_count >= 1)
        self.wait_until(lambda: len(slow_sync.pending_ping_nonces) >= 1)
        self.mocktime += 1
        node.setmocktime(self.mocktime)
        slow_sync.flush_pongs()
        slow_sync.sync_with_ping()

        # A second peer with similar 1s latency must NOT duplicate initial headers sync.
        also_slow = node.add_outbound_p2p_connection(DelayedPongPeer(delay_pong=True), p2p_idx=1, connection_type="outbound-full-relay")
        self.wait_until(lambda: len(also_slow.pending_ping_nonces) >= 1)
        self.mocktime += 1
        node.setmocktime(self.mocktime)
        also_slow.flush_pongs()
        also_slow.sync_with_ping()
        assert_equal(also_slow.getheaders_count, 0)

        # A much lower-RTT peer (0s on frozen mocktime < 1s/2) DOES start initial headers sync.
        fast_sync = node.add_outbound_p2p_connection(DelayedPongPeer(delay_pong=False), p2p_idx=2, connection_type="outbound-full-relay")
        fast_sync.sync_with_ping()
        self.wait_until(lambda: fast_sync.getheaders_count >= 1)
        node.disconnect_p2ps()
        self.restart_node(0)

    def test_frontier_assignment(self):
        node = self.nodes[0]
        self.mocktime = int(time.time())
        node.setmocktime(self.mocktime)

        blocks = {}
        height_of = {}
        prev_hash = int(node.getbestblockhash(), 16)
        headers = []
        for height in range(1, NUM_BLOCKS + 1):
            block = create_block(prev_hash, create_coinbase(height), ntime=TIME_GENESIS_BLOCK + height)
            block.solve()
            blocks[block.hash_int] = block
            height_of[block.hash_int] = height
            headers.append(CBlockHeader(block))
            prev_hash = block.hash_int

        self.log.info("Connect a fast peer with 1s delivery so it holds only 3 frontier blocks, leaving 5..65 open")
        fast_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=0, connection_type="outbound-full-relay")
        fast_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(fast_peer.outstanding()) > 0)
        self.mocktime += 1
        node.setmocktime(self.mocktime)
        first_fast = fast_peer.deliver_one(blocks)
        assert_equal(height_of[first_fast], 1)
        self.wait_until(lambda: node.getblockcount() == 1)
        fast_peer.sync_with_ping()
        # With 1s delivery time, BlocksToAskFor() == 1 + 2s/1s == 3 (heights 2..4), leaving 5..65 unrequested.
        self.wait_until(lambda: len(fast_peer.outstanding()) == 3)
        fast_peer.sync_with_ping()
        assert_equal(len(fast_peer.outstanding()), 3)

        self.log.info("Connect a second peer, measure it as slow (4s), and verify it skips unrequested frontier heights 6..65")
        slow_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=1, connection_type="outbound-full-relay")
        slow_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(slow_peer.outstanding()) > 0)
        self.mocktime += 4
        node.setmocktime(self.mocktime)
        slow_peer.deliver_one(blocks)
        slow_peer.sync_with_ping()
        self.wait_until(lambda: len(slow_peer.outstanding()) > 0)
        tip = node.getblockcount()
        next_slow_hash = slow_peer.outstanding()[0]
        assert_greater_than(height_of[next_slow_hash], tip + IBD_FRONTIER_WINDOW)

        self.log.info("Verify the fast peer received frontier blocks while slow peer jumped to the tail")
        with p2p_lock:
            fast_heights = [height_of[h] for h in fast_peer.requested]
        assert all(h <= IBD_FRONTIER_WINDOW for h in fast_heights), fast_heights

    def test_frontier_hedging(self):
        self.log.info("Test proactive hedging of a slow frontier block well before the 1024-block stall window")
        self.restart_node(0)
        node = self.nodes[0]
        self.mocktime = int(time.time())
        node.setmocktime(self.mocktime)

        hedge_blocks_count = 10
        blocks = {}
        ordered_hashes = []
        initial_height = node.getblockcount()
        prev_hash = int(node.getbestblockhash(), 16)
        block_time = node.getblock(node.getbestblockhash())["time"] + 1
        headers = []
        for offset in range(1, hedge_blocks_count + 1):
            height = initial_height + offset
            block = create_block(prev_hash, create_coinbase(height), ntime=block_time + offset)
            block.solve()
            blocks[block.hash_int] = block
            ordered_hashes.append(block.hash_int)
            headers.append(CBlockHeader(block))
            prev_hash = block.hash_int

        # Measure slow_peer (1s) on block 0 and fast_peer (1us) on block 1 before starting the stallers.
        slow_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=0, connection_type="outbound-full-relay")
        slow_peer.send_and_ping(msg_headers(headers[:1]))
        self.wait_until(lambda: ordered_hashes[0] in slow_peer.outstanding())
        self.mocktime += 1
        node.setmocktime(self.mocktime)
        slow_peer.deliver_one(blocks)
        self.wait_until(lambda: node.getblockcount() == initial_height + 1)
        slow_peer.sync_with_ping()

        fast_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=1, connection_type="outbound-full-relay")
        fast_peer.send_and_ping(msg_headers(headers[:2]))
        self.wait_until(lambda: ordered_hashes[1] in fast_peer.outstanding())
        fast_peer.deliver_one(blocks)
        self.wait_until(lambda: node.getblockcount() == initial_height + 2)
        fast_peer.sync_with_ping()

        # Two stalling peers each claim one of the next frontier blocks at the current mocktime.
        staller_a = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=2, connection_type="outbound-full-relay")
        staller_a.send_and_ping(msg_headers(headers[:3]))
        self.wait_until(lambda: ordered_hashes[2] in staller_a.outstanding())

        staller_b = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=3, connection_type="outbound-full-relay")
        staller_b.send_and_ping(msg_headers(headers[:4]))
        self.wait_until(lambda: ordered_hashes[3] in staller_b.outstanding())

        # fast_peer drains the remaining blocks immediately while both frontier blocks remain withheld.
        fast_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(fast_peer.outstanding()) > 0)
        while fast_peer.outstanding():
            fast_peer.deliver_one(blocks)
            fast_peer.sync_with_ping()

        # Give slow_peer the full header chain so it sees the entire frontier.
        slow_peer.send_and_ping(msg_headers(headers))

        assert_equal(node.getblockcount(), initial_height + 2)
        assert ordered_hashes[2] not in fast_peer.requested
        assert ordered_hashes[3] not in fast_peer.requested

        # After 5s (> 4 * slow_peer delivery), fast_peer hedges block 2 (filling its 1-hedge slot),
        # while slow_peer must NOT steal the hedge slot for block 3.
        with node.assert_debug_log(expected_msgs=["Hedging frontier block"]):
            self.mocktime += 5
            node.setmocktime(self.mocktime)
            fast_peer.sync_with_ping()
            self.wait_until(lambda: ordered_hashes[2] in fast_peer.outstanding())
            slow_peer.sync_with_ping()
        assert ordered_hashes[3] not in slow_peer.requested
        assert ordered_hashes[3] not in fast_peer.requested

        # Once fast_peer delivers block 2, its hedge slot opens and it hedges block 3.
        fast_peer.deliver_one(blocks)
        self.wait_until(lambda: node.getblockcount() == initial_height + 3)
        fast_peer.sync_with_ping()
        self.wait_until(lambda: ordered_hashes[3] in fast_peer.outstanding())
        fast_peer.deliver_one(blocks)
        self.wait_until(lambda: node.getblockcount() == initial_height + hedge_blocks_count)
        assert staller_a.is_connected
        assert staller_b.is_connected

    def test_hedge_disconnect_cleanup(self):
        self.log.info("Test that disconnecting peers with open hedges releases m_hedges_in_flight")
        self.restart_node(0)
        node = self.nodes[0]
        self.mocktime = int(time.time())
        node.setmocktime(self.mocktime)

        num_blocks = 12
        blocks = {}
        ordered_hashes = []
        initial_height = node.getblockcount()
        prev_hash = int(node.getbestblockhash(), 16)
        block_time = node.getblock(node.getbestblockhash())["time"] + 1
        headers = []
        for offset in range(1, num_blocks + 1):
            height = initial_height + offset
            block = create_block(prev_hash, create_coinbase(height), ntime=block_time + offset)
            block.solve()
            blocks[block.hash_int] = block
            ordered_hashes.append(block.hash_int)
            headers.append(CBlockHeader(block))
            prev_hash = block.hash_int

        staller = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=0, connection_type="outbound-full-relay")
        staller.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: ordered_hashes[0] in staller.outstanding())

        # More than MAX_CONCURRENT_HEDGES (4) peers hedge in turn and disconnect with the hedge open.
        for i in range(6):
            hedger = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=i + 1, connection_type="outbound-full-relay")
            hedger.send_and_ping(msg_headers(headers))
            self.wait_until(lambda: len(hedger.outstanding()) > 0)
            # Deliver one non-stalled block immediately so hedger is measured fast.
            hedger.deliver_one(blocks)
            hedger.sync_with_ping()
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            hedger.sync_with_ping()
            self.wait_until(lambda: ordered_hashes[0] in hedger.outstanding())
            hedger.peer_disconnect()
            hedger.wait_for_disconnect()
            self.wait_until(lambda: len(node.getpeerinfo()) == 1)

        node.disconnect_p2ps()

    def test_slow_peer_pause(self):
        self.log.info("Test temporarily pausing slow IBD peers without disconnecting them")
        self.restart_node(0)
        node = self.nodes[0]
        self.mocktime = int(time.time())
        node.setmocktime(self.mocktime)

        num_blocks = 600
        blocks = {}
        initial_height = node.getblockcount()
        prev_hash = int(node.getbestblockhash(), 16)
        block_time = node.getblock(node.getbestblockhash())["time"] + 1
        headers = []
        for offset in range(1, num_blocks + 1):
            height = initial_height + offset
            block = create_block(prev_hash, create_coinbase(height), ntime=block_time + offset)
            block.solve()
            blocks[block.hash_int] = block
            headers.append(CBlockHeader(block))
            prev_hash = block.hash_int

        # Measure 4 fast peers (1us on frozen clock); 4 * 128 = 512 blocks requested, leaving 88 open.
        fast_peers = []
        for i in range(4):
            peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=i, connection_type="outbound-full-relay")
            peer.send_and_ping(msg_headers(headers))
            self.wait_until(lambda p=peer: len(p.outstanding()) > 0)
            peer.deliver_one(blocks)
            peer.sync_with_ping()
            self.wait_until(lambda p=peer: len(p.outstanding()) > 1)
            fast_peers.append(peer)

        # Connect a slow peer (2s delivery), confirm it is paused without disconnecting.
        slow_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=4, connection_type="outbound-full-relay")
        slow_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(slow_peer.outstanding()) == 1)
        with node.assert_debug_log(expected_msgs=["Pausing IBD block requests from slow peer"]):
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            slow_peer.deliver_one(blocks)
            slow_peer.sync_with_ping()
        assert slow_peer.is_connected
        assert_equal(len(slow_peer.outstanding()), 0)

        # Dropping below 4 fast peers immediately unpauses the slow peer before the cooldown expires.
        fast_peers[-1].peer_disconnect()
        fast_peers[-1].wait_for_disconnect()
        self.wait_until(lambda: len(node.getpeerinfo()) == 4)
        slow_peer.sync_with_ping()
        self.wait_until(lambda: len(slow_peer.outstanding()) > 0)

        # Re-add a 4th fast peer and complete the slow peer's block; pause resumes until cooldown ends.
        fourth_fast = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=5, connection_type="outbound-full-relay")
        fourth_fast.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(fourth_fast.outstanding()) > 0)
        fourth_fast.deliver_one(blocks)
        fourth_fast.sync_with_ping()
        self.mocktime += 2
        node.setmocktime(self.mocktime)
        while slow_peer.outstanding():
            slow_peer.deliver_one(blocks)
        slow_peer.sync_with_ping()
        assert slow_peer.is_connected
        assert_equal(len(slow_peer.outstanding()), 0)

        # After the initial 60s cooldown, a second slow probe backs off to 120s.
        self.mocktime += 61
        node.setmocktime(self.mocktime)
        slow_peer.sync_with_ping()
        self.wait_until(lambda: len(slow_peer.outstanding()) == 1)
        with node.assert_debug_log(expected_msgs=["for 120s"]):
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            slow_peer.deliver_one(blocks)
            slow_peer.sync_with_ping()
        assert slow_peer.is_connected
        assert_equal(len(slow_peer.outstanding()), 0)

        # Still paused after 61s of the 120s backoff, then probed and rejoins once fast after 122s.
        self.mocktime += 61
        node.setmocktime(self.mocktime)
        slow_peer.sync_with_ping()
        assert_equal(len(slow_peer.outstanding()), 0)

        self.mocktime += 61
        node.setmocktime(self.mocktime)
        slow_peer.sync_with_ping()
        self.wait_until(lambda: len(slow_peer.outstanding()) == 1)
        slow_peer.deliver_one(blocks)
        slow_peer.sync_with_ping()
        self.wait_until(lambda: len(slow_peer.outstanding()) > 1)
        assert slow_peer.is_connected

        node.disconnect_p2ps()

    def test_rotate_slow_extra_block_relay(self):
        self.log.info("Test that only slow extra IBD block-relay peers rotate, never base block-relay or full-relay peers")
        self.restart_node(0)
        node = self.nodes[0]
        self.mocktime = int(time.time())
        node.setmocktime(self.mocktime)

        # Populate addrman above IBD_EXTRA_PEER_ROTATE_MIN_ADDRMAN (32).
        for i in range(40):
            node.addpeeraddress(f"1.{i + 1}.0.1", 8333)

        blocks = {}
        initial_height = node.getblockcount()
        prev_hash = int(node.getbestblockhash(), 16)
        block_time = node.getblock(node.getbestblockhash())["time"] + 1
        headers = []
        for offset in range(1, 600):
            height = initial_height + offset
            block = create_block(prev_hash, create_coinbase(height), ntime=block_time + offset)
            block.solve()
            blocks[block.hash_int] = block
            headers.append(CBlockHeader(block))
            prev_hash = block.hash_int

        # Connect 4 fast full-relay peers.
        fast_peers = []
        for i in range(4):
            p = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=i, connection_type="outbound-full-relay")
            p.send_and_ping(msg_headers(headers))
            self.wait_until(lambda p=p: len(p.outstanding()) > 0)
            p.deliver_one(blocks)
            p.sync_with_ping()
            fast_peers.append(p)

        # Connect 2 base block-relay-only peers (oldest, must remain protected).
        base_br = []
        for i in range(2):
            self.mocktime += 1
            node.setmocktime(self.mocktime)
            p = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=4 + i, connection_type="block-relay-only")
            p.send_and_ping(msg_headers(headers))
            self.wait_until(lambda p=p: len(p.outstanding()) > 0)
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            p.deliver_one(blocks)
            p.sync_with_ping()
            base_br.append(p)

        # Connect 2 extra IBD block-relay-only peers (newer, eligible for rotation once >= 90s old).
        extra_br = []
        for i in range(2):
            self.mocktime += 1
            node.setmocktime(self.mocktime)
            p = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=6 + i, connection_type="block-relay-only")
            p.send_and_ping(msg_headers(headers))
            self.wait_until(lambda p=p: len(p.outstanding()) > 0)
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            p.deliver_one(blocks)
            p.sync_with_ping()
            extra_br.append(p)

        # Advance past 90s min age with all 4 fast peers still active.
        self.mocktime += 95
        node.setmocktime(self.mocktime)
        # Base block-relay peers must remain connected; exactly one extra peer rotates per 60s cooldown.
        for p in base_br:
            p.sync_with_ping()
            if p.outstanding():
                self.mocktime += 2
                node.setmocktime(self.mocktime)
                while p.outstanding():
                    p.deliver_one(blocks)
                p.sync_with_ping()
        for p in extra_br:
            try:
                p.sync_with_ping()
            except (AssertionError, OSError):
                continue
            if p.is_connected and p.outstanding():
                self.mocktime += 2
                node.setmocktime(self.mocktime)
                while p.outstanding():
                    p.deliver_one(blocks)
                try:
                    p.sync_with_ping()
                except (AssertionError, OSError):
                    pass

        self.wait_until(lambda: sum(1 for p in extra_br if not p.is_connected) == 1)
        assert all(p.is_connected for p in fast_peers)
        assert all(p.is_connected for p in base_br)

        # Remaining extra peer is protected by the 60s global rotation cooldown, then rotates after +61s.
        remaining = next(p for p in extra_br if p.is_connected)
        remaining.sync_with_ping()
        assert remaining.is_connected

        self.mocktime += 61
        node.setmocktime(self.mocktime)
        try:
            remaining.sync_with_ping()
        except (AssertionError, OSError):
            pass
        if remaining.is_connected and remaining.outstanding():
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            while remaining.outstanding():
                remaining.deliver_one(blocks)
        remaining.wait_for_disconnect()
        assert all(p.is_connected for p in fast_peers)
        assert all(p.is_connected for p in base_br)
        node.disconnect_p2ps()


if __name__ == '__main__':
    IBDFrontierTest(__file__).main()
