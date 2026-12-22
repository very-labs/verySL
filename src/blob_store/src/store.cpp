#include <vsl/blob/store.hpp>
#include <vsl/runtime/mapping.hpp>
#include "file.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace vsl::blob {
namespace {
namespace fs = std::filesystem;
using disk::File;
using disk::Mode;
using disk::Offset;
using disk::Path;
using Output = std::span<std::uint8_t>;
constexpr Offset block = 65536;
constexpr Offset magic = 0x0131425356; // VSB1, layout version 1
constexpr Offset footer_size = 56;
constexpr Offset max_id = INT64_MAX;

Offset checksums(Offset size) { return (size / block + (size % block != 0)) * 8; }
Offset length(Offset size) {
    const auto extra = checksums(size) + footer_size;
    if (size > max_id - extra) throw std::length_error("segment too large");
    return size + extra;
}
void put(Output out, Offset n) {
    for (unsigned i = 0; i < 8; ++i) out[i] = static_cast<std::uint8_t>(n >> (i * 8));
}
Offset get(Bytes in) {
    Offset n = 0;
    for (unsigned i = 0; i < 8; ++i) n |= Offset{in[i]} << (i * 8);
    return n;
}
auto footer(BlobRef ref) {
    std::array<std::uint8_t, footer_size> data{};
    Output s(data);
    put(s, magic);
    put(s.subspan(8), ref.id);
    put(s.subspan(16), ref.revision);
    put(s.subspan(24), ref.size);
    put(s.subspan(32), ref.hash);
    put(s.subspan(40), block);
    put(s.subspan(48), hash(s.first(48)));
    return data;
}
BlobRef inspect(const File& file, Offset id) {
    const auto n = file.length();
    if (n < footer_size) throw std::runtime_error("missing segment footer");
    std::array<std::uint8_t, footer_size> data{};
    file.read(n - footer_size, data);
    const Bytes s(data);
    const BlobRef ref{id, 1, get(s.subspan(24)), get(s.subspan(32))};
    if (footer(ref) != data || length(ref.size) != n || (!ref.size && ref.hash != seed))
        throw std::runtime_error("invalid segment footer");
    return ref;
}
Path name(const Path& root, Offset id, const char* suffix) {
    if (!id || id > max_id) throw std::invalid_argument("invalid segment id");
    return root / (std::to_string(id) + suffix);
}
void check(BlobRef ref, const StoreOptions& options) {
    if (ref.revision != 1) throw std::invalid_argument("invalid segment revision");
    if (ref.size > options.max_bytes) throw std::length_error("segment budget exceeded");
    length(ref.size);
}

class Segment final : public Source {
public:
    Segment(const Path& path, BlobRef ref, const StoreOptions& options) : ref_(ref), stats_(options.stats) {
        file_ = std::make_unique<File>(path, Mode::Read);
        if (inspect(*file_, ref.id) != ref) throw std::runtime_error("wrong segment reference");
        if (options.mmap && ref.size <= options.max_mapping_bytes) {
            try { map_ = std::make_shared<runtime::Mapping>(path); }
            catch (const fs::filesystem_error&) { return; }
            const auto expected = footer(ref);
            if (map_->bytes().size() != length(ref.size) ||
                !std::equal(expected.begin(), expected.end(), map_->bytes().last(footer_size).begin()))
                throw std::runtime_error("changed segment");
            file_.reset();
        }
    }
    void read_at(Offset offset, Output out) const override { visit(offset, out.size(), out); }
    std::optional<ByteView> try_view(Offset offset, std::size_t count) const override {
        if (!map_) return {};
        visit(offset, count, {});
        return ByteView(map_, map_->bytes().subspan(static_cast<std::size_t>(offset), count));
    }
private:
    void visit(Offset offset, std::size_t count, Output out) const {
        if (offset > ref_.size || count > ref_.size - offset) throw std::out_of_range("segment range");
        if (!count) return;
        std::lock_guard lock(mutex_);
        const auto end = offset + count;
        while (offset < end) {
            const auto base = offset - offset % block;
            const auto n = static_cast<std::size_t>(std::min(block, ref_.size - base));
            const auto index = ref_.size + (base / block) * 8;
            Bytes data;
            if (map_) data = map_->bytes().subspan(static_cast<std::size_t>(base), n);
            if (last_ != base) {
                Offset expected;
                if (map_) expected = get(map_->bytes().subspan(static_cast<std::size_t>(index), 8));
                else {
                    last_.reset();
                    buffer_.resize(n);
                    file_->read(base, buffer_);
                    std::array<std::uint8_t, 8> sum{};
                    file_->read(index, sum);
                    expected = get(sum);
                    data = buffer_;
                }
                if (hash(data) != expected) throw std::runtime_error("corrupt segment block");
                if (stats_) { stats_->checked_bytes += n; ++stats_->blocks; }
                last_ = base;
            }
            if (!map_) data = buffer_;
            const auto amount = static_cast<std::size_t>(std::min(end, base + n) - offset);
            if (!out.empty()) {
                std::copy_n(data.data() + (offset - base), amount, out.data());
                out = out.subspan(amount);
            }
            offset += amount;
        }
    }
    BlobRef ref_;
    std::shared_ptr<BlockStats> stats_;
    std::unique_ptr<File> file_;
    std::shared_ptr<const runtime::Mapping> map_;
    mutable std::mutex mutex_;
    mutable std::optional<Offset> last_;
    mutable std::vector<std::uint8_t> buffer_;
};

class LazySegment final : public Source {
public:
    LazySegment(Path path, BlobRef ref, const StoreOptions& options)
        : path_(std::move(path)), ref_(ref), mapped_(options.mmap && ref.size <= options.max_mapping_bytes),
          stats_(options.stats) {
        if (inspect(File(path_, Mode::Read), ref.id) != ref) throw std::runtime_error("wrong segment reference");
    }
    void read_at(Offset offset, Output out) const override {
        Segment(path_, ref_, {.mmap = false,.stats = stats_}).read_at(offset, out);
    }
    std::optional<ByteView> try_view(Offset offset, std::size_t count) const override {
        if (!mapped_) return {};
        return Segment(path_, ref_, {.max_mapping_bytes = ref_.size,.stats = stats_}).try_view(offset, count);
    }
private:
    Path path_;
    BlobRef ref_;
    bool mapped_;
    std::shared_ptr<BlockStats> stats_;
};

class Pending final : public StagedWriter {
public:
    Pending(Path root, StoreOptions options, std::optional<BlobRef> prefix = {})
        : root_(std::move(root)), options_(std::move(options)) {
        if (prefix) {
            check(*prefix, options_);
            ref_.id = prefix->id;
        } else {
            std::random_device rng;
            ref_.id = std::uniform_int_distribution<Offset>(1, max_id)(rng);
        }
        path_ = name(root_, ref_.id, ".part");
        final_ = name(root_, ref_.id, ".vsb");
        scratch_ = name(root_, ref_.id, ".sums");
        ref_.revision = 1;
        if (fs::exists(final_) || fs::exists(name(root_, ref_.id, ".retired")))
            throw std::runtime_error("segment already committed");
        file_ = std::make_unique<File>(path_, prefix ? Mode::Resume : Mode::Create);
        if (prefix) {
            if (file_->length() < prefix->size) throw std::runtime_error("missing staged prefix");
            keep_ = true;
            fs::remove(scratch_);
            try {
                std::vector<std::uint8_t> buffer(block);
                while (ref_.size < prefix->size) {
                    auto slice = Output(buffer).first(static_cast<std::size_t>(std::min(block, prefix->size - ref_.size)));
                    file_->read(ref_.size, slice);
                    account(slice);
                }
                if (ref_ != *prefix) throw std::runtime_error("staged prefix mismatch");
                file_->truncate(ref_.size);
            } catch (...) {
                sums_.reset();
                std::error_code ec;
                fs::remove(scratch_, ec);
                throw;
            }
        }
    }
    ~Pending() override {
        if (!file_) return;
        std::error_code ec;
        sums_.reset();
        fs::remove(scratch_, ec);
        if (!keep_) fs::remove(path_, ec);
    }
    Offset size() const noexcept override { return ref_.size; }
    std::optional<Offset> prefix_hash() const override { active(); return ref_.hash; }
    void append(Bytes in) override {
        active();
        if (in.size() > options_.max_bytes - ref_.size) throw std::length_error("segment budget exceeded");
        length(ref_.size + in.size());
        failed_ = true;
        file_->write(ref_.size, in);
        account(in);
        failed_ = false;
    }
    BlobRef checkpoint() override {
        active();
        file_->sync();
        disk::sync_directory(root_);
        keep_ = true;
        return ref_;
    }
    Reader finish() override {
        active();
        failed_ = true;
        if (ref_.size % block) save_sum();
        if (sums_) {
            std::vector<std::uint8_t> buffer(block);
            for (Offset pos = 0; pos < spilled_; pos += block) {
                sums_->read(pos, buffer);
                file_->write(ref_.size + pos, buffer);
            }
            sums_.reset();
            fs::remove(scratch_);
        }
        file_->write(ref_.size + spilled_, pending_);
        file_->write(ref_.size + checksums(ref_.size), footer(ref_));
        notify(StoreEvent::BeforeSync);
        file_->sync();
        notify(StoreEvent::BeforePublish);
        disk::publish(path_, final_);
        file_.reset();
        notify(StoreEvent::AfterPublish);
        return Reader(ref_, std::make_shared<Segment>(final_, ref_, options_));
    }
private:
    void notify(StoreEvent event) { if (options_.hook) options_.hook(event, ref_); }
    void active() const { if (failed_ || !file_) throw std::logic_error("inactive segment writer"); }
    void save_sum() {
        if (pending_.size() == block) {
            if (!sums_) sums_ = std::make_unique<File>(scratch_, Mode::Create);
            sums_->write(spilled_, pending_);
            spilled_ += block;
            pending_.clear();
        }
        pending_.resize(pending_.size() + 8);
        put(Output(pending_).last(8), partial_);
        partial_ = seed;
    }
    void account(Bytes bytes) {
        ref_.hash = hash(bytes, ref_.hash);
        while (!bytes.empty()) {
            auto n = static_cast<std::size_t>(std::min<Offset>(bytes.size(), block - ref_.size % block));
            partial_ = hash(bytes.first(n), partial_);
            ref_.size += n;
            if (ref_.size % block == 0) save_sum();
            bytes = bytes.subspan(n);
        }
    }
    Path root_, path_, final_, scratch_;
    StoreOptions options_;
    BlobRef ref_;
    std::unique_ptr<File> file_, sums_;
    std::vector<std::uint8_t> pending_;
    Offset partial_ = seed, spilled_ = 0;
    bool keep_ = false, failed_ = false;
};
}

