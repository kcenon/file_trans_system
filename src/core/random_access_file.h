#pragma once

#include <kcenon/file_transfer/core/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <system_error>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kcenon::file_transfer::detail {

// Thread-safe positional file I/O handle with explicit close-before-remove.
class random_access_file {
public:
    ~random_access_file() { close(); }

    random_access_file(const random_access_file&) = delete;
    auto operator=(const random_access_file&) -> random_access_file& = delete;

    random_access_file(random_access_file&& other) noexcept = delete;
    auto operator=(random_access_file&& other) noexcept -> random_access_file& = delete;

    [[nodiscard]] static auto open_read(
        const std::filesystem::path& path,
        bool delete_on_close = false) -> result<std::shared_ptr<random_access_file>> {
        auto file = std::shared_ptr<random_access_file>(new random_access_file());
        file->path_ = path;
        file->delete_on_close_ = delete_on_close;
#ifndef _WIN32
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) {
            return unexpected{error{error_code::file_read_error,
                "Cannot open file for reading: " +
                std::error_code(errno, std::generic_category()).message()}};
        }
        file->fd_ = fd;
#else
        HANDLE handle = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return unexpected{error{error_code::file_read_error,
                "Cannot open file for reading"}};
        }
        file->handle_ = handle;
#endif
        return file;
    }

    [[nodiscard]] static auto open_read_write(
        const std::filesystem::path& path,
        bool create_if_missing = false) -> result<std::shared_ptr<random_access_file>> {
        auto file = std::shared_ptr<random_access_file>(new random_access_file());
        file->path_ = path;
#ifndef _WIN32
        int flags = O_RDWR | (create_if_missing ? O_CREAT : 0);
        int fd = ::open(path.c_str(), flags, 0644);
        if (fd < 0) {
            return unexpected{error{error_code::file_write_error,
                "Cannot open file for read/write: " +
                std::error_code(errno, std::generic_category()).message()}};
        }
        file->fd_ = fd;
#else
        HANDLE handle = CreateFileW(
            path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            create_if_missing ? OPEN_ALWAYS : OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return unexpected{error{error_code::file_write_error,
                "Cannot open file for read/write"}};
        }
        file->handle_ = handle;
#endif
        return file;
    }

    [[nodiscard]] auto is_open() const noexcept -> bool {
#ifndef _WIN32
        return fd_ >= 0;
#else
        return handle_ != INVALID_HANDLE_VALUE;
#endif
    }

    [[nodiscard]] auto pread_exact(uint64_t offset, std::span<std::byte> out) const
        -> result<std::size_t> {
        if (!is_open()) {
            return unexpected{error{error_code::file_read_error, "File handle is closed"}};
        }
        if (out.empty()) {
            return std::size_t{0};
        }
#ifndef _WIN32
        std::size_t total = 0;
        while (total < out.size()) {
            ssize_t n = ::pread(
                fd_,
                out.data() + total,
                out.size() - total,
                static_cast<off_t>(offset + total));
            if (n < 0) {
                if (errno == EINTR) continue;
                return unexpected{error{error_code::file_read_error,
                    "Read failed: " +
                    std::error_code(errno, std::generic_category()).message()}};
            }
            if (n == 0) {
                break;
            }
            total += static_cast<std::size_t>(n);
        }
        if (total != out.size()) {
            return unexpected{error{error_code::file_read_error,
                "Unexpected end of file while reading chunk"}};
        }
        return total;
#else
        std::lock_guard lock(win_mutex_);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return unexpected{error{error_code::file_read_error, "File handle is closed"}};
        }
        std::size_t total = 0;
        while (total < out.size()) {
            OVERLAPPED ov{};
            const uint64_t pos = offset + total;
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            const auto remaining = out.size() - total;
            const DWORD to_read = remaining > static_cast<std::size_t>(MAXDWORD)
                ? MAXDWORD : static_cast<DWORD>(remaining);
            DWORD bytes_read = 0;
            if (!ReadFile(handle_, out.data() + total, to_read, &bytes_read, &ov)) {
                if (GetLastError() == ERROR_HANDLE_EOF) {
                    break;
                }
                return unexpected{error{error_code::file_read_error, "ReadFile failed"}};
            }
            if (bytes_read == 0) {
                break;
            }
            total += bytes_read;
        }
        if (total != out.size()) {
            return unexpected{error{error_code::file_read_error,
                "Unexpected end of file while reading chunk"}};
        }
        return total;
