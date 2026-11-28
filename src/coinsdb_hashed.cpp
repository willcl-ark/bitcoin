// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <coinsdb_hashed.h>

#include <crypto/common.h>
#include <logging/timer.h>
#include <random.h>
#include <serialize.h>
#include <span.h>
#include <streams.h>
#include <tinyformat.h>
#include <util/check.h>
#include <util/log.h>
#include <util/threadnames.h>

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

namespace coinsdb {

namespace {

constexpr const char* SUPERBLOCK_FILE_0{"superblock.0"};
constexpr const char* SUPERBLOCK_FILE_1{"superblock.1"};

std::string SuperblockFilename(uint64_t generation)
{
    return (generation & 1ULL) ? SUPERBLOCK_FILE_1 : SUPERBLOCK_FILE_0;
}

std::string L1Filename(uint32_t shard_id, uint64_t generation)
{
    return strprintf("l1_s%02u_g%016x.ht", shard_id, generation);
}

std::string L0Filename(uint64_t generation)
{
    return strprintf("l0_g%016x.ht", generation);
}

std::string SpoolFilename(uint64_t batch_id, uint32_t shard_id)
{
    return strprintf("spool_b%016x_s%02u.tmp", batch_id, shard_id);
}

bool IsManagedDataFilename(const std::string& name)
{
    if (name.ends_with(".ht") && (name.starts_with("l0_") || name.starts_with("l1_"))) {
        return true;
    }
    if (name.ends_with(".tmp") && name.starts_with("spool_")) {
        return true;
    }
    return false;
}

void RecomputeSnapshotStats(StoreSnapshot& snap) noexcept
{
    uint64_t l1_bytes{0};
    uint64_t l0_bytes{0};
    uint64_t live_entries{0};
    for (const auto& s : snap.l1_shards) {
        if (s) {
            l1_bytes += s->FileSize();
            live_entries += s->Header().live_count;
        }
    }
    for (const auto& r : snap.l0_runs) {
        if (r) {
            l0_bytes += r->FileSize();
            live_entries += r->Header().live_count;
        }
    }
    snap.total_l1_bytes = l1_bytes;
    snap.total_l0_bytes = l0_bytes;
    snap.total_live_entries = live_entries;
}

bool WriteSpoolOp(SeqWriter& writer, const PendingOp& op, std::vector<unsigned char>& scratch, std::string& err)
{
    scratch.clear();
    scratch.resize(4 + 8 + 1); // [len(4)][hash(8)][is_erase(1)]
    WriteLE64(scratch.data() + 4, op.hash);
    scratch[12] = op.is_erase ? 1 : 0;

    VectorWriter vw{scratch, 13};
    uint32_t vout = op.outpoint.n;
    vw << op.outpoint.hash << VARINT(vout);
    if (!op.is_erase) {
        vw << op.coin;
    }
    const uint32_t payload_len = static_cast<uint32_t>(scratch.size() - 4);
    WriteLE32(scratch.data(), payload_len);
    return writer.Write(std::as_bytes(std::span{scratch}), err);
}

bool ReadSpoolFile(FileStore& store, const std::string& filename, std::vector<PendingOp>& out, std::string& err)
{
    out.clear();
    auto reader = store.OpenSeqRead(filename, err);
    if (!reader) return false;
    const uint64_t total_size = reader->Size();
    std::vector<std::byte> rec_buf;
    std::array<std::byte, 4> len_buf{};

    while (reader->Offset() < total_size) {
        if (!reader->Read(len_buf, err)) return false;
        const uint32_t rec_len = ReadLE32(len_buf.data());
        if (rec_len < 9 || rec_len > 64 * 1024 * 1024) {
            err = strprintf("corrupt spool record length %u in %s", rec_len, filename);
            return false;
        }
        rec_buf.resize(rec_len);
        if (!reader->Read(rec_buf, err)) return false;

        PendingOp op;
        op.hash = ReadLE64(rec_buf.data());
        op.is_erase = (rec_buf[8] != std::byte{0});
        try {
            SpanReader sr{std::span<const std::byte>{rec_buf}.subspan(9)};
            sr >> op.outpoint.hash >> VARINT(op.outpoint.n);
            if (!op.is_erase) {
                sr >> op.coin;
            }
            if (!sr.empty()) {
                err = strprintf("trailing bytes in spool record (%s)", filename);
                return false;
            }
        } catch (const std::exception& e) {
            err = strprintf("corrupt spool record in %s: %s", filename, e.what());
            return false;
        }
        out.push_back(std::move(op));
    }
    return true;
}

uint64_t EstimateOpBytes(const PendingOp& op) noexcept
{
    if (op.is_erase) return 40;
    return 80 + op.coin.out.scriptPubKey.size();
}

/** Sequential O(1)-snapshot cursor iterating all live coins across L0 and L1. */
class HashedCoinsViewCursor final : public CCoinsViewCursor
{
    std::shared_ptr<const StoreSnapshot> m_snap;

    enum class Phase : uint8_t {
        L0_RUNS,
        L1_SHARDS,
        DONE,
    };

    Phase m_phase{Phase::L0_RUNS};
    size_t m_file_idx{0};
    uint32_t m_next_bucket{0};
    std::unique_ptr<SeqReader> m_reader;
    std::vector<ScannedEntry> m_bucket_entries;
    size_t m_entry_idx{0};
    COutPoint m_cur_key;
    Coin m_cur_val;
    bool m_valid{false};

    bool IsShadowedByNewerL0(const COutPoint& op, uint64_t hash, size_t max_l0_exclusive) const
    {
        for (size_t i = 0; i < max_l0_exclusive; ++i) {
            const auto& run = m_snap->l0_runs[i];
            if (!run) continue;
            const LookupResult res = run->Lookup(op, hash, /*need_coin=*/false);
            if (res.status == LookupStatus::IO_OR_CORRUPTION) {
                throw dbwrapper_error(strprintf("HashedCoinsViewCursor lookup error: %s", res.err));
            }
            if (res.status == LookupStatus::LIVE || res.status == LookupStatus::TOMBSTONE) {
                return true;
            }
        }
        return false;
    }

