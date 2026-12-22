#pragma once
namespace vsl::blob {
inline std::uint64_t hash(Bytes data, std::uint64_t initial) noexcept {
    for (auto b : data) initial = (initial ^ b) * 1099511628211ULL;
    return initial;
}
inline Bytes bytes(std::string_view text) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}
inline ByteView::ByteView(std::shared_ptr<const void> owner, Bytes data)
    : owner_(std::move(owner)), data_(data) {
    if (!data.empty() && !owner_.use_count()) throw std::invalid_argument("missing view owner");
}
inline std::string_view ByteView::text() const noexcept {
    if (data_.empty()) return {};
    return {reinterpret_cast<const char*>(data_.data()), size()};
}
inline ByteView ByteView::slice(std::size_t offset, std::size_t count) const {
    if (offset > size() || count > size() - offset) throw std::out_of_range("view slice");
    return {owner_, data_.subspan(offset, count)};
}
namespace detail {
inline void check(std::uint64_t size, std::uint64_t offset, std::uint64_t count) {
    if (offset > size || count > size - offset) throw std::out_of_range("blob range");
}
struct Memory final : Source {
    std::shared_ptr<const std::string> value;
    explicit Memory(std::string data) : value(std::make_shared<const std::string>(std::move(data))) {}
    void read_at(std::uint64_t pos, std::span<std::uint8_t> out) const override {
        std::copy_n(bytes(*value).data() + pos, out.size(), out.data());
    }
    std::optional<ByteView> try_view(std::uint64_t pos, std::size_t count) const override {
        return ByteView(value, bytes(*value).subspan(static_cast<std::size_t>(pos), count));
    }
};
struct Joined final : Source {
    struct Branch {
        std::shared_ptr<const Source> source;
        std::uint64_t length;
        int height = 0;
        const Joined& node() const { return static_cast<const Joined&>(*source); }
    };
    Branch left, right;
    Joined(Branch a, Branch b) : left(std::move(a)), right(std::move(b)) {}
    static Branch pair(const Branch& a, const Branch& b) {
        return {std::make_shared<Joined>(a,b),a.length+b.length,1+std::max(a.height,b.height)};
    }
    // Persistent AVL join keeps both the read path and destruction stack bounded.
    static Branch join(const Branch& a, const Branch& b) {
        if (a.height > b.height + 1) {
            const auto& x = a.node();
            auto y = join(x.right,b);
            if (y.height <= x.left.height + 1) return pair(x.left,y);
            if (y.node().left.height > y.node().right.height) {
                const auto& pivot = y.node().left.node();
                return pair(pair(x.left,pivot.left),pair(pivot.right,y.node().right));
            }
            return pair(pair(x.left,y.node().left),y.node().right);
        }
        if (b.height > a.height + 1) {
            const auto& y = b.node();
            auto x = join(a,y.left);
            if (x.height <= y.right.height + 1) return pair(x,y.right);
            if (x.node().right.height > x.node().left.height) {
                const auto& pivot = x.node().right.node();
                return pair(pair(x.node().left,pivot.left),pair(pivot.right,y.right));
            }
            return pair(x.node().left,pair(x.node().right,y.right));
        }
        return pair(a,b);
    }
    void read_at(std::uint64_t pos, std::span<std::uint8_t> out) const override {
        if (pos < left.length) {
            auto n = static_cast<std::size_t>(std::min<std::uint64_t>(out.size(),left.length-pos));
            left.source->read_at(pos,out.first(n));
            out = out.subspan(n);
            pos += n;
        }
        if (!out.empty()) right.source->read_at(pos-left.length,out);
    }
    std::optional<ByteView> try_view(std::uint64_t pos, std::size_t count) const override {
        if (pos >= left.length) return right.source->try_view(pos-left.length,count);
        if (count > left.length-pos) return {};
        return left.source->try_view(pos,count);
    }
};
struct MemoryWriter final : Writer {
    std::string data;
    std::uint64_t limit;
    bool done = false;
    explicit MemoryWriter(std::uint64_t n) : limit(n) {}
    void append(Bytes input) override {
        if (done) throw std::logic_error("writer closed");
        if (input.size() > limit - data.size()) throw std::length_error("blob limit");
        if (!input.empty()) data.append(reinterpret_cast<const char*>(input.data()), input.size());
    }
    std::uint64_t size() const noexcept override { return done ? limit : data.size(); }
    Reader finish() override {
        if (done) throw std::logic_error("writer closed");
        done = true;
        limit = data.size();
        return Reader::memory(std::move(data));
    }
};
}
inline Reader::Reader(BlobRef ref, std::shared_ptr<const Source> source)
    : ref_(ref), source_(std::move(source)) {
    if (!source_) throw std::invalid_argument("missing blob source");
}
inline void Reader::check_prefix() const {
    if (size() && !source_) throw std::logic_error("missing source");
    if (nesting_ >= 64) throw std::length_error("too many nested text snapshots");
}
inline Reader::Reader(BlobRef ref, std::shared_ptr<const Source> source, const Reader& prefix)
    : Reader(ref,std::move(source)) {
    prefix.check_prefix();
    nesting_ = prefix.nesting_ + 1;
}
inline Reader Reader::memory(std::string data) {
    BlobRef ref{0, 0, data.size(), hash(bytes(data))};
    return {ref, std::make_shared<detail::Memory>(std::move(data))};
}
inline Reader Reader::concat(std::vector<Reader> parts) {
    using Tree = detail::Joined;
    Tree::Branch root{};
    unsigned nesting = 0;
    BlobRef ref;
    for (auto& part : parts) {
        if (!part.size()) continue;
        if (!part.source_) throw std::logic_error("missing source");
        if (part.size() > UINT64_MAX - ref.size) throw std::length_error("blob overflow");
        if (!ref.size) ref.hash = part.ref().hash;
        else part.chunks(0, part.size(), 65536, [&](ByteView v) { ref.hash = hash(v.bytes(), ref.hash); });
        ref.size += part.size();
        Tree::Branch next{part.source_,part.size(),part.height_};
        nesting = std::max(nesting,part.nesting_);
        root = root.source ? Tree::join(root,next) : next;
    }
    if (!root.source) return {};
    Reader result(ref,std::move(root.source));
    result.height_ = root.height;
    result.nesting_ = nesting;
    return result;
}
inline std::optional<ByteView> Reader::try_view(std::uint64_t pos, std::size_t count) const {
    detail::check(size(), pos, count);
    if (!count) return ByteView{};
    if (!source_) throw std::logic_error("missing source");
    auto result = source_->try_view(pos, count);
    if (result && result->size() != count) throw std::runtime_error("invalid view size");
    return result;
}
inline void Reader::read_at(std::uint64_t pos, std::span<std::uint8_t> out) const {
    detail::check(size(), pos, out.size());
    if (out.empty()) return;
    if (!source_) throw std::logic_error("missing source");
    source_->read_at(pos, out);
}
inline std::string Reader::read(std::uint64_t pos, std::size_t count) const {
    detail::check(size(), pos, count);
    std::string data(count, '\0');
    read_at(pos, {reinterpret_cast<std::uint8_t*>(data.data()), count});
    return data;
}
inline std::string Reader::materialize() const {
    if (size() > SIZE_MAX) throw std::length_error("blob too large");
    return read(0, static_cast<std::size_t>(size()));
}
inline void Reader::chunks(std::uint64_t pos, std::uint64_t count, std::size_t block,
                           const std::function<void(ByteView)>& visit) const {
    detail::check(size(), pos, count);
    if (!block || !visit) throw std::invalid_argument("invalid chunk visitor");
    auto snapshot = *this;
    while (count) {
        auto n = static_cast<std::size_t>(std::min<std::uint64_t>(block, count));
        if (auto v = snapshot.try_view(pos, n)) visit(std::move(*v));
        else {
            auto buffer = std::make_shared<std::vector<std::uint8_t>>(n);
            snapshot.read_at(pos, *buffer);
            visit(ByteView(buffer, *buffer));
        }
        pos += n;
        count -= n;
    }
}
inline bool Reader::verify(std::size_t block) const {
    auto digest = seed;
    chunks(0, size(), block, [&](ByteView v) { digest = hash(v.bytes(), digest); });
    return digest == ref_.hash;
}
inline std::unique_ptr<Writer> memory_writer(std::uint64_t limit) {
    return std::make_unique<detail::MemoryWriter>(limit);
}
}
