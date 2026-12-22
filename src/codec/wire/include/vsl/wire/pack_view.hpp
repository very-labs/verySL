#pragma once

#include "vsl/model/xxh3.hpp"

#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>

namespace vsl::wire {

/// Borrowed view over an immutable VSPK mapping. The caller must keep the bytes
/// alive and unchanged for the lifetime of this view and all returned spans.
/// Mapping the file at a page boundary preserves the 16-byte blob alignment.
class PackView {
    using u8 = std::uint8_t;
    using u32 = std::uint32_t;
    using u64 = std::uint64_t;
    static constexpr u64 header_size = 64, blob_size = 24, entry_size = 12;
    std::span<const u8> bytes_;
    u64 entries_ = 0, paths_ = 0;
    u32 count_ = 0;

    explicit PackView(std::span<const u8> bytes) : bytes_(bytes) {}

    template<class T> T read(u64 offset) const noexcept {
        T value;
        std::memcpy(&value, bytes_.data() + offset, sizeof(value));
        return value;
    }
    std::string_view path(u64 entry) const noexcept {
        const auto* p = bytes_.data() + paths_ + read<u32>(entry);
        return {reinterpret_cast<const char*>(p), read<u32>(entry + 4)};
    }
    void verify() {
        if (bytes_.size() < header_size || std::memcmp(bytes_.data(), "VSPK", 4) ||
            read<u32>(4) != 1 || read<u64>(56) != 0)
            throw std::runtime_error("VSPK: invalid header");
        count_ = read<u32>(8);
        const auto blobs = read<u32>(12);
        entries_ = header_size + blobs * blob_size;
        paths_ = entries_ + count_ * entry_size;
        if (blobs > count_ || read<u64>(16) != header_size || read<u64>(24) != entries_ ||
            read<u64>(32) != paths_ || paths_ > bytes_.size())
            throw std::runtime_error("VSPK: invalid table layout");

        // Canonical packs number unique blobs in first-use order. This also
        // proves that every blob is reachable without allocating a bitmap.
        u32 next_blob = 0;
        u64 path_bytes = 0, logical = 0;
        std::string_view previous;
        for (u64 entry = entries_; entry < paths_; entry += entry_size) {
            const auto len = read<u32>(entry + 4), idx = read<u32>(entry + 8);
            if (!len || read<u32>(entry) != path_bytes || idx >= blobs || idx > next_blob ||
                len > bytes_.size() - paths_ - path_bytes)
                throw std::runtime_error("VSPK: invalid entry");
            if (idx == next_blob) ++next_blob;
            const auto name = path(entry);
            if (name <= previous || name.find('\0') != std::string_view::npos)
                throw std::runtime_error("VSPK: invalid path order or name");
            previous = name;
            path_bytes += len;
            const auto size = read<u64>(header_size + idx * blob_size + 16);
            if (size > UINT64_MAX - logical) throw std::runtime_error("VSPK: logical size overflow");
            logical += size;
        }
        if (next_blob != blobs || logical != read<u64>(40))
            throw std::runtime_error("VSPK: inconsistent entry totals");

        u64 cursor = paths_ + path_bytes, stored = 0;
        for (u64 blob = header_size; blob < entries_; blob += blob_size) {
            const auto off = read<u64>(blob + 8), len = read<u64>(blob + 16);
            if (off != align_blob(cursor) || off > bytes_.size() || len > bytes_.size() - off)
                throw std::runtime_error("VSPK: invalid blob extent");
            for (; cursor < off; ++cursor)
                if (bytes_[cursor]) throw std::runtime_error("VSPK: nonzero padding");
            if (xxh3_64(bytes_.data() + off, static_cast<std::size_t>(len), 0x5041434Bull) != read<u64>(blob))
                throw std::runtime_error("VSPK: blob digest mismatch");
            cursor = off + len;
            stored += len;
        }
        if (cursor != bytes_.size() || stored != read<u64>(48))
            throw std::runtime_error("VSPK: inconsistent payload size");
    }

public:
    static constexpr u64 align_blob(u64 offset) noexcept { return (offset + 15) & ~u64{15}; }

    static PackView open_verified(std::span<const u8> bytes) {
        PackView view(bytes);
        view.verify();
        return view;
    }

    u32 size() const noexcept { return count_; }
    std::string_view path_at(u32 index) const noexcept {
        return index < count_ ? path(entries_ + index * entry_size) : std::string_view{};
    }

    std::span<const u8> get(std::string_view name) const noexcept {
        u32 lo = 0, hi = count_;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            const auto entry = entries_ + mid * entry_size;
            const auto cmp = path(entry).compare(name);
            if (cmp < 0) lo = mid + 1;
            else if (cmp > 0) hi = mid;
            else {
                const auto blob = header_size + read<u32>(entry + 8) * blob_size;
                return bytes_.subspan(static_cast<std::size_t>(read<u64>(blob + 8)),
                                      static_cast<std::size_t>(read<u64>(blob + 16)));
            }
        }
        return {};
    }
};

}  // namespace vsl::wire