    const HashTableFile* CurrentFile() const noexcept
    {
        if (m_phase == Phase::L0_RUNS) {
            return m_file_idx < m_snap->l0_runs.size() ? m_snap->l0_runs[m_file_idx].get() : nullptr;
        }
        if (m_phase == Phase::L1_SHARDS) {
            return m_file_idx < NUM_SHARDS ? m_snap->l1_shards[m_file_idx].get() : nullptr;
        }
        return nullptr;
    }

    void AdvanceToNextValid()
    {
        m_valid = false;
        std::array<std::byte, BUCKET_BYTES> raw{};
        std::string err;

        while (m_phase != Phase::DONE) {
            // Drain buffered entries from the current bucket first.
            while (m_entry_idx < m_bucket_entries.size()) {
                ScannedEntry& e = m_bucket_entries[m_entry_idx++];
                if (e.is_tombstone) continue;
                const uint64_t h = m_snap->hasher.Hash(e.outpoint);
                const size_t check_l0_count = (m_phase == Phase::L0_RUNS) ? m_file_idx : m_snap->l0_runs.size();
                if (IsShadowedByNewerL0(e.outpoint, h, check_l0_count)) {
                    continue;
                }
                m_cur_key = e.outpoint;
                m_cur_val = std::move(e.coin);
                m_valid = true;
                return;
            }
            m_bucket_entries.clear();
            m_entry_idx = 0;

            const HashTableFile* file = CurrentFile();
            if (!file || file->Header().num_pages == 0 || m_next_bucket >= file->Header().num_pages) {
                m_reader.reset();
                m_next_bucket = 0;
                ++m_file_idx;
                if (m_phase == Phase::L0_RUNS && m_file_idx >= m_snap->l0_runs.size()) {
                    m_phase = Phase::L1_SHARDS;
                    m_file_idx = 0;
                } else if (m_phase == Phase::L1_SHARDS && m_file_idx >= NUM_SHARDS) {
                    m_phase = Phase::DONE;
                }
                continue;
            }

            if (!m_reader) {
                m_reader = m_snap->store->OpenSeqRead(file->Filename(), err);
                if (!m_reader || !m_reader->Seek(BUCKET_BYTES, err)) {
                    throw dbwrapper_error(strprintf("HashedCoinsViewCursor open error (%s): %s", file->Filename(), err));
                }
            }

            if (!m_reader->Read(raw, err)) {
                throw dbwrapper_error(strprintf("HashedCoinsViewCursor read error (%s): %s", file->Filename(), err));
            }
            if (!file->DecodePageForScan(m_next_bucket, raw, m_bucket_entries, err)) {
                throw dbwrapper_error(strprintf("HashedCoinsViewCursor decode error (%s): %s", file->Filename(), err));
            }
            ++m_next_bucket;
        }
    }

public:
    explicit HashedCoinsViewCursor(std::shared_ptr<const StoreSnapshot> snap)
        : CCoinsViewCursor{snap->superblock.best_block_hash},
          m_snap{std::move(snap)}
    {
        if (m_snap->l0_runs.empty()) {
            m_phase = Phase::L1_SHARDS;
        }
        AdvanceToNextValid();
    }

    bool GetKey(COutPoint& key) const override
    {
        if (!m_valid) return false;
        key = m_cur_key;
        return true;
    }

    bool GetValue(Coin& coin) const override
    {
        if (!m_valid) return false;
        coin = m_cur_val;
        return true;
    }

    bool Valid() const override { return m_valid; }
    void Next() override { AdvanceToNextValid(); }
};

} // namespace

void Superblock::Encode(std::span<std::byte, BUCKET_BYTES> out) const noexcept
{
    std::memset(out.data(), 0, BUCKET_BYTES);
    WriteLE64(out.data() + 0, SUPERBLOCK_MAGIC);
    WriteLE32(out.data() + 8, SUPERBLOCK_VERSION);
    WriteLE32(out.data() + 12, NUM_SHARDS);
    WriteLE64(out.data() + 16, generation);
    std::memcpy(out.data() + 24, best_block_hash.begin(), 32);
    WriteLE64(out.data() + 56, hash_key_0);
    WriteLE64(out.data() + 64, hash_key_1);
    std::memcpy(out.data() + 72, obfuscation_key.data(), 16);
    WriteLE64(out.data() + 88, next_file_gen);
    WriteLE32(out.data() + 96, static_cast<uint32_t>(l0_runs.size()));
    WriteLE32(out.data() + 100, 0);

    size_t off = 104;
    for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
        WriteLE64(out.data() + off + 0, l1_shards[s].generation);
        WriteLE32(out.data() + off + 8, l1_shards[s].num_pages);
        WriteLE32(out.data() + off + 12, 0);
        off += 16;
    }
    for (size_t i = 0; i < l0_runs.size() && i < MAX_L0_RUNS; ++i) {
        WriteLE64(out.data() + off + 0, l0_runs[i].generation);
        WriteLE32(out.data() + off + 8, l0_runs[i].num_pages);
        WriteLE32(out.data() + off + 12, 0);
        off += 16;
    }

    const uint32_t crc = Crc32c(out.first(BUCKET_BYTES - 4));
    WriteLE32(out.data() + BUCKET_BYTES - 4, crc);
}

