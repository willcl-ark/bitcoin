// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_COINSDB_TABLE_H
#define BITCOIN_COINSDB_TABLE_H

#include <coins.h>
#include <coinsdb_io.h>
#include <crypto/siphash.h>
#include <primitives/transaction.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace coinsdb {

inline constexpr uint64_t TABLE_FILE_MAGIC{0x544F585455435442ULL}; // "BTCUTXOT" LE
inline constexpr uint32_t TABLE_FORMAT_VERSION{1};
inline constexpr uint32_t NUM_SHARDS{32};
inline constexpr uint32_t ALL_SHARDS{0xFFFFFFFFU};

inline constexpr size_t PAGE_HEADER_BYTES{16};
inline constexpr size_t PAGE_PAYLOAD_BYTES{BUCKET_BYTES - PAGE_HEADER_BYTES}; // 4080
inline constexpr size_t PAGE_INDEX_ENTRY_BYTES{6}; // 48-bit hash prefix per 4 KiB page
inline constexpr size_t INLINE_SCRIPT_MAX{512};

inline constexpr uint8_t ENTRY_LIVE{1U << 0};
inline constexpr uint8_t ENTRY_TOMBSTONE{1U << 1};
inline constexpr uint8_t ENTRY_BLOB_SCRIPT{1U << 2};
inline constexpr uint8_t ENTRY_COINBASE{1U << 3};
inline constexpr uint8_t ENTRY_KNOWN_FLAGS{ENTRY_LIVE | ENTRY_TOMBSTONE | ENTRY_BLOB_SCRIPT | ENTRY_COINBASE};

inline constexpr uint32_t BLOOM_BITS_PER_KEY{12};
inline constexpr uint32_t BLOOM_NUM_HASHES{8};

/** Keyed SipHash-2-4 outpoint hasher and shard selector. */
class OutPointHasher
{
    uint64_t m_k0{0};
    uint64_t m_k1{0};

public:
    OutPointHasher() noexcept = default;
    OutPointHasher(uint64_t k0, uint64_t k1) noexcept : m_k0{k0}, m_k1{k1} {}

    /**
     * Partition 32 L1 shards by `txid[0] >> 3` so ShardedCoinsView's 256 shards
     * map 8:1 onto L1 shards and stream one complete DB shard at a time without temp spools.
     */
    [[nodiscard]] static inline uint32_t ShardForOutPoint(const COutPoint& op) noexcept
    {
        return std::to_integer<uint32_t>(op.hash.data()[0]) >> 3;
    }

    /**
     * Top 5 bits hold `ShardForOutPoint(op)`; lower 59 bits hold per-DB salted SipHash-2-4
     * so pages within every shard are uniformly sorted and resist collision/skew DoS.
     */
    [[nodiscard]] uint64_t Hash(const COutPoint& op) const noexcept
    {
        const uint64_t shard = ShardForOutPoint(op);
        const uint64_t salted = PresaltedSipHasher{m_k0, m_k1}(op.hash.ToUint256(), op.n);
        return (shard << 59) | (salted & ((uint64_t{1} << 59) - 1));
    }

    [[nodiscard]] static constexpr uint32_t ShardForHash(uint64_t h) noexcept
    {
        return static_cast<uint32_t>(h >> 59);
    }
};

/**
 * Compact 6-byte/page (48-bit hash prefix) index for salted_hash64-sorted 4 KiB pages.
 * Uses interpolation search (1-2 probes on uniform salted hashes) with binary-search fallback.
 */
class PageIndex
{
    std::vector<std::byte> m_data;
    uint32_t m_num_pages{0};

    [[nodiscard]] uint32_t FindUpperBoundMinusOne(uint64_t key48) const noexcept;
    [[nodiscard]] uint32_t FindLowerBound(uint64_t key48) const noexcept;

public:
    PageIndex() = default;

    void Clear() noexcept
    {
        m_data.clear();
        m_num_pages = 0;
    }

    void Append(uint64_t first_entry_hash64);
    [[nodiscard]] bool Load(std::vector<std::byte> bytes, uint32_t num_pages) noexcept;

    [[nodiscard]] uint32_t NumPages() const noexcept { return m_num_pages; }
    [[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return m_data; }
    [[nodiscard]] uint64_t PrefixAt(uint32_t page_id) const noexcept;

    /**
     * Return half-open candidate page range `[p_start, p_end)` that may contain `hash64`.
     * Almost always a single page (`p_end - p_start == 1`), expanding only on 48-bit prefix ties.
     */
    [[nodiscard]] std::pair<uint32_t, uint32_t> FindCandidatePages(uint64_t hash64) const noexcept;

    /**
     * Return half-open page range `[p_start, p_end)` in an L0 file covering all entries
     * whose `ShardForHash(h) == shard_id`.
     */
    [[nodiscard]] std::pair<uint32_t, uint32_t> FindL0ShardPageRange(uint32_t shard_id) const noexcept;
};

/** Plain 12-bit/key double-hashed Bloom filter used by L0 delta runs. */
class BloomFilter
{
    std::vector<std::byte> m_bits;
    uint32_t m_k{0};

public:
    BloomFilter() = default;

