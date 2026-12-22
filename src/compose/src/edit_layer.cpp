#include "vsl/compose/edit_layer.hpp"
#include "vsl/blob/extents.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>

namespace vsl::compose {
namespace {
u64 mix(u64 h, u64 x) {
    x += h + 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
u64 text(u64 h, std::string_view s) {
    h = mix(h, s.size());
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
    return h;
}
u64 field_hash(u64 h, std::string_view key, const Scalar& v) {
    h = mix(text(h, key), v.index());
    if (auto s = std::get_if<std::string>(&v)) return text(h, *s);
    if (auto n = std::get_if<i64>(&v)) return mix(h, static_cast<u64>(*n));
    return mix(h, std::bit_cast<u64>(std::get<double>(v)));
}
u64 edge(u64 key, u64 left, u64 right) {
    return left || right ? mix(mix(key, left), right) : 0;
}

}
Scalar Schema::value(u32 entry) const {
    const auto& base = base_;
    auto v = base.value(entry).value();
    switch (v.kind) {
        case ValueKind::Int: return std::bit_cast<i64>(v.payload);
        case ValueKind::Float: return std::bit_cast<double>(v.payload);
        case ValueKind::String: return std::string(base.str(static_cast<u32>(v.payload)));
        default: throw std::invalid_argument("unsupported prototype field");
    }
}

namespace {
template<class T> T account_count(T current, T amount, bool add = true) {
    if (add ? amount > T(-1) - current : amount > current)
        throw std::length_error("state counter out of range");
    return add ? current + amount : current - amount;
}
}
namespace { constexpr size_t block_size = 4096; }
struct EditLayer::Text::Node {
    using Ptr = std::shared_ptr<const Node>;
    Ptr left, right;
    std::string data;
    explicit Node(std::string bytes) : data(std::move(bytes)) {}
    Node(Ptr a, Ptr b) : left(std::move(a)), right(std::move(b)) {}

