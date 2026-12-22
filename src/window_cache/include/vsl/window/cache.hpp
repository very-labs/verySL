#pragma once

#include <vsl/blob/blob.hpp>
#include <vsl/window/window.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vsl::window {

struct CacheScope {
    std::string host, user, subscription;
    std::uint64_t permission_version = 0;
};

struct CacheBudget {
    std::uint64_t bytes = 64u << 20;
    std::uint32_t entries = 512, neighbors = 1;
};

struct CacheUsage {
    std::uint64_t bytes, entries;
};

class Cache {
public:
    Cache(const std::filesystem::path&, const CacheScope&, Identity, CacheBudget = {});
    ~Cache();
    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;

    bool store(std::int32_t slot, const Page&, bool focus = true);
    std::optional<Page> latest();
    std::optional<Page> load(std::int32_t slot, bool focus = false);

    using TextSource = std::function<bool(std::uint64_t offset, std::span<char> destination)>;
    bool store_text(std::uint64_t id, std::uint64_t revision, std::string_view bytes);
    bool store_text(std::uint64_t id, std::uint64_t revision, std::uint64_t size, const TextSource&);
    std::optional<std::string> read_text(std::uint64_t id, std::uint64_t revision,
                                         std::uint64_t offset, std::uint64_t count);
    bool store_blob(std::uint64_t id, std::uint64_t revision, const blob::Reader& reader);
    bool append_blob(blob::BlobRef base, const blob::Reader& updated);
    std::optional<blob::Reader> open_blob(std::uint64_t id, std::uint64_t revision) const;
    CacheUsage usage() const;
    void clear();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vsl::window