    void Init(uint64_t expected_keys);
    bool Load(std::vector<std::byte> bits, uint32_t k) noexcept;

    [[nodiscard]] bool Active() const noexcept { return !m_bits.empty() && m_k > 0; }
    [[nodiscard]] uint32_t NumHashes() const noexcept { return m_k; }
    [[nodiscard]] std::span<const std::byte> Bytes() const noexcept { return m_bits; }

    void Add(uint64_t hash) noexcept;
    [[nodiscard]] bool MayContain(uint64_t hash) const noexcept;
};

/** Parsed 4 KiB header of a HashTableFile. */
struct TableHeader {
    uint32_t shard_id{0};
    uint64_t generation{0};
    uint32_t num_pages{0};
    uint32_t index_crc32c{0};
    uint64_t entry_count{0};
    uint64_t live_count{0};
    uint64_t live_payload_bytes{0};
    uint64_t total_payload_bytes{0};
    uint64_t blob_offset{0};
    uint64_t blob_bytes{0};
    uint64_t index_offset{0};
    uint64_t index_bytes{0};
    uint64_t bloom_offset{0};
    uint64_t bloom_bytes{0};
    uint32_t bloom_k{0};
    uint32_t bloom_crc32c{0};

    void Encode(std::span<std::byte, BUCKET_BYTES> out) const noexcept;
    [[nodiscard]] static bool Decode(std::span<const std::byte, BUCKET_BYTES> in, uint64_t file_size, TableHeader& out, std::string& err);
};

/**
 * Compact flat-arena batch of pre-encoded coin write/erase records fed into TableMerger / MergeShard().
 *
 * Encodes each entry directly into the exact on-disk page payload format once, avoiding per-entry
 * heap CScript allocations and double TxOutCompression:
 * - TOMBSTONE and inline LIVE entries: `data[offset .. offset + page_bytes)` is copied verbatim
 *   into a 4 KiB page (`[32B txid][VARINT(vout)][flags][optional VARINT(height)+TxOutCompression]`).
 * - Oversized BLOB LIVE entries (`flags & ENTRY_BLOB_SCRIPT`): `data[offset .. offset + page_bytes)`
 *   holds `[32B txid][VARINT(vout)][flags][VARINT(height)][AmountCompression(nValue)]`, immediately
 *   followed by `blob_len` raw uncompressed scriptPubKey bytes.
 */
struct FlatBatch {
    struct Entry {
        uint64_t hash{0};
        uint64_t offset{0};
        uint32_t vout{0};
        uint32_t seq{0};
        uint32_t blob_len{0};
        uint16_t page_bytes{0};
        uint8_t flags{0};
        uint8_t reserved{0};
    };
    static_assert(sizeof(Entry) == 32);

    std::vector<Entry> entries;
    std::vector<std::byte> data;

    void Reserve(size_t num_entries, size_t data_bytes)
    {
        entries.reserve(num_entries);
        data.reserve(data_bytes);
    }

    void AddWrite(uint64_t hash, const COutPoint& outpoint, const Coin& coin);
    void AddErase(uint64_t hash, const COutPoint& outpoint);

    [[nodiscard]] bool Empty() const noexcept { return entries.empty(); }
    [[nodiscard]] size_t Size() const noexcept { return entries.size(); }
    [[nodiscard]] uint64_t ByteSize() const noexcept { return data.size(); }

    void ClearAndRelease() noexcept
    {
        std::vector<Entry>{}.swap(entries);
        std::vector<std::byte>{}.swap(data);
    }
};

/** Decoded page record used by sequential scans (Cursor). */
struct ScannedEntry {
    COutPoint outpoint;
    Coin coin;
    bool is_tombstone{false};
};

/** Result of a point lookup inside a single HashTableFile. */
enum class LookupStatus : uint8_t {
    NOT_FOUND,
    LIVE,
    TOMBSTONE,
    IO_OR_CORRUPTION,
};

struct LookupResult {
    LookupStatus status{LookupStatus::NOT_FOUND};
    Coin coin;
    std::string err;
};

/**
 * Immutable on-disk (or in-memory) file of salted_hash64-sorted 4 KiB pages.
 * Used identically for both L0 delta runs and L1 shard base files:
 *   [4 KiB header][num_pages * 4 KiB packed pages][>512B blobs][6B/page index][optional L0 Bloom]
 *
 * When marked obsolete via `MarkObsolete()`, the last owner to drop its `shared_ptr`
 * closes the OS handle first and then unlinks the underlying file.
 */
class HashTableFile
{
    std::shared_ptr<FileStore> m_store;
    std::string m_filename;
    TableHeader m_header;
    std::array<std::byte, 16> m_obfuscation_key{};
    std::unique_ptr<PositionalFile> m_file;
    PageIndex m_index;
    BloomFilter m_bloom;
    mutable std::atomic<bool> m_unlink_on_destroy{false};

