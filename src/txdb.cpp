// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <txdb.h>

#include <coins.h>
#include <coinsdb_hashed.h>
#include <dbwrapper.h>
#include <logging/timer.h>
#include <primitives/transaction.h>
#include <random.h>
#include <serialize.h>
#include <uint256.h>
#include <util/byte_units.h>
#include <util/check.h>
#include <util/log.h>
#include <util/threadnames.h>
#include <util/vector.h>

#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <iterator>
#include <system_error>
#include <utility>

static constexpr uint8_t DB_COIN{'C'};
static constexpr uint8_t DB_BEST_BLOCK{'B'};
static constexpr uint8_t DB_HEAD_BLOCKS{'H'};
// Keys used in previous version that might still be found in the DB:
static constexpr uint8_t DB_COINS{'c'};

// Threshold for warning when writing this many dirty cache entries to disk.
static constexpr size_t WARN_FLUSH_COINS_COUNT{10'000'000};

bool CCoinsViewDB::NeedsUpgrade()
{
    if (m_hashed_db) return false;
    std::shared_lock rw_lock{m_db_rw_mutex};
    std::unique_ptr<CDBIterator> cursor{m_db->NewIterator()};
    // DB_COINS was deprecated in v0.15.0, commit
    // 1088b02f0ccd7358d2b7076bb9e122d59d502d02
    cursor->Seek(std::make_pair(DB_COINS, uint256{}));
    return cursor->Valid();
}

namespace {

struct CoinEntry {
    COutPoint* outpoint;
    uint8_t key{DB_COIN};
    explicit CoinEntry(const COutPoint* ptr) : outpoint(const_cast<COutPoint*>(ptr)) {}

    SERIALIZE_METHODS(CoinEntry, obj) { READWRITE(obj.key, obj.outpoint->hash, VARINT(obj.outpoint->n)); }
};

bool ResolveUseHashedBackend(const DBParams& db_params, CoinsDBBackend requested)
{
    if (db_params.memory_only) {
        return requested == CoinsDBBackend::HASHED;
    }

    if (db_params.wipe_data) {
        const bool use_hashed = (requested == CoinsDBBackend::HASHED);
        if (use_hashed) {
            (void)DestroyDB(fs::PathToString(db_params.path));
        } else {
            coinsdb::HashedCoinsViewDB::Destroy(db_params.path);
        }
        return use_hashed;
    }

    std::error_code ec;
    const bool has_hashed = coinsdb::HashedCoinsViewDB::ExistsAt(db_params.path);
    const bool has_leveldb = std::filesystem::exists((db_params.path / "CURRENT").std_path(), ec);

    switch (requested) {
    case CoinsDBBackend::AUTO:
        if (has_hashed && has_leveldb) {
            throw dbwrapper_error(strprintf(
                "Chainstate directory %s contains both LevelDB and hashed coins database files; restart with -reindex-chainstate",
                fs::PathToString(db_params.path)));
        }
        return has_hashed;
    case CoinsDBBackend::HASHED:
        if (has_leveldb && !has_hashed) {
            throw dbwrapper_error(strprintf(
                "Chainstate directory %s contains a LevelDB coins database; restart with -reindex-chainstate to switch to -coinsdb=hashed",
                fs::PathToString(db_params.path)));
        }
        return true;
    case CoinsDBBackend::LEVELDB:
        if (has_hashed && !has_leveldb) {
            throw dbwrapper_error(strprintf(
                "Chainstate directory %s contains a hashed coins database; restart with -reindex-chainstate to switch to -coinsdb=leveldb",
                fs::PathToString(db_params.path)));
        }
        return false;
    }
    AssertUnreachable();
}

} // namespace

CCoinsViewDB::CCoinsViewDB(DBParams db_params, CoinsViewOptions options) :
    m_db_params{std::move(db_params)},
    m_options{std::move(options)}
{
    if (ResolveUseHashedBackend(m_db_params, m_options.backend)) {
        coinsdb::HashedCoinsViewOptions hashed_opts;
        hashed_opts.simulate_crash_ratio = m_options.simulate_crash_ratio;
        m_hashed_db = std::make_unique<coinsdb::HashedCoinsViewDB>(m_db_params, hashed_opts);
        m_has_coins.store(true, std::memory_order_release);
        return;
    }

    m_db = std::make_unique<CDBWrapper>(m_db_params);
    bool has_coins = false;
    if (!m_db_params.wipe_data) {
        std::unique_ptr<CDBIterator> cursor{m_db->NewIterator()};
        cursor->Seek(DB_COIN);
        cursor->CheckStatus();
        uint8_t prefix{0};
        if (cursor->Valid() && cursor->GetKey(prefix) && prefix == DB_COIN) {
            has_coins = true;
        }
    }
    m_has_coins.store(has_coins, std::memory_order_release);
}

