#pragma once

#include <vsl/support/file_lock.hpp>
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace workspace_disk {
namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;
using Inputs = std::map<fs::path, Bytes>;

inline bool within(const fs::path& path, const fs::path& root) {
    const auto rel = path.lexically_relative(root);
    return !rel.empty() && !rel.is_absolute() && *rel.begin() != "..";
}

// Test existing ancestors by identity too on case-insensitive filesystems.
inline bool inside_workspace(fs::path path, const fs::path& root) {
    if (within(path, root)) return true;
    for (;;) {
        if (fs::exists(path) && fs::equivalent(path, root)) return true;
        if (path == path.root_path()) return false;
        path = path.parent_path();
    }
}

inline fs::path destination(const fs::path& path) {
    const auto name = path.filename();
    if (name.empty() || name == "." || name == ".." || fs::is_symlink(fs::symlink_status(path)))
        throw std::runtime_error("invalid or symlinked destination: " + path.string());
    return fs::weakly_canonical(fs::absolute(path).parent_path()) / name;
}

inline fs::path document(const fs::path& root, const fs::path& path) {
    const auto dst = destination(path);
    if (!within(dst, root) || (dst.extension() != ".vsl" && dst.extension() != ".vslb") ||
        !fs::is_regular_file(dst) || fs::hard_link_count(dst) != 1)
        throw std::runtime_error("invalid or aliased workspace document: " + path.string());
    return dst;
}

inline std::optional<Bytes> snapshot(const fs::path& path) {
    const auto st = fs::symlink_status(path);
    if (!fs::exists(st)) return std::nullopt;
    if (!fs::is_regular_file(st) || fs::hard_link_count(path) != 1)
        throw std::runtime_error("expected a regular unaliased file: " + path.string());
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + path.string());
    Bytes data(std::istreambuf_iterator<char>(in), {});
    if (in.bad() || data.size() != fs::file_size(path))
        throw std::runtime_error("incomplete read: " + path.string());
    return data;
}