bool Superblock::Decode(std::span<const std::byte, BUCKET_BYTES> in, Superblock& out, std::string& err)
{
    const uint32_t stored_crc = ReadLE32(in.data() + BUCKET_BYTES - 4);
    const uint32_t calc_crc = Crc32c(in.first(BUCKET_BYTES - 4));
    if (stored_crc != calc_crc) {
        err = strprintf("superblock CRC32C mismatch (stored=%08x calc=%08x)", stored_crc, calc_crc);
        return false;
    }
    const uint64_t magic = ReadLE64(in.data() + 0);
    if (magic != SUPERBLOCK_MAGIC) {
        err = strprintf("bad superblock magic 0x%016x", magic);
        return false;
    }
    const uint32_t version = ReadLE32(in.data() + 8);
    if (version != SUPERBLOCK_VERSION) {
        err = strprintf("unsupported superblock version %u", version);
        return false;
    }
    const uint32_t num_shards = ReadLE32(in.data() + 12);
    if (num_shards != NUM_SHARDS) {
        err = strprintf("unsupported superblock num_shards %u (expected %u)", num_shards, NUM_SHARDS);
        return false;
    }

    out.generation = ReadLE64(in.data() + 16);
    std::memcpy(out.best_block_hash.begin(), in.data() + 24, 32);
    out.hash_key_0 = ReadLE64(in.data() + 56);
    out.hash_key_1 = ReadLE64(in.data() + 64);
    std::memcpy(out.obfuscation_key.data(), in.data() + 72, 16);
    out.next_file_gen = ReadLE64(in.data() + 88);
    const uint32_t num_l0 = ReadLE32(in.data() + 96);
    if (num_l0 > MAX_L0_RUNS) {
        err = strprintf("superblock num_l0_runs %u exceeds max %u", num_l0, MAX_L0_RUNS);
        return false;
    }

    size_t off = 104;
    for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
        out.l1_shards[s].generation = ReadLE64(in.data() + off + 0);
        out.l1_shards[s].num_pages = ReadLE32(in.data() + off + 8);
        off += 16;
    }
    out.l0_runs.resize(num_l0);
    for (uint32_t i = 0; i < num_l0; ++i) {
        out.l0_runs[i].generation = ReadLE64(in.data() + off + 0);
        out.l0_runs[i].num_pages = ReadLE32(in.data() + off + 8);
        off += 16;
    }
    return true;
}

HashedCoinsViewDB::HashedCoinsViewDB(DBParams db_params, HashedCoinsViewOptions options)
    : m_db_params{std::move(db_params)},
      m_options{std::move(options)}
{
    if (m_options.max_l0_runs == 0 || m_options.max_l0_runs > MAX_L0_RUNS) {
        m_options.max_l0_runs = MAX_L0_RUNS;
    }

    std::string err;
    if (m_db_params.memory_only) {
        m_store = MakeMemoryFileStore();
    } else {
        m_store = MakeDiskFileStore(m_db_params.path, err);
        if (!m_store) {
            throw dbwrapper_error(strprintf("Failed to open hashed coinsdb directory: %s", err));
        }
    }

    if (m_db_params.wipe_data) {
        if (!m_store->WipeAll(err)) {
            throw dbwrapper_error(strprintf("Failed to wipe hashed coinsdb directory %s: %s", m_store->DescribePath(), err));
        }
    }

    auto snap = OpenOrInitialize();
    m_has_coins.store(snap->total_live_entries > 0, std::memory_order_release);
    m_snapshot.Store(std::move(snap));
}

