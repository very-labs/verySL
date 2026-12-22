#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace vsl::blob {
using Bytes = std::span<const std::uint8_t>;
inline constexpr std::uint64_t seed = 14695981039346656037ULL;
std::uint64_t hash(Bytes, std::uint64_t initial = seed) noexcept;
Bytes bytes(std::string_view) noexcept;
struct BlobRef {
    std::uint64_t id = 0, revision = 0, size = 0, hash = seed;
    bool operator==(const BlobRef&) const = default;
};
class ByteView {
public:
    ByteView() = default;
    ByteView(const ByteView&) = default;
    ByteView& operator=(const ByteView&) = default;
    ByteView(ByteView&& rhs) noexcept : owner_(std::move(rhs.owner_)), data_(std::exchange(rhs.data_, {})) {}
    ByteView& operator=(ByteView&& rhs) noexcept {
        if (this != &rhs) { data_ = std::exchange(rhs.data_, {}); owner_ = std::move(rhs.owner_); }
        return *this;
    }
    ByteView(std::shared_ptr<const void> owner, Bytes data);
    Bytes bytes() const noexcept { return data_; }
    std::string_view text() const noexcept;
    std::size_t size() const noexcept { return data_.size(); }
    ByteView slice(std::size_t offset, std::size_t count) const;
private:
    std::shared_ptr<const void> owner_;
    Bytes data_;
};
using TextView = ByteView;
class Source {
public:
    virtual ~Source() = default;
    virtual void read_at(std::uint64_t offset, std::span<std::uint8_t> out) const = 0;
    virtual std::optional<ByteView> try_view(std::uint64_t, std::size_t) const { return {}; }
};
struct Extent;
namespace detail { class Directory; }
class Reader {
public:
    Reader() = default;
    Reader(BlobRef ref, std::shared_ptr<const Source> source);
    Reader(BlobRef ref, std::shared_ptr<const Source> source, const Reader& prefix);
    void check_prefix() const;
    static Reader memory(std::string data);
    static Reader concat(std::vector<Reader> parts);
    Reader identified(std::uint64_t id, std::uint64_t revision) const {
        auto result = *this;
        result.ref_.id = id;
        result.ref_.revision = revision;
        return result;
    }
    BlobRef ref() const noexcept { return ref_; }
    std::weak_ptr<const void> owner() const noexcept { return source_; }
    std::uint64_t size() const noexcept { return ref_.size; }
    std::optional<ByteView> try_view(std::uint64_t offset, std::size_t count) const;
    void read_at(std::uint64_t offset, std::span<std::uint8_t> out) const;
    std::string read(std::uint64_t offset, std::size_t count) const;
    std::string materialize() const;
    void chunks(std::uint64_t offset, std::uint64_t count, std::size_t block,
                const std::function<void(ByteView)>& visit) const;
    bool verify(std::size_t block = 65536) const;
private:
    friend Reader from_extents(BlobRef, std::vector<Extent>);
    friend class detail::Directory;
    BlobRef ref_;
    std::shared_ptr<const Source> source_;
    int height_ = 0;
    unsigned nesting_ = 0;
};
class Writer {
public:
    virtual ~Writer() = default;
    virtual void append(Bytes) = 0;
    virtual std::uint64_t size() const noexcept = 0;
    virtual std::optional<std::uint64_t> prefix_hash() const { return {}; }
    virtual Reader finish() = 0;
};
std::unique_ptr<Writer> memory_writer(std::uint64_t limit = UINT64_MAX);
}
#include "detail/blob.inl"