// The marker is published before the first install and removed at commit.
// Individual peer renames are atomic. This protocol covers process exits,
// not filesystem corruption or power loss. No directory is recursively removed.
struct Recovery {
    struct Record {
        fs::path path, stage;
        bool existed;
        std::uint64_t before, after, installed_id;
    };
    // A user may replace a newly created file with identical bytes. Never
    // delete that replacement merely because the contents still match.
    static std::uint64_t identity(const fs::path& path) {
#ifdef _WIN32
        const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (handle != INVALID_HANDLE_VALUE) {
            const bool ok = GetFileInformationByHandle(handle, &info);
            CloseHandle(handle);
            if (ok) return (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        }
#else
        struct stat info{};
        if (::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode)) return info.st_ino;
#endif
        throw std::runtime_error("cannot read file identity: " + path.string());
    }
    static std::uint64_t hash(const Bytes& data) {
        std::uint64_t h = 14695981039346656037ULL;
        for (auto byte : data) h = (h ^ byte) * 1099511628211ULL;
        return h;
    }
    static std::string nonce() {
        std::random_device random;
        return std::to_string(random()) + "-" + std::to_string(random());
    }
    static std::string line(const Record& r) {
        std::ostringstream out;
        out << std::quoted(r.path.string()) << ' ' << std::quoted(r.stage.string()) << ' '
            << r.existed << ' ' << r.before << ' ' << r.after << ' ' << r.installed_id << '\n';
        return out.str();
    }
    static std::string header(const fs::path& root, size_t count) {
        std::ostringstream out;
        out << "VSLTX1\n" << count << '\n' << std::quoted(root.string()) << '\n';
        return out.str();
    }
    static void write(const fs::path& path, const std::string& data) {
        std::ofstream stream(path, std::ios::binary);
        stream << data;
        stream.close();
        if (!stream) throw std::runtime_error("cannot write recovery data: " + path.string());
    }
    static fs::path marker(const fs::path& root) { return root / ".vsl-recovery"; }
    static Bytes publish(const fs::path& root, const std::vector<Record>& records) {
        const auto prefix = header(root, records.size());
        std::string text = prefix;
        for (const auto& r : records) {
            const auto entry = line(r);
            write(r.stage / "receipt", prefix + entry);
            text += entry;
        }
        Bytes raw(text.begin(), text.end());
        const auto temp = root / (".vsl-stage-" + nonce());
        if (!fs::create_directory(temp)) throw std::runtime_error("cannot stage recovery marker");
        try {
            fs::permissions(temp, fs::perms::owner_all);
            write(temp / "pending", text);
            fs::permissions(temp / "pending", fs::perms::owner_read | fs::perms::owner_write);
            if (fs::exists(fs::symlink_status(marker(root)))) throw std::runtime_error("pending workspace recovery");
            fs::rename(temp / "pending", marker(root));
        } catch (...) {
            std::error_code ignored;
            fs::remove(temp / "pending", ignored);
            fs::remove(temp, ignored);
            throw;
        }
        std::error_code ignored;
        fs::remove(temp, ignored);
        return raw;
    }
    static void recover(const fs::path& root, bool dry_run) {
        const auto pending = marker(root);
        const auto raw = snapshot(pending);
        if (!raw) return;
        if (dry_run) throw std::runtime_error("pending workspace recovery, dry run cannot restore files");
        const std::string text(raw->begin(), raw->end());
        std::istringstream in(text);
        std::string magic, owner;
        size_t count;
        if (!(in >> magic >> count >> std::quoted(owner)) || magic != "VSLTX1" || !count ||
            count > raw->size() || owner != root.string())
            throw std::runtime_error("invalid workspace recovery marker: " + pending.string());
        std::vector<Record> records;
        std::set<fs::path> targets, stages;
        const auto prefix = header(root, count);
        std::string canonical = prefix;
        for (size_t i = 0; i < count; ++i) {
            Record r{};
            std::string path, stage;
            if (!(in >> std::quoted(path) >> std::quoted(stage) >> r.existed >> r.before >> r.after >> r.installed_id) ||
                path.find('\0') != std::string::npos || stage.find('\0') != std::string::npos)
                throw std::runtime_error("invalid workspace recovery record");
            r.path = path;
            r.stage = stage;
            const auto name = r.stage.filename().string();
            if (destination(r.path) != r.path || destination(r.stage) != r.stage ||
                r.path.parent_path() != r.stage.parent_path() || !name.starts_with(".vsl-stage-") ||
                name.find_first_not_of("0123456789-", 11) != std::string::npos ||
                !fs::is_directory(r.stage) || !targets.insert(r.path).second || !stages.insert(r.stage).second ||
                r.path == pending || r.path == root / ".vsl-workspace.lock")
                throw std::runtime_error("unsafe workspace recovery path: " + path);
            const auto entry = line(r);
            const auto receipt = prefix + entry;
            if (snapshot(r.stage / "receipt") != Bytes(receipt.begin(), receipt.end()))
                throw std::runtime_error("missing or changed recovery receipt: " + stage);
            canonical += entry;
            records.push_back(std::move(r));
        }
        if (canonical != text) throw std::runtime_error("malformed workspace recovery marker");
        // An unconsumed 'new' proves the target was never installed. If a
        // previous recovery consumed 'old', the restored target is already final.
        auto needs_restore = [](const Record& r) {
            const auto old = snapshot(r.stage / "old"), next = snapshot(r.stage / "new");
            if ((old && (!r.existed || hash(*old) != r.before)) ||
                (next && (hash(*next) != r.after || identity(r.stage / "new") != r.installed_id)))
                throw std::runtime_error("modified recovery data: " + r.stage.string());
            if (next) return false;
            const auto current = snapshot(r.path);
            if (r.existed ? current && hash(*current) == r.before : !current) return false;
            if (!current || hash(*current) != r.after || identity(r.path) != r.installed_id || (r.existed && !old))
                throw std::runtime_error("workspace recovery conflict, retained staging data: " + r.path.string());
            return true;
        };
        for (const auto& r : records) needs_restore(r);
        for (auto it = records.rbegin(); it != records.rend(); ++it) {
            if (!needs_restore(*it)) continue;
            if (it->existed) fs::rename(it->stage / "old", it->path);
            else fs::remove(it->path);
        }
        if (snapshot(pending) != raw || !fs::remove(pending)) throw std::runtime_error("recovery marker changed");
        for (const auto& r : records) {
            std::error_code ignored;
            for (const auto& p : {r.stage / "old", r.stage / "new", r.stage / "receipt", r.stage})
                fs::remove(p, ignored);
        }
    }
};

struct WorkspaceGuard {
    fs::path root;
    vsl::support::FileLock lock;
    explicit WorkspaceGuard(const fs::path& dir, bool dry_run = false)
        : root(fs::canonical(dir)), lock(root / ".vsl-workspace.lock") {
        Recovery::recover(root, dry_run);
    }
};

class Transaction {
    struct File {
        fs::path path;
        Bytes data;
        std::optional<Bytes> before;
        fs::path stage;
    };
    std::vector<File> files_;
    std::vector<fs::path> created_;
    std::set<fs::path> targets_;
    const Inputs& inputs_;
    const fs::path root_;

