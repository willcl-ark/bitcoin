// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <coinsdb_table.h>

#include <compressor.h>
#include <crypto/common.h>
#include <serialize.h>
#include <span.h>
#include <streams.h>
#include <tinyformat.h>
#include <util/check.h>
#include <util/overflow.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace coinsdb {

namespace {

constexpr uint64_t MAX_PREFIX48{0xFFFFFFFFFFFFULL};

uint32_t BlobCrcSeed(uint32_t shard_id, uint64_t blob_rel_offset, uint64_t generation) noexcept
{
    std::array<std::byte, 20> buf{};
    WriteLE32(buf.data() + 0, shard_id);
    WriteLE64(buf.data() + 4, blob_rel_offset);
    WriteLE64(buf.data() + 12, generation);
    return Crc32c(buf);
}

//! Zero-allocation adapter appending serialized Bitcoin Core objects directly into a std::vector<std::byte>.
struct ByteVecWriter {
    std::vector<std::byte>& dst;

    void write(std::span<const std::byte> src)
    {
        dst.insert(dst.end(), src.begin(), src.end());
    }

    template <typename T>
    ByteVecWriter& operator<<(const T& obj)
    {
        ::Serialize(*this, obj);
        return *this;
    }
};

bool ValidEntryFlags(uint8_t flags) noexcept
{
    if ((flags & ~ENTRY_KNOWN_FLAGS) != 0) return false;
    const bool live = (flags & ENTRY_LIVE) != 0;
    const bool tomb = (flags & ENTRY_TOMBSTONE) != 0;
    if (live == tomb) return false;
    if (tomb && (flags & (ENTRY_BLOB_SCRIPT | ENTRY_COINBASE)) != 0) return false;
    return true;
}

//! Skip an entry's value bytes in `r` without allocating any CScript/Coin.
bool SkipEntryValue(SpanReader& r, uint8_t flags, std::string& err)
{
    if (flags & ENTRY_TOMBSTONE) return true;
    try {
        uint32_t height{0};
        r >> VARINT(height);
        uint64_t comp_amount{0};
        r >> VARINT(comp_amount);
        if (flags & ENTRY_BLOB_SCRIPT) {
            r.ignore(12); // uint64_t blob_rel_offset + uint32_t blob_len
        } else {
            unsigned int nsize{0};
            r >> VARINT(nsize);
            if (nsize < ScriptCompression::nSpecialScripts) {
                r.ignore(GetSpecialScriptSize(nsize));
            } else {
                r.ignore(nsize - ScriptCompression::nSpecialScripts);
            }
        }
        return true;
    } catch (const std::exception& e) {
        err = strprintf("corrupt page entry while skipping: %s", e.what());
        return false;
    }
}

bool DecodeLiveCoinValue(
    SpanReader& r,
    uint8_t flags,
    const HashTableFile& file,
    Coin& coin,
    std::string& err)
{
    try {
        uint32_t height{0};
        r >> VARINT(height);
        coin.nHeight = height;
        coin.fCoinBase = (flags & ENTRY_COINBASE) != 0;
        if (flags & ENTRY_BLOB_SCRIPT) {
            r >> Using<AmountCompression>(coin.out.nValue);
            std::array<std::byte, 12> blob_ref{};
            r.read(blob_ref);
            const uint64_t blob_rel_offset = ReadLE64(blob_ref.data());
            const uint32_t blob_len = ReadLE32(blob_ref.data() + 8);
            std::vector<std::byte> raw_script;
            if (!file.ReadBlobScript(blob_rel_offset, blob_len, raw_script, err)) {
                return false;
            }
            const auto* ptr = reinterpret_cast<const unsigned char*>(raw_script.data());
            coin.out.scriptPubKey.assign(ptr, ptr + raw_script.size());
        } else {
            r >> Using<TxOutCompression>(coin.out);
        }
        if (coin.IsSpent()) {
            err = "decoded spent coin from LIVE page entry";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        err = strprintf("corrupt LIVE coin entry: %s", e.what());
        return false;
    }
}

bool VerifyPageHeader(
    std::span<const std::byte, BUCKET_BYTES> raw,
    uint32_t shard_id,
    uint32_t page_id,
    uint64_t generation,
    uint16_t& entry_count,
    uint16_t& used_bytes,
    std::string& err)
{
    const uint32_t stored_crc = ReadLE32(raw.data());
    const uint32_t seed = BucketCrcSeed(shard_id, page_id, generation);
    const uint32_t calc_crc = Crc32cExtend(seed, raw.subspan(4));
    if (stored_crc != calc_crc) {
        err = strprintf("page CRC32C mismatch (shard=%u page=%u gen=%u: stored=%08x calc=%08x)",
                        shard_id, page_id, generation, stored_crc, calc_crc);
        return false;
    }
    entry_count = ReadLE16(raw.data() + 4);
    used_bytes = ReadLE16(raw.data() + 6);
    if (used_bytes > PAGE_PAYLOAD_BYTES) {
        err = strprintf("page used_bytes %u exceeds %u (shard=%u page=%u)",
                        used_bytes, PAGE_PAYLOAD_BYTES, shard_id, page_id);
        return false;
    }
    return true;
}

void FinalizePage(
    std::span<std::byte, BUCKET_BYTES> page,
    uint32_t shard_id,
    uint32_t page_id,
    uint64_t generation,
    uint16_t entry_count,
    uint16_t used_bytes,
    const std::array<std::byte, 16>& obf_key) noexcept
{
    if (used_bytes < PAGE_PAYLOAD_BYTES) {
        std::memset(page.data() + PAGE_HEADER_BYTES + used_bytes, 0, PAGE_PAYLOAD_BYTES - used_bytes);
    }
    XorObfuscate(page.subspan(PAGE_HEADER_BYTES, used_bytes), obf_key, 0);
    WriteLE16(page.data() + 4, entry_count);
    WriteLE16(page.data() + 6, used_bytes);
    WriteLE64(page.data() + 8, 0);
    const uint32_t seed = BucketCrcSeed(shard_id, page_id, generation);
    const uint32_t crc = Crc32cExtend(seed, page.subspan(4));
    WriteLE32(page.data(), crc);
}

//! Zero-allocation metadata pointing directly into a decoded 4 KiB page payload buffer during merges.
struct PageEntryMeta {
    uint64_t hash{0};
    COutPoint outpoint;
    uint16_t record_off{0}; //!< Offset in page_payload of [txid][VARINT(vout)][flags][value_prefix]
    uint16_t record_len{0}; //!< Length of serialized page record (for blob entries, excludes trailing 12B blob_ref)
    uint8_t flags{0};
    uint64_t source_blob_offset{0};
    uint32_t source_blob_len{0};
};

inline int CompareKey(
    uint64_t ha, const std::byte* txid_a, uint32_t vout_a,
    uint64_t hb, const std::byte* txid_b, uint32_t vout_b) noexcept
{
    if (ha != hb) return ha < hb ? -1 : 1;
    const int cmp = std::memcmp(txid_a, txid_b, 32);
    if (cmp != 0) return cmp;
    if (vout_a != vout_b) return vout_a < vout_b ? -1 : 1;
    return 0;
}

bool KeyLess(uint64_t ha, const COutPoint& oa, uint64_t hb, const COutPoint& ob) noexcept
{
    return ha != hb ? ha < hb : oa < ob;
}

bool DecodePageEntriesForMerge(
    std::span<const std::byte, BUCKET_BYTES> raw,
    const HashTableFile& src_file,
    uint32_t page_id,
    const OutPointHasher& hasher,
    std::array<std::byte, PAGE_PAYLOAD_BYTES>& page_payload,
    std::vector<PageEntryMeta>& out,
    std::string& err)
{
    out.clear();
    uint16_t entry_count{0};
    uint16_t used_bytes{0};
    if (!VerifyPageHeader(raw, src_file.Header().shard_id, page_id, src_file.Header().generation,
                          entry_count, used_bytes, err)) {
        return false;
    }

    if (used_bytes > 0) {
        std::memcpy(page_payload.data(), raw.data() + PAGE_HEADER_BYTES, used_bytes);
        XorObfuscate(std::span{page_payload}.first(used_bytes), src_file.ObfuscationKey(), 0);
    }

    SpanReader r{std::span<const std::byte>{page_payload.data(), used_bytes}};
    out.reserve(entry_count);

    for (uint16_t i = 0; i < entry_count; ++i) {
        PageEntryMeta e;
        const std::byte* rec_start = r.data();
        try {
            r >> e.outpoint.hash >> VARINT(e.outpoint.n) >> e.flags;
        } catch (const std::exception& ex) {
            err = strprintf("corrupt entry key in merge (file=%s page=%u): %s",
                            src_file.Filename(), page_id, ex.what());
            return false;
        }
        if (!ValidEntryFlags(e.flags)) {
            err = strprintf("invalid entry flags 0x%02x in merge (file=%s page=%u)",
                            e.flags, src_file.Filename(), page_id);
            return false;
        }

        if (e.flags & ENTRY_TOMBSTONE) {
            e.record_off = static_cast<uint16_t>(rec_start - page_payload.data());
            e.record_len = static_cast<uint16_t>(r.data() - rec_start);
        } else if (e.flags & ENTRY_BLOB_SCRIPT) {
            try {
                uint32_t height{0};
                uint64_t comp_amount{0};
                r >> VARINT(height) >> VARINT(comp_amount);
                const std::byte* prefix_end = r.data();
                std::array<std::byte, 12> blob_ref{};
                r.read(blob_ref);
                e.record_off = static_cast<uint16_t>(rec_start - page_payload.data());
                e.record_len = static_cast<uint16_t>(prefix_end - rec_start);
                e.source_blob_offset = ReadLE64(blob_ref.data());
                e.source_blob_len = ReadLE32(blob_ref.data() + 8);
            } catch (const std::exception& ex) {
                err = strprintf("corrupt blob entry in merge (file=%s page=%u): %s",
                                src_file.Filename(), page_id, ex.what());
                return false;
            }
        } else {
            if (!SkipEntryValue(r, e.flags, err)) return false;
            e.record_off = static_cast<uint16_t>(rec_start - page_payload.data());
            e.record_len = static_cast<uint16_t>(r.data() - rec_start);
        }

        e.hash = hasher.Hash(e.outpoint);
        if (i > 0 && !KeyLess(out.back().hash, out.back().outpoint, e.hash, e.outpoint)) {
            err = strprintf("unsorted or duplicate entry in %s page %u", src_file.Filename(), page_id);
            return false;
        }
        out.push_back(e);
    }

    if (!r.empty()) {
        err = strprintf("trailing %u bytes in page %u of %s", r.size(), page_id, src_file.Filename());
        return false;
    }
    return true;
}

} // namespace

void FlatBatch::AddWrite(uint64_t hash, const COutPoint& outpoint, const Coin& coin)
{
    Assert(!coin.IsSpent());
    const uint64_t start = data.size();
    data.insert(data.end(), outpoint.hash.begin(), outpoint.hash.end());
    ByteVecWriter w{data};
    uint32_t vout = outpoint.n;
    w << VARINT(vout);

    const bool is_blob = coin.out.scriptPubKey.size() > INLINE_SCRIPT_MAX;
    const uint8_t flags = static_cast<uint8_t>(
        ENTRY_LIVE |
        (coin.fCoinBase ? ENTRY_COINBASE : 0) |
        (is_blob ? ENTRY_BLOB_SCRIPT : 0));
    data.push_back(std::byte{flags});

    uint32_t height = coin.nHeight;
    if (is_blob) {
        CAmount val = coin.out.nValue;
        w << VARINT(height) << Using<AmountCompression>(val);
        const uint16_t page_bytes = static_cast<uint16_t>(data.size() - start);
        const auto script_sp = std::as_bytes(std::span{coin.out.scriptPubKey});
        data.insert(data.end(), script_sp.begin(), script_sp.end());
        entries.push_back(Entry{
            .hash = hash,
            .offset = start,
            .vout = outpoint.n,
            .seq = static_cast<uint32_t>(entries.size()),
            .blob_len = static_cast<uint32_t>(script_sp.size()),
            .page_bytes = page_bytes,
            .flags = flags,
            .reserved = 0,
        });
    } else {
        w << VARINT(height) << Using<TxOutCompression>(coin.out);
        const uint16_t page_bytes = static_cast<uint16_t>(data.size() - start);
        entries.push_back(Entry{
            .hash = hash,
            .offset = start,
            .vout = outpoint.n,
            .seq = static_cast<uint32_t>(entries.size()),
            .blob_len = 0,
            .page_bytes = page_bytes,
            .flags = flags,
            .reserved = 0,
        });
    }
}

void FlatBatch::AddErase(uint64_t hash, const COutPoint& outpoint)
{
    const uint64_t start = data.size();
    data.insert(data.end(), outpoint.hash.begin(), outpoint.hash.end());
    ByteVecWriter w{data};
    uint32_t vout = outpoint.n;
    w << VARINT(vout);
    data.push_back(std::byte{ENTRY_TOMBSTONE});
    const uint16_t page_bytes = static_cast<uint16_t>(data.size() - start);
    entries.push_back(Entry{
        .hash = hash,
        .offset = start,
        .vout = outpoint.n,
        .seq = static_cast<uint32_t>(entries.size()),
        .blob_len = 0,
        .page_bytes = page_bytes,
        .flags = ENTRY_TOMBSTONE,
        .reserved = 0,
    });
}

void PageIndex::Append(uint64_t first_entry_hash64)
{
    const uint64_t prefix48 = first_entry_hash64 >> 16;
    std::array<std::byte, PAGE_INDEX_ENTRY_BYTES> buf{};
    WriteLE32(buf.data(), static_cast<uint32_t>(prefix48 & 0xFFFFFFFFULL));
    WriteLE16(buf.data() + 4, static_cast<uint16_t>((prefix48 >> 32) & 0xFFFFU));
    m_data.insert(m_data.end(), buf.begin(), buf.end());
    ++m_num_pages;
}

bool PageIndex::Load(std::vector<std::byte> bytes, uint32_t num_pages) noexcept
{
    if (bytes.size() != uint64_t{num_pages} * PAGE_INDEX_ENTRY_BYTES) {
        Clear();
        return false;
    }
    m_data = std::move(bytes);
    m_num_pages = num_pages;
    // Verify monotonic non-decreasing prefixes.
    for (uint32_t i = 1; i < m_num_pages; ++i) {
        if (PrefixAt(i) < PrefixAt(i - 1)) {
            Clear();
            return false;
        }
    }
    return true;
}

uint64_t PageIndex::PrefixAt(uint32_t page_id) const noexcept
{
    const std::byte* p = m_data.data() + size_t{page_id} * PAGE_INDEX_ENTRY_BYTES;
    const uint64_t lo = ReadLE32(p);
    const uint64_t hi = ReadLE16(p + 4);
    return lo | (hi << 32);
}

uint32_t PageIndex::FindUpperBoundMinusOne(uint64_t key48) const noexcept
{
    // Precondition: m_num_pages > 0 && key48 >= PrefixAt(0).
    uint32_t lo = 0;
    uint32_t hi = m_num_pages - 1;
    if (hi == 0 || key48 >= PrefixAt(hi)) return hi;

    // Invariant: PrefixAt(lo) <= key48 < PrefixAt(hi).
    // Up to 4 interpolation probes narrow uniform salted hashes to a few pages,
    // then binary search guarantees O(log N) worst case on skewed distributions.
    for (int probe = 0; probe < 4 && (hi - lo) > 4; ++probe) {
        const uint64_t v_lo = PrefixAt(lo);
        const uint64_t v_hi = PrefixAt(hi);
        if (v_hi <= v_lo) break;
        const uint64_t span_val = v_hi - v_lo;
        const uint64_t off_val = key48 - v_lo;
        // Both off_val and span_val are <= 2^48 - 1 (exact in IEEE-754 double's 53-bit significand).
        const uint32_t est = lo + static_cast<uint32_t>(
            (static_cast<double>(off_val) * static_cast<double>(hi - lo)) / static_cast<double>(span_val));
        const uint32_t mid = std::clamp(est, lo + 1, hi - 1);
        if (PrefixAt(mid) <= key48) {
            lo = mid;
        } else {
            hi = mid;
        }
    }

    while (lo + 1 < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (PrefixAt(mid) <= key48) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return lo;
}

uint32_t PageIndex::FindLowerBound(uint64_t key48) const noexcept
{
    uint32_t lo = 0;
    uint32_t hi = m_num_pages;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        if (PrefixAt(mid) < key48) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

std::pair<uint32_t, uint32_t> PageIndex::FindCandidatePages(uint64_t hash64) const noexcept
{
    if (m_num_pages == 0) return {0, 0};
    const uint64_t key48 = hash64 >> 16;
    if (key48 < PrefixAt(0)) return {0, 0};

    const uint32_t p_hi = FindUpperBoundMinusOne(key48);
    uint32_t p_start = p_hi;
    // If page `p_start` begins with the exact same 48-bit prefix, an entry with smaller low-16 bits
    // may reside at the tail of `p_start - 1`.
    while (p_start > 0 && PrefixAt(p_start) == key48) {
        --p_start;
    }
    return {p_start, p_hi + 1};
}

std::pair<uint32_t, uint32_t> PageIndex::FindL0ShardPageRange(uint32_t shard_id) const noexcept
{
    if (m_num_pages == 0) return {0, 0};
    const uint64_t key48_lo = uint64_t{shard_id} << 43;
    const uint64_t key48_hi = (shard_id + 1 == NUM_SHARDS)
        ? MAX_PREFIX48
        : ((uint64_t{shard_id + 1} << 43) - 1);

    if (PrefixAt(0) > key48_hi) return {0, 0};

    const uint32_t p_end = FindUpperBoundMinusOne(key48_hi) + 1;
    const uint32_t first_ge = FindLowerBound(key48_lo);
    const uint32_t p_start = (first_ge > 0) ? (first_ge - 1) : 0;
    if (p_start >= p_end) return {0, 0};
    return {p_start, p_end};
}

void BloomFilter::Init(uint64_t expected_keys)
{
    m_bits.clear();
    m_k = 0;
    if (expected_keys == 0) return;
    const uint64_t num_bits = std::max<uint64_t>(64, CeilDiv(expected_keys * BLOOM_BITS_PER_KEY, uint64_t{64}) * 64);
    m_bits.assign(static_cast<size_t>(num_bits / 8), std::byte{0});
    m_k = BLOOM_NUM_HASHES;
}

bool BloomFilter::Load(std::vector<std::byte> bits, uint32_t k) noexcept
{
    if (bits.empty() || k == 0) {
        m_bits.clear();
        m_k = 0;
        return bits.empty() && k == 0;
    }
    m_bits = std::move(bits);
    m_k = k;
    return true;
}

void BloomFilter::Add(uint64_t hash) noexcept
{
    if (m_bits.empty() || m_k == 0) return;
    const uint64_t num_bits = uint64_t{m_bits.size()} * 8;
    const uint64_t h1 = hash;
    const uint64_t h2 = (std::rotr(hash, 32) ^ 0x9E3779B97F4A7C15ULL) | 1ULL;
    for (uint32_t i = 0; i < m_k; ++i) {
        const uint64_t bit = FastRange64(h1 + uint64_t{i} * h2, num_bits);
        m_bits[static_cast<size_t>(bit >> 3)] |= std::byte{static_cast<unsigned char>(1U << (bit & 7U))};
    }
}

bool BloomFilter::MayContain(uint64_t hash) const noexcept
{
    if (m_bits.empty() || m_k == 0) return true;
    const uint64_t num_bits = uint64_t{m_bits.size()} * 8;
    const uint64_t h1 = hash;
    const uint64_t h2 = (std::rotr(hash, 32) ^ 0x9E3779B97F4A7C15ULL) | 1ULL;
    for (uint32_t i = 0; i < m_k; ++i) {
        const uint64_t bit = FastRange64(h1 + uint64_t{i} * h2, num_bits);
        const std::byte mask{static_cast<unsigned char>(1U << (bit & 7U))};
        if ((m_bits[static_cast<size_t>(bit >> 3)] & mask) == std::byte{0}) {
            return false;
        }
    }
    return true;
}

void TableHeader::Encode(std::span<std::byte, BUCKET_BYTES> out) const noexcept
{
    std::memset(out.data(), 0, BUCKET_BYTES);
    WriteLE64(out.data() + 0, TABLE_FILE_MAGIC);
    WriteLE32(out.data() + 8, TABLE_FORMAT_VERSION);
    WriteLE32(out.data() + 12, shard_id);
    WriteLE64(out.data() + 16, generation);
    WriteLE32(out.data() + 24, num_pages);
    WriteLE32(out.data() + 28, index_crc32c);
    WriteLE64(out.data() + 32, entry_count);
    WriteLE64(out.data() + 40, live_count);
    WriteLE64(out.data() + 48, live_payload_bytes);
    WriteLE64(out.data() + 56, blob_offset);
    WriteLE64(out.data() + 64, blob_bytes);
    WriteLE64(out.data() + 72, index_offset);
    WriteLE64(out.data() + 80, index_bytes);
    WriteLE64(out.data() + 88, bloom_offset);
    WriteLE64(out.data() + 96, bloom_bytes);
    WriteLE32(out.data() + 104, bloom_k);
    WriteLE32(out.data() + 108, bloom_crc32c);
    WriteLE64(out.data() + 112, total_payload_bytes);

    const uint32_t crc = Crc32c(out.first(BUCKET_BYTES - 4));
    WriteLE32(out.data() + BUCKET_BYTES - 4, crc);
}

bool TableHeader::Decode(std::span<const std::byte, BUCKET_BYTES> in, uint64_t file_size, TableHeader& out, std::string& err)
{
    const uint32_t stored_crc = ReadLE32(in.data() + BUCKET_BYTES - 4);
    const uint32_t calc_crc = Crc32c(in.first(BUCKET_BYTES - 4));
    if (stored_crc != calc_crc) {
        err = strprintf("table header CRC32C mismatch (stored=%08x calc=%08x)", stored_crc, calc_crc);
        return false;
    }
    const uint64_t magic = ReadLE64(in.data() + 0);
    if (magic != TABLE_FILE_MAGIC) {
        err = strprintf("bad table magic 0x%016x", magic);
        return false;
    }
    const uint32_t version = ReadLE32(in.data() + 8);
    if (version != TABLE_FORMAT_VERSION) {
        err = strprintf("unsupported table format version %u", version);
        return false;
    }

    out.shard_id = ReadLE32(in.data() + 12);
    out.generation = ReadLE64(in.data() + 16);
    out.num_pages = ReadLE32(in.data() + 24);
    out.index_crc32c = ReadLE32(in.data() + 28);
    out.entry_count = ReadLE64(in.data() + 32);
    out.live_count = ReadLE64(in.data() + 40);
    out.live_payload_bytes = ReadLE64(in.data() + 48);
    out.blob_offset = ReadLE64(in.data() + 56);
    out.blob_bytes = ReadLE64(in.data() + 64);
    out.index_offset = ReadLE64(in.data() + 72);
    out.index_bytes = ReadLE64(in.data() + 80);
    out.bloom_offset = ReadLE64(in.data() + 88);
    out.bloom_bytes = ReadLE64(in.data() + 96);
    out.bloom_k = ReadLE32(in.data() + 104);
    out.bloom_crc32c = ReadLE32(in.data() + 108);
    out.total_payload_bytes = ReadLE64(in.data() + 112);

    if (out.shard_id != ALL_SHARDS && out.shard_id >= NUM_SHARDS) {
        err = strprintf("invalid shard_id %u", out.shard_id);
        return false;
    }
    if (out.live_count > out.entry_count) {
        err = "corrupt table header: live_count > entry_count";
        return false;
    }
    if (uint64_t{out.num_pages} > (std::numeric_limits<uint64_t>::max() - BUCKET_BYTES) / BUCKET_BYTES) {
        err = "corrupt table header: page byte size overflow";
        return false;
    }
    const uint64_t expected_blob_off = BUCKET_BYTES + uint64_t{out.num_pages} * BUCKET_BYTES;
    if (out.blob_offset != expected_blob_off) {
        err = strprintf("corrupt table header: blob_offset %u != expected %u", out.blob_offset, expected_blob_off);
        return false;
    }
    const auto expected_index_off = CheckedAdd(out.blob_offset, out.blob_bytes);
    if (!expected_index_off || out.index_offset != *expected_index_off) {
        err = "corrupt table header: index_offset mismatch";
        return false;
    }
    const uint64_t expected_index_bytes = uint64_t{out.num_pages} * PAGE_INDEX_ENTRY_BYTES;
    if (out.index_bytes != expected_index_bytes) {
        err = strprintf("corrupt table header: index_bytes %u != expected %u", out.index_bytes, expected_index_bytes);
        return false;
    }
    const auto expected_bloom_off = CheckedAdd(out.index_offset, out.index_bytes);
    if (!expected_bloom_off || out.bloom_offset != *expected_bloom_off) {
        err = "corrupt table header: bloom_offset mismatch";
        return false;
    }
    const auto expected_file_size = CheckedAdd(out.bloom_offset, out.bloom_bytes);
    if (!expected_file_size || file_size != *expected_file_size) {
        err = strprintf("corrupt table file size: actual=%u expected=%u",
                        file_size, expected_file_size.value_or(0));
        return false;
    }
    if ((out.bloom_bytes == 0) != (out.bloom_k == 0)) {
        err = "corrupt table header: inconsistent bloom_bytes and bloom_k";
        return false;
    }
    return true;
}

HashTableFile::HashTableFile(
    std::shared_ptr<FileStore> store,
    std::string filename,
    TableHeader header,
    std::array<std::byte, 16> obf_key,
    std::unique_ptr<PositionalFile> file,
    PageIndex index,
    BloomFilter bloom) noexcept
    : m_store{std::move(store)},
      m_filename{std::move(filename)},
      m_header{header},
      m_obfuscation_key{obf_key},
      m_file{std::move(file)},
      m_index{std::move(index)},
      m_bloom{std::move(bloom)}
{
}

HashTableFile::~HashTableFile()
{
    // Always close the OS file handle before unlinking (required on Windows).
    m_file.reset();
    if (m_unlink_on_destroy.load(std::memory_order_acquire) && m_store && !m_filename.empty()) {
        std::string ignored;
        (void)m_store->RemoveFile(m_filename, ignored);
    }
}

std::shared_ptr<const HashTableFile> HashTableFile::Open(
    std::shared_ptr<FileStore> store,
    const std::string& filename,
    const std::array<std::byte, 16>& obf_key,
    std::string& err)
{
    auto file = store->OpenRandomRead(filename, err);
    if (!file) return nullptr;
    if (file->Size() < BUCKET_BYTES) {
        err = strprintf("table file %s truncated (%u bytes)", filename, file->Size());
        return nullptr;
    }

    std::array<std::byte, BUCKET_BYTES> hdr_raw{};
    if (!file->ReadExact(0, hdr_raw, err)) return nullptr;

    TableHeader hdr{};
    if (!TableHeader::Decode(hdr_raw, file->Size(), hdr, err)) {
        err = strprintf("%s: %s", filename, err);
        return nullptr;
    }

    PageIndex index;
    if (hdr.index_bytes > 0) {
        if (hdr.index_bytes > 256ULL * 1024ULL * 1024ULL) {
            err = strprintf("%s: implausible page index size %u", filename, hdr.index_bytes);
            return nullptr;
        }
        std::vector<std::byte> idx_raw(static_cast<size_t>(hdr.index_bytes));
        if (!file->ReadExact(hdr.index_offset, idx_raw, err)) return nullptr;
        const uint32_t calc_crc = Crc32c(idx_raw);
        if (calc_crc != hdr.index_crc32c) {
            err = strprintf("%s: page index CRC32C mismatch (stored=%08x calc=%08x)",
                            filename, hdr.index_crc32c, calc_crc);
            return nullptr;
        }
        if (!index.Load(std::move(idx_raw), hdr.num_pages)) {
            err = strprintf("%s: corrupt or non-monotonic page index", filename);
            return nullptr;
        }
    }

    BloomFilter bloom;
    if (hdr.bloom_bytes > 0) {
        if (hdr.bloom_bytes > 512ULL * 1024ULL * 1024ULL) {
            err = strprintf("%s: implausible bloom filter size %u", filename, hdr.bloom_bytes);
            return nullptr;
        }
        std::vector<std::byte> bloom_raw(static_cast<size_t>(hdr.bloom_bytes));
        if (!file->ReadExact(hdr.bloom_offset, bloom_raw, err)) return nullptr;
        const uint32_t calc_crc = Crc32c(bloom_raw);
        if (calc_crc != hdr.bloom_crc32c) {
            err = strprintf("%s: bloom filter CRC32C mismatch (stored=%08x calc=%08x)",
                            filename, hdr.bloom_crc32c, calc_crc);
            return nullptr;
        }
        if (!bloom.Load(std::move(bloom_raw), hdr.bloom_k)) {
            err = strprintf("%s: invalid bloom filter metadata", filename);
            return nullptr;
        }
    }

    return std::shared_ptr<const HashTableFile>(new HashTableFile(
        std::move(store), filename, hdr, obf_key, std::move(file), std::move(index), std::move(bloom)));
}

bool HashTableFile::ReadPageRaw(uint32_t page_id, std::span<std::byte, BUCKET_BYTES> out, std::string& err) const
{
    if (page_id >= m_header.num_pages) {
        err = strprintf("%s: page_id %u out of range (%u)", m_filename, page_id, m_header.num_pages);
        return false;
    }
    const uint64_t offset = BUCKET_BYTES + uint64_t{page_id} * BUCKET_BYTES;
    return m_file->ReadExact(offset, out, err);
}

bool HashTableFile::ReadBlobScript(uint64_t blob_rel_offset, uint32_t blob_len, std::vector<std::byte>& out, std::string& err) const
{
    const auto end_rel = CheckedAdd(blob_rel_offset, uint64_t{blob_len} + uint64_t{4});
    if (!end_rel || *end_rel > m_header.blob_bytes) {
        err = strprintf("%s: blob reference out of bounds (off=%u len=%u region=%u)",
                        m_filename, blob_rel_offset, blob_len, m_header.blob_bytes);
        return false;
    }
    std::vector<std::byte> buf(size_t{blob_len} + 4);
    if (!m_file->ReadExact(m_header.blob_offset + blob_rel_offset, buf, err)) return false;

    const std::span<std::byte> payload = std::span{buf}.first(blob_len);
    const uint32_t stored_crc = ReadLE32(buf.data() + blob_len);
    const uint32_t calc_crc = Crc32cExtend(BlobCrcSeed(m_header.shard_id, blob_rel_offset, m_header.generation), payload);
    if (stored_crc != calc_crc) {
        err = strprintf("%s: blob CRC32C mismatch at rel_offset %u (stored=%08x calc=%08x)",
                        m_filename, blob_rel_offset, stored_crc, calc_crc);
        return false;
    }
    XorObfuscate(payload, m_obfuscation_key, blob_rel_offset);
    out.assign(payload.begin(), payload.end());
    return true;
}

LookupResult HashTableFile::Lookup(const COutPoint& outpoint, uint64_t hash, bool need_coin) const
{
    LookupResult res;
    if (m_header.num_pages == 0) {
        res.status = LookupStatus::NOT_FOUND;
        return res;
    }
    if (m_bloom.Active() && !m_bloom.MayContain(hash)) {
        res.status = LookupStatus::NOT_FOUND;
        return res;
    }

    const auto [p_start, p_end] = m_index.FindCandidatePages(hash);
    if (p_start >= p_end) {
        res.status = LookupStatus::NOT_FOUND;
        return res;
    }

    std::array<std::byte, BUCKET_BYTES> raw{};
    for (uint32_t page_id = p_start; page_id < p_end; ++page_id) {
        if (!ReadPageRaw(page_id, raw, res.err)) {
            res.status = LookupStatus::IO_OR_CORRUPTION;
            return res;
        }
        uint16_t entry_count{0};
        uint16_t used_bytes{0};
        if (!VerifyPageHeader(raw, m_header.shard_id, page_id, m_header.generation,
                              entry_count, used_bytes, res.err)) {
            res.status = LookupStatus::IO_OR_CORRUPTION;
            return res;
        }

        const std::span<std::byte> payload = std::span{raw}.subspan(PAGE_HEADER_BYTES, used_bytes);
        XorObfuscate(payload, m_obfuscation_key, 0);

        SpanReader r{std::span<const std::byte>{payload}};
        for (uint16_t i = 0; i < entry_count; ++i) {
            Txid txid;
            uint32_t vout{0};
            uint8_t flags{0};
            try {
                r >> txid >> VARINT(vout) >> flags;
            } catch (const std::exception& e) {
                res.status = LookupStatus::IO_OR_CORRUPTION;
                res.err = strprintf("%s: corrupt entry key in page %u: %s", m_filename, page_id, e.what());
                return res;
            }
            if (!ValidEntryFlags(flags)) {
                res.status = LookupStatus::IO_OR_CORRUPTION;
                res.err = strprintf("%s: invalid flags 0x%02x in page %u", m_filename, flags, page_id);
                return res;
            }

            if (txid == outpoint.hash && vout == outpoint.n) {
                if (flags & ENTRY_TOMBSTONE) {
                    res.status = LookupStatus::TOMBSTONE;
                    return res;
                }
                if (!need_coin) {
                    res.status = LookupStatus::LIVE;
                    return res;
                }
                if (!DecodeLiveCoinValue(r, flags, *this, res.coin, res.err)) {
                    res.status = LookupStatus::IO_OR_CORRUPTION;
                    return res;
                }
                res.status = LookupStatus::LIVE;
                return res;
            }

            if (!SkipEntryValue(r, flags, res.err)) {
                res.status = LookupStatus::IO_OR_CORRUPTION;
                return res;
            }
        }

        if (!r.empty()) {
            res.status = LookupStatus::IO_OR_CORRUPTION;
            res.err = strprintf("%s: trailing %u bytes in page %u", m_filename, r.size(), page_id);
            return res;
        }
    }

    res.status = LookupStatus::NOT_FOUND;
    return res;
}

bool HashTableFile::DecodePageForScan(
    uint32_t page_id,
    std::span<const std::byte, BUCKET_BYTES> page_raw,
    std::vector<ScannedEntry>& out_entries,
    std::string& err) const
{
    out_entries.clear();
    uint16_t entry_count{0};
    uint16_t used_bytes{0};
    if (!VerifyPageHeader(page_raw, m_header.shard_id, page_id, m_header.generation,
                          entry_count, used_bytes, err)) {
        return false;
    }

    std::array<std::byte, PAGE_PAYLOAD_BYTES> payload{};
    if (used_bytes > 0) {
        std::memcpy(payload.data(), page_raw.data() + PAGE_HEADER_BYTES, used_bytes);
        XorObfuscate(std::span{payload}.first(used_bytes), m_obfuscation_key, 0);
    }

    SpanReader r{std::span<const std::byte>{payload.data(), used_bytes}};
    out_entries.reserve(entry_count);
    for (uint16_t i = 0; i < entry_count; ++i) {
        ScannedEntry entry;
        uint8_t flags{0};
        try {
            r >> entry.outpoint.hash >> VARINT(entry.outpoint.n) >> flags;
        } catch (const std::exception& e) {
            err = strprintf("%s: corrupt entry key during scan (page=%u): %s", m_filename, page_id, e.what());
            return false;
        }
        if (!ValidEntryFlags(flags)) {
            err = strprintf("%s: invalid flags 0x%02x during scan (page=%u)", m_filename, flags, page_id);
            return false;
        }
        if (flags & ENTRY_TOMBSTONE) {
            entry.is_tombstone = true;
        } else {
            entry.is_tombstone = false;
            if (!DecodeLiveCoinValue(r, flags, *this, entry.coin, err)) {
                return false;
            }
        }
        out_entries.push_back(std::move(entry));
    }
    if (!r.empty()) {
        err = strprintf("%s: trailing %u bytes during scan (page=%u)", m_filename, r.size(), page_id);
        return false;
    }
    return true;
}

struct TableMerger::Impl {
    // Streaming O(1)-RAM cursor over one sorted input HashTableFile.
    struct InputCursor {
        std::shared_ptr<const HashTableFile> file;
        std::unique_ptr<SeqReader> reader;
        uint32_t next_page{0};
        uint32_t end_page{0};
        uint32_t filter_shard{ALL_SHARDS};
        std::array<std::byte, PAGE_PAYLOAD_BYTES> page_payload{};
        std::vector<PageEntryMeta> page_entries;
        size_t pos{0};
        bool exhausted{false};

        [[nodiscard]] const PageEntryMeta& Current() const noexcept { return page_entries[pos]; }

        [[nodiscard]] bool Advance(const OutPointHasher& hasher, std::array<std::byte, BUCKET_BYTES>& read_buf, std::string& out_err)
        {
            while (true) {
                ++pos;
                while (pos < page_entries.size()) {
                    if (filter_shard != ALL_SHARDS) {
                        const uint32_t entry_shard = OutPointHasher::ShardForHash(page_entries[pos].hash);
                        if (entry_shard < filter_shard) {
                            ++pos;
                            continue;
                        }
                        if (entry_shard > filter_shard) {
                            exhausted = true;
                            page_entries.clear();
                            return true;
                        }
                    }
                    return true;
                }
                if (next_page >= end_page) {
                    exhausted = true;
                    page_entries.clear();
                    return true;
                }
                if (!reader->Read(read_buf, out_err)) return false;
                if (!DecodePageEntriesForMerge(read_buf, *file, next_page, hasher, page_payload, page_entries, out_err)) {
                    return false;
                }
                ++next_page;
                pos = 0;
                if (!page_entries.empty()) {
                    if (filter_shard != ALL_SHARDS) {
                        const uint32_t entry_shard = OutPointHasher::ShardForHash(page_entries[0].hash);
                        if (entry_shard < filter_shard) continue;
                        if (entry_shard > filter_shard) {
                            exhausted = true;
                            page_entries.clear();
                            return true;
                        }
                    }
                    return true;
                }
            }
        }
    };

    MergeParams params;
    std::vector<InputCursor> inputs;
    std::array<std::byte, BUCKET_BYTES> read_buf{};
    BloomFilter bloom;

    std::unique_ptr<SeqWriter> writer;
    bool file_created{false};
    bool finished{false};
    int32_t last_fed_shard{-1};

    PageIndex out_index;
    std::vector<std::byte> blob_buffer;
    std::vector<std::byte> winner_buf;

    std::array<std::byte, BUCKET_BYTES> cur_page{};
    uint32_t num_pages{0};
    uint16_t cur_count{0};
    uint16_t cur_used{0};

    uint64_t total_entries{0};
    uint64_t live_entries{0};
    uint64_t live_payload_bytes{0};
    uint64_t total_payload_bytes{0};

    ~Impl()
    {
        if (!finished && file_created) {
            CleanupOnFailure();
        }
    }

    void CleanupOnFailure() noexcept
    {
        std::string ignored;
        if (writer) {
            (void)writer->Close(ignored);
            writer.reset();
        }
        if (file_created && params.store && !params.output_filename.empty()) {
            (void)params.store->RemoveFile(params.output_filename, ignored);
            file_created = false;
        }
    }

    bool EnsureWriterOpen(std::string& err)
    {
        if (writer) return true;
        writer = params.store->OpenSeqWrite(params.output_filename, err);
        if (!writer) return false;
        file_created = true;
        std::array<std::byte, BUCKET_BYTES> zero_header{};
        if (!writer->Write(zero_header, err)) {
            CleanupOnFailure();
            return false;
        }
        return true;
    }

    bool FlushCurrentPage(std::string& err)
    {
        if (!EnsureWriterOpen(err)) return false;
        FinalizePage(cur_page, params.target_shard, num_pages, params.generation,
                     cur_count, cur_used, params.obfuscation_key);
        if (!writer->Write(cur_page, err)) {
            CleanupOnFailure();
            return false;
        }
        ++num_pages;
        cur_count = 0;
        cur_used = 0;
        return true;
    }

    bool FeedShard(FlatBatch& batch, uint32_t max_shard_inclusive, std::string& err)
    {
        if (max_shard_inclusive >= NUM_SHARDS || static_cast<int32_t>(max_shard_inclusive) <= last_fed_shard) {
            err = strprintf("out-of-order shard feed %u (last=%d)", max_shard_inclusive, last_fed_shard);
            CleanupOnFailure();
            batch.ClearAndRelease();
            return false;
        }
        last_fed_shard = static_cast<int32_t>(max_shard_inclusive);

        // Sort incoming entries in place by (hash asc, txid asc, vout asc, seq desc) so last duplicate wins.
        const std::byte* base_ptr = batch.data.data();
        if (batch.entries.size() > 1) {
            std::sort(batch.entries.begin(), batch.entries.end(),
                      [base_ptr](const FlatBatch::Entry& a, const FlatBatch::Entry& b) noexcept {
                if (a.hash != b.hash) return a.hash < b.hash;
                const int cmp = std::memcmp(base_ptr + a.offset, base_ptr + b.offset, 32);
                if (cmp != 0) return cmp < 0;
                if (a.vout != b.vout) return a.vout < b.vout;
                return a.seq > b.seq;
            });
        }

        size_t incoming_pos{0};
        const size_t incoming_count = batch.entries.size();

        while (true) {
            bool have_min{false};
            uint64_t min_hash{0};
            const std::byte* min_txid{nullptr};
            uint32_t min_vout{0};
            int winner_src{-1}; // 0 = incoming batch, >0 = inputs[winner_src - 1]

            if (incoming_pos < incoming_count) {
                const FlatBatch::Entry& e = batch.entries[incoming_pos];
                have_min = true;
                min_hash = e.hash;
                min_txid = base_ptr + e.offset;
                min_vout = e.vout;
                winner_src = 0;
            }
            for (size_t k = 0; k < inputs.size(); ++k) {
                if (inputs[k].exhausted) continue;
                const PageEntryMeta& e = inputs[k].Current();
                if (OutPointHasher::ShardForHash(e.hash) > max_shard_inclusive) continue;
                if (!have_min || CompareKey(e.hash, e.outpoint.hash.data(), e.outpoint.n,
                                            min_hash, min_txid, min_vout) < 0) {
                    have_min = true;
                    min_hash = e.hash;
                    min_txid = e.outpoint.hash.data();
                    min_vout = e.outpoint.n;
                    winner_src = static_cast<int>(k) + 1;
                }
            }
            if (!have_min) break;

            std::array<std::byte, 32> key_txid{};
            std::memcpy(key_txid.data(), min_txid, 32);
            const uint64_t key_hash = min_hash;
            const uint32_t key_vout = min_vout;

            uint8_t winner_flags{0};
            const std::byte* record_ptr{nullptr};
            size_t record_len{0};
            const HashTableFile* src_blob_file{nullptr};
            uint64_t src_blob_offset{0};
            uint32_t src_blob_len{0};
            const std::byte* new_blob_ptr{nullptr};
            uint32_t new_blob_len{0};

            if (winner_src == 0) {
                const FlatBatch::Entry& e = batch.entries[incoming_pos];
                winner_flags = e.flags;
                record_ptr = base_ptr + e.offset;
                record_len = e.page_bytes;
                if (winner_flags & ENTRY_BLOB_SCRIPT) {
                    new_blob_ptr = base_ptr + e.offset + e.page_bytes;
                    new_blob_len = e.blob_len;
                }
            } else {
                const auto& cur = inputs[static_cast<size_t>(winner_src - 1)];
                const PageEntryMeta& e = cur.Current();
                winner_flags = e.flags;
                if (params.keep_tombstones || !(winner_flags & ENTRY_TOMBSTONE)) {
                    winner_buf.assign(cur.page_payload.data() + e.record_off,
                                      cur.page_payload.data() + e.record_off + e.record_len);
                    record_ptr = winner_buf.data();
                    record_len = winner_buf.size();
                    if (winner_flags & ENTRY_BLOB_SCRIPT) {
                        src_blob_file = cur.file.get();
                        src_blob_offset = e.source_blob_offset;
                        src_blob_len = e.source_blob_len;
                    }
                }
            }

            // Advance every stream matching (key_hash, key_txid, key_vout) to deduplicate older versions.
            while (incoming_pos < incoming_count) {
                const FlatBatch::Entry& e = batch.entries[incoming_pos];
                if (CompareKey(e.hash, base_ptr + e.offset, e.vout,
                               key_hash, key_txid.data(), key_vout) != 0) {
                    break;
                }
                ++incoming_pos;
            }
            for (auto& cur : inputs) {
                if (cur.exhausted) continue;
                const PageEntryMeta& e = cur.Current();
                if (CompareKey(e.hash, e.outpoint.hash.data(), e.outpoint.n,
                               key_hash, key_txid.data(), key_vout) == 0) {
                    if (!cur.Advance(params.hasher, read_buf, err)) {
                        CleanupOnFailure();
                        batch.ClearAndRelease();
                        return false;
                    }
                }
            }

            if (!params.keep_tombstones && (winner_flags & ENTRY_TOMBSTONE)) {
                continue;
            }

            if (winner_flags & ENTRY_BLOB_SCRIPT) {
                if (winner_src == 0) {
                    winner_buf.assign(record_ptr, record_ptr + record_len);
                }
                std::vector<std::byte> raw_script;
                if (src_blob_file) {
                    if (!src_blob_file->ReadBlobScript(src_blob_offset, src_blob_len, raw_script, err)) {
                        CleanupOnFailure();
                        batch.ClearAndRelease();
                        return false;
                    }
                } else {
                    raw_script.assign(new_blob_ptr, new_blob_ptr + new_blob_len);
                }
                const uint64_t new_blob_off = blob_buffer.size();
                const uint32_t out_blob_len = static_cast<uint32_t>(raw_script.size());
                XorObfuscate(raw_script, params.obfuscation_key, new_blob_off);
                const uint32_t blob_crc = Crc32cExtend(
                    BlobCrcSeed(params.target_shard, new_blob_off, params.generation), raw_script);
                blob_buffer.insert(blob_buffer.end(), raw_script.begin(), raw_script.end());
                std::array<std::byte, 4> crc_bytes{};
                WriteLE32(crc_bytes.data(), blob_crc);
                blob_buffer.insert(blob_buffer.end(), crc_bytes.begin(), crc_bytes.end());

                std::array<std::byte, 12> ref_bytes{};
                WriteLE64(ref_bytes.data(), new_blob_off);
                WriteLE32(ref_bytes.data() + 8, out_blob_len);
                winner_buf.insert(winner_buf.end(), ref_bytes.begin(), ref_bytes.end());
                record_ptr = winner_buf.data();
                record_len = winner_buf.size();
            }

            if (record_len > PAGE_PAYLOAD_BYTES) {
                err = strprintf("serialized entry size %u exceeds page payload %u",
                                record_len, PAGE_PAYLOAD_BYTES);
                CleanupOnFailure();
                batch.ClearAndRelease();
                return false;
            }

            if (cur_count > 0 && (cur_used + record_len > PAGE_PAYLOAD_BYTES ||
                                  cur_count == std::numeric_limits<uint16_t>::max())) {
                if (!FlushCurrentPage(err)) {
                    batch.ClearAndRelease();
                    return false;
                }
            }

            if (cur_count == 0) {
                out_index.Append(key_hash);
            }

            std::memcpy(cur_page.data() + PAGE_HEADER_BYTES + cur_used, record_ptr, record_len);
            cur_used = static_cast<uint16_t>(cur_used + record_len);
            ++cur_count;

            ++total_entries;
            total_payload_bytes += record_len;
            if (winner_flags & ENTRY_LIVE) {
                ++live_entries;
                live_payload_bytes += record_len;
            }
            if (params.build_bloom) {
                bloom.Add(key_hash);
            }
        }

        batch.ClearAndRelease();
        return true;
    }

    std::shared_ptr<const HashTableFile> Finish(std::string& err)
    {
        if (last_fed_shard < static_cast<int32_t>(NUM_SHARDS - 1)) {
            FlatBatch empty;
            if (!FeedShard(empty, NUM_SHARDS - 1, err)) {
                return nullptr;
            }
        }

        if (cur_count > 0) {
            if (!FlushCurrentPage(err)) {
                return nullptr;
            }
        }

        if (total_entries == 0) {
            CleanupOnFailure();
            finished = true;
            return nullptr;
        }

        const uint64_t blob_offset = BUCKET_BYTES + uint64_t{num_pages} * BUCKET_BYTES;
        if (!blob_buffer.empty()) {
            if (!writer->Write(blob_buffer, err)) {
                CleanupOnFailure();
                return nullptr;
            }
        }

        const uint64_t index_offset = blob_offset + blob_buffer.size();
        const auto idx_bytes = out_index.Bytes();
        const uint32_t index_crc = Crc32c(idx_bytes);
        if (!idx_bytes.empty()) {
            if (!writer->Write(idx_bytes, err)) {
                CleanupOnFailure();
                return nullptr;
            }
        }

        const uint64_t bloom_offset = index_offset + idx_bytes.size();
        uint64_t bloom_bytes{0};
        uint32_t bloom_k{0};
        uint32_t bloom_crc{0};
        if (params.build_bloom && bloom.Active()) {
            const auto sp = bloom.Bytes();
            bloom_bytes = sp.size();
            bloom_k = bloom.NumHashes();
            bloom_crc = Crc32c(sp);
            if (!writer->Write(sp, err)) {
                CleanupOnFailure();
                return nullptr;
            }
        }

        TableHeader hdr{};
        hdr.shard_id = params.target_shard;
        hdr.generation = params.generation;
        hdr.num_pages = num_pages;
        hdr.index_crc32c = index_crc;
        hdr.entry_count = total_entries;
        hdr.live_count = live_entries;
        hdr.live_payload_bytes = live_payload_bytes;
        hdr.total_payload_bytes = total_payload_bytes;
        hdr.blob_offset = blob_offset;
        hdr.blob_bytes = blob_buffer.size();
        hdr.index_offset = index_offset;
        hdr.index_bytes = idx_bytes.size();
        hdr.bloom_offset = bloom_offset;
        hdr.bloom_bytes = bloom_bytes;
        hdr.bloom_k = bloom_k;
        hdr.bloom_crc32c = bloom_crc;

        std::array<std::byte, BUCKET_BYTES> hdr_raw{};
        hdr.Encode(hdr_raw);
        if (!writer->WriteHeaderAtStart(hdr_raw, err) ||
            !writer->FlushAndSync(err) ||
            !writer->Close(err)) {
            CleanupOnFailure();
            return nullptr;
        }
        writer.reset();
        finished = true;

        auto opened = HashTableFile::Open(params.store, params.output_filename, params.obfuscation_key, err);
        if (!opened) {
            std::string ignored;
            (void)params.store->RemoveFile(params.output_filename, ignored);
            return nullptr;
        }
        return opened;
    }
};

TableMerger::TableMerger(std::unique_ptr<Impl> impl) noexcept : m_impl{std::move(impl)} {}
TableMerger::~TableMerger() = default;

std::unique_ptr<TableMerger> TableMerger::Create(const MergeParams& params, std::string& err)
{
    err.clear();
    auto impl = std::make_unique<Impl>();
    impl->params = params;
    impl->winner_buf.reserve(600);
    impl->inputs.reserve(params.inputs.size());

    uint64_t max_bloom_keys = params.expected_incoming_entries;
    for (const auto& inp : params.inputs) {
        if (!inp || inp->Header().num_pages == 0) continue;

        uint32_t p_start = 0;
        uint32_t p_end = inp->Header().num_pages;
        uint32_t filter_shard = ALL_SHARDS;
        if (params.target_shard != ALL_SHARDS && inp->Header().shard_id == ALL_SHARDS) {
            const auto [lo, hi] = inp->Index().FindL0ShardPageRange(params.target_shard);
            p_start = lo;
            p_end = hi;
            if (p_start >= p_end) continue;
            filter_shard = params.target_shard;
        }

        auto reader = params.store->OpenSeqRead(inp->Filename(), err);
        if (!reader) return nullptr;
        if (!reader->Seek(BUCKET_BYTES + uint64_t{p_start} * BUCKET_BYTES, err)) return nullptr;

        Impl::InputCursor cur;
        cur.file = inp;
        cur.reader = std::move(reader);
        cur.next_page = p_start;
        cur.end_page = p_end;
        cur.filter_shard = filter_shard;
        cur.pos = static_cast<size_t>(-1);
        if (!cur.Advance(params.hasher, impl->read_buf, err)) return nullptr;
        if (!cur.exhausted) {
            max_bloom_keys += inp->Header().entry_count;
            impl->inputs.push_back(std::move(cur));
        }
    }

    if (params.build_bloom && max_bloom_keys > 0) {
        impl->bloom.Init(max_bloom_keys);
    }

    return std::unique_ptr<TableMerger>(new TableMerger(std::move(impl)));
}

bool TableMerger::FeedShard(FlatBatch& batch, uint32_t max_shard_inclusive, std::string& err)
{
    return m_impl->FeedShard(batch, max_shard_inclusive, err);
}

std::shared_ptr<const HashTableFile> TableMerger::Finish(std::string& err)
{
    return m_impl->Finish(err);
}

std::shared_ptr<const HashTableFile> MergeShard(const MergeParams& params, FlatBatch& incoming, std::string& err)
{
    MergeParams mp = params;
    if (mp.expected_incoming_entries < incoming.Size()) {
        mp.expected_incoming_entries = incoming.Size();
    }
    auto merger = TableMerger::Create(mp, err);
    if (!merger) {
        incoming.ClearAndRelease();
        return nullptr;
    }
    if (!merger->FeedShard(incoming, NUM_SHARDS - 1, err)) {
        return nullptr;
    }
    return merger->Finish(err);
}

} // namespace coinsdb