Store::Store(Path root, StoreOptions options) : options_(std::move(options)) {
    if (root.empty()) throw std::invalid_argument("missing segment directory");
    root_ = fs::weakly_canonical(fs::absolute(root));
    while (root_.filename().empty() && root_.has_relative_path()) root_ = root_.parent_path();
    std::vector<Path> missing;
    for (auto path = root_; !fs::exists(path); path = path.parent_path()) {
        if (path == path.root_path()) throw std::runtime_error("missing filesystem root");
        missing.push_back(path);
    }
    if (!missing.empty()) fs::create_directories(root_);
    for (const auto& path : missing) disk::sync_directory(path.parent_path());
    if (!fs::is_directory(root_)) throw std::invalid_argument("expected segment directory");
}
std::unique_ptr<Writer> Store::begin() const { return stage(); }
std::unique_ptr<StagedWriter> Store::stage() const { return std::make_unique<Pending>(root_, options_); }
std::unique_ptr<StagedWriter> Store::resume(BlobRef prefix) const {
    return std::make_unique<Pending>(root_, options_, prefix);
}
bool Store::discard(Offset id) const {
    const auto path = name(root_, id, ".part");
    if (!fs::exists(path)) return false;
    File guard(path, Mode::Resume);
    fs::remove(name(root_, id, ".sums"));
    fs::remove(path);
    disk::sync_directory(root_);
    return true;
}
BlobRef Store::describe(Offset id) const {
    auto ref = inspect(File(name(root_,id,".vsb"),Mode::Read),id);
    check(ref,options_);
    return ref;
}
Reader Store::open(BlobRef ref) const {
    check(ref, options_);
    return Reader(ref, std::make_shared<Segment>(name(root_, ref.id, ".vsb"), ref, options_));
}
Reader Store::open_lazy(BlobRef ref) const {
    check(ref, options_);
    return Reader(ref, std::make_shared<LazySegment>(name(root_, ref.id, ".vsb"), ref, options_));
}
namespace {
template<class Fn> void entries(const Path& root, const char* suffix, Fn visit) {
    for (const auto& entry : fs::directory_iterator(root)) {
        if (entry.path().extension() != suffix) continue;
        const auto stem = entry.path().stem().string();
        Offset id{};
        const auto parsed = std::from_chars(stem.data(), stem.data() + stem.size(), id);
        if (parsed.ec != std::errc{} || !id || id > max_id || std::to_string(id) != stem) continue;
        visit(entry.path(), id);
    }
}
}
std::vector<Offset> Store::pending() const {
    std::vector<Offset> result;
    entries(root_, ".part", [&](const Path&, Offset id) { result.push_back(id); });
    return result;
}
std::vector<BlobRef> Store::list() const {
    std::vector<BlobRef> result;
    entries(root_, ".vsb", [&](const Path& path, Offset id) {
        result.push_back(inspect(File(path, Mode::Read), id));
    });
    return result;
}
bool Store::erase(BlobRef ref) const {
    const auto path = name(root_, ref.id, ".vsb");
    if (!fs::exists(path)) return false;
    if (inspect(File(path, Mode::Read), ref.id) != ref) throw std::runtime_error("wrong segment reference");
    const auto retired = name(root_, ref.id, ".retired");
    disk::publish(path, retired);
    // Windows can defer deletion until every mapped view has been released.
    std::error_code ec;
    fs::remove(retired, ec);
    return true;
}
std::size_t Store::collect_retired() const {
    std::size_t count = 0;
    entries(root_, ".retired", [&](const Path& path, Offset) {
        std::error_code ec;
        if (fs::remove(path, ec)) ++count;
    });
    if (count) disk::sync_directory(root_);
    return count;
}
}