std::shared_ptr<StoreSnapshot> HashedCoinsViewDB::OpenOrInitialize()
{
    std::string err;
    const bool has_sb0 = m_store->FileExists(SUPERBLOCK_FILE_0);
    const bool has_sb1 = m_store->FileExists(SUPERBLOCK_FILE_1);

    auto try_read_sb = [&](const char* filename, Superblock& out, std::string& sb_err) -> bool {
        std::vector<std::byte> raw;
        if (!m_store->ReadFileAll(filename, raw, sb_err)) return false;
        if (raw.size() != BUCKET_BYTES) {
            sb_err = strprintf("%s has invalid size %u (expected %u)", filename, raw.size(), BUCKET_BYTES);
            return false;
        }
        return Superblock::Decode(std::span<const std::byte, BUCKET_BYTES>{raw.data(), BUCKET_BYTES}, out, sb_err);
    };

    if (!has_sb0 && !has_sb1) {
        // Fresh database: initialize empty superblock slot 0.
        auto snap = std::make_shared<StoreSnapshot>();
        snap->store = m_store;
        snap->superblock.generation = 0;
        snap->superblock.next_file_gen = 1;

        if (m_options.deterministic_keys) {
            snap->superblock.hash_key_0 = 0x0706050403020100ULL;
            snap->superblock.hash_key_1 = 0x0F0E0D0C0B0A0908ULL;
            if (m_db_params.obfuscate) {
                for (size_t i = 0; i < 16; ++i) {
                    snap->superblock.obfuscation_key[i] = std::byte{static_cast<unsigned char>(0xA5U ^ i)};
                }
            }
        } else {
            std::array<unsigned char, 16> rand_hash{};
            GetRandBytes(rand_hash);
            snap->superblock.hash_key_0 = ReadLE64(rand_hash.data());
            snap->superblock.hash_key_1 = ReadLE64(rand_hash.data() + 8);
            if (m_db_params.obfuscate) {
                std::array<unsigned char, 16> rand_obf{};
                GetRandBytes(rand_obf);
                std::memcpy(snap->superblock.obfuscation_key.data(), rand_obf.data(), 16);
                // Ensure random obfuscation key is non-zero when obfuscation is enabled.
                bool all_zero = true;
                for (std::byte b : snap->superblock.obfuscation_key) {
                    if (b != std::byte{0}) all_zero = false;
                }
                if (all_zero) snap->superblock.obfuscation_key[0] = std::byte{1};
            }
        }
        snap->hasher = OutPointHasher{snap->superblock.hash_key_0, snap->superblock.hash_key_1};

        std::array<std::byte, BUCKET_BYTES> encoded{};
        snap->superblock.Encode(encoded);
        if (!m_store->WriteFileSync(SUPERBLOCK_FILE_0, encoded, err) ||
            !m_store->SyncDirectory(err)) {
            throw dbwrapper_error(strprintf("Failed to initialize hashed coinsdb superblock in %s: %s",
                                            m_store->DescribePath(), err));
        }

        // Remove any stray managed orphan files if directory wasn't empty.
        std::vector<std::string> files;
        if (m_store->ListFiles(files, err)) {
            for (const auto& f : files) {
                if (IsManagedDataFilename(f)) {
                    std::string rm_err;
                    (void)m_store->RemoveFile(f, rm_err);
                }
            }
        }
        LogInfo("Initialized new hashed coins database in %s", m_store->DescribePath());
        return snap;
    }

    Superblock sb0{};
    Superblock sb1{};
    std::string err0;
    std::string err1;
    const bool valid0 = has_sb0 && try_read_sb(SUPERBLOCK_FILE_0, sb0, err0);
    const bool valid1 = has_sb1 && try_read_sb(SUPERBLOCK_FILE_1, sb1, err1);

    if (!valid0 && !valid1) {
        throw dbwrapper_error(strprintf("Corrupted hashed coinsdb superblocks in %s (slot0: %s; slot1: %s)",
                                        m_store->DescribePath(), err0, err1));
    }

    Superblock chosen{};
    if (valid0 && valid1) {
        chosen = (sb1.generation >= sb0.generation) ? sb1 : sb0;
    } else if (valid0) {
        if (has_sb1) {
            LogWarning("Recovered hashed coinsdb from %s (ignoring corrupt %s: %s)", SUPERBLOCK_FILE_0, SUPERBLOCK_FILE_1, err1);
        }
        chosen = sb0;
    } else {
        if (has_sb0) {
            LogWarning("Recovered hashed coinsdb from %s (ignoring corrupt %s: %s)", SUPERBLOCK_FILE_1, SUPERBLOCK_FILE_0, err0);
        }
        chosen = sb1;
    }

    auto snap = std::make_shared<StoreSnapshot>();
    snap->store = m_store;
    snap->superblock = chosen;
    snap->hasher = OutPointHasher{chosen.hash_key_0, chosen.hash_key_1};

    std::set<std::string> active_files;

    // Open all referenced L1 shard files.
    for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
        const auto& meta = chosen.l1_shards[s];
        if (meta.generation == 0 || meta.num_pages == 0) continue;
        const std::string fname = L1Filename(s, meta.generation);
        auto tbl = HashTableFile::Open(m_store, fname, chosen.obfuscation_key, err);
        if (!tbl) {
            throw dbwrapper_error(strprintf("Failed to open hashed coinsdb L1 shard %s: %s", fname, err));
        }
        if (tbl->Header().shard_id != s ||
            tbl->Header().generation != meta.generation ||
            tbl->Header().num_pages != meta.num_pages) {
            throw dbwrapper_error(strprintf("Hashed coinsdb L1 shard %s metadata mismatch with superblock", fname));
        }
        active_files.insert(fname);
        snap->l1_shards[s] = std::move(tbl);
    }

    // Open all referenced L0 delta runs (newest to oldest).
    snap->l0_runs.reserve(chosen.l0_runs.size());
    for (const auto& meta : chosen.l0_runs) {
        const std::string fname = L0Filename(meta.generation);
        auto tbl = HashTableFile::Open(m_store, fname, chosen.obfuscation_key, err);
        if (!tbl) {
            throw dbwrapper_error(strprintf("Failed to open hashed coinsdb L0 run %s: %s", fname, err));
        }
        if (tbl->Header().shard_id != ALL_SHARDS ||
            tbl->Header().generation != meta.generation ||
            tbl->Header().num_pages != meta.num_pages) {
            throw dbwrapper_error(strprintf("Hashed coinsdb L0 run %s metadata mismatch with superblock", fname));
        }
        active_files.insert(fname);
        snap->l0_runs.push_back(std::move(tbl));
    }

    RecomputeSnapshotStats(*snap);

    // Clean up any unreferenced orphan files left by a prior crash.
    std::vector<std::string> all_files;
    if (m_store->ListFiles(all_files, err)) {
        size_t removed{0};
        for (const auto& f : all_files) {
            if (IsManagedDataFilename(f) && !active_files.contains(f)) {
                std::string rm_err;
                if (m_store->RemoveFile(f, rm_err)) {
                    ++removed;
                }
            }
        }
        if (removed > 0) {
            LogInfo("Removed %u orphan hashed coinsdb file(s) in %s", removed, m_store->DescribePath());
            std::string sync_err;
            (void)m_store->SyncDirectory(sync_err);
        }
    }

    LogInfo("Opened hashed coins database in %s (gen=%u, l1=%.2f MiB, l0=%u runs / %.2f MiB)",
            m_store->DescribePath(),
            snap->superblock.generation,
            snap->total_l1_bytes / double{1_MiB},
            snap->l0_runs.size(),
            snap->total_l0_bytes / double{1_MiB});
    return snap;
}

std::optional<Coin> HashedCoinsViewDB::GetCoin(const COutPoint& outpoint) const
{
    if (!m_has_coins.load(std::memory_order_acquire)) return std::nullopt;
    const auto snap = m_snapshot.Load();
    const uint64_t h = snap->hasher.Hash(outpoint);

    for (const auto& run : snap->l0_runs) {
        const LookupResult res = run->Lookup(outpoint, h, /*need_coin=*/true);
        switch (res.status) {
        case LookupStatus::NOT_FOUND:
            continue;
        case LookupStatus::LIVE:
            return res.coin;
        case LookupStatus::TOMBSTONE:
            return std::nullopt;
        case LookupStatus::IO_OR_CORRUPTION:
            throw dbwrapper_error(strprintf("Hashed coinsdb L0 read failure: %s", res.err));
        }
    }

    const uint32_t shard = OutPointHasher::ShardForHash(h);
    const auto& l1 = snap->l1_shards[shard];
    if (!l1) return std::nullopt;

    const LookupResult res = l1->Lookup(outpoint, h, /*need_coin=*/true);
    switch (res.status) {
    case LookupStatus::NOT_FOUND:
    case LookupStatus::TOMBSTONE:
        return std::nullopt;
    case LookupStatus::LIVE:
        return res.coin;
    case LookupStatus::IO_OR_CORRUPTION:
        throw dbwrapper_error(strprintf("Hashed coinsdb L1 read failure: %s", res.err));
    }
    AssertUnreachable();
}

