#include "vsl/live/frame.hpp"
#include <algorithm>
#include <bit>
#include <stdexcept>

namespace vsl::live {
using namespace compose;
namespace {
constexpr size_t max_bytes = max_frame_bytes;
constexpr size_t max_items = max_frame_items;
void require(bool ok) {
    if (!ok) throw std::invalid_argument("invalid or oversized sync frame");
}
u64 checksum(std::span<const u8> data, u64 schema = 0) {
    u64 h = 14695981039346656037ULL ^ schema;
    for (auto c : data) h = (h ^ c) * 1099511628211ULL;
    return h;
}
struct Writer {
    std::vector<u8> data;
    void byte(u8 c) { require(data.size() < max_bytes); data.push_back(c); }
    void fixed(u64 n) {
        for (int i = 0; i < 8; ++i, n >>= 8) byte(static_cast<u8>(n));
    }
    void number(u64 n) {
        while (n >= 128) { byte(static_cast<u8>(n | 128)); n >>= 7; }
        byte(static_cast<u8>(n));
    }
    void scalar(const Scalar& value) {
        byte(static_cast<u8>(value.index()));
        if (auto i = std::get_if<i64>(&value)) number((u64(*i) << 1) ^ u64(-(*i < 0)));
        else if (auto d = std::get_if<double>(&value)) fixed(std::bit_cast<u64>(*d));
        else str(std::get<std::string>(value));
    }
    void str(const std::string& s) {
        number(s.size());
        require(s.size() <= max_bytes - data.size());
        data.insert(data.end(), s.begin(), s.end());
    }
};
struct Reader {
    std::span<const u8> data;
    u8 byte() {
        require(!data.empty());
        auto c = data.front();
        data = data.subspan(1);
        return c;
    }
    u64 fixed() {
        u64 n = 0;
        for (int i = 0; i < 64; i += 8) n |= u64(byte()) << i;
        return n;
    }
    u64 number() {
        u64 n = 0;
        for (int i = 0; ; i += 7) {
            auto c = byte();
            require((i < 63 || c == 1) && (!i || c != 0));
            n |= u64(c & 127) << i;
            if (c < 128) return n;
        }
    }
    u32 index() {
        auto n = number();
        require(n <= UINT32_MAX);
        return static_cast<u32>(n);
    }
    Scalar scalar() {
        switch (byte()) {
            case 0: {
                auto n = number();
                return std::bit_cast<i64>((n >> 1) ^ (u64(0) - (n & 1)));
            }
            case 1: return std::bit_cast<double>(fixed());
            case 2: return str();
            default: throw std::invalid_argument("unknown scalar");
        }
    }
    std::string str() {
        auto size = index();
        require(size <= data.size());
        std::string value(reinterpret_cast<const char*>(data.data()), size);
        data = data.subspan(size);
        return value;
    }
};
}

namespace {
Writer header(const Frame& f, u8 version) {
    Writer w{{'V','S','Q',version,u8(f.snapshot)}};
    for (auto n : {f.stream, f.epoch, f.base, f.revision, f.cursor}) w.number(n);
    w.fixed(f.base_hash);
    w.fixed(f.target_hash);
    require(f.changes.size() <= max_items);
    w.number(f.changes.size());
    return w;
}
void validate_append(const AppendText& op) {
    require(!op.suffix.empty() && op.suffix.size() <= UINT64_MAX-op.offset);
}
size_t width(u64 n) {
    return n ? (std::bit_width(n)+6)/7 : 1;
}
}

std::vector<u8> encode_frame(const Frame& f) {
    auto w = header(f,1);
    size_t items = f.changes.size();
    for (const auto& change : f.changes) {
        w.byte(static_cast<u8>(change.index()));
        std::visit([&](const auto& op) {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, Splice>) {
                require(op.insert.size() <= max_items - items);
                items += op.insert.size();
                w.str(op.list); w.number(op.start); w.number(op.remove); w.number(op.insert.size());
                for (const auto& item : op.insert) { w.number(item.id); w.str(item.prototype); }
            } else if constexpr (std::is_same_v<T, Move>) {
                w.number(op.id); w.str(op.list); w.number(op.index);
            } else {
                w.number(op.id); w.str(op.field);
                if constexpr (std::is_same_v<T, SetField>) {
                    w.scalar(op.value);
                } else if constexpr (std::is_same_v<T, AppendText>) {
                    require(!f.snapshot);
                    validate_append(op);
                    if (w.data[3] != 4) w.data[3] = 3;
                    w.number(op.offset);
                    w.str(op.suffix);
                } else if constexpr (!std::is_same_v<T, ResetField>) {
                    require(!f.snapshot);
                    w.data[3] = 4;
                    w.number(op.offset);
                    if constexpr (requires { op.remove; }) {
                        require(op.remove && op.remove <= UINT64_MAX-op.offset);
                        w.number(op.remove);
                    }
                    if constexpr (requires { op.text; }) {
                        require(!op.text.empty() && op.text.size() <= UINT64_MAX-op.offset);
                        w.str(op.text);
                    }
                }
            }
        }, change);
    }
    w.fixed(checksum(w.data));
    return std::move(w.data);
}

