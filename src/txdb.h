// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_TXDB_H
#define BITCOIN_TXDB_H

#include <coins.h>
#include <dbwrapper.h>
#include <kernel/caches.h>
#include <kernel/cs_main.h>
#include <sync.h>
#include <util/fs.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

class COutPoint;
class uint256;

namespace coinsdb {
class HashedCoinsViewDB;
} // namespace coinsdb

//! Chainstate UTXO database backend selection.
enum class CoinsDBBackend : uint8_t {
    //! Auto-detect existing database format on disk (defaulting to LevelDB for fresh dirs).
    AUTO,
    //! Traditional LevelDB backend.
    LEVELDB,
    //! Custom 2-level sharded hash-table backend.
    HASHED,
};

//! User-controlled performance and debug options.
struct CoinsViewOptions {
    //! Maximum database write batch size in bytes.
    uint64_t batch_write_bytes{DEFAULT_DB_CACHE_BATCH};
    //! If non-zero, randomly exit when the database is flushed with (1/ratio) probability.
    int simulate_crash_ratio{0};
    //! Backend storage engine for chainstate/.
    CoinsDBBackend backend{CoinsDBBackend::AUTO};
};

/** CCoinsView backed by the coin database (chainstate/) */
class CCoinsViewDB final : public CCoinsView
{
protected:
    DBParams m_db_params;
    CoinsViewOptions m_options;
    //! Prevents CompactFull() from using m_db while ResizeCache() replaces it.
    Mutex m_db_mutex;
    //! Pins m_db alive for concurrent off-cs_main readers while allowing ResizeCache() to reopen it safely.
    mutable std::shared_mutex m_db_rw_mutex;
    std::unique_ptr<CDBWrapper> m_db;
    //! Non-null when using the custom hashed coinsdb backend instead of LevelDB.
    std::unique_ptr<coinsdb::HashedCoinsViewDB> m_hashed_db;
    //! False while the underlying LevelDB contains zero DB_COIN entries, allowing
    //! concurrent readers to short-circuit empty-DB misses without LevelDB lock contention.
    std::atomic<bool> m_has_coins{true};
    std::shared_future<void> m_compaction;
public:
    explicit CCoinsViewDB(DBParams db_params, CoinsViewOptions options);
    ~CCoinsViewDB() override;

    std::optional<Coin> GetCoin(const COutPoint& outpoint) const override;
    std::optional<Coin> PeekCoin(const COutPoint& outpoint) const override;
    bool HaveCoin(const COutPoint& outpoint) const override;
    uint256 GetBestBlock() const override;
    std::vector<uint256> GetHeadBlocks() const override;
    void BatchWrite(CoinsViewCacheCursor& cursor, const uint256& block_hash) override;
    void BatchWriteEntries(
        size_t dirty_count,
        size_t total_count,
        const uint256& block_hash,
        const std::function<void(CoinsWriteSink&)>& emit_entries,
        bool txid_prefix_grouped = false) override;
    //! Get a cursor to iterate over the whole state.
    std::unique_ptr<CCoinsViewCursor> Cursor() const;

    //! Whether an unsupported database format is used.
    bool NeedsUpgrade();
    size_t EstimateSize() const override;
    bool NeedsSortedBatchWrites() const noexcept override;

    //! Dynamically alter the underlying leveldb cache size.
    void ResizeCache(size_t new_cache_size) EXCLUSIVE_LOCKS_REQUIRED(cs_main, !m_db_mutex);

    bool IsMemoryOnly() const { return m_db_params.memory_only; }

    //! Perform a full compaction of the underlying LevelDB on a one-shot background thread.
    std::shared_future<void> CompactFullAsync() EXCLUSIVE_LOCKS_REQUIRED(cs_main, !m_db_mutex);

    //! Return an underlying LevelDB property value, if available.
    std::optional<std::string> GetDBProperty(const std::string& property);
};

#endif // BITCOIN_TXDB_H