std::optional<Coin> HashedCoinsViewDB::PeekCoin(const COutPoint& outpoint) const
{
    return GetCoin(outpoint);
}

bool HashedCoinsViewDB::HaveCoin(const COutPoint& outpoint) const
{
    if (!m_has_coins.load(std::memory_order_acquire)) return false;
    const auto snap = m_snapshot.Load();
    const uint64_t h = snap->hasher.Hash(outpoint);

    for (const auto& run : snap->l0_runs) {
        const LookupResult res = run->Lookup(outpoint, h, /*need_coin=*/false);
        switch (res.status) {
        case LookupStatus::NOT_FOUND:
            continue;
        case LookupStatus::LIVE:
            return true;
        case LookupStatus::TOMBSTONE:
            return false;
        case LookupStatus::IO_OR_CORRUPTION:
            throw dbwrapper_error(strprintf("Hashed coinsdb L0 read failure: %s", res.err));
        }
    }

    const uint32_t shard = OutPointHasher::ShardForHash(h);
    const auto& l1 = snap->l1_shards[shard];
    if (!l1) return false;

    const LookupResult res = l1->Lookup(outpoint, h, /*need_coin=*/false);
    switch (res.status) {
    case LookupStatus::NOT_FOUND:
    case LookupStatus::TOMBSTONE:
        return false;
    case LookupStatus::LIVE:
        return true;
    case LookupStatus::IO_OR_CORRUPTION:
        throw dbwrapper_error(strprintf("Hashed coinsdb L1 read failure: %s", res.err));
    }
    AssertUnreachable();
}

uint256 HashedCoinsViewDB::GetBestBlock() const
{
    return m_snapshot.Load()->superblock.best_block_hash;
}

size_t HashedCoinsViewDB::EstimateSize() const
{
    const auto snap = m_snapshot.Load();
    return static_cast<size_t>(snap->total_l1_bytes + snap->total_l0_bytes);
}

std::optional<std::string> HashedCoinsViewDB::GetDBProperty(const std::string& property) const
{
    const auto snap = m_snapshot.Load();
    if (property == "hashed.l0-runs") return strprintf("%u", snap->l0_runs.size());
    if (property == "hashed.l1-bytes") return strprintf("%u", snap->total_l1_bytes);
    if (property == "hashed.l0-bytes") return strprintf("%u", snap->total_l0_bytes);
    if (property == "hashed.live-entries") return strprintf("%u", snap->total_live_entries);
    if (property == "hashed.generation") return strprintf("%u", snap->superblock.generation);
    return std::nullopt;
}

std::unique_ptr<CCoinsViewCursor> HashedCoinsViewDB::Cursor() const
{
    return std::make_unique<HashedCoinsViewCursor>(m_snapshot.Load());
}

void HashedCoinsViewDB::CommitSnapshot(
    const std::shared_ptr<const StoreSnapshot>& old_snap,
    const std::shared_ptr<StoreSnapshot>& new_snap,
    const std::vector<std::shared_ptr<const HashTableFile>>& new_files,
    const std::vector<std::shared_ptr<const HashTableFile>>& replaced_files)
{
    AssertLockHeld(m_write_mutex);
    RecomputeSnapshotStats(*new_snap);

    std::string err;
    if (!m_store->SyncDirectory(err)) {
        for (const auto& f : new_files) {
            if (f) f->MarkObsolete();
        }
        throw dbwrapper_error(strprintf("Hashed coinsdb SyncDirectory before commit failed: %s", err));
    }

    if (m_options.simulate_crash_ratio > 0) {
        FastRandomContext rng;
        if (rng.randrange(m_options.simulate_crash_ratio) == 0) {
            LogError("Simulating a crash before superblock commit. Goodbye.");
            _Exit(0);
        }
    }

    // Once WriteFileSync(sb_file) is attempted, never unlink new_files on error:
    // if the superblock persisted on disk, startup needs those files intact; if not,
    // startup orphan cleanup will remove them safely.
    const std::string sb_file = SuperblockFilename(new_snap->superblock.generation);
    std::array<std::byte, BUCKET_BYTES> encoded{};
    new_snap->superblock.Encode(encoded);
    if (!m_store->WriteFileSync(sb_file, encoded, err) ||
        !m_store->SyncDirectory(err)) {
        throw dbwrapper_error(strprintf("Hashed coinsdb superblock write failed (%s): %s", sb_file, err));
    }

    // Atomically publish new snapshot and update empty-DB fast-path flag.
    m_snapshot.Store(new_snap);
    m_has_coins.store(new_snap->total_live_entries > 0, std::memory_order_release);

    // Mark superseded files obsolete; they will be unlinked once all readers/cursors drop old_snap.
    for (const auto& f : replaced_files) {
        if (f) f->MarkObsolete();
    }
    (void)old_snap;
}