    // Reuse complete subtrees and build all new blocks in one traversal.
    static Ptr extend(const Ptr& root, size_t count, size_t total, std::string_view& bytes) {
        if (total == count) return root;
        if (total == 1) {
            auto leaf = std::make_shared<Node>(std::string(bytes.substr(0,block_size)));
            bytes.remove_prefix(block_size);
            return leaf;
        }
        auto split = std::bit_floor(total-1);
        if (count > split)
            return std::make_shared<Node>(root->left,extend(root->right,count-split,total-split,bytes));
        auto left = extend(root,count,split,bytes);
        return std::make_shared<Node>(std::move(left),extend({},0,total-split,bytes));
    }
    void copy(std::span<u8> out, size_t blocks, size_t offset) const {
        if (blocks == 1) { std::memcpy(out.data(),data.data()+offset,out.size()); return; }
        auto split = std::bit_floor(blocks-1);
        auto bytes = split * block_size;
        if (offset < bytes) {
            auto take = std::min(out.size(),bytes-offset);
            left->copy(out.first(take),split,offset);
            out = out.subspan(take);
            offset = 0;
        } else offset -= bytes;
        if (!out.empty()) right->copy(out,blocks-split,offset);
    }
};
// Keep prefix metadata out of scalar and short string fields.
struct EditLayer::Text::Body {
    blob::Reader prefix;
    Node::Ptr blocks;
    static std::shared_ptr<const Body> extend(const std::shared_ptr<const Body>& old,
                                             size_t count, size_t added, std::string_view& bytes) {
        auto next = old ? std::make_shared<Body>(*old) : std::make_shared<Body>();
        next->blocks = Node::extend(next->blocks,count,count+added,bytes);
        return next;
    }
};
struct EditLayer::Text::Source final : blob::Source {
    Text value;
    explicit Source(const Text& snapshot) : value(snapshot) {}
    void read_at(u64 offset, std::span<u8> out) const override { value.copy(size_t(offset),out); }
    std::optional<blob::ByteView> try_view(u64 offset, size_t count) const override {
        if (!count) return blob::ByteView{};
        const auto start = value.body ? value.body->prefix.size() : 0;
        if (offset < start) {
            if (count > start-offset) return {};
            return value.body->prefix.try_view(offset,count);
        }
        auto pos = size_t(offset-start);
        auto blocks = (value.size-size_t(start))/block_size;
        if (pos >= blocks*block_size)
            return blob::ByteView(value.tail,blob::bytes(*value.tail).subspan(pos-blocks*block_size,count));
        if (count > block_size-pos%block_size) return {};
        const auto* node = &value.body->blocks;
        while (blocks > 1) {
            auto split = std::bit_floor(blocks-1);
            if (pos < split*block_size) { node = &(*node)->left; blocks = split; }
            else { node = &(*node)->right; blocks -= split; pos -= split*block_size; }
        }
        return blob::ByteView(*node,blob::bytes((*node)->data).subspan(pos,count));
    }
};
EditLayer::Text::Text(const blob::Reader& reader) {
    reader.check_prefix();
    if (reader.size() > SIZE_MAX) throw std::length_error("text length overflow");
    if (!reader.size() && reader.ref().hash!=blob::seed) throw std::invalid_argument("empty text hash");
    if (reader.size()) body = std::make_shared<const Body>(Body{reader,{}});
    size = size_t(reader.size());
    hash = reader.ref().hash;
}
std::weak_ptr<const void> EditLayer::Text::origin() const {
    if (!body) return tail;
    if (body->prefix.size()) return body->prefix.owner();
    auto node = body->blocks;
    if (!node) return tail;
    while (node && node->left) node = node->left;
    return node;
}
blob::Reader EditLayer::Text::reader() const {
    if (body && body->prefix.size() == size) return body->prefix;
    return {{0,0,size,hash},std::make_shared<Source>(*this),body ? body->prefix : blob::Reader{}};
}
void EditLayer::Text::append(std::string_view bytes) {
    if (bytes.size() > SIZE_MAX-size) throw std::length_error("text length overflow");
    hash = blob::hash(blob::bytes(bytes),hash);
    const auto start = body ? size_t(body->prefix.size()) : 0;
    while (!bytes.empty()) {
        const auto local = size-start;
        if (!tail && bytes.size() >= block_size) {
            auto full = bytes.size()/block_size;
            body = Body::extend(body,local/block_size,full,bytes);
            size += full*block_size;
            continue;
        }
        auto take = std::min(bytes.size(),block_size-local%block_size);
        std::string next;
        next.reserve(local%block_size+take);
        if (tail) next.append(*tail);
        next.append(bytes.substr(0,take));
        if (next.size() == block_size) {
            std::string_view block(next);
            body = Body::extend(body,local/block_size,1,block);
            tail.reset();
        } else tail = std::make_shared<const std::string>(std::move(next));
        size += take;
        bytes.remove_prefix(take);
    }
}
void EditLayer::Text::copy(size_t offset, std::span<u8> out) const {
    const auto start = body ? size_t(body->prefix.size()) : 0;
    if (offset < start) {
        const auto n = std::min(out.size(),start-offset);
        body->prefix.read_at(offset,out.first(n));
        if (n == out.size()) return;
        out = out.subspan(n);
        offset += n;
    }
    offset -= start;
    const auto full = (size-start)/block_size*block_size;
    if (offset < full && !out.empty()) {
        auto n = std::min(out.size(),full-offset);
        body->blocks->copy(out.first(n),full/block_size,offset);
        offset += n;
        out = out.subspan(n);
    }
    if (!out.empty()) std::memcpy(out.data(),tail->data()+(offset-full),out.size());
}
std::string EditLayer::Text::read(size_t offset, size_t count) const {
    if (offset > size) throw std::out_of_range("text offset");
    std::string result(std::min(count,size-offset),'\0');
    if (!result.empty()) copy(offset,{reinterpret_cast<u8*>(result.data()),result.size()});
    return result;
}
EditLayer::Stored EditLayer::store(const Scalar& value) {
    if (auto n = std::get_if<i64>(&value)) return *n;
    if (auto n = std::get_if<double>(&value)) return *n;
    Text result;
    result.append(std::get<std::string>(value));
    return result;
}
Scalar EditLayer::materialize(const Stored& value) {
    if (auto n = std::get_if<i64>(&value)) return *n;
    if (auto n = std::get_if<double>(&value)) return *n;
    return std::get<Text>(value).read(0,SIZE_MAX);
}
void EditLayer::Budget::list(std::string_view key, bool add) {
    bytes = account_count(bytes, account_count(key.size(), size_t{32}), add);
    items = account_count(items, size_t{1}, add);
}
void EditLayer::Row::account(Budget& b, bool add, size_t max_record_bytes) const {
    if (!type) return;
    size_t n = account_count(type->name.size(), size_t{16});
    if (account_count(n, account_count(list.size(), size_t{32})) > max_record_bytes)
        throw std::length_error("checkpoint instance too large");
    for (const auto& [key, value] : edits) {
        size_t record = account_count(schema->name(key).size(), size_t{32});
        if (record > max_record_bytes) throw std::length_error("checkpoint field too large");
        if (auto s = std::get_if<Text>(&value)) record = account_count(record, s->size);
        n = account_count(n,record);
    }
    b.bytes = account_count(b.bytes,n,add);
    b.row_names = account_count(b.row_names,u64(list.size()),add);
    b.items = account_count(b.items,account_count(edits.size(),size_t{1}),add);
}
u64 EditLayer::Row::digest(u64 id) const {
    if (!type) return 0;
    auto h = text(mix(2, id), type->name);
    for (const auto& [key, value] : edits) {
        auto name = schema->name(key);
        if (auto s = std::get_if<Text>(&value)) h = mix(mix(mix(text(h,name),2),s->size),s->hash);
        else h = field_hash(h,name,materialize(value));
    }
    return mix(h, edits.size());
}

FieldId field_id(std::string_view name) { return text(4, name); }

Schema::Schema(wire::ModelView base) : base_(base) {
    base_hash_ = text(0,"VSL layer digest v2");
    std::map<FieldId, std::string_view> ids;
    for (u32 i = 0; i < base.child_count(); ++i) {
        auto root = base.child_at(0, i);
        auto name = base.name(root);
        auto [it, added] = types_.try_emplace(name, TypeDescriptor{name,{}});
        if (!added || name.empty()) throw std::invalid_argument("ambiguous prototype");
        u64 h = text(3, name);
        for (u32 j = 0; j < base.child_count(root); ++j) {
            auto entry = base.child_at(root, j);
            auto key = base.name(entry);
            auto v = base.value(entry);
            if (key.empty() || !v || base.child_count(entry))
                throw std::invalid_argument("expected scalar field");
            auto id = field_id(key);
            if (ids.try_emplace(id, key).first->second != key)
                throw std::invalid_argument("field id collision");
            FieldDescriptor field{id, 0, entry, v->kind, key};
            if (!it->second.fields.emplace(key, field).second)
                throw std::invalid_argument("duplicate field");
            indices_.try_emplace(key);
            h = field_hash(h, key, value(entry));
        }
        base_hash_ ^= mix(h, it->second.fields.size());
    }
    for (auto& [key, index] : indices_) {
        index = static_cast<u32>(names_.size());
        names_.push_back(key);
    }
    for (auto& [key, type] : types_) {
        hash_ = mix(text(hash_, key), type.fields.size());
        for (auto& [name, field] : type.fields) {
            field.index = index(name);
            hash_ = mix(mix(hash_, field.id), static_cast<u64>(field.kind));
        }
    }
}

EditLayer::EditLayer(wire::ModelView base) : EditLayer(std::make_shared<Schema>(base)) {}
EditLayer::EditLayer(SharedSchema schema) : schema_(std::move(schema)) {
    if (!schema_) throw std::invalid_argument("missing schema");
    hash_ = schema_->base_hash();
}
EditLayer& EditLayer::operator=(const EditLayer& other) {
    if (this != &other) *this = EditLayer(other);
    return *this;
}

const FieldDescriptor& EditLayer::descriptor(u64 id, std::string_view field) const {
    auto slot = index_.find(id);
    if (!slot) throw std::out_of_range("missing instance");
    return slot->second.type->field(field);
}
const EditLayer::Stored* EditLayer::lookup(u64 id, const FieldDescriptor& desc) const {
    if (auto row = overrides_.find(id)) {
        const auto& edits = *row->second;
        auto it = std::ranges::lower_bound(edits, desc.index, {}, &Fields::value_type::first);
        if (it != edits.end() && it->first == desc.index) return &it->second;
    }
    return nullptr;
}
Scalar EditLayer::get(u64 id, std::string_view field) const {
    const auto& desc = descriptor(id,field);
    if (auto value = lookup(id,desc)) return materialize(*value);
    return schema_->value(desc.entry);
}
size_t EditLayer::text_size(u64 id, std::string_view field) const {
    const auto& desc = descriptor(id,field);
    if (desc.kind != ValueKind::String) throw std::invalid_argument("expected text");
    if (auto value = lookup(id,desc)) return std::get<Text>(*value).size;
    auto base = schema_->base();
    return base.str(u32(base.value(desc.entry)->payload)).size();
}
void EditLayer::set_text(u64 id, std::string_view field, blob::Reader reader) {
    commit({SetField{id,std::string(field),std::string{}}},[](u64,Budget){},SIZE_MAX,&reader);
}
blob::Reader EditLayer::text_reader(u64 id, std::string_view field) const {
    const auto& desc = descriptor(id,field);
    if (desc.kind != ValueKind::String) throw std::invalid_argument("expected text");
    if (auto value = lookup(id,desc)) return std::get<Text>(*value).reader();
    // ModelView can borrow a mutable model, so the escaped snapshot owns its default.
    return blob::Reader::memory(std::get<std::string>(schema_->value(desc.entry)));
}
std::string EditLayer::read_text(u64 id, std::string_view field, size_t offset, size_t count) const {
    const auto& desc = descriptor(id,field);
    if (desc.kind != ValueKind::String) throw std::invalid_argument("expected text");
    if (auto value = lookup(id,desc)) return std::get<Text>(*value).read(offset,count);
    auto base = schema_->base();
    return std::string(base.str(u32(base.value(desc.entry)->payload)).substr(offset,count));
}
std::vector<u64> EditLayer::ids(std::string_view name) const {
    auto it = lists_.find(name);
    std::vector<u64> out;
    if (it) {
        out.reserve(it->second.size());
        it->second.each([&](u64 id) { out.push_back(id); });
    }
    return out;
}

void EditLayer::apply(const ChangeSet& changes, std::optional<u64> expected) {
    commit(changes, [&](u64 hash, Budget) {
        if (expected && *expected != hash) throw std::invalid_argument("layer hash mismatch");
    });
}

void EditLayer::commit(const ChangeSet& changes, const std::function<void(u64, Budget)>& before_publish,
                       size_t max_record_bytes, const blob::Reader* external) {
    std::map<u64, Row> rows;
    auto overrides = overrides_;
    auto index = index_;
    auto directory = lists_;
    std::map<std::string,Order,std::less<>> lists;
    u64 next = hash_;
    auto budget = budget_;
    auto touch = [&](u64 id) -> Row& {
        if (!id) throw std::invalid_argument("zero instance id");
        auto [it, fresh] = rows.try_emplace(id);
        if (fresh) {
            if (auto slot = index_.find(id)) {
                auto& row = it->second;
                row = {slot->second.type, *slot->second.list, {}, schema_.get()};
                if (auto old = overrides_.find(id)) row.edits = *old->second;
                next ^= row.digest(id);
                row.account(budget, false);
            }
        }
        return it->second;
    };
    auto list = [&](const std::string& key) -> Order& {
        if (key.empty()) throw std::invalid_argument("empty list name");
        auto [it, fresh] = lists.try_emplace(key);
        if (fresh) {
            if (auto old = lists_.find(key)) {
                it->second = old->second;
                budget.list(key, false);
            } else it->second.name = std::make_shared<const std::string>(key);
        }
        return it->second;
    };
    auto splice = [&](Order& order, size_t pos, size_t remove, const auto& added) {
        if (pos > order.size() || remove > order.size()-pos ||
            added.size() > UINT32_MAX-(order.size()-remove)) throw std::out_of_range("splice bounds");
        const auto key = text(1,*order.name);
        const u64 left = pos ? order[pos-1] : 0;
        const u64 right = pos+remove < order.size() ? order[pos+remove] : 0;
        u64 prev = left;
        for (size_t i=0; i<remove; ++i) {
            auto id = order[pos];
            next ^= edge(key,prev,id);
            prev = id;
            order.erase(pos);
        }
        next ^= edge(key,prev,right);
        prev = left;
        for (auto id : added) {
            next ^= edge(key,prev,id);
            order.insert(pos++,id);
            prev = id;
        }
        next ^= edge(key,prev,right);
    };
    for (const auto& change : changes) {
        std::visit([&](const auto& op) {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, Splice>) {
                auto& order = list(op.list);
                if (op.start > order.size() || op.remove > order.size() - op.start ||
                    op.insert.size() > UINT32_MAX - (order.size() - op.remove))
                    throw std::out_of_range("splice bounds");
                for (u32 i = 0; i < op.remove; ++i) touch(order[op.start + i]) = {};

                std::vector<u64> added;
                for (const auto& item : op.insert) {
                    auto& row = touch(item.id);
                    if (row.type) throw std::invalid_argument("duplicate instance");
                    row = {&schema_->type(item.prototype),op.list,{},schema_.get()};
                    added.push_back(item.id);
                }
                splice(order,op.start,op.remove,added);
            } else {
                auto& row = touch(op.id);
                if (!row.type) throw std::invalid_argument("missing instance");
                if constexpr (std::is_same_v<T, Move>) {
                    auto& from = list(row.list);
                    splice(from,from.position(op.id),1,std::array<u64,0>{});
                    splice(list(op.list),op.index,0,std::array{op.id});
                    row.list = op.list;
                } else {
                    const auto& slot = row.type->field(op.field);
                    auto it = std::ranges::lower_bound(row.edits, slot.index, {}, &Fields::value_type::first);
                    const bool found = it != row.edits.end() && it->first == slot.index;
                    if constexpr (std::is_same_v<T, SetField>) {
                        if (slot.kind != static_cast<ValueKind>(op.value.index() + 1))
                            throw std::invalid_argument("field type mismatch");
                        auto stored = external ? Stored(Text(*external)) : store(op.value);
                        if (found) it->second = std::move(stored);
                        else row.edits.emplace(it, slot.index, std::move(stored));
                    } else if constexpr (std::is_same_v<T, AppendText>) {
                        if (slot.kind != ValueKind::String || op.suffix.empty())
                            throw std::invalid_argument("expected nonempty text append");
                        if (!found) it = row.edits.emplace(it, slot.index, store(schema_->value(slot.entry)));
                        auto& value = std::get<Text>(it->second);
                        if (op.offset != value.size) throw std::invalid_argument("text offset mismatch");
                        value.append(op.suffix);
                    } else if constexpr (std::is_same_v<T, ResetField>) {
                        if (found) row.edits.erase(it);
                    } else {
                        if (slot.kind != ValueKind::String) throw std::invalid_argument("expected text");
                        if (!found) it = row.edits.emplace(it,slot.index,store(schema_->value(slot.entry)));
                        auto& value = std::get<Text>(it->second);
                        u64 remove = 0;
                        std::string text;
                        if constexpr (requires { op.remove; }) {
                            if (!op.remove) throw std::invalid_argument("empty removal");
                            remove = op.remove;
                        }
                        if constexpr (requires { op.text; }) {
                            if (op.text.empty()) throw std::invalid_argument("empty insertion");
                            text = op.text;
                        }
                        if (!remove && op.offset==value.size) value.append(text);
                        else value = Text(blob::detail::Directory::replace(value.reader(),op.offset,remove,
                                                                          std::move(text),value.origin()));
                    }
                }
            }
        }, change);
    }
    for (auto& [key, order] : lists) {
        if (order.empty()) directory.drop(key);
        else {
            budget.list(key,true);
            directory.put({key,std::move(order)});
        }
    }
    for (auto& [id, row] : rows) {
        next ^= row.digest(id);
        row.account(budget,true,max_record_bytes);
        if (row.edits.empty()) overrides.drop(id);
        else overrides.put({id,std::make_shared<const Fields>(std::move(row.edits))});
        if (!row.type) index.drop(id);
        else {
            auto old = index_.find(id);
            if (!old || old->second.type != row.type || *old->second.list != row.list)
                index.put({id,{row.type,directory.find(row.list)->second.name.get()}});
        }
    }
    before_publish(next,budget);
    budget_ = budget;
    index_ = std::move(index);
    overrides_ = std::move(overrides);
    lists_ = std::move(directory);
    hash_ = next;
}

ChangeSet EditLayer::snapshot() const {
    ChangeSet result;
    lists_.each([&](const auto& entry) {
        const auto& [name,order] = entry;
        Splice add{name,0,0,{}};
        add.insert.reserve(order.size());
        order.each([&](u64 id) { add.insert.push_back({id,std::string(index_.find(id)->second.type->name)}); });
        result.emplace_back(std::move(add));
    });
    overrides_.each([&](const auto& entry) {
        for (const auto& [key,value] : *entry.second)
            result.emplace_back(SetField{entry.first,std::string(schema_->name(key)),materialize(value)});
    });
    return result;
}
} // namespace vsl::compose
