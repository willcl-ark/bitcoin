// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <coins.h>
#include <coinsdb_hashed.h>
#include <dbwrapper.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>
#include <test/fuzz/util.h>
#include <test/util/coins.h>
#include <test/util/random.h>
#include <uint256.h>
#include <util/byte_units.h>
#include <util/check.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t NUM_POOL_OUTPOINTS{96};

COutPoint MakePoolOutPoint(uint32_t idx)
{
    uint256 h;
    h.SetNull();
    h.data()[0] = static_cast<unsigned char>((idx * 37) & 0xFF);
    h.data()[1] = static_cast<unsigned char>((idx * 13) & 0xFF);
    h.data()[2] = static_cast<unsigned char>(idx & 0xFF);
    return COutPoint{Txid::FromUint256(h), idx % 5};
}

Coin ConsumeFuzzCoin(FuzzedDataProvider& provider, int height)
{
    const CAmount val = static_cast<CAmount>(provider.ConsumeIntegralInRange<uint32_t>(0, 1'000'000));
    const bool cb = provider.ConsumeBool();
    const uint8_t kind = provider.ConsumeIntegralInRange<uint8_t>(0, 4);
    CScript script;
    if (kind == 0) {
        script = CScript() << OP_TRUE;
    } else if (kind == 1) {
        script = CScript() << OP_0 << std::vector<unsigned char>(20, static_cast<unsigned char>(height & 0xFF));
    } else if (kind == 2) {
        script = CScript() << OP_1 << std::vector<unsigned char>(32, static_cast<unsigned char>(height & 0xFF));
    } else if (kind == 3) {
        script = CScript() << std::vector<unsigned char>(64, static_cast<unsigned char>(height & 0xFF)) << OP_DROP << OP_TRUE;
    } else {
        // Oversized script (> INLINE_SCRIPT_MAX = 512) to exercise blob storage and merging.
        const size_t blob_len = provider.ConsumeIntegralInRange<size_t>(513, 900);
        std::vector<unsigned char> raw(blob_len, static_cast<unsigned char>((height * 7) & 0xFF));
        script.assign(raw.begin(), raw.end());
    }
    return Coin{CTxOut{val, std::move(script)}, height, cb};
}

void VerifySnapshotCursor(
    CCoinsViewCursor& cursor,
    const std::map<COutPoint, Coin>& expected_map,
    const uint256& expected_tip)
{
    Assert(cursor.GetBestBlock() == expected_tip);
    std::map<COutPoint, Coin> seen;
    for (; cursor.Valid(); cursor.Next()) {
        COutPoint k;
        Coin v;
        Assert(cursor.GetKey(k));
        Assert(cursor.GetValue(v));
        Assert(seen.emplace(k, std::move(v)).second);
    }
    Assert(seen.size() == expected_map.size());
    for (const auto& [k, v] : expected_map) {
        auto it = seen.find(k);
        Assert(it != seen.end());
        Assert(it->second == v);
    }
}

} // namespace

/**
 * Differential oracle fuzz target comparing HashedCoinsViewDB (in-memory FileStore)
 * against CCoinsViewCache across L0 appends, L0 consolidation, L1 k-way merges,
 * >512 B script blobs, grouped streaming and ungrouped flushes, CompactFull(), and snapshot Cursor().
 */