    void make_parent(const fs::path& dir) {
        if (fs::is_directory(dir)) return;
        if (dir.empty() || dir == dir.parent_path() || fs::exists(dir))
            throw std::runtime_error("invalid output directory: " + dir.string());
        make_parent(dir.parent_path());
        if (fs::create_directory(dir)) created_.push_back(dir);
    }
    static void check(const File& file) {
        if (destination(file.path) != file.path || snapshot(file.path) != file.before)
            throw std::runtime_error("file changed before commit: " + file.path.string());
    }
    void stage(File& file) {
        const auto parent = file.path.parent_path();
        make_parent(parent);
        check(file);
        const auto tmp = parent / (".vsl-stage-" + Recovery::nonce());
        if (!fs::create_directory(tmp)) throw std::runtime_error("stage already exists: " + tmp.string());
        file.stage = tmp;
        fs::permissions(tmp, fs::perms::owner_all);
        const auto output = tmp / "new";
        std::ofstream out(output, std::ios::binary);
        out.write(reinterpret_cast<const char*>(file.data.data()), static_cast<std::streamsize>(file.data.size()));
        out.close();
        if (!out) throw std::runtime_error("cannot stage " + file.path.string());
        if (file.before) {
            fs::permissions(output, fs::status(file.path).permissions());
            fs::copy_file(file.path, tmp / "old");
            if (snapshot(tmp / "old") != file.before)
                throw std::runtime_error("file changed while staging: " + file.path.string());
        } else {
            // New backups and journals can contain private workspace data.
            fs::permissions(output, fs::perms::owner_read | fs::perms::owner_write);
        }
    }
    void cleanup(bool rollback) {
        for (auto it = files_.rbegin(); it != files_.rend(); ++it) {
            auto& f = *it;
            if (f.stage.empty()) continue;
            std::error_code ec;
            for (const auto& p : {f.stage / "new", f.stage / "old", f.stage / "receipt", f.stage}) {
                fs::remove(p, ec);
                if (ec) std::cerr << "warning: cannot clean up " << p << ": " << ec.message() << '\n';
            }
        }
        if (rollback) {
            std::error_code ec;
            for (auto it = created_.rbegin(); it != created_.rend(); ++it) fs::remove(*it, ec);
        }
    }
public:
    Transaction(const Inputs& inputs, const fs::path& root) : inputs_(inputs), root_(root) {}
    void add(const fs::path& path, Bytes data, bool source = false) {
        const auto dst = destination(path);
        if (dst == Recovery::marker(root_) || dst == root_ / ".vsl-workspace.lock" ||
            (fs::exists(dst) && fs::equivalent(dst, root_ / ".vsl-workspace.lock")))
            throw std::runtime_error("reserved workspace path: " + dst.string());
        const auto it = inputs_.find(dst);
        if ((it != inputs_.end()) != source || !targets_.insert(dst).second)
            throw std::runtime_error("conflicting transaction path: " + dst.string());
        files_.push_back({dst, std::move(data), source ? std::optional<Bytes>(it->second) : snapshot(dst), {}});
    }
    void add_journal(const fs::path& path, Bytes data) {
        const auto dst = destination(path);
        if (fs::exists(dst)) {
            for (const auto& [input, bytes] : inputs_)
                if (fs::equivalent(input, dst)) throw std::runtime_error("journal aliases an input: " + dst.string());
            for (const auto& target : targets_)
                if (fs::exists(target) && fs::equivalent(target, dst))
                    throw std::runtime_error("journal aliases an output: " + dst.string());
        }
        add(dst, std::move(data));
    }
    // Tests can interrupt any install without exposing fault switches in the CLI.
    template<class BeforeInstall> void commit(BeforeInstall before_install) {
        if (files_.empty()) return;
        Bytes published;
        try {
            for (auto& f : files_) stage(f);
            for (const auto& [path, bytes] : inputs_) {
                if (destination(path) != path || snapshot(path) != bytes)
                    throw std::runtime_error("input changed before commit: " + path.string());
            }
            std::vector<Recovery::Record> records;
            for (const auto& f : files_)
                records.push_back({f.path, f.stage, bool(f.before), f.before ? Recovery::hash(*f.before) : 0,
                                   Recovery::hash(f.data), Recovery::identity(f.stage / "new")});
            published = Recovery::publish(root_, records);
            for (auto& f : files_) {
                before_install(f.path);
                check(f);
                fs::rename(f.stage / "new", f.path);
            }
            if (snapshot(Recovery::marker(root_)) != published || !fs::remove(Recovery::marker(root_)))
                throw std::runtime_error("recovery marker changed");
        } catch (...) {
            if (!published.empty()) {
                if (snapshot(Recovery::marker(root_)) != published)
                    throw std::runtime_error("recovery marker changed, retained staging data");
                Recovery::recover(root_, false);
                for (auto& f : files_) f.stage.clear();
            }
            cleanup(true);
            throw;
        }
        cleanup(false);
    }
    void commit() { commit([](const fs::path&) {}); }
};
}  // namespace workspace_disk
