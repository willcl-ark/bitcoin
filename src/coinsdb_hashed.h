// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_COINSDB_HASHED_H
#define BITCOIN_COINSDB_HASHED_H

#include <coins.h>
#include <coinsdb_io.h>
#include <coinsdb_table.h>
#include <dbwrapper.h>
#include <sync.h>
#include <uint256.h>
#include <util/byte_units.h>
#include <util/fs.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace coinsdb {

inline constexpr uint64_t SUPERBLOCK_MAGIC{0x534F585455435442ULL}; // "BTCUTXOS" LE
inline constexpr uint32_t SUPERBLOCK_VERSION{1};
inline constexpr size_t MAX_L0_RUNS{6};

/** Dual-slot ping-pong superblock describing a consistent point-in-time store state. */
struct Superblock {
    uint64_t generation{0};
    uint256 best_block_hash{};
    uint64_t hash_key_0{0};
    uint64_t hash_key_1{0};
    std::array<std::byte, 16> obfuscation_key{};
    uint64_t next_file_gen{1};

    struct ShardMeta {
        uint64_t generation{0};
        uint32_t num_pages{0};
    };
    struct L0Meta {
        uint64_t generation{0};
        uint32_t num_pages{0};
    };

    std::array<ShardMeta, NUM_SHARDS> l1_shards{};
    std::vector<L0Meta> l0_runs; //!< Ordered NEWEST to OLDEST (size <= MAX_L0_RUNS)

    void Encode(std::span<std::byte, BUCKET_BYTES> out) const noexcept;
    [[nodiscard]] static bool Decode(std::span<const std::byte, BUCKET_BYTES> in, Superblock& out, std::string& err);
};

/** Immutable published snapshot shared lock-free across all concurrent readers and cursors. */
struct StoreSnapshot {
    std::shared_ptr<FileStore> store;
    Superblock superblock;
    OutPointHasher hasher{0, 0};
    std::array<std::shared_ptr<const HashTableFile>, NUM_SHARDS> l1_shards;
    std::vector<std::shared_ptr<const HashTableFile>> l0_runs; //!< Ordered NEWEST to OLDEST
    uint64_t total_l1_bytes{0};
    uint64_t total_l0_bytes{0};
    uint64_t total_live_entries{0};
};

/** Tuning options for HashedCoinsViewDB (defaults match production v1 spec). */
struct HashedCoinsViewOptions {
    uint64_t min_l1_merge_bytes{64_MiB};
    size_t max_l0_runs{MAX_L0_RUNS};
    int simulate_crash_ratio{0};
    bool deterministic_keys{false};
};

/** Portable atomic shared_ptr<const StoreSnapshot> wrapper (supports libc++ without C++20 atomic<shared_ptr>). */
class AtomicSnapshotPtr
{
#ifdef __cpp_lib_atomic_shared_ptr
    std::atomic<std::shared_ptr<const StoreSnapshot>> m_ptr;

public:
    AtomicSnapshotPtr() = default;
    AtomicSnapshotPtr(const AtomicSnapshotPtr&) = delete;
    AtomicSnapshotPtr& operator=(const AtomicSnapshotPtr&) = delete;

    [[nodiscard]] std::shared_ptr<const StoreSnapshot> Load() const noexcept
    {
        return m_ptr.load(std::memory_order_acquire);
    }
    void Store(std::shared_ptr<const StoreSnapshot> ptr) noexcept
    {
        m_ptr.store(std::move(ptr), std::memory_order_release);
    }
#else
    std::shared_ptr<const StoreSnapshot> m_ptr;

public:
    AtomicSnapshotPtr() = default;
    AtomicSnapshotPtr(const AtomicSnapshotPtr&) = delete;
    AtomicSnapshotPtr& operator=(const AtomicSnapshotPtr&) = delete;

    [[nodiscard]] std::shared_ptr<const StoreSnapshot> Load() const noexcept
    {
        return std::atomic_load_explicit(&m_ptr, std::memory_order_acquire);
    }
    void Store(std::shared_ptr<const StoreSnapshot> ptr) noexcept
    {
        std::atomic_store_explicit(&m_ptr, std::move(ptr), std::memory_order_release);
    }
#endif
};

/**
 * Custom 2-level sharded hash-table UTXO store replacing LevelDB for `chainstate/`.
 *
 * - 32 independent L1 shards + <= 6 L0 delta runs with in-RAM 12-bit/key Bloom filters.
 * - Lock-free concurrent point reads via buffered positional I/O (no mmap, no readahead).
 * - Atomic batch commits via dual-slot ping-pong 4 KiB superblocks (`superblock.0` / `superblock.1`).
 */