CCoinsViewDB::~CCoinsViewDB()
{
    if (m_compaction.valid()) {
        if (m_compaction.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
            LogInfo("Waiting for background chainstate compaction of %s", fs::PathToString(m_db_params.path));
        }
        m_compaction.wait();
    }
}

void CCoinsViewDB::ResizeCache(size_t new_cache_size)
{
    if (m_hashed_db) return;
    // We can't do this operation with an in-memory DB since we'll lose all the coins upon
    // reset.
    if (!m_db_params.memory_only) {
        // Hold m_db_mutex (against CompactFullAsync) and exclusive m_db_rw_mutex (against
        // concurrent off-cs_main PeekCoin/HaveCoin readers) while reopening LevelDB.
        LOCK(m_db_mutex);
        std::unique_lock rw_lock{m_db_rw_mutex};
        m_db.reset();
        m_db_params.cache_bytes = new_cache_size;
        m_db_params.wipe_data = false;
        m_db = std::make_unique<CDBWrapper>(m_db_params);
    }
}

std::optional<Coin> CCoinsViewDB::GetCoin(const COutPoint& outpoint) const
{
    if (m_hashed_db) return m_hashed_db->GetCoin(outpoint);
    if (!m_has_coins.load(std::memory_order_acquire)) return std::nullopt;
    std::shared_lock rw_lock{m_db_rw_mutex};
    Coin coin;
    const CDBWrapper::ReadStatus res = m_db->TryRead(CoinEntry(&outpoint), coin);
    if (!res) {
        // Propagate errors so CCoinsViewErrorCatcher triggers a clean shutdown.
        switch (const auto& [err_code, err_msg] = res.error(); err_code) {
            case CDBWrapper::ReadFailure::Code::DeserializationError:
                throw dbwrapper_error{strprintf("Coin deserialization failure: %s", err_msg)};
            case CDBWrapper::ReadFailure::Code::DatabaseError:
                throw dbwrapper_error{strprintf("Coin DB read failure: %s", err_msg)};
        } // no default case, so the compiler can warn about missing cases
        AssertUnreachable();
    }

    // Check whether the coin exists
    if (!res.value()) return std::nullopt;
    // Coin found, ensure UTXO database never contains spent coins
    Assert(!coin.IsSpent());
    return coin;
}

std::optional<Coin> CCoinsViewDB::PeekCoin(const COutPoint& outpoint) const
{
    if (m_hashed_db) return m_hashed_db->PeekCoin(outpoint);
    return GetCoin(outpoint);
}

bool CCoinsViewDB::HaveCoin(const COutPoint& outpoint) const
{
    if (m_hashed_db) return m_hashed_db->HaveCoin(outpoint);
    if (!m_has_coins.load(std::memory_order_acquire)) return false;
    std::shared_lock rw_lock{m_db_rw_mutex};
    return m_db->Exists(CoinEntry(&outpoint));
}

uint256 CCoinsViewDB::GetBestBlock() const {
    if (m_hashed_db) return m_hashed_db->GetBestBlock();
    std::shared_lock rw_lock{m_db_rw_mutex};
    uint256 hashBestChain;
    if (!m_db->Read(DB_BEST_BLOCK, hashBestChain))
        return uint256();
    return hashBestChain;
}

std::vector<uint256> CCoinsViewDB::GetHeadBlocks() const {
    if (m_hashed_db) return m_hashed_db->GetHeadBlocks();
    std::shared_lock rw_lock{m_db_rw_mutex};
    std::vector<uint256> vhashHeadBlocks;
    if (!m_db->Read(DB_HEAD_BLOCKS, vhashHeadBlocks)) {
        return std::vector<uint256>();
    }
    return vhashHeadBlocks;
}

