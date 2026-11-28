// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <coins.h>
#include <coins_sharded.h>
#include <coinsdb_hashed.h>
#include <coinsdb_io.h>
#include <coinsdb_table.h>
#include <dbwrapper.h>
#include <kernel/cs_main.h>
#include <primitives/transaction.h>
#include <script/script.h>
#include <sync.h>
#include <test/util/coins.h>
#include <test/util/setup_common.h>
#include <txdb.h>
#include <uint256.h>
#include <util/byte_units.h>
#include <util/fs.h>
#include <util/strencodings.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

COutPoint MakeOutPoint(FastRandomContext& rng, uint32_t vout = 0)
{
    return COutPoint{Txid::FromUint256(rng.rand256()), vout};
}

Coin MakeTestCoin(FastRandomContext& rng, size_t script_size = 25, int height = 100, bool coinbase = false)
{
    CScript script;
    if (script_size == 25) {
        script = CScript() << OP_DUP << OP_HASH160 << rng.randbytes(20) << OP_EQUALVERIFY << OP_CHECKSIG;
    } else if (script_size == 34) {
        script = CScript() << OP_1 << rng.randbytes(32);
    } else if (script_size > 0) {
        std::vector<unsigned char> raw(script_size, static_cast<unsigned char>(rng.randbits(8)));
        script.assign(raw.begin(), raw.end());
    }
    const CAmount val = static_cast<CAmount>(rng.randrange(1'000'000'000) + 1);
    return Coin{CTxOut{val, std::move(script)}, height, coinbase};
}

std::map<COutPoint, Coin> DrainCursor(CCoinsViewCursor& cursor)
{
    std::map<COutPoint, Coin> out;
    for (; cursor.Valid(); cursor.Next()) {
        COutPoint key;
        Coin coin;
        BOOST_REQUIRE(cursor.GetKey(key));
        BOOST_REQUIRE(cursor.GetValue(coin));
        BOOST_REQUIRE(out.emplace(key, std::move(coin)).second);
    }
    return out;
}

void VerifyMatchesOracle(const coinsdb::HashedCoinsViewDB& db, const std::map<COutPoint, Coin>& oracle, const uint256& expected_tip)
{
    BOOST_CHECK_EQUAL(db.GetBestBlock().GetHex(), expected_tip.GetHex());
    BOOST_CHECK(db.GetHeadBlocks().empty());

    for (const auto& [op, coin] : oracle) {
        BOOST_CHECK(db.HaveCoin(op));
        const auto got = db.GetCoin(op);
        BOOST_REQUIRE(got.has_value());
        BOOST_CHECK_EQUAL(*got, coin);
        const auto peeked = db.PeekCoin(op);
        BOOST_REQUIRE(peeked.has_value());
        BOOST_CHECK_EQUAL(*peeked, coin);
    }

    auto cursor = db.Cursor();
    BOOST_REQUIRE(cursor != nullptr);
    BOOST_CHECK_EQUAL(cursor->GetBestBlock().GetHex(), expected_tip.GetHex());
    const auto scanned = DrainCursor(*cursor);
    BOOST_CHECK_EQUAL(scanned.size(), oracle.size());
    for (const auto& [op, coin] : oracle) {
        auto it = scanned.find(op);
        BOOST_REQUIRE(it != scanned.end());
        BOOST_CHECK_EQUAL(it->second, coin);
    }
}

void FlipBitInFile(const fs::path& path, uint64_t offset)
{
    std::fstream f(path.std_path(), std::ios::in | std::ios::out | std::ios::binary);
    BOOST_REQUIRE(f.is_open());
    f.seekg(static_cast<std::streamoff>(offset));
    char byte{0};
    f.read(&byte, 1);
    BOOST_REQUIRE(f.good());
    byte ^= 0x01;
    f.seekp(static_cast<std::streamoff>(offset));
    f.write(&byte, 1);
    f.flush();
    BOOST_REQUIRE(f.good());
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(coinsdb_hashed_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(page_index_interpolation_and_l0_shard_ranges)
{
    // Test interpolation search on a realistic uniform index (~2,000 pages) and on edge/tie cases.
    coinsdb::PageIndex idx;
    std::vector<uint64_t> first_hashes;
    first_hashes.reserve(2048);
    for (size_t i = 0; i < 2048; ++i) {
        first_hashes.push_back(m_rng.rand64());
    }
    std::sort(first_hashes.begin(), first_hashes.end());
    for (uint64_t h : first_hashes) {
        idx.Append(h);
    }
    BOOST_CHECK_EQUAL(idx.NumPages(), 2048U);

    // Key strictly smaller than page 0's 48-bit prefix yields empty range (zero I/O miss).
    if ((first_hashes[0] >> 16) > 0) {
        const uint64_t below = ((first_hashes[0] >> 16) - 1) << 16;
        const auto [lo, hi] = idx.FindCandidatePages(below);
        BOOST_CHECK_EQUAL(lo, hi);
    }

    // Every page's first hash and intermediate hashes must land inside FindCandidatePages().
    for (uint32_t p = 0; p < idx.NumPages(); ++p) {
        const auto [lo, hi] = idx.FindCandidatePages(first_hashes[p]);
        BOOST_CHECK_LE(lo, p);
        BOOST_CHECK_GT(hi, p);
        if (p + 1 < idx.NumPages() && first_hashes[p] + 1 < first_hashes[p + 1]) {
            const uint64_t mid_h = first_hashes[p] + (first_hashes[p + 1] - first_hashes[p]) / 2;
            const auto [mlo, mhi] = idx.FindCandidatePages(mid_h);
            BOOST_CHECK_LE(mlo, p);
            BOOST_CHECK_GT(mhi, p);
        }
    }

    // Explicit 48-bit prefix collision test: pages 1 and 2 share prefix48 = 0x1000.
    coinsdb::PageIndex tie_idx;
    tie_idx.Append(uint64_t{0x0500ULL} << 16);
    tie_idx.Append((uint64_t{0x1000ULL} << 16) | 0x0010ULL);
    tie_idx.Append((uint64_t{0x1000ULL} << 16) | 0x00F0ULL);
    tie_idx.Append(uint64_t{0x2000ULL} << 16);
    {
        // Looking up prefix 0x1000 must cover pages 0, 1, and 2 (tail of page 0 + colliding pages 1..2).
        const auto [lo, hi] = tie_idx.FindCandidatePages((uint64_t{0x1000ULL} << 16) | 0x0001ULL);
        BOOST_CHECK_EQUAL(lo, 0U);
        BOOST_CHECK_EQUAL(hi, 3U);
    }
    {
        // Non-colliding key between 0x1000 and 0x2000 probes strictly 1 page (page 2).
        const auto [lo, hi] = tie_idx.FindCandidatePages(uint64_t{0x1500ULL} << 16);
        BOOST_CHECK_EQUAL(lo, 2U);
        BOOST_CHECK_EQUAL(hi, 3U);
    }

    // Verify FindL0ShardPageRange covers every hash belonging to each shard.
    for (uint32_t p = 0; p < idx.NumPages(); ++p) {
        const uint32_t shard = coinsdb::OutPointHasher::ShardForHash(first_hashes[p]);
        const auto [slo, shi] = idx.FindL0ShardPageRange(shard);
        BOOST_CHECK_LE(slo, p);
        BOOST_CHECK_GT(shi, p);
    }
}

BOOST_AUTO_TEST_CASE(sorted_page_packing_and_kway_merge)
{
    auto store = coinsdb::MakeMemoryFileStore();
    const coinsdb::OutPointHasher hasher{m_rng.rand64(), m_rng.rand64()};
    std::array<std::byte, 16> obf_key{};
    for (size_t i = 0; i < 16; ++i) obf_key[i] = std::byte{static_cast<unsigned char>(i + 1)};

    // Pack 350 entries (~25 KiB) across multiple tightly packed 4 KiB sorted pages.
    coinsdb::FlatBatch ops;
    std::map<COutPoint, Coin> oracle;
    for (int i = 0; i < 350; ++i) {
        const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 7));
        Coin coin = MakeTestCoin(m_rng, 25, 100 + i, (i % 13) == 0);
        ops.AddWrite(hasher.Hash(op), op, coin);
        oracle[op] = coin;
    }

    coinsdb::MergeParams mp;
    mp.store = store;
    mp.output_filename = "l0_g0000000000000001.ht";
    mp.target_shard = coinsdb::ALL_SHARDS;
    mp.generation = 1;
    mp.hasher = hasher;
    mp.obfuscation_key = obf_key;
    mp.keep_tombstones = true;
    mp.build_bloom = true;

    std::string err;
    auto tbl = coinsdb::MergeShard(mp, ops, err);
    BOOST_REQUIRE_MESSAGE(tbl != nullptr, err);
    BOOST_CHECK_GT(tbl->Header().num_pages, 3U);
    BOOST_CHECK_EQUAL(tbl->Index().NumPages(), tbl->Header().num_pages);
    BOOST_CHECK_EQUAL(tbl->Header().entry_count, 350U);
    BOOST_CHECK_EQUAL(tbl->Header().live_count, 350U);

    for (const auto& [op, coin] : oracle) {
        const auto res = tbl->Lookup(op, hasher.Hash(op), /*need_coin=*/true);
        BOOST_REQUIRE(res.status == coinsdb::LookupStatus::LIVE);
        BOOST_CHECK_EQUAL(res.coin, coin);
    }
    const COutPoint missing = MakeOutPoint(m_rng, 99);
    BOOST_CHECK(tbl->Lookup(missing, hasher.Hash(missing)).status == coinsdb::LookupStatus::NOT_FOUND);

    // K-way merge updating 70 entries and deleting 90 entries (dropping tombstones).
    coinsdb::FlatBatch ops2;
    size_t idx{0};
    for (auto it = oracle.begin(); it != oracle.end(); ++idx) {
        if (idx < 90) {
            ops2.AddErase(hasher.Hash(it->first), it->first);
            it = oracle.erase(it);
        } else if (idx < 160) {
            Coin updated = MakeTestCoin(m_rng, 34, 500 + static_cast<int>(idx), false);
            ops2.AddWrite(hasher.Hash(it->first), it->first, updated);
            it->second = updated;
            ++it;
        } else {
            ++it;
        }
    }

    coinsdb::MergeParams mp2;
    mp2.store = store;
    mp2.output_filename = "l0_g0000000000000002.ht";
    mp2.target_shard = coinsdb::ALL_SHARDS;
    mp2.generation = 2;
    mp2.hasher = hasher;
    mp2.obfuscation_key = obf_key;
    mp2.inputs = {tbl};
    mp2.keep_tombstones = false;
    mp2.build_bloom = false;

    auto tbl2 = coinsdb::MergeShard(mp2, ops2, err);
    BOOST_REQUIRE_MESSAGE(tbl2 != nullptr, err);
    BOOST_CHECK_EQUAL(tbl2->Header().entry_count, oracle.size());
    BOOST_CHECK_EQUAL(tbl2->Header().live_count, oracle.size());
    BOOST_CHECK_LT(tbl2->Header().num_pages, tbl->Header().num_pages);

    for (const auto& [op, coin] : oracle) {
        const auto res = tbl2->Lookup(op, hasher.Hash(op), /*need_coin=*/true);
        BOOST_REQUIRE(res.status == coinsdb::LookupStatus::LIVE);
        BOOST_CHECK_EQUAL(res.coin, coin);
    }
}

BOOST_AUTO_TEST_CASE(oversized_script_blobs_and_obfuscation)
{
    const fs::path db_path = m_args.GetDataDirBase() / "hashed_blobs_test";
    const uint256 block1 = m_rng.rand256();
    const std::string marker = "UNIQUE_UNOBFUSCATED_SCRIPT_MARKER_9876543210";

    std::map<COutPoint, Coin> oracle;
    for (size_t sz : {size_t{0}, size_t{25}, size_t{34}, size_t{512}, size_t{513}, size_t{2048}, size_t{9500}}) {
        const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(sz));
        CScript script;
        if (sz >= marker.size()) {
            std::vector<unsigned char> raw(sz, 0x42);
            std::memcpy(raw.data() + (sz - marker.size()) / 2, marker.data(), marker.size());
            script.assign(raw.begin(), raw.end());
        } else {
            std::vector<unsigned char> raw(sz, 0x51);
            script.assign(raw.begin(), raw.end());
        }
        oracle[op] = Coin{CTxOut{123456 + static_cast<CAmount>(sz), std::move(script)}, 42, sz == 513};
    }

    {
        coinsdb::HashedCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true, .obfuscate = true}};
        db.BatchWriteEntries(oracle.size(), oracle.size(), block1, [&](CoinsWriteSink& sink) {
            for (const auto& [op, coin] : oracle) {
                sink.Write(op, coin);
            }
        });
        VerifyMatchesOracle(db, oracle, block1);

        // Compact into L1 so blobs are copied across files and verify again.
        db.CompactFull();
        VerifyMatchesOracle(db, oracle, block1);
    }

    // Verify plaintext marker does not appear raw in any file on disk.
    for (const auto& entry : fs::directory_iterator(db_path)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream f(entry.path(), std::ios::binary);
        std::string contents((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        BOOST_CHECK_MESSAGE(contents.find(marker) == std::string::npos,
                            strprintf("Found unobfuscated marker in %s", fs::PathToString(entry.path())));
    }

    // Reopen from disk and verify all inline and blob scripts round-trip cleanly.
    {
        coinsdb::HashedCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = false, .obfuscate = true}};
        VerifyMatchesOracle(db, oracle, block1);
    }
}