FUZZ_TARGET(coinsdb_hashed)
{
    SeedRandomStateForTest(SeedRand::ZEROS);
    FuzzedDataProvider provider{buffer.data(), buffer.size()};

    const bool obfuscate = provider.ConsumeBool();
    coinsdb::HashedCoinsViewOptions opts;
    opts.min_l1_merge_bytes = 8 * 1024;
    opts.max_l0_runs = 3;
    opts.deterministic_keys = true;

    coinsdb::HashedCoinsViewDB db{
        DBParams{.path = "", .cache_bytes = 1_MiB, .memory_only = true, .wipe_data = true, .obfuscate = obfuscate},
        opts};
    CCoinsViewCache oracle{&CoinsViewEmpty::Get(), /*deterministic=*/true};
    std::map<COutPoint, Coin> oracle_map;

    std::unique_ptr<CCoinsViewCursor> held_cursor;
    std::map<COutPoint, Coin> held_cursor_expected;
    uint256 held_cursor_tip;

    uint256 tip{uint256::ONE};
    int height{1};

    LIMITED_WHILE(provider.remaining_bytes() > 0, 200)
    {
        CallOneOf(
            provider,
            [&] {
                // BatchWriteEntries with mixed writes (inline + blob), overwrites, duplicates, and erases.
                tip.data()[0] = static_cast<unsigned char>((height * 29) & 0xFF);
                tip.data()[1] = static_cast<unsigned char>((height >> 8) & 0xFF);
                if (tip.IsNull()) tip = uint256::ONE;

                const size_t n_ops = provider.ConsumeIntegralInRange<size_t>(0, 40);
                struct Op {
                    COutPoint outpoint;
                    Coin coin;
                    bool is_erase{false};
                };
                std::vector<Op> ops;
                ops.reserve(n_ops);
                for (size_t i = 0; i < n_ops && provider.remaining_bytes() > 0; ++i) {
                    const uint32_t idx = provider.ConsumeIntegralInRange<uint32_t>(0, NUM_POOL_OUTPOINTS - 1);
                    const COutPoint outpoint = MakePoolOutPoint(idx);
                    if (provider.ConsumeBool()) {
                        ops.push_back(Op{outpoint, Coin{}, true});
                    } else {
                        ops.push_back(Op{outpoint, ConsumeFuzzCoin(provider, height), false});
                    }
                }

                const bool grouped = provider.ConsumeBool();
                if (grouped) {
                    std::stable_sort(ops.begin(), ops.end(), [](const Op& a, const Op& b) noexcept {
                        return coinsdb::OutPointHasher::ShardForOutPoint(a.outpoint) <
                               coinsdb::OutPointHasher::ShardForOutPoint(b.outpoint);
                    });
                }

                db.BatchWriteEntries(ops.size(), oracle_map.size() + ops.size(), tip, [&](CoinsWriteSink& sink) {
                    for (const auto& op : ops) {
                        if (op.is_erase) {
                            sink.Erase(op.outpoint);
                        } else {
                            sink.Write(op.outpoint, op.coin);
                        }
                    }
                }, grouped);

                for (const auto& op : ops) {
                    if (op.is_erase) {
                        oracle.SpendCoin(op.outpoint);
                        oracle_map.erase(op.outpoint);
                    } else {
                        oracle.AddCoin(op.outpoint, Coin{op.coin}, /*possible_overwrite=*/true);
                        oracle_map[op.outpoint] = op.coin;
                    }
                }
                oracle.SetBestBlock(tip);
                ++height;

                Assert(db.GetBestBlock() == oracle.GetBestBlock());
                Assert(db.GetHeadBlocks().empty());
            },
            [&] {
                // Point lookups: compare GetCoin, PeekCoin, HaveCoin against oracle.
                const uint32_t idx = provider.ConsumeIntegralInRange<uint32_t>(0, NUM_POOL_OUTPOINTS + 16);
                const COutPoint outpoint = MakePoolOutPoint(idx);

                const auto db_coin = db.GetCoin(outpoint);
                const auto db_peek = db.PeekCoin(outpoint);
                const bool db_have = db.HaveCoin(outpoint);
                const auto ref_coin = oracle.GetCoin(outpoint);
                const bool ref_have = oracle.HaveCoin(outpoint);

                Assert(db_have == ref_have);
                Assert(db_coin.has_value() == ref_coin.has_value());
                Assert(db_peek.has_value() == ref_coin.has_value());
                if (ref_coin) {
                    Assert(*db_coin == *ref_coin);
                    Assert(*db_peek == *ref_coin);
                }
            },
            [&] {
                // Full compaction of L0 -> L1.
                db.CompactFull();
                Assert(db.GetBestBlock() == oracle.GetBestBlock());
                Assert(*Assert(db.GetDBProperty("hashed.l0-runs")) == "0");
            },
            [&] {
                // Capture or verify a snapshot cursor across flushes.
                if (!held_cursor) {
                    held_cursor = db.Cursor();
                    held_cursor_expected = oracle_map;
                    held_cursor_tip = oracle.GetBestBlock();
                } else {
                    VerifySnapshotCursor(*held_cursor, held_cursor_expected, held_cursor_tip);
                    held_cursor.reset();
                }
            });
    }

    if (held_cursor) {
        VerifySnapshotCursor(*held_cursor, held_cursor_expected, held_cursor_tip);
        held_cursor.reset();
    }

    // Final full cursor equivalence check against oracle.
    auto final_cursor = db.Cursor();
    Assert(final_cursor != nullptr);
    VerifySnapshotCursor(*final_cursor, oracle_map, oracle.GetBestBlock());
}