void CCoinsViewDB::BatchWriteEntries(
    size_t dirty_count,
    size_t total_count,
    const uint256& block_hash,
    const std::function<void(CoinsWriteSink&)>& emit_entries,
    bool txid_prefix_grouped)
{
    if (m_hashed_db) {
        m_hashed_db->BatchWriteEntries(dirty_count, total_count, block_hash, emit_entries, txid_prefix_grouped);
        return;
    }
    std::shared_lock rw_lock{m_db_rw_mutex};
    CDBBatch batch(*m_db);
    assert(!block_hash.IsNull());

    uint256 old_tip;
    if (!m_db->Read(DB_BEST_BLOCK, old_tip)) {
        old_tip.SetNull();
    }
    if (old_tip.IsNull()) {
        // We may be in the middle of replaying.
        std::vector<uint256> old_heads;
        if (!m_db->Read(DB_HEAD_BLOCKS, old_heads)) {
            old_heads.clear();
        }
        if (old_heads.size() == 2) {
            if (old_heads[0] != block_hash) {
                LogError("The coins database detected an inconsistent state, likely due to a previous crash or shutdown. You will need to restart bitcoind with the -reindex-chainstate or -reindex configuration option.\n");
            }
            assert(old_heads[0] == block_hash);
            old_tip = old_heads[1];
        }
    }

    if (dirty_count > WARN_FLUSH_COINS_COUNT) LogWarning("Flushing large (%d entries) UTXO set to disk, it may take several minutes", dirty_count);
    LOG_TIME_MILLIS_WITH_CATEGORY(strprintf("write coins cache to disk (%d out of %d cached coins)",
        dirty_count, total_count), BCLog::BENCH);

    // In the first batch, mark the database as being in the middle of a
    // transition from old_tip to block_hash.
    // A vector is used for future extensibility, as we may want to support
    // interrupting after partial writes from multiple independent reorgs.
    batch.Erase(DB_BEST_BLOCK);
    batch.Write(DB_HEAD_BLOCKS, Vector(block_hash, old_tip));

    struct DBCoinsWriteSink final : CoinsWriteSink {
        CDBWrapper& db;
        CDBBatch& batch;
        const CoinsViewOptions& options;
        std::atomic<bool>& has_coins;
        size_t written{0};

        DBCoinsWriteSink(CDBWrapper& d, CDBBatch& b, const CoinsViewOptions& o, std::atomic<bool>& hc)
            : db{d}, batch{b}, options{o}, has_coins{hc} {}

        void MaybeFlushBatch()
        {
            if (batch.ApproximateSize() > options.batch_write_bytes) {
                LogDebug(BCLog::COINDB, "Writing partial batch of %.2f MiB\n", batch.ApproximateSize() / double(1_MiB));
                db.WriteBatch(batch);
                batch.Clear();
                if (options.simulate_crash_ratio) {
                    static FastRandomContext rng;
                    if (rng.randrange(options.simulate_crash_ratio) == 0) {
                        LogError("Simulating a crash. Goodbye.");
                        _Exit(0);
                    }
                }
            }
        }

        void Write(const COutPoint& outpoint, const Coin& coin) override
        {
            if (!has_coins.load(std::memory_order_relaxed)) {
                has_coins.store(true, std::memory_order_release);
            }
            CoinEntry entry(&outpoint);
            batch.Write(entry, coin);
            ++written;
            MaybeFlushBatch();
        }

        void Erase(const COutPoint& outpoint) override
        {
            CoinEntry entry(&outpoint);
            batch.Erase(entry);
            ++written;
            MaybeFlushBatch();
        }
    } sink{*m_db, batch, m_options, m_has_coins};

    emit_entries(sink);

    // In the last batch, mark the database as consistent with block_hash again.
    batch.Erase(DB_HEAD_BLOCKS);
    batch.Write(DB_BEST_BLOCK, block_hash);

    LogDebug(BCLog::COINDB, "Writing final batch of %.2f MiB\n", batch.ApproximateSize() / double(1_MiB));
    m_db->WriteBatch(batch);
    LogDebug(BCLog::COINDB, "Committed %u changed transaction outputs (out of %u) to coin database...", (unsigned int)sink.written, (unsigned int)total_count);
}

void CCoinsViewDB::BatchWrite(CoinsViewCacheCursor& cursor, const uint256& block_hash)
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

