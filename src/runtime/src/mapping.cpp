#include <vsl/runtime/mapping.hpp>

#include <cerrno>
#include <cstddef>
#include <limits>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vsl::runtime {
namespace {

template<class Size>
std::size_t checked_size(Size size, const std::filesystem::path& path) {
    if (size <= 0)
        throw std::filesystem::filesystem_error("cannot map empty file", path,
                                                std::make_error_code(std::errc::invalid_argument));
    if (static_cast<std::uintmax_t>(size) > (std::numeric_limits<std::size_t>::max)())
        throw std::filesystem::filesystem_error("mapping too large", path,
                                                std::make_error_code(std::errc::file_too_large));
    return static_cast<std::size_t>(size);
}

// Both APIs keep the view alive after closing the originating handles.
#ifdef _WIN32
struct Handle {
    HANDLE value;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) ::CloseHandle(value); }
};
std::error_code last_error() { return {static_cast<int>(::GetLastError()), std::system_category()}; }
#else
struct Handle {
    int value;
    ~Handle() { if (value >= 0) ::close(value); }
};
std::error_code last_error() { return {errno, std::generic_category()}; }
#endif

}  // namespace

Mapping::Mapping(const std::filesystem::path& path) {
    using std::filesystem::filesystem_error;
#ifdef _WIN32
    const Handle file{::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE) throw filesystem_error("CreateFileW", path, last_error());
    LARGE_INTEGER length{};
    if (!::GetFileSizeEx(file.value, &length)) throw filesystem_error("GetFileSizeEx", path, last_error());
    const auto size = checked_size(length.QuadPart, path);
    const Handle mapping{::CreateFileMappingW(file.value, nullptr, PAGE_READONLY, 0, 0, nullptr)};
    if (!mapping.value) throw filesystem_error("CreateFileMappingW", path, last_error());
    void* data = ::MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, size);
    if (!data) throw filesystem_error("MapViewOfFile", path, last_error());
#else
    const Handle file{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    if (file.value < 0) throw filesystem_error("open", path, last_error());
    struct stat info{};
    if (::fstat(file.value, &info) != 0) throw filesystem_error("fstat", path, last_error());
    if (!S_ISREG(info.st_mode))
        throw filesystem_error("expected regular file", path, std::make_error_code(std::errc::invalid_argument));
    const auto size = checked_size(info.st_size, path);
    void* data = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, file.value, 0);
    if (data == MAP_FAILED) throw filesystem_error("mmap", path, last_error());
#endif
    view_ = {static_cast<const std::uint8_t*>(data), size};
}

Mapping::~Mapping() noexcept {
    if (view_.empty()) return;
#ifdef _WIN32
    ::UnmapViewOfFile(view_.data());
#else
    ::munmap(const_cast<std::uint8_t*>(view_.data()), view_.size());
#endif
}

Mapping::Mapping(Mapping&& other) noexcept : view_(std::exchange(other.view_, {})) {}

Mapping& Mapping::operator=(Mapping&& other) noexcept {
    Mapping incoming(std::move(other));
    std::swap(view_, incoming.view_);
    return *this;
}

}  // namespace vsl::runtime