BOOST_AUTO_TEST_CASE(crc32c_corruption_detection)
{
    const fs::path dir = m_args.GetDataDirBase() / "hashed_crc_test";
    std::string err;
    auto store = coinsdb::MakeDiskFileStore(dir, err);
    BOOST_REQUIRE_MESSAGE(store != nullptr, err);
    BOOST_REQUIRE(store->WipeAll(err));

    const coinsdb::OutPointHasher hasher{0x1111222233334444ULL, 0x5555666677778888ULL};
    std::array<std::byte, 16> obf_key{};
    obf_key[0] = std::byte{0xAA};

    coinsdb::FlatBatch batch;
    std::vector<COutPoint> inserted_ops;
    COutPoint blob_op;
    for (int i = 0; i < 100; ++i) {
        const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i));
        const size_t script_sz = (i == 95) ? 1024 : 25;
        if (i == 95) blob_op = op;
        batch.AddWrite(hasher.Hash(op), op, MakeTestCoin(m_rng, script_sz, 200 + i, false));
        inserted_ops.push_back(op);
    }

    const std::string fname = "l0_g0000000000000001.ht";
    coinsdb::MergeParams mp;
    mp.store = store;
    mp.output_filename = fname;
    mp.target_shard = coinsdb::ALL_SHARDS;
    mp.generation = 1;
    mp.hasher = hasher;
    mp.obfuscation_key = obf_key;
    mp.keep_tombstones = true;
    mp.build_bloom = true;

    auto tbl = coinsdb::MergeShard(mp, batch, err);
    BOOST_REQUIRE_MESSAGE(tbl != nullptr, err);
    const coinsdb::TableHeader hdr = tbl->Header();
    BOOST_REQUIRE_GT(hdr.num_pages, 1U);
    BOOST_REQUIRE_GT(hdr.blob_bytes, 0U);
    BOOST_REQUIRE_GT(hdr.index_bytes, 0U);
    BOOST_REQUIRE_GT(hdr.bloom_bytes, 0U);
    tbl.reset();

    const fs::path full_path = dir / fs::PathFromString(fname);

    // 1. Corrupt header byte -> Open() must fail.
    FlipBitInFile(full_path, 20);
    BOOST_CHECK(coinsdb::HashTableFile::Open(store, fname, obf_key, err) == nullptr);
    FlipBitInFile(full_path, 20);

    // 2. Corrupt page index byte -> Open() must fail.
    FlipBitInFile(full_path, hdr.index_offset + 1);
    BOOST_CHECK(coinsdb::HashTableFile::Open(store, fname, obf_key, err) == nullptr);
    FlipBitInFile(full_path, hdr.index_offset + 1);

    // 3. Corrupt bloom byte -> Open() must fail.
    FlipBitInFile(full_path, hdr.bloom_offset + 1);
    BOOST_CHECK(coinsdb::HashTableFile::Open(store, fname, obf_key, err) == nullptr);
    FlipBitInFile(full_path, hdr.bloom_offset + 1);

    // 4. Corrupt data page 0 byte -> Lookup() of an entry on page 0 must return IO_OR_CORRUPTION.
    FlipBitInFile(full_path, coinsdb::BUCKET_BYTES + 32);
    {
        auto opened = coinsdb::HashTableFile::Open(store, fname, obf_key, err);
        BOOST_REQUIRE(opened != nullptr);
        bool saw_corruption = false;
        for (const auto& op : inserted_ops) {
            if (opened->Lookup(op, hasher.Hash(op)).status == coinsdb::LookupStatus::IO_OR_CORRUPTION) {
                saw_corruption = true;
                break;
            }
        }
        BOOST_CHECK(saw_corruption);
    }
    FlipBitInFile(full_path, coinsdb::BUCKET_BYTES + 32);

    // 5. Corrupt blob byte -> Lookup() of the oversized-script coin must fail.
    FlipBitInFile(full_path, hdr.blob_offset + 10);
    {
        auto opened = coinsdb::HashTableFile::Open(store, fname, obf_key, err);
        BOOST_REQUIRE(opened != nullptr);
        const auto res = opened->Lookup(blob_op, hasher.Hash(blob_op), /*need_coin=*/true);
        BOOST_CHECK(res.status == coinsdb::LookupStatus::IO_OR_CORRUPTION);
    }
    FlipBitInFile(full_path, hdr.blob_offset + 10);
}

