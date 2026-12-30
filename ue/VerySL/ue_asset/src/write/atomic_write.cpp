#include "vsl/ext/ue_asset/atomic_write.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::ext::ue_asset {
namespace {

namespace fs = std::filesystem;

std::atomic<u64> g_write_seq{0};

std::string make_stamp() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    const u64 seq = ++g_write_seq;
    return std::to_string(ns) + "-" + std::to_string(seq);
}

fs::path sidecar_path(const fs::path& target,
                      const std::string& suffix,
                      const std::string& stamp) {
    const auto name = target.filename().string() + suffix + "." + stamp;
    return target.has_parent_path() ? (target.parent_path() / name) : fs::path(name);
}

bool is_history_stamp(std::string_view mid) {
    const size_t dash = mid.find('-');
    if (dash == std::string_view::npos || dash == 0 || dash + 1 >= mid.size()) return false;
    auto all_digits = [](std::string_view s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
            return std::isdigit(c) != 0;
        });
    };
    return all_digits(mid.substr(0, dash)) && all_digits(mid.substr(dash + 1));
}

void prune_history_for_asset(const fs::path& dir,
                             const fs::path& target,
                             size_t max_keep) {
    if (max_keep == 0) return;
    const std::string prefix = target.stem().string() + "-";
    const std::string ext = target.extension().string();
    std::vector<fs::path> matches;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        if (!fs::is_regular_file(entry.symlink_status(ec))) continue;
        const std::string name = entry.path().filename().string();
        if (name.size() <= prefix.size() + ext.size()) continue;
        if (name.compare(0, prefix.size(), prefix) != 0) continue;
        if (name.compare(name.size() - ext.size(), ext.size(), ext) != 0) continue;
        const std::string_view mid(name.data() + prefix.size(),
                                   name.size() - prefix.size() - ext.size());
        if (!is_history_stamp(mid)) continue;
        matches.push_back(entry.path());
    }
    if (ec || matches.size() <= max_keep) return;

    auto sort_key = [](const fs::path& p) {
        std::error_code t_ec;
        const auto mtime = fs::last_write_time(p, t_ec);
        const std::string name = p.filename().string();
        const size_t dash = name.rfind('-');
        const size_t dot = name.rfind('.');
        u64 seq = 0;
        if (dash != std::string::npos && dot != std::string::npos && dot > dash + 1) {
            for (size_t i = dash + 1; i < dot; ++i) {
                if (std::isdigit(static_cast<unsigned char>(name[i]))) {
                    seq = seq * 10 + static_cast<u64>(name[i] - '0');
                }
            }
        }
        return std::pair<fs::file_time_type, u64>{mtime, seq};
    };
    std::sort(matches.begin(), matches.end(), [&](const fs::path& a, const fs::path& b) {
        const auto ka = sort_key(a);
        const auto kb = sort_key(b);
        if (ka.first != kb.first) return ka.first < kb.first;
        if (ka.second != kb.second) return ka.second < kb.second;
        return a.filename().string() < b.filename().string();
    });
    const size_t to_remove = matches.size() - max_keep;
    for (size_t i = 0; i < to_remove; ++i) {
        std::error_code rm_ec;
        fs::remove(matches[i], rm_ec);
    }
}

bool regular_or_missing(const fs::path& path, bool& existing, std::string& error) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    existing = fs::is_regular_file(status);
    if (existing || status.type() == fs::file_type::not_found) return true;
    error = "expected regular file or missing target: " + path.string();
    if (ec) error += ": " + ec.message();
    return false;
}

bool contains_path(const fs::path& root, const fs::path& path) {
    return std::mismatch(root.begin(), root.end(), path.begin(), path.end()).first == root.end();
}

