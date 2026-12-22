#include "internal.hpp"

#include <algorithm>
#include <initializer_list>
#include <unordered_set>
#include <utility>

namespace vsl::window {
using detail::require;
namespace {
constexpr Number magic = 0x31575356; // VSW1
constexpr Number reference_magic = 0x32575356; // VSW2
constexpr Number chunk_magic = 0x31545756; // VWT1
using detail::fixed_size;
using detail::row_size;
void write_number(Packet& out, Number x, unsigned n = 8) {
    for (unsigned i = 0; i < n; ++i) out.push_back(static_cast<std::uint8_t>(x >> (8 * i)));
}
Number checksum(std::span<const std::uint8_t> bytes) {
    Number result = 14695981039346656037ULL;
    for (auto byte : bytes) result = (result ^ byte) * 1099511628211ULL;
    return result;
}
struct Reader {
    std::span<const std::uint8_t> bytes;
    Number get(unsigned n = 8) {
        require(n <= bytes.size());
        Number value = 0;
        for (unsigned i = 0; i < n; ++i) value |= Number(bytes[i]) << (i * 8);
        bytes = bytes.subspan(n);
        return value;
    }
};
std::size_t length(Reader& reader) {
    auto tag = reader.get(4);
    require(tag == magic || tag == reference_magic);
    auto n = reader.get(4);
    require(n >= fixed_size && n <= max_packet_bytes);
    return static_cast<std::size_t>(n);
}
} // namespace

void detail::validate(const Page& p) {
    require(p.kind <= Kind::Invalidate && p.identity.collection && p.identity.epoch);
    require((p.revision == 0) == (p.tail == 0));
    require(p.revision || !p.source);
    auto [first, last] = p.coverage;
    require(first <= last && last <= p.tail && (first || !last));
    if (p.kind != Kind::Snapshot) {
        require(first && first == last && p.records.size() == (p.kind == Kind::Invalidate ? 0u : 1u));
        if (p.kind == Kind::Append) require(last == p.tail);
    }
    if (p.kind != Kind::AppendText) require(!p.offset);
    Number previous = 0;
    std::unordered_set<Number> ids;
    for (const auto& r : p.records) {
        require(r.id && r.order >= first && r.order <= last && r.order > previous);
        require(r.revision && r.revision <= p.revision);
        if (p.kind != Kind::Snapshot) require(r.revision == p.revision);
        if (p.records.size() > 1) require(ids.insert(r.id).second);
        if (r.reference) {
            const auto& ref = *r.reference;
            require(p.kind == Kind::Snapshot || p.kind == Kind::Append || p.kind == Kind::Revise);
            require(r.text.empty() && ref.identity == p.identity && ref.id == r.id &&
                    ref.revision == r.revision && ref.bytes);
        }
        if (p.kind == Kind::Erase) require(r.text.empty());
        if (p.kind == Kind::AppendText) require(!r.text.empty() && r.text.size() <= UINT64_MAX - p.offset);
        previous = r.order;
    }
}
SharedPacket encode(const Page& p) {
    if (p.records.size() > max_packet_items) throw std::length_error("window item limit");
    std::size_t size = fixed_size + p.records.size() * row_size;
    bool references = false;
    for (const auto& r : p.records) {
        references |= r.reference.has_value();
        auto bytes = r.reference ? 16 : r.text.size();
        if (bytes > max_packet_bytes - size) throw std::length_error("window byte limit");
        size += bytes;
    }
    detail::validate(p);
    auto out = std::make_shared<Packet>();
    out->reserve(size);
    auto put = [&](Number x, unsigned n = 8) { write_number(*out, x, n); };
    put(references ? reference_magic : magic, 4);
    put(size, 4);
    put(static_cast<Number>(p.kind), 1);
    put(p.identity.collection); put(p.identity.epoch); put(p.identity.ordering);
    put(p.identity.scope); put(p.identity.baseline);
    put(p.revision); put(p.source); put(p.tail);
    put(p.coverage.first); put(p.coverage.last); put(p.offset);
    put(p.records.size(), 4);
    for (const auto& r : p.records) {
        put(r.id); put(r.order); put(r.revision);
        if (r.reference) {
            put(UINT32_MAX, 4); put(r.reference->bytes); put(r.reference->hash);
        } else {
            put(r.text.size(), 4);
            out->insert(out->end(), r.text.begin(), r.text.end());
        }
    }
    put(checksum(*out));
    return out;
}
Number digest(const Page& page) {
    auto packet = encode(page);
    return Reader{std::span<const std::uint8_t>(*packet).last(8)}.get();
}
Page decode(std::span<const std::uint8_t> bytes) {
    require(bytes.size() >= fixed_size && bytes.size() <= max_packet_bytes);
    Reader r{bytes.first(bytes.size() - 8)};
    const bool references = Reader{bytes}.get(4) == reference_magic;
    require(length(r) == bytes.size());
    require(checksum(bytes.first(bytes.size() - 8)) == Reader{bytes.last(8)}.get());
    Page p;
    p.kind = static_cast<Kind>(r.get(1));
    p.identity = {r.get(), r.get(), r.get(), r.get(), r.get()};
    p.revision = r.get(); p.source = r.get(); p.tail = r.get();
    p.coverage = {r.get(), r.get()}; p.offset = r.get();
    auto n = r.get(4);
    require(n <= max_packet_items && n <= r.bytes.size() / row_size);
    p.records.reserve(static_cast<std::size_t>(n));
    for (Number i = 0; i < n; ++i) {
        Record row{r.get(), r.get(), r.get(), {}};
        auto size = static_cast<std::size_t>(r.get(4));
        if (references && size == UINT32_MAX) {
            row.reference = TextReference{p.identity, row.id, row.revision, r.get(), r.get()};
        } else {
            require(size <= r.bytes.size());
            row.text.assign(reinterpret_cast<const char*>(r.bytes.data()), size);
            r.bytes = r.bytes.subspan(size);
        }
        p.records.push_back(std::move(row));
    }
    require(r.bytes.empty() && (!references || std::any_of(p.records.begin(), p.records.end(),
        [](const Record& row) { return row.reference.has_value(); })));
    detail::validate(p);
    return p;
}
std::optional<Page> Decoder::feed(std::span<const std::uint8_t>& input) {
    auto take = [&](std::size_t target) {
        auto n = std::min(input.size(), target - buffer_.size());
        if (n) buffer_.insert(buffer_.end(), input.begin(), input.begin() + n);
        input = input.subspan(n);
    };
    try {
        if (buffer_.size() < 8) take(8);
        if (buffer_.size() < 8) return {};
        Reader r{buffer_};
        auto n = length(r);
        take(n);
        if (buffer_.size() != n) return {};
        auto page = decode(buffer_);
        reset();
        return page;
    } catch (...) { reset(); throw; }
}
SharedPacket Timeline::read_chunk(const TextReference& ref, Number offset, std::size_t count) const {
    auto status = detail::compare(head_.identity, ref.identity);
    if (status != Status::Applied) throw CursorError(status);
    auto row = find(ref.id);
    if (!row || row->revision > ref.revision) throw CursorError(Status::Stale);
    if (row->reference != ref) throw CursorError(Status::Conflict);
    require(count && count <= max_packet_bytes - TextReader::overhead && offset < ref.bytes);
    count = static_cast<std::size_t>(std::min<Number>(count, ref.bytes - offset));
    auto out = std::make_shared<Packet>();
    out->reserve(TextReader::overhead + count);
    write_number(*out, chunk_magic, 4);
    write_number(*out, TextReader::overhead + count, 4);
    const auto& id = ref.identity;
    for (auto value : {id.collection, id.epoch, id.ordering, id.scope, id.baseline,
                       ref.id, ref.revision, ref.bytes, ref.hash, offset}) write_number(*out, value);
    out->resize(out->size() + count);
    text_reader(ref.id).read_at(offset, std::span(*out).last(count));
    write_number(*out, checksum(*out));
    return out;
}
TextReader::TextReader(TextReference ref) : reference_(ref) {
    require(ref.identity.collection && ref.identity.epoch && ref.id && ref.revision &&
            ref.bytes && ref.bytes <= text_.max_size());
}
TextReader::TextReader(TextReference ref, blob::Writer& writer) : reference_(ref), writer_(&writer) {
    require(ref.identity.collection && ref.identity.epoch && ref.id && ref.revision && ref.bytes && writer.size() <= ref.bytes);
    if (writer.size()) {
        auto digest = writer.prefix_hash();
        require(digest && (writer.size() < ref.bytes || *digest == ref.hash));
        written_ = last_start_ = writer.size();
        hash_ = *digest;
    }
}
std::string_view TextReader::text() const {
    require(!writer_ && complete());
    return text_;
}
Status TextReader::append(std::span<const std::uint8_t> packet) {
    if (packet.size() <= overhead || packet.size() > max_packet_bytes) return Status::Conflict;
    Reader r{packet.first(packet.size() - 8)};
    auto packet_hash = Reader{packet.last(8)}.get();
    if (r.get(4) != chunk_magic || r.get(4) != packet.size() ||
        checksum(packet.first(packet.size() - 8)) != packet_hash)
        return Status::Conflict;
    Identity identity{r.get(), r.get(), r.get(), r.get(), r.get()};
    auto status = detail::compare(reference_.identity, identity);
    if (status != Status::Applied) return status;
    TextReference ref{identity, r.get(), r.get(), r.get(), r.get()};
    if (ref != reference_) return Status::Conflict;
    auto start = r.get();
    std::string_view bytes(reinterpret_cast<const char*>(r.bytes.data()), r.bytes.size());
    if (start >= ref.bytes || bytes.size() > ref.bytes - start) return Status::Conflict;
    if (writer_ && writer_->size() != written_) return Status::Conflict;
    if (start > offset()) return Status::Gap;
    if (writer_ && start < written_) {
        if (start + bytes.size() > written_) return Status::Conflict;
        if (start != last_start_) return Status::Stale;
        return packet_hash == last_checksum_ ? Status::Duplicate : Status::Conflict;
    }
    if (start < offset())
        return std::string_view(text_).substr(static_cast<std::size_t>(start), bytes.size()) == bytes
            ? Status::Duplicate : Status::Conflict;
    auto next = detail::text_hash(bytes, hash_);
    if (start + bytes.size() == ref.bytes && next != ref.hash) return Status::Conflict;
    if (writer_) {
        writer_->append(r.bytes);
        require(writer_->size() == start + bytes.size());
        written_ = writer_->size();
        last_start_ = start;
        last_checksum_ = packet_hash;
    } else text_.append(bytes);
    hash_ = next;
    return Status::Applied;
}
} // namespace vsl::window
