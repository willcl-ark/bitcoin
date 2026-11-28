// Copyright (c) 2026-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <bitcoin-build-config.h>

#include <coinsdb_io.h>

#include <crc32c/crc32c.h>
#include <crypto/common.h>
#include <sync.h>
#include <tinyformat.h>
#include <util/fs_helpers.h>
#include <util/syserror.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <map>
#include <system_error>
#include <utility>

#if defined(__GLIBC__) && !defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
#include <malloc.h>
#endif

#ifndef WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

namespace coinsdb {

uint32_t Crc32c(std::span<const std::byte> data) noexcept
{
    return crc32c::Crc32c(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

uint32_t Crc32cExtend(uint32_t crc, std::span<const std::byte> data) noexcept
{
    return crc32c::Extend(crc, reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

uint32_t BucketCrcSeed(uint32_t shard_id, uint32_t bucket_id, uint64_t generation) noexcept
{
    std::array<std::byte, 16> seed_buf{};
    WriteLE32(seed_buf.data() + 0, shard_id);
    WriteLE32(seed_buf.data() + 4, bucket_id);
    WriteLE64(seed_buf.data() + 8, generation);
    return Crc32c(seed_buf);
}

void XorObfuscate(std::span<std::byte> data, const std::array<std::byte, 16>& key, uint64_t byte_offset) noexcept
{
    if (data.empty()) return;
    uint64_t k0{0};
    uint64_t k1{0};
    std::memcpy(&k0, key.data(), 8);
    std::memcpy(&k1, key.data() + 8, 8);
    if ((k0 | k1) == 0) return;

    size_t i{0};
    const size_t n{data.size()};

    // Advance byte-by-byte until `(byte_offset + i)` is 16-byte aligned relative to the key.
    while (i < n && ((byte_offset + i) & 15U) != 0) {
        data[i] ^= key[(byte_offset + i) & 15U];
        ++i;
    }

    // XOR 16 bytes per iteration using memcpy (strict-aliasing and alignment safe).
    while (i + 16 <= n) {
        uint64_t w0{0};
        uint64_t w1{0};
        std::memcpy(&w0, data.data() + i, 8);
        std::memcpy(&w1, data.data() + i + 8, 8);
        w0 ^= k0;
        w1 ^= k1;
        std::memcpy(data.data() + i, &w0, 8);
        std::memcpy(data.data() + i + 8, &w1, 8);
        i += 16;
    }

    while (i < n) {
        data[i] ^= key[(byte_offset + i) & 15U];
        ++i;
    }
}

void TrimHeapAfterFlush() noexcept
{
#if defined(__GLIBC__) && !defined(FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
    (void)::malloc_trim(0);
#endif
}

namespace {

#ifndef WIN32

constexpr int OPEN_CLOEXEC_FLAG{
#ifdef O_CLOEXEC
    O_CLOEXEC
#else
    0
#endif
};

bool SyncFd(int fd, std::string& err)
{
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    while (true) {
        if (::fcntl(fd, F_FULLFSYNC, 0) != -1) return true;
        if (errno == EINTR) continue;
        // Fallback to fsync if F_FULLFSYNC is unsupported on this filesystem.
        break;
    }
#endif
    while (true) {
#if defined(HAVE_FDATASYNC) && !defined(__APPLE__)
        const int rc = ::fdatasync(fd);
#else
        const int rc = ::fsync(fd);
#endif
        if (rc == 0) return true;
        if (errno == EINTR) continue;
        if (errno == EINVAL) return true;
        err = strprintf("sync failed: %s", SysErrorString(errno));
        return false;
    }
}

bool PreadExact(int fd, uint64_t offset, std::span<std::byte> dst, std::string& err)
{
    size_t done{0};
    while (done < dst.size()) {
        const uint64_t cur_off = offset + done;
        if (cur_off > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
            err = "pread offset overflow";
            return false;
        }
        const ssize_t n = ::pread(fd, dst.data() + done, dst.size() - done, static_cast<off_t>(cur_off));
        if (n < 0) {
            if (errno == EINTR) continue;
            err = strprintf("pread failed at offset %u: %s", cur_off, SysErrorString(errno));
            return false;
        }
        if (n == 0) {
            err = strprintf("unexpected EOF at offset %u (wanted %u bytes, got %u)", offset, dst.size(), done);
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

bool PwriteExact(int fd, uint64_t offset, std::span<const std::byte> src, std::string& err)
{
    size_t done{0};
    while (done < src.size()) {
        const uint64_t cur_off = offset + done;
        if (cur_off > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
            err = "pwrite offset overflow";
            return false;
        }
        const ssize_t n = ::pwrite(fd, src.data() + done, src.size() - done, static_cast<off_t>(cur_off));
        if (n < 0) {
            if (errno == EINTR) continue;
            err = strprintf("pwrite failed at offset %u: %s", cur_off, SysErrorString(errno));
            return false;
        }
        if (n == 0) {
            err = strprintf("pwrite made zero progress at offset %u", cur_off);
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

bool WriteAllFd(int fd, std::span<const std::byte> src, std::string& err)
{
    size_t done{0};
    while (done < src.size()) {
        const ssize_t n = ::write(fd, src.data() + done, src.size() - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            err = strprintf("write failed: %s", SysErrorString(errno));
            return false;
        }
        if (n == 0) {
            err = "write made zero progress";
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

class PosixPositionalFile final : public PositionalFile
{
    int m_fd{-1};
    uint64_t m_size{0};

public:
    PosixPositionalFile(int fd, uint64_t size) noexcept : m_fd{fd}, m_size{size} {}
    ~PosixPositionalFile() override
    {
        if (m_fd >= 0) ::close(m_fd);
    }
    PosixPositionalFile(const PosixPositionalFile&) = delete;
    PosixPositionalFile& operator=(const PosixPositionalFile&) = delete;

    uint64_t Size() const noexcept override { return m_size; }

    bool ReadExact(uint64_t offset, std::span<std::byte> dst, std::string& err) const override
    {
        if (offset > m_size || dst.size() > m_size - offset) {
            err = strprintf("read past EOF (offset=%u, len=%u, size=%u)", offset, dst.size(), m_size);
            return false;
        }
        return PreadExact(m_fd, offset, dst, err);
    }
};

class PosixSeqReader final : public SeqReader
{
    int m_fd{-1};
    uint64_t m_size{0};
    uint64_t m_offset{0};       //!< Logical consumer offset
    uint64_t m_buf_start{0};    //!< File offset corresponding to m_buf[0]
    size_t m_buf_pos{0};
    size_t m_buf_len{0};
    uint64_t m_dontneed_pos{0};
    std::vector<std::byte> m_buf;

    void AdviseDropBefore(uint64_t up_to) noexcept
    {
#if defined(__linux__)
        if (m_fd >= 0 && up_to > m_dontneed_pos) {
            const uint64_t aligned_end = up_to & ~uint64_t{BUCKET_BYTES - 1};
            if (aligned_end > m_dontneed_pos) {
                (void)::posix_fadvise(
                    m_fd,
                    static_cast<off_t>(m_dontneed_pos),
                    static_cast<off_t>(aligned_end - m_dontneed_pos),
                    POSIX_FADV_DONTNEED);
                m_dontneed_pos = aligned_end;
            }
        }
#else
        (void)up_to;
#endif
    }

    bool Refill(std::string& err)
    {
        AdviseDropBefore(m_offset);
        m_buf_start = m_offset;
        m_buf_pos = 0;
        m_buf_len = 0;

        if (m_offset >= m_size) return true;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(m_buf.size(), m_size - m_offset));
        while (m_buf_len < want) {
            const ssize_t n = ::pread(
                m_fd,
                m_buf.data() + m_buf_len,
                want - m_buf_len,
                static_cast<off_t>(m_buf_start + m_buf_len));
            if (n < 0) {
                if (errno == EINTR) continue;
                err = strprintf("sequential read failed: %s", SysErrorString(errno));
                return false;
            }
            if (n == 0) break;
            m_buf_len += static_cast<size_t>(n);
        }
        return true;
    }

public:
    PosixSeqReader(int fd, uint64_t size) : m_fd{fd}, m_size{size}, m_buf(SEQ_IO_BUFFER_BYTES) {}
    ~PosixSeqReader() override
    {
        if (m_fd >= 0) {
#if defined(__linux__)
            (void)::posix_fadvise(m_fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
            ::close(m_fd);
        }
    }
    PosixSeqReader(const PosixSeqReader&) = delete;
    PosixSeqReader& operator=(const PosixSeqReader&) = delete;

    uint64_t Size() const noexcept override { return m_size; }
    uint64_t Offset() const noexcept override { return m_offset; }

    bool Read(std::span<std::byte> dst, std::string& err) override
    {
        if (m_offset > m_size || dst.size() > m_size - m_offset) {
            err = strprintf("sequential read past EOF (offset=%u, len=%u, size=%u)", m_offset, dst.size(), m_size);
            return false;
        }
        size_t copied{0};
        while (copied < dst.size()) {
            if (m_buf_pos == m_buf_len) {
                if (!Refill(err)) return false;
                if (m_buf_len == 0) {
                    err = strprintf("unexpected EOF during sequential read at offset %u", m_offset);
                    return false;
                }
            }
            const size_t avail = m_buf_len - m_buf_pos;
            const size_t take = std::min(avail, dst.size() - copied);
            std::memcpy(dst.data() + copied, m_buf.data() + m_buf_pos, take);
            m_buf_pos += take;
            m_offset += take;
            copied += take;
        }
        return true;
    }

    bool Seek(uint64_t offset, std::string& err) override
    {
        if (offset > m_size) {
            err = strprintf("seek past EOF (offset=%u, size=%u)", offset, m_size);
            return false;
        }
        if (offset >= m_buf_start && offset <= m_buf_start + m_buf_len) {
            m_buf_pos = static_cast<size_t>(offset - m_buf_start);
            m_offset = offset;
            return true;
        }
        AdviseDropBefore(m_buf_start + m_buf_len);
        m_offset = offset;
        m_buf_start = offset;
        m_buf_pos = 0;
        m_buf_len = 0;
        if (offset > m_dontneed_pos) m_dontneed_pos = offset & ~uint64_t{BUCKET_BYTES - 1};
        return true;
    }
};

class PosixSeqWriter final : public SeqWriter
{
    int m_fd{-1};
    uint64_t m_bytes_written{0};
    std::vector<std::byte> m_buf;

    bool FlushBuffer(std::string& err)
    {
        if (m_buf.empty()) return true;
        if (!WriteAllFd(m_fd, m_buf, err)) return false;
        m_buf.clear();
        return true;
    }

public:
    explicit PosixSeqWriter(int fd) : m_fd{fd}
    {
        m_buf.reserve(SEQ_IO_BUFFER_BYTES);
    }

    ~PosixSeqWriter() override
    {
        if (m_fd >= 0) ::close(m_fd);
    }
    PosixSeqWriter(const PosixSeqWriter&) = delete;
    PosixSeqWriter& operator=(const PosixSeqWriter&) = delete;

    uint64_t BytesWritten() const noexcept override { return m_bytes_written; }

    bool Write(std::span<const std::byte> src, std::string& err) override
    {
        if (m_fd < 0) {
            err = "write to closed SeqWriter";
            return false;
        }
        while (!src.empty()) {
            const size_t space = SEQ_IO_BUFFER_BYTES - m_buf.size();
            if (space == 0) {
                if (!FlushBuffer(err)) return false;
                continue;
            }
            if (m_buf.empty() && src.size() >= SEQ_IO_BUFFER_BYTES) {
                if (!WriteAllFd(m_fd, src, err)) return false;
                m_bytes_written += src.size();
                return true;
            }
            const size_t take = std::min(space, src.size());
            m_buf.insert(m_buf.end(), src.data(), src.data() + take);
            m_bytes_written += take;
            src = src.subspan(take);
            if (m_buf.size() == SEQ_IO_BUFFER_BYTES) {
                if (!FlushBuffer(err)) return false;
            }
        }
        return true;
    }

    bool WriteHeaderAtStart(std::span<const std::byte, BUCKET_BYTES> header, std::string& err) override
    {
        if (m_fd < 0) {
            err = "WriteHeaderAtStart on closed SeqWriter";
            return false;
        }
        if (!FlushBuffer(err)) return false;
        return PwriteExact(m_fd, 0, header, err);
    }

    bool FlushAndSync(std::string& err) override
    {
        if (m_fd < 0) {
            err = "FlushAndSync on closed SeqWriter";
            return false;
        }
        if (!FlushBuffer(err)) return false;
        if (!SyncFd(m_fd, err)) return false;
#if defined(__linux__)
        (void)::posix_fadvise(m_fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
        return true;
    }

    bool Close(std::string& err) override
    {
        if (m_fd < 0) return true;
        const bool ok = FlushBuffer(err);
        const int close_rc = ::close(m_fd);
        m_fd = -1;
        if (!ok) return false;
        if (close_rc != 0) {
            err = strprintf("close failed: %s", SysErrorString(errno));
            return false;
        }
        return true;
    }
};

#else // WIN32

struct WinOverlappedEvent {
    HANDLE handle{nullptr};
    WinOverlappedEvent() noexcept : handle{::CreateEventW(nullptr, TRUE, FALSE, nullptr)} {}
    ~WinOverlappedEvent()
    {
        if (handle) ::CloseHandle(handle);
    }
    WinOverlappedEvent(const WinOverlappedEvent&) = delete;
    WinOverlappedEvent& operator=(const WinOverlappedEvent&) = delete;
};

class WinPositionalFile final : public PositionalFile
{
    HANDLE m_handle{INVALID_HANDLE_VALUE};
    uint64_t m_size{0};

public:
    WinPositionalFile(HANDLE handle, uint64_t size) noexcept : m_handle{handle}, m_size{size} {}
    ~WinPositionalFile() override
    {
        if (m_handle != INVALID_HANDLE_VALUE) ::CloseHandle(m_handle);
    }
    WinPositionalFile(const WinPositionalFile&) = delete;
    WinPositionalFile& operator=(const WinPositionalFile&) = delete;

    uint64_t Size() const noexcept override { return m_size; }

    bool ReadExact(uint64_t offset, std::span<std::byte> dst, std::string& err) const override
    {
        if (offset > m_size || dst.size() > m_size - offset) {
            err = strprintf("read past EOF (offset=%u, len=%u, size=%u)", offset, dst.size(), m_size);
            return false;
        }
        thread_local WinOverlappedEvent tls_event;
        if (!tls_event.handle) {
            err = strprintf("CreateEventW failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }

        size_t done{0};
        while (done < dst.size()) {
            const uint64_t cur_off = offset + done;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(dst.size() - done, size_t{1} << 30));
            ::ResetEvent(tls_event.handle);
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(cur_off & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(cur_off >> 32);
            ov.hEvent = tls_event.handle;

            DWORD got{0};
            if (!::ReadFile(m_handle, dst.data() + done, chunk, &got, &ov)) {
                const DWORD gle = ::GetLastError();
                if (gle == ERROR_IO_PENDING) {
                    if (!::GetOverlappedResult(m_handle, &ov, &got, TRUE)) {
                        err = strprintf("GetOverlappedResult failed at offset %u: %s", cur_off, Win32ErrorString(GetLastError()));
                        return false;
                    }
                } else {
                    err = strprintf("ReadFile failed at offset %u: %s", cur_off, Win32ErrorString(gle));
                    return false;
                }
            }
            if (got == 0) {
                err = strprintf("unexpected EOF at offset %u", cur_off);
                return false;
            }
            done += static_cast<size_t>(got);
        }
        return true;
    }
};

class WinSeqReader final : public SeqReader
{
    HANDLE m_handle{INVALID_HANDLE_VALUE};
    uint64_t m_size{0};
    uint64_t m_offset{0};
    uint64_t m_buf_start{0};
    size_t m_buf_pos{0};
    size_t m_buf_len{0};
    std::vector<std::byte> m_buf;

    bool Refill(std::string& err)
    {
        m_buf_start = m_offset;
        m_buf_pos = 0;
        m_buf_len = 0;
        if (m_offset >= m_size) return true;

        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(m_offset);
        if (!::SetFilePointerEx(m_handle, pos, nullptr, FILE_BEGIN)) {
            err = strprintf("SetFilePointerEx failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        const DWORD want = static_cast<DWORD>(std::min<uint64_t>(m_buf.size(), m_size - m_offset));
        while (m_buf_len < want) {
            DWORD got{0};
            if (!::ReadFile(m_handle, m_buf.data() + m_buf_len, want - static_cast<DWORD>(m_buf_len), &got, nullptr)) {
                err = strprintf("sequential ReadFile failed: %s", Win32ErrorString(GetLastError()));
                return false;
            }
            if (got == 0) break;
            m_buf_len += static_cast<size_t>(got);
        }
        return true;
    }

public:
    WinSeqReader(HANDLE handle, uint64_t size) : m_handle{handle}, m_size{size}, m_buf(SEQ_IO_BUFFER_BYTES) {}
    ~WinSeqReader() override
    {
        if (m_handle != INVALID_HANDLE_VALUE) ::CloseHandle(m_handle);
    }
    WinSeqReader(const WinSeqReader&) = delete;
    WinSeqReader& operator=(const WinSeqReader&) = delete;

    uint64_t Size() const noexcept override { return m_size; }
    uint64_t Offset() const noexcept override { return m_offset; }

    bool Read(std::span<std::byte> dst, std::string& err) override
    {
        if (m_offset > m_size || dst.size() > m_size - m_offset) {
            err = strprintf("sequential read past EOF (offset=%u, len=%u, size=%u)", m_offset, dst.size(), m_size);
            return false;
        }
        size_t copied{0};
        while (copied < dst.size()) {
            if (m_buf_pos == m_buf_len) {
                if (!Refill(err)) return false;
                if (m_buf_len == 0) {
                    err = strprintf("unexpected EOF during sequential read at offset %u", m_offset);
                    return false;
                }
            }
            const size_t take = std::min(m_buf_len - m_buf_pos, dst.size() - copied);
            std::memcpy(dst.data() + copied, m_buf.data() + m_buf_pos, take);
            m_buf_pos += take;
            m_offset += take;
            copied += take;
        }
        return true;
    }

    bool Seek(uint64_t offset, std::string& err) override
    {
        if (offset > m_size) {
            err = strprintf("seek past EOF (offset=%u, size=%u)", offset, m_size);
            return false;
        }
        if (offset >= m_buf_start && offset <= m_buf_start + m_buf_len) {
            m_buf_pos = static_cast<size_t>(offset - m_buf_start);
            m_offset = offset;
            return true;
        }
        m_offset = offset;
        m_buf_start = offset;
        m_buf_pos = 0;
        m_buf_len = 0;
        return true;
    }
};

bool WinWriteAll(HANDLE handle, std::span<const std::byte> src, std::string& err)
{
    size_t done{0};
    while (done < src.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(src.size() - done, size_t{1} << 30));
        DWORD written{0};
        if (!::WriteFile(handle, src.data() + done, chunk, &written, nullptr)) {
            err = strprintf("WriteFile failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        done += static_cast<size_t>(written);
    }
    return true;
}

class WinSeqWriter final : public SeqWriter
{
    HANDLE m_handle{INVALID_HANDLE_VALUE};
    uint64_t m_bytes_written{0};
    std::vector<std::byte> m_buf;

    bool FlushBuffer(std::string& err)
    {
        if (m_buf.empty()) return true;
        if (!WinWriteAll(m_handle, m_buf, err)) return false;
        m_buf.clear();
        return true;
    }

public:
    explicit WinSeqWriter(HANDLE handle) : m_handle{handle}
    {
        m_buf.reserve(SEQ_IO_BUFFER_BYTES);
    }
    ~WinSeqWriter() override
    {
        if (m_handle != INVALID_HANDLE_VALUE) ::CloseHandle(m_handle);
    }
    WinSeqWriter(const WinSeqWriter&) = delete;
    WinSeqWriter& operator=(const WinSeqWriter&) = delete;

    uint64_t BytesWritten() const noexcept override { return m_bytes_written; }

    bool Write(std::span<const std::byte> src, std::string& err) override
    {
        if (m_handle == INVALID_HANDLE_VALUE) {
            err = "write to closed SeqWriter";
            return false;
        }
        while (!src.empty()) {
            const size_t space = SEQ_IO_BUFFER_BYTES - m_buf.size();
            if (space == 0) {
                if (!FlushBuffer(err)) return false;
                continue;
            }
            if (m_buf.empty() && src.size() >= SEQ_IO_BUFFER_BYTES) {
                if (!WinWriteAll(m_handle, src, err)) return false;
                m_bytes_written += src.size();
                return true;
            }
            const size_t take = std::min(space, src.size());
            m_buf.insert(m_buf.end(), src.data(), src.data() + take);
            m_bytes_written += take;
            src = src.subspan(take);
            if (m_buf.size() == SEQ_IO_BUFFER_BYTES) {
                if (!FlushBuffer(err)) return false;
            }
        }
        return true;
    }

    bool WriteHeaderAtStart(std::span<const std::byte, BUCKET_BYTES> header, std::string& err) override
    {
        if (m_handle == INVALID_HANDLE_VALUE) {
            err = "WriteHeaderAtStart on closed SeqWriter";
            return false;
        }
        if (!FlushBuffer(err)) return false;
        LARGE_INTEGER zero{};
        LARGE_INTEGER saved{};
        if (!::SetFilePointerEx(m_handle, zero, &saved, FILE_CURRENT)) {
            err = strprintf("SetFilePointerEx(CURRENT) failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        if (!::SetFilePointerEx(m_handle, zero, nullptr, FILE_BEGIN)) {
            err = strprintf("SetFilePointerEx(BEGIN) failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        if (!WinWriteAll(m_handle, header, err)) return false;
        if (!::SetFilePointerEx(m_handle, saved, nullptr, FILE_BEGIN)) {
            err = strprintf("SetFilePointerEx(restore) failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        return true;
    }

    bool FlushAndSync(std::string& err) override
    {
        if (m_handle == INVALID_HANDLE_VALUE) {
            err = "FlushAndSync on closed SeqWriter";
            return false;
        }
        if (!FlushBuffer(err)) return false;
        if (!::FlushFileBuffers(m_handle)) {
            err = strprintf("FlushFileBuffers failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        return true;
    }

    bool Close(std::string& err) override
    {
        if (m_handle == INVALID_HANDLE_VALUE) return true;
        const bool ok = FlushBuffer(err);
        const BOOL close_ok = ::CloseHandle(m_handle);
        m_handle = INVALID_HANDLE_VALUE;
        if (!ok) return false;
        if (!close_ok) {
            err = strprintf("CloseHandle failed: %s", Win32ErrorString(GetLastError()));
            return false;
        }
        return true;
    }
};

#endif // WIN32

class DiskFileStore final : public FileStore
{
    fs::path m_dir;

    fs::path FullPath(const std::string& filename) const
    {
        return m_dir / fs::PathFromString(filename);
    }

public:
    explicit DiskFileStore(fs::path dir) : m_dir{std::move(dir)} {}

    bool IsMemoryOnly() const noexcept override { return false; }
    std::string DescribePath() const override { return fs::PathToString(m_dir); }

    std::unique_ptr<PositionalFile> OpenRandomRead(const std::string& filename, std::string& err) const override
    {
        const fs::path path = FullPath(filename);
#ifndef WIN32
        const int fd = ::open(path.c_str(), O_RDONLY | OPEN_CLOEXEC_FLAG);
        if (fd < 0) {
            err = strprintf("open(%s) failed: %s", fs::PathToString(path), SysErrorString(errno));
            return nullptr;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            err = strprintf("fstat(%s) failed: %s", fs::PathToString(path), SysErrorString(errno));
            ::close(fd);
            return nullptr;
        }
#if defined(__linux__)
        (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
#elif defined(__APPLE__) && defined(F_RDAHEAD)
        (void)::fcntl(fd, F_RDAHEAD, 0);
#endif
        return std::make_unique<PosixPositionalFile>(fd, static_cast<uint64_t>(st.st_size));
#else
        HANDLE h = ::CreateFileW(
            path.wstring().c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            err = strprintf("CreateFileW(%s) failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            return nullptr;
        }
        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(h, &sz)) {
            err = strprintf("GetFileSizeEx(%s) failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            ::CloseHandle(h);
            return nullptr;
        }
        return std::make_unique<WinPositionalFile>(h, static_cast<uint64_t>(sz.QuadPart));
#endif
    }

    std::unique_ptr<SeqReader> OpenSeqRead(const std::string& filename, std::string& err) const override
    {
        const fs::path path = FullPath(filename);
#ifndef WIN32
        const int fd = ::open(path.c_str(), O_RDONLY | OPEN_CLOEXEC_FLAG);
        if (fd < 0) {
            err = strprintf("open(%s) for seq read failed: %s", fs::PathToString(path), SysErrorString(errno));
            return nullptr;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            err = strprintf("fstat(%s) failed: %s", fs::PathToString(path), SysErrorString(errno));
            ::close(fd);
            return nullptr;
        }
#if defined(__linux__)
        (void)::posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#elif defined(__APPLE__) && defined(F_NOCACHE)
        (void)::fcntl(fd, F_NOCACHE, 1);
#endif
        return std::make_unique<PosixSeqReader>(fd, static_cast<uint64_t>(st.st_size));
#else
        HANDLE h = ::CreateFileW(
            path.wstring().c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            err = strprintf("CreateFileW(%s) for seq read failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            return nullptr;
        }
        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(h, &sz)) {
            err = strprintf("GetFileSizeEx(%s) failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            ::CloseHandle(h);
            return nullptr;
        }
        return std::make_unique<WinSeqReader>(h, static_cast<uint64_t>(sz.QuadPart));
#endif
    }

    std::unique_ptr<SeqWriter> OpenSeqWrite(const std::string& filename, std::string& err) override
    {
        const fs::path path = FullPath(filename);
#ifndef WIN32
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | OPEN_CLOEXEC_FLAG, 0644);
        if (fd < 0) {
            err = strprintf("open(%s) for seq write failed: %s", fs::PathToString(path), SysErrorString(errno));
            return nullptr;
        }
#if defined(__APPLE__) && defined(F_NOCACHE)
        (void)::fcntl(fd, F_NOCACHE, 1);
#endif
        return std::make_unique<PosixSeqWriter>(fd);
#else
        HANDLE h = ::CreateFileW(
            path.wstring().c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            err = strprintf("CreateFileW(%s) for seq write failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            return nullptr;
        }
        return std::make_unique<WinSeqWriter>(h);
#endif
    }

    bool WriteFileSync(const std::string& filename, std::span<const std::byte> data, std::string& err) override
    {
        const fs::path path = FullPath(filename);
#ifndef WIN32
        // Open without O_TRUNC so ping-pong superblock writes overwrite in place cleanly.
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | OPEN_CLOEXEC_FLAG, 0644);
        if (fd < 0) {
            err = strprintf("open(%s) for WriteFileSync failed: %s", fs::PathToString(path), SysErrorString(errno));
            return false;
        }
        bool ok = PwriteExact(fd, 0, data, err);
        if (ok) {
            while (::ftruncate(fd, static_cast<off_t>(data.size())) != 0) {
                if (errno == EINTR) continue;
                err = strprintf("ftruncate(%s) failed: %s", fs::PathToString(path), SysErrorString(errno));
                ok = false;
                break;
            }
        }
        if (ok) ok = SyncFd(fd, err);
        const int close_rc = ::close(fd);
        if (ok && close_rc != 0) {
            err = strprintf("close(%s) failed: %s", fs::PathToString(path), SysErrorString(errno));
            return false;
        }
        return ok;
#else
        HANDLE h = ::CreateFileW(
            path.wstring().c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            err = strprintf("CreateFileW(%s) for WriteFileSync failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            return false;
        }
        bool ok = WinWriteAll(h, data, err);
        if (ok && !::SetEndOfFile(h)) {
            err = strprintf("SetEndOfFile(%s) failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            ok = false;
        }
        if (ok && !::FlushFileBuffers(h)) {
            err = strprintf("FlushFileBuffers(%s) failed: %s", fs::PathToString(path), Win32ErrorString(GetLastError()));
            ok = false;
        }
        ::CloseHandle(h);
        return ok;
#endif
    }

    bool ReadFileAll(const std::string& filename, std::vector<std::byte>& out, std::string& err) const override
    {
        auto pf = OpenRandomRead(filename, err);
        if (!pf) return false;
        const uint64_t sz = pf->Size();
        if (sz > 64 * 1024 * 1024) {
            err = strprintf("ReadFileAll(%s): unexpected file size %u", filename, sz);
            return false;
        }
        out.resize(static_cast<size_t>(sz));
        if (sz == 0) return true;
        return pf->ReadExact(0, out, err);
    }

    bool FileExists(const std::string& filename) const override
    {
        std::error_code ec;
        return std::filesystem::exists(FullPath(filename).std_path(), ec);
    }

    uint64_t FileSize(const std::string& filename) const override
    {
        std::error_code ec;
        const auto sz = fs::file_size(FullPath(filename), ec);
        return ec ? 0 : static_cast<uint64_t>(sz);
    }

    bool RemoveFile(const std::string& filename, std::string& err) override
    {
        std::error_code ec;
        const fs::path path = FullPath(filename);
        fs::remove(path, ec);
        if (ec) {
            err = strprintf("remove(%s) failed: %s", fs::PathToString(path), ec.message());
            return false;
        }
        return true;
    }

    bool ListFiles(std::vector<std::string>& out, std::string& err) const override
    {
        out.clear();
        std::error_code ec;
        if (!std::filesystem::exists(m_dir.std_path(), ec)) return true;
        for (const auto& entry : fs::directory_iterator(m_dir, ec)) {
            if (ec) {
                err = strprintf("directory_iterator(%s) failed: %s", fs::PathToString(m_dir), ec.message());
                return false;
            }
            if (entry.is_regular_file(ec)) {
                out.push_back(fs::PathToString(entry.path().filename()));
            }
        }
        if (ec) {
            err = strprintf("directory_iterator(%s) failed: %s", fs::PathToString(m_dir), ec.message());
            return false;
        }
        return true;
    }

    bool SyncDirectory(std::string& err) override
    {
#ifndef WIN32
        int flags = O_RDONLY | OPEN_CLOEXEC_FLAG;
#ifdef O_DIRECTORY
        flags |= O_DIRECTORY;
#endif
        const int fd = ::open(m_dir.c_str(), flags);
        if (fd < 0) {
            err = strprintf("open dir(%s) for fsync failed: %s", fs::PathToString(m_dir), SysErrorString(errno));
            return false;
        }
        bool ok{true};
        while (::fsync(fd) != 0) {
            if (errno == EINTR) continue;
            if (errno == EINVAL) break;
            err = strprintf("fsync dir(%s) failed: %s", fs::PathToString(m_dir), SysErrorString(errno));
            ok = false;
            break;
        }
        ::close(fd);
        return ok;
#else
        (void)err;
        return true;
#endif
    }

    bool WipeAll(std::string& err) override
    {
        std::vector<std::string> files;
        if (!ListFiles(files, err)) return false;
        for (const auto& f : files) {
            if (!RemoveFile(f, err)) return false;
        }
        return SyncDirectory(err);
    }
};

class MemPositionalFile final : public PositionalFile
{
    std::shared_ptr<const std::vector<std::byte>> m_data;

public:
    explicit MemPositionalFile(std::shared_ptr<const std::vector<std::byte>> data) noexcept
        : m_data{std::move(data)} {}

    uint64_t Size() const noexcept override { return m_data->size(); }

    bool ReadExact(uint64_t offset, std::span<std::byte> dst, std::string& err) const override
    {
        if (offset > m_data->size() || dst.size() > m_data->size() - offset) {
            err = strprintf("memory read past EOF (offset=%u, len=%u, size=%u)", offset, dst.size(), m_data->size());
            return false;
        }
        if (!dst.empty()) {
            std::memcpy(dst.data(), m_data->data() + offset, dst.size());
        }
        return true;
    }
};

class MemSeqReader final : public SeqReader
{
    std::shared_ptr<const std::vector<std::byte>> m_data;
    uint64_t m_offset{0};

public:
    explicit MemSeqReader(std::shared_ptr<const std::vector<std::byte>> data) noexcept
        : m_data{std::move(data)} {}

    uint64_t Size() const noexcept override { return m_data->size(); }
    uint64_t Offset() const noexcept override { return m_offset; }

    bool Read(std::span<std::byte> dst, std::string& err) override
    {
        if (m_offset > m_data->size() || dst.size() > m_data->size() - m_offset) {
            err = strprintf("memory seq read past EOF (offset=%u, len=%u, size=%u)", m_offset, dst.size(), m_data->size());
            return false;
        }
        if (!dst.empty()) {
            std::memcpy(dst.data(), m_data->data() + m_offset, dst.size());
            m_offset += dst.size();
        }
        return true;
    }

    bool Seek(uint64_t offset, std::string& err) override
    {
        if (offset > m_data->size()) {
            err = strprintf("memory seek past EOF (offset=%u, size=%u)", offset, m_data->size());
            return false;
        }
        m_offset = offset;
        return true;
    }
};

class MemoryFileStore final : public FileStore, public std::enable_shared_from_this<MemoryFileStore>
{
    mutable Mutex m_mutex;
    std::map<std::string, std::shared_ptr<std::vector<std::byte>>> m_files GUARDED_BY(m_mutex);

    class MemSeqWriter final : public SeqWriter
    {
        std::shared_ptr<MemoryFileStore> m_store;
        std::string m_filename;
        std::shared_ptr<std::vector<std::byte>> m_buf;
        bool m_closed{false};

        void Publish()
        {
            LOCK(m_store->m_mutex);
            m_store->m_files[m_filename] = std::make_shared<std::vector<std::byte>>(*m_buf);
        }

    public:
        MemSeqWriter(std::shared_ptr<MemoryFileStore> store, std::string filename)
            : m_store{std::move(store)},
              m_filename{std::move(filename)},
              m_buf{std::make_shared<std::vector<std::byte>>()} {}

        uint64_t BytesWritten() const noexcept override { return m_buf->size(); }

        bool Write(std::span<const std::byte> src, std::string& err) override
        {
            if (m_closed) {
                err = "write to closed MemSeqWriter";
                return false;
            }
            m_buf->insert(m_buf->end(), src.data(), src.data() + src.size());
            return true;
        }

        bool WriteHeaderAtStart(std::span<const std::byte, BUCKET_BYTES> header, std::string& err) override
        {
            if (m_closed) {
                err = "WriteHeaderAtStart on closed MemSeqWriter";
                return false;
            }
            if (m_buf->size() < BUCKET_BYTES) {
                err = "WriteHeaderAtStart on file shorter than BUCKET_BYTES";
                return false;
            }
            std::memcpy(m_buf->data(), header.data(), BUCKET_BYTES);
            return true;
        }

        bool FlushAndSync(std::string& err) override
        {
            if (m_closed) {
                err = "FlushAndSync on closed MemSeqWriter";
                return false;
            }
            Publish();
            return true;
        }

        bool Close(std::string&) override
        {
            if (!m_closed) {
                Publish();
                m_closed = true;
            }
            return true;
        }
    };

public:
    bool IsMemoryOnly() const noexcept override { return true; }
    std::string DescribePath() const override { return "<memory>"; }

    std::unique_ptr<PositionalFile> OpenRandomRead(const std::string& filename, std::string& err) const override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        auto it = m_files.find(filename);
        if (it == m_files.end()) {
            err = strprintf("memory file not found: %s", filename);
            return nullptr;
        }
        return std::make_unique<MemPositionalFile>(it->second);
    }

    std::unique_ptr<SeqReader> OpenSeqRead(const std::string& filename, std::string& err) const override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        auto it = m_files.find(filename);
        if (it == m_files.end()) {
            err = strprintf("memory file not found: %s", filename);
            return nullptr;
        }
        return std::make_unique<MemSeqReader>(it->second);
    }

    std::unique_ptr<SeqWriter> OpenSeqWrite(const std::string& filename, std::string&) override
    {
        return std::make_unique<MemSeqWriter>(shared_from_this(), filename);
    }

    bool WriteFileSync(const std::string& filename, std::span<const std::byte> data, std::string&) override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        auto copy = std::make_shared<std::vector<std::byte>>(data.begin(), data.end());
        LOCK(m_mutex);
        m_files[filename] = std::move(copy);
        return true;
    }

    bool ReadFileAll(const std::string& filename, std::vector<std::byte>& out, std::string& err) const override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        auto it = m_files.find(filename);
        if (it == m_files.end()) {
            err = strprintf("memory file not found: %s", filename);
            return false;
        }
        out = *it->second;
        return true;
    }

    bool FileExists(const std::string& filename) const override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        return m_files.contains(filename);
    }

    uint64_t FileSize(const std::string& filename) const override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        auto it = m_files.find(filename);
        return it == m_files.end() ? 0 : it->second->size();
    }

    bool RemoveFile(const std::string& filename, std::string&) override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        m_files.erase(filename);
        return true;
    }

    bool ListFiles(std::vector<std::string>& out, std::string&) const override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        out.clear();
        out.reserve(m_files.size());
        for (const auto& [name, _] : m_files) {
            out.push_back(name);
        }
        return true;
    }

    bool SyncDirectory(std::string&) override { return true; }

    bool WipeAll(std::string&) override EXCLUSIVE_LOCKS_REQUIRED(!m_mutex)
    {
        LOCK(m_mutex);
        m_files.clear();
        return true;
    }
};

} // namespace

std::shared_ptr<FileStore> MakeDiskFileStore(const fs::path& dir, std::string& err)
{
    try {
        TryCreateDirectories(dir);
    } catch (const std::exception& e) {
        err = strprintf("failed to create directory %s: %s", fs::PathToString(dir), e.what());
        return nullptr;
    }
    return std::make_shared<DiskFileStore>(dir);
}

std::shared_ptr<FileStore> MakeMemoryFileStore()
{
    return std::make_shared<MemoryFileStore>();
}

} // namespace coinsdb