void HashedCoinsViewDB::MergeIntoL1Locked(
    const std::shared_ptr<const StoreSnapshot>& old_snap,
    const uint256& block_hash,
    std::array<std::vector<PendingOp>, NUM_SHARDS>* in_ram_sharded,
    const std::array<std::string, NUM_SHARDS>* spool_files,
    const std::array<uint64_t, NUM_SHARDS>* spool_sizes)
{
    AssertLockHeld(m_write_mutex);

    auto new_snap = std::make_shared<StoreSnapshot>();
    new_snap->store = m_store;
    new_snap->superblock = old_snap->superblock;
    new_snap->superblock.generation = old_snap->superblock.generation + 1;
    new_snap->superblock.best_block_hash = block_hash;
    new_snap->superblock.l0_runs.clear();
    new_snap->hasher = old_snap->hasher;
    new_snap->l1_shards = old_snap->l1_shards;

    const bool has_l0 = !old_snap->l0_runs.empty();

    std::vector<uint32_t> shards_to_merge;
    shards_to_merge.reserve(NUM_SHARDS);
    std::array<uint64_t, NUM_SHARDS> new_gens{};
    uint64_t est_work_bytes{0};
    uint64_t max_spool_bytes{0};

    for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
        const bool has_incoming =
            (in_ram_sharded && !(*in_ram_sharded)[s].empty()) ||
            (spool_sizes && (*spool_sizes)[s] > 0);
        if (!has_l0 && !has_incoming) {
            continue; // Unchanged shard keeps its existing L1 file untouched.
        }
        shards_to_merge.push_back(s);
        new_gens[s] = new_snap->superblock.next_file_gen++;
        if (old_snap->l1_shards[s]) est_work_bytes += old_snap->l1_shards[s]->FileSize();
        if (spool_sizes) {
            est_work_bytes += (*spool_sizes)[s];
            max_spool_bytes = std::max(max_spool_bytes, (*spool_sizes)[s]);
        } else if (in_ram_sharded) {
            est_work_bytes += (*in_ram_sharded)[s].size() * 80;
        }
    }
    est_work_bytes += old_snap->total_l0_bytes;

    std::array<std::shared_ptr<const HashTableFile>, NUM_SHARDS> merged_outputs;
    Mutex err_mutex;
    std::string first_err;
    std::atomic<bool> failed{false};
    std::atomic<size_t> next_task{0};

    auto cleanup_spools = [&]() {
        if (!spool_files) return;
        for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
            if (!(*spool_files)[s].empty()) {
                std::string ignored;
                (void)m_store->RemoveFile((*spool_files)[s], ignored);
            }
        }
    };

    auto merge_one_shard = [&](uint32_t s) {
        std::vector<PendingOp> local_ops;
        std::span<const PendingOp> ops_span;
        std::string local_err;

        if (spool_files && !(*spool_files)[s].empty()) {
            if (!ReadSpoolFile(*m_store, (*spool_files)[s], local_ops, local_err)) {
                LOCK(err_mutex);
                if (first_err.empty()) first_err = local_err;
                failed.store(true, std::memory_order_release);
                return;
            }
            ops_span = local_ops;
        } else if (in_ram_sharded) {
            ops_span = (*in_ram_sharded)[s];
        }

        MergeParams mp;
        mp.store = m_store;
        mp.output_filename = L1Filename(s, new_gens[s]);
        mp.target_shard = s;
        mp.generation = new_gens[s];
        mp.hasher = old_snap->hasher;
        mp.obfuscation_key = old_snap->superblock.obfuscation_key;
        mp.inputs.reserve(old_snap->l0_runs.size() + 1);
        for (const auto& run : old_snap->l0_runs) {
            mp.inputs.push_back(run);
        }
        if (old_snap->l1_shards[s]) {
            mp.inputs.push_back(old_snap->l1_shards[s]);
        }
        mp.incoming_ops = ops_span;
        mp.keep_tombstones = false;
        mp.build_bloom = false;

        auto out = MergeShard(mp, local_err);
        if (!local_err.empty()) {
            LOCK(err_mutex);
            if (first_err.empty()) first_err = local_err;
            failed.store(true, std::memory_order_release);
            return;
        }

        merged_outputs[s] = std::move(out);

        // Free per-shard incoming ops / temp spool immediately to keep peak RAM and disk bounded.
        if (spool_files && !(*spool_files)[s].empty()) {
            std::string ignored;
            (void)m_store->RemoveFile((*spool_files)[s], ignored);
        } else if (in_ram_sharded) {
            std::vector<PendingOp>{}.swap((*in_ram_sharded)[s]);
        }
    };

    const unsigned hw = std::max<unsigned>(1, std::thread::hardware_concurrency());
    size_t max_workers = (hw <= 4) ? std::min<size_t>(2, hw) : 4;
    if (max_spool_bytes > 128_MiB) {
        max_workers = std::min<size_t>(max_workers, 2);
    }
    const size_t num_workers = (shards_to_merge.size() <= 1 || (!spool_files && est_work_bytes < uint64_t{256} * 1024))
        ? 1
        : std::min(max_workers, shards_to_merge.size());

    auto worker_loop = [&]() {
        while (!failed.load(std::memory_order_acquire)) {
            const size_t idx = next_task.fetch_add(1, std::memory_order_relaxed);
            if (idx >= shards_to_merge.size()) break;
            merge_one_shard(shards_to_merge[idx]);
        }
    };

    if (num_workers == 1) {
        worker_loop();
    } else {
        std::vector<std::thread> workers;
        workers.reserve(num_workers - 1);
        for (size_t w = 0; w + 1 < num_workers; ++w) {
            workers.emplace_back([&, w]() {
                util::ThreadRename(strprintf("coinsdb-mrg-%u", w));
                worker_loop();
            });
        }
        worker_loop();
        for (auto& t : workers) t.join();
    }

    cleanup_spools();

    if (failed.load(std::memory_order_acquire)) {
        for (const auto& out : merged_outputs) {
            if (out) out->MarkObsolete();
        }
        throw dbwrapper_error(strprintf("Hashed coinsdb L1 merge failed: %s", first_err));
    }

    std::vector<std::shared_ptr<const HashTableFile>> replaced_files;
    replaced_files.reserve(old_snap->l0_runs.size() + shards_to_merge.size());
    for (const auto& run : old_snap->l0_runs) {
        if (run) replaced_files.push_back(run);
    }

    std::vector<std::shared_ptr<const HashTableFile>> new_files;
    new_files.reserve(shards_to_merge.size());
    for (uint32_t s : shards_to_merge) {
        if (old_snap->l1_shards[s]) {
            replaced_files.push_back(old_snap->l1_shards[s]);
        }
        if (merged_outputs[s]) {
            new_snap->superblock.l1_shards[s] = Superblock::ShardMeta{
                .generation = merged_outputs[s]->Header().generation,
                .num_pages = merged_outputs[s]->Header().num_pages,
            };
            new_files.push_back(merged_outputs[s]);
            new_snap->l1_shards[s] = std::move(merged_outputs[s]);
        } else {
            new_snap->superblock.l1_shards[s] = Superblock::ShardMeta{0, 0};
            new_snap->l1_shards[s].reset();
        }
    }

    CommitSnapshot(old_snap, new_snap, new_files, replaced_files);

    TrimHeapAfterFlush();
}