BOOST_AUTO_TEST_CASE(l0_append_consolidation_l1_merge_and_resize)
{
    const fs::path db_path = m_args.GetDataDirBase() / "hashed_l0_l1_test";
    coinsdb::HashedCoinsViewOptions opts;
    opts.min_l1_merge_bytes = 64 * 1024;
    opts.max_l0_runs = 6;

    coinsdb::HashedCoinsViewDB db{
        DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true, .obfuscate = true},
        opts};

    std::map<COutPoint, Coin> oracle;
    uint256 tip;

    // 6 small flushes -> 6 L0 runs.
    for (int flush = 1; flush <= 6; ++flush) {
        tip = m_rng.rand256();
        std::vector<std::pair<COutPoint, Coin>> adds;
        for (int i = 0; i < 40; ++i) {
            const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 4));
            Coin coin = MakeTestCoin(m_rng, 25, flush * 10 + i, false);
            adds.emplace_back(op, coin);
            oracle[op] = coin;
        }
        db.BatchWriteEntries(adds.size(), adds.size(), tip, [&](CoinsWriteSink& sink) {
            for (const auto& [op, coin] : adds) sink.Write(op, coin);
        });
        BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), strprintf("%d", flush));
    }
    VerifyMatchesOracle(db, oracle, tip);

    // 7th small flush hits MAX_L0_RUNS = 6 -> consolidates back down to 1 L0 run.
    {
        tip = m_rng.rand256();
        std::vector<COutPoint> erases;
        auto it = oracle.begin();
        for (int i = 0; i < 20 && it != oracle.end(); ++i) {
            erases.push_back(it->first);
            it = oracle.erase(it);
        }
        const COutPoint added_op = MakeOutPoint(m_rng, 0);
        const Coin added_coin = MakeTestCoin(m_rng, 34, 999, true);
        oracle[added_op] = added_coin;

        db.BatchWriteEntries(erases.size() + 1, oracle.size(), tip, [&](CoinsWriteSink& sink) {
            for (const auto& op : erases) sink.Erase(op);
            sink.Write(added_op, added_coin);
        });
        BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "1");
        VerifyMatchesOracle(db, oracle, tip);
    }

    // Large flush crossing min_l1_merge_bytes (64 KiB) -> merges L0 + incoming directly into L1.
    {
        tip = m_rng.rand256();
        std::vector<std::pair<COutPoint, Coin>> bulk;
        for (int i = 0; i < 1500; ++i) {
            const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 5));
            Coin coin = MakeTestCoin(m_rng, 25, 1000 + i, false);
            bulk.emplace_back(op, coin);
            oracle[op] = coin;
        }
        db.BatchWriteEntries(bulk.size(), oracle.size(), tip, [&](CoinsWriteSink& sink) {
            for (const auto& [op, coin] : bulk) sink.Write(op, coin);
        });
        BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "0");
        const uint64_t l1_bytes_large = *Assert(ToIntegral<uint64_t>(*Assert(db.GetDBProperty("hashed.l1-bytes"))));
        BOOST_CHECK_GT(l1_bytes_large, 0U);
        VerifyMatchesOracle(db, oracle, tip);

        // Now erase ~90% of UTXOs and compact -> L1 shrinks cleanly via FastRange resize.
        tip = m_rng.rand256();
        std::vector<COutPoint> to_erase;
        size_t keep_every{10};
        size_t idx{0};
        for (auto it = oracle.begin(); it != oracle.end(); ++idx) {
            if ((idx % keep_every) != 0) {
                to_erase.push_back(it->first);
                it = oracle.erase(it);
            } else {
                ++it;
            }
        }
        db.BatchWriteEntries(to_erase.size(), oracle.size(), tip, [&](CoinsWriteSink& sink) {
            for (const auto& op : to_erase) sink.Erase(op);
        });
        db.CompactFull();
        BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "0");
        const uint64_t l1_bytes_small = *Assert(ToIntegral<uint64_t>(*Assert(db.GetDBProperty("hashed.l1-bytes"))));
        BOOST_CHECK_LE(l1_bytes_small, l1_bytes_large);
        VerifyMatchesOracle(db, oracle, tip);
    }
}