class HashedCoinsViewDB final : public CCoinsView
{
    DBParams m_db_params;
    HashedCoinsViewOptions m_options;
    std::shared_ptr<FileStore> m_store;
    mutable Mutex m_write_mutex;
    AtomicSnapshotPtr m_snapshot;
    //! False while store has zero live coins, short-circuiting cold misses during early IBD.
    std::atomic<bool> m_has_coins{false};

    [[nodiscard]] std::shared_ptr<StoreSnapshot> OpenOrInitialize();
    void CommitSnapshot(
        const std::shared_ptr<const StoreSnapshot>& old_snap,
        const std::shared_ptr<StoreSnapshot>& new_snap,
        const std::vector<std::shared_ptr<const HashTableFile>>& new_files,
        const std::vector<std::shared_ptr<const HashTableFile>>& replaced_files) EXCLUSIVE_LOCKS_REQUIRED(m_write_mutex);

    void CommitEmptyMutationLocked(
        const std::shared_ptr<const StoreSnapshot>& old_snap,
        const uint256& block_hash) EXCLUSIVE_LOCKS_REQUIRED(m_write_mutex);

    void CommitL0FileLocked(
        const std::shared_ptr<const StoreSnapshot>& old_snap,
        const std::shared_ptr<StoreSnapshot>& new_snap,
        std::shared_ptr<const HashTableFile> new_l0,
        bool consolidate_l0,
        size_t op_count) EXCLUSIVE_LOCKS_REQUIRED(m_write_mutex);

    void MergeIntoL1Locked(
        const std::shared_ptr<const StoreSnapshot>& old_snap,
        const uint256& block_hash,
        std::array<FlatBatch, NUM_SHARDS>* in_ram_sharded) EXCLUSIVE_LOCKS_REQUIRED(m_write_mutex);

    void StreamGroupedToL1Locked(
        const std::shared_ptr<const StoreSnapshot>& old_snap,
        size_t dirty_count,
        const uint256& block_hash,
        const std::function<void(CoinsWriteSink&)>& emit_entries) EXCLUSIVE_LOCKS_REQUIRED(m_write_mutex);

    void StreamGroupedToL0Locked(
        const std::shared_ptr<const StoreSnapshot>& old_snap,
        size_t dirty_count,
        const uint256& block_hash,
        const std::function<void(CoinsWriteSink&)>& emit_entries) EXCLUSIVE_LOCKS_REQUIRED(m_write_mutex);

public:
    explicit HashedCoinsViewDB(DBParams db_params, HashedCoinsViewOptions options = {});
    ~HashedCoinsViewDB() override = default;

    HashedCoinsViewDB(const HashedCoinsViewDB&) = delete;
    HashedCoinsViewDB& operator=(const HashedCoinsViewDB&) = delete;

    // CCoinsView interface
    std::optional<Coin> GetCoin(const COutPoint& outpoint) const override;
    std::optional<Coin> PeekCoin(const COutPoint& outpoint) const override;
    bool HaveCoin(const COutPoint& outpoint) const override;
    uint256 GetBestBlock() const override;
    std::vector<uint256> GetHeadBlocks() const override { return {}; }
    void BatchWrite(CoinsViewCacheCursor& cursor, const uint256& block_hash) override EXCLUSIVE_LOCKS_REQUIRED(!m_write_mutex);
    void BatchWriteEntries(
        size_t dirty_count,
        size_t total_count,
        const uint256& block_hash,
        const std::function<void(CoinsWriteSink&)>& emit_entries,
        bool txid_prefix_grouped = false) override EXCLUSIVE_LOCKS_REQUIRED(!m_write_mutex);
    size_t EstimateSize() const override;
    bool NeedsSortedBatchWrites() const noexcept override { return false; }

    /** Create an O(1) snapshot cursor scanning all live coins sequentially. */
    [[nodiscard]] std::unique_ptr<CCoinsViewCursor> Cursor() const;

    /** Merge any active L0 runs into L1 so lookups touch only L1 and L0 Bloom RAM drops to 0. */
    void CompactFull() EXCLUSIVE_LOCKS_REQUIRED(!m_write_mutex);

    /** Return diagnostic store properties (`hashed.l0-runs`, `hashed.l1-bytes`, `hashed.l0-bytes`, `hashed.live-entries`, `hashed.generation`). */
    [[nodiscard]] std::optional<std::string> GetDBProperty(const std::string& property) const;

    [[nodiscard]] bool IsMemoryOnly() const noexcept { return m_db_params.memory_only; }

    /** Return true if `dir` contains a hashed coinsdb superblock (`superblock.0` or `superblock.1`). */
    [[nodiscard]] static bool ExistsAt(const fs::path& dir);

    /** Remove all hashed coinsdb files (superblocks, shard/L0 tables) from `dir`. */
    static void Destroy(const fs::path& dir);
};

} // namespace coinsdb

#endif // BITCOIN_COINSDB_HASHED_H
