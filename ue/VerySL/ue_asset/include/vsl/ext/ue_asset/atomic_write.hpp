#pragma once

#include "vsl/model/arena.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace vsl::ext::ue_asset {

struct AtomicWriteOptions {
    std::string history_dir;
    std::string backup_suffix = ".vsl.bak";
    std::string temp_suffix = ".vsl.tmp";
    size_t max_history_per_asset = 0;  // 0 = unlimited
};

struct AtomicWriteResult {
    std::string backup_path;
    bool replaced_existing = false;
};

struct AtomicBatchItem {
    std::string target_path;
    std::span<const u8> data;
    bool archive_previous = true;
};

/// Write via sidecar temp file, rename target to backup, swap temp in, then delete or archive backup.
bool atomic_write_file(const std::string& target_path,
                       std::span<const u8> data,
                       std::string& err_out,
                       const AtomicWriteOptions& opts = {},
                       AtomicWriteResult* result_out = nullptr);

/// Stage and publish a batch, rolling back on errors. Requires exclusive access; not crash-atomic.
bool atomic_write_batch(std::span<const AtomicBatchItem> items,
                        std::string& err_out,
                        const AtomicWriteOptions& opts = {},
                        std::vector<AtomicWriteResult>* results_out = nullptr);

}  // namespace vsl::ext::ue_asset