void HashedCoinsViewDB::BatchWriteEntries(
    size_t dirty_count,
    size_t total_count,
    const uint256& block_hash,
    const std::function<void(CoinsWriteSink&)>& emit_entries)
{
    assert(!block_hash.IsNull());
    LOCK(m_write_mutex);

    LOG_TIME_MILLIS_WITH_CATEGORY(strprintf("write coins cache to hashed coinsdb (%d out of %d cached coins)",
        dirty_count, total_count), BCLog::BENCH);

    const auto old_snap = m_snapshot.Load();
    const OutPointHasher& hasher = old_snap->hasher;
    const uint64_t spool_batch_id = old_snap->superblock.generation + 1;

    struct CollectingSink final : CoinsWriteSink {
        FileStore& store;
        const OutPointHasher& hasher;
        uint64_t spool_threshold_bytes;
        uint64_t spool_batch_id;

        std::vector<PendingOp> in_ram;
        uint64_t est_bytes{0};
        size_t op_count{0};

        bool spooled{false};
        std::array<std::string, NUM_SHARDS> spool_files{};
        std::array<std::unique_ptr<SeqWriter>, NUM_SHARDS> spool_writers{};
        std::array<uint64_t, NUM_SHARDS> spool_sizes{};
        std::vector<unsigned char> scratch;

        CollectingSink(FileStore& st, const OutPointHasher& h, uint64_t threshold, uint64_t batch_id)
            : store{st}, hasher{h}, spool_threshold_bytes{threshold}, spool_batch_id{batch_id} {}

        void CleanupSpools() noexcept
        {
            for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
                if (spool_writers[s]) {
                    std::string ignored;
                    (void)spool_writers[s]->Close(ignored);
                    spool_writers[s].reset();
                }
                if (!spool_files[s].empty()) {
                    std::string ignored;
                    (void)store.RemoveFile(spool_files[s], ignored);
                    spool_files[s].clear();
                }
            }
        }

        void WriteToSpool(const PendingOp& op)
        {
            const uint32_t shard = OutPointHasher::ShardForHash(op.hash);
            std::string err;
            if (!spool_writers[shard]) {
                spool_files[shard] = SpoolFilename(spool_batch_id, shard);
                spool_writers[shard] = store.OpenSeqWrite(spool_files[shard], err);
                if (!spool_writers[shard]) {
                    CleanupSpools();
                    throw dbwrapper_error(strprintf("Failed to create shard spool %s: %s", spool_files[shard], err));
                }
            }
            if (!WriteSpoolOp(*spool_writers[shard], op, scratch, err)) {
                CleanupSpools();
                throw dbwrapper_error(strprintf("Failed to write shard spool %s: %s", spool_files[shard], err));
            }
            spool_sizes[shard] = spool_writers[shard]->BytesWritten();
        }

        void TransitionToSpool()
        {
            spooled = true;
            for (const auto& op : in_ram) {
                WriteToSpool(op);
            }
            std::vector<PendingOp>{}.swap(in_ram);
        }

        void PushOp(PendingOp&& op)
        {
            ++op_count;
            est_bytes += EstimateOpBytes(op);
            if (!spooled && est_bytes >= spool_threshold_bytes) {
                TransitionToSpool();
            }
            if (spooled) {
                WriteToSpool(op);
            } else {
                in_ram.push_back(std::move(op));
            }
        }

        void Write(const COutPoint& outpoint, const Coin& coin) override
        {
            Assert(!coin.IsSpent());
            PendingOp op;
            op.hash = hasher.Hash(outpoint);
            op.outpoint = outpoint;
            op.coin = coin;
            op.is_erase = false;
            PushOp(std::move(op));
        }

        void Erase(const COutPoint& outpoint) override
        {
            PendingOp op;
            op.hash = hasher.Hash(outpoint);
            op.outpoint = outpoint;
            op.is_erase = true;
            PushOp(std::move(op));
        }

        void FinishSpools()
        {
            if (!spooled) return;
            std::string err;
            for (uint32_t s = 0; s < NUM_SHARDS; ++s) {
                if (spool_writers[s]) {
                    spool_sizes[s] = spool_writers[s]->BytesWritten();
                    if (!spool_writers[s]->Close(err)) {
                        CleanupSpools();
                        throw dbwrapper_error(strprintf("Failed to close shard spool %s: %s", spool_files[s], err));
                    }
                    spool_writers[s].reset();
                }
            }
        }
    } sink{*m_store, hasher, m_options.spool_threshold_bytes, spool_batch_id};

    if (dirty_count > 0 && dirty_count * 80 < m_options.spool_threshold_bytes) {
        sink.in_ram.reserve(dirty_count);
    }

    try {
        emit_entries(sink);
        sink.FinishSpools();
    } catch (...) {
        sink.CleanupSpools();
        throw;
    }

    // Case 0: No coin mutations; commit updated best_block_hash in the superblock only.
    if (sink.op_count == 0) {
        auto new_snap = std::make_shared<StoreSnapshot>(*old_snap);
        new_snap->superblock.generation = old_snap->superblock.generation + 1;
        new_snap->superblock.best_block_hash = block_hash;
        CommitSnapshot(old_snap, new_snap, {}, {});
        return;
    }

    const uint64_t merge_threshold = std::max(m_options.min_l1_merge_bytes, old_snap->total_l1_bytes / 4);

    // Case 1: Large flush (or accumulated L0 + incoming crosses merge threshold) -> merge directly into L1.
    if (sink.spooled || (old_snap->total_l0_bytes + sink.est_bytes >= merge_threshold)) {
        if (sink.spooled) {
            MergeIntoL1Locked(old_snap, block_hash, /*in_ram_sharded=*/nullptr, &sink.spool_files, &sink.spool_sizes);
        } else {
            std::array<std::vector<PendingOp>, NUM_SHARDS> sharded;
            for (auto& op : sink.in_ram) {
                const uint32_t s = OutPointHasher::ShardForHash(op.hash);
                sharded[s].push_back(std::move(op));
            }
            std::vector<PendingOp>{}.swap(sink.in_ram);
            MergeIntoL1Locked(old_snap, block_hash, &sharded, /*spool_files=*/nullptr, /*spool_sizes=*/nullptr);
        }
        LogDebug(BCLog::COINDB, "Committed %u changed outputs directly to hashed L1 (gen=%u)",
                 sink.op_count, m_snapshot.Load()->superblock.generation);
        return;
    }

    // Case 2 / Case 3: L0 consolidation (at MAX_L0_RUNS) or L0 append.
    const bool consolidate_l0 = (old_snap->l0_runs.size() >= m_options.max_l0_runs);

    auto new_snap = std::make_shared<StoreSnapshot>();
    new_snap->store = m_store;
    new_snap->superblock = old_snap->superblock;
    new_snap->superblock.generation = old_snap->superblock.generation + 1;
    new_snap->superblock.best_block_hash = block_hash;
    new_snap->hasher = old_snap->hasher;
    new_snap->l1_shards = old_snap->l1_shards;

    const uint64_t new_l0_gen = new_snap->superblock.next_file_gen++;
    MergeParams mp;
    mp.store = m_store;
    mp.output_filename = L0Filename(new_l0_gen);
    mp.target_shard = ALL_SHARDS;
    mp.generation = new_l0_gen;
    mp.hasher = old_snap->hasher;
    mp.obfuscation_key = old_snap->superblock.obfuscation_key;
    if (consolidate_l0) {
        mp.inputs = old_snap->l0_runs; // newest-to-oldest
    }
    mp.incoming_ops = sink.in_ram;
    mp.keep_tombstones = true;
    mp.build_bloom = true;

    std::string err;
    auto new_l0 = MergeShard(mp, err);
    std::vector<PendingOp>{}.swap(sink.in_ram);
    if (!err.empty()) {
        throw dbwrapper_error(strprintf("Hashed coinsdb L0 write failed: %s", err));
    }

    std::vector<std::shared_ptr<const HashTableFile>> replaced_files;
    if (consolidate_l0) {
        replaced_files = old_snap->l0_runs;
        new_snap->superblock.l0_runs.clear();
        new_snap->l0_runs.clear();
        if (new_l0) {
            new_snap->superblock.l0_runs.push_back(Superblock::L0Meta{
                .generation = new_l0->Header().generation,
                .num_pages = new_l0->Header().num_pages,
            });
            new_snap->l0_runs.push_back(new_l0);
        }
    } else {
        // Prepend new_l0 so l0_runs stays ordered NEWEST to OLDEST.
        new_snap->superblock.l0_runs.clear();
        new_snap->l0_runs.clear();
        if (new_l0) {
            new_snap->superblock.l0_runs.push_back(Superblock::L0Meta{
                .generation = new_l0->Header().generation,
                .num_pages = new_l0->Header().num_pages,
            });
            new_snap->l0_runs.push_back(new_l0);
        }
        for (size_t i = 0; i < old_snap->l0_runs.size(); ++i) {
            new_snap->superblock.l0_runs.push_back(old_snap->superblock.l0_runs[i]);
            new_snap->l0_runs.push_back(old_snap->l0_runs[i]);
        }
    }

    std::vector<std::shared_ptr<const HashTableFile>> new_files;
    if (new_l0) new_files.push_back(new_l0);
    CommitSnapshot(old_snap, new_snap, new_files, replaced_files);

    TrimHeapAfterFlush();
    LogDebug(BCLog::COINDB, "Committed %u changed outputs to hashed L0 (%s, runs=%u, gen=%u)",
             sink.op_count,
             consolidate_l0 ? "consolidated" : "appended",
             new_snap->l0_runs.size(),
             new_snap->superblock.generation);
}