BOOST_AUTO_TEST_CASE(streaming_grouped_flush_path)
{
    const fs::path db_path = m_args.GetDataDirBase() / "hashed_streaming_grouped_test";
    coinsdb::HashedCoinsViewOptions opts;
    opts.min_l1_merge_bytes = 32 * 1024;
    opts.max_l0_runs = 3;

    std::map<COutPoint, Coin> oracle;
    uint256 tip;

    auto emit_grouped = [&](coinsdb::HashedCoinsViewDB& db,
                            std::vector<std::pair<COutPoint, std::optional<Coin>>> ops,
                            const uint256& block_hash) {
        std::stable_sort(ops.begin(), ops.end(), [](const auto& a, const auto& b) noexcept {
            return coinsdb::OutPointHasher::ShardForOutPoint(a.first) <
                   coinsdb::OutPointHasher::ShardForOutPoint(b.first);
        });
        db.BatchWriteEntries(ops.size(), oracle.size(), block_hash, [&](CoinsWriteSink& sink) {
            for (const auto& [op, maybe_coin] : ops) {
                if (maybe_coin) {
                    sink.Write(op, *maybe_coin);
                } else {
                    sink.Erase(op);
                }
            }
        }, /*txid_prefix_grouped=*/true);
    };

    {
        coinsdb::HashedCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true, .obfuscate = true},
            opts};

        // 1. Three small grouped flushes -> streaming L0 append (1, 2, 3 runs).
        for (int r = 1; r <= 3; ++r) {
            tip = m_rng.rand256();
            std::vector<std::pair<COutPoint, std::optional<Coin>>> ops;
            for (int i = 0; i < 40; ++i) {
                const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 4));
                const size_t script_sz = (i == 17) ? 700 : 25;
                Coin c = MakeTestCoin(m_rng, script_sz, r * 100 + i, (i % 11) == 0);
                oracle[op] = c;
                ops.emplace_back(op, c);
            }
            emit_grouped(db, std::move(ops), tip);
            BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), strprintf("%d", r));
        }
        VerifyMatchesOracle(db, oracle, tip);

        // 2. Fourth small grouped flush -> streaming L0 consolidation back to 1 run.
        {
            tip = m_rng.rand256();
            std::vector<std::pair<COutPoint, std::optional<Coin>>> ops;
            auto it = oracle.begin();
            for (int i = 0; i < 20 && it != oracle.end(); ++i) {
                ops.emplace_back(it->first, std::nullopt);
                it = oracle.erase(it);
            }
            for (int i = 0; i < 15; ++i) {
                const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i));
                Coin c = MakeTestCoin(m_rng, 34, 500 + i, false);
                oracle[op] = c;
                ops.emplace_back(op, c);
            }
            emit_grouped(db, std::move(ops), tip);
            BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "1");
            VerifyMatchesOracle(db, oracle, tip);
        }

        // 3. Large grouped flush crossing min_l1_merge_bytes -> pipelined parallel streaming L1 merge.
        {
            tip = m_rng.rand256();
            std::vector<std::pair<COutPoint, std::optional<Coin>>> ops;
            for (int i = 0; i < 700; ++i) {
                const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 5));
                const size_t script_sz = (i % 137 == 0) ? 800 : 25;
                Coin c = MakeTestCoin(m_rng, script_sz, 1000 + i, (i % 23) == 0);
                oracle[op] = c;
                ops.emplace_back(op, c);
            }
            emit_grouped(db, std::move(ops), tip);
            BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "0");
            VerifyMatchesOracle(db, oracle, tip);
        }

        // 4a. Medium grouped flush (< L1 / 4) streams to L0 instead of rewriting all 32 L1 shards.
        {
            tip = m_rng.rand256();
            std::vector<std::pair<COutPoint, std::optional<Coin>>> ops;
            size_t idx{0};
            for (auto it = oracle.begin(); it != oracle.end() && ops.size() < 400; ++idx) {
                if ((idx % 2) == 0) {
                    ops.emplace_back(it->first, std::nullopt);
                    it = oracle.erase(it);
                } else {
                    Coin updated = MakeTestCoin(m_rng, 34, 2000 + static_cast<int>(idx), false);
                    it->second = updated;
                    ops.emplace_back(it->first, updated);
                    ++it;
                }
            }
            emit_grouped(db, std::move(ops), tip);
            BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "1");
            VerifyMatchesOracle(db, oracle, tip);
        }

        // 4b. Large grouped flush crossing L1 / 4 triggers pipelined streaming L1 merge (L0 + L1 + incoming).
        {
            tip = m_rng.rand256();
            std::vector<std::pair<COutPoint, std::optional<Coin>>> ops;
            for (int i = 0; i < 1200; ++i) {
                const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 7));
                Coin c = MakeTestCoin(m_rng, 25, 3000 + i, false);
                oracle[op] = c;
                ops.emplace_back(op, c);
            }
            emit_grouped(db, std::move(ops), tip);
            BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "0");
            VerifyMatchesOracle(db, oracle, tip);
        }
    }

    // Verify no temporary files remain on disk.
    for (const auto& entry : fs::directory_iterator(db_path)) {
        const std::string name = fs::PathToString(entry.path().filename());
        BOOST_CHECK(!name.ends_with(".tmp"));
    }

    // Reopen from disk and verify exact contents.
    {
        coinsdb::HashedCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = false, .obfuscate = true},
            opts};
        VerifyMatchesOracle(db, oracle, tip);
    }
}

