#pragma once
#include <vsl/blob/blob.hpp>
#include <cstddef>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace vsl::blob {
enum class StoreEvent { BeforeSync, BeforePublish, AfterPublish };
struct BlockStats {
    std::atomic<std::uint64_t> checked_bytes{0}, blocks{0};
};
struct StoreOptions {
    bool mmap = true;
    std::uint64_t max_bytes = UINT64_MAX;
    std::uint64_t max_mapping_bytes = 64ULL << 20;
    std::function<void(StoreEvent, BlobRef)> hook{};
    std::shared_ptr<BlockStats> stats{};
};

class StagedWriter : public Writer {
public:
    // Save this token durably before acknowledging a resumable prefix.
    virtual BlobRef checkpoint() = 0;
};

class Store {
public:
    explicit Store(std::filesystem::path root, StoreOptions options = {});
    std::unique_ptr<Writer> begin() const;
    std::unique_ptr<StagedWriter> stage() const;
    std::unique_ptr<StagedWriter> resume(BlobRef prefix) const;
    std::vector<std::uint64_t> pending() const;
    bool discard(std::uint64_t id) const;
    Reader open(BlobRef) const;
    BlobRef describe(std::uint64_t id) const;
    std::uint64_t max_bytes() const noexcept { return options_.max_bytes; }
    // Reopens by path on each access. Defer GC until all lazy readers expire.
    Reader open_lazy(BlobRef) const;
    std::vector<BlobRef> list() const;
    // The host must remove all persistent references before retiring a segment.
    bool erase(BlobRef) const;
    std::size_t collect_retired() const;
private:
    std::filesystem::path root_;
    StoreOptions options_;
};
}