    HashTableFile(
        std::shared_ptr<FileStore> store,
        std::string filename,
        TableHeader header,
        std::array<std::byte, 16> obf_key,
        std::unique_ptr<PositionalFile> file,
        PageIndex index,
        BloomFilter bloom) noexcept;

public:
    ~HashTableFile();
    HashTableFile(const HashTableFile&) = delete;
    HashTableFile& operator=(const HashTableFile&) = delete;

    /** Open and validate an existing HashTableFile (header, size, page index CRC, and L0 Bloom CRC). */
    [[nodiscard]] static std::shared_ptr<const HashTableFile> Open(
        std::shared_ptr<FileStore> store,
        const std::string& filename,
        const std::array<std::byte, 16>& obf_key,
        std::string& err);

    [[nodiscard]] const TableHeader& Header() const noexcept { return m_header; }
    [[nodiscard]] const PageIndex& Index() const noexcept { return m_index; }
    [[nodiscard]] const std::string& Filename() const noexcept { return m_filename; }
    [[nodiscard]] uint64_t FileSize() const noexcept { return m_file ? m_file->Size() : 0; }
    [[nodiscard]] const std::array<std::byte, 16>& ObfuscationKey() const noexcept { return m_obfuscation_key; }

    /** Mark this file for automatic deletion once all snapshots/cursors release it. */
    void MarkObsolete() const noexcept { m_unlink_on_destroy.store(true, std::memory_order_release); }

    /** Thread-safe point lookup (checks L0 Bloom filter, interpolation-searches page index, reads 1 page). */
    [[nodiscard]] LookupResult Lookup(const COutPoint& outpoint, uint64_t hash, bool need_coin = true) const;

    /** Read a single raw 4 KiB page by index (`0 .. num_pages - 1`). */
    [[nodiscard]] bool ReadPageRaw(uint32_t page_id, std::span<std::byte, BUCKET_BYTES> out, std::string& err) const;

    /** Read, CRC-verify, and de-obfuscate a blob script from this file's blob section. */
    [[nodiscard]] bool ReadBlobScript(uint64_t blob_rel_offset, uint32_t blob_len, std::vector<std::byte>& out, std::string& err) const;

    /** Decode all entries in a single raw 4 KiB page buffer into `out_entries`. Used by Cursor(). */
    [[nodiscard]] bool DecodePageForScan(
        uint32_t page_id,
        std::span<const std::byte, BUCKET_BYTES> page_raw,
        std::vector<ScannedEntry>& out_entries,
        std::string& err) const;
};

/** Parameters controlling a streaming k-way TableMerger / MergeShard() operation. */
struct MergeParams {
    std::shared_ptr<FileStore> store;
    std::string output_filename;
    uint32_t target_shard{ALL_SHARDS}; //!< `ALL_SHARDS` for L0 run, `0..31` for L1 shard
    uint64_t generation{0};
    OutPointHasher hasher{0, 0};
    std::array<std::byte, 16> obfuscation_key{};
    //! Existing input files ordered NEWEST to OLDEST.
    std::vector<std::shared_ptr<const HashTableFile>> inputs;
    //! Estimated total incoming entries across all FeedShard() calls (used for L0 Bloom sizing).
    uint64_t expected_incoming_entries{0};
    bool keep_tombstones{false};
    bool build_bloom{false};
};

/**
 * Stateful streaming O(1)-RAM k-way merger producing one salted_hash64-sorted `HashTableFile`.
 *
 * Supports both single-shot merges (via `MergeShard()`) and shard-by-shard streaming merges
 * (calling `FeedShard()` in ascending shard order 0..31 so only 1/32 of a flush sits in RAM).
 */
class TableMerger
{
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    explicit TableMerger(std::unique_ptr<Impl> impl) noexcept;

public:
    ~TableMerger();
    TableMerger(const TableMerger&) = delete;
    TableMerger& operator=(const TableMerger&) = delete;

    [[nodiscard]] static std::unique_ptr<TableMerger> Create(const MergeParams& params, std::string& err);

    /**
     * Sort `batch` in place, k-way merge it with `inputs` up through `max_shard_inclusive`,
     * write packed 4 KiB pages sequentially, and immediately release `batch`'s memory.
     */
    [[nodiscard]] bool FeedShard(FlatBatch& batch, uint32_t max_shard_inclusive, std::string& err);

    /**
     * Drain any remaining input entries, write blobs/index/bloom/header, sync, and open the new file.
     *
     * Returns:
     * - On error: `nullptr` with non-empty `err`.
     * - On empty surviving set: `nullptr` with empty `err` (no file left on disk).
     * - On non-empty surviving set: opened `HashTableFile` ready for immediate publishing.
     */
    [[nodiscard]] std::shared_ptr<const HashTableFile> Finish(std::string& err);
};

/**
 * Convenience single-shot wrapper around `TableMerger` for merging `params.inputs` and `incoming`.
 * Sorts and frees `incoming` in place.
 */
[[nodiscard]] std::shared_ptr<const HashTableFile> MergeShard(
    const MergeParams& params,
    FlatBatch& incoming,
    std::string& err);

} // namespace coinsdb

#endif // BITCOIN_COINSDB_TABLE_H
