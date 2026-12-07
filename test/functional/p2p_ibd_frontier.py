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

IBD_FRONTIER_WINDOW = 64
NUM_BLOCKS = 200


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


class IBDFrontierTest(BitcoinTestFramework):
    def set_test_params(self):
        self.setup_clean_chain = True
        self.num_nodes = 1

    def run_test(self):
        self.test_frontier_assignment()
        self.test_frontier_hedging()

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

        self.log.info("Connect a fast peer and measure its delivery speed on block 1")
        fast_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=0, connection_type="outbound-full-relay")
        fast_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(fast_peer.outstanding()) > 0)
        first_fast = fast_peer.deliver_one(blocks)
        assert_greater_than(IBD_FRONTIER_WINDOW + 1, height_of[first_fast])
        self.wait_until(lambda: node.getblockcount() == 1)
        fast_peer.sync_with_ping()

        self.log.info("Connect a second unmeasured peer and verify it is probed in the tail")
        slow_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=1, connection_type="outbound-full-relay")
        slow_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(slow_peer.outstanding()) > 0)
        tip = node.getblockcount()
        probe_hash = slow_peer.outstanding()[0]
        assert_greater_than(height_of[probe_hash], tip + IBD_FRONTIER_WINDOW)

        self.log.info("Deliver slowly from the second peer and verify it stays in the tail")
        self.mocktime += 2
        node.setmocktime(self.mocktime)
        slow_peer.deliver_one(blocks)
        slow_peer.sync_with_ping()
        self.wait_until(lambda: len(slow_peer.outstanding()) > 0)
        tip = node.getblockcount()
        next_slow_hash = slow_peer.outstanding()[0]
        assert_greater_than(height_of[next_slow_hash], tip + IBD_FRONTIER_WINDOW)

        self.log.info("Verify the fast peer received frontier blocks")
        with p2p_lock:
            fast_heights = [height_of[h] for h in fast_peer.requested]
        assert any(h <= IBD_FRONTIER_WINDOW for h in fast_heights), fast_heights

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

        # First peer claims the next frontier block and never delivers it.
        staller = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=0, connection_type="outbound-full-relay")
        staller.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: ordered_hashes[0] in staller.outstanding())

        # Second peer delivers the remaining blocks immediately so it is measured fast and idle.
        fast_peer = node.add_outbound_p2p_connection(ControlledPeer(), p2p_idx=1, connection_type="outbound-full-relay")
        fast_peer.send_and_ping(msg_headers(headers))
        self.wait_until(lambda: len(fast_peer.outstanding()) > 0)
        while fast_peer.outstanding():
            fast_peer.deliver_one(blocks)
            fast_peer.sync_with_ping()

        # The first block is still withheld by staller, so tip has not advanced yet.
        assert_equal(node.getblockcount(), initial_height)
        assert ordered_hashes[0] not in fast_peer.requested

        # After IBD_HEDGE_MIN_DELAY (1s), fast_peer hedges the frontier block.
        with node.assert_debug_log(expected_msgs=["Hedging frontier block"]):
            self.mocktime += 2
            node.setmocktime(self.mocktime)
            fast_peer.sync_with_ping()
            self.wait_until(lambda: ordered_hashes[0] in fast_peer.outstanding())

        fast_peer.deliver_one(blocks)
        self.wait_until(lambda: node.getblockcount() == initial_height + hedge_blocks_count)
        assert staller.is_connected


if __name__ == '__main__':
    IBDFrontierTest(__file__).main()