BOOST_AUTO_TEST_CASE(crash_recovery_superblock_and_orphans)
{
    const fs::path db_path = m_args.GetDataDirBase() / "hashed_crash_recovery_test";
    const uint256 block1 = m_rng.rand256();
    const uint256 block2 = m_rng.rand256();
    const uint256 block3 = m_rng.rand256();

    const COutPoint op1 = MakeOutPoint(m_rng, 0);
    const COutPoint op2 = MakeOutPoint(m_rng, 1);
    const COutPoint op3 = MakeOutPoint(m_rng, 2);
    const Coin coin1 = MakeTestCoin(m_rng, 25, 10, false);
    const Coin coin2 = MakeTestCoin(m_rng, 34, 20, true);
    const Coin coin3 = MakeTestCoin(m_rng, 600, 30, false);

    {
        coinsdb::HashedCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true, .obfuscate = true}};
        // gen 1 -> superblock.1
        db.BatchWriteEntries(1, 1, block1, [&](CoinsWriteSink& sink) { sink.Write(op1, coin1); });
        // gen 2 -> superblock.0
        db.BatchWriteEntries(1, 2, block2, [&](CoinsWriteSink& sink) { sink.Write(op2, coin2); });
        // gen 3 -> superblock.1
        db.BatchWriteEntries(1, 3, block3, [&](CoinsWriteSink& sink) { sink.Write(op3, coin3); });
    }

    // Corrupt superblock.1 (gen 3) so recovery must fall back cleanly to superblock.0 (gen 2).
    FlipBitInFile(db_path / "superblock.1", 100);

    // Plant unreferenced orphan files left behind by a simulated crash.
    const std::vector<std::string> orphans{
        "l0_g00000000deadbeef.ht",
        "l1_s00_g00000000deadbeef.ht",
    };
    for (const auto& name : orphans) {
        std::ofstream f((db_path / fs::PathFromString(name)).std_path(), std::ios::binary);
        f << "orphan";
    }

    {
        coinsdb::HashedCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = false, .obfuscate = true}};
        BOOST_CHECK_EQUAL(db.GetBestBlock().GetHex(), block2.GetHex());
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op1)), coin1);
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op2)), coin2);
        BOOST_CHECK(!db.GetCoin(op3).has_value());
    }

    // All orphan files must have been cleaned up on startup.
    for (const auto& name : orphans) {
        BOOST_CHECK(!fs::exists(db_path / fs::PathFromString(name)));
    }
}