std::vector<u8> encode_frame(const Frame& f, const Schema& schema) {
    if (f.snapshot || f.changes.empty() || f.changes.front().index() >= 2) return encode_frame(f);
    auto w = header(f,2);
    size_t named = 0, indexed = 0, names = 0;
    for (size_t i = 0; i < f.changes.size();) {
        if (auto reset = std::get_if<ResetField>(&f.changes[i])) {
            const auto index = schema.index(reset->field);
            named += width(reset->field.size()) + reset->field.size();
            indexed += width(index);
            names += reset->field.size();
            w.byte(1); w.number(reset->id); w.number(index);
            ++i;
            continue;
        }
        auto first = std::get_if<SetField>(&f.changes[i]);
        if (!first) return encode_frame(f);
        const auto cost = 1 + width(first->id);
        size_t end = i, sparse = 0;
        u32 last = 0;
        while (end < f.changes.size()) {
            auto op = std::get_if<SetField>(&f.changes[end]);
            if (!op || op->id != first->id) break;
            auto index = schema.index(op->field);
            if (end > i && index <= last) break;
            named += cost + width(op->field.size()) + op->field.size();
            names += op->field.size();
            sparse += cost + width(index);
            last = index;
            ++end;
        }
        const size_t bytes = last/8 + 1;
        const size_t mask = cost + width(bytes) + bytes;
        indexed += std::min(mask, sparse);
        if (mask < sparse) {
            w.byte(4); w.number(first->id); w.number(bytes);
            require(bytes <= max_bytes - w.data.size());
            auto start = w.data.size();
            w.data.resize(start + bytes);
            for (; i < end; ++i) {
                const auto& op = std::get<SetField>(f.changes[i]);
                auto index = schema.index(op.field);
                w.data[start + index/8] |= u8(1u << (index%8));
                w.scalar(op.value);
            }
        } else {
            for (; i < end; ++i) {
                const auto& op = std::get<SetField>(f.changes[i]);
                w.byte(0); w.number(op.id); w.number(schema.index(op.field)); w.scalar(op.value);
            }
        }
    }
    if (indexed >= named || names > max_bytes) return encode_frame(f);
    w.fixed(checksum(w.data, schema.hash()));
    return std::move(w.data);
}

