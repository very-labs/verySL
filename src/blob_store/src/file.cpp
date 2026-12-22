#include "file.hpp"
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <system_error>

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

namespace vsl::blob::disk {
namespace {
[[noreturn]] void fail(const char* operation, const Path& path) {
#ifdef _WIN32
    std::error_code code(static_cast<int>(GetLastError()), std::system_category());
#else
    std::error_code code(errno, std::generic_category());
#endif
    throw std::filesystem::filesystem_error(operation, path, code);
}
constexpr std::size_t transfer_limit = 1u << 26;
}

struct File::Impl {
    Path path;
#ifdef _WIN32
    HANDLE fd = INVALID_HANDLE_VALUE;
    ~Impl() { if (fd != INVALID_HANDLE_VALUE) CloseHandle(fd); }
#else
    int fd = -1;
    ~Impl() { if (fd >= 0) ::close(fd); }
#endif
};

File::File(const Path& path, Mode mode) : p_(std::make_unique<Impl>()) {
    p_->path = path;
    const bool read = mode == Mode::Read;
#ifdef _WIN32
    p_->fd = CreateFileW(path.c_str(), read ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE),
                        FILE_SHARE_DELETE | (read ? FILE_SHARE_READ : 0), nullptr,
                        mode == Mode::Create ? CREATE_NEW : OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (p_->fd == INVALID_HANDLE_VALUE) fail("open blob", path);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(p_->fd, &info)) fail("stat blob", path);
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
        throw std::runtime_error("expected regular segment file");
#else
    const int flags = read ? O_RDONLY : O_RDWR | (mode == Mode::Create ? O_CREAT | O_EXCL : 0);
    p_->fd = ::open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (p_->fd < 0) fail("open blob", path);
    struct stat st{};
    if (::fstat(p_->fd, &st)) fail("stat blob", path);
    if (!S_ISREG(st.st_mode)) throw std::runtime_error("expected regular segment file");
    if (!read) {
        if (::flock(p_->fd, LOCK_EX | LOCK_NB)) fail("lock staged blob", path);
        struct stat current{};
        if (::lstat(path.c_str(), &current)) fail("locate staged blob", path);
        if (current.st_dev != st.st_dev || current.st_ino != st.st_ino || current.st_nlink != 1)
            throw std::runtime_error("stage changed while acquiring lock");
    }
#endif
}
File::~File() = default;

Offset File::length() const {
#ifdef _WIN32
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(p_->fd, &size)) fail("size blob", p_->path);
    return static_cast<Offset>(size.QuadPart);
#else
    struct stat st{};
    if (::fstat(p_->fd, &st)) fail("size blob", p_->path);
    return static_cast<Offset>(st.st_size);
#endif
}

void File::read(Offset offset, std::span<std::uint8_t> out) const {
    while (!out.empty()) {
        const auto size = std::min(transfer_limit, out.size());
#ifdef _WIN32
        OVERLAPPED pos{};
        pos.Offset = static_cast<DWORD>(offset);
        pos.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD n{};
        if (!ReadFile(p_->fd, out.data(), static_cast<DWORD>(size), &n, &pos)) fail("read blob", p_->path);
#else
        if (offset > static_cast<Offset>(std::numeric_limits<off_t>::max()))
            throw std::length_error("blob offset exceeds platform limit");
        auto n = ::pread(p_->fd, out.data(), size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("read blob", p_->path);
#endif
        if (n == 0) throw std::runtime_error("truncated segment");
        offset += n;
        out = out.subspan(static_cast<std::size_t>(n));
    }
}

void File::write(Offset offset, std::span<const std::uint8_t> in) {
    while (!in.empty()) {
        const auto size = std::min(transfer_limit, in.size());
#ifdef _WIN32
        OVERLAPPED pos{};
        pos.Offset = static_cast<DWORD>(offset);
        pos.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD n{};
        if (!WriteFile(p_->fd, in.data(), static_cast<DWORD>(size), &n, &pos)) fail("write blob", p_->path);
#else
        if (offset > static_cast<Offset>(std::numeric_limits<off_t>::max()))
            throw std::length_error("blob offset exceeds platform limit");
        auto n = ::pwrite(p_->fd, in.data(), size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("write blob", p_->path);
#endif
        if (n == 0) throw std::runtime_error("short segment write");
        offset += n;
        in = in.subspan(static_cast<std::size_t>(n));
    }
}

void File::truncate(Offset size) {
#ifdef _WIN32
    if (size > static_cast<Offset>(std::numeric_limits<LONGLONG>::max()))
        throw std::length_error("blob size exceeds platform limit");
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFilePointerEx(p_->fd, pos, nullptr, FILE_BEGIN) || !SetEndOfFile(p_->fd)) fail("resize blob", p_->path);
#else
    if (size > static_cast<Offset>(std::numeric_limits<off_t>::max()))
        throw std::length_error("blob size exceeds platform limit");
    if (::ftruncate(p_->fd, static_cast<off_t>(size))) fail("resize blob", p_->path);
#endif
}

void File::sync() {
#ifdef _WIN32
    if (!FlushFileBuffers(p_->fd)) fail("flush blob", p_->path);
#elif defined(__APPLE__)
    if (::fcntl(p_->fd, F_FULLFSYNC) < 0) fail("full sync blob", p_->path);
#else
    if (::fsync(p_->fd) != 0) fail("sync blob", p_->path);
#endif
}

void sync_directory(const Path& dir) {
#ifdef _WIN32
    (void)dir; // Publication uses write-through rename.
#else
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) fail("open blob directory", dir);
    const int result = ::fsync(fd);
    const int error = errno;
    ::close(fd);
    if (result) throw std::filesystem::filesystem_error("sync blob directory", dir, {error, std::generic_category()});
#endif
}

void publish(const Path& from, const Path& to) {
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) fail("publish blob", to);
#else
    if (::link(from.c_str(), to.c_str()) != 0) {
        if (errno == EEXIST) throw std::runtime_error("segment already published");
        fail("publish blob", to);
    }
    if (::unlink(from.c_str()) != 0 && errno != ENOENT) fail("cleanup staged blob", from);
    sync_directory(to.parent_path());
#endif
}
}