BOOST_AUTO_TEST_CASE(concurrent_readers_and_snapshot_isolation)
{
    const fs::path db_path = m_args.GetDataDirBase() / "hashed_concurrent_test";
    coinsdb::HashedCoinsViewOptions opts;
    opts.min_l1_merge_bytes = 16 * 1024;
    opts.max_l0_runs = 3;

    coinsdb::HashedCoinsViewDB db{
        DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true, .obfuscate = true},
        opts};

    // Seed sentinel coins that remain immutable throughout concurrent flushes.
    std::map<COutPoint, Coin> initial_snapshot;
    std::vector<std::pair<COutPoint, Coin>> sentinels;
    const uint256 initial_tip = m_rng.rand256();
    for (int i = 0; i < 200; ++i) {
        const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(i % 4));
        Coin coin = MakeTestCoin(m_rng, (i % 40 == 0) ? 700 : 25, 1 + i, false);
        sentinels.emplace_back(op, coin);
        initial_snapshot[op] = coin;
    }
    db.BatchWriteEntries(sentinels.size(), sentinels.size(), initial_tip, [&](CoinsWriteSink& sink) {
        for (const auto& [op, coin] : sentinels) sink.Write(op, coin);
    });

    // Capture a snapshot cursor BEFORE mutating flushes begin.
    auto snap_cursor = db.Cursor();
    BOOST_REQUIRE(snap_cursor != nullptr);
    BOOST_CHECK_EQUAL(snap_cursor->GetBestBlock().GetHex(), initial_tip.GetHex());

    std::atomic<bool> stop{false};
    std::atomic<bool> reader_failed{false};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t]() {
            size_t idx = static_cast<size_t>(t);
            while (!stop.load(std::memory_order_acquire)) {
                const auto& [op, expected] = sentinels[idx % sentinels.size()];
                try {
                    const auto got = db.PeekCoin(op);
                    if (!got || !(*got == expected) || !db.HaveCoin(op)) {
                        reader_failed.store(true, std::memory_order_release);
                        return;
                    }
                } catch (...) {
                    reader_failed.store(true, std::memory_order_release);
                    return;
                }
                ++idx;
            }
        });
    }

    // Perform 15 flushes triggering L0 appends, L0 consolidation, and L1 merges while readers run.
    std::vector<COutPoint> churn_ops;
    for (int round = 0; round < 15; ++round) {
        const uint256 tip = m_rng.rand256();
        std::vector<std::pair<COutPoint, Coin>> writes;
        for (int j = 0; j < 60; ++j) {
            const COutPoint op = MakeOutPoint(m_rng, static_cast<uint32_t>(j));
            writes.emplace_back(op, MakeTestCoin(m_rng, 25, 1000 + round * 100 + j, false));
            churn_ops.push_back(op);
        }
        db.BatchWriteEntries(writes.size(), sentinels.size() + churn_ops.size(), tip, [&](CoinsWriteSink& sink) {
            for (const auto& [op, coin] : writes) sink.Write(op, coin);
            if (round > 0 && churn_ops.size() > 60) {
                for (int k = 0; k < 20; ++k) {
                    sink.Erase(churn_ops[static_cast<size_t>((round - 1) * 20 + k)]);
                }
            }
        });
    }

    stop.store(true, std::memory_order_release);
    for (auto& r : readers) r.join();
    BOOST_CHECK(!reader_failed.load(std::memory_order_acquire));

    // Verify pre-flush snapshot cursor still sees EXACTLY the initial 200 coins.
    const auto scanned = DrainCursor(*snap_cursor);
    BOOST_CHECK_EQUAL(scanned.size(), initial_snapshot.size());
    for (const auto& [op, coin] : initial_snapshot) {
        auto it = scanned.find(op);
        BOOST_REQUIRE(it != scanned.end());
        BOOST_CHECK_EQUAL(it->second, coin);
    }
}

