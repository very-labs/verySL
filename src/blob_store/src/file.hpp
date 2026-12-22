#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace vsl::blob::disk {
using Path = std::filesystem::path;
using Offset = std::uint64_t;
enum class Mode { Read, Create, Resume };
class File {
public:
    File(const Path&, Mode);
    ~File();
    Offset length() const;
    void read(Offset, std::span<std::uint8_t>) const;
    void write(Offset, std::span<const std::uint8_t>);
    void truncate(Offset);
    void sync();
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};
void sync_directory(const Path&);
void publish(const Path& from, const Path& to);
}
