#pragma once

#include <filesystem>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vsl::support {

// The lock file stays in place. Unlinking it on release would let two callers
// lock different inodes. The OS releases ownership even on abnormal exit.
class FileLock {
#ifdef _WIN32
    HANDLE handle_;
#else
    int fd_;
#endif
public:
    explicit FileLock(const std::filesystem::path& path) {
#ifdef _WIN32
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        OVERLAPPED op{};
        if (handle_ != INVALID_HANDLE_VALUE && GetFileInformationByHandle(handle_, &info) &&
            !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
            info.nNumberOfLinks == 1 && LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK |
                LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &op)) return;
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        fd_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
        struct stat info{};
        if (fd_ >= 0 && ::fstat(fd_, &info) == 0 && S_ISREG(info.st_mode) &&
            info.st_nlink == 1 && ::flock(fd_, LOCK_EX | LOCK_NB) == 0) return;
        if (fd_ >= 0) ::close(fd_);
#endif
        throw std::runtime_error("lock busy or unavailable: " + path.string());
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    ~FileLock() {
#ifdef _WIN32
        CloseHandle(handle_);
#else
        ::close(fd_);
#endif
    }
};

} // namespace vsl::support
