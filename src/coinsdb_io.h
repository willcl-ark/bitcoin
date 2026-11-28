// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_COINSDB_IO_H
#define BITCOIN_COINSDB_IO_H

#include <util/fs.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace coinsdb {

//! Fixed 4 KiB page / bucket size for HashTableFile and Superblock.
inline constexpr size_t BUCKET_BYTES{4096};

//! Streaming buffer size (2 MiB) for sequential merge reads and writes.
inline constexpr size_t SEQ_IO_BUFFER_BYTES{2 * 1024 * 1024};

/**
 * Lemire's FastRange mapping a 64-bit hash monotonically into [0, range).
 * Uses 128-bit multiplication where available and an exact portable fallback otherwise.
 */
[[nodiscard]] inline uint64_t FastRange64(uint64_t hash, uint64_t range) noexcept
{
#if defined(__SIZEOF_INT128__)
    return static_cast<uint64_t>((static_cast<__uint128_t>(hash) * static_cast<__uint128_t>(range)) >> 64);
#elif defined(_MSC_VER) && defined(_M_X64)
    uint64_t high{0};
    (void)_umul128(hash, range, &high);
    return high;
#elif defined(_MSC_VER) && defined(_M_ARM64)
    return __umulh(hash, range);
#else
    const uint64_t a_lo = hash & 0xFFFFFFFFULL;
    const uint64_t a_hi = hash >> 32;
    const uint64_t b_lo = range & 0xFFFFFFFFULL;
    const uint64_t b_hi = range >> 32;
    const uint64_t p0 = a_lo * b_lo;
    const uint64_t p1 = a_lo * b_hi;
    const uint64_t p2 = a_hi * b_lo;
    const uint64_t p3 = a_hi * b_hi;
    const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
    return p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
#endif
}

/** Compute hardware-accelerated CRC32C over `data`. */
[[nodiscard]] uint32_t Crc32c(std::span<const std::byte> data) noexcept;

/** Extend an existing CRC32C checksum with `data`. */
[[nodiscard]] uint32_t Crc32cExtend(uint32_t crc, std::span<const std::byte> data) noexcept;

/** Compute a per-bucket CRC32C seed committing to `(shard_id, bucket_id, generation)`. */
[[nodiscard]] uint32_t BucketCrcSeed(uint32_t shard_id, uint32_t bucket_id, uint64_t generation) noexcept;

/**
 * XOR-obfuscate (or de-obfuscate) `data` in place using a 128-bit key starting at `byte_offset`.
 * No-op when `key` is all zeros.
 */
void XorObfuscate(std::span<std::byte> data, const std::array<std::byte, 16>& key, uint64_t byte_offset = 0) noexcept;

/** Release free heap arenas back to the OS on glibc after large flushes/merges. */
void TrimHeapAfterFlush() noexcept;

/**
 * Thread-safe, lock-free positional random-read handle (no readahead, no mmap).
 * Safe for concurrent `ReadExact()` calls across multiple threads.
 */
class PositionalFile
{
public:
    virtual ~PositionalFile() = default;
    [[nodiscard]] virtual uint64_t Size() const noexcept = 0;
    [[nodiscard]] virtual bool ReadExact(uint64_t offset, std::span<std::byte> dst, std::string& err) const = 0;
};

/**
 * Buffered sequential reader for streaming merges and scans.
 * Advises sequential I/O and drops swept pages from OS page cache where supported.
 */
class SeqReader
{
public:
    virtual ~SeqReader() = default;
    [[nodiscard]] virtual uint64_t Size() const noexcept = 0;
    [[nodiscard]] virtual uint64_t Offset() const noexcept = 0;
    [[nodiscard]] virtual bool Read(std::span<std::byte> dst, std::string& err) = 0;
    [[nodiscard]] virtual bool Seek(uint64_t offset, std::string& err) = 0;
};

/**
 * Buffered sequential writer for producing HashTableFile outputs.
 * Supports rewriting the 4 KiB header at offset 0 before durability sync.
 */
class SeqWriter
{
public:
    virtual ~SeqWriter() = default;
    [[nodiscard]] virtual uint64_t BytesWritten() const noexcept = 0;
    [[nodiscard]] virtual bool Write(std::span<const std::byte> src, std::string& err) = 0;
    [[nodiscard]] virtual bool WriteHeaderAtStart(std::span<const std::byte, BUCKET_BYTES> header, std::string& err) = 0;
    [[nodiscard]] virtual bool FlushAndSync(std::string& err) = 0;
    [[nodiscard]] virtual bool Close(std::string& err) = 0;
};

/**
 * Minimal cross-platform storage directory abstraction.
 * Implemented by both a disk backend (Linux, macOS, Windows) and an in-memory backend for tests.
 */
class FileStore
{
public:
    virtual ~FileStore() = default;
    [[nodiscard]] virtual bool IsMemoryOnly() const noexcept = 0;
    [[nodiscard]] virtual std::string DescribePath() const = 0;

    [[nodiscard]] virtual std::unique_ptr<PositionalFile> OpenRandomRead(const std::string& filename, std::string& err) const = 0;
    [[nodiscard]] virtual std::unique_ptr<SeqReader> OpenSeqRead(const std::string& filename, std::string& err) const = 0;
    [[nodiscard]] virtual std::unique_ptr<SeqWriter> OpenSeqWrite(const std::string& filename, std::string& err) = 0;

    /** Write `data` in place (at offset 0, truncating to exact size) and sync to durable storage. */
    [[nodiscard]] virtual bool WriteFileSync(const std::string& filename, std::span<const std::byte> data, std::string& err) = 0;
    /** Read an entire small file (such as a 4 KiB superblock) into `out`. */
    [[nodiscard]] virtual bool ReadFileAll(const std::string& filename, std::vector<std::byte>& out, std::string& err) const = 0;

    [[nodiscard]] virtual bool FileExists(const std::string& filename) const = 0;
    [[nodiscard]] virtual uint64_t FileSize(const std::string& filename) const = 0;
    [[nodiscard]] virtual bool RemoveFile(const std::string& filename, std::string& err) = 0;
    [[nodiscard]] virtual bool ListFiles(std::vector<std::string>& out, std::string& err) const = 0;
    [[nodiscard]] virtual bool SyncDirectory(std::string& err) = 0;
    [[nodiscard]] virtual bool WipeAll(std::string& err) = 0;
};

/** Create a disk-backed FileStore rooted at `dir` (creating `dir` if missing). */
[[nodiscard]] std::shared_ptr<FileStore> MakeDiskFileStore(const fs::path& dir, std::string& err);

/** Create an in-memory FileStore sharing the exact same file/superblock protocol for tests. */
[[nodiscard]] std::shared_ptr<FileStore> MakeMemoryFileStore();

} // namespace coinsdb

#endif // BITCOIN_COINSDB_IO_H