bool write_temp_file(const fs::path& temp, std::span<const u8> data, std::string& err_out) {
    std::ofstream ofs(temp, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err_out = "failed to open temp file for write: " + temp.string();
        return false;
    }
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
    ofs.flush();
    if (!ofs.good()) {
        ofs.close();
        std::error_code rm_ec;
        fs::remove(temp, rm_ec);
        err_out = "failed to write temp file: " + temp.string();
        return false;
    }
    ofs.close();
    if (!ofs) {
        std::error_code rm_ec;
        fs::remove(temp, rm_ec);
        err_out = "failed to close temp file: " + temp.string();
        return false;
    }
    return true;
}

}  // namespace

bool atomic_write_batch(std::span<const AtomicBatchItem> items,
                        std::string& err_out,
                        const AtomicWriteOptions& opts,
                        std::vector<AtomicWriteResult>* results_out) {
    if (results_out) results_out->clear();
    if (items.empty()) return true;
    if (opts.history_dir.find('\0') != std::string::npos || opts.temp_suffix.find('\0') != std::string::npos ||
        opts.backup_suffix.find('\0') != std::string::npos || opts.temp_suffix.find_first_of("/\\") != std::string::npos ||
        opts.backup_suffix.find_first_of("/\\") != std::string::npos) {
        err_out = "invalid sidecar suffix"; return false;
    }

    struct Stage {
        fs::path target;
        fs::path directory;
        fs::path temp;
        fs::path backup;
        fs::path archive;
        std::string stamp;
        bool had_existing = false;
        bool reserved = false;
        bool backed_up = false;
        bool swapped = false;
    };

    std::vector<Stage> stages;
    stages.reserve(items.size());
    std::error_code ec;
    fs::path history;
    if (!opts.history_dir.empty()) {
        history = fs::absolute(opts.history_dir, ec);
        if (!ec) history = fs::weakly_canonical(history, ec);
        if (ec) { err_out = "invalid history directory: " + ec.message(); return false; }
    }

    for (const auto& item : items) {
        if (item.target_path.find('\0') != std::string::npos) { err_out = "invalid file target"; return false; }
        const fs::path target(item.target_path);
        if (target.filename().empty() || target.filename() == "." || target.filename() == "..") {
            err_out = "invalid file target: " + item.target_path; return false;
        }
        Stage st;
        if (!regular_or_missing(target, st.had_existing, err_out)) return false;
        st.target = fs::absolute(target, ec);
        if (!ec) st.target = fs::weakly_canonical(st.target, ec);
        if (ec) { err_out = "invalid target path: " + ec.message(); return false; }
        for (const auto& earlier : stages) {
            if (contains_path(earlier.target, st.target) || contains_path(st.target, earlier.target) ||
                (st.had_existing && earlier.had_existing && fs::equivalent(earlier.target, st.target, ec)) || ec) {
                err_out = "duplicate or conflicting target path in atomic batch: " + item.target_path; return false;
            }
        }
        if (!history.empty() && (contains_path(st.target, history) ||
            (opts.max_history_per_asset && st.target.parent_path() == history))) {
            err_out = "history directory conflicts with output: " + item.target_path; return false;
        }
        st.stamp = make_stamp();
        st.directory = sidecar_path(st.target, opts.temp_suffix, st.stamp);
        st.temp = st.directory / "pending";
        st.backup = st.directory / ("original" + opts.backup_suffix);
        stages.push_back(std::move(st));
    }

    auto cleanup_temps = [&]() {
        for (const auto& st : stages) {
            if (!st.reserved) continue;
            std::error_code rm_ec;
            fs::remove(st.temp, rm_ec);
            fs::remove(st.directory, rm_ec);
        }
    };
    auto rollback_all = [&]() {
        for (auto it = stages.rbegin(); it != stages.rend(); ++it) {
            std::error_code rb_ec;
            if (it->swapped) fs::rename(it->target, it->temp, rb_ec);
            if (!rb_ec && it->backed_up) {
                const auto current = fs::symlink_status(it->target, rb_ec);
                if (current.type() == fs::file_type::not_found) fs::rename(it->backup, it->target, rb_ec);
                else if (!rb_ec) rb_ec = std::make_error_code(std::errc::file_exists);
            }
            if (rb_ec) {
                err_out += "; rollback failed for " + it->target.string() + ": " + rb_ec.message();
                if (it->backed_up) err_out += "; original retained at " + it->backup.string();
            } else if (!it->archive.empty()) {
                fs::remove(it->archive, rb_ec);
            }
        }
        cleanup_temps();
    };

    // Phase 1: Stage all sidecar temp files.
    for (size_t i = 0; i < items.size(); ++i) {
        auto& st = stages[i];
        if (st.target.has_parent_path()) {
            fs::create_directories(st.target.parent_path(), ec);
            if (ec) {
                err_out = "failed to create parent directory for '" + items[i].target_path + "': " + ec.message();
                cleanup_temps();
                return false;
            }
        }
        if (!fs::create_directory(st.directory, ec)) {
            err_out = "cannot reserve output sidecar: " + st.directory.string(); cleanup_temps(); return false;
        }
        st.reserved = true;
        if (!write_temp_file(st.temp, items[i].data, err_out)) {
            cleanup_temps();
            return false;
        }
    }

    // Archive before publishing; keep a local rollback copy until every swap succeeds.
    for (size_t i = 0; i < items.size(); ++i) {
        auto& st = stages[i];
        bool exists;
        if (!regular_or_missing(st.target, exists, err_out) || exists != st.had_existing) {
            err_out = "output changed during staging: " + st.target.string(); rollback_all(); return false;
        }
        if (!st.had_existing) continue;
        fs::rename(st.target, st.backup, ec);
        if (ec) {
            err_out = "failed to move original to backup '" + st.backup.string() + "': " + ec.message();
            rollback_all();
            return false;
        }
        st.backed_up = true;
        if (!history.empty() && items[i].archive_previous) {
            const auto dest = history / (st.target.stem().string() + "-" + st.stamp + st.target.extension().string());
            fs::create_directories(history, ec);
            if (ec || !fs::copy_file(st.backup, dest, fs::copy_options::none, ec)) {
                err_out = "failed to archive backup to '" + dest.string() + "': " + ec.message();
                rollback_all(); return false;
            }
            st.archive = dest;
        }
    }

    // Phase 3: Swap every temp file into place.
    for (size_t i = 0; i < items.size(); ++i) {
        auto& st = stages[i];
        bool exists;
        if (!regular_or_missing(st.target, exists, err_out) || exists) {
            err_out = "output appeared during swap: " + st.target.string(); rollback_all(); return false;
        }
        fs::rename(st.temp, st.target, ec);
        if (ec) {
            err_out = "failed to swap temp file into '" + items[i].target_path + "': " + ec.message();
            rollback_all();
            return false;
        }
        st.swapped = true;
    }

    if (results_out) results_out->resize(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& st = stages[i];
        if (results_out) (*results_out)[i].replaced_existing = st.had_existing;
        if (!st.had_existing) continue;
        fs::remove(st.backup, ec);
        if (!st.archive.empty()) {
            if (results_out) (*results_out)[i].backup_path = st.archive.string();
            prune_history_for_asset(history, st.target, opts.max_history_per_asset);
        }
    }
    cleanup_temps();
    return true;
}

bool atomic_write_file(const std::string& target_path,
                       std::span<const u8> data,
                       std::string& err_out,
                       const AtomicWriteOptions& opts,
                       AtomicWriteResult* result_out) {
    AtomicBatchItem item{target_path, data};
    std::vector<AtomicWriteResult> results;
    const bool ok = atomic_write_batch(std::span<const AtomicBatchItem>(&item, 1), err_out, opts,
                                       result_out ? &results : nullptr);
    if (result_out && !results.empty()) *result_out = std::move(results[0]);
    return ok;
}

}  // namespace vsl::ext::ue_asset