void HashedCoinsViewDB::BatchWrite(CoinsViewCacheCursor& cursor, const uint256& block_hash)
{
    BatchWriteEntries(cursor.GetDirtyCount(), cursor.GetTotalCount(), block_hash, [&](CoinsWriteSink& sink) {
        for (auto it{cursor.Begin()}; it != cursor.End();) {
            if (it->second.IsDirty()) {
                if (it->second.coin.IsSpent()) {
                    sink.Erase(it->first);
                } else {
                    sink.Write(it->first, it->second.coin);
                }
            }
            it = cursor.NextAndMaybeErase(*it);
        }
    });
}

void HashedCoinsViewDB::CompactFull()
{
    LOCK(m_write_mutex);
    const auto old_snap = m_snapshot.Load();
    if (old_snap->l0_runs.empty()) return;

    LOG_TIME_MILLIS_WITH_CATEGORY(strprintf("compact hashed coinsdb (%u L0 runs, %.2f MiB)",
        old_snap->l0_runs.size(), old_snap->total_l0_bytes / double{1_MiB}), BCLog::BENCH);

    MergeIntoL1Locked(old_snap, old_snap->superblock.best_block_hash,
                      /*in_ram_sharded=*/nullptr, /*spool_files=*/nullptr, /*spool_sizes=*/nullptr);
}

bool HashedCoinsViewDB::ExistsAt(const fs::path& dir)
{
    std::error_code ec;
    return std::filesystem::exists((dir / SUPERBLOCK_FILE_0).std_path(), ec) ||
           std::filesystem::exists((dir / SUPERBLOCK_FILE_1).std_path(), ec);
}

void HashedCoinsViewDB::Destroy(const fs::path& dir)
{
    std::error_code ec;
    if (!std::filesystem::exists(dir.std_path(), ec)) return;
    fs::remove(dir / SUPERBLOCK_FILE_0, ec);
    fs::remove(dir / SUPERBLOCK_FILE_1, ec);
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) {
            const std::string name = fs::PathToString(entry.path().filename());
            if (IsManagedDataFilename(name)) {
                fs::remove(entry.path(), ec);
            }
        }
    }
}

} // namespace coinsdb
