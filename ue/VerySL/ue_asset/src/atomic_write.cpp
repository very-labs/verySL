#include "vsl/ext/ue_asset/atomic_write.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_set>

namespace vsl::ext::ue_asset {
namespace {

namespace fs = std::filesystem;

std::atomic<u64> g_write_seq{0};

std::string make_stamp() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    const u64 seq = ++g_write_seq;
    return std::to_string(ms) + "-" + std::to_string(seq);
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
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.size() <= prefix.size() + ext.size()) continue;
        if (name.compare(0, prefix.size(), prefix) != 0) continue;
        if (name.compare(name.size() - ext.size(), ext.size(), ext) != 0) continue;
        const std::string_view mid(name.data() + prefix.size(),
                                   name.size() - prefix.size() - ext.size());
        if (!is_history_stamp(mid)) continue;
        matches.push_back(entry.path());
    }
    if (matches.size() <= max_keep) return;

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

bool move_to_history(const fs::path& backup,
                     const fs::path& target,
                     const std::string& history_dir,
                     const std::string& stamp,
                     size_t max_keep,
                     std::string& out_path,
                     std::string& err_out) {
    std::error_code ec;
    const fs::path dir(history_dir);
    fs::create_directories(dir, ec);
    if (ec) {
        err_out = "failed to create history directory '" + history_dir + "': " + ec.message();
        return false;
    }
    const std::string archive_name = target.stem().string() + "-" + stamp + target.extension().string();
    const fs::path dest = dir / archive_name;
    fs::rename(backup, dest, ec);
    if (ec) {
        ec.clear();
        fs::copy_file(backup, dest, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            err_out = "failed to archive backup to '" + dest.string() + "': " + ec.message();
            return false;
        }
        std::error_code rm_ec;
        fs::remove(backup, rm_ec);
    }
    out_path = dest.string();
    prune_history_for_asset(dir, target, max_keep);
    return true;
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

    struct Stage {
        fs::path target;
        fs::path temp;
        fs::path backup;
        std::string stamp;
        bool had_existing = false;
        bool temp_written = false;
        bool backed_up = false;
        bool swapped = false;
    };

    std::vector<Stage> stages;
    stages.reserve(items.size());
    std::unordered_set<std::string> seen;
    seen.reserve(items.size());

    for (const auto& item : items) {
        if (item.target_path.empty()) {
            err_out = "target path is empty";
            return false;
        }
        const fs::path target(item.target_path);
        const std::string key = target.lexically_normal().string();
        if (!seen.insert(key).second) {
            err_out = "duplicate target path in atomic batch: " + item.target_path;
            return false;
        }
        Stage st;
        st.target = target;
        st.stamp = make_stamp();
        st.temp = sidecar_path(target, opts.temp_suffix, st.stamp);
        stages.push_back(std::move(st));
    }

    auto cleanup_temps = [&]() {
        for (const auto& st : stages) {
            if (st.temp_written && !st.swapped) {
                std::error_code rm_ec;
                fs::remove(st.temp, rm_ec);
            }
        }
    };
    auto rollback_all = [&]() {
        for (auto it = stages.rbegin(); it != stages.rend(); ++it) {
            std::error_code rb_ec;
            if (it->swapped) {
                if (it->had_existing) {
                    fs::rename(it->target, it->temp, rb_ec);
                    rb_ec.clear();
                    fs::rename(it->backup, it->target, rb_ec);
                    rb_ec.clear();
                    fs::remove(it->temp, rb_ec);
                } else {
                    fs::remove(it->target, rb_ec);
                }
                it->swapped = false;
                it->backed_up = false;
            } else if (it->backed_up) {
                fs::rename(it->backup, it->target, rb_ec);
                it->backed_up = false;
            }
        }
        cleanup_temps();
    };

    // Phase 1: Stage all sidecar temp files.
    for (size_t i = 0; i < items.size(); ++i) {
        auto& st = stages[i];
        std::error_code ec;
        if (st.target.has_parent_path()) {
            fs::create_directories(st.target.parent_path(), ec);
            if (ec) {
                err_out = "failed to create parent directory for '" + items[i].target_path + "': " + ec.message();
                cleanup_temps();
                return false;
            }
        }
        if (!write_temp_file(st.temp, items[i].data, err_out)) {
            cleanup_temps();
            return false;
        }
        st.temp_written = true;
    }

    // Phase 2: Move every existing target to its backup name.
    for (size_t i = 0; i < items.size(); ++i) {
        auto& st = stages[i];
        std::error_code ec;
        st.had_existing = fs::exists(st.target, ec);
        if (!st.had_existing) continue;
        st.backup = sidecar_path(st.target, opts.backup_suffix, st.stamp);
        ec.clear();
        fs::rename(st.target, st.backup, ec);
        if (ec) {
            err_out = "failed to move original to backup '" + st.backup.string() + "': " + ec.message();
            rollback_all();
            return false;
        }
        st.backed_up = true;
    }

    // Phase 3: Swap every temp file into place.
    for (size_t i = 0; i < items.size(); ++i) {
        auto& st = stages[i];
        std::error_code ec;
        fs::rename(st.temp, st.target, ec);
        if (ec) {
            err_out = "failed to swap temp file into '" + items[i].target_path + "': " + ec.message();
            rollback_all();
            return false;
        }
        st.swapped = true;
    }

    // Phase 4: Archive or delete backups only after the full batch succeeded.
    if (results_out) results_out->resize(items.size());
    bool ok = true;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& st = stages[i];
        if (results_out) (*results_out)[i].replaced_existing = st.had_existing;
        if (!st.had_existing) continue;
        if (!opts.history_dir.empty()) {
            std::string archived_path;
            std::string hist_err;
            if (!move_to_history(st.backup, st.target, opts.history_dir, st.stamp,
                                 opts.max_history_per_asset, archived_path, hist_err)) {
                if (ok) err_out = hist_err;
                ok = false;
                continue;
            }
            if (results_out) (*results_out)[i].backup_path = std::move(archived_path);
        } else {
            std::error_code rm_ec;
            fs::remove(st.backup, rm_ec);
        }
    }
    return ok;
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