namespace {
Frame decode(std::span<const u8> data, const Schema* schema) {
    require(data.size() >= 8 && data.size() <= max_bytes);
    Reader r{data.first(data.size()-8)};
    require(r.byte() == 'V' && r.byte() == 'S' && r.byte() == 'Q');
    auto version = r.byte();
    require(version == 1 || (version == 2 && schema) || version == 3 || version == 4);
    if (checksum(data.first(data.size()-8), version == 2 ? schema->hash() : 0) != Reader{data.last(8)}.fixed())
        throw ChecksumError("sync checksum mismatch");
    auto kind = r.byte();
    require(kind <= 1 && !(version >= 3 && kind));
    Frame f{r.number(), r.number(), r.number(), r.number(), r.number(), r.fixed(), r.fixed(), kind != 0, {}};
    auto count = r.index();
    require(count <= max_items);
    if (version == 2) {
        require(!kind && count && count <= r.data.size()/2);
        size_t names = 0;
        auto field = [&](u32 index) {
            require(index < schema->field_count() && f.changes.size() < count);
            auto name = schema->name(index);
            require(name.size() <= max_bytes - names);
            names += name.size();
            return std::string(name);
        };
        while (f.changes.size() < count) {
            auto tag = r.byte();
            auto id = r.number();
            if (tag == 0) f.changes.emplace_back(SetField{id, field(r.index()), r.scalar()});
            else if (tag == 1) f.changes.emplace_back(ResetField{id, field(r.index())});
            else {
                require(tag == 4);
                auto bytes = r.index();
                require(bytes && bytes <= (schema->field_count()+7)/8 && bytes <= r.data.size());
                auto mask = r.data.first(bytes);
                require(mask.back() != 0);
                r.data = r.data.subspan(bytes);
                for (u32 j = 0; j < bytes; ++j) {
                    for (unsigned bits = mask[j]; bits; bits &= bits-1) {
                        auto index = j*8 + std::countr_zero(bits);
                        f.changes.emplace_back(SetField{id, field(index), r.scalar()});
                    }
                }
            }
        }
        require(r.data.empty());
        return f;
    }
    require(count <= r.data.size()/3);
    size_t budget = max_items - count;
    bool appended = false, ranged = false;
    for (u32 i = 0; i < count; ++i) {
        switch (auto tag = r.byte()) {
            case 0: {
                f.changes.emplace_back(SetField{r.number(), r.str(), r.scalar()});
                break;
            }
            case 1: f.changes.emplace_back(ResetField{r.number(), r.str()}); break;
            case 2: {
                Splice op{r.str(), r.index(), r.index(), {}};
                auto n = r.index();
                require(n <= budget && n <= r.data.size()/2);
                budget -= n;
                for (u32 j = 0; j < n; ++j) op.insert.push_back({r.number(), r.str()});
                f.changes.emplace_back(std::move(op));
                break;
            }
            case 3: f.changes.emplace_back(Move{r.number(), r.str(), r.index()}); break;
            case 4: {
                require(version >= 3);
                AppendText op{r.number(),r.str(),r.number(),r.str()};
                validate_append(op);
                f.changes.emplace_back(std::move(op));
                appended = true;
                break;
            }
            case 5: case 6: case 7: {
                require(version == 4);
                auto id = r.number();
                auto field = r.str();
                auto offset = r.number();
                auto remove = tag == 6 ? 0 : r.number();
                auto text = tag == 7 ? std::string{} : r.str();
                require((tag==6 || remove) && (tag==7 || !text.empty()) &&
                        remove<=UINT64_MAX-offset && text.size()<=UINT64_MAX-offset);
                if (tag==5) f.changes.emplace_back(ReplaceRange{id,std::move(field),offset,remove,std::move(text)});
                if (tag==6) f.changes.emplace_back(InsertRange{id,std::move(field),offset,std::move(text)});
                if (tag==7) f.changes.emplace_back(EraseRange{id,std::move(field),offset,remove});
                ranged = true;
                break;
            }
            default: require(false);
        }
    }
    require(r.data.empty() && version == (ranged ? 4 : appended ? 3 : 1));
    return f;
}
}
Frame decode_frame(std::span<const u8> data) { return decode(data, nullptr); }
Frame decode_frame(std::span<const u8> data, const Schema& schema) { return decode(data, &schema); }
} // namespace vsl::live