BOOST_AUTO_TEST_CASE(ccoinsviewdb_backend_selection_and_sharded_skip_sort)
{
    const fs::path db_path = m_args.GetDataDirBase() / "ccoinsviewdb_backend_switch_test";
    const COutPoint op1 = MakeOutPoint(m_rng, 0);
    const COutPoint op2 = MakeOutPoint(m_rng, 5);
    const Coin coin1 = MakeTestCoin(m_rng, 25, 100, false);
    const Coin coin2 = MakeTestCoin(m_rng, 600, 200, true);
    const uint256 tip = m_rng.rand256();

    // Open fresh directory with CoinsDBBackend::HASHED and flush through ShardedCoinsView.
    {
        CCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true, .obfuscate = true},
            CoinsViewOptions{.backend = CoinsDBBackend::HASHED}};
        BOOST_CHECK(!db.NeedsSortedBatchWrites());
        BOOST_CHECK(!db.NeedsUpgrade());

        ShardedCoinsView sharded{&db};
        sharded.AddCoin(op1, Coin{coin1}, false);
        sharded.AddCoin(op2, Coin{coin2}, false);
        sharded.SetBestBlock(tip);
        sharded.Flush();

        BOOST_CHECK_EQUAL(db.GetBestBlock().GetHex(), tip.GetHex());
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op1)), coin1);
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op2)), coin2);

        // CompactFullAsync works cleanly on hashed backend.
        WITH_LOCK(::cs_main, return db.CompactFullAsync()).wait();
        BOOST_CHECK_EQUAL(*Assert(db.GetDBProperty("hashed.l0-runs")), "0");
    }

    // Reopen with AUTO: detects hashed backend automatically.
    {
        CCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = false, .obfuscate = true},
            CoinsViewOptions{.backend = CoinsDBBackend::AUTO}};
        BOOST_CHECK(!db.NeedsSortedBatchWrites());
        BOOST_CHECK_EQUAL(db.GetBestBlock().GetHex(), tip.GetHex());
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op1)), coin1);
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op2)), coin2);
    }

    // Explicitly opening hashed dir with LEVELDB (without wipe) must fail cleanly.
    BOOST_CHECK_THROW(
        (CCoinsViewDB{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = false},
            CoinsViewOptions{.backend = CoinsDBBackend::LEVELDB}}),
        dbwrapper_error);

    // Switching back to LEVELDB with wipe_data = true destroys hashed files and initializes LevelDB.
    {
        CCoinsViewDB db{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = true},
            CoinsViewOptions{.backend = CoinsDBBackend::LEVELDB}};
        BOOST_CHECK(db.NeedsSortedBatchWrites());
        BOOST_CHECK(!coinsdb::HashedCoinsViewDB::ExistsAt(db_path));
        db.BatchWriteEntries(1, 1, tip, [&](CoinsWriteSink& sink) { sink.Write(op1, coin1); });
        BOOST_CHECK_EQUAL(*Assert(db.GetCoin(op1)), coin1);
    }

    // Explicitly opening LevelDB dir with HASHED (without wipe) must fail cleanly.
    BOOST_CHECK_THROW(
        (CCoinsViewDB{
            DBParams{.path = db_path, .cache_bytes = 1_MiB, .memory_only = false, .wipe_data = false},
            CoinsViewOptions{.backend = CoinsDBBackend::HASHED}}),
        dbwrapper_error);
}

BOOST_AUTO_TEST_SUITE_END()