size_t CCoinsViewDB::EstimateSize() const
{
    if (m_hashed_db) return m_hashed_db->EstimateSize();
    std::shared_lock rw_lock{m_db_rw_mutex};
    return m_db->EstimateSize(DB_COIN, uint8_t(DB_COIN + 1));
}

bool CCoinsViewDB::NeedsSortedBatchWrites() const noexcept
{
    return m_hashed_db == nullptr;
}

std::optional<std::string> CCoinsViewDB::GetDBProperty(const std::string& property)
{
    if (m_hashed_db) return m_hashed_db->GetDBProperty(property);
    std::shared_lock rw_lock{m_db_rw_mutex};
    return m_db->GetProperty(property);
}

std::shared_future<void> CCoinsViewDB::CompactFullAsync()
{
    AssertLockHeld(::cs_main);
    if (m_compaction.valid() && m_compaction.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return m_compaction;
    m_compaction = std::async(std::launch::async, [this] {
        try {
            util::ThreadRename("utxocompact");
            if (m_hashed_db) {
                m_hashed_db->CompactFull();
                return;
            }
            LOCK(m_db_mutex);
            std::shared_lock rw_lock{m_db_rw_mutex};

            m_db->CompactFull();
        } catch (const std::exception& e) {
            LogWarning("Failed chainstate compaction (%s)", e.what());
        }
    }).share();
    return m_compaction;
}

/** Specialization of CCoinsViewCursor to iterate over a CCoinsViewDB */
class CCoinsViewDBCursor: public CCoinsViewCursor
{
public:
    // Prefer using CCoinsViewDB::Cursor() since we want to perform some
    // cache warmup on instantiation.
    CCoinsViewDBCursor(std::shared_lock<std::shared_mutex>&& db_lock, CDBIterator* pcursorIn, const uint256& in_block_hash):
        CCoinsViewCursor(in_block_hash), m_db_lock(std::move(db_lock)), pcursor(pcursorIn) {}
    ~CCoinsViewDBCursor() = default;

    bool GetKey(COutPoint &key) const override;
    bool GetValue(Coin &coin) const override;

    bool Valid() const override;
    void Next() override;

private:
    // Declared before pcursor so pcursor is destroyed before m_db_lock is released.
    std::shared_lock<std::shared_mutex> m_db_lock;
    std::unique_ptr<CDBIterator> pcursor;
    std::pair<char, COutPoint> keyTmp;

    friend class CCoinsViewDB;
};

std::unique_ptr<CCoinsViewCursor> CCoinsViewDB::Cursor() const
{
    if (m_hashed_db) return m_hashed_db->Cursor();
    std::shared_lock rw_lock{m_db_rw_mutex};
    uint256 best_block;
    if (!m_db->Read(DB_BEST_BLOCK, best_block)) {
        best_block.SetNull();
    }
    auto i = std::make_unique<CCoinsViewDBCursor>(
        std::move(rw_lock),
        const_cast<CDBWrapper&>(*m_db).NewIterator(/*use_snapshot=*/true),
        best_block);
    /* It seems that there are no "const iterators" for LevelDB.  Since we
       only need read operations on it, use a const-cast to get around
       that restriction.  */
    i->pcursor->Seek(DB_COIN);
    // Cache key of first record
    if (i->pcursor->Valid()) {
        CoinEntry entry(&i->keyTmp.second);
        i->pcursor->GetKey(entry);
        i->keyTmp.first = entry.key;
    } else {
        i->keyTmp.first = 0; // Make sure Valid() and GetKey() return false
    }
    return i;
}

bool CCoinsViewDBCursor::GetKey(COutPoint &key) const
{
    // Return cached key
    if (keyTmp.first == DB_COIN) {
        key = keyTmp.second;
        return true;
    }
    return false;
}

bool CCoinsViewDBCursor::GetValue(Coin &coin) const
{
    return pcursor->GetValue(coin);
}

bool CCoinsViewDBCursor::Valid() const
{
    return keyTmp.first == DB_COIN;
}

void CCoinsViewDBCursor::Next()
{
    pcursor->Next();
    CoinEntry entry(&keyTmp.second);
    if (!pcursor->Valid() || !pcursor->GetKey(entry)) {
        keyTmp.first = 0; // Invalidate cached key after last record so that Valid() and GetKey() return false
    } else {
        keyTmp.first = entry.key;
    }
}