#endif
    }

    [[nodiscard]] auto pwrite_exact(uint64_t offset, std::span<const std::byte> data)
        -> result<void> {
        if (!is_open()) {
            return unexpected{error{error_code::file_write_error, "File handle is closed"}};
        }
        if (data.empty()) {
            return {};
        }
#ifndef _WIN32
        std::size_t total = 0;
        while (total < data.size()) {
            ssize_t n = ::pwrite(
                fd_,
                data.data() + total,
                data.size() - total,
                static_cast<off_t>(offset + total));
            if (n < 0) {
                if (errno == EINTR) continue;
                return unexpected{error{error_code::file_write_error,
                    "Write failed: " +
                    std::error_code(errno, std::generic_category()).message()}};
            }
            total += static_cast<std::size_t>(n);
        }
        return {};
#else
        std::lock_guard lock(win_mutex_);
        if (handle_ == INVALID_HANDLE_VALUE) {
            return unexpected{error{error_code::file_write_error, "File handle is closed"}};
        }
        std::size_t total = 0;
        while (total < data.size()) {
            OVERLAPPED ov{};
            const uint64_t pos = offset + total;
            ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
            const auto remaining = data.size() - total;
            const DWORD to_write = remaining > static_cast<std::size_t>(MAXDWORD)
                ? MAXDWORD : static_cast<DWORD>(remaining);
            DWORD bytes_written = 0;
            if (!WriteFile(handle_, data.data() + total, to_write, &bytes_written, &ov)) {
                return unexpected{error{error_code::file_write_error, "WriteFile failed"}};
            }
            total += bytes_written;
        }
        return {};
#endif
    }

    [[nodiscard]] auto sync() -> result<void> {
        if (!is_open()) {
            return unexpected{error{error_code::file_write_error, "File handle is closed"}};
        }
#ifndef _WIN32
        if (::fsync(fd_) != 0) {
            return unexpected{error{error_code::file_write_error,
                std::error_code(errno, std::generic_category()).message()}};
        }
        return {};
#else
        std::lock_guard lock(win_mutex_);
        if (handle_ == INVALID_HANDLE_VALUE || !FlushFileBuffers(handle_)) {
            return unexpected{error{error_code::file_write_error,
                "Cannot flush file to stable storage"}};
        }
        return {};
#endif
    }

    void close() {
#ifndef _WIN32
        int fd = -1;
        {
            std::lock_guard lock(close_mutex_);
            fd = fd_;
            fd_ = -1;
        }
        if (fd >= 0) {
            ::close(fd);
            if (delete_on_close_ && !path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(path_, ec);
            }
        }
#else
        HANDLE handle = INVALID_HANDLE_VALUE;
        {
            std::lock_guard lock(win_mutex_);
            handle = handle_;
            handle_ = INVALID_HANDLE_VALUE;
        }
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            if (delete_on_close_ && !path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(path_, ec);
            }
        }
#endif
    }

private:
    random_access_file() = default;

    std::filesystem::path path_;
    bool delete_on_close_{false};
#ifndef _WIN32
    int fd_{-1};
    mutable std::mutex close_mutex_;
#else
    HANDLE handle_{INVALID_HANDLE_VALUE};
    mutable std::mutex win_mutex_;
#endif
};

}  // namespace kcenon::file_transfer::detail
